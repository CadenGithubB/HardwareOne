/**
 * System Notifications - the human-facing view over the event register.
 *
 * See System_Notifications.h. This file holds the per-kind rules table, the
 * message formatter, and the main-loop renderer. Producers post events; this
 * module decides which become banners/toasts, with per-kind cooldowns. The
 * persistent notification-center view (OLED_Utils.cpp) reads the same rules
 * via notifRuleFor()/notifFormatEvent().
 */

#include "System_Notifications.h"
#include "System_StatePaths.h"  // HW1_NOTIFICATIONS_JSON_PATH

#include <Arduino.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "System_BuildConfig.h"
#include "System_Settings.h"      // gSettings.notif* + SettingEntry/SettingsModule
#include "System_ConfigLoad.h"    // ConfigLoad::Status — gates the policy file writer
#include "System_Debug.h"         // BROADCAST_PRINTF, broadcastOutput, cliHint
#include "System_Utils.h"         // RETURN_VALID_IF_VALIDATE_CSTR, readText/writeTextAtomic
#include "System_Command.h"       // CommandArgs — the words of a `set <kind> <on|off>` line
#include "System_User.h"          // isAdminUser, getUserIdByUsername, gLocalDisplay*
#include "System_UserSettings.h"  // loadUserSettings / mergeAndSaveUserSettings
#include "System_AuthIdentity.h"  // currentExecUser (notifyusermute acts on the caller)
#include "System_MemUtil.h"       // PSRAM_JSON_DOC
#include "System_CommandTypes.h"  // CMD_RESULT_MAX — json branch returns the document
#include "System_EventKindMask.h"
#include "System_NotificationKindListCore.h"
#include "System_VFS.h"           // VFS::systemAuth / Scopes for the policy file
#include "System_Filesystem.h"    // filesystemReady
#include "System_Mutex.h"         // FsLockGuard — policy file read
#include "System_PollPause.h"     // PollPauseGuard — policy file read
#if ENABLE_BLUETOOTH
#include "BLE_Server.h"     // blePushNotification / bleGetAuthenticatedSessionInfo — app sink
#include "BLE_Types.h"     // BLE_MAX_CONNECTIONS — bound on the app-sink session sweep
#endif
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
#include "G2_Glasses.h"    // g2SendNativeNotificationAsync / isG2Connected — native-card sink
#include "G2_HijackCmd.h"  // g2HijackAuthContext — G2 lens viewer identity
#endif

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_timer.h"  // esp_timer_get_time — drain timing in the tick

#if ENABLE_OLED_DISPLAY
#include "OLED_UI.h"
#include "OLED_Utils.h"  // oledNotificationClearedSeq: a cleared event shows no banner
#endif

// Real impl in WebServer_Server.cpp; inline no-op stub when HTTP server disabled
#if ENABLE_HTTP_SERVER
#include "WebServer_Server.h"
#else
#endif

// ============================================================================
// Rules table — compiled defaults, one row per kind
// ============================================================================
// Defaults preserve the pre-cutover behavior: the kinds the old notify*()
// bodies rendered keep their sinks/levels/durations/cooldowns; everything
// else is event-only. notifRuleFor() overlays the user's notification
// settings on top of these defaults.

static NotifRule notifDefaultRuleFor(uint8_t kind) {
  constexpr uint8_t ALL = NSINK_BANNER | NSINK_QUEUE | NSINK_TOAST;
  switch (kind) {
    // Mesh / bond (rendered by the tick since the register landed)
    case SYSEVT_PEER_ONLINE:      return {ALL, 1, 2500, 0};
    case SYSEVT_PEER_OFFLINE:     return {ALL, 2, 2500, 0};
    case SYSEVT_PEER_PAIRED:      return {ALL, 1, 2500, 0};
    case SYSEVT_TEXT_RX:          return {ALL, 0, 2500, 0};
    case SYSEVT_FILE_RX:          return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};  // receive site shows its own OLED toast
    case SYSEVT_BOND_ONLINE:      return {ALL, 1, 2500, 0};
    case SYSEVT_BOND_OFFLINE:     return {ALL, 2, 2500, 0};
    case SYSEVT_BLE_CONNECTED:    return {ALL, 1, 2500, 0};
    case SYSEVT_BLE_DISCONNECTED: return {ALL, 0, 2000, 0};
    // Connectivity
    case SYSEVT_WIFI_CONNECTED:    return {ALL, 1, 3000, 0};
    case SYSEVT_WIFI_DISCONNECTED: return {ALL, 0, 2000, 0};
    case SYSEVT_WIFI_NET_ADDED:    return {ALL, 1, 2000, 0};
    case SYSEVT_WIFI_NET_REMOVED:  return {ALL, 2, 2000, 0};
    case SYSEVT_ESPNOW_ON:         return {ALL, 1, 2000, 0};
    case SYSEVT_ESPNOW_OFF:        return {ALL, 0, 2000, 0};
    // Power (30s cooldowns replace the old shared statics; posts are
    // never gated, so automations see every edge)
    case SYSEVT_USB_ON:           return {ALL, 1, 2000, 30000};
    case SYSEVT_USB_OFF:          return {ALL, 2, 2000, 30000};
    case SYSEVT_BATTERY_LOW:      return {ALL, 2, 3000, 30000};
    case SYSEVT_BATTERY_CRITICAL: return {ALL, 3, 4000, 30000};
    // Auth
    case SYSEVT_LOGIN_OK:   return {ALL, 1, 2000, 0};
    case SYSEVT_LOGIN_FAIL: return {ALL, 3, 2000, 30000};
    // System
    case SYSEVT_SETTING_CHANGED:     return {NSINK_QUEUE, 0, 1500, 0};  // queue-only — no banner/toast on every config change (setSetting now fires this broadly)
    case SYSEVT_SENSOR_STARTED:      return {ALL, 1, 1500, 0};
    case SYSEVT_SENSOR_STOPPED:      return {ALL, 0, 1500, 0};
    case SYSEVT_SENSOR_START_FAILED: return {ALL, 3, 1500, 0};
    // No cooldown: it would hide a second sensor dropping off the same cable.
    // The I2C manager already posts each at most once per outage per device.
    case SYSEVT_SENSOR_UNRESPONSIVE: return {ALL, 2, 3000, 0};
    case SYSEVT_SENSOR_RECOVERED:    return {ALL, 1, 2000, 0};
    case SYSEVT_FILE_DELETED:        return {ALL, 2, 2000, 0};
    case SYSEVT_VOICE_WAKE:          return {ALL, 0, 2000, 0};
    case SYSEVT_VOICE_COMMAND:       return {ALL, 1, 2000, 0};
    // Coverage additions — security alerts + faults get sinks; the rest stay event-only.
    case SYSEVT_CRASH:             return {ALL, 3, 4000, 0};
    case SYSEVT_USER_BANNED:       return {ALL, 3, 2000, 0};
    case SYSEVT_IP_BANNED:         return {ALL, 3, 2000, 0};
    case SYSEVT_LOGIN_LOCKED:      return {ALL, 3, 2000, 30000};
    case SYSEVT_STORAGE_FORMATTED: return {ALL, 3, 4000, 0};
    case SYSEVT_MQTT_START_FAILED: return {ALL, 2, 3000, 0};
    case SYSEVT_LLM_LOAD_FAILED:   return {ALL, 2, 3000, 0};
    case SYSEVT_LLM_STATE_CORRUPT: return {ALL, 2, 3000, 0};
    case SYSEVT_RTC_POWER_LOSS:    return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 0};
    // Tier 2 — faults + safety alerts get sinks; everything else is event-only.
    case SYSEVT_FACTORY_RESET:        return {ALL, 3, 4000, 0};
    case SYSEVT_CONFIG_FILE_CORRUPT:  return {ALL, 3, 4000, 0};
    case SYSEVT_AUTH_DB_FAULT:        return {ALL, 3, 4000, 0};
    case SYSEVT_SECRET_DECRYPT_FAILED:return {ALL, 2, 3000, 0};
    case SYSEVT_THERMAL_HOT_ALERT:    return {ALL, 3, 3000, 10000};
    case SYSEVT_DISPLAY_INIT_FAILED:  return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 0};
    case SYSEVT_FILE_RX_FAILED:       return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 2500, 0};
    case SYSEVT_FIRMWARE_CHANGED:     return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 3000, 0};
    // Signed OTA. Every one of these was previously invisible: the subsystem's
    // single ota_result kind was absent from this switch, so it fell to the
    // NSINK_NONE default and produced no banner, toast, or queue entry on any
    // surface. Replacing the OS is not an event-only affair.
    // Rolled back / stage rejected / credential changed interrupt (banner);
    // the rest are queue+toast so a routine update is visible but not shouty.
    case SYSEVT_OTA_ROLLED_BACK:      return {ALL, 3, 5000, 0};
    case SYSEVT_OTA_STAGE_REJECTED:   return {ALL, 3, 4000, 0};
    case SYSEVT_OTA_CREDENTIAL_CHANGED: return {ALL, 3, 3000, 0};
    case SYSEVT_OTA_RECOVERY_ENTERED: return {ALL, 2, 4000, 0};
    case SYSEVT_OTA_TRIAL_STARTED:    return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 0};
    case SYSEVT_OTA_ACCEPTED:         return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 3000, 0};
    case SYSEVT_OTA_STAGED:           return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};
    case SYSEVT_OTA_UPLOAD_STARTED:   return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2000, 0};
    case SYSEVT_OTA_UPLOAD_FINISHED:  return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2000, 0};
    case SYSEVT_OTA_RESULT:           return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};
    case SYSEVT_SD_WRITE_RECOVERED:   return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};
    case SYSEVT_BATTERY_FULL:         return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};
    // Radio companion (ESP32-C6, P4X-EYE). Losing the radio, a firmware
    // mismatch and the P4 rebooting for the companion interrupt (banner); the
    // rest are queue+toast. Offline/restarted carry cooldowns because a
    // flapping companion repeats them on every recovery round.
    case SYSEVT_COMPANION_OFFLINE:    return {ALL, 2, 3000, 10000};
    case SYSEVT_COMPANION_REBOOT:     return {ALL, 3, 4000, 0};
    case SYSEVT_COMPANION_MISMATCH:   return {ALL, 2, 4000, 0};
    case SYSEVT_COMPANION_ONLINE:     return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 0};
    case SYSEVT_COMPANION_RESTARTED:  return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 10000};
    case SYSEVT_COMPANION_LOW_MEMORY: return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 60000};
    case SYSEVT_COMPANION_UPDATED:    return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 3000, 0};
    // Low internal heap and low flash space: a queue row for every post and a
    // toast (which also grants the glasses card and the app card) at most once
    // in 10 minutes. heap_low is posted once per low episode with a 60 s
    // cooldown of its own (System_HeapLowCore.h); a device that hovers at the
    // line would otherwise interrupt every minute. fs_low_space is posted once
    // per low episode (the log-overflow latch trips again only after space came
    // back a reserve above the trip level). No OLED banner: the row in the
    // notification centre is the local record.
    case SYSEVT_HEAP_LOW:             return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 600000};
    case SYSEVT_FS_LOW_SPACE:         return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 600000};
    // HTTPS on but not startable: the web UI is off. No banner: the start path
    // shows its own OLED toast with the fix. Every WiFi join retries the start,
    // hence the 10-minute cooldown on the interrupt sinks.
    case SYSEVT_HTTPS_START_FAILED:   return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 3, 4000, 600000};
    // EVT-2 (owner: "toast, rate-limited"): faults that used to be event-only.
    // A queue row for every post, a toast at most once per cooldown. No OLED
    // banner. sd_write_failed is posted once per failure episode (the card is
    // then marked unwritable), settings_save_failed on each failed save and
    // each retry; sensor_fault once per sensor before it is switched off; wifi_connect_failed once per network a join or a rehunt
    // tried (a rehunt keeps trying, hence 10 minutes); g2_disconnected once per
    // temple and once more when none is left.
    case SYSEVT_SD_WRITE_FAILED:       return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 3, 3000, 60000};
    case SYSEVT_SETTINGS_SAVE_FAILED:  return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 3, 3000, 60000};
    case SYSEVT_SENSOR_FAULT:          return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 60000};
    case SYSEVT_WIFI_CONNECT_FAILED:   return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 2, 3000, 600000};
    case SYSEVT_G2_DISCONNECTED:       return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 0, 2500, 30000};
    // Ring: rows shaped like the glasses rows, but the device policy starts
    // these kinds at level "off" (notifKindDefaultOff), so nothing renders
    // until an admin sets one to all or admin with notifydevicekind. The ring
    // link drops at range, hence the cooldown on the link pair.
    case SYSEVT_RING_CONNECTED:        return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 1, 2500, 30000};
    case SYSEVT_RING_DISCONNECTED:     return {(uint8_t)(NSINK_QUEUE | NSINK_TOAST), 0, 2500, 30000};
    case SYSEVT_RING_WORN:             return {NSINK_QUEUE, 0, 0, 0};
    case SYSEVT_RING_NOT_WORN:         return {NSINK_QUEUE, 0, 0, 0};
    case SYSEVT_RING_RECONNECT_FAILED: return {NSINK_QUEUE, 2, 0, 0};
    // QuickNote outcomes: queue-only, never an interrupt. A banner/toast rule
    // would also grant the G2 card sink, which draws a firmware card over HW1's
    // own lens page mid-note. note_started stays event-only.
    case SYSEVT_NOTE_SAVED:           return {NSINK_QUEUE, 1, 0, 0};
    case SYSEVT_NOTE_FAILED:          return {NSINK_QUEUE, 2, 0, 0};
    // Speech to text: the run's start and end are worth a queue row, never an
    // interrupt (a toast/banner would also grant the G2 card sink over the
    // transcription lens page). Segment and speaker posts are per-utterance
    // chatter for automations and the `events` ring only.
    case SYSEVT_STT_STARTED:          return {NSINK_QUEUE, 1, 0, 0};
    case SYSEVT_STT_STOPPED:          return {NSINK_QUEUE, 1, 0, 0};
    // Phone relay pipe: the link's own up/down is a queue row; the console row
    // join still posts ble_connected with its toast, so a second toast here
    // would double every phone connect.
    case SYSEVT_PHONE_LINK_UP:        return {NSINK_QUEUE, 1, 0, 0};
    case SYSEVT_PHONE_LINK_DOWN:      return {NSINK_QUEUE, 0, 0, 0};
    // llm_request, stt_segment, stt_speaker: event-only (default below), as
    // voice_wake-style input chatter — the answer/outcome kinds carry the sinks.
    // Everything else: event-only (automations/`events`/queue-off).
    default: return {NSINK_NONE, 0, 0, 0};
  }
}

// ============================================================================
// Device policy + viewer resolution (see System_Notifications.h for layers)
// ============================================================================
// Two NOTIF_KIND_MASK_WORDS-wide masks hold the per-kind device levels (bit
// index = kind value, same layout as the automation subscription mask). The
// persisted form is name-keyed JSON — kind numbers are internal-only and free
// to move between builds, so the masks are rebuilt from names at boot and on
// every edit.
#define NOTIF_POLICY_FILE HW1_NOTIFICATIONS_JSON_PATH

// Kinds whose device level is "off" until the policy file says otherwise;
// every other kind starts at "all". The policy file keeps an explicit "all"
// for these, because a missing entry means the default.
static constexpr bool notifKindDefaultOff(unsigned kind) {
  return kind == SYSEVT_RING_CONNECTED || kind == SYSEVT_RING_DISCONNECTED ||
         kind == SYSEVT_RING_WORN || kind == SYSEVT_RING_NOT_WORN ||
         kind == SYSEVT_RING_RECONNECT_FAILED;
}
static constexpr uint32_t notifDefaultOffWord(unsigned word) {
  uint32_t bits = 0;
  for (unsigned b = 0; b < 32; b++) {
    if (notifKindDefaultOff(word * 32 + b)) bits |= (1UL << b);
  }
  return bits;
}
static_assert(NOTIF_KIND_MASK_WORDS == 8, "sNotifOffMask's initializer lists one default word per mask word");

static volatile uint32_t sNotifOffMask[NOTIF_KIND_MASK_WORDS] = {  // level: off
  notifDefaultOffWord(0), notifDefaultOffWord(1), notifDefaultOffWord(2), notifDefaultOffWord(3),
  notifDefaultOffWord(4), notifDefaultOffWord(5), notifDefaultOffWord(6), notifDefaultOffWord(7)
};
static volatile uint32_t sNotifAdminMask[NOTIF_KIND_MASK_WORDS] = {0};  // level: admin
// Bumped by every policy or per-user prefs change; screens redraw when it
// moves. The bumps come from the main loop (notifPolicyLoad), cmd_exec
// (notifydevicekind) and whichever task saves user prefs, so the counter is
// atomic: two bumps at once still move it twice.
static std::atomic<uint32_t> sNotifPrefsGen{1};
// Guards the per-user prefs cache below (resolvers run on the main loop AND
// the OLED task). Created in notifPolicyLoad() before render tasks contend.
static SemaphoreHandle_t sUserPrefsMutex = nullptr;

// Read-side accessors for on-device config screens (the masks are file-static
// and cmd_notifydevicekind's show path prints via broadcast, so a renderer
// can't screen-scrape it). Level: 0=all, 1=admin, 2=off. No locking — same
// volatile word-read discipline as notifDeviceRuleFor. The token form is
// exactly the argument cmd_notifydevicekind accepts, so displayed text ==
// command argument (single vocabulary).
uint8_t notifDeviceKindLevel(uint8_t kind) {
  if (eventKindMaskTest(sNotifOffMask, kind)) return 2;
  if (eventKindMaskTest(sNotifAdminMask, kind)) return 1;
  return 0;
}

const char* notifLevelToken(uint8_t level) {
  return level == 2 ? "off" : level == 1 ? "admin" : "all";
}

uint32_t notifPrefsGeneration() { return sNotifPrefsGen; }

// How this boot's load of the policy file ended (System_ConfigLoad.h).
// notifPolicySave() refuses to write unless it is savable: the locals below
// start from the compiled defaults, which are byte-identical to "no policy
// file", so committing them after a failed read and letting the next
// `notifydevicekind` write them back silently erases every per-kind override.
// Absent must stay savable or a fresh device could never create the file.
static ConfigLoad::Status sNotifLoad = ConfigLoad::Status::NotLoaded;

void notifPolicyLoad() {
  if (!sUserPrefsMutex) sUserPrefsMutex = xSemaphoreCreateMutex();
  uint32_t off[NOTIF_KIND_MASK_WORDS] = {0}, adm[NOTIF_KIND_MASK_WORDS] = {0};
  for (int i = 0; i < NOTIF_KIND_MASK_WORDS; i++) off[i] = notifDefaultOffWord((unsigned)i);
  const AuthContext auth = VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "notif.policy");
  PSRAM_JSON_DOC(doc);
  DeserializationError perr = DeserializationError::Ok;
  bool quarantined = false;
  String movedTo;
  {
    PollPauseGuard pollGuard;
    FsLockGuard guard("notif.policy.load");
    // Absence is decided by the exists() probe alone. A failed open or an
    // unmounted filesystem is not "no file": the policy on disk is intact.
    if (!filesystemReady) {
      sNotifLoad = ConfigLoad::Status::NotMounted;
    } else if (!VFS::existsGuarded(NOTIF_POLICY_FILE, auth)) {
      sNotifLoad = ConfigLoad::Status::AbsentOk;
    } else {
      File f = VFS::openGuarded(NOTIF_POLICY_FILE, "r", auth);
      if (!f) {
        sNotifLoad = ConfigLoad::Status::OpenFailed;
      } else {
        perr = deserializeJson(doc, f);
        f.close();
        sNotifLoad = ConfigLoad::classifyDocument(perr, doc);
      }
    }
    if (ConfigLoad::damaged(sNotifLoad) && quarantineCorruptFile(NOTIF_POLICY_FILE, auth, movedTo)) {
      quarantined = true;
      sNotifLoad = ConfigLoad::Status::AbsentOk;  // the path is absent now; masks restart from defaults
      doc.clear();
    }
  }
  if (quarantined) {
    ERROR_STORAGEF("[notif] %s unreadable (%s) - quarantined to %s, policy back on defaults",
                   NOTIF_POLICY_FILE, perr.c_str(), movedTo.c_str());
    systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, NOTIF_POLICY_FILE, "unparseable - quarantined, defaults loaded");
  } else if (sNotifLoad == ConfigLoad::Status::Newer) {
    // A newer firmware's policy: the masks stay on their defaults (its
    // meaning may have changed) and the file is never rewritten this boot.
    ConfigLoad::reportNewer(NOTIF_POLICY_FILE, ConfigLoad::storedSchema(doc));
    return;
  } else if (!ConfigLoad::savable(sNotifLoad)) {
    // Do NOT fall through to the commit below.
    ERROR_STORAGEF("[notif] %s not loaded (%s) - keeping current masks, policy saves refused",
                   NOTIF_POLICY_FILE, ConfigLoad::statusName(sNotifLoad));
    if (ConfigLoad::damaged(sNotifLoad)) {
      systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, NOTIF_POLICY_FILE, "unparseable - quarantine failed");
    }
    return;
  }
  if (sNotifLoad == ConfigLoad::Status::Ok) {
    JsonObjectConst kinds = doc["kinds"].as<JsonObjectConst>();
    for (JsonPairConst kv : kinds) {
      int k = systemEventKindFromName(kv.key().c_str());
      if (k <= 0 || k >= NOTIF_KIND_MASK_BITS) continue;  // unknown name (renamed kind) — skip
      const char* lvl = kv.value().as<const char*>();
      if (!lvl) continue;
      // "all" and "admin" also lift a kind that starts at "off".
      if (strcmp(lvl, "off") == 0)        off[k >> 5] |= (1UL << (k & 31));
      else if (strcmp(lvl, "admin") == 0) { off[k >> 5] &= ~(1UL << (k & 31)); adm[k >> 5] |= (1UL << (k & 31)); }
      else if (strcmp(lvl, "all") == 0)   off[k >> 5] &= ~(1UL << (k & 31));
    }
  }
  for (int i = 0; i < NOTIF_KIND_MASK_WORDS; i++) { sNotifOffMask[i] = off[i]; sNotifAdminMask[i] = adm[i]; }
  sNotifPrefsGen++;
}

// Serialize the current masks back to the policy file: every kind at "off" or
// "admin", plus an explicit "all" for a kind that starts at "off".
static bool notifPolicySave() {
  if (!ConfigLoad::savable(sNotifLoad)) {
    ERROR_STORAGEF("[notif] policy save REFUSED - %s was not loaded this boot (%s)",
                   NOTIF_POLICY_FILE, ConfigLoad::statusName(sNotifLoad));
    return false;
  }
  PSRAM_JSON_DOC(doc);
  doc["schema"] = ConfigLoad::kStateSchema;
  JsonObject kinds = doc["kinds"].to<JsonObject>();
  for (int k = SYSEVT_NONE + 1; k < SYSEVT_COUNT; k++) {
    if (eventKindMaskTest(sNotifOffMask, (uint8_t)k))        kinds[systemEventKindName((uint8_t)k)] = "off";
    else if (eventKindMaskTest(sNotifAdminMask, (uint8_t)k)) kinds[systemEventKindName((uint8_t)k)] = "admin";
    else if (notifKindDefaultOff((unsigned)k))               kinds[systemEventKindName((uint8_t)k)] = "all";
  }
  String out;
  serializeJson(doc, out);
  return writeTextAtomic(NOTIF_POLICY_FILE, out, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "notif.policy"));
}

// --- Per-user prefs cache -------------------------------------------------
// Small cache over /system/users/user_settings/<id>.json so render passes
// don't re-read flash per event. Flushed by notifUserPrefsInvalidate() from
// the saveUserSettings() chokepoint (covers web POST, notifyusermute, password
// ops). Guarded by a mutex: resolvers run on the main loop AND the OLED task.
//
// Lives in PSRAM (EXT_RAM_BSS_ATTR): task-only, no DMA/ISR, no spinlock (the
// guard is a FreeRTOS mutex), no secrets — username + per-kind mute/force
// masks. NOTE: this is the first EXT_RAM_BSS_ATTR object in the tree with a
// non-trivial ctor (the String member). That is safe because ESP-IDF 5.5
// zeroes .ext_ram.bss in esp_psram_bss_init() BEFORE do_global_ctors() runs
// String(), and String("") takes the SSO path with no malloc — verified
// against cpu_start.c / startup.c 2026-08-19. Long (>14 char) usernames
// realloc onto the internal heap via SPIRAM_MALLOC_ALWAYSINTERNAL, so only the
// 16 B String header and the masks are external. Worth one HW boot + login +
// notification-mute round-trip as the first of its kind.
struct UserPrefsCacheEntry {
  String username;
  uint32_t muteMask[NOTIF_KIND_MASK_WORDS];
  uint32_t forceMask[NOTIF_KIND_MASK_WORDS];
  uint8_t  minTier;
  bool valid;
};
EXT_RAM_BSS_ATTR static UserPrefsCacheEntry gUserPrefsCache[4];
static uint8_t sUserPrefsCacheNext = 0;
// Guards publication of an out-of-lock flash load. A save may invalidate the
// cache while a resolver is reading the old file; that resolver may publish
// only if this generation still matches the one captured before its read.
// This is cache-only state; sNotifPrefsGen separately drives UI redraws.
static uint32_t sUserPrefsCacheGeneration = 1;

void notifUserPrefsInvalidate() {
  if (sUserPrefsMutex) xSemaphoreTake(sUserPrefsMutex, portMAX_DELAY);
  for (auto& e : gUserPrefsCache) e.valid = false;
  ++sUserPrefsCacheGeneration;
  sNotifPrefsGen++;
  if (sUserPrefsMutex) xSemaphoreGive(sUserPrefsMutex);
}

// Turn a kind-name array under `key` into a per-kind mask (bit index = kind).
static void loadKindMaskFromDoc(JsonDocument& doc, const char* key,
                                uint32_t (&out)[NOTIF_KIND_MASK_WORDS]) {
  memset(out, 0, NOTIF_KIND_MASK_WORDS * sizeof(uint32_t));
  JsonArrayConst arr = doc[key].as<JsonArrayConst>();
  if (arr.isNull()) return;
  for (JsonVariantConst v : arr) {
    const char* n = v.as<const char*>();
    if (!n) continue;
    int k = systemEventKindFromName(n);
    if (k > 0) (void)eventKindMaskSet(out, (size_t)k, true);
  }
}

// Load a user's notification prefs: the force-off (notificationMuted) + force-on
// (notificationForced) kind masks and the importance floor (notifyLevel).
// Missing file / keys resolve to the defaults (nothing muted/forced, floor =
// NTIER_DEFAULT). One flash read serves all three.
static void loadUserNotifPrefs(const char* username,
                               uint32_t (&mute)[NOTIF_KIND_MASK_WORDS],
                               uint32_t (&force)[NOTIF_KIND_MASK_WORDS],
                               uint8_t* minTier) {
  memset(mute, 0, NOTIF_KIND_MASK_WORDS * sizeof(uint32_t));
  memset(force, 0, NOTIF_KIND_MASK_WORDS * sizeof(uint32_t));
  *minTier = NTIER_DEFAULT;
  uint32_t uid = 0;
  if (!getUserIdByUsername(String(username), uid)) return;
  PSRAM_JSON_DOC(doc);
  if (!loadUserSettings(uid, doc)) return;
  loadKindMaskFromDoc(doc, "notificationMuted", mute);
  loadKindMaskFromDoc(doc, "notificationForced", force);
  if (doc["notifyLevel"].is<int>()) {
    int lv = doc["notifyLevel"].as<int>();
    if (lv >= (int)NTIER_VERBOSE && lv <= (int)NTIER_ALERT) *minTier = (uint8_t)lv;
  }
}

void notifViewerResolve(const char* username, NotifViewer& out) {
  memset(out.muteMask, 0, sizeof(out.muteMask));
  memset(out.forceMask, 0, sizeof(out.forceMask));
  out.minTier = NTIER_DEFAULT;
  out.known = false;
  out.isAdmin = false;
  if (!username || !username[0]) return;  // anonymous surface (default floor)
  out.known = true;
  out.isAdmin = isAdminUser(String(username));  // live — roles change mid-session

  // A missing mutex means cache synchronization could not be established;
  // serve the request directly without touching shared cache state.
  if (!sUserPrefsMutex) {
    loadUserNotifPrefs(username, out.muteMask, out.forceMask, &out.minTier);
    return;
  }

  for (;;) {
    xSemaphoreTake(sUserPrefsMutex, portMAX_DELAY);
    for (auto& e : gUserPrefsCache) {
      if (e.valid && e.username.equals(username)) {
        memcpy(out.muteMask, e.muteMask, sizeof(out.muteMask));
        memcpy(out.forceMask, e.forceMask, sizeof(out.forceMask));
        out.minTier = e.minTier;
        xSemaphoreGive(sUserPrefsMutex);
        return;
      }
    }
    const uint32_t loadGeneration = sUserPrefsCacheGeneration;
    xSemaphoreGive(sUserPrefsMutex);

    // Miss: load outside the cache lock. This may take the filesystem mutex.
    uint32_t mute[NOTIF_KIND_MASK_WORDS], force[NOTIF_KIND_MASK_WORDS];
    uint8_t minTier;
    loadUserNotifPrefs(username, mute, force, &minTier);

    xSemaphoreTake(sUserPrefsMutex, portMAX_DELAY);
    if (loadGeneration != sUserPrefsCacheGeneration) {
      // A save/invalidation completed after our read began. Discard this old
      // snapshot and load the newly committed state; never republish it.
      xSemaphoreGive(sUserPrefsMutex);
      continue;
    }

    // Another resolver may have filled the same user while our flash read was
    // in progress. Prefer that already-published value and avoid duplicate
    // cache slots.
    for (auto& e : gUserPrefsCache) {
      if (e.valid && e.username.equals(username)) {
        memcpy(out.muteMask, e.muteMask, sizeof(out.muteMask));
        memcpy(out.forceMask, e.forceMask, sizeof(out.forceMask));
        out.minTier = e.minTier;
        xSemaphoreGive(sUserPrefsMutex);
        return;
      }
    }

    UserPrefsCacheEntry& slot = gUserPrefsCache[sUserPrefsCacheNext];
    sUserPrefsCacheNext = (uint8_t)((sUserPrefsCacheNext + 1) % 4);
    slot.username = username;
    memcpy(slot.muteMask, mute, sizeof(slot.muteMask));
    memcpy(slot.forceMask, force, sizeof(slot.forceMask));
    slot.minTier = minTier;
    slot.valid = true;

    // Copy to the caller under the same mutex as publication. This is the
    // resolver's linearization point with respect to invalidation.
    memcpy(out.muteMask, slot.muteMask, sizeof(out.muteMask));
    memcpy(out.forceMask, slot.forceMask, sizeof(out.forceMask));
    out.minTier = slot.minTier;
    xSemaphoreGive(sUserPrefsMutex);
    return;
  }
}

// Cross-cutting importance tier for a kind (NTIER_*) — orthogonal to family,
// and the axis the per-user floor tunes. Every kind that surfaces (has a sink
// in notifDefaultRuleFor) is tagged here; unlisted → NTIER_STANDARD. This is
// what keeps the everyday interrupt load small WITHOUT hard-limiting any one
// surface: raise your floor to cut noise, lower it (or force-on a kind) to see
// more — identically on OLED, web, and the glasses.
uint8_t notifKindTier(uint8_t kind) {
  switch (kind) {
    // ALERT — security, safety, data-integrity faults. Always interrupts.
    case SYSEVT_BATTERY_CRITICAL:
    case SYSEVT_THERMAL_HOT_ALERT:
    case SYSEVT_LOGIN_FAIL:
    case SYSEVT_LOGIN_LOCKED:
    case SYSEVT_USER_BANNED:
    case SYSEVT_IP_BANNED:
    case SYSEVT_CRASH:
    case SYSEVT_STORAGE_FORMATTED:
    case SYSEVT_FACTORY_RESET:
    case SYSEVT_CONFIG_FILE_CORRUPT:
    case SYSEVT_AUTH_DB_FAULT:
    case SYSEVT_SECRET_DECRYPT_FAILED:
    case SYSEVT_OTA_ROLLED_BACK:
    case SYSEVT_OTA_STAGE_REJECTED:
    case SYSEVT_OTA_CREDENTIAL_CHANGED:
    case SYSEVT_HTTPS_START_FAILED:
      return NTIER_ALERT;
    // VERBOSE — chatty/info; opt-in (stay in history unless you lower your floor
    // or force them on).
    case SYSEVT_PEER_PAIRED:
    case SYSEVT_WIFI_NET_ADDED:
    case SYSEVT_WIFI_NET_REMOVED:
    case SYSEVT_ESPNOW_ON:
    case SYSEVT_ESPNOW_OFF:
    case SYSEVT_USB_ON:
    case SYSEVT_USB_OFF:
    case SYSEVT_LOGIN_OK:
    case SYSEVT_SETTING_CHANGED:
    case SYSEVT_SENSOR_STARTED:
    case SYSEVT_SENSOR_STOPPED:
    case SYSEVT_FILE_DELETED:
    case SYSEVT_VOICE_WAKE:
    case SYSEVT_VOICE_COMMAND:
    case SYSEVT_BATTERY_FULL:
    // Repeats while a ring outage lasts (throttled to 10 min per streak). Its
    // rule is queue-only and off by default; the tier also decides the mesh
    // event push (System_ESPNow_PowerEvents).
    case SYSEVT_RING_RECONNECT_FAILED:
      return NTIER_VERBOSE;
    // STANDARD (default) — everything else that surfaces: presence, inbound,
    // connectivity, battery-low, service faults. The default user floor.
    default:
      return NTIER_STANDARD;
  }
}

// Device layers only: compiled default, then off-level, then sink masters.
// Admin-level kinds PASS here (an admin viewer may exist) — the tick uses
// this to early-out before resolving any viewer.
static NotifRule notifDeviceRuleFor(uint8_t kind) {
  NotifRule r = notifDefaultRuleFor(kind);
  if (r.sinks == NSINK_NONE) return r;
  // The G2 lens is an interrupt surface: grant it wherever the kind already
  // interrupts (OLED banner or web toast), so banner/toast/G2 fire on the same
  // kinds. The per-user importance floor (notifRuleForViewer) then curates all
  // three uniformly — nothing here hard-limits what the glasses may show.
  // The companion app is an interrupt surface too, and rides the same grant for
  // the same reason: the app should show what the lens and the web UI show, and
  // the per-user floor curates all of them together.
  if (r.sinks & (NSINK_BANNER | NSINK_TOAST)) r.sinks |= (NSINK_G2 | NSINK_APP);
  if (eventKindMaskTest(sNotifOffMask, kind)) { r.sinks = NSINK_NONE; return r; }
  if (!gSettings.notifBanners) r.sinks &= (uint8_t)~NSINK_BANNER;
  if (!gSettings.notifToasts)  r.sinks &= (uint8_t)~NSINK_TOAST;
  if (!gSettings.notifQueue)   r.sinks &= (uint8_t)~NSINK_QUEUE;
  if (!gSettings.notifG2)      r.sinks &= (uint8_t)~NSINK_G2;
  if (!gSettings.notifApp)     r.sinks &= (uint8_t)~NSINK_APP;
  return r;
}

// The interrupt sinks enabled device-wide right now (sink masters applied).
// force-on grants these; a device that turned off a whole surface still wins.
static uint8_t notifDeviceInterruptSinks() {
  uint8_t s = NSINK_INTERRUPT;
  if (!gSettings.notifBanners) s &= (uint8_t)~NSINK_BANNER;
  if (!gSettings.notifToasts)  s &= (uint8_t)~NSINK_TOAST;
  if (!gSettings.notifG2)      s &= (uint8_t)~NSINK_G2;
  if (!gSettings.notifApp)     s &= (uint8_t)~NSINK_APP;
  return s;
}

NotifRule notifRuleForViewer(uint8_t kind, const NotifViewer& v) {
  NotifRule r = notifDeviceRuleFor(kind);
  // Event-only kinds and device-"off" kinds (NONE here) can't be resurrected by
  // a user preference — force-on only promotes real NOTIFICATION kinds.
  if (r.sinks == NSINK_NONE) return r;
  if (eventKindMaskTest(sNotifAdminMask, kind) && !v.isAdmin) { r.sinks = NSINK_NONE; return r; }
  // Force-off (personal mute): the viewer never wants this kind, on any surface.
  if (v.known && eventKindMaskTest(v.muteMask, kind)) { r.sinks = NSINK_NONE; return r; }

  const uint8_t floor    = v.known ? v.minTier : NTIER_DEFAULT;
  const bool    forcedOn = v.known && eventKindMaskTest(v.forceMask, kind);
  if (forcedOn) {
    // "Always show me this" — promote to every device-enabled interrupt surface,
    // even for kinds that are queue-only (history-only) by default. Overrides
    // both the tier floor and the compiled per-sink default.
    r.sinks |= notifDeviceInterruptSinks();
  } else if (notifKindTier(kind) < floor) {
    // Importance floor: interrupt surfaces fire only at/above the viewer's tier.
    // QUEUE (history) is never floor-gated — nothing is lost, it just doesn't pop.
    r.sinks &= (uint8_t)~NSINK_INTERRUPT;
  }
  return r;
}

// ============================================================================
// Settings module + notifydevicekind / notifyusermute commands
// ============================================================================
static const SettingEntry kNotifSettingEntries[] = {
  { "notifBanners", SETTING_BOOL, &gSettings.notifBanners, 1, 0, nullptr, 0, 1, "OLED banners", nullptr, false, nullptr, "notifydevicebanners" },
  { "notifToasts",  SETTING_BOOL, &gSettings.notifToasts,  1, 0, nullptr, 0, 1, "Web toasts", nullptr, false, nullptr, "notifydevicetoasts" },
  { "notifQueue",   SETTING_BOOL, &gSettings.notifQueue,   1, 0, nullptr, 0, 1, "Notification center", nullptr, false, nullptr, "notifydevicequeue" },
  { "notifG2",      SETTING_BOOL, &gSettings.notifG2,      1, 0, nullptr, 0, 1, "G2 lens cards", nullptr, false, nullptr, "notifydeviceg2" },
  { "notifApp",     SETTING_BOOL, &gSettings.notifApp,     1, 0, nullptr, 0, 1, "Android app cards", nullptr, false, nullptr, "notifydeviceapp" },
};
extern const SettingsModule notifSettingsModule = {
  "notifications", "system.notifications", kNotifSettingEntries,
  sizeof(kNotifSettingEntries) / sizeof(kNotifSettingEntries[0]),
  nullptr, "Notification banners, toasts, and per-event-kind muting"
};

// notifydevicekind — admin: device-wide per-kind visibility level.
const char* cmd_notifydevicekind(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String args = argsInput;
  args.trim();

  // Bare / "list" / "list json": show levels. Bare shows only kinds not at
  // "all"; list shows every kind; json is the machine form the web uses.
  if (args.length() == 0 || args.equalsIgnoreCase("list") || args.equalsIgnoreCase("list json")) {
    bool all = args.length() > 0;
    String argsLower = args;
    argsLower.toLowerCase();  // the outer guard is case-insensitive; match it
    if (argWantsJson(argsLower)) {
      // SPARSE — only the kinds at "off" or "admin", the same entries
      // notifPolicySave() writes (the file adds an explicit "all" for a kind
      // that starts at "off"). A kind's ABSENCE means "all"; the client merges
      // this over the full vocabulary from `events kinds json`.
      //
      // The old form listed every kind as {"n":..,"l":..} and reached 4362 B —
      // over CMD_RESULT_MAX, so it could not be delivered on ANY transport and
      // the settings page had been dead behind a bogus "admin login required".
      // Worst case grows with the vocabulary; the serialization guard below
      // fails loudly if it reaches CMD_RESULT_MAX. The realistic policy is a
      // handful of non-default entries.
      PSRAM_JSON_DOC(doc);
      JsonObject kinds = doc["kinds"].to<JsonObject>();
      for (int k = SYSEVT_NONE + 1; k < SYSEVT_COUNT; k++) {
        if (eventKindMaskTest(sNotifOffMask, (uint8_t)k))        kinds[systemEventKindName((uint8_t)k)] = "off";
        else if (eventKindMaskTest(sNotifAdminMask, (uint8_t)k)) kinds[systemEventKindName((uint8_t)k)] = "admin";
      }
      PSRAM_STATIC_BUF(jbuf, CMD_RESULT_MAX);
      size_t n = serializeJson(doc, jbuf, jbuf_SIZE);
      if (n == 0 || n >= jbuf_SIZE - 1) return "Error: notification policy outgrew the response buffer";
      return jbuf;
    }
    int shown = 0;
    for (int k = SYSEVT_NONE + 1; k < SYSEVT_COUNT; k++) {
      bool off = eventKindMaskTest(sNotifOffMask, (uint8_t)k);
      bool adm = eventKindMaskTest(sNotifAdminMask, (uint8_t)k);
      if (!all && !off && !adm) continue;
      BROADCAST_PRINTF("  %-22s %s", systemEventKindName((uint8_t)k),
                       off ? "off" : adm ? "admin" : "all");
      shown++;
    }
    if (shown == 0) broadcastOutput("  (every kind at level 'all')");
    if (!all) cliHint("'notifydevicekind list' shows every kind - set one with 'notifydevicekind <kind> <all|admin|off>'");
    return "OK";
  }

  // "<kind>" shows one level; "<kind> <level>" sets it.
  int sp = args.indexOf(' ');
  String kindName = (sp < 0) ? args : args.substring(0, sp);
  String level = (sp < 0) ? String() : args.substring(sp + 1);
  kindName.trim();
  kindName.toLowerCase();
  level.trim();
  level.toLowerCase();

  int k = systemEventKindFromName(kindName.c_str());
  if (k <= 0 || k >= SYSEVT_COUNT) {
    EXT_RAM_BSS_ATTR static char err[80];  // PSRAM: the reply is copied by the executor
    snprintf(err, sizeof(err), "Error: unknown event kind '%.40s'", kindName.c_str());
    cliHint("list valid kinds with 'events kinds'");
    return err;
  }
  if (level.length() == 0) {
    BROADCAST_PRINTF("%s = %s", kindName.c_str(),
                     eventKindMaskTest(sNotifOffMask, (uint8_t)k) ? "off"
                   : eventKindMaskTest(sNotifAdminMask, (uint8_t)k) ? "admin" : "all");
    return "OK";
  }

  bool off, adm;
  if (level == "all")        { off = false; adm = false; }
  else if (level == "admin") { off = false; adm = true; }
  else if (level == "off")   { off = true;  adm = false; }
  else return "Error: level must be all, admin, or off";

  // The level takes effect in RAM and is then saved. A failed save puts the
  // previous level back: otherwise the device would run a policy the caller
  // was told is not set, and lose it again at the next restart.
  const bool wasOff = eventKindMaskTest(sNotifOffMask, (uint8_t)k);
  const bool wasAdm = eventKindMaskTest(sNotifAdminMask, (uint8_t)k);
  auto setLevel = [k](bool offBit, bool admBit) {
    (void)eventKindMaskSet(sNotifOffMask, (uint8_t)k, offBit);
    (void)eventKindMaskSet(sNotifAdminMask, (uint8_t)k, admBit);
    sNotifPrefsGen++;
  };
  setLevel(off, adm);
  if (!notifPolicySave()) {
    setLevel(wasOff, wasAdm);
    return "Error: Could not save the notification policy. Check free space with 'files stats' and retry.";
  }
  systemEventPost(SYSEVT_SETTING_CHANGED, kindName.c_str(), level.c_str());
  BROADCAST_PRINTF("%s = %s", kindName.c_str(), level.c_str());
  return "[Settings] Configuration updated";
}

// notifyusermute — personal mute list for the EXECUTING user (per-task
// identity), stored as a JSON array in the user's settings file next to the
// dashboard layout prefs. The dependency-light core owns grammar, alias
// canonicalization, bounded mutation, and unknown-token preservation. This
// wrapper owns identity, catalog adaptation, JSON, persistence, and events.
namespace {

namespace notif_kind_core = hw1_notification_kind_list;

static_assert((size_t)(SYSEVT_COUNT - 1) <= notif_kind_core::kMaxEntries,
              "event catalog outgrew personal notification list core");

bool notifKindTokenEqualsIgnoreCase(notif_kind_core::TokenView input,
                                    const char* expected) {
  if (!input.data || !expected) return false;
  const size_t expectedLength = strlen(expected);
  if (input.length != expectedLength) return false;
  for (size_t i = 0; i < input.length; ++i) {
    char actualChar = input.data[i];
    char expectedChar = expected[i];
    if (actualChar >= 'A' && actualChar <= 'Z') actualChar += 'a' - 'A';
    if (expectedChar >= 'A' && expectedChar <= 'Z') expectedChar += 'a' - 'A';
    if (actualChar != expectedChar) return false;
  }
  return true;
}

bool notifKindCatalogResolve(void*, notif_kind_core::TokenView input,
                             notif_kind_core::CanonicalToken& out) {
  int kind = -1;
  if (notifKindTokenEqualsIgnoreCase(input, "boot")) {
    kind = SYSEVT_BOOT_FINISHED;  // persisted compatibility alias
  } else {
    for (int candidate = SYSEVT_NONE + 1; candidate < SYSEVT_COUNT;
         ++candidate) {
      if (notifKindTokenEqualsIgnoreCase(
              input, systemEventKindName((uint8_t)candidate))) {
        kind = candidate;
        break;
      }
    }
  }
  if (kind <= SYSEVT_NONE || kind >= SYSEVT_COUNT) return false;
  const char* canonical = systemEventKindName((uint8_t)kind);
  out.token = {canonical, strlen(canonical)};
  out.kindIndex = (uint16_t)kind;
  return true;
}

bool notifKindCatalogAt(void*, size_t ordinal,
                        notif_kind_core::CanonicalToken& out) {
  const size_t kind = ordinal + (size_t)SYSEVT_NONE + 1u;
  if (kind >= (size_t)SYSEVT_COUNT) return false;
  const char* canonical = systemEventKindName((uint8_t)kind);
  out.token = {canonical, strlen(canonical)};
  out.kindIndex = (uint16_t)kind;
  return true;
}

notif_kind_core::CatalogView notifKindCatalogView() {
  return {nullptr, &notifKindCatalogResolve, (size_t)(SYSEVT_COUNT - 1),
          &notifKindCatalogAt};
}

struct NotifCurrentKindList {
  JsonArrayConst array;
  bool invalidTarget = false;
};

bool notifCurrentKindAt(void* opaque, size_t index,
                        notif_kind_core::TokenView& out) {
  auto* current = static_cast<NotifCurrentKindList*>(opaque);
  if (!current) return false;
  if (current->invalidTarget) {
    if (index != 0) return false;
    out = {nullptr, 1};  // visited, but intentionally invalid stored token
    return true;
  }
  if (index >= current->array.size()) return false;
  JsonVariantConst value = current->array[index];
  if (!value.is<JsonString>()) {
    out = {nullptr, 1};
    return true;
  }
  JsonString token = value.as<JsonString>();
  out = {token.c_str(), token.size()};
  return true;
}

struct NotifJsonKindSink {
  JsonArray array;
};

bool notifJsonKindEmit(void* opaque, notif_kind_core::TokenView token) {
  auto* sink = static_cast<NotifJsonKindSink*>(opaque);
  if (!sink || !token.data || token.length == 0) return false;
  return sink->array.add(std::string_view(token.data, token.length));
}

struct NotifUserKindMutation {
  const char* key = nullptr;
  const notif_kind_core::PreparedMutation* prepared = nullptr;
  JsonDocument* replacement = nullptr;
  notif_kind_core::Result coreResult{};
  bool coreAttempted = false;
};

bool applyNotifUserKindMutation(JsonDocument& settings, void* opaque) {
  auto* mutation = static_cast<NotifUserKindMutation*>(opaque);
  if (!mutation || !mutation->key || !mutation->prepared ||
      !mutation->replacement || !settings.is<JsonObject>()) {
    return false;
  }

  bool targetPresent = false;
  JsonArrayConst currentArray;
  for (JsonPairConst pair : settings.as<JsonObjectConst>()) {
    if (strcmp(pair.key().c_str(), mutation->key) == 0) {
      targetPresent = true;
      currentArray = pair.value().as<JsonArrayConst>();
      break;
    }
  }
  NotifCurrentKindList current{currentArray,
                               targetPresent && currentArray.isNull()};
  const size_t currentCount = current.invalidTarget ? 1 : currentArray.size();
  notif_kind_core::TokenSequence currentSequence{
      &current, currentCount, &notifCurrentKindAt};

  mutation->replacement->clear();
  JsonArray replacementArray = mutation->replacement->to<JsonArray>();
  if (replacementArray.isNull()) return false;
  NotifJsonKindSink jsonSink{replacementArray};
  notif_kind_core::OutputSink outputSink{&jsonSink, &notifJsonKindEmit};
  mutation->coreAttempted = true;
  mutation->coreResult = notif_kind_core::apply(
      *mutation->prepared, currentSequence, notifKindCatalogView(), outputSink);
  if (!mutation->coreResult.ok() || mutation->replacement->overflowed()) {
    return false;
  }

  // The replacement was completely validated and built in a separate PSRAM
  // document. Only now remove the old target and deep-copy the new array into
  // the transaction-owned settings document. A failed copy rejects the whole
  // in-memory transaction and never reaches saveUserSettings().
  settings.remove(mutation->key);
  settings[mutation->key] = replacementArray;
  JsonArrayConst committed = settings[mutation->key].as<JsonArrayConst>();
  return !settings.overflowed() && !committed.isNull() &&
         committed.size() == mutation->coreResult.outputCount;
}

const char* notifKindMutationError(const notif_kind_core::Result& result) {
  EXT_RAM_BSS_ATTR static char error[112];  // PSRAM: the reply is copied by the executor
  if (result.errorIndex == notif_kind_core::kNoErrorIndex) {
    snprintf(error, sizeof(error),
             "Error: invalid notification kind mutation (%s)",
             notif_kind_core::statusName(result.status));
  } else {
    snprintf(error, sizeof(error),
             "Error: invalid notification kind mutation (%s at %lu)",
             notif_kind_core::statusName(result.status),
             (unsigned long)result.errorIndex);
  }
  return error;
}

}  // namespace

// Shared body for the per-user kind-list prefs. `key` is the user-settings
// JSON array (notificationMuted = force-off, notificationForced = force-on);
// `noun` labels output and `hint` describes the complete shared grammar.
static const char* notifUserKindListCmd(const String& argsInput, const char* key,
                                        const char* noun, const char* hint) {
  const String& user = currentExecUser();
  uint32_t uid = 0;
  if (user.length() == 0 || !getUserIdByUsername(user, uid)) {
    return "Error: no logged-in user - personal notification prefs need a user identity";
  }
  String args = argsInput;
  args.trim();

  if (args.length() == 0) {
    PSRAM_JSON_DOC(doc);
    String cur;
    // A missing file loads as empty; false is a file that could not be read.
    if (!loadUserSettings(uid, doc)) {
      return "Error: user settings are unreadable. Retry, or check the filesystem.";
    }
    JsonArrayConst arr = doc[key].as<JsonArrayConst>();
    if (!arr.isNull()) {
      for (JsonVariantConst v : arr) {
        const char* n = v.as<const char*>();
        if (!n) continue;
        if (cur.length()) cur += ", ";
        cur += n;
      }
    }
    BROADCAST_PRINTF("%s's %s kinds: %s", user.c_str(), noun, cur.length() ? cur.c_str() : "(none)");
    cliHint(hint);
    return "OK";
  }

  // `set <kind> <state>`: the state takes the on/off spellings every command
  // takes (parseBoolArg); the core reads the two words on and off.
  {
    CommandArgs words(args);
    if (words.count() == 3 && words.arg(0).equalsIgnoreCase("set")) {
      const int state = parseBoolArg(words.arg(2));
      if (state < 0) return kCommandReplyNotOnOff;
      args = words.arg(0) + " " + words.arg(1) + (state == 1 ? " on" : " off");
    }
  }

  notif_kind_core::PreparedMutation prepared;
  const notif_kind_core::Result preparedResult = notif_kind_core::prepare(
      {args.c_str(), args.length()}, notifKindCatalogView(), prepared);
  if (!preparedResult.ok()) {
    cliHint("list valid kinds with 'events kinds'");
    return notifKindMutationError(preparedResult);
  }

  PSRAM_JSON_DOC(replacement);
  NotifUserKindMutation mutation{key, &prepared, &replacement};
  const UserSettingsTxnStatus transaction =
      runUserSettingsTransaction(uid, applyNotifUserKindMutation, &mutation);
  if (transaction != UserSettingsTxnStatus::Committed) {
    if (mutation.coreAttempted && !mutation.coreResult.ok()) {
      cliHint("list valid kinds with 'events kinds'");
      return notifKindMutationError(mutation.coreResult);
    }
    if (transaction == UserSettingsTxnStatus::LoadFailed) {
      return "Error: user settings are unreadable; no changes saved";
    }
    if (transaction == UserSettingsTxnStatus::MutationRejected) {
      return "Error: Could not build the notification preference list. Retry with fewer kinds.";
    }
    return "Error: Could not save notification settings. Check storage and retry.";
  }

  // saveUserSettings() flushed the prefs cache via notifUserPrefsInvalidate().
  systemEventPost(SYSEVT_SETTING_CHANGED, key, user.c_str());
  BROADCAST_PRINTF("%s's %s kinds updated (%d)", user.c_str(), noun,
                   (int)mutation.coreResult.outputCount);
  return "[Settings] Configuration updated";
}

// Force-OFF: kinds this user never wants notified, on any surface.
const char* cmd_notifyusermute(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return notifUserKindListCmd(argsInput, "notificationMuted", "muted",
      "replace: notifyusermute <kind,...>; one: set <kind> <on|off>; many: patch <+kind,-kind>; or all|none");
}

// Force-ON: kinds this user always wants to interrupt them, even below their
// notifylevel floor (the complement of a mute).
const char* cmd_notifyusershow(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return notifUserKindListCmd(argsInput, "notificationForced", "always-show",
      "replace: notifyusershow <kind,...>; one: set <kind> <on|off>; many: patch <+kind,-kind>; or all|none");
}

// Per-user importance floor — the ONE knob that decides what interrupts you
// (banner/toast/G2), applied identically on every interface. Lower tiers still
// land in the notification-center history. Bare = show current.
const char* cmd_notifylevel(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const String& user = currentExecUser();
  uint32_t uid = 0;
  if (user.length() == 0 || !getUserIdByUsername(user, uid)) {
    return "Error: no logged-in user - notifylevel is per-user";
  }
  static const char* kNames[] = { "verbose", "standard", "alert" };
  String a = argsInput;
  a.trim();
  a.toLowerCase();

  if (a.length() == 0) {
    PSRAM_JSON_DOC(doc);
    uint8_t lv = NTIER_DEFAULT;
    // A missing file loads as empty; false is a file that could not be read.
    if (!loadUserSettings(uid, doc)) {
      return "Error: user settings are unreadable. Retry, or check the filesystem.";
    }
    if (doc["notifyLevel"].is<int>()) {
      int v = doc["notifyLevel"].as<int>();
      if (v >= (int)NTIER_VERBOSE && v <= (int)NTIER_ALERT) lv = (uint8_t)v;
    }
    BROADCAST_PRINTF("%s's notification level: %s (interrupts at this tier and above; "
                     "lower tiers stay in history)", user.c_str(), kNames[lv]);
    cliHint("set with 'notifylevel <verbose|standard|alert>'; per-kind exceptions via notifyusershow / notifyusermute");
    return "OK";
  }

  int lv = -1;
  if (a == "verbose"  || a == "0") lv = NTIER_VERBOSE;
  else if (a == "standard" || a == "1") lv = NTIER_STANDARD;
  else if (a == "alert"    || a == "2") lv = NTIER_ALERT;
  else return "Error: level must be verbose | standard | alert";

  PSRAM_JSON_DOC(patch);
  patch["notifyLevel"] = lv;
  if (!mergeAndSaveUserSettings(uid, patch)) {
    return "Error: Could not save notification settings. Check storage and retry.";
  }
  systemEventPost(SYSEVT_SETTING_CHANGED, "notifyLevel", user.c_str());
  BROADCAST_PRINTF("%s's notification level set to %s", user.c_str(), kNames[lv]);
  return "[Settings] Configuration updated";
}

// ============================================================================
// Message formatter — one place instead of ~21 snprintf bodies
// ============================================================================

void notifFormatEvent(const SystemEvent& e, char* out, size_t outLen) {
  switch (e.kind) {
    case SYSEVT_PEER_ONLINE:  snprintf(out, outLen, "Peer online: %s", e.subject); return;
    case SYSEVT_PEER_OFFLINE: snprintf(out, outLen, "Peer offline: %s", e.subject); return;
    case SYSEVT_PEER_PAIRED:  snprintf(out, outLen, "Paired: %s", e.subject); return;
    case SYSEVT_TEXT_RX:      snprintf(out, outLen, "Msg from %s", e.subject); return;
    case SYSEVT_FILE_RX:      snprintf(out, outLen, "File from %s: %s", e.subject, e.detail); return;
    case SYSEVT_BOND_ONLINE:  snprintf(out, outLen, "Bond online: %s", e.subject); return;
    case SYSEVT_BOND_OFFLINE: snprintf(out, outLen, "Bond offline: %s", e.subject); return;
    case SYSEVT_BLE_CONNECTED:    snprintf(out, outLen, "BLE: %s", e.subject[0] ? e.subject : "connected"); return;
    case SYSEVT_BLE_DISCONNECTED: snprintf(out, outLen, "BLE device off"); return;
    case SYSEVT_RING_CONNECTED:    snprintf(out, outLen, "Ring: %s", e.subject[0] ? e.subject : "connected"); return;
    case SYSEVT_RING_DISCONNECTED: snprintf(out, outLen, "Ring off"); return;
    case SYSEVT_RING_WORN:         snprintf(out, outLen, "Ring worn"); return;
    case SYSEVT_RING_NOT_WORN:     snprintf(out, outLen, "Ring not worn"); return;
    case SYSEVT_RING_RECONNECT_FAILED: snprintf(out, outLen, "Ring reconnect failing (%s)", e.detail[0] ? e.detail : "?"); return;
    case SYSEVT_WIFI_CONNECTED:    snprintf(out, outLen, "WiFi: %s", e.subject[0] ? e.subject : "connected"); return;
    case SYSEVT_WIFI_DISCONNECTED: snprintf(out, outLen, "WiFi off"); return;
    case SYSEVT_WIFI_NET_ADDED:    snprintf(out, outLen, "WiFi saved: %s", e.subject[0] ? e.subject : "network"); return;
    case SYSEVT_WIFI_NET_REMOVED:  snprintf(out, outLen, "WiFi removed: %s", e.subject[0] ? e.subject : "network"); return;
    case SYSEVT_ESPNOW_ON:  snprintf(out, outLen, "ESP-NOW: on"); return;
    case SYSEVT_ESPNOW_OFF: snprintf(out, outLen, "ESP-NOW: off"); return;
    case SYSEVT_USB_ON:  snprintf(out, outLen, "USB connected"); return;
    case SYSEVT_USB_OFF: snprintf(out, outLen, "USB disconnected"); return;
    case SYSEVT_BATTERY_LOW:      snprintf(out, outLen, "Batt low: %s%%", e.subject); return;
    case SYSEVT_BATTERY_CRITICAL: snprintf(out, outLen, "Battery: %s%%!", e.subject); return;
    case SYSEVT_LOGIN_OK:   snprintf(out, outLen, "Login: %s", e.subject[0] ? e.subject : "user"); return;
    case SYSEVT_LOGIN_FAIL: snprintf(out, outLen, "Login failed: %s", e.subject[0] ? e.subject : "user"); return;
    case SYSEVT_SETTING_CHANGED: snprintf(out, outLen, "Set: %s=%s", e.subject, e.detail); return;
    case SYSEVT_SENSOR_STARTED:      snprintf(out, outLen, "%s: started", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_SENSOR_STOPPED:      snprintf(out, outLen, "%s: stopped", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_SENSOR_START_FAILED: snprintf(out, outLen, "%s: failed", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_SENSOR_UNRESPONSIVE: snprintf(out, outLen, "%s not responding", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_SENSOR_RECOVERED:    snprintf(out, outLen, "%s reconnected", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_FILE_DELETED: snprintf(out, outLen, "Deleted: %s", e.subject[0] ? e.subject : "file"); return;
    case SYSEVT_VOICE_WAKE:    snprintf(out, outLen, "Listening..."); return;
    case SYSEVT_VOICE_COMMAND: snprintf(out, outLen, "Voice: %s", e.subject[0] ? e.subject : "cmd"); return;
    // subject = free bytes (internal heap; LittleFS). snprintf only: this
    // function is compiled on its own by host tests.
    case SYSEVT_HEAP_LOW:     snprintf(out, outLen, "Memory low: %s B free", e.subject[0] ? e.subject : "?"); return;
    case SYSEVT_FS_LOW_SPACE: snprintf(out, outLen, "Storage low: %s B free", e.subject[0] ? e.subject : "?"); return;
    // EVT-2 faults. subject: the failing operation / sensor / SSID / temple.
    case SYSEVT_SD_WRITE_FAILED:      snprintf(out, outLen, "SD card write failed (%s)", e.subject[0] ? e.subject : "?"); return;
    case SYSEVT_SETTINGS_SAVE_FAILED: snprintf(out, outLen, "Settings not saved (%s)", e.subject[0] ? e.subject : "?"); return;
    case SYSEVT_SENSOR_FAULT:         snprintf(out, outLen, "%s fault: switched off", e.subject[0] ? e.subject : "Sensor"); return;
    case SYSEVT_WIFI_CONNECT_FAILED:  snprintf(out, outLen, "WiFi join failed: %s", e.subject[0] ? e.subject : "network"); return;
    case SYSEVT_G2_DISCONNECTED:      snprintf(out, outLen, "Glasses off (%s)", e.subject[0] ? e.subject : "?"); return;
    default:
      // Generic fallback for any kind promoted to a visible sink later.
      if (e.subject[0]) snprintf(out, outLen, "%s: %s", systemEventKindName(e.kind), e.subject);
      else snprintf(out, outLen, "%s", systemEventKindName(e.kind));
      return;
  }
}

// ============================================================================
// Main-loop renderer
// ============================================================================

static const char* levelName(uint8_t level) {
  switch (level) {
    case 1: return "success";
    case 2: return "warning";
    case 3: return "error";
    default: return "info";
  }
}

// Payload of the web "notification" SSE event. The message embeds event text
// that can come from outside (an attempted login name, peer and file names),
// so it is serialized as JSON: quotes, backslashes and control characters are
// escaped (a raw newline would also split the SSE frame). When the escaped
// form does not fit `outSize`, the message is shortened at a character
// boundary so the payload is always a complete document. Returns the length
// written, 0 when nothing fits.
static size_t notifRenderToastJson(char* out, size_t outSize, const char* level,
                                   const char* msg, unsigned durMs) {
  if (!out || outSize == 0) return 0;
  out[0] = '\0';
  char text[96];
  snprintf(text, sizeof(text), "%s", msg ? msg : "");
  size_t textLen = strlen(text);
  PSRAM_JSON_DOC(doc);
  for (;;) {
    doc["level"] = level ? level : "info";
    doc["msg"] = text;
    doc["ms"] = durMs;
    if (doc.overflowed()) return 0;
    if (measureJson(doc) < outSize) return serializeJson(doc, out, outSize);
    if (textLen == 0) return 0;
    do {
      --textLen;  // drop one character, continuation bytes included
    } while (textLen > 0 && (static_cast<unsigned char>(text[textLen]) & 0xC0) == 0x80);
    text[textLen] = '\0';
  }
}

#if ENABLE_OLED_DISPLAY
static OledUiIcon levelIcon(uint8_t level) {
  switch (level) {
    case 1: return OledUiIcon::SUCCESS;
    case 2: return OledUiIcon::WARNING;
    case 3: return OledUiIcon::ERROR;
    default: return OledUiIcon::INFO;
  }
}
#endif

// ============================================================================
// Pipeline diagnostics (DEBUG_NOTIFICATIONS + `notifstats`)
// ============================================================================
// Composes the shared primitives (everyMs/observeHwm/saturationLabel from
// System_Utils.h) per the System_ESPNow_Tx recipe: plain counters + HWMs,
// best-effort under concurrency (same tolerance as gDebugDropped). The three
// TRUE-LOSS counters (ringSkipped / staleDropped / SSE drops) are reported
// separately from benign suppression (cooldown) and INTENTIONAL filtering
// (device policy / per-user mutes) so filtering is never read as a fault.
struct NotifPipeStats {
  uint32_t fetched;          // events the tick pulled from the ring
  uint32_t bannersShown;
  uint32_t bannersFiltered;  // viewer rule denied the banner (policy/mute)
  uint32_t bannersCleared;   // drained after the user cleared it on the OLED: no banner
  uint32_t toastsBroadcast;  // events queued to at least one eligible web session
  uint32_t toastsFiltered;   // per-session denials by the toast predicate
  uint32_t g2Pushed;         // native G2 cards enqueued to the lens worker
  uint32_t g2Filtered;       // G2 viewer rule denied the card (policy/mute)
  uint32_t g2Dropped;        // enqueue failed (worker queue full / disconnect race)
  uint32_t appPushed;        // cards written to an authenticated companion-app session
  uint32_t appFiltered;      // app viewer rule denied the card (policy/mute/floor)
  uint32_t appDropped;       // link busy (tx mutex held) or session died mid-send
  uint32_t staleDropped;     // waited >10s in the ring; transient render skipped
  uint32_t cooldownSupp;     // suppressed by per-kind cooldown
  uint32_t ringSkipped;      // ring overwrote events before the tick read them
  uint32_t ringLagHwm;       // worst backlog drained in one tick (48 = the cliff)
  uint32_t drainMaxUs;       // slowest full drain
};
static NotifPipeStats sNotifPipe = {};

// Per-session toast predicate for broadcastEventToSessionsIf: resolve the
// session's user as a viewer and check the TOAST bit. Session count is tiny
// (MAX_SESSIONS) and visible events are rare, so per-call resolution is
// fine — the per-user mask is cached; only the admin check reads flash.
static bool notifToastAllowedFor(const char* username, void* arg) {
  NotifViewer v;
  notifViewerResolve(username, v);
  if (notifRuleForViewer((uint8_t)(uintptr_t)arg, v).sinks & NSINK_TOAST) return true;
  sNotifPipe.toastsFiltered++;
  return false;
}

// `notifstats` — on-demand snapshot of the same counters the periodic [NOTIF]
// line reports (registered in the debug command table, System_Debug.cpp).
const char* cmd_notifstats(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String args = argsInput;
  args.trim();
  if (args.equalsIgnoreCase("reset")) {
    memset(&sNotifPipe, 0, sizeof(sNotifPipe));
    return "OK: notification pipeline counters reset";
  }
  BROADCAST_PRINTF("OK: notification pipeline (since boot or last reset)");
  BROADCAST_PRINTF("  Ring: %d deep | tick backlog hwm %lu (%s) | skipped: tick=%lu all-consumers=%lu",
                   SYSEVT_RING_SIZE,
                   (unsigned long)sNotifPipe.ringLagHwm,
                   saturationLabel(sNotifPipe.ringLagHwm, SYSEVT_RING_SIZE),
                   (unsigned long)sNotifPipe.ringSkipped,
                   (unsigned long)systemEventRingSkippedTotal());
  BROADCAST_PRINTF("  Tick: fetched=%lu, slowest drain %lu us",
                   (unsigned long)sNotifPipe.fetched, (unsigned long)sNotifPipe.drainMaxUs);
  BROADCAST_PRINTF("  Rendered: banners=%lu toasts=%lu (toast events offered to web sessions) g2-cards=%lu app-cards=%lu",
                   (unsigned long)sNotifPipe.bannersShown, (unsigned long)sNotifPipe.toastsBroadcast,
                   (unsigned long)sNotifPipe.g2Pushed, (unsigned long)sNotifPipe.appPushed);
  BROADCAST_PRINTF("  LOSS: ring_skip=%lu stale=%lu sse_drop=%lu (sse = current sessions)",
                   (unsigned long)sNotifPipe.ringSkipped,
                   (unsigned long)sNotifPipe.staleDropped,
                   (unsigned long)sseEventDropsTotal());
  BROADCAST_PRINTF("  Suppressed (benign): cooldown=%lu cleared-on-oled=%lu | Filtered (policy/mutes, intentional): banner=%lu toast-sessions=%lu g2=%lu app=%lu | g2-drop(enqueue-fail)=%lu app-drop(link-busy)=%lu",
                   (unsigned long)sNotifPipe.cooldownSupp,
                   (unsigned long)sNotifPipe.bannersCleared,
                   (unsigned long)sNotifPipe.bannersFiltered,
                   (unsigned long)sNotifPipe.toastsFiltered,
                   (unsigned long)sNotifPipe.g2Filtered,
                   (unsigned long)sNotifPipe.appFiltered,
                   (unsigned long)sNotifPipe.g2Dropped,
                   (unsigned long)sNotifPipe.appDropped);
  cliHint("watch these live with 'debugnotifications 1' (one [NOTIF] line per 10s); zero them with 'notifstats reset'");
  return "OK";
}

void systemEventsNotifyTick() {
  // Cursor starts at 0 (not "from now"): boot-time events replay on the
  // first pass so they land in consumers' view of history; the 10s staleness
  // gate below keeps them from toasting late. The queue view reads the ring
  // directly and is unaffected by this cursor.
  static uint32_t sCursor = 0;
  // Per-kind last-render stamp for cooldowns (0 = never rendered).
  EXT_RAM_BSS_ATTR static uint32_t sKindLastShownMs[SYSEVT_COUNT];

  SystemEvent evs[8];
  int n;
  // The OLED banner's viewer is whoever is logged in on the local display
  // (anonymous when nobody is — admin-level kinds then stay hidden).
  // Resolved lazily once per tick, only if a bannerable event shows up.
  bool oledViewerResolved = false;
  NotifViewer oledViewer;
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
  // The G2 sink's viewer is the glasses' paired owner (g2HijackAuthContext),
  // resolved lazily once per tick like the OLED viewer. isG2Connected() is a
  // cheap flag read, taken once so absent glasses cost nothing per event.
  const bool g2Connected = isG2Connected();
  bool g2ViewerResolved = false;
  NotifViewer g2Viewer;
#endif
#if ENABLE_BLUETOOTH
  // The companion-app sink fans out to every AUTHENTICATED BLE session, each
  // judged by its own logged-in user — the same shape as the per-session web
  // toast predicate, not the single-viewer G2 sink. An unauthenticated app sees
  // nothing at all: bleGetAuthenticatedSessionInfo only enumerates sessions
  // that are both authed and carry a username, so "suppress until logged in"
  // falls out of the enumeration rather than needing a separate gate.
  //
  // Resolved lazily once per tick like the other viewers. The snapshot is
  // static, not stack: this function already keeps per-tick statics (sCursor,
  // sKindLastShownMs) and is main-loop-only, so this costs no main-loop stack.
  struct AppSinkSession {
    uint16_t              connId;
    TransportSessionEpoch epoch;
    NotifViewer           viewer;
  };
  // PSRAM: function-static in the main-loop notify tick — single task by
  // construction, no lock, no ISR; feeds blePushNotification() on the same
  // task, nothing BLE-ISR touches it. (Verified 2026-08-19.)
  EXT_RAM_BSS_ATTR static AppSinkSession sAppSinks[BLE_MAX_CONNECTIONS];
  int  appSinkCount    = 0;
  bool appSinksResolved = false;
  const bool appLinkUp = isBleConnected() && bleHasAuthenticatedSession();
#endif
  // Diagnostics: timing starts lazily on the first non-empty fetch, so idle
  // main-loop laps (the overwhelmingly common case) pay nothing.
  uint32_t drainedThisTick = 0;
  int64_t drainStartUs = 0;
  while ((n = systemEventFetchSince(&sCursor, evs, 8, &sNotifPipe.ringSkipped)) > 0) {
    if (drainedThisTick == 0) drainStartUs = esp_timer_get_time();
    drainedThisTick += (uint32_t)n;
    sNotifPipe.fetched += (uint32_t)n;
    uint32_t nowMs = millis();
    for (int i = 0; i < n; i++) {
      const SystemEvent& e = evs[i];
      // Device layers only (default + off-level + masters) — cheap early-out
      // before any viewer resolution. Admin-level kinds pass through here.
      NotifRule r = notifDeviceRuleFor(e.kind);
      // Any NOTIFICATION kind (≥1 sink) proceeds — a user's force-on can promote
      // even a queue-only kind to an interrupt surface below. Pure event-only /
      // device-"off" kinds (NONE) are skipped cheaply here.
      if (r.sinks == NSINK_NONE) continue;
      if (nowMs - e.tsMs > 10000UL) {  // stale — transient sinks only
        sNotifPipe.staleDropped++;
        continue;
      }
      if (r.cooldownMs) {
        uint32_t last = sKindLastShownMs[e.kind];
        if (last != 0 && (nowMs - last) < r.cooldownMs) {
          sNotifPipe.cooldownSupp++;
          continue;
        }
      }

      char msg[64];
      notifFormatEvent(e, msg, sizeof(msg));
      // Cooldown means "last actually rendered", not "last considered". Set
      // it only after at least one surface accepts this event: an event muted
      // for every current viewer (or one no sink can enqueue) must not hide a
      // later visible event of the same kind.
      bool rendered = false;

      // Each interrupt surface is decided by ITS viewer's effective rule
      // (notifRuleForViewer = device policy + tier floor + per-user force/mute),
      // NOT the device rule — so force-on works even where the compiled default
      // grants no interrupt sink. Viewers resolve lazily, once per tick.
      #if ENABLE_OLED_DISPLAY
      {
        if (!oledViewerResolved) {
          notifViewerResolve(gLocalDisplayAuthed ? gLocalDisplayUser.c_str() : "", oledViewer);
          oledViewerResolved = true;
        }
        if (e.seq <= oledNotificationClearedSeq()) {
          // Posted before the user cleared the notification center, drained
          // after it: the clear covers its banner too.
          if (r.sinks & NSINK_BANNER) sNotifPipe.bannersCleared++;
        } else if (notifRuleForViewer(e.kind, oledViewer).sinks & NSINK_BANNER) {
          oledEventBannerShow(e.seq, msg, levelIcon(r.level), r.durMs);
          sNotifPipe.bannersShown++;
          rendered = true;
        } else if (r.sinks & NSINK_BANNER) {
          sNotifPipe.bannersFiltered++;  // device offered a banner; viewer denied
        }
      }
      #endif

      // Web toasts: broadcast whenever the surface is enabled device-wide and
      // let each session's viewer decide (the predicate applies floor/force/mute).
      if (gSettings.notifToasts) {
        char json[128];  // SessionEntry::EVENT_DATA_MAX
        if (notifRenderToastJson(json, sizeof(json), levelName(r.level), msg,
                                 (unsigned)r.durMs) > 0) {
          const uint32_t queued = broadcastEventToSessionsIf(
              "notification", json, notifToastAllowedFor, (void*)(uintptr_t)e.kind);
          if (queued != 0) {
            sNotifPipe.toastsBroadcast++;
            rendered = true;
          }
        }
      }

      #if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
      if (g2Connected) {
        // Viewer = the glasses' paired owner, so admin gating + that user's
        // floor/force/mute decide the lens exactly like the OLED/web sinks.
        if (!g2ViewerResolved) {
          const AuthContext g2ctx = g2HijackAuthContext();
          notifViewerResolve(g2ctx.user.c_str(), g2Viewer);
          g2ViewerResolved = true;
        }
        if (notifRuleForViewer(e.kind, g2Viewer).sinks & NSINK_G2) {
          // Title = event family (grouping); body = the shared one-liner.
          // Fire-and-forget enqueue onto the lens worker — never sends BLE here.
          const char* title = systemEventFamilyName(systemEventKindFamily(e.kind));
          if (g2SendNativeNotificationAsync("one.hardware", "HardwareOne",
                                            title, "", msg)) {
            sNotifPipe.g2Pushed++;
            rendered = true;
          } else {
            sNotifPipe.g2Dropped++;
          }
        } else if (r.sinks & NSINK_G2) {
          sNotifPipe.g2Filtered++;  // device offered G2; viewer denied
        }
      }
      #endif

      #if ENABLE_BLUETOOTH
      if (appLinkUp) {
        if (!appSinksResolved) {
          for (int s = 0; s < BLE_MAX_CONNECTIONS; s++) {
            uint16_t connId = 0;
            String   user;
            if (!bleGetAuthenticatedSessionInfo(s, connId, user)) break;
            sAppSinks[appSinkCount].connId = connId;
            sAppSinks[appSinkCount].epoch  = bleSessionEpochForConnection(connId);
            notifViewerResolve(user.c_str(), sAppSinks[appSinkCount].viewer);
            appSinkCount++;
          }
          appSinksResolved = true;
        }
        for (int s = 0; s < appSinkCount; s++) {
          if (!(notifRuleForViewer(e.kind, sAppSinks[s].viewer).sinks & NSINK_APP)) {
            if (r.sinks & NSINK_APP) sNotifPipe.appFiltered++;
            continue;
          }
          // Title = event family, body = the shared one-liner — identical to the
          // lens card, so the two surfaces read the same. The kind NAME travels
          // with it so the app can offer "mute this kind" without a lookup table
          // (names are the contract; kind numbers are internal only).
          const char* title = systemEventFamilyName(systemEventKindFamily(e.kind));
          if (blePushNotification(sAppSinks[s].connId, sAppSinks[s].epoch,
                                  systemEventKindName(e.kind), levelName(r.level),
                                  title, msg, r.durMs)) {
            sNotifPipe.appPushed++;
            rendered = true;
          } else {
            sNotifPipe.appDropped++;
          }
        }
      }
      #endif

      if (rendered && r.cooldownMs) sKindLastShownMs[e.kind] = nowMs ? nowMs : 1;
    }
    if (n < 8) break;  // ring drained
  }
  if (drainedThisTick > 0) {
    // Backlog drained in one tick == how far behind the cursor was at entry;
    // approaching SYSEVT_RING_SIZE means the next stall starts losing events.
    observeHwm(&sNotifPipe.ringLagHwm, drainedThisTick);
    observeHwm(&sNotifPipe.drainMaxUs,
               (uint32_t)(esp_timer_get_time() - drainStartUs));
  }

  // Periodic one-liner under the flag. The everyMs stamp stays zero while the
  // flag is off, so the first line prints immediately on enable.
  if (isDebugFlagSet(DEBUG_NOTIFICATIONS)) {
    static uint32_t sReportMs = 0;
    if (everyMs(&sReportMs, 10000)) {
      DEBUG_NOTIFICATIONSF(
          "[NOTIF] fetched=%lu banner=%lu toast=%lu g2=%lu app=%lu | LOSS ring_skip=%lu stale=%lu sse_drop=%lu"
          " | supp cooldown=%lu filtered=b%lu/t%lu/g%lu/a%lu g2_drop=%lu app_drop=%lu | lag_hwm=%lu/%d (%s) drain_max=%luus",
          (unsigned long)sNotifPipe.fetched,
          (unsigned long)sNotifPipe.bannersShown,
          (unsigned long)sNotifPipe.toastsBroadcast,
          (unsigned long)sNotifPipe.g2Pushed,
          (unsigned long)sNotifPipe.appPushed,
          (unsigned long)sNotifPipe.ringSkipped,
          (unsigned long)sNotifPipe.staleDropped,
          (unsigned long)sseEventDropsTotal(),
          (unsigned long)sNotifPipe.cooldownSupp,
          (unsigned long)sNotifPipe.bannersFiltered,
          (unsigned long)sNotifPipe.toastsFiltered,
          (unsigned long)sNotifPipe.g2Filtered,
          (unsigned long)sNotifPipe.appFiltered,
          (unsigned long)sNotifPipe.g2Dropped,
          (unsigned long)sNotifPipe.appDropped,
          (unsigned long)sNotifPipe.ringLagHwm, SYSEVT_RING_SIZE,
          saturationLabel(sNotifPipe.ringLagHwm, SYSEVT_RING_SIZE),
          (unsigned long)sNotifPipe.drainMaxUs);
    }
  }
}
