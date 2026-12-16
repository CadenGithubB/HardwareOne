/**
 * WebServer_MigrationTool.cpp - Migration tool backup/restore endpoints
 *
 * This file holds two logically distinct sub-features:
 *
 *   1. Backup export (requires ENABLE_HTTP_SERVER)
 *      POST /api/backup    - Authenticated export of device configuration.
 *      Registered alongside the main web UI; uses makeWebAuthCtx /
 *      tgRequireAuth from WebServer_Server.h. Compiles only when the
 *      regular web UI is available.
 *
 *   2. FTS restore-only server (requires ENABLE_MIGRATION_TOOL)
 *      GET  /                  - Plain-text splash explaining restore mode.
 *      POST /api/restore       - Unauthenticated staging, triple-gated to
 *                                first-time setup only (gFirstTimeSetupState
 *                                + gAcceptingRestore + handler unregister).
 *                                Does NOT write flash until the operator
 *                                confirms on OLED or serial.
 *      OPTIONS+POST /api/ping  - Connection test + CORS preflight.
 *      Spun up by FTS "Import from Backup", torn down on completion or
 *      user abort. Its handlers use the web server's reply helpers and
 *      server handle, so the build needs ENABLE_HTTP_SERVER as well.
 *
 * CORS headers are applied ONLY to these endpoints. All other device
 * endpoints remain same-origin only.
 */

#include "System_BuildConfig.h"

#if ENABLE_MIGRATION_TOOL

#include <Arduino.h>
#include <ArduinoJson.h>
#include "System_Net.h"
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <esp_random.h>
#include <vector>

#include "System_Clock.h"   // when a backup was made: epoch ms and ISO UTC
#include "System_Debug.h"
#include "System_Mutex.h"
#include "System_FirstTimeSetup.h"
#if ENABLE_HTTPS
#include "esp_https_server.h"
#endif
#include "System_Filesystem.h"
#include "System_DeviceName.h"  // the device-name rule a restored settings.json is checked by
#include "System_SelfDevice.h"
#include "System_VFS.h"
#include "System_MemUtil.h"
#include "System_Settings.h"
#include "System_StatePaths.h"  // the /system state files a backup carries
#include "network/wifi/System_WiFiNetworks.h"  // hw1wifijson — network.wifi keys the restore edits
#include "System_User.h"
#include "System_Utils.h"
#include "System_CommandLimits.h"  // CMD_INPUT_MAX: the longest restored automation step
#include "System_Automation.h"  // automationStepsSecretRefusal: restored steps vetted as `automation add` vets them
#include "System_Events.h"  // systemEventPost — SYSEVT_BACKUP_CREATED/RESTORED producer
#if ENABLE_HTTP_SERVER
#include "WebServer_Server.h"  // auth helpers (makeWebAuthCtx, tgRequireAuth) for backup endpoint
#include "WebServer_Utils.h"   // webGuestAccessAllowed — guest role HTTP gate
#endif
#include "WebServer_MigrationTool.h"

// The /system state file paths come from their owner, System_StatePaths.h
// (HW1_*_PATH, HW1_USER_SETTINGS_DIR), the header the modules that write them
// and the permission table use, so a backup always carries the files the
// firmware keeps.
static const char* kMapsDir          = "/maps";

// A .hwmap is binary, and a JSON string cannot carry arbitrary bytes: the
// bundle holds it as this prefix followed by the file's bytes in base64.
static const char kBackupBase64Prefix[] = "b64:";

// /api/restore refuses bodies larger than this; /api/backup keeps every bundle
// within it so an export can always be imported again.
static constexpr size_t kMigrationPayloadMax = 512 * 1024;

// ============================================================================
// CORS Helper (scoped to migration endpoints only)
// ============================================================================

static void setCorsHeaders(httpd_req_t* req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers",
                     "Content-Type, Authorization, X-HW1-Restore-Code");
}

static esp_err_t handleCorsOptions(httpd_req_t* req) {
  setCorsHeaders(req);
  httpd_resp_set_hdr(req, "Access-Control-Max-Age", "86400");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

// ============================================================================
// Shared helper used by both backup-export and restore.
// ============================================================================

static bool isCertFile(const String& path) {
  return path.endsWith(".pem") || path.endsWith(".crt") || path.endsWith(".key");
}

// Cross-device restore: blank any device-sealed value (enc1:…) so we don't
// persist dead blobs (BLE secret, mesh passphrase, ESP-NOW encrypted MACs, …).
// WiFi networks are handled separately by overlaying THIS device's creds.
static void stripAesCiphertextValues(JsonVariant v, int depth = 0) {
  if (depth > 12) return;
  if (v.is<JsonObject>()) {
    JsonObject obj = v.as<JsonObject>();
    for (JsonPair kv : obj) {
      if (kv.value().is<const char*>()) {
        const char* s = kv.value().as<const char*>();
        if (isDeviceCipherText(s)) obj[kv.key()] = "";
      } else {
        stripAesCiphertextValues(kv.value(), depth + 1);
      }
    }
  } else if (v.is<JsonArray>()) {
    for (JsonVariant el : v.as<JsonArray>()) {
      stripAesCiphertextValues(el, depth + 1);
    }
  }
}

// ============================================================================
// BACKUP EXPORT (authenticated; requires ENABLE_HTTP_SERVER for auth helpers)
// ============================================================================
// Everything between this guard and the matching `#endif // ENABLE_HTTP_SERVER`
// further down depends on makeWebAuthCtx / tgRequireAuth from
// WebServer_Server.h.
#if ENABLE_HTTP_SERVER

// Walk bundled backup content and record every device-sealed value (enc1:…)
// plus user password hashes. encryptedFields used to be a hardcoded stub
// ("wifiNetworks[].password") that drifted from the nested settings schema
// and missed other secrets (BLE secure channel, mesh passphrase, certs, …).
static void collectAesEncryptedFields(JsonVariantConst v, const char* filePath,
                                      String& pathBuf, JsonArray& encFields, int depth = 0) {
  if (depth > 12) return;
  if (v.is<JsonObjectConst>()) {
    for (JsonPairConst kv : v.as<JsonObjectConst>()) {
      size_t mark = pathBuf.length();
      if (mark > 0) pathBuf += '.';
      pathBuf += kv.key().c_str();
      collectAesEncryptedFields(kv.value(), filePath, pathBuf, encFields, depth + 1);
      pathBuf.remove(mark);
    }
  } else if (v.is<JsonArrayConst>()) {
    size_t i = 0;
    for (JsonVariantConst el : v.as<JsonArrayConst>()) {
      size_t mark = pathBuf.length();
      char idx[16];
      snprintf(idx, sizeof(idx), "[%u]", (unsigned)i);
      pathBuf += idx;
      collectAesEncryptedFields(el, filePath, pathBuf, encFields, depth + 1);
      pathBuf.remove(mark);
      ++i;
    }
  } else if (v.is<const char*>()) {
    const char* s = v.as<const char*>();
    if (isDeviceCipherText(s)) {
      char entry[256];
      snprintf(entry, sizeof(entry), "%s:%s", filePath, pathBuf.c_str());
      encFields.add(entry);
    }
  }
}

static void collectEncryptedFieldsFromFiles(JsonObject files, JsonArray encFields) {
  for (JsonPair kv : files) {
    const char* filePath = kv.key().c_str();
    JsonVariant v = kv.value();
    if (v.is<const char*>()) {
      const char* s = v.as<const char*>();
      // Whole-file ciphertext (certs/keys encrypted at export time)
      if (isDeviceCipherText(s)) encFields.add(filePath);
      continue;
    }
    String pathBuf;
    pathBuf.reserve(96);
    collectAesEncryptedFields(v, filePath, pathBuf, encFields);
  }

  // User passwords are PBKDF2 records (not sealed values), but still credential
  // material: list concrete paths when present. A record carries its own salt,
  // so it verifies on any device it is restored to.
  for (JsonPair kv : files) {
    const char* filePath = kv.key().c_str();
    if (!strstr(filePath, "/user_settings/") || !strstr(filePath, ".json")) continue;
    if (!kv.value().is<JsonObject>()) continue;
    JsonVariantConst pwVar = kv.value()["password"];
    if (pwVar.is<const char*>()) {
      const char* pw = pwVar.as<const char*>();
      if (pw && pw[0]) {
        char entry[160];
        snprintf(entry, sizeof(entry), "%s:password", filePath);
        encFields.add(entry);
      }
    }
  }
}

// Room kept below kMigrationPayloadMax for what is added after the files
// (warnings, the encryptedFields list).
static constexpr size_t kBackupTailReserve = 16 * 1024;

static void warnBackupOmitted(JsonArray& warnings, const String& path) {
  String warn = path;
  warn += " omitted: the backup would exceed the restore limit";
  warnings.add(warn);
}

// Called right after files[path] was added: takes the file out again when it
// pushed the bundle past what the restore accepts (or past memory), and says
// so in the bundle's warnings.
static void keepBackupWithinRestoreLimit(const JsonDocument& bundle, JsonObject& files,
                                         JsonArray& warnings, const String& path) {
  if (!bundle.overflowed() && measureJson(bundle) + kBackupTailReserve <= kMigrationPayloadMax) return;
  files.remove(path);
  warnBackupOmitted(warnings, path);
}

// ============================================================================
// Helper: Add a file to the backup JSON if it exists
// ============================================================================

static void addFileToBackup(JsonObject& files, JsonArray& warnings, const char* path) {
  if (!filesystemReady) return;
  String content;
  // trusted: every bundled file is a fixed /system state path (see the callers).
  if (!readText(path, content, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "migration.backup"))) {
    char warn[128];
    snprintf(warn, sizeof(warn), "%s not found, skipped", path);
    warnings.add(warn);
    return;
  }
  // Try to parse as JSON; if valid, store as object; otherwise store as string
  PSRAM_JSON_DOC(tmpDoc);
  DeserializationError err = deserializeJson(tmpDoc, content);
  if (!err) {
    files[path] = tmpDoc.as<JsonVariant>();
  } else {
    files[path] = content;
  }
}

// ============================================================================
// Helper: Recursively add all files from a directory
// ============================================================================

// With omitFrom set (the bundle being built), a file that would take the
// bundle past the restore limit is left out with a warning instead of making
// the whole backup unrestorable. Only optional categories (maps) pass it.
static void addDirectoryToBackup(JsonObject& files, JsonArray& warnings, const char* dirPath, const AuthContext& ctx,
                                 const JsonDocument* omitFrom = nullptr, int depth = 0) {
  if (!filesystemReady || depth > 3) return;

  FsLockGuard fsGuard("migration.backup.scan");

  File dir = VFS::openGuarded(dirPath, "r", ctx);
  if (!dir || !dir.isDirectory()) {
    // openGuarded returns an empty File for two very different reasons: a
    // permission denial (canRead said no) or the directory genuinely not
    // existing. Distinguish them so the backup warning isn't misleading.
    char warn[160];
    if (!canRead(String(dirPath), ctx)) {
      snprintf(warn, sizeof(warn), "%s access denied (admin required), skipped", dirPath);
    } else {
      snprintf(warn, sizeof(warn), "%s not found, skipped", dirPath);
    }
    warnings.add(warn);
    return;
  }

  File entry;
  while ((entry = dir.openNextFile())) {
    String path = String(entry.name());
    // Ensure absolute path
    if (!path.startsWith("/")) {
      String absolute(dirPath);
      absolute += "/";
      absolute += path;
      path = absolute;
    }

    if (entry.isDirectory()) {
      addDirectoryToBackup(files, warnings, path.c_str(), ctx, omitFrom, depth + 1);
    } else {
      // Include .hwmap, .json, and certificate files; from the certs folder only
      // certificate files, the only names a restore accepts there.
      const bool inCerts = path.startsWith("/system/certs/");
      const bool wanted = inCerts ? isCertFile(path)
                                  : (path.endsWith(".hwmap") || path.endsWith(".json") ||
                                     path.endsWith(".pem") || path.endsWith(".crt") ||
                                     path.endsWith(".key"));
      const size_t fileSize = entry.size();
      // base64 makes a map a third larger in the bundle than on flash.
      const size_t bundledSize = path.endsWith(".hwmap") ? (fileSize + 2) / 3 * 4 : fileSize;
      if (wanted && omitFrom && bundledSize + kBackupTailReserve > kMigrationPayloadMax) {
        // Too large for any restorable bundle; do not read it at all.
        warnBackupOmitted(warnings, path);
      } else if (wanted) {
        String content = entry.readString();
        if (content.length() > 0) {
          // Try to parse JSON files as objects
          if (path.endsWith(".json")) {
            PSRAM_JSON_DOC(tmpDoc);
            DeserializationError err = deserializeJson(tmpDoc, content);
            if (!err) {
              files[path] = tmpDoc.as<JsonVariant>();
            } else {
              files[path] = content;
            }
          } else if (isCertFile(path)) {
            // Encrypt certificate/key file contents with device AES key
            // so they are not stored in plain text in the backup file
            String encrypted = encryptString(content);
            if (encrypted.length() > 0) {
              files[path] = encrypted;
            } else {
              char warn[128];
              snprintf(warn, sizeof(warn), "Failed to encrypt %s, skipped", path.c_str());
              warnings.add(warn);
            }
          } else {
            // .hwmap: binary, bundled as kBackupBase64Prefix + base64. A map
            // that was not read whole is left out, never bundled cut short.
            const size_t prefixLen = strlen(kBackupBase64Prefix);
            const size_t encCap = prefixLen + (content.length() + 2) / 3 * 4 + 1;
            char* enc = (char*)ps_alloc(encCap, AllocPref::PreferPsram, "migrate.map64");
            size_t encLen = 0;
            if (enc && content.length() == fileSize &&
                mbedtls_base64_encode((unsigned char*)enc + prefixLen, encCap - prefixLen, &encLen,
                                      (const unsigned char*)content.c_str(), content.length()) == 0) {
              memcpy(enc, kBackupBase64Prefix, prefixLen);
              enc[prefixLen + encLen] = '\0';
              files[path] = enc;  // a char* value is copied into the document
            } else {
              char warn[128];
              snprintf(warn, sizeof(warn), "Failed to read or encode %s, skipped", path.c_str());
              warnings.add(warn);
            }
            free(enc);
          }
          if (omitFrom && !files[path].isNull()) keepBackupWithinRestoreLimit(*omitFrom, files, warnings, path);
        }
      }
    }
    entry.close();
  }
  dir.close();
}

// ============================================================================
// POST /api/backup - Authenticated, CORS-enabled
// ============================================================================

static esp_err_t handleBackup(httpd_req_t* req) {
  setCorsHeaders(req);

  DEBUG_HTTPF("[Backup] Request received from client");
  
  // Presence is useful for diagnosing migration clients; never copy or log
  // the credential-bearing header itself.
  size_t hdr_len = httpd_req_get_hdr_value_len(req, "Authorization");
  if (hdr_len > 0) {
    DEBUG_HTTPF("[Backup] Authorization header present (len=%u)", (unsigned)hdr_len);
  } else {
    DEBUG_HTTPF("[Backup] No Authorization header present");
  }

  // Authenticate
  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_HTTPF("[Backup] Auth context created, transport=%d", ctx.transport);
  if (!tgRequireAuth(ctx)) {
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) return ESP_OK;
  DEBUG_HTTPF("[Backup] Authentication successful, user=%s", ctx.user.c_str());

  // A backup carries every account, every user's settings, the TLS
  // certificates and the credential files: super admin only.
  if (!isSuperAdminUser(ctx.user)) {
    DEBUG_HTTPF("[Backup] Denied: user '%s' is not a super admin", ctx.user.c_str());
    sendJsonStatus(req, "403 Forbidden", "{\"error\":\"Super-admin access required\"}");
    return ESP_OK;
  }

  if (!filesystemReady) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"error\":\"Filesystem not ready\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  // Read POST body to get category selection
  char body[256] = {0};
  size_t received = 0;
  webRecvRequestBody(req, body, sizeof(body), &received);  // absent or unreadable: every category

  // Parse categories from body: { "categories": ["settings", "users", ...] }
  bool wantSettings = false, wantUsers = false, wantAutomations = false;
  bool wantEspNow = false, wantMaps = false, wantCerts = false;

  if (received > 0) {
    PSRAM_JSON_DOC(reqDoc);
    if (deserializeJson(reqDoc, body) == DeserializationError::Ok) {
      JsonArray cats = reqDoc["categories"].as<JsonArray>();
      for (JsonVariant cat : cats) {
        const char* c = cat.as<const char*>();
        if (!c) continue;
        if (strcmp(c, "settings") == 0) wantSettings = true;
        else if (strcmp(c, "users") == 0) wantUsers = true;
        else if (strcmp(c, "automations") == 0) wantAutomations = true;
        else if (strcmp(c, "espnow") == 0) wantEspNow = true;
        else if (strcmp(c, "maps") == 0) wantMaps = true;
        else if (strcmp(c, "certs") == 0) wantCerts = true;
      }
    }
  }

  // If no categories specified, include all
  if (!wantSettings && !wantUsers && !wantAutomations && !wantEspNow && !wantMaps && !wantCerts) {
    wantSettings = wantUsers = wantAutomations = wantEspNow = wantMaps = wantCerts = true;
  }

  // Build backup JSON document
  PSRAM_JSON_DOC(doc);

  doc["magic"] = "HWBACKUP";
  doc["formatVersion"] = kBackupFormatVersion;

  // When the backup was made: UTC epoch ms, and the same instant as text.
  // Null while the clock is not set. (Until 2026-11-22 this was "timestamp",
  // the uptime in ms as a string, which said nothing about when.)
  const int64_t createdAtEpochMs = Clock::epochMillisOrZero();
  char createdAtUtc[24];
  if (createdAtEpochMs > 0 &&
      Clock::formatIso8601Utc((time_t)(createdAtEpochMs / 1000), createdAtUtc, sizeof(createdAtUtc))) {
    doc["createdAtEpochMs"] = createdAtEpochMs;
    doc["createdAtUtc"] = createdAtUtc;
  } else {
    doc["createdAtEpochMs"] = nullptr;
    doc["createdAtUtc"] = nullptr;
  }

  // Device info
  JsonObject device = doc["device"].to<JsonObject>();
  device["hostname"] = netHostname();
  device["mac"] = SelfDevice::macString();
  device["fingerprint"] = getDeviceFingerprint();
  device["board"] = BOARD_NAME;
  device["firmwareVersion"] = SelfDevice::firmwareVersion();

  // Build system info for ip
  PSRAM_JSON_DOC(sysDoc);
  buildSystemInfoJson(sysDoc);
  if (!sysDoc["net"].isNull()) {
    device["ip"] = sysDoc["net"]["ip"].as<String>();
  }

  // Files, warnings, and encrypted field tracking
  JsonObject files = doc["files"].to<JsonObject>();
  JsonArray warnings = doc["warnings"].to<JsonArray>();
  JsonArray encFields = doc["encryptedFields"].to<JsonArray>();

  if (wantSettings) {
    addFileToBackup(files, warnings, HW1_SETTINGS_JSON_PATH);
    addFileToBackup(files, warnings, HW1_DEBUG_JSON_PATH);  // debug flags live in their own file now — bundle with "settings"
    // G-31: the device notification policy (per-kind levels) is configuration
    // too. A device that never changed a level has no file: no warning then.
    if (VFS::existsGuarded(HW1_NOTIFICATIONS_JSON_PATH, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "migration.backup")))
      addFileToBackup(files, warnings, HW1_NOTIFICATIONS_JSON_PATH);
  }
  if (wantUsers) {
    addFileToBackup(files, warnings, HW1_USERS_JSON_PATH);
    addFileToBackup(files, warnings, HW1_BOOT_ANCHORS_JSON_PATH);  // so pending-user timestamps stay resolvable after restore
    addDirectoryToBackup(files, warnings, HW1_USER_SETTINGS_DIR, ctx);
  }
  if (wantAutomations) addFileToBackup(files, warnings, HW1_AUTOMATIONS_JSON_PATH);
  if (wantEspNow) {
    addFileToBackup(files, warnings, HW1_ESPNOW_DEVICES_JSON_PATH);
  }
  if (wantCerts) addDirectoryToBackup(files, warnings, "/system/certs", ctx);
  // Maps go last and are the one category trimmed to fit the restore limit.
  if (wantMaps) addDirectoryToBackup(files, warnings, kMapsDir, ctx, &doc);

  // Discover secrets from actual bundled content (sealed values + user password records)
  collectEncryptedFieldsFromFiles(files, encFields);

  // Serialize and send
  httpd_resp_set_type(req, "application/json");

  // A bundle that lost data to memory, or that /api/restore would refuse, is
  // not sent at all.
  if (doc.overflowed()) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_send(req, "{\"error\":\"Backup did not fit in memory; select fewer categories\"}",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  const size_t jsonLen = measureJson(doc);
  if (jsonLen > kMigrationPayloadMax) {
    httpd_resp_set_status(req, "413 Payload Too Large");
    httpd_resp_send(req, "{\"error\":\"Backup exceeds the 512 KB restore limit; select fewer categories\"}",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  char* buf = (char*)ps_alloc(jsonLen + 1, AllocPref::PreferPsram, "migrate.backup");
  if (!buf) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_send(req, "{\"error\":\"Out of memory\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  serializeJson(doc, buf, jsonLen + 1);
  httpd_resp_send(req, buf, jsonLen);
  free(buf);

  // Bundle built and sent — record which categories went out.
  {
    char catBuf[48];
    if (wantSettings && wantUsers && wantAutomations && wantEspNow && wantMaps && wantCerts) {
      strlcpy(catBuf, "all", sizeof(catBuf));
    } else {
      snprintf(catBuf, sizeof(catBuf), "%s%s%s%s%s%s",
               wantSettings ? "settings," : "",
               wantUsers ? "users," : "",
               wantAutomations ? "automations," : "",
               wantEspNow ? "espnow," : "",
               wantMaps ? "maps," : "",
               wantCerts ? "certs," : "");
      size_t l = strlen(catBuf);
      if (l > 0 && catBuf[l - 1] == ',') catBuf[l - 1] = '\0';
    }
    systemEventPost(SYSEVT_BACKUP_CREATED, catBuf, "device config exported");
  }

  return ESP_OK;
}

#endif // ENABLE_HTTP_SERVER  (end of backup-export block)

// ============================================================================
// POST /api/restore - Unauthenticated staging, CORS-enabled, triple-gated
// Flash writes happen only after OLED/serial confirm (applyStagedMigrationRestore).
// ============================================================================

static char* sStagedRestoreBuf = nullptr;
static size_t sStagedRestoreLen = 0;
static bool sStagedRestoreCompatible = true;
static volatile bool sRestoreAwaitingConfirm = false;

// What the operator is shown before accepting a staged bundle. Hostname and
// board are the bundle's own claims (anyone on the LAN can write them); the
// size and SHA-256 prefix describe the bytes this device actually received.
// The source is "this device" only when the bundle carries a fingerprint and
// it matched this board; a bundle without one is restored like another
// device's, without accounts or certificates.
enum class StagedRestoreSource : uint8_t { ThisDevice, OtherDevice, NoFingerprint };
struct StagedRestoreSummary {
  char host[33];
  char board[33];
  char sha8[9];
  size_t bytes;
  StagedRestoreSource source;
  bool hasForceKey;    // the body carries "force", which /api/backup never writes
};
static StagedRestoreSummary sStagedSummary = {};

// The bundle's "formatVersion" against kBackupFormatVersion. No field is
// format 1 (bundles exported before restore checked it); a whole number up to
// this firmware's is supported; a newer one, or a value that is not a whole
// number, is refused before anything is staged. *version gets the bundle's
// format (0 when it is not a whole number).
enum class BackupFormatCheck : uint8_t { Supported, Newer, Invalid };
static BackupFormatCheck checkBackupFormat(JsonVariantConst bundle, uint32_t* version) {
  JsonVariantConst field = bundle["formatVersion"];
  uint32_t found = 1;
  BackupFormatCheck result = BackupFormatCheck::Supported;
  if (!field.isNull()) {
    if (!field.is<uint32_t>()) {
      found = 0;
      result = BackupFormatCheck::Invalid;
    } else {
      found = field.as<uint32_t>();
      if (found > kBackupFormatVersion) result = BackupFormatCheck::Newer;
    }
  }
  if (version) *version = found;
  return result;
}

bool migrationRestoreAwaitingConfirm() {
  return sRestoreAwaitingConfirm;
}

void discardStagedMigrationRestore() {
  // Free and clear everything before the flag, in program order. /api/restore
  // refuses while the flag is set. The flag is a plain volatile, so this is not
  // a cross-core memory-ordering guarantee.
  char* buf = sStagedRestoreBuf;
  sStagedRestoreBuf = nullptr;
  sStagedRestoreLen = 0;
  sStagedRestoreCompatible = true;
  sStagedSummary = StagedRestoreSummary{};
  if (buf) free(buf);
  sRestoreAwaitingConfirm = false;
}

// Printable ASCII only (the claims are shown on a serial terminal), truncated.
static void copyBundleClaim(char* out, size_t cap, const char* in) {
  size_t n = 0;
  for (; in && *in && n + 1 < cap; ++in) {
    const unsigned char c = (unsigned char)*in;
    out[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
  }
  out[n] = '\0';
  if (n == 0) snprintf(out, cap, "unknown");
}

// Takes ownership of buf. compatible is handleRestore's fingerprint verdict;
// bundle is the parsed body. The flag is set last in program order (a plain
// volatile store, not a release barrier).
static void stageMigrationRestore(char* buf, size_t len, bool compatible, JsonVariantConst bundle) {
  discardStagedMigrationRestore();  // clear any stale state
  JsonVariantConst device = bundle["device"];
  StagedRestoreSummary summary = {};
  copyBundleClaim(summary.host, sizeof(summary.host), device["hostname"].as<const char*>());
  copyBundleClaim(summary.board, sizeof(summary.board), device["board"].as<const char*>());
  unsigned char digest[32] = {};
  if (mbedtls_sha256((const unsigned char*)buf, len, digest, 0) == 0) {
    snprintf(summary.sha8, sizeof(summary.sha8), "%02x%02x%02x%02x",
             digest[0], digest[1], digest[2], digest[3]);
  } else {
    snprintf(summary.sha8, sizeof(summary.sha8), "--------");
  }
  summary.bytes = len;
  const char* fingerprint = device["fingerprint"].as<const char*>();
  summary.source = (!fingerprint || !*fingerprint) ? StagedRestoreSource::NoFingerprint
                   : compatible                    ? StagedRestoreSource::ThisDevice
                                                   : StagedRestoreSource::OtherDevice;
  summary.hasForceKey = !bundle["force"].isNull();
  sStagedSummary = summary;
  sStagedRestoreBuf = buf;
  sStagedRestoreLen = len;
  sStagedRestoreCompatible = compatible;
  sRestoreAwaitingConfirm = true;
}

static const char* stagedSourceText(const StagedRestoreSummary& s) {
  switch (s.source) {
    case StagedRestoreSource::ThisDevice: return "this device";
    case StagedRestoreSource::OtherDevice: return "other device (credentials skipped)";
    case StagedRestoreSource::NoFingerprint: break;
  }
  return "no fingerprint: accounts and certificates will not be restored";
}

String migrationStagedSummary() {
  if (!sRestoreAwaitingConfirm) return String("");
  const StagedRestoreSummary& s = sStagedSummary;
  char line[192];
  snprintf(line, sizeof(line), "from %s [%s], %u bytes, sha256 %s..., %s", s.host, s.board,
           (unsigned)s.bytes, s.sha8, stagedSourceText(s));
  return String(line);
}

String migrationStagedCheckAdvice() {
  if (!sRestoreAwaitingConfirm) return String("");
  if (sStagedSummary.hasForceKey) {
    // A forced (cross-device) upload is the backup file with "force" added, so
    // its bytes can never match the file on disk.
    return String("Size and SHA-256 cover the upload, which added a force flag, so they "
                  "will not match your file. Check the source and board.");
  }
  return String("Check the source and board. If the file was sent unchanged, size and "
                "SHA-256 match `wc -c` and `shasum -a 256` of it.");
}

String migrationStagedOledPrompt() {
  if (!sRestoreAwaitingConfirm) return String("");
  const StagedRestoreSummary& s = sStagedSummary;
  const char* source = s.source == StagedRestoreSource::ThisDevice    ? "this dev"
                       : s.source == StagedRestoreSource::OtherDevice ? "other dev"
                                                                      : "unverified";
  // getOledYesNoPrompt shows three 21-character lines above Yes/No in
  // landscape; portrait rewraps the text at its own width.
  char text[72];
  snprintf(text, sizeof(text), "Apply %.14s?\n%uB sha %s\n%s, reboots", s.host, (unsigned)s.bytes, s.sha8,
           source);
  return String(text);
}

static String restoreStagingPath(const String& dest) {
  String staging(dest);
  staging += ".restore.tmp";
  return staging;
}

// Puts the bytes of a bundled .hwmap (kBackupBase64Prefix + base64 text) in
// out. False for any other value: a map is never taken as raw text, which
// would end at its first NUL byte.
static bool decodeBundledMap(JsonVariantConst value, String& out) {
  const JsonString text = value.as<JsonString>();
  const size_t prefixLen = strlen(kBackupBase64Prefix);
  if (!text.c_str() || text.size() <= prefixLen ||
      strncmp(text.c_str(), kBackupBase64Prefix, prefixLen) != 0) {
    return false;
  }
  const size_t b64Len = text.size() - prefixLen;
  const size_t binCap = b64Len / 4 * 3 + 3;
  unsigned char* bin = (unsigned char*)ps_alloc(binCap, AllocPref::PreferPsram, "migrate.map64");
  if (!bin) return false;
  size_t binLen = 0;
  const bool ok = mbedtls_base64_decode(bin, binCap, &binLen,
                                        (const unsigned char*)text.c_str() + prefixLen, b64Len) == 0 &&
                  binLen > 0 && out.concat((const char*)bin, (unsigned int)binLen);
  free(bin);
  return ok;
}

// Apply a validated HWBACKUP JsonDocument to flash. Used by applyStagedMigrationRestore.
// True only when every file was written and moved into place.
// A bundle may only restore what a backup emits: the fixed /system state
// files, the per-user settings folder, the TLS certificate folder and the
// map tree. Anything else is refused before it is staged, by name.
static bool restorePathAllowed(const String& path) {
  const char* p = path.c_str();
  static const char* const kExact[] = { HW1_SETTINGS_JSON_PATH, HW1_DEBUG_JSON_PATH, HW1_USERS_JSON_PATH,
                                        HW1_BOOT_ANCHORS_JSON_PATH, HW1_AUTOMATIONS_JSON_PATH,
                                        HW1_ESPNOW_DEVICES_JSON_PATH, HW1_NOTIFICATIONS_JSON_PATH };
  for (const char* exact : kExact) if (strcmp(p, exact) == 0) return true;
  static const char* const kTrees[] = { HW1_USER_SETTINGS_DIR, "/system/certs", kMapsDir };
  for (const char* tree : kTrees) {
    const size_t n = strlen(tree);
    if (strncmp(p, tree, n) == 0 && p[n] == '/' && p[n + 1] != '\0') {
      // The backup only bundles certificate files from the certs folder.
      return strcmp(tree, "/system/certs") != 0 || isCertFile(path);
    }
  }
  return false;
}

// trusted: the restore writes the device's own state files as the system
// identity, confined to the tree the destination lives in (/maps for map
// files, /system for everything else); the ".restore.tmp" staging sibling
// and the parent directory share that tree.
static AuthContext restoreAuthFor(const String& destination) {
  const bool maps = strncmp(destination.c_str(), "/maps/", 6) == 0;
  return VFS::systemAuth(maps ? VFS::Scopes::MAPS : VFS::Scopes::SYSTEM_STATE, "migration.restore");
}

// A restored roster must name at least one super admin: account 1 is the
// device owner and only a super admin can manage the others (owner decision
// 1.0). The Migration Tool asks for one when a backup has none; a bundle that
// still has none is refused here, not repaired. Exact, case-sensitive role
// text, as the command gate reads it. Every name must also pass the public
// username rule exactly as stored (untrimmed): the restore is the one way
// into the roster that skips account creation, and the web pages print the
// name. False with `why` set when the roster is refused.
static bool restoredRosterValid(const String& json, const char** why) {
  *why = "does not parse";
  PSRAM_JSON_DOC(roster);
  if (deserializeJson(roster, json) || roster.overflowed()) return false;
  bool haveSuperAdmin = false;
  for (JsonObjectConst account : roster["users"].as<JsonArrayConst>()) {
    const String name = account["username"] | "";
    String trimmed = name;
    trimmed.trim();
    if (trimmed != name || !isValidPublicUsername(name)) {
      *why = "has an account name outside the username rule (letters, digits, . _ -; no reserved names)";
      return false;
    }
    if (strcmp(account["role"] | "", kRoleSuperAdmin) == 0) haveSuperAdmin = true;
  }
  *why = "has no superadmin account";
  return haveSuperAdmin;
}

// A restored automation runs as its createdBy owner. "system" is the trusted
// internal identity (the command gate admits it outright), so a bundle naming
// it is refused; the other reserved names (AuthBypass, bond-admin) come back
// disabled. A step that takes a password or other secret refuses the file,
// as `automation add` refuses it: the restore writes the file without that
// command. So do more than kAutomationsMax automations and a step longer than
// a command line. False with `why` set when the file is refused.
static bool vetRestoredAutomations(String& content, const char** why) {
  PSRAM_JSON_DOC(autos);
  if (deserializeJson(autos, content) || autos.overflowed()) {
    *why = "does not parse";
    return false;
  }
  int disabled = 0;
  JsonArray list = autos["automations"].as<JsonArray>();
  static_assert(kAutomationsMax == 64, "the refusal below names the limit");
  if (list.size() > (size_t)kAutomationsMax) {
    *why = "holds more automations than a device keeps (64)";
    return false;
  }
  for (JsonObject a : list) {
    String owner = a["createdBy"] | "";
    owner.trim();
    if (strcasecmp(owner.c_str(), kSystemUser) == 0) {
      *why = "has an automation owned by the internal system identity";
      return false;
    }
    JsonArrayConst steps = a["commands"].as<JsonArrayConst>();
    // A step longer than a command line was never saved by `automation add`;
    // refusing it first keeps the check's cost bounded on the setup task.
    auto stepRefused = [](JsonVariantConst step) {
      if (!step.is<const char*>()) return false;
      const char* text = step.as<const char*>();
      return strlen(text) > CMD_INPUT_MAX || automationStepsSecretRefusal(String(text));
    };
    const JsonVariantConst command = a["command"];
    bool secret = stepRefused(command);
    for (JsonVariantConst step : steps) {
      if (secret) break;
      secret = stepRefused(step);
    }
    if (secret) {
      *why = "has an automation step that takes a password or other secret, nests too deep "
             "or is longer than a command line";
      return false;
    }
    if (isReservedUsername(owner) && (a["enabled"] | true)) {
      a["enabled"] = false;
      disabled++;
    }
  }
  if (disabled > 0) {
    content = "";
    serializeJsonPretty(autos, content);
    WARN_STORAGEF("[migrate] %d automation(s) owned by a reserved name were restored disabled",
                  disabled);
  }
  return true;
}

static bool writeRestoreFilesFromDoc(JsonDocument& doc, bool compatible,
                                     int* outWritten, int* outErrored) {
  const AuthContext restoreAuth = restoreAuthFor(HW1_SETTINGS_JSON_PATH);  // /system state
  // Cross-device restore: preserve the WiFi network the user entered during Import.
  // The source device's wifiNetworks (under network.wifi.networks) carry passwords
  // encrypted with the source's device key and won't decrypt here, so we keep THIS
  // device's current creds instead of overwriting them with useless ones.
  PSRAM_JSON_DOC(deviceSettingsDoc);
  bool haveDeviceWifi = false;
  if (!compatible) {
    String curSettings;
    if (readText(HW1_SETTINGS_JSON_PATH, curSettings, restoreAuth)) {
      DeserializationError derr = deserializeJson(deviceSettingsDoc, curSettings);
      if (derr) {
        // Falling through with haveDeviceWifi == false keeps the SOURCE device's
        // wifiNetworks — encrypted with the SOURCE device's key, so useless here —
        // and silently discards the credentials the user just entered. Abort
        // instead; the import is restartable, a lost WiFi config is not.
        ERROR_STORAGEF("[migrate] local %s is unreadable (%s) - aborting restore rather than "
                       "discarding this device's WiFi credentials",
                       HW1_SETTINGS_JSON_PATH, derr.c_str());
        systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, HW1_SETTINGS_JSON_PATH,
                        "unreadable at migration restore");
        if (outWritten) *outWritten = 0;
        if (outErrored) *outErrored = 0;
        return false;   // caller reports the failure to the client
      }
      if (deviceSettingsDoc[hw1wifijson::kParent][hw1wifijson::kSection][hw1wifijson::kNetworks].is<JsonArray>()) {
        haveDeviceWifi = true;
      }
    }
  }

  JsonObject files = doc["files"].as<JsonObject>();
  int filesWritten = 0;
  int filesErrored = 0;
  // Every file is written to "<path>.restore.tmp" first. Destinations are
  // replaced only after all staged writes succeeded, so a failed write leaves
  // the device's files untouched; boot cleanup removes stray staging files.
  std::vector<String> staged;  // destination paths with a complete staging file
  String failedStage;          // staging file of the write that failed, if any

  for (JsonPair kv : files) {
    if (filesErrored > 0) break;  // the restore is already refused
    const char* path = kv.key().c_str();
    if (!path || path[0] != '/') {
      filesErrored++;
      continue;
    }

    String pathStr = String(path);
    if (!restorePathAllowed(pathStr)) {
      ERROR_STORAGEF("[migrate] bundle names %s, which a backup never contains - restore refused", path);
      filesErrored++;
      continue;
    }

    // Not this device: skip the accounts and the whole certificate folder, so
    // the bundle cannot plant a trusted CA or key either.
    if (!compatible) {
      if (pathStr.startsWith("/system/users/") || pathStr.startsWith("/system/certs/")) {
        continue;
      }
    }

    int lastSlash = pathStr.lastIndexOf('/');
    if (lastSlash > 0) {
      String dir = pathStr.substring(0, lastSlash);
      VFS::mkdirGuarded(dir, restoreAuthFor(pathStr));
    }

    String content;
    if (pathStr.endsWith(".hwmap")) {
      if (!decodeBundledMap(kv.value(), content)) {
        ERROR_STORAGEF("[migrate] %s is not a base64-encoded map - restore refused. Export the backup "
                       "again with this firmware, or leave the map out of the import.", path);
        filesErrored++;
        continue;
      }
    } else if (!compatible && !kv.value().is<const char*>()) {
      PSRAM_JSON_DOC(mergedDoc);
      mergedDoc.set(kv.value());
      stripAesCiphertextValues(mergedDoc.as<JsonVariant>());
      if (haveDeviceWifi && pathStr == HW1_SETTINGS_JSON_PATH) {
        using namespace hw1wifijson;  // network.wifi keys, owned with the wifi settings rows
        mergedDoc[kParent][kSection][kNetworks] = deviceSettingsDoc[kParent][kSection][kNetworks];
        // Force this device back online after a cross-device restore. Both
        // WiFi switches have to be on or the guarantee is hollow: autoStart
        // (connect at boot) and autoReconnect (keep trying after a drop). The
        // names come from the rows' owner, so a rename cannot leave them behind.
        mergedDoc[kParent][kSection][kAutoStart]     = true;
        mergedDoc[kParent][kSection][kAutoReconnect] = true;
      }
      serializeJsonPretty(mergedDoc, content);
    } else if (kv.value().is<const char*>()) {
      content = kv.value().as<String>();
    } else {
      serializeJsonPretty(kv.value(), content);
    }

    if (compatible && isCertFile(pathStr)) {
      // A backup always seals certificates with this device's key; plain
      // content would let a hand-edited bundle plant a CA or the HTTPS key.
      if (!isDeviceCipherText(content)) {
        ERROR_STORAGEF("[migrate] %s is not sealed by this device - restore refused",
                       logSafeField(pathStr).c_str());
        filesErrored++;
        continue;
      }
      String decrypted = decryptString(content);
      if (decrypted.length() > 0) {
        content = decrypted;
      } else {
        filesErrored++;
        continue;
      }
    }

    const char* why = "";
    if (pathStr == HW1_USERS_JSON_PATH && !restoredRosterValid(content, &why)) {
      ERROR_STORAGEF("[migrate] the backup's users.json %s - restore refused. "
                     "Fix the accounts in the Migration Tool and export again.", why);
      filesErrored++;
      continue;
    }

    if (pathStr == HW1_AUTOMATIONS_JSON_PATH && !vetRestoredAutomations(content, &why)) {
      ERROR_STORAGEF("[migrate] the backup's automations file %s - restore refused", why);
      filesErrored++;
      continue;
    }

    if (writeText(restoreStagingPath(pathStr).c_str(), content, restoreAuthFor(pathStr))) {
      staged.push_back(pathStr);
    } else {
      failedStage = restoreStagingPath(pathStr);
      filesErrored++;
    }
  }

  if (!compatible && filesErrored == 0) {
    // Next boot: streamlined credential-only flow (admin login), not full FTS menu.
    const String marker(PENDING_CRED_SETUP_FILE);
    if (writeText(restoreStagingPath(marker).c_str(), "1", restoreAuth)) {
      staged.push_back(marker);
    } else {
      failedStage = restoreStagingPath(marker);
      filesErrored++;
    }
  }

  {
    FsLockGuard guard("migration.restore.promote");
    if (filesErrored == 0) {
      // users.json last: until it is in place the device still boots into setup.
      for (int pass = 0; pass < 2 && filesErrored == 0; ++pass) {
        for (const String& dest : staged) {
          if ((dest == HW1_USERS_JSON_PATH) != (pass == 1)) continue;
          if (!VFS::renameGuarded(restoreStagingPath(dest), dest, restoreAuthFor(dest))) {
            ERROR_STORAGEF("[migrate] could not move the restored %s into place", dest.c_str());
            filesErrored++;
            break;
          }
          if (dest != PENDING_CRED_SETUP_FILE) filesWritten++;
        }
      }
    }
    // Drop whatever is still staged (all of it when a write failed).
    for (const String& dest : staged) {
      const String stagingPath = restoreStagingPath(dest);
      const AuthContext auth = restoreAuthFor(dest);
      if (VFS::existsGuarded(stagingPath, auth)) VFS::removeGuarded(stagingPath, auth);
    }
    if (failedStage.length()) VFS::removeGuarded(failedStage, restoreAuthFor(failedStage));
  }

  if (outWritten) *outWritten = filesWritten;
  if (outErrored) *outErrored = filesErrored;
  return filesErrored == 0;
}

// The key of the device settings row that holds gSettings.espnowDeviceName.
static const char* deviceNameJsonKey() {
  for (size_t i = 0; i < deviceSettingsModule.count; ++i) {
    if (deviceSettingsModule.entries[i].valuePtr == &gSettings.espnowDeviceName) {
      return deviceSettingsModule.entries[i].jsonKey;
    }
  }
  return nullptr;
}

// The object at a dotted section path ("system.device") inside `root`, each
// level created when `create` is set; a null variant on a miss.
static JsonVariant settingsSectionIn(JsonVariant root, const char* path, bool create) {
  JsonVariant cur = root;
  for (const char* seg = path; seg && *seg;) {
    const char* dot = strchr(seg, '.');
    const size_t len = dot ? (size_t)(dot - seg) : strlen(seg);
    char key[32];
    if (len == 0 || len >= sizeof(key)) return JsonVariant();
    memcpy(key, seg, len);
    key[len] = '\0';
    JsonVariant next = cur[key];
    if (!next.is<JsonObject>()) {
      if (!create) return JsonVariant();
      next = cur[key].to<JsonObject>();
    }
    cur = next;
    seg = dot ? dot + 1 : nullptr;
  }
  return cur;
}

// The bundle's settings.json as an object: a file exported as text is parsed
// into `scratch`. Null when it is absent or not a JSON object.
static JsonVariant bundledSettingsObject(JsonDocument& doc, JsonDocument& scratch) {
  JsonVariant entry = doc["files"][HW1_SETTINGS_JSON_PATH];
  if (entry.is<const char*>()) {
    if (deserializeJson(scratch, entry.as<const char*>())) return JsonVariant();
    entry = scratch.as<JsonVariant>();
  }
  return entry.is<JsonObject>() ? entry : JsonVariant();
}

bool migrationStagedDeviceNameSet(bool* hasSettings) {
  if (hasSettings) *hasSettings = false;
  if (!sRestoreAwaitingConfirm || !sStagedRestoreBuf || sStagedRestoreLen == 0) return false;
  PSRAM_JSON_DOC(filter);
  filter["files"][HW1_SETTINGS_JSON_PATH] = true;
  PSRAM_JSON_DOC(doc);
  if (deserializeJson(doc, (const char*)sStagedRestoreBuf, sStagedRestoreLen,
                      DeserializationOption::Filter(filter))) {
    return false;
  }
  if (doc["files"][HW1_SETTINGS_JSON_PATH].isNull()) return false;
  if (hasSettings) *hasSettings = true;
  PSRAM_JSON_DOC(scratch);
  const char* key = deviceNameJsonKey();
  JsonVariant section = settingsSectionIn(bundledSettingsObject(doc, scratch), deviceSettingsModule.jsonSection, false);
  return key && !section.isNull() && devicename::valid(section[key] | "");
}

// Writes `name` into the bundle's settings.json, where the settings loader reads it.
static bool putBundledDeviceName(JsonDocument& doc, const char* name) {
  const char* key = deviceNameJsonKey();
  PSRAM_JSON_DOC(scratch);
  JsonVariant settings = bundledSettingsObject(doc, scratch);
  if (!key || settings.isNull()) return false;
  JsonVariant section = settingsSectionIn(settings, deviceSettingsModule.jsonSection, true);
  if (section.isNull()) return false;
  section[key] = String(name);
  // A file bundled as text was parsed into scratch; it goes back as an object.
  if (!doc["files"][HW1_SETTINGS_JSON_PATH].is<JsonObject>()) {
    doc["files"][HW1_SETTINGS_JSON_PATH] = scratch.as<JsonVariantConst>();
  }
  return !doc.overflowed() && !scratch.overflowed();
}

bool applyStagedMigrationRestore(const char* deviceName) {
  if (!sRestoreAwaitingConfirm || !sStagedRestoreBuf || sStagedRestoreLen == 0) {
    return false;
  }

  PSRAM_JSON_DOC(doc);
  DeserializationError err = deserializeJson(doc, sStagedRestoreBuf, sStagedRestoreLen);
  if (err) {
    DEBUG_HTTPF("[Restore] Staged payload re-parse failed: %s", err.c_str());
    discardStagedMigrationRestore();
    return false;
  }
  if (deviceName && deviceName[0] && !putBundledDeviceName(doc, deviceName)) {
    broadcastOutput("Error: the device name could not be added to the backup's settings.");
    discardStagedMigrationRestore();
    return false;
  }

  const bool compatible = sStagedRestoreCompatible;
  int filesWritten = 0;
  int filesErrored = 0;
  bool ok = writeRestoreFilesFromDoc(doc, compatible, &filesWritten, &filesErrored);

  discardStagedMigrationRestore();

  if (!ok) {
    if (filesWritten == 0) {
      broadcastOutput("Restore failed; nothing was replaced.");
    } else {
      char failBuf[96];
      snprintf(failBuf, sizeof(failBuf), "Restore failed after replacing %d file(s); setup continues.", filesWritten);
      broadcastOutput(failBuf);
    }
    return false;
  }

  gAcceptingRestore = false;
  gRestoreComplete = true;

  char detBuf[80];
  snprintf(detBuf, sizeof(detBuf), "%d file(s) written, %d errored%s",
           filesWritten, filesErrored, compatible ? "" : " (cross-device)");
  systemEventPost(SYSEVT_BACKUP_RESTORED, "all", detBuf);
  broadcastOutput(String("Restore applied: ") + detBuf);
  return true;
}

// The per-Import restore code: made each time Import from Backup starts (or on
// 'newcode' at the serial console), shown
// on serial and the OLED next to the IP, and sent by the Migration Tool as
// X-HW1-Restore-Code. The device has no accounts yet, so this is what keeps
// anyone else on the network from staging a backup. A wrong code costs a
// second; after kRestoreCodeMaxFailures the upload closes until a new code is
// made. Counted on the one restore httpd task; a new code comes from the setup
// task, and a request that races it just fails once.
static char sRestoreCode[9] = {0};
static uint8_t sRestoreCodeFailures = 0;
static constexpr uint8_t kRestoreCodeMaxFailures = 10;

static void makeRestoreCode() {
  snprintf(sRestoreCode, sizeof(sRestoreCode), "%08lu",
           (unsigned long)(esp_random() % 100000000UL));
  sRestoreCodeFailures = 0;
}

const char* migrationRestoreCode() { return sRestoreCode; }
bool migrationRestoreCodeLocked() { return sRestoreCodeFailures >= kRestoreCodeMaxFailures; }
void migrationNewRestoreCode() { makeRestoreCode(); }

static bool restoreCodeMatches(httpd_req_t* req) {
  if (sRestoreCode[0] == '\0') return false;
  char given[9] = {0};
  if (httpd_req_get_hdr_value_len(req, "X-HW1-Restore-Code") != 8 ||
      httpd_req_get_hdr_value_str(req, "X-HW1-Restore-Code", given, sizeof(given)) != ESP_OK) {
    return false;
  }
  uint8_t diff = 0;  // every byte compared: the time does not tell how many matched
  for (int i = 0; i < 8; i++) diff |= (uint8_t)(given[i] ^ sRestoreCode[i]);
  return diff == 0;
}

static esp_err_t handleRestore(httpd_req_t* req) {
  setCorsHeaders(req);

  // Gate 2: Check that we're actually accepting restores
  if (gFirstTimeSetupState != SETUP_IN_PROGRESS || !gAcceptingRestore) {
    sendJsonStatus(req, "403 Forbidden", "{\"error\":\"Restore not available. Device must be in first-time setup with Import from Backup selected.\"}");
    return ESP_OK;
  }

  // Before anything is read or staged.
  if (sRestoreCodeFailures >= kRestoreCodeMaxFailures) {
    sendJsonStatus(req, "403 Forbidden",
                   "{\"error\":\"Too many wrong restore codes. The device needs a new code "
                   "before it takes a backup.\",\"restoreCodeLocked\":true}");
    return ESP_OK;
  }
  if (!restoreCodeMatches(req)) {
    sRestoreCodeFailures++;
    vTaskDelay(pdMS_TO_TICKS(1000));
    if (sRestoreCodeFailures >= kRestoreCodeMaxFailures) {
      broadcastOutput("Too many wrong restore codes: backup upload closed. Type 'newcode' on "
                      "serial for a new code, or go back and choose Import from Backup again.");
      sendJsonStatus(req, "403 Forbidden",
                     "{\"error\":\"Too many wrong restore codes. The device needs a new code "
                     "before it takes a backup.\",\"restoreCodeLocked\":true}");
      return ESP_OK;
    }
    broadcastOutput("Backup upload refused: wrong or missing restore code.");
    sendJsonStatus(req, "401 Unauthorized",
                   "{\"error\":\"Wrong or missing restore code. Enter the 8-digit code the "
                   "device shows.\",\"restoreCodeRequired\":true}");
    return ESP_OK;
  }

  if (sRestoreAwaitingConfirm) {
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req,
      "{\"error\":\"Confirm pending\",\"pendingConfirm\":true,"
      "\"message\":\"A backup is already staged. Confirm or cancel on the device "
      "(OLED or serial) before sending another.\"}",
      HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  if (!filesystemReady) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, "{\"error\":\"Filesystem not ready\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  // Read POST body (backup payload can be large)
  if (req->content_len == 0 || req->content_len > kMigrationPayloadMax) {
    sendJsonStatus(req, "400 Bad Request", "{\"error\":\"Invalid payload size\"}");
    return ESP_OK;
  }

  // Allocate buffer for the payload (prefer PSRAM) — kept until confirm/discard.
  // PreferPsram already falls back to internal DRAM, and routes that fallback
  // through the shared counter instead of dropping it silently.
  char* buf = (char*)ps_calloc(req->content_len + 1, 1, AllocPref::PreferPsram,
                               "migrate.payload");
  if (!buf) {
    sendJsonStatus(req, "500 Internal Server Error", "{\"error\":\"Out of memory\"}");
    return ESP_OK;
  }

  int totalReceived = 0;
  const WebRecvPace pace;
  while (totalReceived < (int)req->content_len) {
    int ret = httpd_req_recv(req, buf + totalReceived, req->content_len - totalReceived);
    if (ret > 0) totalReceived += ret;
    if (ret <= 0 || (totalReceived < (int)req->content_len && pace.tooSlow(totalReceived))) {
      free(buf);
      sendJsonStatus(req, "400 Bad Request", "{\"error\":\"Failed to receive payload\"}");
      return ESP_OK;
    }
  }
  buf[totalReceived] = '\0';

  // Validate without writing — parse a temporary doc, keep raw buffer staged
  PSRAM_JSON_DOC(doc);
  DeserializationError err = deserializeJson(doc, buf, totalReceived);
  if (err) {
    free(buf);
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    char errMsg[128];
    snprintf(errMsg, sizeof(errMsg), "{\"error\":\"Invalid JSON: %s\"}", err.c_str());
    httpd_resp_send(req, errMsg, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  const char* magic = doc["magic"];
  if (!magic || strcmp(magic, "HWBACKUP") != 0) {
    free(buf);
    sendJsonStatus(req, "400 Bad Request", "{\"error\":\"Not a valid HWBACKUP file\"}");
    return ESP_OK;
  }

  // A newer bundle format is refused before anything is staged.
  uint32_t bundleFormat = 0;
  const BackupFormatCheck format = checkBackupFormat(doc.as<JsonVariantConst>(), &bundleFormat);
  if (format != BackupFormatCheck::Supported) {
    free(buf);
    char reply[256];
    if (format == BackupFormatCheck::Newer) {
      BROADCAST_PRINTF("Backup refused: format %lu is newer than this firmware reads (%lu). "
                       "Nothing was staged. Update the firmware, then import again.",
                       (unsigned long)bundleFormat, (unsigned long)kBackupFormatVersion);
      snprintf(reply, sizeof(reply),
               "{\"error\":\"Backup format too new\",\"formatVersion\":%lu,\"supported\":%lu,"
               "\"message\":\"This backup was made by newer firmware. Update this device's "
               "firmware, then import again.\"}",
               (unsigned long)bundleFormat, (unsigned long)kBackupFormatVersion);
    } else {
      broadcastOutput("Backup refused: its formatVersion is not a whole number. Nothing was staged.");
      snprintf(reply, sizeof(reply),
               "{\"error\":\"Invalid backup formatVersion\",\"supported\":%lu}",
               (unsigned long)kBackupFormatVersion);
    }
    sendJsonStatus(req, "400 Bad Request", reply);
    return ESP_OK;
  }

  // Only a fingerprint matching this board's makes the bundle "this device";
  // a bundle without one is handled like another device's.
  const char* backupFingerprint = doc["device"]["fingerprint"];
  const bool hasFingerprint = backupFingerprint && backupFingerprint[0];
  const bool compatible = hasFingerprint && getDeviceFingerprint() == backupFingerprint;

  bool forceRestore = doc["force"] | false;

  if (!compatible && !forceRestore) {
    free(buf);
    httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_set_type(req, "application/json");
    const char* resp = hasFingerprint
      ? "{\"error\":\"Device mismatch\","
        "\"compatible\":false,"
        "\"reason\":\"different_device\","
        "\"message\":\"This backup was created on a different device. "
        "User passwords and encrypted WiFi credentials will not work. "
        "You can force restore of non-sensitive data (settings, automations, maps). "
        "After reboot you will need to create new login credentials.\"}"
      : "{\"error\":\"Device mismatch\","
        "\"compatible\":false,"
        "\"reason\":\"no_fingerprint\","
        "\"message\":\"This backup has no device fingerprint, so it cannot be matched to this device. "
        "Accounts and certificates will not be restored. "
        "You can force restore of non-sensitive data (settings, automations, maps). "
        "After reboot you will need to create new login credentials.\"}";
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  // Stage for on-device confirm (OLED / serial). Do not touch flash yet.
  stageMigrationRestore(buf, (size_t)totalReceived, compatible, doc.as<JsonVariantConst>());

  broadcastOutput("");
  broadcastOutput("========================================");
  broadcastOutput("  BACKUP RECEIVED — CONFIRM ON DEVICE");
  broadcastOutput("========================================");
  broadcastOutput(compatible       ? "Same-device backup staged. Confirm to write files and reboot."
                  : hasFingerprint ? "Cross-device backup staged (credentials will be skipped)."
                                   : "Backup without a fingerprint staged (accounts and certificates "
                                     "will not be restored).");
  broadcastOutput("OLED: Yes/No prompt  |  Serial: type yes or no");
  broadcastOutput("========================================");

  httpd_resp_set_status(req, "202 Accepted");
  httpd_resp_set_type(req, "application/json");
  const char* resp = compatible
    ? "{\"success\":true,\"pendingConfirm\":true,\"compatible\":true,"
      "\"message\":\"Backup staged. Confirm on the device OLED or serial console to apply.\"}"
    : "{\"success\":true,\"pendingConfirm\":true,\"compatible\":false,\"credentialsSkipped\":true,"
      "\"message\":\"Cross-device backup staged. Confirm on the device OLED or serial console to apply. "
      "Credentials will be skipped; guided login setup runs after reboot.\"}";
  httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// ============================================================================
// Handler Registration
// ============================================================================

#if ENABLE_HTTP_SERVER
// Backup-export handlers and the /api/ping CORS preflight are registered
// from WebServer_Server.cpp's startup path. Both depend on the main web
// UI being compiled in.
void registerMigrationBackupHandler(httpd_handle_t server) {
  static const httpd_uri_t backupPost = {
    .uri = "/api/backup",
    .method = HTTP_POST,
    .handler = handleBackup,
    .user_ctx = NULL
  };
  static const httpd_uri_t backupOptions = {
    .uri = "/api/backup",
    .method = HTTP_OPTIONS,
    .handler = handleCorsOptions,
    .user_ctx = NULL
  };
  esp_err_t postErr = httpd_register_uri_handler(server, &backupPost);
  esp_err_t optErr = httpd_register_uri_handler(server, &backupOptions);
  if (postErr != ESP_OK || optErr != ESP_OK) {
    DEBUG_HTTPF("[Migration] /api/backup register failed (POST=%s OPTIONS=%s) — "
                "URI handler table full? Increase max_uri_handlers.",
                esp_err_to_name(postErr), esp_err_to_name(optErr));
    broadcastOutput("[Migration] WARNING: /api/backup routes failed to register (handler table full?)");
  }
}

void registerPingOptionsHandler(httpd_handle_t server) {
  static const httpd_uri_t pingOptions = {
    .uri = "/api/ping",
    .method = HTTP_OPTIONS,
    .handler = handleCorsOptions,
    .user_ctx = NULL
  };
  esp_err_t err = httpd_register_uri_handler(server, &pingOptions);
  if (err != ESP_OK) {
    DEBUG_HTTPF("[Migration] /api/ping OPTIONS register failed: %s", esp_err_to_name(err));
  }
}
#endif // ENABLE_HTTP_SERVER  (end of backup-registration block)

// ============================================================================
// Minimal restore-only HTTP server (used during "Import from Backup" setup)
// Only /api/ping and /api/restore are registered — nothing else is accessible.
// ============================================================================

static esp_err_t handleRestoreSplash(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  const char* body = sRestoreAwaitingConfirm
    ? "HardwareOne Restore Mode\n"
      "\n"
      "A backup has been received and is waiting for confirmation.\n"
      "\n"
      "Confirm on the device OLED (Yes/No) or type 'yes' / 'no'\n"
      "on the serial console. Files are not written until then.\n"
      "\n"
      "If you are the device owner and need to exit restore mode,\n"
      "cancel the confirm prompt, then use serial 'back' or gamepad B.\n"
    : "HardwareOne Restore Mode\n"
      "\n"
      "This device is waiting for a backup restore.\n"
      "\n"
      "Do not use the normal web interface during this step.\n"
      "Do not try to configure this device from this page.\n"
      "\n"
      "Use the HardwareOne Migration Tool browser application\n"
      "on another device to send your .hwbackup file here.\n"
      "After upload, confirm on the device OLED or serial console.\n"
      "\n"
      "Migration Tool repository:\n"
      "CadenGithubB/HardwareOne-Migration-Tool\n"
      "\n"
      "If you are the device owner and need to exit restore mode,\n"
      "use the serial console command 'back' or press B on the gamepad.\n";
  httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

static esp_err_t handlePingRestore(httpd_req_t* req) {
  setCorsHeaders(req);
  httpd_resp_set_type(req, "application/json");

  // No fingerprint here: the board checks the bundle's own after upload.
  const char* resp = sRestoreAwaitingConfirm
    ? "{\"ok\":true,\"mode\":\"restore\",\"pendingConfirm\":true,\"restoreCode\":true}"
    : "{\"ok\":true,\"mode\":\"restore\",\"pendingConfirm\":false,\"restoreCode\":true}";
  httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

#if ENABLE_HTTPS
static String sRestoreCertData;
static String sRestoreKeyData;
static bool sRestoreUsedHttps = false;
#endif

// NOTE — this deliberately shares the ONE global `server` handle
// (HardwareOne.cpp, declared WebServer_Handle.h) with the normal web server
// (WebServer_Server.cpp, httpd_start(&server,...)). It is not a second,
// independent httpd instance, despite the "restore-only" name.
//
// Why that is safe TODAY, and only today: this pair is called exclusively from
// the Import branch of first-time setup (System_FirstTimeSetup.cpp), which runs
// inside hardwareone_setup() and BLOCKS. The normal web server is not started
// until later in boot (phase-8 HTTP autostart / cmd_openhttp), so `server` is
// reliably NULL when we claim it here and reliably ours when we release it.
// There is no reachable sequence in which both want the handle at once.
//
// What would break it: stopRestoreOnlyHttpServer() checks `if (server)` — "is
// *a* server running" — not "is *my* server running". It cannot distinguish its
// own instance from the user's. So if first-time setup ever stops blocking boot
// (i.e. the async CliMode migration considered and rejected in
// docs/FTS_WIZARD_OUTPUT_PLAN.md §4 row 6), or if this is ever invoked after the
// real server is up, the Import "go back" path would stop and NULL the user's
// live web server.
//
// The fix at that point is a dedicated `static httpd_handle_t sRestoreServer`
// plus an `if (server) return;` guard below — deliberately NOT done now, because
// it would change working web-server lifecycle code to defend against a state
// the current architecture cannot reach.
void startRestoreOnlyHttpServer() {
  makeRestoreCode();
#if ENABLE_HTTPS
  // Try HTTPS if enabled and certs are present
  if (gSettings.httpsEnabled && filesystemReady) {
    const bool certsOk = webLoadHttpsCertPair(sRestoreCertData, sRestoreKeyData, "migration.restore_certs");
    if (certsOk) {
      httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
      ssl.httpd.max_uri_handlers = 8;
      ssl.httpd.lru_purge_enable = false;
      ssl.httpd.stack_size = 8192;
      ssl.httpd.recv_wait_timeout = 60;
      ssl.httpd.send_wait_timeout = 60;
      ssl.httpd.max_open_sockets = 2;
      ssl.servercert = (const uint8_t*)sRestoreCertData.c_str();
      ssl.servercert_len = sRestoreCertData.length() + 1;
      ssl.prvtkey_pem = (const uint8_t*)sRestoreKeyData.c_str();
      ssl.prvtkey_len = sRestoreKeyData.length() + 1;
      ssl.port_secure = 443;
      if (httpd_ssl_start(&server, &ssl) == ESP_OK) {
        secureClearString(sRestoreKeyData);  // the server holds its own copy
        sRestoreUsedHttps = true;
        broadcastOutput("HTTPS server started (restore-only mode)");
        goto restore_register;
      }
      // Deliberate (owner, 2026-12-15): unlike the main server, the restore
      // server falls back to HTTP. Nobody is logged in during first-time setup to
      // run certgen, so staying off would strand Import from Backup; the upload
      // still needs the restore code.
      broadcastOutput("WARNING: HTTPS failed, falling back to HTTP");
      sRestoreCertData = ""; secureClearString(sRestoreKeyData);
    }
  }
#endif

  // Plain HTTP fallback
  {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.lru_purge_enable  = false;
    config.stack_size        = 8192;
    config.recv_wait_timeout = 60;
    config.send_wait_timeout = 60;

    if (httpd_start(&server, &config) != ESP_OK) {
      broadcastOutput("Error: Failed to start restore HTTP server");
      return;
    }
    broadcastOutput("HTTP server started (restore-only mode)");
  }

#if ENABLE_HTTPS
restore_register:
#endif

  static const httpd_uri_t splashGet = {
    .uri = "/",
    .method = HTTP_GET,
    .handler = handleRestoreSplash,
    .user_ctx = NULL
  };
  static const httpd_uri_t pingGet = {
    .uri = "/api/ping",
    .method = HTTP_GET,
    .handler = handlePingRestore,
    .user_ctx = NULL
  };
  static const httpd_uri_t pingOptions = {
    .uri = "/api/ping",
    .method = HTTP_OPTIONS,
    .handler = handleCorsOptions,
    .user_ctx = NULL
  };
  static const httpd_uri_t restorePost = {
    .uri = "/api/restore",
    .method = HTTP_POST,
    .handler = handleRestore,
    .user_ctx = NULL
  };
  static const httpd_uri_t restoreOptions = {
    .uri = "/api/restore",
    .method = HTTP_OPTIONS,
    .handler = handleCorsOptions,
    .user_ctx = NULL
  };

  httpd_register_uri_handler(server, &splashGet);
  httpd_register_uri_handler(server, &pingGet);
  httpd_register_uri_handler(server, &pingOptions);
  httpd_register_uri_handler(server, &restorePost);
  httpd_register_uri_handler(server, &restoreOptions);
}

void stopRestoreOnlyHttpServer() {
  // `if (server)` is an is-anything-running test, not an ownership test — see
  // the note above startRestoreOnlyHttpServer(). Correct only while first-time
  // setup blocks boot, which guarantees the only server that can be running
  // here is the one we started.
  if (server) {
#if ENABLE_HTTPS
    if (sRestoreUsedHttps) {
      httpd_ssl_stop(server);
      sRestoreUsedHttps = false;
      sRestoreCertData = ""; secureClearString(sRestoreKeyData);
    } else
#endif
    {
      httpd_stop(server);
    }
    server = NULL;
  }
  // After the stop returns no /api/restore handler is still running, so none
  // can stage a buffer behind this discard.
  discardStagedMigrationRestore();
}

#endif // ENABLE_MIGRATION_TOOL
