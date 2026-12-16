/**
 * Filesystem Module - LittleFS management and utilities
 * Centralized filesystem operations and state
 */

#include <LittleFS.h>

#include <esp_log.h>
#include <esp_partition.h>  // blank-partition probe — see littlefsPartitionIsBlank()
#include <esp_attr.h>       // EXT_RAM_BSS_ATTR
#include <esp_heap_caps.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"  // xSemaphoreCreateMutexWithCaps
#include <atomic>
#include <optional>
#include <vector>

#include "System_Automation.h"
#include "System_Command.h"
#include "System_Debug.h"
#include "System_Filesystem.h"
#include "System_Filesystem_Internal.h"
#include "System_OTASafety.h"   // otaSafetyPartitionIsBlank — shared blank-partition probe
#include "System_Logging.h"
#include "System_LogCapsCore.h"  // capped-log sizes by volume, rotation and batching policy
#include "System_MemUtil.h"
#include "System_PsramBuffer.h"
#include "System_SealedLog.h"     // B11: log files on the card are sealed
#include "System_CommandLimits.h"
#include "System_SdPathCore.h"
#include "System_TranscriptPathPolicy.h"
#include "System_Mutex.h"
#include "System_Settings.h"
#include "System_StatePaths.h"  // the /system state files: permission rows, boot checks
#include "System_Utils.h"
#include "System_BuildConfig.h"
#include "System_ImageManager.h"
#include "System_Maps.h"
#include "System_VFS.h"
#include "System_Events.h"
#include "System_AuthIdentity.h"  // currentAuthContext — CLI handlers' per-task identity
#include "System_CLIConfirm.h"    // cliRequestConfirm — yes/no gate for destructive filedelete
#include "System_TextPager.h"     // sanitize + page-split core — paged fileview (CLI, not BT-gated)
#include "System_TextWrapStream.h" // fileview wraps its page body as it is written
#include "System_JsonPretty.h"    // fileview re-indents JSON like the web/OLED/G2 viewers
#include "System_FileKind.h" // which files fileview treats as JSON
#include "System_CaptureCrypto.h" // reveal sealed captures for display (fileview is a presentation surface)
#include "System_CatchupLedger.h"  // catchupNoteTrim/Restart: file catch-up ids survive capped-log trims
#include "System_CommandRegistry.h"
#include "System_BootDebug.h"  // the boot capture: forced [PERM] lines go to its file only
#if ENABLE_BLUETOOTH
#include "BLE_Server.h"  // bleSessionConfidential/bleSendBinaryToSession — raw-binary `fileread ... bin`
#include "System_CommandTypes.h"  // CommandContext: the command's session epoch
#endif

// Forward declarations (none needed — permissions are table-driven)

// ============================================================================
// Filesystem State (owned by this module)
// ============================================================================

bool filesystemReady = false;

// ============================================================================
// Filesystem Initialization
// ============================================================================

// True only when the data partition is provably ERASED — every byte 0xFF, end to
// end. This is what `esptool erase_flash` (or a first-ever flash) leaves behind,
// and it is indistinguishable to LittleFS from corruption: a blank partition
// fails to mount with "Corrupted dir pair at {0x0, 0x1}" because the superblock
// pair was never written.
//
// The scan is exhaustive and bails out on the FIRST non-0xFF byte, so a
// partition holding real data costs a few microseconds to reject. A genuinely
// blank partition costs one full read of the region — acceptable because this
// only ever runs after a mount has already failed, which is not a hot path.
//
// "Logically blank" has two physical shapes on a flash-encrypted board
// (boards/feathers3_fe) — raw all-0xFF after `esptool erase_flash`, or
// decrypted all-0xFF after the first-ever encryption boot encrypted an erased
// region in place — and the decrypting esp_partition_read() would never see
// the first one as 0xFF. otaSafetyPartitionIsBlank() checks both views (raw
// first, decrypted only when part->encrypted) and is shared with the NVS
// full-erase guard, which has the same "is there anything to lose?" question.
static bool littlefsPartitionIsBlank(const esp_partition_t* part) {
  return otaSafetyPartitionIsBlank(part);
}

// Keep the legacy boot sweep limited to these direct-child directories.
// Staged headers stay reserved for their writers after failure; capped logs,
// R1 history and other capture stores retain their own recovery policies.
// /system/espnow (identity.tmp, devices.json.tmp, *.restore.tmp) and
// /system/certs (*.crt.tmp / *.key.tmp, *.restore.tmp) hold only staging
// temps that no reader ever recovers from.
static void cleanupBootTemporaryFiles() {
  const char* cleanupDirs[] = {
      "/", "/system", "/system/users", HW1_USER_SETTINGS_DIR,
      "/system/espnow", "/system/certs", "/maps"
#if ENABLE_LLM_SOURCE_ONBOARD
      , "/system/llm"
#endif
  };
  const size_t fixedCount = sizeof(cleanupDirs) / sizeof(cleanupDirs[0]);
  // Each map has its own folder under /maps, where a restore stages that
  // map's ".restore.tmp": the walk of /maps adds those folders to the sweep.
  std::vector<String> mapFolders;
  int cleaned = 0;
  {
    FsLockGuard guard("fs.init.tmp_cleanup");
    // trusted, deliberately unconfined: the boot sweep walks every tree for
    // leftover staging files.
    const AuthContext sys = VFS::systemAuth("fs.init.tmp_cleanup");
    for (size_t i = 0; i < fixedCount + mapFolders.size(); ++i) {
      const String path = i < fixedCount ? String(cleanupDirs[i]) : mapFolders[i - fixedCount];
      const bool mapsRoot = i < fixedCount && path == "/maps";
      File directory = VFS::openGuarded(path, "r", sys);
      if (!directory) continue;
      if (!directory.isDirectory()) {
        directory.close();
        continue;
      }

      VFS::DirectoryReader reader(directory, path);
      VFS::DirectoryEntry entry;
      while (reader.next(entry)) {
        if (mapsRoot && entry.isFolder && !entry.isVirtual) mapFolders.push_back(entry.path);
        if (entry.isFolder || entry.isVirtual || !entry.name.endsWith(".tmp") ||
            entry.name.endsWith(".header.tmp")) continue;
        if (VFS::removeGuarded(entry.path, sys)) {
          ESP_LOGI("FS", "Cleaned orphaned temp file: %s", entry.path.c_str());
          logSystemEvent("FS", "removed orphaned temp file %s (interrupted write on a previous boot)",
                         entry.path.c_str());
          ++cleaned;
        } else {
          ESP_LOGW("FS", "Failed to remove orphaned temp file: %s", entry.path.c_str());
          logSystemEvent("FS", "orphaned temp cleanup failed for %s", entry.path.c_str());
        }
      }
      directory.close();
    }
  }
  if (cleaned > 0) {
    ESP_LOGI("FS", "Removed %d orphaned .tmp file(s)", cleaned);
  }
}

static const char* sFsMountFailureHelp = "";

const char* filesystemMountFailureHelp() { return sFsMountFailureHelp; }

bool initFilesystem() {
  ESP_LOGI("FS", "Initializing LittleFS...");
  delay(50);  // Allow USB serial to attach before early boot logs

  // Configure LittleFS using ESP-IDF native API (bypasses Arduino wrapper issues)
  bool mounted = LittleFS.begin(false, "/littlefs", 10, kLittleFsPartitionLabel);

  if (!mounted) {
    // Retained data and cryptographic material live here. Never turn a mount
    // error into an automatic format; OTA layouts can enter factory recovery,
    // while legacy layouts remain available for explicit cable-side repair.
    //
    // The ONE exception is a partition that is provably erased: a blank region
    // holds nothing to preserve, and refusing to format it leaves a freshly
    // erased board unable to boot at all (there is no other format path in the
    // firmware). Corruption of real data still fails closed, exactly as before.
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kLittleFsPartitionLabel);
    if (!part) {
      sFsMountFailureHelp =
          "This image's partition table has no 'littlefs' data partition: flash the full image for this "
          "board (tools/build_board.sh <board> -p PORT flash).";
    } else if (littlefsPartitionIsBlank(part)) {
      ESP_LOGW("FS", "LittleFS partition is blank (erased) — formatting once for first boot");
      logSystemEvent("FS", "LittleFS blank after erase — formatting for first boot");
      mounted = LittleFS.begin(true, "/littlefs", 10, kLittleFsPartitionLabel);
      if (mounted) {
        ESP_LOGI("FS", "LittleFS formatted and mounted");
        logSystemEvent("FS", "LittleFS formatted (first boot)");
      } else {
        ESP_LOGE("FS", "LittleFS format failed on a blank partition");
        logSystemEvent("FS", "LittleFS format FAILED on blank partition");
        sFsMountFailureHelp =
            "The blank 'littlefs' partition could not be formatted: check the board file's flash size "
            "against the chip, then erase and flash again (tools/build_board.sh <board> -p PORT "
            "erase-flash, then flash).";
      }
    } else {
#if HW1_OTA_LAYOUT
      sFsMountFailureHelp =
          "The 'littlefs' partition holds data that does not mount; it was not formatted, so the data is "
          "kept. This recovery layout tries the recovery updater next (docs/OTA_DEVICE_SETUP.md).";
#else
      sFsMountFailureHelp =
          "The 'littlefs' partition holds data that does not mount (another firmware or layout wrote it, "
          "or it is damaged); it was not formatted, so the data is kept. To start over, erase the board "
          "and flash again: tools/build_board.sh <board> -p PORT erase-flash, then flash. This removes "
          "settings, accounts and logs (docs/QUICKSTART.md).";
#endif
    }
  }

  if (!mounted) {
    ESP_LOGE("FS", "LittleFS mount failed; preserving data (automatic format is forbidden)");
    logSystemEvent("FS", "LittleFS mount FAILED — data partition preserved");
    filesystemReady = false;
    return false;
  }

  ESP_LOGI("FS", "LittleFS mounted successfully");
  filesystemReady = true;

  VFS::init();

  // Capped logs: the partition size their caps are scaled to and the batch
  // buffers (a table lookup and three PSRAM allocations; no volume walk).
  cappedLogsInit();

#ifdef CONFIG_LITTLEFS_LOOKAHEAD_SIZE
  // S-9: the allocator's lookahead window should cover every block (one bit
  // per 4096-byte block). config/sdkconfig.defaults sets a value that does,
  // but a build folder made before that keeps its saved, smaller value. Say so
  // once per boot; the volume works either way, allocation scans just take
  // extra passes. A table lookup, no I/O.
  {
    const esp_partition_t* fsPart = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kLittleFsPartitionLabel);
    const unsigned blocks = fsPart ? (unsigned)(fsPart->size / 4096u) : 0u;
    const unsigned covered = 8u * (unsigned)CONFIG_LITTLEFS_LOOKAHEAD_SIZE;
    if (blocks > covered) {
      logSystemEvent("FS", "LittleFS lookahead is %u bytes: covers %u of %u blocks (build sdkconfig older than the default; rebuild from a fresh folder)",
                     (unsigned)CONFIG_LITTLEFS_LOOKAHEAD_SIZE, covered, blocks);
    }
  }
#endif

#if ENABLE_G2_GLASSES
  if (VFS::isSdAvailable()) {
    (void)VFS::mkdirGuarded(String(G2_ICON_ANIMATIONS_VFS_PATH), VFS::systemAuth(G2_ICON_ANIMATIONS_VFS_PATH, "filesystem.g2_icon_anim_init"));
  }
#endif

  // Recover any log files left in an inconsistent state by a prior crash or
  // power-cut during rotation. Each call is cheap when no orphan exists
  // (single exists() check). Kept to the known logs that go through
  // appendLineWithCap; see System_Logging.cpp for their path definitions.
  // The two-generation logs (S-8) make a ".tmp" only once, for a file older
  // firmware left above its cap, but a ".tmp" that older firmware's copy
  // rotation left behind still has to go. The command audit and the crash
  // history are not in this list; the log task gives them the same check on
  // its first cappedLogsFlushDue() after the mount, so initFilesystem() does
  // not grow.
  cleanupLogOrphan(LOG_OK_FILE);
  cleanupLogOrphan(LOG_FAIL_FILE);
  cleanupLogOrphan(LOG_I2C_FILE);
  cleanupLogOrphan(LOG_ERROR_FILE);
  cleanupLogOrphan(LOG_EVENTS_FILE);
  cleanupLogOrphan(LOG_EVENT_STREAM_FILE);

#if ENABLE_CAMERA_SENSOR
  // Initialize ImageManager now that filesystem is ready (creates photos folder)
  gImageManager.init();
#endif
  
  // Ensure system directories exist. All run as system — boot init is the
  // canonical trusted-internal context (no user identity exists yet).
  {
    // trusted, deliberately unconfined: creates the top-level trees themselves.
    AuthContext sys = VFS::systemAuth("fs.init.mkdirs");
    // Whole capture tree up-front so writers never depend on a parent existing
    // by luck (mkdir is non-recursive). Subdirs used to appear ad-hoc from
    // whichever feature ran first.
    VFS::mkdirGuarded(CAPTURE_DIR,                    sys);
    VFS::mkdirGuarded(CAPTURE_DIR_SENSORS,            sys);  // sensorlog output
    VFS::mkdirGuarded(CAPTURE_DIR_SYSTEM,             sys);  // `log start` output
    VFS::mkdirGuarded(CAPTURE_DIR_TRACKS,             sys);  // GPS tracks
    VFS::mkdirGuarded("/system",                      sys);  // settings, automations, devices, etc.
    VFS::mkdirGuarded("/system/sys_logs",             sys);  // protected system logs
    VFS::mkdirGuarded("/system/users",                sys);  // users.json + per-user settings dir
    VFS::mkdirGuarded(HW1_USER_SETTINGS_DIR,          sys);  // per-user setting files
    VFS::mkdirGuarded("/system/certs",                sys);  // TLS certs (HTTPS, MQTT)
#if HW1_OTA_LAYOUT
    VFS::mkdirGuarded("/system/ota",                  VFS::systemAuth(VFS::Scopes::OTA, "fs.init.ota"));
#endif
#if ENABLE_LLM_SOURCE_ONBOARD
    VFS::mkdirGuarded("/system/llm",                  sys);  // LLM1 model files
#endif
#if ENABLE_ESPNOW
    VFS::mkdirGuarded("/espnow",                      sys);  // ESP-NOW related files
    VFS::mkdirGuarded("/system/espnow",               sys);  // ESP-NOW config (mesh peers, devices)
    VFS::mkdirGuarded("/system/espnow/peers",         sys);  // per-peer cached settings
    VFS::mkdirGuarded("/system/espnow/this_device",   sys);  // this device's own bond-self files (temp _schema_out.json today; future: identity/devices/mesh)
#endif
#if ENABLE_MAPS
    VFS::mkdirGuarded("/maps",                        sys);  // GPS map files (.hwmap)
#endif
  }

  cleanupBootTemporaryFiles();

  // Boot-time JSON validation: warn about corrupt critical config files
  {
    AuthContext sys = VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "fs.init.json_validate");
    // "/settings.json" removed: it is DEAD. The real path is "/system/settings.json"
    // and a repo-wide grep for this literal finds only this line — so settings.json
    // has never actually been validated here. Do NOT repoint it: settings already
    // carries two strictly better guards (the sSettingsLoad save refusal and the
    // merge-read abort), and a first-character check cannot see truncation, which is
    // the dominant corruption mode.
    const char* criticalFiles[] = { HW1_DEBUG_JSON_PATH, HW1_AUTOMATIONS_JSON_PATH, HW1_USERS_JSON_PATH };
    for (const char* path : criticalFiles) {
      if (!VFS::existsGuarded(path, sys)) continue;
      String content;
      if (readText(path, content, sys) && content.length() > 0) {
        content.trim();
        if (content.length() > 0 && content[0] != '{' && content[0] != '[') {
          // QUARANTINE, do not delete. Deleting turns "corrupt" into "absent", and
          // every load gate treats absent as the legitimate bootstrap case — so the
          // next save writes defaults straight over what was still recoverable. That
          // silently defeats the debug.json / notifications / anchors gates. For
          // users.json it is unrecoverable account loss with no seeder.
          // The kept copy (<file>.corrupt-1, newest three kept) stays readable
          // via the file manager for recovery.
          String quarantine;
          ESP_LOGW("FS", "%s appears corrupt (not valid JSON), quarantining", path);
          const bool moved = quarantineCorruptFile(path, sys, quarantine);
          if (moved) {
            logSystemEvent("FS", "%s failed boot JSON check — renamed to %s", path, quarantine.c_str());
          } else {
            logSystemEvent("FS", "%s failed boot JSON check — quarantine rename FAILED, file left in place", path);
          }
          systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, path,
                          moved ? "failed boot JSON check - quarantined"
                                : "failed boot JSON check - quarantine failed");
        }
      }
    }
  }

  DEBUG_STORAGEF("Filesystem initialized successfully");

  // Load and increment boot sequence for user creation timestamp tracking
  loadAndIncrementBootSeq();

  // Now safe to broadcast (this may trigger CLI history allocation, which will be logged)
  // Show FS stats
  uint64_t total = 0, used = 0, freeBytes = 0;
  (void)VFS::getStats(VFS::INTERNAL, total, used, freeBytes);
  BROADCAST_PRINTF("FS Total: %llu bytes, Used: %llu, Free: %llu",
                   (unsigned long long)total, (unsigned long long)used,
                   (unsigned long long)freeBytes);

#if ENABLE_AUTOMATION
  // Boot-time automations.json sanitation: ensure no duplicate IDs persist from
  // manual edits. Whether the scheduler starts does not matter: the file is
  // also read by the automation commands and the web page.
  DebugFlagMask _dbgSaved = getDebugFlags();
  setDebugFlag(DEBUG_AUTO_SCHEDULER);
  if (VFS::existsGuarded(AUTOMATIONS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "fs.init.automations_check"))) {
    String json;
    if (readAutomationsJson(json)) {
      bool modified = false;

      // First: sanitize duplicate IDs
      if (sanitizeAutomationsJson(json)) {
        modified = true;
        DEBUG_AUTO_SCHEDULERF("[autos] Boot sanitize: fixed duplicate IDs");
      } else {
        DEBUG_AUTO_SCHEDULERF("[autos] Boot sanitize: no duplicate IDs found");
      }

      // Write back if any changes were made
      if (modified) {
        if (writeAutomationsJsonAtomic(json)) {
          DEBUG_AUTO_SCHEDULERF("[autos] Boot: wrote updated automations.json; scheduler refresh queued");
        } else {
          DEBUG_AUTO_SCHEDULERF("[autos] Boot sanitize: failed to write automations.json");
        }
      }
    } else {
      DEBUG_AUTO_SCHEDULERF("[autos] Boot sanitize: failed to read automations.json");
    }
  } else {
    DEBUG_AUTO_SCHEDULERF("[autos] Boot sanitize: " HW1_AUTOMATIONS_JSON_PATH " not found, skipping");
  }
  setDebugFlags(_dbgSaved);  // restore debug flags
#endif
  
  return true;
}

// ============================================================================
// Directory Listing Helper
// ============================================================================

// Small adapter lets the directory/permission walk write straight to
// caller-owned PSRAM. Assignment
// resets only this sink's body, preserving an already-written JSON envelope.
class ListingPsramOutput {
public:
  explicit ListingPsramOutput(PsramBuffer& buffer)
      : buffer_(buffer), start_(buffer.size()) {}
  ListingPsramOutput& operator=(const char* text) {
    buffer_.setSize(start_);
    buffer_.append(text);
    return *this;
  }
  ListingPsramOutput& operator+=(const char* text) { buffer_.append(text); return *this; }
  ListingPsramOutput& operator+=(const String& text) {
    buffer_.append(text.c_str(), text.length()); return *this;
  }
  ListingPsramOutput& operator+=(char byte) { buffer_.append(byte); return *this; }
  ListingPsramOutput& operator+=(int number) {
    char text[16]; snprintf(text, sizeof(text), "%d", number); return *this += text;
  }
  ListingPsramOutput& operator+=(unsigned int number) {
    char text[16]; snprintf(text, sizeof(text), "%u", number); return *this += text;
  }
  ListingPsramOutput& operator+=(unsigned long number) {
    char text[24]; snprintf(text, sizeof(text), "%lu", number); return *this += text;
  }
  size_t length() const { return buffer_.size() - start_; }
  bool ok() const { return buffer_.ok(); }
private:
  PsramBuffer& buffer_;
  const size_t start_;
};

static bool listingOutputOk(const ListingPsramOutput& out) { return out.ok(); }

template <typename Output>
static void appendListingJsonName(Output& out, const String& name) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < name.length(); ++i) {
    const uint8_t c = static_cast<uint8_t>(name.charAt(i));
    if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
    else if (c < 0x20) {
      out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15];
    } else out += static_cast<char>(c);
  }
}

template <typename Output>
static bool buildFilesListingImpl(
    const String& inPath, Output& out, bool asJson, const AuthContext& ctx,
    bool hideAdminPaths,
    FsInternal::LockedListingPermissions* listingPermissions) {
  String dirPath = VFS::normalize(inPath);

  DEBUG_STORAGEF("[buildFilesListing] START path='%s' heap=%u", dirPath.c_str(), (unsigned)ESP.getFreeHeap());

  FsLockGuard _dirGuard("dir.list");

  File root = VFS::openGuarded(dirPath, "r", ctx);
  if (!root || !root.isDirectory()) {
    ERROR_STORAGEF("Cannot open directory '%s'", dirPath.c_str());
    if (asJson) {
      out = "";  // caller will wrap error
    } else {
      char errBuf[96];
      snprintf(errBuf, sizeof(errBuf), "Error: Cannot open directory '%s'", dirPath.c_str());
      out = errBuf;
    }
    return false;
  }

  // JSON listings expose one aggregate permission mask per entry. Resolve a
  // named caller once for this locked traversal instead of reopening and
  // reparsing users.json for every row. A caller such as buildFilesListJson may
  // supply a view so the directory toolbar mask shares the same operation.
  // Text listings do not render masks, so they deliberately create no view.
  std::optional<FsInternal::LockedListingPermissions> ownedPermissions;
  if (asJson && listingPermissions == nullptr) {
    ownedPermissions.emplace(ctx);
    listingPermissions = &*ownedPermissions;
  }

  bool first = true;
  int fileCount = 0;
  if (!asJson) {
    char hdrBuf[96];
    snprintf(hdrBuf, sizeof(hdrBuf), "Files (%s):\n", dirPath.c_str());
    out = hdrBuf;
  } else {
    out = "";  // array body only
  }

  VFS::DirectoryReader reader(root, dirPath);
  VFS::DirectoryEntry entry;
  while (listingOutputOk(out) && reader.next(entry)) {
    // Visibility is a presentation policy. Virtual mounts keep their existing
    // visibility; regular entries may hide admin-only branches for this caller.
    if (hideAdminPaths && !entry.isVirtual && isAdminOnlyPath(entry.path)) continue;

    // Console `files` counts the names this one directory read returned.
    // That total is the folder being listed. It does not open each
    // subdirectory to count what is inside it. JSON listings still do:
    // the web Files page and `files json` show a child count on each
    // folder row. The glasses browser counts on its own path and keeps
    // its own cap.
    uint32_t itemCount = 0;
    if (asJson && entry.isFolder) {
      File subDir = VFS::openGuarded(entry.path, "r", ctx);
      if (subDir && subDir.isDirectory()) {
        File child = subDir.openNextFile();
        while (child) {
          itemCount++;
          child = subDir.openNextFile();
        }
        subDir.close();
      }
    }

    if (asJson) {
      if (!first) out += ",";
      first = false;
      const uint8_t perms = listingPermissions->forPath(entry.path);
      out += "{\"name\":\"";
      appendListingJsonName(out, entry.name);
      out += "\",\"type\":\"";
      out += entry.isFolder ? "folder" : "file";
      out += "\",\"size\":\"";
      if (entry.isFolder) {
        out += itemCount;
        out += " items\",\"count\":";
        out += itemCount;
      } else {
        out += (unsigned long)entry.size;
        out += " bytes\"";
      }
      out += ",\"perms\":";
      out += (int)perms;
      out += "}";
    } else {
      out += "  " + entry.name;
      if (entry.isFolder) {
        if (entry.isVirtual) out += " [mount]";
        out += "\n";
      } else {
        out += " (";
        out += (unsigned long)entry.size;
        out += " bytes)\n";
      }
      fileCount++;
    }
  }
  root.close();

  DEBUG_STORAGEF("[buildFilesListing] COMPLETE path='%s' fileCount=%d outLen=%d heap=%u",
                 dirPath.c_str(), fileCount, out.length(), (unsigned)ESP.getFreeHeap());

  if (!asJson) {
    if (fileCount == 0) {
      out += "  No files found\n";
    } else {
      out += "\nTotal: ";
      out += fileCount;
      out += " entries";
    }
  }
  return listingOutputOk(out);
}

// ============================================================================
// Filesystem CLI Command Handlers
// ============================================================================

// True if the buffer holds bytes that can't sit in a UTF-8 JSON string as-is
// (NUL, high-bit, or a control char other than tab/newline/CR). Such content is
// base64-encoded instead so the `enc` field tells the app how to decode.
static bool bytesNeedBase64(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    uint8_t c = data[i];
    if (c == 0 || c >= 0x80) return true;
    if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') return true;
  }
  return false;
}

// How old an internal (LittleFS) reading the web Files page may show. The page
// asks for the figure on every folder load, and a fresh reading walks LittleFS
// (about 1.3 s under the filesystem lock on the P4X-EYE). The same limit as the
// glasses Files page (kFilesStorageTtlMs in G2_Page_Files.cpp).
static constexpr uint32_t kFilesStatsInternalMaxAgeMs = 10000;

// The storage-stats JSON ({total,used,free,usagePercent}) for the tier that
// owns `path`: one reply shape for the web Files page and `files stats`.
// `fresh` reads the filesystem now. Without it an internal reading up to
// kFilesStatsInternalMaxAgeMs old is shown (the shared VFS snapshot, which a
// web upload, a file save, a folder create or remove and the delete commands
// mark stale); the SD card is always read now, because that read is cheap
// and nothing marks the SD reading stale after a write.
static void filesStatsJson(const String& path, char* out, size_t outSize, bool fresh) {
  VFS::StorageType st = VFS::getStorageType(path);
  if (st == VFS::SDCARD && !VFS::isSdAvailable()) {
    snprintf(out, outSize, "{\"success\":false,\"error\":\"SD card not available\"}");
    return;
  }
  uint64_t total = 0, used = 0, freeBytes = 0;
  bool ok = false;
  if (fresh || st == VFS::SDCARD) {
    ok = VFS::getStats(st, total, used, freeBytes);
  } else {
    VFS::CapacitySnapshot stats = {};
    ok = VFS::getStatsSnapshot(st, stats, kFilesStatsInternalMaxAgeMs);
    if (ok) {
      total = stats.totalBytes;
      used = stats.usedBytes;
      freeBytes = stats.freeBytes;
    }
  }
  if (!ok) {
    snprintf(out, outSize, "{\"success\":false,\"error\":\"Storage statistics unavailable\"}");
    return;
  }
  int usagePercent = (total == 0) ? 0 : (int)((used * 100) / total);
  snprintf(out, outSize,
           "{\"success\":true,\"total\":%llu,\"used\":%llu,\"free\":%llu,\"usagePercent\":%d}",
           (unsigned long long)total, (unsigned long long)used,
           (unsigned long long)freeBytes, usagePercent);
}

// The web Files page's figure (/api/files/stats): no LittleFS walk while a
// recent reading exists. See filesStatsJson.
void buildFilesStatsJson(const String& path, char* out, size_t outSize) {
  filesStatsJson(path, out, outSize, /*fresh=*/false);
}

// The `files stats` command's figure: always read now.
void buildFilesStatsJsonFresh(const String& path, char* out, size_t outSize) {
  filesStatsJson(path, out, outSize, /*fresh=*/true);
}

// Build the COMPLETE JSON listing envelope ({success,dirPerms,files:[...]}) for
// `path` under `ctx`. Single source of truth for both the web /api/files/list
// handler and the `files json` CLI/BLE command so the shape can't drift. The
// transport-specific bits (HTTP 403, BLE static buffer) stay in the callers.
bool buildFilesListJson(const String& path, const AuthContext& ctx, bool hideAdminPaths, PsramBuffer& out) {
  out.clear();
  out.append("{\"success\":true,\"dirPerms\":");
  const size_t permsOffset = out.size();
  out.append("0,\"files\":[");
  if (!out.ok()) return false;
  ListingPsramOutput body(out);
  uint8_t dp = 0;
  {
    // Own one lock-bound role view across both the entry walk and the directory
    // toolbar mask. buildFilesListingImpl reuses this task's mutex ownership.
    // Serialization writes only to owned memory here, never to a network.
    // The view must stay alive until the post-traversal toolbar query.
    FsInternal::LockedListingPermissions listingPermissions(ctx);
    bool ok = buildFilesListingImpl(path, body, /*asJson=*/true, ctx,
                                    hideAdminPaths, &listingPermissions);
    if (!ok) {
      // Preserve sticky OOM/limit failures: callers must not publish a partial
      // success envelope or allocate again merely to describe allocation failure.
      if (!out.ok()) return false;
      out.clear();
      out.append("{\"success\":false,\"error\":\"Directory not found or not accessible\"}");
      return false;
    }
    dp = listingPermissions.forChildOf(path);
  }
  // Backfill the small numeric field so key order and bytes stay unchanged,
  // without a second full listing or an early/out-of-lock permission query.
  char digits[4];
  const size_t digitCount = static_cast<size_t>(snprintf(digits, sizeof(digits), "%u", (unsigned)dp));
  const size_t oldSize = out.size();
  if (!out.reserveAdditional(digitCount + 1)) return false;
  memmove(out.data() + permsOffset + digitCount, out.data() + permsOffset + 1,
          oldSize - permsOffset);  // includes existing NUL
  memcpy(out.data() + permsOffset, digits, digitCount);
  out.setSize(oldSize + digitCount - 1);
  return out.append("]}");
}

// Post-save hook shared by every file-write path (web write, web upload, BLE
// filewrite): keep automations.json free of duplicate IDs and flag the
// scheduler (no-op for any other path), then mark the internal storage
// reading stale when the file is on LittleFS.
void runFileWritePostSaveHooks(const String& path) {
#if ENABLE_AUTOMATION
  if (path == AUTOMATIONS_JSON_FILE) {
    String json;
    if (readAutomationsJson(json) && sanitizeAutomationsJson(json)) {
      writeAutomationsJsonAtomic(json);  // best-effort atomic writeback
    }
    // The caller has already saved the file. Refresh even when sanitation
    // makes no change or its optional writeback fails.
    notifyAutomationScheduler();
  }
#endif
  // A saved file changed the used space. The web Files page and the status
  // polls show the shared internal reading (the Files page for up to 10 s, the
  // status polls at any age): mark it stale so the next reader takes one fresh
  // reading. No walk here. The web upload already marks it before it calls
  // this hook; the web editor's save and the last chunk of `filewrite` have
  // only this mark.
  if (VFS::getStorageType(path) != VFS::SDCARD) VFS::invalidateStatsSnapshot(VFS::INTERNAL);
}

// `files json` wrapper: applies the BLE/CLI-specific admin-only pre-check, then
// defers to the shared buildFilesListJson(). Returns a pointer to a static
// buffer (valid until the next call), per the command-return contract.
static const char* filesListingJsonForApp(const String& path) {
  static PsramBuffer s_listJson(CMD_RESULT_MAX, "files.command");
  const AuthContext& ctx = currentAuthContext();
  // currentExecIsAdmin(), not isAdminUser(ctx.user): ctx IS the installed
  // identity here (ExecIdentityGuard sets slot->ctx and slot->user from the
  // same install), so this is the identical question — but the accessor reuses
  // this task's memoised answer instead of re-opening users.json. Both return
  // false when no identity is installed. This was a second ~24 ms roster read
  // on every JSON file listing.
  bool admin = currentExecIsAdmin();
  if (isAdminOnlyPath(path) && !admin) {
    return "{\"success\":false,\"error\":\"Admin required\"}";
  }
  buildFilesListJson(path, ctx, /*hideAdminPaths=*/!admin, s_listJson);
  if (!s_listJson.ok()) {
    return s_listJson.failure() == PsramBuffer::Failure::Limit
        ? "Error: result too large for this transport - narrow the query or use /api/files/list"
        : "Error: Out of memory building file listing";
  }
  return s_listJson.c_str();
}

const char* cmd_files(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!filesystemReady) {
    return "Error: LittleFS not ready";
  }

  // Grammar:  files [stats] [json] ["<path>"]
  // `stats`/`json` are BARE flag tokens; the optional path, when present, must
  // be a quoted token (so a folder literally named "json" — quoted — is read as
  // a path, not the flag). `files stats` is always JSON; a following `json` is
  // accepted for symmetry and ignored.
  CommandArgs a(argsInput);
  int idx = 0;
  bool wantStats = (a.has(idx) && !a.argWasQuoted(idx) && a.arg(idx) == "stats");
  if (wantStats) idx++;
  bool wantJson  = (a.has(idx) && !a.argWasQuoted(idx) && a.arg(idx) == "json");
  if (wantJson) idx++;

  String path = "/";
  if (a.has(idx)) {
    const char* qerr = requireQuotedPath(a, idx, path);
    if (qerr) return qerr;
    idx++;
  }
  if (a.has(idx))
    return "Error: unexpected argument — quote the path, e.g. files \"/My Folder\"";

  if (wantStats) {
    // An explicit command reads the filesystem now (the web Files page shows
    // the shared reading instead).
    EXT_RAM_BSS_ATTR static char statsBuf[160];
    buildFilesStatsJsonFresh(path, statsBuf, sizeof(statsBuf));
    return statsBuf;
  }
  if (wantJson) {
    return filesListingJsonForApp(path);
  }

  // Legacy human-readable listing (serial console). Names in the asked-for
  // directory, then how many names that one read returned.
  PsramBuffer buffer(SIZE_MAX, "files.text");
  if (!buffer.reserve(1)) return "Error: Out of memory building file listing";
  ListingPsramOutput out(buffer);
  // Same visibility as the JSON and web listings: admin-only branches are
  // hidden from callers who cannot open them.
  bool ok = buildFilesListingImpl(path, out, /*asJson=*/false, currentAuthContext(),
                                  /*hideAdminPaths=*/!currentExecIsAdmin(), nullptr);
  if (!buffer.ok()) return "Error: Out of memory building file listing";
  if (!ok) {
    // The listing holds the reason ("Error: Cannot open directory ...").
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), GLOBAL_DEBUG_BUFFER_SIZE, "%s", buffer.c_str());
    return getDebugBuffer();
  }

  // One broadcastOutput call is cut at 255 B, so the listing goes out as whole
  // lines batched into chunks of at most 240 B (as cmd_fileview prints a page).
  // A line longer than a chunk (a very long name) is printed in pieces.
  const char* listing = buffer.c_str();
  const size_t listingLen = buffer.length();
  char chunk[241];
  size_t cl = 0;
  for (size_t i = 0; i < listingLen; ) {
    size_t le = i;
    while (le < listingLen && listing[le] != '\n') le++;
    const size_t lineLen = le - i;              // excl. '\n'
    const size_t take = lineLen > sizeof(chunk) - 1 ? sizeof(chunk) - 1 : lineLen;
    if (cl > 0 && cl + 1 + take > sizeof(chunk) - 1) {
      chunk[cl] = '\0';
      broadcastOutput(chunk);
      cl = 0;
    }
    if (cl > 0) chunk[cl++] = '\n';
    memcpy(chunk + cl, listing + i, take);
    cl += take;
    if (take < lineLen) i += take;              // the rest of the line comes next
    else i = (le < listingLen) ? le + 1 : le;
  }
  if (cl > 0) {
    chunk[cl] = '\0';
    broadcastOutput(chunk);
  }
  emitListingTrailer("files and directories", "read a file's contents with 'fileview' or 'fileread'");
  return "[FS] Listing complete";
}

const char* cmd_mkdir(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  if (!filesystemReady) return "Error: LittleFS not ready";
  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedPath(a, 0, path);
  if (qerr) return qerr;
  if (a.has(1)) return "Error: unexpected argument — usage: mkdir \"<path>\"";
  // Phase 4: read the dispatch-time AuthContext explicitly. Each transport
  // (web/serial/BT/internal) sets this before executeCommand fires.
  const AuthContext& ctx = currentAuthContext();
  // mkdirGuarded folds normalize + canCreate(path, ctx) + dispatch into one
  // call. The previous canCreate(path) shim relied on the same global but
  // didn't normalize ".." and skipped the explicit role-aware check.
  if (!VFS::mkdirGuarded(path, ctx)) {
    // mkdir is idempotent for this user-facing command: an already-existing
    // directory is success, not an error. LittleFS.mkdir() returns false on
    // EEXIST, which the catch-all message below previously mislabeled as
    // "(denied)" — e.g. the web file browser pre-creates a download folder
    // (level-by-level, since mkdir isn't recursive) that an earlier
    // bond/file-receive already made. Probe the path (READ-gated via
    // openGuarded) to tell the cases apart: existing dir -> OK; a file is in
    // the way -> specific error; otherwise -> the real create failure.
    File existing = VFS::openGuarded(path, "r", ctx);
    if (existing) {
      const bool isDir = existing.isDirectory();
      existing.close();
      if (isDir) {
        // No "Error:"/"Usage:"/"Invalid" prefix => treated as success by the
        // command framework (System_Command.cpp), so callers like the web
        // download flow don't see a spurious FAIL.
        snprintf(getDebugBuffer(), 1024, "Folder already exists: %s", path.c_str());
        return getDebugBuffer();
      }
      snprintf(getDebugBuffer(), 1024,
               "Error: Cannot create folder — a file already exists at that path: %s",
               path.c_str());
      return getDebugBuffer();
    }
    snprintf(getDebugBuffer(), 1024, "Error: Failed to create folder (denied or fs error): %s", path.c_str());
    return getDebugBuffer();
  }
  // A new folder takes blocks: mark the shared internal reading stale (the
  // Files page reloads its figure right after; see runFileWritePostSaveHooks).
  if (VFS::getStorageType(path) != VFS::SDCARD) VFS::invalidateStatsSnapshot(VFS::INTERNAL);
  snprintf(getDebugBuffer(), 1024, "Created folder: %s", path.c_str());
  return getDebugBuffer();
}

const char* cmd_rmdir(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  if (!filesystemReady) return "Error: LittleFS not ready";
  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedPath(a, 0, path);
  if (qerr) return qerr;
  if (a.has(1)) return "Error: unexpected argument — usage: rmdir \"<path>\"";
  const AuthContext& ctx = currentAuthContext();
  if (!VFS::rmdirGuarded(path, ctx)) {
    snprintf(getDebugBuffer(), 1024, "Error: Failed to remove folder (denied, not empty, or fs error): %s", path.c_str());
    return getDebugBuffer();
  }
  // The folder's blocks are free again: mark the shared internal reading stale.
  if (VFS::getStorageType(path) != VFS::SDCARD) VFS::invalidateStatsSnapshot(VFS::INTERNAL);
  snprintf(getDebugBuffer(), 1024, "Removed folder: %s", path.c_str());
  return getDebugBuffer();
}

const char* cmd_filecreate(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  if (!filesystemReady) return "Error: LittleFS not ready";
  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedPath(a, 0, path);
  if (qerr) return qerr;
  if (a.has(1)) return "Error: unexpected argument — usage: filecreate \"<path>\"";
  if (path.endsWith("/")) return "Error: Path must be a file (not a directory)";
  const AuthContext& ctx = currentAuthContext();
  // openGuarded("w", create=true) on a non-existent path falls back to
  // canCreate(path, ctx) when canEdit denies (per the openGuarded logic).
  FsLockGuard fsGuard("filecreate");
  // "w" truncates an existing file, so create refuses when the path is
  // already present. Probed under the same lock as the open so no other
  // writer can slip a file in between the probe and the create.
  if (VFS::existsGuarded(path, ctx)) {
    snprintf(getDebugBuffer(), 1024, "Error: File already exists: %s", path.c_str());
    return getDebugBuffer();
  }
  File f = VFS::openGuarded(path, "w", ctx, /*create=*/true);
  if (!f) {
    snprintf(getDebugBuffer(), 1024, "Error: Failed to create file (denied or fs error): %s", path.c_str());
    return getDebugBuffer();
  }
  f.close();
  snprintf(getDebugBuffer(), 1024, "Created file: %s", path.c_str());
  return getDebugBuffer();
}

// Shared output sinks must treat private file contents like live STT text.
static bool filePathIsPrivateTranscript(const String& path) {
  String normalized;
  return normalizeFsPath(path, normalized)
      && TranscriptPathPolicy::classify(normalized.c_str()).kind
          != TranscriptPathPolicy::Kind::Outside;
}

// Emits body[start, end) CHUNK-WISE: broadcastOutput clamps one call at 255 B
// (no splitting — the old whole-String broadcast was silently cut to 255 B on
// serial/SSE/BLE and only survived via the web bridge's capture buffer). Whole
// lines are batched into <=240 B chunks so nothing ever trips the clamp while
// keeping the call count (and debug-queue pressure) low.
static void fileviewEmitLines(const char* body, size_t start, size_t end) {
  char chunk[241];
  size_t cl = 0;
  for (size_t i = start; i < end; ) {
    size_t le = i;
    while (le < end && body[le] != '\n') le++;
    size_t lineLen = le - i;                    // excl. '\n'; wrap caps it at 200
    if (lineLen > sizeof(chunk) - 1) lineLen = sizeof(chunk) - 1;
    if (cl > 0 && cl + 1 + lineLen > sizeof(chunk) - 1) {
      chunk[cl] = '\0';
      broadcastOutput(chunk);
      cl = 0;
    }
    if (cl > 0) chunk[cl++] = '\n';
    memcpy(chunk + cl, body + i, lineLen);
    cl += lineLen;
    i = (le < end) ? le + 1 : le;
  }
  if (cl > 0) {
    chunk[cl] = '\0';
    broadcastOutput(chunk);
  }
}

// The stored size of a file the caller may read; false when it cannot be opened.
static bool fileviewFileSize(const String& path, const AuthContext& ctx, size_t& size) {
  FsLockGuard guard("fileview");
  File f = VFS::openGuarded(path, "r", ctx);
  if (!f) return false;
  size = f.size();
  f.close();
  return true;
}

// A file past fileview's whole-file read is paged straight from the file: page
// k shows the stored text from the line end after (k-1) * kFileviewStride to
// the line end after k * kFileviewStride (filePageBoundary in
// System_TextPager.h), read as one window per page, so a file of any size
// pages to its end with pages the transports carry. JSON is shown as stored
// (re-indenting needs the whole file). A sealed capture's rows are revealed
// page by page: the magic first line is read with each later page.
static const char* fileviewLargePage(const String& path, const char* classPath, size_t fileSize, int page,
                                     bool raw, const AuthContext& ctx) {
  static constexpr size_t kFileviewStride = 2800;  // a page plus its wrap stays under the ~3.5 KB budget
  static constexpr size_t kFileviewSearch = 600;
  const size_t pageCount = filePageCount(fileSize, kFileviewStride);
  if ((size_t)page > pageCount) {
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: page %d out of range — %s has %u pages",
             page, path.c_str(), (unsigned)pageCount);
    return getDebugBuffer();
  }
  const size_t k = (size_t)page - 1;
  const size_t from = k * kFileviewStride;
  size_t to = (k + 1) * kFileviewStride + kFileviewSearch;
  if (to > fileSize) to = fileSize;
  const size_t want = to - from;

  // A sealed capture starts with its magic line; a later page reads it too.
  static constexpr size_t kMagicMax = 64;
  char* window = (char*)ps_alloc(kMagicMax + want + 2, AllocPref::PreferPsram, "fs.fileview.window");
  if (!window) return "Error: fileview: buffer alloc failed";
  char* text = window + kMagicMax;  // the page's bytes; the magic line goes just before them
  size_t magicLen = 0, got = 0;
  bool opened = false;
  {
    FsLockGuard guard("fileview");
    File f = VFS::openGuarded(path, "r", ctx);
    if (f) {
      opened = true;
      if (k > 0) {
        char first[kMagicMax];
        const size_t n = f.read((uint8_t*)first, sizeof(first) - 1);
        first[n] = '\0';
        char* nl = (char*)memchr(first, '\n', n);
        if (nl) {
          *nl = '\0';
          if (captureCryptoIsMagicLine(first)) {
            magicLen = (size_t)(nl - first) + 1;  // with its '\n'
            memcpy(text - magicLen, first, magicLen - 1);
            text[-1] = '\n';
          }
        }
      }
      if (f.seek((uint32_t)from)) {
        while (got < want) {
          const size_t n = f.read((uint8_t*)text + got, want - got);
          if (n == 0) break;
          got += n;
        }
      }
      f.close();
    }
  }
  if (!opened) {
    free(window);
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: Unable to open: %s", path.c_str());
    return getDebugBuffer();
  }

  const size_t start = filePageBoundary(k, kFileviewStride, fileSize, text, got, kFileviewSearch) - from;
  size_t end = got;  // the last page, or a short read: what came
  if (k + 1 < pageCount && got > kFileviewStride) {
    end = filePageBoundary(k + 1, kFileviewStride, fileSize, text + kFileviewStride, got - kFileviewStride,
                           kFileviewSearch) - from;
  }
  if (end > got) end = got;
  if (start > end) end = start;

  // The page's text, with the magic line in front when the rows need it.
  char* shown = text + start;
  size_t shownLen = end - start;
  if (magicLen) {
    shown -= magicLen;
    memmove(shown, text - magicLen, magicLen);  // (start == 0 keeps it where it is)
    shownLen += magicLen;
  }
  char* revealed = nullptr;
  if (shownLen >= 7 && captureCryptoIsMagicLine(shown)) {
    shown[shownLen] = '\0';
    // Rows open with the class of the path they are read at (a sealed file
    // copied elsewhere stays closed). A later page starts past the file's
    // header: its magic line is borrowed, and no plain line after it is a
    // schema line.
    const bool afterHeader = magicLen != 0;
    const size_t need = captureCryptoRevealCapacity(shown, shownLen, afterHeader);
    revealed = need ? (char*)ps_alloc(need, AllocPref::PreferPsram, "fs.fileview.reveal") : nullptr;
    if (revealed) {
      memcpy(revealed, shown, shownLen + 1);
      size_t len = shownLen;
      if (captureCryptoRevealText(classPath, revealed, len, need, nullptr, afterHeader)) {
        shown = revealed;
        shownLen = len;
      }
    }
    if (magicLen && shown == revealed) {  // drop the borrowed magic line again
      const char* nl = (const char*)memchr(shown, '\n', shownLen);
      const size_t cut = nl ? (size_t)(nl - shown) + 1 : shownLen;
      shown += cut;
      shownLen -= cut;
    } else if (magicLen) {
      shown += magicLen;
      shownLen -= magicLen;
    }
  }

  const size_t kCols = 200;
  const size_t bodyCap = shownLen + (shownLen / kCols) + 16;
  char* body = (char*)ps_alloc(bodyCap, AllocPref::PreferPsram, "fs.fileview.body");
  if (!body) {
    if (revealed) free(revealed);
    free(window);
    return "Error: fileview: buffer alloc failed";
  }
  TextWrapStream wrap(body, bodyCap, kCols, /*continuationIndent=*/0, /*stripControl=*/true);
  for (size_t i = 0; i < shownLen; ++i) wrap.write(static_cast<uint8_t>(shown[i] ? shown[i] : ' '));
  const size_t bodyLen = wrap.size();
  if (revealed) free(revealed);
  free(window);

  const bool json = !raw && fileKindForName(path.c_str()) == FileKind::Json;
  if (ensureDebugBuffer()) {
    snprintf(getDebugBuffer(), 1024, "--- %s  page %d/%u (%u B, read page by page%s) ---",
             path.c_str(), page, (unsigned)pageCount, (unsigned)fileSize,
             json ? ", shown as stored" : "");
    broadcastOutput(getDebugBuffer());
  }
  fileviewEmitLines(body, 0, bodyLen);
  free(body);
  if ((size_t)page < pageCount) {
    cliHintf("next: fileview \"%s\" %d%s", path.c_str(), page + 1, raw ? " raw" : "");
  }
  return "[FS] File displayed";
}

const char* cmd_fileview(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!filesystemReady) return "Error: LittleFS not ready";

  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedPath(a, 0, path);
  if (qerr) return qerr;
  // Optional 1-based page number. Replaces the old hard 8000-byte cut, which
  // made everything past 8 KB unreachable from serial (and the web CLI bridge
  // silently truncates ~4 KB, so remote views cut even earlier). Pages are
  // sized to survive every transport. `raw`, in either order with the page,
  // shows a JSON file as stored instead of re-indented.
  int page = 1;
  bool raw = false, havePage = false;
  for (int i = 1; i < a.count(); i++) {
    const bool isRaw = !a.argWasQuoted(i) && a.arg(i) == "raw";
    if (isRaw ? raw : havePage)
      return "Error: unexpected argument — usage: fileview \"<path>\" [page] [raw]";
    if (isRaw) { raw = true; continue; }
    page = a.argInt(i, 0);
    if (page < 1) return "Error: page must be >= 1 — usage: fileview \"<path>\" [page] [raw]";
    havePage = true;
  }

  // A path the guarded VFS refuses outright (traversal, a quote, or a card
  // path in a spelling FatFs would resolve to another name, B11) is answered
  // here, before anything is looked up: the same words a missing or denied
  // file gets.
  // The normalized path also names the class a sealed file's rows open with.
  String normalized;
  if (!normalizeFsPath(path, normalized)) {
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: File not found or access denied: %s", path.c_str());
    return getDebugBuffer();
  }
  // This legacy viewer broadcasts untagged page chunks to shared sinks. A
  // transcript on the card is sealed, so `fileread` returns its sealed bytes;
  // `transcripts read` and the file browser reveal it for its owner.
  if (filePathIsPrivateTranscript(path))
    return "Error: fileview does not show private transcripts. Use 'transcripts read' or the file browser.";

  const AuthContext& ctx = currentAuthContext();
  // existsGuarded gates by canRead — combines the previous canRead +
  // VFS::exists pair into one decision. If it denies we get the same
  // "not found" UX, with the actual reason in the [PERM] log.
  if (!VFS::existsGuarded(path, ctx)) {
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: File not found or access denied: %s", path.c_str());
    return getDebugBuffer();
  }

  // Read cap 60000 B: under the pager's 64 KB uint16_t-offset ceiling with
  // margin. Cap-hit is detected by length == cap (readTextLimited has no
  // explicit truncation flag). A larger file is paged straight from the file
  // instead (fileviewLargePage), so a file of any size is shown to its end.
  const size_t kReadCap = 60000;
  size_t fileSize = 0;
  if (fileviewFileSize(path, ctx, fileSize) && fileSize > kReadCap)
    return fileviewLargePage(path, normalized.c_str(), fileSize, page, raw, ctx);
  String content;
  if (!readTextLimited(path.c_str(), content, kReadCap, ctx)) {
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: Unable to open: %s", path.c_str());
    return getDebugBuffer();
  }
  const bool readCapHit = (content.length() >= kReadCap);

  // Sealed capture? Reveal in place for display — fileview is a presentation
  // surface behind requiresAdmin + the existsGuarded canRead above; byte
  // surfaces (fileread, /api/files/read, ESP-NOW) keep shipping ciphertext.
  // The '#HW1ENC' first line stays visible as the encrypted-at-rest mark;
  // unopenable rows (torn tail, another device's key, a row sealed for a file
  // of another class) render as "[undecryptable row]", and a plain line where
  // only rows belong as "[unsealed line]".
  captureCryptoRevealText(normalized.c_str(), content);

  // JSON is re-indented by default through the re-indenter the web, OLED and
  // G2 viewers share; `raw` shows the stored text. Re-indenting grows the
  // text, so count what will be shown before sizing the body.
  const bool pretty = !raw && fileKindForName(path.c_str()) == FileKind::Json;
  size_t shownLen = content.length();
  if (pretty) {
    shownLen = 0;
    JsonPrettyFormatter().write(content.c_str(), content.length(),
                                [&](char) { ++shownLen; });
  }

  // Sanitize + wrap into a scratch buffer: CRLF -> LF, tabs -> space, control
  // bytes dropped (a stray binary file no longer sprays escape sequences into
  // the terminal). Wrap at 200 cols — broadcastOutput clamps any single call
  // at 255 B ('[CUT]'-stamped, no splitting), so every emitted line must stay
  // under that; 200 leaves margin and terminals re-flow long lines anyway.
  // Wrapping can GROW the text (a continuation '\n' per 200 cols), so size the
  // buffer with 1 extra byte per 200 + slack. The pager's uint16_t offsets
  // address 64 KB, so a re-indented body stops there (marked truncated).
  const size_t kCols = 200;
  const size_t kBodyMax = 65535;
  size_t bodyCap = shownLen + (shownLen / kCols) + 16;
  if (bodyCap > kBodyMax) bodyCap = kBodyMax;
  char* body = (char*)ps_alloc(bodyCap, AllocPref::PreferPsram, "fs.fileview.body");
  if (!body) return "Error: fileview: buffer alloc failed";
  TextWrapStream wrap(body, bodyCap, kCols, /*continuationIndent=*/0,
                      /*stripControl=*/true);
  if (pretty) {
    JsonPrettyFormatter().write(content.c_str(), content.length(), [&](char c) {
      wrap.write(static_cast<uint8_t>(c));
    });
  } else {
    wrap.write(content.c_str());
  }
  const bool wrapTrunc = wrap.truncated();
  const size_t bodyLen = wrap.size();

  // Split at line boundaries into transport-safe pages. Budget 3500 B keeps a
  // page + header/trailer under the ~4095 B web-bridge cap. Worst-case page
  // count at the 64 KB body cap is ~38 (lines just over half the budget), so
  // 40 slots cover it; the pager sets `truncated` if that ever overflows.
  uint16_t pageOff[41];
  TextPager pg = { body, pageOff, 40, 3500, 0, 0, false };
  pg.truncated = readCapHit || wrapTrunc;
  textSplitPages(pg, bodyLen);
  const int pageCount = (pg.pageCount > 0) ? pg.pageCount : 1;

  if (page > pageCount) {
    free(body);
    if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
    snprintf(getDebugBuffer(), 1024, "Error: page %d out of range — %s has %d page%s",
             page, path.c_str(), pageCount, pageCount == 1 ? "" : "s");
    return getDebugBuffer();
  }

  if (ensureDebugBuffer()) {
    snprintf(getDebugBuffer(), 1024, "--- %s  page %d/%d (%u B%s%s) ---",
             path.c_str(), page, pageCount, (unsigned)content.length(),
             pretty ? ", re-indented" : "", pg.truncated ? ", truncated" : "");
    broadcastOutput(getDebugBuffer());
  }

  if (pg.pageCount > 0) fileviewEmitLines(body, pg.pageOff[page - 1], pg.pageOff[page]);
  free(body);

  if (page < pageCount) {
    cliHintf("next: fileview \"%s\" %d%s", path.c_str(), page + 1, raw ? " raw" : "");
  } else if (pg.truncated && pretty && !readCapHit) {
    cliHintf("the re-indented view stops at %u B — 'fileview \"%s\" raw' pages the stored text",
             (unsigned)kBodyMax, path.c_str());
  } else if (pg.truncated) {
    cliHintf("view stops at the %u B read cap — use fileread for raw ranges", (unsigned)kReadCap);
  }

  return "[FS] File displayed";
}

const char* cmd_filerename(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  if (!filesystemReady) return "Error: LittleFS not ready";
  CommandArgs a(argsInput);
  String oldPath;
  const char* qerr = requireQuotedPath(a, 0, oldPath);
  if (qerr) return qerr;
  // newName is a bare filename, not a full path — require it quoted (so spaces
  // are kept) but DON'T force a leading slash the way requireQuotedPath does.
  if (!a.has(1) || !a.argWasQuoted(1))
    return "Error: new name must be in quotes — filerename \"<oldpath>\" \"<newname>\"";
  String newName = a.arg(1);
  if (newName.length() == 0) return "Error: new name is empty";
  if (a.has(2))
    return "Error: unexpected argument — filerename \"<oldpath>\" \"<newname>\"";

  int lastSlash = oldPath.lastIndexOf('/');
  String parentDir = (lastSlash > 0) ? oldPath.substring(0, lastSlash) : "";
  String newPath = parentDir + "/" + newName;

  const AuthContext& ctx = currentAuthContext();
  // existsGuarded gates by canRead — must be readable to be checked for
  // existence. renameGuarded then checks RENAME on src AND CREATE on dst.
  if (!VFS::existsGuarded(oldPath, ctx)) return kFileReplyMissingOrDenied;
  if (!VFS::renameGuarded(oldPath, newPath, ctx)) {
    snprintf(getDebugBuffer(), 1024, "Error: Failed to rename (denied or fs error): %s -> %s", oldPath.c_str(), newPath.c_str());
    return getDebugBuffer();
  }
  snprintf(getDebugBuffer(), 1024, "Renamed: %s -> %s", oldPath.c_str(), newPath.c_str());
  return getDebugBuffer();
}

// These writers are deliberately private to fileread: its 4096-byte command
// envelope is not the contract of HTTP's streaming reader. The escaping rule
// is the shared one (System_JsonText.h).
static bool fileReadAppendJsonString(PsramBuffer& out, const uint8_t* data, size_t len) {
  char seq[7];
  for (size_t i = 0; i < len; ++i) {
    const size_t n = jsonEscapeChar(data[i], seq);
    if (!out.append(seq, n)) return false;
  }
  return out.ok();
}

static bool fileReadAppendBase64(PsramBuffer& out, const uint8_t* data, size_t len) {
  static const char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (size_t i = 0; i < len; i += 3) {
    const size_t remaining = len - i;
    const uint32_t word = ((uint32_t)data[i] << 16) |
        ((remaining > 1 ? (uint32_t)data[i + 1] : 0) << 8) |
        (remaining > 2 ? data[i + 2] : 0);
    const char encoded[] = {alphabet[(word >> 18) & 63], alphabet[(word >> 12) & 63],
                           remaining > 1 ? alphabet[(word >> 6) & 63] : '=',
                           remaining > 2 ? alphabet[word & 63] : '='};
    if (!out.append(encoded, sizeof(encoded))) return false;
  }
  return out.ok();
}

static size_t fileReadUnsignedLength(unsigned long value) {
  size_t length = 1;
  while (value >= 10) { value /= 10; ++length; }
  return length;
}

static bool fileReadAppendUnsigned(PsramBuffer& out, unsigned long value) {
  char number[3 * sizeof(value) + 1];
  const int length = snprintf(number, sizeof(number), "%lu", value);
  return length > 0 && (size_t)length < sizeof(number) &&
         out.append(number, (size_t)length);
}

// Includes the closing quote/braces, but excludes encoded payload bytes and NUL.
// Use escaped path length, not String::length(): legal quote/control bytes in a
// path must consume the same budget here as they do in the actual serializer.
static size_t fileReadEnvelopeLength(size_t escapedPathLength, size_t total,
                                     size_t offset, size_t len, bool eof,
                                     const char* encoding, bool withData,
                                     bool privateTranscript = false) {
  return (privateTranscript ? sizeof(",\"transcriptPath\":true") - 1 : 0) +
      sizeof("{\"success\":true,\"path\":\"") - 1 + escapedPathLength +
      sizeof("\",\"size\":") - 1 + fileReadUnsignedLength((unsigned long)total) +
      sizeof(",\"offset\":") - 1 + fileReadUnsignedLength((unsigned long)offset) +
      sizeof(",\"len\":") - 1 + fileReadUnsignedLength((unsigned long)len) +
      sizeof(",\"eof\":") - 1 + (eof ? 4 : 5) +
      sizeof(",\"enc\":\"") - 1 + strlen(encoding) +
      (withData ? sizeof("\",\"data\":\"\"}") - 1 : sizeof("\"}") - 1);
}

static bool fileReadBuildReply(PsramBuffer& out, const String& path, size_t total,
                               size_t offset, const uint8_t* data, size_t len,
                               bool eof, const char* encoding, bool withData) {
  out.clear();
  if (!(out.append("{\"success\":true,\"path\":\"") &&
        fileReadAppendJsonString(out, (const uint8_t*)path.c_str(), path.length()) &&
        out.append("\",\"size\":") && fileReadAppendUnsigned(out, (unsigned long)total) &&
        out.append(",\"offset\":") && fileReadAppendUnsigned(out, (unsigned long)offset) &&
        out.append(",\"len\":") && fileReadAppendUnsigned(out, (unsigned long)len) &&
        out.append(",\"eof\":") && out.append(eof ? "true" : "false") &&
        out.append(",\"enc\":\"") && out.append(encoding))) return false;
  if (!out.append('"')) return false;
  // Boolean presence tag: path remains in the existing path field. Shared
  // sinks redact the whole reply; the authenticated owner retains its bytes.
  if (filePathIsPrivateTranscript(path) && !out.append(",\"transcriptPath\":true"))
    return false;
  if (!withData) return out.append('}');
  if (!out.append(",\"data\":\"")) return false;
  const bool encoded = strcmp(encoding, "b64") == 0
      ? fileReadAppendBase64(out, data, len)
      : fileReadAppendJsonString(out, data, len);
  return encoded && out.append("\"}");
}

// Chunked, permission-guarded file read for the companion app. The web browser
// streams bytes over HTTP; BLE can't, so the app pulls a file in bounded windows
// by looping on `offset` until `eof`. Returns a JSON envelope; binary / non-ASCII
// content (or an explicit `b64` arg) is base64-encoded and flagged via `enc`.
const char* cmd_fileread(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!filesystemReady) return "Error: LittleFS not ready";

  // Commands are serialized by the executor, which copies the returned bytes
  // before the next handler runs. HTTP /api/files/read has its own stream.
  static PsramBuffer s_readJson(CMD_RESULT_MAX, "fileread.reply");
  CommandArgs a(argsInput);
  String path;
  if (requireQuotedPath(a, 0, path) != nullptr)
    return "{\"success\":false,\"error\":\"path must be a quoted token\"}";
  const bool privateTranscript = filePathIsPrivateTranscript(path);
  // A given offset or length has to be a whole number: junk is refused, not
  // read as 0. A negative offset and one past the end are still clamped below.
  long offset = 0;
  long reqLen = 0;
  if ((a.has(1) && !parseIntArg(a.arg(1), offset)) ||
      (a.has(2) && !parseIntArg(a.arg(2), reqLen))) {
    return "Error: offset and length must be whole numbers. Usage: fileread \"<path>\" [offset] [len] [b64|bin].";
  }
  bool forceB64 = false;
  for (int i = 3; i < a.count(); i++) if (a.arg(i) == "b64") forceB64 = true;
#if ENABLE_BLUETOOTH
  // `bin` (BLE-only): ship the chunk as a raw binary Secure-Channel message instead of
  // base64-in-JSON (no 4:3 expansion). Scoped to the BT build so it's never unused.
  bool wantBin = false;
  for (int i = 3; i < a.count(); i++) if (a.arg(i) == "bin") { wantBin = true; break; }
#endif

  const size_t MAX_CHUNK = 4096;  // bound per-call memory + reply size
  const size_t OUT_CAP   = CMD_RESULT_MAX;  // includes the terminating NUL
  const AuthContext& ctx = currentAuthContext();
  const size_t escapedPathLength =
      jsonEscapedLength(path.c_str(), path.length());

  // Hold the FS lock ONLY for the open/seek/read/close below — release it before building the
  // reply or (in `bin` mode) doing the paced multi-frame BLE send, so a minutes-long map download
  // doesn't pin the filesystem mutex ~330 ms/chunk and starve other FS users (OLED tiles, logging).
  size_t total = 0;
  uint8_t* buf = nullptr;
  size_t got = 0;
  {
    FsLockGuard _g("fileread");
    File f = VFS::openGuarded(path, "r", ctx);
    if (!f || f.isDirectory()) {
      if (f) f.close();
      return "{\"success\":false,\"error\":\"Not found or access denied\"}";
    }
    total = f.size();

    if (offset < 0) offset = 0;
    if ((size_t)offset > total) offset = (long)total;
    size_t avail = total - (size_t)offset;
    size_t want = (reqLen <= 0) ? MAX_CHUNK : (size_t)reqLen;
    if (want > MAX_CHUNK) want = MAX_CHUNK;
    if (want > avail)     want = avail;

    // Retain the existing read window for ordinary paths. Then check the exact
    // escaped envelope, reducing only if needed for unusual paths. Even `bin`
    // reserves room for a base64 fallback when the BLE send is unavailable/fails.
    size_t reserve = 192 + path.length();
    size_t encBudget = (OUT_CAP > reserve) ? (OUT_CAP - reserve) : 0;
    size_t rawCap = (encBudget / 4) * 3;
    if (want > rawCap) want = rawCap;
    while (want > 0 &&
           fileReadEnvelopeLength(escapedPathLength, total, (size_t)offset, want,
                                  (size_t)offset + want >= total, "b64", true, privateTranscript) +
               ((want + 2) / 3) * 4 >= OUT_CAP) --want;
    if ((want == 0 && avail != 0) ||
        fileReadEnvelopeLength(escapedPathLength, total, (size_t)offset, want,
                               (size_t)offset + want >= total, "b64", true, privateTranscript) >= OUT_CAP) {
      f.close();
      return "Error: File path too long for this transport";
    }

    // Reserve once, before any binary send: writing metadata/data after this
    // point cannot require another allocation or return a partial JSON success.
    s_readJson.clear();
    if (!s_readJson.reserve(OUT_CAP)) {
      f.close();
      return "{\"success\":false,\"error\":\"OOM\"}";
    }

    if (want > 0) {
      buf = (uint8_t*)ps_alloc(want, AllocPref::PreferPsram, "fileread.chunk");
      if (!buf) {
        f.close();
        return "{\"success\":false,\"error\":\"OOM\"}";
      }
      if (offset > 0) f.seek((uint32_t)offset);
      got = f.read(buf, want);
    }
    f.close();
  }  // FS lock released here — reply build + BLE send below run lock-free

  bool eof = ((size_t)offset + got >= total);

#if ENABLE_BLUETOOTH
  // Raw-binary fast path for the companion app. When the caller passes `bin` over a
  // confidential BLE session (an established Secure Channel, or the phone link's console
  // stream), ship the chunk's bytes raw (a binary ver=0x02 Secure-Channel message, or a
  // BLOB chain on the console stream) and return ONLY the JSON metadata envelope
  // (enc:"raw", no "data" field). This drops base64's 33% expansion for bulk transfers
  // (map downloads) while keeping the same envelope the app already parses. The body is
  // sent FIRST so the app has it in hand when this JSON header arrives (BLE preserves
  // message order). Both the check and the send are fenced on this command's own session
  // epoch: a session renewed meanwhile gets nothing. Any non-BLE / non-confidential
  // caller — or a failed send — falls through to the base64/utf8 reply.
  if (wantBin && ctx.transport == SOURCE_BLUETOOTH) {
    // A BLE command carries its connection id as decimal text. Bluedroid
    // numbers connections from 0, so "0" is a live link; only an empty or
    // non-numeric id means there is no connection to send the body on.
    const char* sid = ctx.sid.c_str();
    uint32_t sidValue = 0;
    bool haveConn = sid && *sid;
    for (const char* p = sid; haveConn && *p; ++p) {
      haveConn = *p >= '0' && *p <= '9' &&
                 (sidValue = sidValue * 10 + (uint32_t)(*p - '0')) <= 0xFFFFu;
    }
    const uint16_t connId = (uint16_t)sidValue;
    const auto* command = static_cast<const CommandContext*>(currentCommandContext());
    const TransportSessionEpoch epoch = command ? command->transportSessionEpoch : 0;
    if (haveConn && bleSessionConfidential(connId, epoch)) {
      // Complete checked metadata BEFORE sending a body the client could accept.
      // The body is still transmitted first, then the executor sends this reply.
      if (!fileReadBuildReply(s_readJson, path, total, (size_t)offset,
                              buf, got, eof, "raw", false)) {
        if (buf) free(buf);
        return "Error: File response too large for this transport";
      }
      // got==0 (empty window at eof) ships no body — the header's len:0/eof says it all.
      bool sent = (got == 0) || bleSendBinaryToSession(connId, epoch, buf, got);
      if (sent) {
        if (buf) free(buf);
        return s_readJson.c_str();
      }
    }
  }
#endif

  bool useB64 = forceB64 || (buf && bytesNeedBase64(buf, got));
  // Measure escaped text before writing, so the base64 fallback never builds
  // an oversized first reply or keeps its high-water allocation alive.
  if (!useB64 &&
      fileReadEnvelopeLength(escapedPathLength, total, (size_t)offset, got, eof,
                             "utf8", true, privateTranscript) + jsonEscapedLength((const char*)buf, got) >= OUT_CAP - 1)
    useB64 = true;
  const bool built = fileReadBuildReply(s_readJson, path, total, (size_t)offset,
                                        buf, got, eof, useB64 ? "b64" : "utf8", true);

  if (buf) free(buf);
  if (!built) return "Error: File response too large for this transport";
  return s_readJson.c_str();
}

// True when `text` is base64 as base64Decode() reads it without dropping
// anything: only alphabet characters, at most two '=' and only at the end, and
// a count of alphabet characters that decodes to whole bytes (padded or not).
// An empty chunk is valid.
static bool base64ChunkIsValid(const String& text) {
  size_t symbols = 0, padding = 0;
  for (size_t i = 0; i < text.length(); i++) {
    const char c = text[i];
    if (c == '=') {
      padding++;
      continue;
    }
    const bool symbol = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '+' || c == '/';
    if (!symbol || padding > 0) return false;  // foreign character, or text after '='
    symbols++;
  }
  return padding <= 2 && symbols % 4 != 1;
}

// Chunked, permission-guarded file write for the companion app. BLE inbound is
// capped at one ~512-byte command per frame with no reassembly, so the app
// uploads a file as a sequence of small base64 chunks: offset 0 truncates/creates,
// later offsets must equal the current file size (strictly sequential append).
// `final` runs the post-save hooks. Returns a JSON envelope.
const char* cmd_filewrite(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!filesystemReady) return "Error: LittleFS not ready";

  EXT_RAM_BSS_ATTR static char respBuf[192];
  CommandArgs a(argsInput);
  String path;
  if (requireQuotedPath(a, 0, path) != nullptr)
    return "{\"success\":false,\"error\":\"path must be a quoted token\"}";
  if (!a.hasMinArgs(3))
    return "{\"success\":false,\"error\":\"usage: filewrite needs path, offset, b64\"}";
  long offset = a.argInt(1, -1);
  String b64 = a.arg(2);
  bool isFinal = false;
  for (int i = 3; i < a.count(); i++) {
    // A mistyped `final` would skip the post-save hooks without a word.
    if (a.arg(i) != "final") return "Error: Unknown option. Use final after the chunk to finish the file.";
    isFinal = true;
  }

  if (offset < 0) {
    snprintf(respBuf, sizeof(respBuf), "{\"success\":false,\"error\":\"Bad offset\"}");
    return respBuf;
  }

  const AuthContext& ctx = currentAuthContext();
  // Keep the explicit "Admin required" response for admin-only branches, matching
  // the web handler; openGuarded would also deny but with a vaguer message.
  // currentExecIsAdmin() rather than isAdminUser(ctx.user) — same question on
  // the installed identity, served from the per-task memo. See filesListingJsonForApp.
  if (isAdminOnlyPath(path) && !currentExecIsAdmin()) {
    snprintf(respBuf, sizeof(respBuf), "{\"success\":false,\"error\":\"Admin required\"}");
    return respBuf;
  }

  // A damaged chunk is refused before the file is opened: offset 0 truncates it.
  if (!base64ChunkIsValid(b64)) {
    return "Error: Chunk is not valid base64. Send the chunk again from the same offset.";
  }
  String bytes = base64Decode(b64);
  // No artificial size ceiling — a BLE upload streams one append at a time and never buffers the
  // whole file, so the only real limit is free storage (same policy as the web upload). The app
  // pre-checks the total against free space; if the volume fills anyway, the write below short-
  // writes and returns cleanly, so an oversized upload stops gracefully instead of corrupting.
  // (Deliberately no per-chunk VFS::getStats here: LittleFS.usedBytes() scans the FS and would
  // add that cost to every one of the thousands of chunks.)

  FsLockGuard _g("filewrite");
  // offset 0 -> "w" (truncate/create); else "a" (append).
  const char* mode = (offset == 0) ? "w" : "a";
  // Accounts below admin create files but never write to an existing one (the
  // path rules). A chunked upload writes into the file its own first chunk
  // created, so the uploads accounts started here are remembered: the same
  // account may append the next chunk (at the size the file reached), or
  // restart its own unfinished file at offset 0, as the system confined to
  // that one file. Anything else (another account, a file someone else
  // replaced meanwhile, an upload idle for 10 minutes) uses the caller's own
  // rights.
  struct UploadRecord { String user, path; long size; uint32_t lastMs; };
  static UploadRecord sUploads[4];
  constexpr uint32_t kUploadIdleMs = 10UL * 60UL * 1000UL;
  const uint32_t nowMs = millis();
  UploadRecord* record = nullptr;
  for (UploadRecord& r : sUploads) {
    if (r.path.length() && nowMs - r.lastMs > kUploadIdleMs) r = UploadRecord{};
    if (ctx.user.length() > 0 && r.user == ctx.user && r.path == path) record = &r;
  }
  AuthContext writer = ctx;
  if (record && !canEdit(path, ctx)) {
    // Only while the file is still the one this upload left behind: its size
    // is the one the last chunk produced (a file replaced meanwhile, by an
    // administrator or another upload, is not this account's to write).
    File probe = VFS::openGuarded(path, "r", ctx);
    const bool unchanged = probe && !probe.isDirectory() && (long)probe.size() == record->size;
    if (probe) probe.close();
    if (unchanged && (offset == 0 || offset == record->size))
      writer = VFS::systemAuth(path.c_str(), "filewrite upload");
  }
  File f = VFS::openGuarded(path, mode, writer, /*create=*/true);
  if (f && offset == 0 && !record) {
    // A new upload: take a free (or the oldest) record.
    UploadRecord* slot = &sUploads[0];
    for (UploadRecord& r : sUploads) {
      if (!r.path.length()) { slot = &r; break; }
      if (nowMs - r.lastMs > nowMs - slot->lastMs) slot = &r;
    }
    *slot = UploadRecord{ctx.user, path, 0, nowMs};
    record = slot;
  }
  if (!f) {
    snprintf(respBuf, sizeof(respBuf),
             "{\"success\":false,\"error\":\"Writes to this path are not allowed\"}");
    return respBuf;
  }
  // Sequential-integrity check: an append must land exactly at end-of-file. Report
  // the real size so the app can resync after a dropped/duplicated chunk.
  if (offset > 0 && (long)f.size() != offset) {
    long have = (long)f.size();
    f.close();
    snprintf(respBuf, sizeof(respBuf),
             "{\"success\":false,\"error\":\"Offset mismatch\",\"size\":%ld}", have);
    return respBuf;
  }

  size_t toWrite = bytes.length();
  size_t written = toWrite ? f.write((const uint8_t*)bytes.c_str(), toWrite) : 0;
  f.flush();
  long newSize = (long)f.size();
  f.close();

  if (record) {
    // The size the file now has: the next chunk starts there, and a restart
    // finds the file as this upload left it, also after a short write.
    record->size = newSize;
    record->lastMs = nowMs;
  }
  if (written != toWrite) {
    snprintf(respBuf, sizeof(respBuf),
             "{\"success\":false,\"error\":\"Write failed — storage full?\",\"size\":%ld}", newSize);
    return respBuf;
  }
  // A finished upload is forgotten: no later chunk may write into it.
  if (record && isFinal) *record = UploadRecord{};
  if (isFinal) runFileWritePostSaveHooks(path);

  snprintf(respBuf, sizeof(respBuf),
           "{\"success\":true,\"size\":%ld,\"final\":%s}", newSize, isFinal ? "true" : "false");
  return respBuf;
}

// filedelete is now a two-step interactive flow built on the CliMode
// framework's confirm mode. The flow:
//   1. cmd_filedelete validates the path and stages the path + caller
//      AuthContext in a stack candidate.
//   2. cliRequestConfirm() atomically publishes that candidate into
//      s_pendingFiledelete{Path,Ctx} only after the exact session acquires the
//      confirm slot. The addressed command result carries the prompt and
//      cmd_exec is free between inputs.
//   3. User's next command line is interpreted by confirm mode:
//        - "yes"/"y"/"true"/"1"/"on" -> filedelete_confirmed runs,
//          performs the actual delete, returns the result.
//        - anything else             -> filedelete_cancelled runs,
//          returns "Cancelled."
// Single-slot statics are safe because mode acquisition and payload
// publication happen under the same lock; a rejected foreign request cannot
// replace the winning session's payload.
static String      sPendingFiledeletePath;
static AuthContext sPendingFiledeleteCtx;  // captured by VALUE so it survives between commands

struct FiledeleteConfirmCandidate {
  const String* path;
  const AuthContext* ctx;
};

static void filedelete_confirm_accepted(void* opaque) {
  const FiledeleteConfirmCandidate* candidate =
      static_cast<const FiledeleteConfirmCandidate*>(opaque);
  if (!candidate || !candidate->path || !candidate->ctx) return;
  sPendingFiledeletePath = *candidate->path;
  sPendingFiledeleteCtx = *candidate->ctx;
}

// Perform the actual delete under `ctx`. Shared by the interactive confirm
// callback and the one-shot `filedelete <path> confirm` path. Returns a static
// buffer (the dispatcher copies it before the next command runs).
static const char* doFiledelete(const String& path, const AuthContext& ctx) {
  EXT_RAM_BSS_ATTR static char respBuf[256];

  if (!filesystemReady) return "Error: LittleFS not ready";

  // Re-check existence: something else could have removed the file in the
  // meantime (rare, but possible with concurrent SSE/MQTT writes; and the
  // interactive flow gives the user time to look at the prompt).
  if (!VFS::existsGuarded(path, ctx)) {
    return "Error: File no longer exists or access denied";
  }

  // If the file is the currently loaded map, unload it first to close the FD.
#if ENABLE_MAPS
  if (MapCore::hasValidMap() && path == String(MapCore::getCurrentMap().filepath)) {
    MapCore::unloadMap();
  }
#endif

  if (!VFS::removeGuarded(path, ctx)) {
    snprintf(respBuf, sizeof(respBuf),
             "Error: Failed to delete file (denied or fs error): %s", path.c_str());
    return respBuf;
  }
  // Status polls show the newest internal capacity reading at any age and the
  // web Files page one up to 10 s old; mark it stale so the next reader takes
  // one fresh reading. No walk here: the web and glasses Files pages ask for
  // the storage figure right after a delete themselves, and that request does
  // the one walk.
  if (VFS::getStorageType(path) != VFS::SDCARD) VFS::invalidateStatsSnapshot(VFS::INTERNAL);
  snprintf(respBuf, sizeof(respBuf), "Deleted file: %s", path.c_str());
  return respBuf;
}

static const char* filedelete_confirmed(void* /*userData*/) {
  return doFiledelete(sPendingFiledeletePath, sPendingFiledeleteCtx);
}

static const char* filedelete_cancelled(void* /*userData*/) {
  // Static buffer so the response survives until the dispatcher reads it.
  EXT_RAM_BSS_ATTR static char respBuf[160];
  snprintf(respBuf, sizeof(respBuf), "Cancelled. %s not deleted.",
           sPendingFiledeletePath.c_str());
  return respBuf;
}

const char* cmd_filedelete(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!filesystemReady) return "Error: LittleFS not ready";
  CommandArgs a(argsInput);
  String path;
  const char* qerr = requireQuotedPath(a, 0, path);
  if (qerr) return qerr;

  // One-shot confirm token for programmatic clients (companion app / BLE):
  // `filedelete "<path>" confirm` deletes immediately, skipping the interactive
  // two-step yes/no gate that a stateful console session needs. It's a BARE
  // token after the quoted path — so a file literally named "/foo confirm"
  // (quoted) can no longer have its own safety gate swallowed.
  bool oneShot = false;
  if (a.has(1)) {
    String tok = a.arg(1);
    if (!a.argWasQuoted(1) &&
        (tok == "confirm" || tok == "--yes" || tok == "-y" || tok == "yes")) {
      oneShot = true;
    } else {
      return "Error: unexpected argument — usage: filedelete \"<path>\" [confirm]";
    }
  }
  if (a.has(2)) return "Error: unexpected argument — usage: filedelete \"<path>\" [confirm]";

  const AuthContext& ctx = currentAuthContext();
  if (!VFS::existsGuarded(path, ctx)) return kFileReplyMissingOrDenied;

  if (oneShot) {
    return doFiledelete(path, ctx);
  }

  String prompt = "Confirm delete of " + path + "? (cannot be undone)";
  // Originating command line stored for the resolution audit -- shows up
  // in [CMD] log as "filedelete /foo (confirm: yes) -> Deleted file: /foo"
  // (or "(confirm: no) -> Cancelled. /foo not deleted." on cancel).
  String origCmd = "filedelete " + quotePath(path);
  FiledeleteConfirmCandidate candidate{&path, &ctx};
  if (!cliRequestConfirm(prompt, origCmd, filedelete_confirmed,
                         filedelete_cancelled, nullptr,
                         filedelete_confirm_accepted, &candidate)) {
    return "Error: cannot request confirm (another interactive mode is active)";
  }

  return cliConfirmPromptResponse();
}

// ============================================================================
// Filesystem Command Registry
// ============================================================================

// Where log lines go (B11): to the card, sealed, while one takes them, else to
// flash; why they are on flash when they are; and free space on each tier.
static const char* cmd_logtier(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  uint64_t lt = 0, lu = 0, lf = 0;
  (void)VFS::getStats(VFS::INTERNAL, lt, lu, lf);
  const VFS::LogCardStatus card = VFS::logCardStatus();
  const bool latched = VFS::isLogOverflowActive();
  const bool sdOk = VFS::isSdAvailable();
  uint64_t st = 0, su = 0, sf = 0;
  if (sdOk) VFS::getStats(VFS::SDCARD, st, su, sf);

  if (argWantsJson(argsInput)) {
    snprintf(getDebugBuffer(), 1024,
      "{\"schema\":2,\"tier\":\"%s\",\"sealed\":%s,\"cardFull\":%s,\"keyUnavailable\":%s,"
      "\"noKeyLines\":%lu,\"movedAside\":%lu,\"reserveDrops\":%lu,\"overflow\":%s,"
      "\"littlefs\":{\"free\":%lu,\"total\":%lu,\"used\":%lu},"
      "\"sd\":{\"available\":%s,\"total\":%llu,\"used\":%llu,\"free\":%llu}}",
      card.onCard ? "sd" : "littlefs", card.onCard ? "true" : "false",
      card.cardFull ? "true" : "false", card.keyUnavailable ? "true" : "false",
      (unsigned long)card.noKeyLines, (unsigned long)SealedLog::movedAsideCount(),
      (unsigned long)VFS::logReserveDrops(), latched ? "true" : "false",
      (unsigned long)VFS::getCachedLittleFsFree(), (unsigned long)lt,
      (unsigned long)lu,
      sdOk ? "true" : "false",
      (unsigned long long)st, (unsigned long long)su, (unsigned long long)sf);
    return getDebugBuffer();
  }

  const size_t flashFree = VFS::getCachedLittleFsFree();
  const char* where;
  if (card.onCard)              where = "the card, sealed with the device key";
  else if (card.keyUnavailable) where = "flash, unsealed (the device key is unavailable; the card is not written)";
  else if (card.cardFull)       where = "flash (the card is below its reserve)";
  else if (sdOk)                where = "flash (the card is not taking writes)";
  else                          where = "flash (no card)";

  char* buf = getDebugBuffer();
  int n = snprintf(buf, 1024,
      "Log lines go to: %s\n"
      "  LittleFS: %uKB used / %uKB total (%uKB free)%s\n",
      where,
      (unsigned)(lu / 1024), (unsigned)(lt / 1024), (unsigned)(flashFree / 1024),
      latched ? " - below the card reserve: LittleFS lines stop at the 100KB reserve" : "");
  if (n > 0 && n < 1024) {
    if (sdOk) {
      n += snprintf(buf + n, 1024 - n, "  SD card:  mounted - %uKB used / %uKB total (%uKB free)\n",
                    (unsigned)(su / 1024), (unsigned)(st / 1024), (unsigned)(sf / 1024));
    } else {
      n += snprintf(buf + n, 1024 - n, "  SD card:  not mounted\n");
    }
  }
  if (n > 0 && n < 1024) {
    n += snprintf(buf + n, 1024 - n,
                  "Lines dropped at the flash floor: %lu. Lines kept on flash for want of the key: %lu. "
                  "Card files moved aside (not this device's): %lu.\n"
                  "A card that is put in takes the lines from then on; one that is pulled sends them back to flash.",
                  (unsigned long)VFS::logReserveDrops(), (unsigned long)card.noKeyLines,
                  (unsigned long)SealedLog::movedAsideCount());
  }
  return buf;
}

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
// The file commands carry no admin flag: the path rule table below decides
// what each role may do, on every transport, as it does for the web file
// endpoints. Every handler acts through the guarded VFS as the caller.
const CommandEntry filesystemCommands[] = {
  { "files", "List files [\"path\"] | files json [\"path\"] | files stats json [\"path\"]", false, cmd_files,
    "files [\"path\"]            - List files in LittleFS (default '/')\n"
    "files json [\"path\"]       - List as JSON (app/BLE): {success,dirPerms,files[]}\n"
    "files stats json [\"path\"] - Storage usage JSON for the path's tier\n"
    "Paths are always double-quoted, e.g. files \"/logging_captures\"" },
  { "mkdir", "Create directory: \"<path>\"", false, cmd_mkdir, "Usage: mkdir \"<path>\"" },
  { "rmdir", "Remove directory: \"<path>\"", false, cmd_rmdir, "Usage: rmdir \"<path>\"" },
  { "filecreate", "Create file: \"<path>\"", false, cmd_filecreate, "Usage: filecreate \"<path>\"" },
  { "fileview", "View file (paged): \"<path>\" [page] [raw]", false, cmd_fileview, "Usage: fileview \"<path>\" [page] [raw]  (pages are ~3.5KB, split at line boundaries; JSON is re-indented unless raw)" },
  { "fileread", "Read file chunk as JSON: \"<path>\" [offset] [len] [b64|bin]", false, cmd_fileread,
    "fileread \"<path>\" [offset] [len] [b64|bin] - Chunked permission-guarded read (app/BLE).\n"
    "Returns {success,path,size,offset,len,eof,enc,data} (plus transcriptPath for transcripts); loop offset until eof.\n"
    "`bin` (authenticated BLE console only): sends the chunk as a raw binary frame and\n"
    "omits `data` (enc:\"raw\") — no base64 expansion, for fast bulk transfers like maps." },
  { "filewrite", "Write file chunk: \"<path>\" <offset> <b64chunk> [final]", false, cmd_filewrite,
    "filewrite \"<path>\" <offset> <b64chunk> [final] - Sequential chunked write (app/BLE).\n"
    "offset 0 truncates/creates; later offsets must equal current size; 'final' runs post-save hooks." },
  { "filedelete", "Delete file: \"<path>\" [confirm]", false, cmd_filedelete, "Usage: filedelete \"<path>\" [confirm]" },
  { "filerename", "Rename file: \"<oldpath>\" \"<newname>\"", false, cmd_filerename, "Usage: filerename \"<oldpath>\" \"<newname>\"" },
  { "logtier", "Show where log lines go (the card, sealed, or LittleFS).", false, cmd_logtier,
    "logtier             - Report where log lines go (the card first, sealed; else flash), why, and free space on each. [json]" },
};

const size_t filesystemCommandsCount = sizeof(filesystemCommands) / sizeof(filesystemCommands[0]);

// Registration handled by kCommandModules[] in System_Utils.cpp

// ============================================================================
// File Permissions — Table-Driven, Role-Aware
// ============================================================================
//
// Path rules expose three perm columns (user / admin / system). Effective
// roles at check time:
//   USER    — authenticated non-admin, non-guest
//   GUEST   — authenticated guest; uses userPerms masked to PERM_READ
//   ADMIN   — authenticated user where isAdminUser(ctx.user) == true
//   SUPER   — superadmin / bond-admin (unrestricted; no column)
//   SYSTEM  — internal trusted code (transport==SOURCE_INTERNAL && user=="system")
//
// Anonymous (empty ctx.user) callers are denied EVERYTHING regardless of
// rule. Reaching this state from FS code is a bug above; the deny + [PERM]
// log line surfaces the upstream auth gap.
//
// Permission flags (System_Filesystem.h):
//   PERM_READ   0x01  PERM_WRITE  0x02  PERM_DELETE 0x04
//   PERM_RENAME 0x08  PERM_CREATE 0x10  PERM_IMPORT 0x20
//   PERM_ALL    = OR of all six.
//
// Rule order matters: first match wins, so put more-specific paths first.
// ============================================================================

struct PathRule {
  const char* path;          // Path prefix (or exact path if exactMatch is true)
  uint8_t     userPerms;     // Bitmask granted to authenticated non-admin users
  uint8_t     adminPerms;    // Bitmask granted to admins (typically ⊇ userPerms)
  uint8_t     systemPerms;   // Bitmask granted to internal trusted code
  bool        exactMatch;    // true = match path exactly, false = prefix match
  bool        exemptSensitiveExt; // true = hasSensitiveExtension() does not block this path
                                  // Use for directories that intentionally hold .bin/etc.
                                  // (e.g. /system/llm/ holds model files)
};

// Columns: path, userPerms, adminPerms, systemPerms, exactMatch
//
// Sizing intent recap (preserves the prior single-column behavior, plus
// admin/system grants where the old `adminOnly` flag implied it):
//
//   Old `{perms=X, adminOnly=true}`  →  user=0, admin=X, system=PERM_ALL
//   Old `{perms=X, adminOnly=false}` →  user=X, admin=X, system=PERM_ALL
//   Old `{perms=0,  adminOnly=true}` →  user=0, admin=PERM_READ, system=PERM_ALL
static const PathRule kPathRules[] = {
  // Columns: path, userPerms, adminPerms, systemPerms, exactMatch, exemptSensitiveExt

  // ---- Sensitive credentials ----
  // Per-user settings and pending account requests hold password hashes:
  // super admin and system only (an admin below super could crack a super
  // admin's). Readers use systemAuth. Pending is a prefix row so its
  // .corrupt-N / .partial-N copies are covered too.
  {HW1_USER_SETTINGS_DIR,               0,         0,                                                  PERM_ALL,  false, false},
  {HW1_PENDING_USERS_JSON_PATH,         0,         0,                                                  PERM_ALL,  false, false},

  // ---- Immutable config files: read-only for admin, full for system ----
  {HW1_SETTINGS_JSON_PATH,              0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {HW1_DEBUG_JSON_PATH,                 0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {HW1_AUTOMATIONS_JSON_PATH,           0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {HW1_ESPNOW_DEVICES_JSON_PATH,        0,         PERM_READ,                                          PERM_ALL,  true,  false},

  // ---- TLS certificates: admin can list/delete/import; system full ----
  // Not exempt from the sensitive-extension block: an admin below super must
  // not read the HTTPS private key (or any .key/.pem/.crt) here. Readers use
  // systemAuth(Scopes::CERTS); certinfo shows the certificate.
  {"/system/certs/",                    0,         PERM_READ | PERM_DELETE | PERM_IMPORT,              PERM_ALL,  false, false},

  // ---- On-device LLM model files: admin can upload/read/delete .bin models ----
  // exemptSensitiveExt: .bin model files live here by design — this is NOT firmware.
  // PERM_WRITE + PERM_CREATE let the file-upload path overwrite an existing model
  // (canEdit) or create a new one (canCreate). PERM_IMPORT covers the import flow.
  {"/system/llm/",                      0,         PERM_READ | PERM_WRITE | PERM_CREATE | PERM_DELETE | PERM_IMPORT, PERM_ALL, false, true},

  // ---- Signed recovery OTA staging ----
  // Only superadmins (unrestricted role) and tightly scoped system code may
  // access firmware/manifest staging. Ordinary admins deliberately get zero:
  // uploading a .bin is equivalent to replacing the operating system.
  {"/system/ota/",                      0,         0,                                                  PERM_ALL, false, true},

  // ---- G2 animated icon packs (SD; test bench + web upload) ----
  {"/sd/g2_icon_animations/",           0,         PERM_READ | PERM_DELETE | PERM_IMPORT | PERM_CREATE, PERM_ALL, false, false},

  // ---- System logs: admin read-only; system full ----
  {"/system/sys_logs/",                 0,         PERM_READ,                                          PERM_ALL,  false, false},

  // ---- Protected root directories (browse only) ----
  {"/system",                           0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {"/logging_captures",                 0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {"/espnow",                           PERM_READ, PERM_READ,                                          PERM_ALL,  true,  false},
  {"/maps",                             PERM_READ, PERM_READ,                                          PERM_ALL,  true,  false},
  {"/sd",                               PERM_READ, PERM_READ,                                          PERM_ALL,  true,  false},

  // ---- General system paths: admin read-only; system full ----
  {"/system/",                          0,         PERM_READ,                                          PERM_ALL,  false, false},

  // ---- The card's twins of /system and /logging_captures ----
  // Auth does not fold /sd paths onto their primary (System_VFS.h Scopes), so
  // the system logs and captures that overflow to the card need their own
  // rows; without them they fell to the catch-all below.
  {"/sd/system",                        0,         PERM_READ,                                          PERM_ALL,  true,  false},
  {"/sd/system/",                       0,         PERM_READ,                                          PERM_ALL,  false, false},
  {"/sd/logging_captures",              0,         PERM_READ,                                          PERM_ALL,  true,  false},

  // ---- Logging captures: admin gets full run of the tree; system full ----
  // This is user CAPTURE data, not system config: admins could already read and
  // DELETE here but not CREATE, which is an incoherent gap — it is why
  // GpsTrackManager::saveTrack has to impersonate system just to write a track,
  // and why an admin could not hand-make a folder to drop a file into.
  {"/logging_captures/",                0,         PERM_READ | PERM_WRITE | PERM_DELETE | PERM_RENAME | PERM_CREATE | PERM_IMPORT, PERM_ALL, false, false},
  {"/sd/logging_captures/",             0,         PERM_READ | PERM_WRITE | PERM_DELETE | PERM_RENAME | PERM_CREATE | PERM_IMPORT, PERM_ALL, false, false},

  // ---- ESP-NOW inbox: admin tier; system full ----
  // Files a peer pushes (espnowsendfile, imagesend) and files an admin pulls
  // from the bonded peer (FS_GET, which can bring back its users.json or logs)
  // land in /espnow/received/<mac>/, written by the system identity. Users get
  // nothing here; admins keep what '/espnow/' gave them. Must precede it.
  {"/espnow/received",                  0,         PERM_READ | PERM_WRITE | PERM_DELETE,          PERM_ALL,  true,  false},
  {"/espnow/received/",                 0,         PERM_READ | PERM_WRITE | PERM_DELETE,          PERM_ALL,  false, false},

  // ---- ESP-NOW data: users read, create and upload like any user data
  // (owner rule for 1.0: never delete, rename or overwrite); admins keep read,
  // write and delete and may create and upload too; system full. Nothing
  // writes here on a user's behalf: inbound files land in /espnow/received/
  // above, written by the system identity confined to that folder.
  {"/espnow/",                          PERM_READ | PERM_CREATE | PERM_IMPORT,
                                        PERM_READ | PERM_WRITE | PERM_DELETE | PERM_CREATE | PERM_IMPORT, PERM_ALL, false, false},

  // ---- Device logs at the root: the battery logger owns /battery.csv, its
  // rotations (.1, .2) and its header staging file. Everyone signed in reads
  // it (the battery page); admins may clear it (`batterylog clear`); only the
  // system writes, creates or renames, so no account can replace the log the
  // admin battery page renders.
  {"/battery.csv",                      PERM_READ, PERM_READ | PERM_DELETE,                            PERM_ALL,  false, false},

  // ---- Raw STT captures (`sttraw`, admin bench tool): they hold every
  // account's continuous-STT audio, so admins read and delete; only the
  // system writes.
  {"/sd/stt_raw",                       0,         PERM_READ | PERM_DELETE,                            PERM_ALL,  true,  false},
  {"/sd/stt_raw/",                      0,         PERM_READ | PERM_DELETE,                            PERM_ALL,  false, false},

  // ---- Default: user data (maps, photos, recordings, etc.) ----
  // Accounts below admin read, create and upload new files, and never delete,
  // rename or overwrite an existing one (owner decision for 1.0): one rule
  // instead of per-user folders. A feature that rewrites its own file for any
  // account (waypoints, note save, transcript appends, a chunked upload's
  // later chunks) does that step as the system after its command's check.
  // Admins keep the full set; super admins and the system are unrestricted.
  {nullptr,                             PERM_READ | PERM_CREATE | PERM_IMPORT, PERM_ALL,              PERM_ALL,  false, false},
};

// Look up the first matching rule for a path. A prefix is compared in place:
// String::startsWith(const char*) would wrap each prefix tried in a String.
static const PathRule& lookupRule(const String& path) {
  for (size_t i = 0; i < sizeof(kPathRules) / sizeof(kPathRules[0]); i++) {
    const PathRule& rule = kPathRules[i];
    if (rule.path == nullptr) return rule;  // Default catch-all (must be last)
    if (rule.exactMatch) {
      if (path == rule.path) return rule;
    } else {
      const size_t prefixLength = strlen(rule.path);
      if (path.length() >= prefixLength && strncmp(path.c_str(), rule.path, prefixLength) == 0) return rule;
    }
  }
  return kPathRules[sizeof(kPathRules) / sizeof(kPathRules[0]) - 1];
}

// The two filename tests below read the path in place and answer what they
// answered on a lower-cased copy of it: String::toLowerCase stops at the first
// NUL, so a byte after one keeps its case; String::endsWith compares the whole
// tail; lastIndexOf and indexOf stop at the first NUL. The words compared are
// lower-case ASCII, which tolower makes only from 'A'..'Z'.
static char asciiLower(char c) {
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

// The lower-cased path ends with `suffix`.
static bool lowerEndsWith(const String& path, const char* suffix) {
  const char* text = path.c_str();
  const size_t length = path.length(), suffixLength = strlen(suffix);
  if (text == nullptr || length < suffixLength) return false;
  const size_t lowered = strlen(text);
  const size_t start = length - suffixLength;
  for (size_t i = 0; i < suffixLength; i++) {
    const char c = (start + i < lowered) ? asciiLower(text[start + i]) : text[start + i];
    if (c != suffix[i]) return false;  // a NUL never matches
  }
  return true;
}

// The lower-cased final segment of the path (after its last '/') contains `word`.
static bool lowerBaseNameContains(const String& path, const char* word) {
  const char* text = path.c_str();
  if (text == nullptr) return false;
  const char* lastSlash = strrchr(text, '/');
  const size_t base = lastSlash ? size_t(lastSlash - text) + 1 : 0;
  const size_t end = strlen(text), wordLength = strlen(word);
  for (size_t at = base; at + wordLength <= end; at++) {
    size_t k = 0;
    while (k < wordLength && asciiLower(text[at + k]) == word[k]) k++;
    if (k == wordLength) return true;
  }
  return false;
}

// ----------------------------------------------------------------------------
// Filename-based sensitivity check.
//
// Suffix-matched (NOT substring) so that benign filenames containing the
// substring "secret" or "password" aren't false-positive blocked. The
// previous indexOf()-based check would block "my-secret-notes.txt" but
// would also miss "config.crt" / "model.bin" / etc.
// ----------------------------------------------------------------------------
static bool hasSensitiveExtension(const String& path) {
  // Block specific extensions (suffix match).
  static const char* const kBlockedSuffixes[] = {
    ".key",  ".pem",  ".crt",  ".cert",  ".cer",   // TLS / cryptographic material
    ".credentials",                                 // generic credential file
    ".bin",  ".hex",  ".elf",                       // firmware images / executables
  };
  for (const char* sfx : kBlockedSuffixes) {
    if (lowerEndsWith(path, sfx)) return true;
  }

  // Block filenames whose final segment contains the words "password" or
  // "secret" (whole-name substring on the basename only, not the directory).
  if (lowerBaseNameContains(path, "password"))   return true;
  if (lowerBaseNameContains(path, "secret"))     return true;
  if (lowerBaseNameContains(path, "credential")) return true;

  return false;
}

// Image files: can be viewed but not text-edited.
static bool isImageFile(const String& path) {
  return (lowerEndsWith(path, ".jpg") || lowerEndsWith(path, ".jpeg") || lowerEndsWith(path, ".png") ||
          lowerEndsWith(path, ".gif") || lowerEndsWith(path, ".bmp") || lowerEndsWith(path, ".webp") ||
          lowerEndsWith(path, ".ico") || lowerEndsWith(path, ".avif") || lowerEndsWith(path, ".heif"));
}

// ============================================================================
// Path normalization
// ============================================================================
// Used by the guarded VFS layer (Phase 1+) before any rule lookup. Rejects
// path traversal, rejects empty paths, and rebuilds the path from its segments
// so the string the rule table sees is byte-identical to the one the I/O layer
// opens: leading slash forced, "//" collapsed, trailing slash stripped (except
// for "/" itself), no-op "." segments dropped, surrounding whitespace trimmed.
// Callers that fail this should treat the request as denied — `out` is
// undefined on failure.
bool normalizeFsPath(const String& in, String& out) {
  if (in.length() == 0) return false;

  // Reject ".." anywhere — even resolved-to-here ("/foo/bar/.." should
  // collapse to "/foo" but Arduino LittleFS does not collapse it, so the
  // permission check would see "/foo/bar/.." literally and either bypass
  // the rule (no startsWith match) or behave unpredictably). Easier and
  // safer to reject outright.
  if (in.indexOf("..") >= 0) return false;

  // Paths cross the command line as quoted tokens and the tokenizer has no
  // escape, so a literal double-quote is ambiguous — reject it (and control
  // chars) at this single chokepoint rather than in every producer.
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '"' || (unsigned char)c < 0x20) return false;
  }

  // Emit EXACTLY the string the I/O layer will act on. The rule table is
  // consulted on this string, and lookupRule() is a bare startsWith over rows
  // that all begin with '/', with a trailing catch-all granting PERM_ALL. Any
  // spelling the table fails to recognise therefore lands on the catch-all
  // while VFS::normalize + littlefs still resolve it to the real file — the
  // check and the open disagree. Three spellings did that before this rebuild:
  //   - no leading '/'       (VFS::normalize prepends one)
  //   - a "." segment        (littlefs skips it: lfs_dir_find, "skip '.'")
  //   - leading/trailing ' ' (VFS::normalize trims it)
  // Rebuilding from segments makes all three impossible by construction.
  // NOTE: only a segment that is exactly "." is dropped — dotFILES such as
  // /logging_captures/sensors/.anchors.csv must survive untouched.
  //
  // The text is read in place between the bounds String::trim() keeps (the
  // same isspace tests from each end; `in` holds no NUL by now), so no trimmed
  // copy is made. A caller that passes one String as both arguments gets the
  // copy the old code made, since `out` is cleared before `in` is read.
  if (&in == &out) {
    const String copy = in;
    return normalizeFsPath(copy, out);
  }
  const char* text = in.c_str();
  size_t i = 0;
  size_t n = in.length();
  while (i < n && isspace(text[i])) i++;
  while (n > i && isspace(text[n - 1])) n--;
  if (n == i) return false;

  out = "";
  out.reserve((n - i) + 1);
  while (i < n) {
    while (i < n && text[i] == '/') i++;           // skip a run of slashes
    const size_t start = i;
    while (i < n && text[i] != '/') i++;           // segment is [start, i)
    const size_t len = i - start;
    if (len == 0) continue;                        // trailing slash(es)
    if (len == 1 && text[start] == '.') continue;  // drop no-op "." segment
    out += '/';
    for (size_t k = start; k < i; k++) out += text[k];
  }
  if (out.length() == 0) out = "/";  // "/", "///", "/.", "/./" all mean root
  // B11: a card path in a spelling FatFs would resolve to another name (other
  // case of a protected folder, '\\', a trailing dot or space, an 8.3 alias)
  // is refused like "..": the rules below compare bytes, the card does not
  // (System_SdPathCore.h).
  if (sdpath::classify(out.c_str()) == sdpath::Verdict::Refused) return false;
  return true;
}

// ----------------------------------------------------------------------------
// Quoted-path contract helpers (see System_Filesystem.h). One definition that
// every path-taking command shares, so "how a path is read" lives in one place.
// ----------------------------------------------------------------------------
const char* requireQuotedPath(const CommandArgs& a, int idx, String& out) {
  if (a.unterminatedQuote())
    return "Error: unmatched quote — wrap the path, e.g. fileview \"/dir/name\"";
  if (!a.has(idx) || !a.argWasQuoted(idx))
    return "Error: path must be in quotes, e.g. fileview \"/system/notes\"";
  out = a.arg(idx);
  if (out.length() == 0)
    return "Error: path is empty — e.g. fileview \"/system/notes\"";
  if (!out.startsWith("/")) out = "/" + out;
  return nullptr;
}

const char* requireQuotedToken(const CommandArgs& a, int idx, String& out) {
  if (a.unterminatedQuote())
    return "Error: unmatched quote — wrap it in double-quotes, e.g. \"my file\"";
  if (!a.has(idx) || !a.argWasQuoted(idx))
    return "Error: name must be in quotes, e.g. \"my recording.wav\"";
  out = a.arg(idx);
  if (out.length() == 0)
    return "Error: name is empty";
  return nullptr;
}

String quotePath(const String& path) {
  String out;
  out.reserve(path.length() + 2);
  out = "\"";
  out += path;
  out += "\"";
  return out;
}

// ============================================================================
// Role resolution + permission lookup
// ============================================================================

enum class FsRole : uint8_t { ANON, GUEST, USER, ADMIN, SUPER, SYSTEM };

// SUPER and SYSTEM are the unrestricted roles: the path rules and the
// extension/image guards below do not apply to them. Everything that used to
// read "role is not SYSTEM" asks this instead, so the two stay in step.
static inline bool isUnrestrictedRole(FsRole r) {
  return r == FsRole::SYSTEM || r == FsRole::SUPER;
}

// The sensitive-extension guard strips READ/WRITE below super. Below admin it
// also strips CREATE/IMPORT, so a user cannot plant a .pem/.key/.bin (or a
// rename/move target with such a name) anywhere; admins keep those rights.
static inline uint8_t sensitiveExtensionPerms(FsRole r) {
  if (isUnrestrictedRole(r)) return 0;
  if (r == FsRole::ADMIN) return PERM_READ | PERM_WRITE;
  return PERM_READ | PERM_WRITE | PERM_CREATE | PERM_IMPORT;
}

static FsRole resolveRole(const AuthContext& ctx) {
  if (ctx.user.length() == 0) return FsRole::ANON;
  if (isSystemIdentity(ctx)) return FsRole::SYSTEM;
  // AuthBypass is a reserved execution identity used only when a transport's
  // require-auth policy is disabled.  It is not a users.json account, but it
  // intentionally retains the ordinary User filesystem tier.
  if (isAuthBypassUser(ctx.user)) return FsRole::USER;

  // The G2 EvenAI worker carries a non-transferable UART-session capability
  // as this exact synthetic tuple instead of copying a mutable UART username
  // across tasks.  Preserve only its existing ordinary-User filesystem tier;
  // neither the username nor SOURCE_INTERNAL alone is sufficient.
  if (isG2EvenAiIdentity(ctx)) {
    return FsRole::USER;
  }

#if ENABLE_BONDED_MODE
  // The bonded peer is another reserved, non-roster identity.  Preserve its
  // SUPER tier only for the live authenticated ESP-NOW bond session; a stale
  // or forged bond-admin string must fail closed below.
  if (ctx.user == kBondAdminUser) {
    return ctx.transport == SOURCE_ESPNOW && isSuperAdminUser(ctx.user)
               ? FsRole::SUPER
               : FsRole::ANON;
  }
#endif

  // Named accounts must resolve positively at the access boundary.  The
  // older isAdminUser()/isGuestUser() chain defaults an unknown/unreadable
  // account to User, which is suitable for legacy UI ranking but not for VFS
  // authorization.  This lookup is exact and rejects banned/malformed
  // accounts; a role comes only from the account's own entry (G-55).
  FsLockGuard roleGuard("filesystem.resolveRole");
  if (!roleGuard.held && !isFsLockedByCurrentTask()) return FsRole::ANON;
  // ONE read of users.json answers both questions. This used to be
  // getUserAuthorizationRole() followed by isSuperAdminUser(), each opening and
  // reading the same file — measured on hardware at ~36.5 ms apiece, so ~73 ms
  // per permission check, paid once per entry in a directory listing.
  // getUserRoleAndSuper() runs the same two parsers over the same bytes; the
  // precedence below is unchanged, including the bail-to-ANON before super is
  // ever consulted.
  String storedRole;
  bool isSuper = false;
  if (!getUserRoleAndSuper(ctx.user, storedRole, isSuper)) return FsRole::ANON;

  // Deliberate scope, chosen by the device owner: a superadmin has unrestricted
  // filesystem access on EVERY transport. That includes over the air — the
  // bonded ESP-NOW master resolves to super for the life of a valid bond
  // session (see isSuperAdminUser), so a bond peer gets the same unrestricted
  // read/write/delete across /system, certs, users and models that the local
  // web UI does. Narrowing this to local transports means gating on
  // ctx.transport here.
  // Check the effective owner fallback only after the positive roster lookup;
  // this preserves recovery for old no-superadmin rosters without allowing an
  // unknown name to fall through as User.
  if (isSuper) return FsRole::SUPER;
  // Guest shares the user path-rule column but is masked to PERM_READ in
  // permsForRole — view-only surface, no separate PathRule column needed.
  if (storedRole == kRoleGuest) return FsRole::GUEST;
  if (storedRole == kRoleSuperAdmin) return FsRole::SUPER;
  if (storedRole == kRoleAdmin) return FsRole::ADMIN;
  return storedRole == kRoleUser ? FsRole::USER : FsRole::ANON;
}

static const char* roleName(FsRole r) {
  switch (r) {
    case FsRole::ANON:   return "anon";
    case FsRole::GUEST:  return "guest";
    case FsRole::USER:   return "user";
    case FsRole::ADMIN:  return "admin";
    case FsRole::SUPER:  return "super";
    case FsRole::SYSTEM: return "system";
  }
  return "?";
}

static uint8_t permsForRole(const PathRule& rule, FsRole r) {
  switch (r) {
    case FsRole::ANON:   return 0;
    case FsRole::GUEST:  return (uint8_t)(rule.userPerms & PERM_READ);
    case FsRole::USER:   return rule.userPerms;
    case FsRole::ADMIN:  return rule.adminPerms;
    // Unrestricted by design: the path rules do not constrain super at all, so
    // this ignores the matched rule rather than reading a column from it. There
    // is deliberately no superPerms column — adding one would invite per-path
    // exceptions to creep back in and make "free rein" quietly untrue.
    case FsRole::SUPER:  return PERM_ALL;
    case FsRole::SYSTEM: return rule.systemPerms;
  }
  return 0;
}

// Capability scope: true if `path` (already normalized) is within `scope` (a
// path prefix). Empty scope = unconfined. Boundary-aware so "/sd/VIDEOS" does
// NOT match "/sd/VIDEOS_secret" — only the scope dir itself and paths beneath it.
// Compared in place: the base is the scope without its trailing slashes (the
// root keeps one), and the path is that base or begins with base + "/". The
// String comparisons this replaces stop at a NUL inside the base, so then the
// byte after the base is not asked.
static bool pathWithinScope(const String& path, const String& scope) {
  size_t baseLength = scope.length();
  if (baseLength == 0) return true;
  const char* base = scope.c_str();
  while (baseLength > 1 && base[baseLength - 1] == '/') baseLength--;
  const size_t length = path.length();
  if (length < baseLength || strncmp(path.c_str(), base, baseLength) != 0) return false;
  return length == baseLength || path.c_str()[baseLength] == '/' ||
         memchr(base, '\0', baseLength) != nullptr;
}

// Resolve a named account only for the private transcript tree. Ordinary file
// operations keep their established role-only cost/behavior. The listing view
// caches this ID under its already-held FS lock, so a roster change cannot
// transfer a directory mid-listing.
static uint32_t transcriptAccountId(const String& path, const String& user,
                                     FsRole role) {
  const auto kind = TranscriptPathPolicy::classify(path.c_str()).kind;
  uint32_t id = 0;
  if (role != FsRole::ANON && !isUnrestrictedRole(role) &&
      (kind == TranscriptPathPolicy::Kind::Root || kind == TranscriptPathPolicy::Kind::Owner))
    (void)getUserIdByUsername(user, id);
  return id;
}
static uint8_t transcriptPermissionMask(const String& path, uint32_t accountId,
                                        FsRole role) {
  static_assert(PERM_READ == TranscriptPathPolicy::kRead && PERM_ALL == TranscriptPathPolicy::kAll);
  return TranscriptPathPolicy::permissionMask(TranscriptPathPolicy::classify(path.c_str()),
                                               accountId, isUnrestrictedRole(role));
}

// Aggregate the six public permission decisions from inputs that have already
// been normalized/resolved. This is shared by the ordinary one-shot query and
// the lock-bound listing view so scope, sensitive-extension, and image masks
// cannot drift between the two paths. Pure and intentionally silent.
static uint8_t permissionsForResolvedRole(const String& normalizedPath,
                                          const String& scope,
                                          FsRole role, uint32_t accountId) {
  if (role == FsRole::ANON || !pathWithinScope(normalizedPath, scope)) return 0;

  const PathRule& rule = lookupRule(normalizedPath);
  uint8_t granted = permsForRole(rule, role) & transcriptPermissionMask(normalizedPath, accountId, role);
  if (!isUnrestrictedRole(role)) {
    if (!rule.exemptSensitiveExt && hasSensitiveExtension(normalizedPath)) {
      granted &= ~sensitiveExtensionPerms(role);
    }
    if (isImageFile(normalizedPath)) granted &= ~PERM_WRITE;
  }
  return granted;
}

namespace FsInternal {

LockedListingPermissions::LockedListingPermissions(const AuthContext& ctx)
    : lock_("filesystem.listingPermissions"),
      scope_(ctx.scope),
      user_(ctx.user),
      ownerTask_(xTaskGetCurrentTaskHandle()),
      role_(static_cast<uint8_t>(FsRole::ANON)),
      dynamicBond_(false),
      ready_(false) {
  // FsLockGuard reports held=false on same-task reentry, so ownership — not
  // lock_.held alone — is the validity condition.
  ready_ = ownerTask_ != nullptr && isFsLockedByCurrentTask();
  if (!ready_) return;

#if ENABLE_BONDED_MODE
  // Bond authority is a live session token protected outside gFsMutex. Mark
  // the exact eligible tuple dynamic even when its token is currently invalid,
  // so both valid->invalid and invalid->valid transitions are observed by the
  // next metadata query instead of freezing a SUPER/ANON answer.
  if (ctx.transport == SOURCE_ESPNOW && ctx.user == kBondAdminUser) {
    dynamicBond_ = true;
    return;
  }
#endif

  role_ = static_cast<uint8_t>(resolveRole(ctx));
}

bool LockedListingPermissions::ready() const {
  return ready_ && ownerTask_ == xTaskGetCurrentTaskHandle() &&
         isFsLockedByCurrentTask();
}

uint8_t LockedListingPermissions::forPath(const String& path) const {
  if (!ready()) return 0;

  String normalizedPath;
  if (!normalizeFsPath(path, normalizedPath)) return 0;

  FsRole role = static_cast<FsRole>(role_);
#if ENABLE_BONDED_MODE
  if (dynamicBond_) {
    role = isSuperAdminUser(kBondAdminUser) ? FsRole::SUPER : FsRole::ANON;
  }
#endif
  const auto transcriptKind = TranscriptPathPolicy::classify(normalizedPath.c_str()).kind;
  if (!transcriptAccountResolved_ &&
      (transcriptKind == TranscriptPathPolicy::Kind::Root || transcriptKind == TranscriptPathPolicy::Kind::Owner)) {
    transcriptAccountId_ = transcriptAccountId(normalizedPath, user_, role);
    transcriptAccountResolved_ = true;
  }
  return permissionsForResolvedRole(normalizedPath, scope_, role, transcriptAccountId_);
}

uint8_t LockedListingPermissions::forChildOf(const String& dirPath) const {
  if (!ready()) return 0;
  String testPath = dirPath;
  if (!testPath.endsWith("/")) testPath += "/";
  testPath += "_";
  return forPath(testPath);
}

}  // namespace FsInternal

// Single decision point. Pure: returns true/false, no logging. The
// per-denial [PERM] log line is emitted only at actual-access boundaries
// (VFS::*Guarded) via logFsAccessDeny() — see the comment on that function
// for the rationale. Calling checkPerm from an aggregate query like
// getPermissions() must NOT spam the log — those are UI button-state probes,
// not security events.
static bool checkPerm(const String& path, const AuthContext& ctx,
                      uint8_t needed,
                      bool sensitiveExtensionApplies,
                      bool imageEditApplies) {
  FsRole role = resolveRole(ctx);
  if (role == FsRole::ANON) return false;
  // Capability scope (defense-in-depth): a confined context may only touch its
  // own subtree, regardless of role. Empty scope (the default) is unconfined,
  // so this is a no-op for every existing context.
  if (!pathWithinScope(path, ctx.scope)) return false;
  // Directories marked exemptSensitiveExt (e.g. /system/llm/)
  // intentionally hold files with otherwise-blocked extensions (.bin, etc.)
  // and must not be caught by the blanket sensitive-extension guard. The role
  // is asked before the filename tests: system and super ignore their answers.
  const PathRule& rule = lookupRule(path);
  const bool sensitiveApplies = sensitiveExtensionApplies ||
                                (needed & sensitiveExtensionPerms(role) & (PERM_CREATE | PERM_IMPORT)) != 0;
  bool sensitiveBlocked = sensitiveApplies && !rule.exemptSensitiveExt
                          && !isUnrestrictedRole(role) && hasSensitiveExtension(path);
  if (sensitiveBlocked) return false;
  if (imageEditApplies && !isUnrestrictedRole(role) && isImageFile(path)) return false;
  uint8_t granted = permsForRole(rule, role) &
                    transcriptPermissionMask(path, transcriptAccountId(path, ctx.user, role), role);
  return (granted & needed) == needed;
}

// --- Public permission API (role-aware) ---
//
// All six canX() functions are pure queries — they decide true/false and
// stay silent. Use them freely for UI button-state computation (e.g.
// getPermissions in a file listing) without flooding the log.
//
// To audit an actual access denial, call logFsAccessDeny() yourself after
// canX returns false at the point where the access was being attempted
// (usually inside VFS::*Guarded — the caller of canX in those wrappers
// emits the log line themselves).

bool canRead   (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_READ,   /*sensitive*/ true,  /*imageEdit*/ false);
}
bool canEdit   (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_WRITE,  /*sensitive*/ true,  /*imageEdit*/ true);
}
bool canDelete (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_DELETE, /*sensitive*/ false, /*imageEdit*/ false);
}
bool canRename (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_RENAME, /*sensitive*/ false, /*imageEdit*/ false);
}
bool canCreate (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_CREATE, /*sensitive*/ false, /*imageEdit*/ false);
}
bool canImport (const String& path, const AuthContext& ctx) {
  return checkPerm(path, ctx, PERM_IMPORT, /*sensitive*/ false, /*imageEdit*/ false);
}

// Emit a single [PERM] DENY line for an actual access attempt that was
// refused. Re-runs role/rule resolution to format a useful message — only
// called on real denials, so the cost is bounded by how often legitimate
// access attempts are blocked.
//
// Why this exists as a separate function: the canX query API is silent so
// aggregate queries (getPermissions, isAdminOnlyPath, file-listing UI button
// state) don't spam the log. When VFS::openGuarded actually decides to
// refuse a read, IT calls this to record the security event.
//
// Gated by gDebugSubFlags.storagePermissions (default off). Allows muting
// the denial audit trail independently of other Storage debug subflags. The
// boot debug capture forces the sub-flag too: while it is off in the saved
// settings, its lines go to the boot file only.
void logFsAccessDeny(const String& path, const AuthContext& ctx,
                     uint8_t needed, const char* op) {
  const bool subOn = gDebugSubFlags.storagePermissions;
  if (!subOn && !gBootDebugCapturing) return;
#define PERM_DENYF(fmt, ...)                                  \
  do {                                                        \
    if (subOn) DEBUG_STORAGEF(fmt, ##__VA_ARGS__);            \
    else bootDebugCaptureF(fmt, ##__VA_ARGS__);               \
  } while (0)
  FsRole role = resolveRole(ctx);
  if (role == FsRole::ANON) {
    PERM_DENYF("[PERM] DENY %s '%s' role=anon user='' transport=%d (anonymous never permitted)",
               op, path.c_str(), (int)ctx.transport);
    return;
  }
  // Re-check the special-case denials so the log line names the actual reason.
  const PathRule& rule = lookupRule(path);
  bool sensitiveApplies = (needed & sensitiveExtensionPerms(role)) != 0;
  bool imageEditApplies = (needed == PERM_WRITE);
  if (sensitiveApplies && !rule.exemptSensitiveExt && !isUnrestrictedRole(role) && hasSensitiveExtension(path)) {
    PERM_DENYF("[PERM] DENY %s '%s' role=%s reason=sensitive-extension",
               op, path.c_str(), roleName(role));
    return;
  }
  if (imageEditApplies && !isUnrestrictedRole(role) && isImageFile(path)) {
    PERM_DENYF("[PERM] DENY %s '%s' role=%s reason=image-not-editable",
               op, path.c_str(), roleName(role));
    return;
  }
  uint8_t granted = permsForRole(rule, role) &
                    transcriptPermissionMask(path, transcriptAccountId(path, ctx.user, role), role);
  PERM_DENYF("[PERM] DENY %s '%s' role=%s granted=0x%02X needed=0x%02X",
             op, path.c_str(), roleName(role), (unsigned)granted, (unsigned)needed);
#undef PERM_DENYF
}

uint8_t getPermissions(const String& path, const AuthContext& ctx) {
  // One-shot/fallback UI metadata query. Repeated directory scans use the
  // lock-bound listing view above, which shares this same resolved-role helper.
  // The old aggregate implementation called six canX() functions, redundantly
  // resolving the role and path rule for each permission bit.
  // Aggregate metadata follows the same canonical-path and capability-scope
  // contract as VFS::*Guarded. Previously this function skipped both, so a
  // scoped system context could advertise buttons outside its own subtree even
  // though every real operation would be denied by checkPerm().
  String normalizedPath;
  if (!normalizeFsPath(path, normalizedPath)) return 0;
  const FsRole role = resolveRole(ctx);
  return permissionsForResolvedRole(normalizedPath, ctx.scope, role,
                                    transcriptAccountId(normalizedPath, ctx.user, role));
}

uint8_t getDirPerms(const String& dirPath, const AuthContext& ctx) {
  // Probe what permissions a child of this directory would receive.
  String testPath = dirPath;
  if (!testPath.endsWith("/")) testPath += "/";
  testPath += "_";
  return getPermissions(testPath, ctx);
}

// `isAdminOnlyPath` classifies the rule itself (does the path belong to the
// "admin/system territory" branch?) so it stays identity-free. Used by file
// listings to hide entire subtrees from non-admin browsers.
bool isAdminOnlyPath(const String& path) {
  const PathRule& rule = lookupRule(path);
  return rule.userPerms == 0 && (rule.adminPerms != 0 || rule.systemPerms != 0);
}

// ============================================================================
// File I/O Helpers (moved from .ino)
// ============================================================================

bool writeLineChecked(fs::File& file, const uint8_t* data, size_t length,
                      size_t& written) {
  const size_t bodyBytes = file.write(data, length);
  const size_t newlineBytes = file.write((uint8_t)'\n');
  written = bodyBytes + newlineBytes;
  return bodyBytes == length && newlineBytes == 1 && !file.getWriteError();
}

bool copyFileContents(fs::File& input, fs::File& output,
                      unsigned long& totalBytes, uint8_t& lastByte) {
  uint8_t chunk[512];
  while (input.available()) {
    int n = input.read(chunk, sizeof(chunk));
    if (n <= 0) break;
    if (output.write(chunk, (size_t)n) != (size_t)n) return false;
    totalBytes += (unsigned long)n;
    lastByte = chunk[n - 1];
  }
  return true;
}

bool readTextLimited(const char* path, String& out, size_t maxBytes, const AuthContext& ctx) {
  out = "";
  FsLockGuard guard("readTextLimited");
  File f = VFS::openGuarded(String(path), "r", ctx);
  if (!f) return false;
  out.reserve(maxBytes);
  const size_t chunk = 512;
  static char* buf = nullptr;
  if (!buf) {
    buf = (char*)ps_alloc(chunk, AllocPref::PreferPsram, "file.read");
    if (!buf) return false;
  }
  size_t total = 0;
  while (total < maxBytes) {
    size_t toRead = maxBytes - total;
    if (toRead > chunk) toRead = chunk;
    int n = f.readBytes(buf, toRead);
    if (n <= 0) break;
    for (int i = 0; i < n; ++i) out += buf[i];
    total += n;
  }
  f.close();
  return true;
}

// Log-overflow tiering implementation moved to System_VFS.cpp alongside the
// rest of the VFS dispatcher. See VFS::resolveOverflowPath,
// VFS::isLogOverflowActive, VFS::getCachedLittleFsFree.

// Capped logs: two ways to rotate (S-8).
//
// Two generations (every capped log except the three below): once the current
// file holds half its cap it is renamed to "<log>.1", replacing the older
// generation, and the next line starts a new file. One rename under the
// filesystem lock, no bytes copied; the two files together stay within the
// cap. Readers that want the whole log read "<log>.1", then "<log>" (the web
// Logging viewer does).
//
// Copy rotation (events.log, errors.log and crash-history.log in a build that
// serves file catch-up, ENABLE_ESPNOW_SEND): the catch-up ledger follows these
// by exact path and can follow a head trim but not a rename, so they keep the
// streaming + hysteresis rotation described next. In every other build they
// are two-generation logs too.
//
// The cap a caller passes is scaled to the LittleFS partition first (UP-03,
// System_LogCapsCore.h). A log above its new cap comes down at its next
// rotation; nothing is removed at boot.
//
// Streaming + hysteresis rotation.
//
// Previously this function slurped the whole file into a String and called
// String::remove(0, n) in a loop to trim old lines — O(N²) memmove, which
// under a flood of [ERROR] writes ate seconds of fs-lock time and once
// crashed the log_out task via a stack overflow.
//
// Now:
//   • Rotate trigger: when the appended file exceeds capBytes.
//   • Trim target:    capBytes * 85/100. Dropping to ~85% gives ~15% of
//     the cap as write room between rotations, so rotations amortize over
//     many appends instead of firing on every line past cap.
//   • Method: stream the surviving tail into a sibling ".tmp" file in 1 KB
//     chunks, then rename over the original. O(N) work, reused PSRAM buffer,
//     no large heap String allocations.
//
// LittleFS replaces the destination directly. SD retains its remove/rename
// sequence, which has a window where the log is missing; cleanupLogOrphan
// can recover a verified .tmp for paths included in boot recovery.
//
// A detected short append, or a reopened size that differs from what the
// append handle reported, returns false before any rotation: rotation only
// promotes a verified copy, and that copy needs about 85% of the cap in free
// space. The pre-0.99.97.3 writer rotated anyway and could replace the log
// with a partial copy; that lossy reclaim is deliberately gone.
//
// G-39: what replaced it left the cap unenforced. A copy that could not be
// written (no space for ~85% of the cap, no copy buffer) returned false with
// the line already appended, so every later line grew the file past its cap
// and repeated the failing copy under the FS lock until flash was full. Such a
// failure now restarts the log instead: a one-line marker naming how much was
// dropped, then the new line. The file stays within cap + one line and the
// next copy is a cap's worth of lines away. Failures on the READ side of the
// copy (open, seek, size or scan mismatch) still keep the original untouched:
// they say the file is not what the append saw, not that space ran out.
//
// The append itself honours the tier VFS::resolveLogPath names: a Refused
// resolution (LittleFS below the reserve, no usable card) drops the line and
// counts it, and a failed append on the card reports the card unwritable (with
// a backoff so it is not re-probed at once) and retries once on the tier the
// resolution then names.
//
// On the card (B11, 2026-11-22). The card comes first whenever it takes
// writes, and what is written there is sealed (System_SealedLog.h): the mark
// line with the device key's id goes first in every new file and in every
// rotation's copy, each log line is one sealed row (a flushed batch is sealed
// line by line), and a file that is not this device's sealed file is moved
// aside instead of appended to. The cap on the card is twice the nominal cap,
// counted in stored bytes (System_LogCapsCore.h, cardCap); the flash share
// does not apply there. The same two rotations run on the card: the rename
// starts a new marked file, the copy writes the mark and then the kept rows
// from a row boundary.

// Whether this build serves file catch-up (System_CatchupLedger.h). The three
// logs a collector fetches then keep the copy rotation; see
// System_LogCapsCore.h, followedByCatchup.
#if ENABLE_ESPNOW_SEND
static const bool kCatchupServesLogs = true;
#else
static const bool kCatchupServesLogs = false;
#endif

// --- capped-log writer: begin (test_capped_log_writes.py compiles from here to the end marker) ---
// Batch state (S-8). The table and its counters are in external BSS; the
// buffers, the log names and the mutex are PSRAM allocations made at mount
// (cappedLogsInit) and on a log's first line.
constexpr size_t kCappedLogSlots = 6;      // five batched logs today, one to spare
constexpr size_t kCappedLogPathSize = 80;  // a log's path as its callers name it
struct CappedLogSlot {
  char*    data;      // PSRAM, logcaps::kBatchCapacity bytes; nullptr: slot free
  size_t   capBytes;  // the cap its callers pass (not yet scaled)
  uint32_t firstMs;   // millis() of the oldest pending line
  uint16_t used;      // pending bytes
  uint16_t lines;     // pending lines
};
struct CappedLogState {
  CappedLogSlot     slots[kCappedLogSlots];
  char*             paths;           // PSRAM: kCappedLogSlots names of kCappedLogPathSize bytes
  char*             spare;           // PSRAM: the buffer a flush writes from
  SemaphoreHandle_t mutex;           // PSRAM; nullptr: no batching
  size_t            partitionBytes;  // LittleFS partition size (0: unknown, caps unscaled)
  volatile bool     pending;         // some buffer holds a line
  volatile bool     writeThrough;    // a restart was announced: no more batching this boot
  bool              flushing;        // a flush is writing (owned by the filesystem lock)
  bool              lateSweepDone;   // the two logs boot recovery does not list were checked
  volatile bool     loopRunning;     // the main loop has run: boot is over (cappedLogsNoteLoopRunning)
};
EXT_RAM_BSS_ATTR static CappedLogState sCappedLogs;

// One append of `data` to `dest`; true when the file holds all of it. A
// single line (`addNewline`) gets the CRLF println() writes; a flushed batch
// already carries one after each of its lines. `sz` is the post-write size and
// `written` the bytes the handle accepted.
//
// Capture the post-write size from the handle we already hold. In append mode
// ftell() (File::position) is the offset after the write, i.e. the new file
// size, and it costs nothing — it reads the FILE* and accounts for buffered
// bytes, so no flush and no stat. This used to be a SECOND VFS::open of the
// same 3-level path purely to call size(), on EVERY logged line, on all 20
// callers — a whole extra LittleFS open (~20 ms measured) for a number the
// append handle already knew. The read handle of a copy rotation is opened
// only when that rotation is actually due.
//
// B11: on the card the same append is sealed. The file is opened through
// SealedLog (the mark first in a new file; a file that is not this device's
// is moved aside; a torn last row gets its line end), each line of `data`
// becomes one sealed row, and `sz` and `written` count stored bytes. The
// append counts only once the file was flushed and has the size the rows
// make (SealedLog::settle): a pulled card fails neither write() nor flush().
// Nothing plain reaches the card. On a failure `taken` is how much of `data`
// the card verifiably holds (whole lines from its start), so the caller
// writes only the rest on flash.
static bool appendCappedSealedOnce(const String& dest, const char* data, size_t length,
                                   const AuthContext& ctx, size_t& sz, size_t& written, size_t& taken,
                                   const char* prepared = nullptr, size_t preparedLen = 0,
                                   const char* sealedFor = nullptr) {
  taken = 0;
  size_t stored = 0;
  File a = SealedLog::openAppend(dest, ctx, stored);
  if (!a) { STACK_TRACEF("appendLineWithCap.open_sealed_failed"); return false; }
  const size_t before = stored;
  // Prepared bytes were sealed for `sealedFor` before the filesystem lock.
  // They match a card write only when that path and `dest` are the same
  // class (the card twin shares the class; an unrelated path does not).
  const sealedlog::Class sealedClass = sealedFor ? sealedlog::classKind(sealedFor) : sealedlog::Class::None;
  const bool usePrepared = prepared && preparedLen > 0 &&
                           sealedClass != sealedlog::Class::None &&
                           sealedClass != sealedlog::Class::Path &&
                           sealedClass == sealedlog::classKind(dest.c_str());
  bool wrote;
  if (usePrepared) {
    wrote = SealedLog::writePrepared(a, dest, prepared, preparedLen, stored);
  } else {
    // An empty line is a row too (flash writes its CRLF).
    if (length == 0) { data = "\n"; length = 1; }
    // A row that was not sealed (the key) or not taken is a failure; so is a
    // file that, flushed, does not have the size the rows make.
    wrote = SealedLog::writeLines(a, dest, data, length, stored);
  }
  bool appended = SealedLog::settle(a, dest, stored) && wrote;
  if (!appended) {
    const size_t have = a.size();
    taken = have > before ? sealedlog::linesLanded(data, length, sealedlog::kMaxRowBytes, have - before) : 0;
    // Every line there after all (a write the handle reported short but the
    // card took): nothing is left to write.
    if (taken >= length && have >= before) { appended = true; stored = have; }
  }
  sz = stored;
  written = stored - before;
  a.close();
  STACK_TRACEF("appendLineWithCap.sealed_done sz=%u ok=%d", (unsigned)sz, appended ? 1 : 0);
  return appended;
}

static bool appendCappedLineOnce(const String& dest, const char* data, size_t length, bool addNewline,
                                 const AuthContext& ctx, size_t& sz, size_t& written, size_t& taken,
                                 const char* prepared = nullptr, size_t preparedLen = 0,
                                 const char* sealedFor = nullptr) {
  sz = 0;
  written = 0;
  taken = 0;
  if (SealedLog::appliesTo(dest)) return appendCappedSealedOnce(dest, data, length, ctx, sz, written, taken,
                                                                prepared, preparedLen, sealedFor);
  File a = VFS::openGuarded(dest, "a", ctx, true);
  if (!a) { STACK_TRACEF("appendLineWithCap.open_a_failed"); return false; }
  STACK_TRACEF("appendLineWithCap.opened_for_append");
  // The writes println(const String&) makes: the text, then CRLF.
  written = a.write(reinterpret_cast<const uint8_t*>(data), length);
  if (addNewline) written += a.println();
  const bool appended = written == length + (addNewline ? 2 : 0) && !a.getWriteError();  // CRLF
  STACK_TRACEF("appendLineWithCap.println_done");
  sz = a.position();
  a.close();
  STACK_TRACEF("appendLineWithCap.close_a_done sz=%u", (unsigned)sz);
  // Tell the VFS free-space cache how much data we just added (approximate —
  // LittleFS overhead isn't counted). Lets the overflow decision refresh on
  // the next check if enough cumulative writes have happened, instead of
  // trusting a stale 2s-old reading through a large write burst.
  VFS::noteLittleFsBytesWritten(written);
  return appended;
}

// G-39: the rotation copy could not be written, so hold the cap by starting
// the log over. Removing first releases the old blocks before anything new is
// written; the marker and the line are small enough for LittleFS to inline.
static bool restartCappedLog(const String& dest, const char* data, size_t length, bool addNewline,
                             size_t droppedBytes, const AuthContext& ctx) {
  if (!VFS::removeGuarded(dest, ctx)) { STACK_TRACEF("appendLineWithCap.restart_remove_failed"); return false; }
  char marker[80];
  snprintf(marker, sizeof(marker), "[LOG] rotation blocked (low space): %u older bytes dropped",
           (unsigned)droppedBytes);
  bool ok = false;
  if (SealedLog::appliesTo(dest)) {
    // B11: the restarted file on the card is a sealed file like any other:
    // the mark, then the marker line and the new line as sealed rows.
    size_t stored = 0;
    File sealed = SealedLog::openAppend(dest, ctx, stored);
    if (!sealed) { STACK_TRACEF("appendLineWithCap.restart_open_failed"); return false; }
    catchupNoteRestart(dest.c_str());
    ok = SealedLog::writeLines(sealed, dest, marker, strlen(marker), stored) &&
         SealedLog::writeLines(sealed, dest, data, length, stored);
    ok = SealedLog::settle(sealed, dest, stored) && ok;
    sealed.close();
  } else {
    File t = VFS::openGuarded(dest, "w", ctx, true);
    if (!t) { STACK_TRACEF("appendLineWithCap.restart_open_failed"); return false; }
    // File catch-up: the path now holds a new file (a new id); only notes it.
    catchupNoteRestart(dest.c_str());
    size_t n = t.println(marker);
    n += t.write(reinterpret_cast<const uint8_t*>(data), length);
    if (addNewline) n += t.println();
    ok = n == strlen(marker) + length + (addNewline ? 4 : 2) && !t.getWriteError();
    t.close();
    VFS::noteLittleFsBytesWritten(n);
  }
  Serial.printf("[FS] %s: rotation copy failed; log restarted to hold its cap\n", dest.c_str());
  STACK_TRACEF("appendLineWithCap.restarted ok=%d", ok ? 1 : 0);
  return ok;
}

// The newest `keepBytes` of the log at `destPath` (`sz` bytes, as the append
// handle reported), from the start of a line, copied into "<destPath>.tmp" and
// verified. Staged: the copy is complete and `tailStart` is the offset it
// starts at. NothingToDo: there is nothing to drop. KeepOriginal: the file is
// not what the append saw (open, size, seek or read failed); it stays as it
// is. CannotWrite: the copy could not be made (no buffer, no space).
//
// B11: on the card the copy is a sealed file of its own: the mark line is
// written first (`markBytes`, 0 on flash) and the kept rows follow from a row
// boundary, which is where the scan for the next line end already starts.
enum class LogTailStage : uint8_t { Staged, NothingToDo, KeepOriginal, CannotWrite };
static LogTailStage stageCappedLogTail(const String& destPath, size_t sz, size_t keepBytes,
                                       const AuthContext& ctx, String& tmpName, size_t& tailStart,
                                       size_t* markBytesOut = nullptr) {
  if (markBytesOut) *markBytesOut = 0;
  File r = VFS::openGuarded(destPath, "r", ctx);
  if (!r) { STACK_TRACEF("appendLineWithCap.open_r_failed"); return LogTailStage::KeepOriginal; }
  // close() cannot report a buffered append failure. Before discarding any
  // old data, require the reopened file to contain the size we observed.
  if (r.size() != sz) { r.close(); return LogTailStage::KeepOriginal; }

  STACK_TRACEF("appendLineWithCap.rotate_begin");
  if (keepBytes >= sz) { r.close(); return LogTailStage::NothingToDo; }  // defensive; shouldn't happen
  const size_t bytesToDrop = sz - keepBytes;

  // Seek to the first byte we intend to keep, then advance to the next
  // newline so we don't begin mid-line. Bounded scan: if no newline
  // within 4 KB, give up and accept the partial leading line (matches
  // old behaviour where a single line > cap was left alone).
  if (!r.seek(bytesToDrop)) { r.close(); return LogTailStage::KeepOriginal; }
  const size_t MAX_SCAN = 4096;
  for (size_t scanned = 0; scanned < MAX_SCAN; scanned++) {
    int c = r.read();
    if (c < 0) {
      const bool atEnd = r.position() == sz;
      r.close();
      // Keep the existing EOF policy; reject a premature read failure.
      return atEnd ? LogTailStage::NothingToDo : LogTailStage::KeepOriginal;
    }
    if (c == '\n') break;                    // cursor is now past the \n
  }
  tailStart = r.position();
  if (tailStart > sz) { r.close(); return LogTailStage::KeepOriginal; }
  const size_t tailBytes = sz - tailStart;

  // Stream the tail into a temp file. The copy buffer lives in PSRAM and
  // is allocated once per boot, then reused — keeping it off the log_out
  // task's stack. LittleFS internals already use several KB of stack in
  // deep write paths, and a 1 KB automatic here was enough to overflow
  // the task during a first-of-session error-log write.
  // The name is built in the String the caller keeps, not in a second path
  // buffer on this stack (log_out runs this on 6 KB). A String that could not
  // grow would still name the log itself, which the next line removes.
  tmpName = destPath;
  tmpName += ".tmp";
  if (tmpName.length() != destPath.length() + 4) { r.close(); return LogTailStage::KeepOriginal; }
  VFS::removeGuarded(tmpName, ctx);  // clear any stale .tmp from a prior crash

  static uint8_t* sRotateBuf = nullptr;
  static const size_t ROTATE_BUF_SIZE = 1024;
  if (!sRotateBuf) {
    sRotateBuf = (uint8_t*)ps_alloc(ROTATE_BUF_SIZE, AllocPref::PreferPsram, "logrot.buf");
    if (!sRotateBuf) {
      r.close();
      STACK_TRACEF("appendLineWithCap.rotatebuf_alloc_failed");
      return LogTailStage::CannotWrite;
    }
  }

  File w = VFS::openGuarded(tmpName, "w", ctx, true);
  if (!w) {
    r.close();
    STACK_TRACEF("appendLineWithCap.open_tmp_failed");
    return LogTailStage::CannotWrite;
  }
  STACK_TRACEF("appendLineWithCap.tmp_opened copying...");

  size_t markBytes = 0;
  if (SealedLog::appliesTo(destPath) && !SealedLog::writeMark(w, markBytes)) {
    r.close();
    w.close();
    VFS::removeGuarded(tmpName, ctx);
    STACK_TRACEF("appendLineWithCap.tmp_mark_failed");
    return LogTailStage::CannotWrite;
  }
  if (markBytesOut) *markBytesOut = markBytes;

  size_t copied = 0;
  bool readShort = false;
  while (copied < tailBytes) {
    const size_t remaining = tailBytes - copied;
    const size_t chunk = remaining < ROTATE_BUF_SIZE ? remaining : ROTATE_BUF_SIZE;
    int n = r.readBytes((char*)sRotateBuf, chunk);
    if (n <= 0) { readShort = true; break; }
    if (w.write(sRotateBuf, (size_t)n) != (size_t)n) break;
    copied += (size_t)n;
  }
  r.close();
  w.flush();
  const bool complete = copied == tailBytes && !w.getWriteError() &&
                        w.size() == markBytes + tailBytes;
  w.close();
  STACK_TRACEF("appendLineWithCap.copy_done bytes=%u", (unsigned)copied);
  if (!complete) {
    VFS::removeGuarded(tmpName, ctx);
    STACK_TRACEF("appendLineWithCap.incomplete_copy");
    // G-39: a copy the original could not feed keeps the original; a copy
    // that could not be WRITTEN (the low-space case) is the caller's to hold
    // the cap another way.
    return readShort ? LogTailStage::KeepOriginal : LogTailStage::CannotWrite;
  }
  return LogTailStage::Staged;
}

// Two-generation rotation: the current file (`sz` bytes, past its generation
// size) becomes "<dest>.1" and the next append starts a new file. One rename,
// no data copied. LittleFS replaces the older generation in the same step; FAT
// refuses a rename onto an existing file, so the SD mirror removes it first
// (a power cut between the two leaves only the current file: the older
// generation is lost, nothing needs recovery).
//
// A file far past its generation size was left by older firmware with a
// larger cap (UP-03, or the one-file logs before S-8). Renaming it whole
// would keep it above the cap until the rotation after next, so its newest
// generation is copied to "<dest>.1" once and the file removed. If that copy
// cannot be made the whole file is renamed after all: nothing is lost and it
// is replaced at the next rotation.
//
// `copyAllowed` false (boot is not over, and older firmware would not have cut
// the file at this line either): an oversized file is left as it is and the
// line just appended stays on it; the first write after boot cuts it.
static bool rotateCappedLogByRename(const String& destPath, size_t sz, size_t generation,
                                    const AuthContext& ctx, bool copyAllowed) {
  const bool oversized = sz > generation + logcaps::kGenerationSlack;
  if (oversized && !copyAllowed) {
    STACK_TRACEF("appendLineWithCap.oversize_cut_after_boot");
    return true;
  }
  String olderName = destPath;
  olderName += ".1";
  // A String that could not grow names the log itself: leave it for the next line.
  if (olderName.length() != destPath.length() + 2) return false;
  const bool onSd = VFS::getStorageType(destPath) == VFS::SDCARD;
  if (oversized) {
    String tmpName;
    size_t tailStart = 0;
    if (stageCappedLogTail(destPath, sz, generation, ctx, tmpName, tailStart) == LogTailStage::Staged) {
      if (onSd) VFS::removeGuarded(olderName, ctx);
      if (VFS::renameGuarded(tmpName, olderName, ctx)) {
        STACK_TRACEF("appendLineWithCap.oversize_cut kept_from=%u", (unsigned)tailStart);
        return VFS::removeGuarded(destPath, ctx);
      }
      VFS::removeGuarded(tmpName, ctx);
    }
  }
  if (onSd) VFS::removeGuarded(olderName, ctx);
  if (!VFS::renameGuarded(destPath, olderName, ctx)) {
    STACK_TRACEF("appendLineWithCap.generation_rename_failed");
    return false;
  }
  STACK_TRACEF("appendLineWithCap.generation_rotated");
  return true;
}

// True for a log that keeps the copy rotation (see System_LogCapsCore.h,
// followedByCatchup): only in a build that serves file catch-up.
static bool cappedLogKeepsCopyRotation(const char* path) {
  return kCatchupServesLogs && logcaps::followedByCatchup(path);
}

// Appends `data` (one line, or a batch of CRLF-terminated lines counted in
// `lines`) to the capped log `path` and rotates it when due. `nominalCap` is
// the cap the caller named and `capBytes` that cap scaled to this volume. The
// caller holds the filesystem lock.
static bool cappedLogWrite(const char* path, const char* data, size_t length, bool addNewline,
                           unsigned lines, size_t nominalCap,
                           const char* prepared = nullptr, size_t preparedLen = 0) {
  // Resolve destination: the card twin while a card takes log lines (B11),
  // else the LittleFS path.
  char dest[128];
  if (VFS::resolveLogPath(path, length + 512, dest, sizeof(dest)) == VFS::LogTier::Refused) {
    // G-39: LittleFS is below the reserve and no card takes the overflow.
    for (unsigned i = 0; i < lines; ++i) VFS::noteLogReserveDrop();
    STACK_TRACEF("appendLineWithCap.reserve_refused");
    return false;
  }
  STACK_TRACEF("appendLineWithCap.resolved dest=%s", dest);
  // trusted: the capped-log writer, confined to the sys_logs tree of the tier
  // the overflow latch resolved. Every caller's path lives there; one that
  // does not is refused by the scope and shows up as a [PERM] line.
  // destPath is `dest` as the guarded calls take it, made once per resolved
  // tier rather than once per call.
  String destPath(dest);
  AuthContext ctx = VFS::systemAuth(VFS::sysLogScopeFor(destPath), "log.append");

  // 1. Append — fast path, one open for a line or a whole batch.
  size_t sz = 0;
  size_t written = 0;
  size_t taken = 0;
  bool appended = appendCappedLineOnce(destPath, data, length, addNewline, ctx, sz, written, taken,
                                       prepared, preparedLen, path);
  if (!appended && VFS::getStorageType(destPath) == VFS::SDCARD &&
      VFS::getStorageType(String(path)) != VFS::SDCARD) {
    // G-39: this line went to a card that no longer takes writes (yanked SPI
    // or detect-less SDMMC card), or to a card file that cannot be written
    // while the card is fine (damaged, a directory in its place). Report it:
    // a failed card stops being chosen for every log for a while, a failed
    // file only for this log, for longer each time (noteLogCardFileFailure).
    // Then retry once wherever the line resolves now: flash while free space
    // is above the floor, otherwise a counted drop. Lines of a batch the card
    // verifiably took are not written a second time.
    VFS::noteLogCardFileFailure(path, "log.append");
    if (VFS::resolveLogPath(path, length + 512, dest, sizeof(dest)) == VFS::LogTier::Refused) {
      for (unsigned i = 0; i < lines; ++i) VFS::noteLogReserveDrop();
      STACK_TRACEF("appendLineWithCap.sd_failed_reserve_refused");
      return false;
    }
    destPath = dest;
    ctx = VFS::systemAuth(VFS::sysLogScopeFor(destPath), "log.append");
    if (taken > length) taken = length;
    data += taken;
    length -= taken;
    appended = appendCappedLineOnce(destPath, data, length, addNewline, ctx, sz, written, taken);
  }
  if (!appended) { STACK_TRACEF("appendLineWithCap.short_append"); return false; }

  // 2. Check size. The size came from the append handle above, so the common
  //    path (no rotation) returns without opening the file a second time.
  //    A two-generation log rotates at half its cap, a copy-rotated one at
  //    its cap. The cap is the caller's scaled to the LittleFS partition on
  //    flash, and twice the caller's in stored bytes on the card (B11).
  const size_t capBytes = SealedLog::appliesTo(destPath)
                              ? logcaps::cardCap(nominalCap)
                              : logcaps::scaledCap(nominalCap, sCappedLogs.partitionBytes);
  const bool copyRotation = cappedLogKeepsCopyRotation(path);
  const size_t limit = copyRotation ? capBytes : logcaps::generationBytes(capBytes);
  STACK_TRACEF("appendLineWithCap.size_checked sz=%u limit=%u", (unsigned)sz, (unsigned)limit);
  if (sz <= limit) { STACK_TRACEF("appendLineWithCap.no_rotate_exit"); return true; }
  // Boot does not wait for the cuts this firmware brings to a device that is
  // updated: a log older firmware left above its new, smaller size is copied
  // (up to half its cap, under the filesystem lock) the first time it is
  // written, and every boot writes to the login logs from setup() and to the
  // event logs seconds later. Until the main loop runs, a file is copied only
  // where older firmware copied too, above the cap its caller names; the
  // first write after boot does the rest. A plain generation rename copies
  // nothing and is not put off.
  const bool copyAllowed = logcaps::copyAllowedNow(sCappedLogs.loopRunning, sz, nominalCap);
  if (!copyRotation) return rotateCappedLogByRename(destPath, sz, limit, ctx, copyAllowed);
  if (!copyAllowed) { STACK_TRACEF("appendLineWithCap.copy_rotation_after_boot"); return true; }

  // 3. Copy rotation — only now is a read handle worth its open. Drop enough
  //    bytes that the survivors are ~85% of cap.
  String tmpName;
  size_t tailStart = 0, markBytes = 0;
  switch (stageCappedLogTail(destPath, sz, (capBytes * 85) / 100, ctx, tmpName, tailStart, &markBytes)) {
    case LogTailStage::NothingToDo:  return true;
    case LogTailStage::KeepOriginal: return false;
    case LogTailStage::CannotWrite:  // G-39: hold the cap
      return restartCappedLog(destPath, data, length, addNewline,
                              sz > written ? sz - written : 0, ctx);
    case LogTailStage::Staged:       break;
  }

  // 4. LittleFS can replace the original directly, preserving it on rename
  // failure. SD's FAT backend requires an absent destination; retain its
  // existing recovery protocol, now only with a checked complete temp file.
  const bool onSd = VFS::getStorageType(destPath) == VFS::SDCARD;
  if (onSd) {
    if (!VFS::removeGuarded(destPath, ctx)) {
      VFS::removeGuarded(tmpName, ctx);
      STACK_TRACEF("appendLineWithCap.remove_orig_failed");
      return false;
    }
  }
  if (!VFS::renameGuarded(tmpName, destPath, ctx)) {
    if (!onSd) VFS::removeGuarded(tmpName, ctx);
    STACK_TRACEF("appendLineWithCap.rename_failed");
    return false;
  }
  // File catch-up: the first tailStart bytes are gone, the file keeps its id
  // (System_CatchupLedger: no I/O, no logging, a spinlock only). A sealed copy
  // on the card starts with the same mark line the old file started with, so
  // what is gone there is the rows between the mark and the kept tail.
  catchupNoteTrim(dest, tailStart > markBytes ? tailStart - markBytes : 0);
  STACK_TRACEF("appendLineWithCap.rotate_complete");
  return true;
}

// ---------------------------------------------------------------------------
// Batching (S-8). Each open-append-close costs a flash block erase, so the
// lines of a batched log wait in a PSRAM buffer and reach the file in one
// append: when about 2 KB is pending, when the oldest line is 1.5 s old (the
// log task looks every 500 ms, cappedLogsFlushDue) or 2 s old at the next
// line, before a reader opens the log (VFS::openGuarded), and for good once a
// restart is announced (cappedLogsFlush(true)). The login logs and the crash
// history are never held (logcaps::writesThrough).
//
// Up to 2 s of error, event and audit lines are therefore lost when the
// device dies without a restart being announced: a panic, a watchdog or
// brownout reset, a power cut.
//
// Locks: the filesystem lock, then the batch mutex. An appender takes only
// the mutex; whoever flushes holds the filesystem lock, swaps the full buffer
// for the spare one under the mutex and writes it after releasing the mutex,
// so no appender waits for flash. Without PSRAM (no mutex, no buffers) every
// line is written through as before.
// ---------------------------------------------------------------------------
static CappedLogSlot* cappedLogSlotFor(const char* path, bool claim) {
  CappedLogState& s = sCappedLogs;
  CappedLogSlot* freeSlot = nullptr;
  for (CappedLogSlot& slot : s.slots) {
    if (slot.data) {
      if (strcmp(s.paths + (&slot - s.slots) * kCappedLogPathSize, path) == 0) return &slot;
    } else if (!freeSlot) {
      freeSlot = &slot;
    }
  }
  if (!claim || !freeSlot || strlen(path) >= kCappedLogPathSize) return nullptr;
  freeSlot->data = static_cast<char*>(ps_alloc(logcaps::kBatchCapacity, AllocPref::RequirePsram, "log.batch"));
  if (!freeSlot->data) return nullptr;
  memcpy(s.paths + (freeSlot - s.slots) * kCappedLogPathSize, path, strlen(path) + 1);
  freeSlot->used = 0;
  freeSlot->lines = 0;
  return freeSlot;
}

// Plaintext pulled out of the batch slots so it can be sealed before the
// filesystem lock. One buffer for every slot; the sealed bytes are allocated
// for the flush and freed after the write.
constexpr size_t kSealPlainBytes = kCappedLogSlots * logcaps::kBatchCapacity;
struct PulledBatch {
  char     path[kCappedLogPathSize];
  size_t   capBytes;
  unsigned lines;
  size_t   plainOff;
  size_t   plainLen;
  size_t   sealedOff;
  size_t   sealedLen;
  bool     prepared;
};
static char* sSealPlain = nullptr;
static std::atomic<bool> sSealBusy{false};

// The card twin of a system log, boot debug file, capture or transcript is
// the same class as the flash path, so the sealed bytes do not depend on
// which tier the line lands on. A path sealed for its exact spelling does:
// sealing that before the tier is known would bind the row to the wrong place.
static bool sealClassSharedWithCard(const char* path) {
  switch (sealedlog::classKind(path)) {
    case sealedlog::Class::SysLog:
    case sealedlog::Class::BootDebug:
    case sealedlog::Class::Capture:
    case sealedlog::Class::Transcript:
      return true;
    default:
      return false;
  }
}

static size_t sealedBytesFor(const char* data, size_t length) {
  size_t at = 0, stored = 0;
  while (at < length) {
    size_t lineLength = 0, lineBytes = 0;
    sealedlog::nextLine(data + at, length - at, lineLength, lineBytes);
    const char* line = data + at;
    size_t left = lineLength;
    do {
      const size_t take = sealedlog::nextRowLength(line, left);
      stored += sealedlog::sealedRowBytes(take);
      line += take;
      left -= take;
    } while (left > 0);
    at += lineBytes;
  }
  return stored;
}

// Copies the pending lines out, seals the ones whose class the card shares,
// then holds the filesystem lock only for the card or flash write. `only`
// flushes that slot; null flushes every slot, and a non-zero `agedMs` only
// the ones whose oldest line is that old.
//
// False means nothing was taken out of the slots: this task already holds
// the filesystem lock, or the staging buffer is busy or missing. The caller
// writes the slots itself, still under its lock. True means this function
// finished the flush, including a flush that found nothing due.
static bool flushOutsideLock(uint32_t agedMs, CappedLogSlot* only) {
  CappedLogState& s = sCappedLogs;
  if (isFsLockedByCurrentTask() || !s.mutex) return false;
  if (sSealBusy.exchange(true, std::memory_order_acq_rel)) return false;
  if (!sSealPlain) {
    sSealPlain = static_cast<char*>(ps_alloc(kSealPlainBytes, AllocPref::PreferPsram, "log.sealplain"));
  }
  if (!sSealPlain) {
    sSealBusy.store(false, std::memory_order_release);
    return false;
  }

  PulledBatch pulled[kCappedLogSlots];
  unsigned count = 0;
  size_t plainUsed = 0;
  xSemaphoreTake(s.mutex, portMAX_DELAY);
  if (s.flushing) {
    xSemaphoreGive(s.mutex);
    sSealBusy.store(false, std::memory_order_release);
    return false;
  }
  for (CappedLogSlot& slot : s.slots) {
    if (only && &slot != only) continue;
    if (!slot.data || slot.used == 0) continue;
    if (agedMs != 0 && !logcaps::batchAged(millis(), slot.firstMs, agedMs)) continue;
    if (plainUsed + slot.used > kSealPlainBytes) break;
    PulledBatch& item = pulled[count];
    const char* path = s.paths + (&slot - s.slots) * kCappedLogPathSize;
    memcpy(item.path, path, kCappedLogPathSize);
    item.capBytes = slot.capBytes;
    item.lines = slot.lines;
    item.plainOff = plainUsed;
    item.plainLen = slot.used;
    item.sealedOff = 0;
    item.sealedLen = 0;
    item.prepared = false;
    memcpy(sSealPlain + plainUsed, slot.data, slot.used);
    plainUsed += slot.used;
    slot.used = 0;
    slot.lines = 0;
    ++count;
  }
  if (count == 0) {
    xSemaphoreGive(s.mutex);
    sSealBusy.store(false, std::memory_order_release);
    return true;
  }
  bool pending = false;
  for (const CappedLogSlot& other : s.slots) pending = pending || (other.data && other.used != 0);
  s.pending = pending;
  s.flushing = true;
  xSemaphoreGive(s.mutex);

  size_t sealedNeed = 0;
  for (unsigned i = 0; i < count; ++i) {
    if (!sealClassSharedWithCard(pulled[i].path)) continue;
    sealedNeed += sealedBytesFor(sSealPlain + pulled[i].plainOff, pulled[i].plainLen);
  }
  char* sealed = sealedNeed
                     ? static_cast<char*>(ps_alloc(sealedNeed, AllocPref::PreferPsram, "log.sealbatch"))
                     : nullptr;
  if (sealed) {
    size_t off = 0;
    for (unsigned i = 0; i < count; ++i) {
      if (!sealClassSharedWithCard(pulled[i].path)) continue;
      size_t written = 0;
      const char* plain = sSealPlain + pulled[i].plainOff;
      if (!SealedLog::sealLines(pulled[i].path, plain, pulled[i].plainLen, sealed + off,
                                sealedNeed - off, written)) {
        continue;
      }
      pulled[i].prepared = true;
      pulled[i].sealedOff = off;
      pulled[i].sealedLen = written;
      off += written;
    }
  }

  {
    // The filesystem lock covers the card or flash write only. Sealing the
    // rows happened above, before this guard.
    FsLockGuard guard("cappedLogs.flush");
    for (unsigned i = 0; i < count; ++i) {
      const PulledBatch& item = pulled[i];
      const char* prepared = item.prepared ? sealed + item.sealedOff : nullptr;
      cappedLogWrite(item.path, sSealPlain + item.plainOff, item.plainLen, false, item.lines,
                     item.capBytes, prepared, item.prepared ? item.sealedLen : 0);
    }
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    s.flushing = false;
    xSemaphoreGive(s.mutex);
  }
  if (sealed) ps_free(sealed);
  sSealBusy.store(false, std::memory_order_release);
  return true;
}

// Writes what `slot` holds. With `agedMs`, only when its oldest line is that
// old. The caller holds the filesystem lock.
static bool cappedLogFlushSlotLocked(CappedLogSlot& slot, uint32_t agedMs) {
  CappedLogState& s = sCappedLogs;
  // A flush that reaches itself again (the same task: the filesystem lock is
  // reentrant) would reuse the spare buffer the outer write is reading.
  if (s.flushing) return true;
  xSemaphoreTake(s.mutex, portMAX_DELAY);
  if (!slot.data || slot.used == 0 ||
      (agedMs != 0 && !logcaps::batchAged(millis(), slot.firstMs, agedMs))) {
    xSemaphoreGive(s.mutex);
    return true;
  }
  char* const batch = slot.data;
  const size_t length = slot.used;
  const unsigned lines = slot.lines;
  const size_t capBytes = slot.capBytes;
  slot.data = s.spare;
  s.spare = batch;  // owned by the filesystem lock until the write is done
  slot.used = 0;
  slot.lines = 0;
  bool pending = false;
  for (const CappedLogSlot& other : s.slots) pending = pending || (other.data && other.used != 0);
  s.pending = pending;
  xSemaphoreGive(s.mutex);
  s.flushing = true;
  const bool ok = cappedLogWrite(s.paths + (&slot - s.slots) * kCappedLogPathSize, batch, length, false, lines,
                                 capBytes);
  s.flushing = false;
  return ok;
}

// Takes `line` into its log's buffer; false when it has to be written through
// (no batching, a write-through log, no free slot, a line too long).
static bool cappedLogBatchLine(const char* path, const char* line, size_t lineLength, size_t capBytes) {
  CappedLogState& s = sCappedLogs;
  if (!s.mutex || s.writeThrough || logcaps::writesThrough(path) ||
      lineLength + 2 > logcaps::kBatchCapacity) return false;
  for (int attempt = 0; attempt < 2; ++attempt) {
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    CappedLogSlot* slot = s.writeThrough ? nullptr : cappedLogSlotFor(path, true);
    if (!slot) {
      xSemaphoreGive(s.mutex);
      return false;
    }
    if (slot->used + lineLength + 2 <= logcaps::kBatchCapacity) {
      const uint32_t now = millis();
      if (slot->used == 0) slot->firstMs = now;
      memcpy(slot->data + slot->used, line, lineLength);
      slot->data[slot->used + lineLength] = '\r';
      slot->data[slot->used + lineLength + 1] = '\n';
      slot->used = static_cast<uint16_t>(slot->used + lineLength + 2);
      ++slot->lines;
      slot->capBytes = capBytes;
      s.pending = true;
      const bool flushNow = slot->used >= logcaps::kBatchFlushBytes ||
                            logcaps::batchAged(now, slot->firstMs, logcaps::kBatchMaxAgeMs);
      xSemaphoreGive(s.mutex);
      if (flushNow && !flushOutsideLock(0, slot)) {
        FsLockGuard guard("appendLineWithCap.batch");
        cappedLogFlushSlotLocked(*slot, 0);
      }
      return true;
    }
    xSemaphoreGive(s.mutex);
    // No room for this line: write the buffer out and try once more.
    // Seal first when this task does not already hold the filesystem lock.
    if (!flushOutsideLock(0, slot)) {
      FsLockGuard guard("appendLineWithCap.batch");
      cappedLogFlushSlotLocked(*slot, 0);
    }
  }
  return false;
}

bool appendLineWithCap(const char* path, const char* line, size_t lineLength, size_t capBytes) {
  STACK_TRACEF("appendLineWithCap.enter path=%s line_len=%u cap=%u",
               path ? path : "(null)", (unsigned)lineLength, (unsigned)capBytes);
  if (cappedLogBatchLine(path, line, lineLength, capBytes)) return true;

  FsLockGuard guard("appendLineWithCap");  // reentrant-safe; nested VFS calls are fine.
  CappedLogState& s = sCappedLogs;
  if (s.mutex) {
    // Lines of this log still in its buffer go first, so the file keeps their order.
    xSemaphoreTake(s.mutex, portMAX_DELAY);
    CappedLogSlot* slot = cappedLogSlotFor(path, false);
    xSemaphoreGive(s.mutex);
    if (slot) cappedLogFlushSlotLocked(*slot, 0);
  }
  return cappedLogWrite(path, line, lineLength, true, 1, capBytes);
}

void cappedLogsInit() {
  CappedLogState& s = sCappedLogs;
  // The partition's size, not the mounted volume's: a table lookup, where
  // esp_littlefs_info walks the volume (about 1.3 s on the P4X-EYE).
  const esp_partition_t* part = esp_partition_find_first(
      ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kLittleFsPartitionLabel);
  s.partitionBytes = part ? part->size : 0;
  if (s.mutex) return;
  // PSRAM only: a board without it keeps writing every line through.
  char* paths = static_cast<char*>(ps_alloc(kCappedLogSlots * kCappedLogPathSize, AllocPref::RequirePsram, "log.batch_paths"));
  char* spare = static_cast<char*>(ps_alloc(logcaps::kBatchCapacity, AllocPref::RequirePsram, "log.batch"));
  SemaphoreHandle_t mutex = (paths && spare) ? xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : nullptr;
  if (!mutex) {
    if (paths) ps_free(paths);
    if (spare) ps_free(spare);
    return;
  }
  s.paths = paths;
  s.spare = spare;
  s.mutex = mutex;
}

size_t cappedLogScaledCap(size_t capBytes) {
  return logcaps::scaledCap(capBytes, sCappedLogs.partitionBytes);
}

void cappedLogsFlush(bool thenWriteThrough) {
  CappedLogState& s = sCappedLogs;
  if (thenWriteThrough) s.writeThrough = true;  // first: lines from now on are written at once
  if (!s.mutex || (!thenWriteThrough && !s.pending)) return;
  // Seal every pending batch, then take the filesystem lock once for the writes.
  if (flushOutsideLock(0, nullptr)) return;
  FsLockGuard guard("cappedLogs.flush");
  for (CappedLogSlot& slot : s.slots) cappedLogFlushSlotLocked(slot, 0);
}

void cappedLogsFlushDue() {
  CappedLogState& s = sCappedLogs;
  if (!s.lateSweepDone && filesystemReady) {
    // Once per boot, on the first call after the mount (the log task, within
    // about 500 ms; not gated on loopRunning): a ".tmp" older firmware's copy
    // rotation left beside the command audit or the crash history (up to
    // 425 KB) is removed, or promoted when the log itself is missing (see
    // cleanupLogOrphan).
    s.lateSweepDone = true;
    FsLockGuard guard("cappedLogs.late_sweep");
    cleanupLogOrphan("/system/sys_logs/command-audit.log");
    cleanupLogOrphan("/system/sys_logs/crash-history.log");
  }
  if (!s.mutex || !s.pending) return;  // the idle case: two reads
  const uint32_t now = millis();
  bool due = false;
  xSemaphoreTake(s.mutex, portMAX_DELAY);
  for (const CappedLogSlot& slot : s.slots) {
    due = due || (slot.data && slot.used != 0 && logcaps::batchAged(now, slot.firstMs, logcaps::kBatchDueMs));
  }
  xSemaphoreGive(s.mutex);
  if (!due) return;
  if (flushOutsideLock(logcaps::kBatchDueMs, nullptr)) return;
  FsLockGuard guard("cappedLogs.due");
  for (CappedLogSlot& slot : s.slots) cappedLogFlushSlotLocked(slot, logcaps::kBatchDueMs);
}

bool cappedLogsPending() { return sCappedLogs.pending; }

void cappedLogsNoteLoopRunning() {
  if (!sCappedLogs.loopRunning) sCappedLogs.loopRunning = true;
}

bool cappedLogsRestartAnnounced() { return sCappedLogs.writeThrough; }
// --- capped-log writer: end ---

// The String form: the same bytes, the text and its length taken from `line`.
// Recover a log file's partner .tmp left over from a crashed or power-cut
// rotation. Three possible on-disk states after a crash:
//
//   a. dest present, dest.tmp absent  → normal; nothing to do.
//   b. dest present, dest.tmp present → crash between tmp-write and rename;
//                                       .tmp is stale, delete it.
//   c. dest absent,  dest.tmp present → crash between remove(dest) and
//                                       rename(tmp→dest); promote .tmp.
//
// Case (c) is the only data-preserving recovery. Case (b) is cleanup.
// The three-state check above, for one resolved destination.
static void recoverLogOrphanAt(const char* dest) {
  char tmpPath[140];
  snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", dest);
  // trusted: same confinement as the writer whose rotation it repairs.
  const AuthContext ctx = VFS::systemAuth(VFS::sysLogScopeFor(String(dest)), "log.orphan_recovery");

  if (!VFS::existsGuarded(String(tmpPath), ctx)) return;

  if (VFS::existsGuarded(String(dest), ctx)) {
    // Case (b): stale temp, destination is authoritative.
    VFS::removeGuarded(String(tmpPath), ctx);
  } else {
    // Case (c): promote the temp. Logs what it did via Serial since our
    // own logging infrastructure may depend on this path being valid.
    if (VFS::renameGuarded(String(tmpPath), String(dest), ctx)) {
      Serial.printf("[FS] Recovered log file from partial rotation: %s\n", dest);
    } else {
      // Rename failed — delete the orphan so we don't try again next boot.
      VFS::removeGuarded(String(tmpPath), ctx);
      Serial.printf("[FS] Could not recover %s from .tmp; discarded orphan\n", dest);
    }
  }
}

void cleanupLogOrphan(const char* path) {
  if (!path) return;

  // A log lives on flash, on the card, or on both (B11: the card takes the
  // lines while it is in, flash the rest), and a rotation can have been cut
  // short on either. Both twins are checked: the flash path always, the card
  // twin whenever a card is mounted.
  recoverLogOrphanAt(path);
  if (VFS::isSdAvailable() && strncmp(path, "/sd/", 4) != 0) {
    char mirror[140];
    snprintf(mirror, sizeof(mirror), "/sd%s", path);
    recoverLogOrphanAt(mirror);
  }
}
