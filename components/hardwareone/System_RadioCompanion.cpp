#include "System_RadioCompanion.h"

#if HW1_RADIO_COMPANION

#include <Arduino.h>
#include <atomic>
#include <new>
#include <inttypes.h>
#include <string.h>

#include "esp_app_format.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "BLE_Peers.h"
#include "BLE_Server.h"
#include "BLE_PhonePipe.h"
#if ENABLE_BLUETOOTH
#include "HAL_Bluetooth.h"
#endif
#include "G2_Glasses.h"
#include "G2_Ring.h"     // g2RingIsOpen / g2RingClose: the ring as a device owner
#include "BLE_CentralStack.h"  // the shared client stack: bleStackDown for the reset, bleStackUp after
#include "Radio_CompanionCore.h"
#include "System_AuthIdentity.h"
#include "System_BootDebug.h"  // bootDebugInProgress: the console mirror's boot window (B13)
#include "System_BuildConfig.h"
#if ENABLE_WIFI
#include <WiFi.h>  // own include: System_ESPNow.h brings it only when ENABLE_ESPNOW is on
#endif
#include "System_Clock.h"
#include "System_Command.h"
#include "System_CommandTypes.h"
#include "System_Debug.h"
#include "System_ESPNow.h"
#include "System_Filesystem.h"
#include "System_EventCatalog.h"
#include "System_Events.h"
#include "System_MemUtil.h"
#include "System_OTASafety.h"
#include "System_Settings.h"
#include "System_Utils.h"
#include "System_VFS.h"
#include "esp_now_hosted_companion.h"
#include "esp_now_hosted_rpc.h"
#include "System_CommandRegistry.h"
#include "WebServer_Handle.h"
#if ENABLE_ESPNOW
#include "System_ESPNow_Sensors.h"
#endif
#include "System_WiFi.h"
#include <esp_wifi.h>

namespace {

using hw1::radio::CompanionAction;
using hw1::radio::CompanionMonitor;
using hw1::radio::CompanionOutage;
using hw1::radio::CompanionPolicy;
using hw1::radio::CompanionState;
using hw1::radio::CompanionStats;
using hw1::radio::ConsoleMirrorPolicy;
using hw1::radio::MirrorStep;
using hw1::radio::companionOutageName;
using hw1::radio::companionStateName;

constexpr const char* kTag = "C6";
constexpr uint32_t kLowMemoryBytes = 20 * 1024;      // companion internal heap alarm
constexpr uint32_t kLowMemoryEventCooldownMs = 60000;
constexpr size_t kUpdateChunk = 4096;
constexpr size_t kMaxImageBytes = 1920 * 1024;       // the C6's OTA slot size
constexpr size_t kEventRing = 16;
constexpr uint32_t kRebootMarker = 0xC6C6B007u;  // "this reboot was for the companion"

enum class Op : uint8_t { None = 0, Start, Recover, Hold, Release, Update };

portMUX_TYPE sLock = portMUX_INITIALIZER_UNLOCKED;
CompanionMonitor sMonitor;                   // guarded by sLock
RadioHalEventData sEvents[kEventRing];       // guarded by sLock
uint8_t sEvHead = 0, sEvTail = 0;
uint32_t sEventsDropped = 0;
std::atomic<bool> sOpInFlight{false};
std::atomic<bool> sRestarting{false};  // radioCompanionBeforeRestart ran: start nothing new
std::atomic<uint8_t> sOp{static_cast<uint8_t>(Op::None)};
bool sBootInitDone = false;
bool sEverOnline = false;
bool sMismatchReported = false;
bool sBridgeAbsentReported = false;
uint32_t sLastLowMemoryEventMs = 0;
char sLastResult[160] = "none";
bool sHardRebootAllowed = true;  // one companion reboot per power cycle

// After boot the console mirror is off unless `c6console on` is saved or a
// fault armed it (ConsoleMirrorPolicy, Radio_CompanionCore.h); during boot the
// boot window counts as the setting (serviceFaults, B13). 10 min is also the monitor's
// soft-recovery window: the mirror leaves when the escalation memory expires.
constexpr uint32_t kMirrorHealthyMs = 600000;
ConsoleMirrorPolicy sMirror(kMirrorHealthyMs);  // guarded by sLock
uint32_t sFaultsSeen = 0;      // main loop: monitor faults already given to sMirror
uint32_t sOutagesCounted = 0;  // main loop: monitor outages already in the lifetime count
// The lifetime counts (gSettings.c6OutageCount and its two neighbours) changed
// and are not saved yet. Set on the main loop, saved from cmd_exec.
std::atomic<bool> sFaultCountsDirty{false};

// What was running before a stop, so recovery, hold and update put it back.
struct RadioUsers {
  bool espnow = false;
  bool wifi = false;              // radio on for Wi-Fi (also true while ESP-NOW runs)
  bool wifiJoined = false;        // associated to a network when the snapshot was taken
  bool bleServer = false;
  bool g2Client = false;          // the shared client stack is up (glasses, ring and phone open on it)
  bool radioPoweredOff = false;   // stopUsers ran `radiopower off`; `radiopower on` replays its snapshot
  bool http = false;              // the web server ran; `radiopower off` stops it, `radiopower on` does not
};
RadioUsers sHeldUsers;  // restored by `c6hold off`

#if ENABLE_HTTP_SERVER
// An HTTP restart restoreUsers could not do on cmd_exec: a stop deferred past
// an in-flight web request had not run yet (that request waits on cmd_exec,
// behind the restore), or Wi-Fi was still associating. The main-loop tick
// starts the server once both have settled, within the window.
constexpr uint32_t kHttpRestoreWindowMs = 60000;
std::atomic<bool> sHttpRestorePending{false};
std::atomic<uint32_t> sHttpRestoreArmedMs{0};
#endif

}  // namespace

// Survives a software reset: set right before the companion escalation
// reboots the P4, read once at the next boot. NOINIT, because the bootloader
// reloads initialised RTC data from the image on every reset but a wake from
// deep sleep; after power-on the value is arbitrary and only the magic counts.
RTC_NOINIT_ATTR uint32_t gCompanionRebootMarker;

namespace {

template <typename F>
void withMonitor(F fn) {
  portENTER_CRITICAL(&sLock);
  fn(sMonitor);
  portEXIT_CRITICAL(&sLock);
}

CompanionState monitorState() {
  portENTER_CRITICAL(&sLock);
  const CompanionState s = sMonitor.state();
  portEXIT_CRITICAL(&sLock);
  return s;
}

CompanionStats monitorStats() {
  portENTER_CRITICAL(&sLock);
  const CompanionStats s = sMonitor.stats();
  portEXIT_CRITICAL(&sLock);
  return s;
}

void setLastResult(const char* text) {
  portENTER_CRITICAL(&sLock);
  strlcpy(sLastResult, text, sizeof(sLastResult));
  portEXIT_CRITICAL(&sLock);
}

void applyPolicyFromSettings() {
  CompanionPolicy policy;
  policy.heartbeatMs = gSettings.c6HeartbeatSec > 0 ? static_cast<uint32_t>(gSettings.c6HeartbeatSec) * 1000u : 0;
  policy.autoRecover = gSettings.c6AutoRecover;
  policy.autoHold = gSettings.c6AutoHold;
  policy.hardRebootAllowed = sHardRebootAllowed;
  withMonitor([&](CompanionMonitor& m) { m.setPolicy(policy); });
  radioHalConfigureMonitoring(static_cast<uint16_t>(gSettings.c6HeartbeatSec < 0 ? 0 : gSettings.c6HeartbeatSec),
                              kLowMemoryBytes);
}

// ---- events from the HAL (esp_event task): copy only ------------------------
void onHalEvent(const RadioHalEventData& event) {
  portENTER_CRITICAL(&sLock);
  const uint8_t next = static_cast<uint8_t>((sEvHead + 1) % kEventRing);
  if (next == sEvTail) {
    sEventsDropped++;
  } else {
    sEvents[sEvHead] = event;
    sEvHead = next;
  }
  portEXIT_CRITICAL(&sLock);
}

bool popEvent(RadioHalEventData& out) {
  portENTER_CRITICAL(&sLock);
  const bool have = sEvHead != sEvTail;
  if (have) {
    out = sEvents[sEvTail];
    sEvTail = static_cast<uint8_t>((sEvTail + 1) % kEventRing);
  }
  portEXIT_CRITICAL(&sLock);
  return have;
}

// ---- radio users -----------------------------------------------------------
RadioUsers snapshotUsers() {
  RadioUsers u;
#if ENABLE_ESPNOW
  u.espnow = isEspNowInitialized();
#endif
#if ENABLE_WIFI
  u.wifi = wifiRadioOn();
  u.wifiJoined = WiFi.isConnected();
#endif
#if ENABLE_BLUETOOTH
  u.bleServer = isBleServerInitialized();
  u.g2Client = bleStackReady();
#endif
  return u;
}

bool anyRadioUser() {
  const RadioUsers u = snapshotUsers();
  return u.espnow || u.wifi || u.bleServer || u.g2Client;
}

#if ENABLE_BLUETOOTH
// The BLE host (Bluedroid) does not survive its controller rebooting
// underneath it: retiring only the active role left the host believing in
// links and scans the fresh companion never had, and re-initialising the
// client then faulted inside the host's event dispatcher (seen on the bench).
// Retire the role, then take the whole host and controller down through the
// checked HAL teardown, under the recovery transition so no other role change
// can interleave. The role restarts afterwards re-initialise the host.
//
// The server is stopped only through its owner: deinitBluetooth() takes the
// host down itself. It reports false while the Ring owner has not quiesced
// (it has then closed session admission and advertising for this RECOVERING
// claim) or when its own host teardown failed. Forcing the host down under a
// Ring owner still inside a GATT call is the use-after-free its prepare step
// exists to prevent, so the stop is retried a bounded number of times; if it
// never completes, the reset goes ahead without forcing the host down and the
// lifecycle fault keeps Bluetooth off until a reboot, so no role restart
// re-initialises a host that missed the companion's reboot.
void shutDownBleForCompanionReset(const RadioUsers& users) {
  if (!users.bleServer && !users.g2Client && bluetoothHalStatus().hostAbsent()) return;
  if (!bleRoleTransitionBegin(BleRoleTransition::RECOVERING)) {
    logSystemEvent("C6", "BLE role transition busy; the host stays up across the companion reset");
    return;
  }
  // The phone pipe closes as a device owner (its reconnect intent is kept);
  // the shared stack's teardown below runs its host-stopped handshake.
  const bool phoneStopped = !phonePipeActive() || phoneLinkClose(/*userInitiated=*/false);
  bool serverStopped = true;
  if (users.bleServer && isBleServerInitialized()) {
    constexpr int kServerStopAttempts = 3;  // each waits up to 2 s for the Ring owner
    serverStopped = false;
    for (int attempt = 1; attempt <= kServerStopAttempts && !serverStopped; attempt++) {
      serverStopped = deinitBluetooth();
      if (!serverStopped && attempt < kServerStopAttempts) vTaskDelay(pdMS_TO_TICKS(500));
    }
  }
#if ENABLE_G2_GLASSES
  for (int attempt = 0; attempt < 10 && users.g2Client && isG2ClientInitialized(); attempt++) {
    if (deinitG2Client()) break;
    vTaskDelay(pdMS_TO_TICKS(500));  // a worker still owns the runtime; it settles
  }
#endif
  // The ring owner closes as a device owner too (a no-op without the ring).
  const bool ringQuiet = !g2RingIsOpen() || g2RingClose(/*userInitiated=*/false);
  if (!serverStopped || !phoneStopped || !ringQuiet) {
    bleStackSetLifecycleFault(true);
    logSystemEvent("C6", "BLE owner did not stop (phone, ring, or server teardown incomplete): "
                   "host not forced down for the companion reset; Bluetooth stays off until a reboot");
  } else if (!bluetoothHalStatus().hostAbsent()) {
    // The shared stack's verified teardown: the checked HAL teardown, the
    // retired-client acknowledgement, the phone pipe's host-stopped handshake,
    // the setup worker release. It sets the lifecycle fault itself when the
    // companion no longer answers.
    if (!bleStackDown()) {
      logSystemEvent("C6", "BLE host teardown incomplete (%s): Bluetooth stays off until a reboot",
                     bleStackLastRefusal());
    }
  } else {
    bleStackNoteHostLost();
  }
  bleRoleTransitionEnd();
}
#endif

#if ENABLE_WIFI
// A boot Wi-Fi connect still hunting on its own task keeps calling esp_wifi_*
// through the transport. Stop it before the transport goes away. Hosted calls
// to a failing companion can each take seconds, hence the longer wait.
constexpr uint32_t kBootConnectStopWaitMs = 30000;
static void stopBootWifiConnect() {
  if (!wifiSupersedeBackgroundConnect(kBootConnectStopWaitMs)) {
    BROADCAST_PRINTF("[C6] Boot WiFi connect still running after %lu ms",
                     static_cast<unsigned long>(kBootConnectStopWaitMs));
  }
}
#endif

// Stop everything that uses the transport, in the order the radio stack needs.
void stopUsers(RadioUsers& users) {
#if ENABLE_WIFI
  stopBootWifiConnect();
  // The connect may have powered the radio up after the caller's snapshot.
  users.wifi = users.wifi || wifiRadioOn();
#endif
#if ENABLE_BLUETOOTH
  shutDownBleForCompanionReset(users);
#endif
#if ENABLE_HTTP_SERVER
  // `radiopower off` stops the HTTP server too, but its snapshot covers only
  // ESP-NOW and Wi-Fi: `radiopower on` leaves the web server off (as the
  // user's airplane-mode switch does). Remember it here; restoreUsers starts
  // it again. A restart still pending from an earlier reset counts as running.
  users.http = isHttpServerRunning() || sHttpRestorePending.exchange(false);
#endif
#if ENABLE_WIFI
  // `radiopower off` stops ESP-NOW, the HTTP server and Wi-Fi in order and
  // keeps a snapshot of ESP-NOW and Wi-Fi, which `radiopower on` replays.
  if (users.wifi) {
    users.wifiJoined = users.wifiJoined || WiFi.isConnected();
    const char* reply = cmd_radiopower("off");
    logSystemEvent("C6", "radio users: radiopower off -> %s", reply ? reply : "(null)");
    users.radioPoweredOff = true;
  }
#endif
#if ENABLE_ESPNOW
  if (users.espnow && isEspNowInitialized()) cmd_espnow_deinit("");
#endif
}

#if ENABLE_HTTP_SERVER
void armHttpRestore() {
  sHttpRestoreArmedMs.store(millis());
  sHttpRestorePending.store(true);
}

// On cmd_exec, like `openhttp`. Starts the server now when it can, else
// leaves it to httpRestoreTick.
void restartHttpServer() {
  if (httpServerStopPending()) {  // the handle is still set; the stop has not run
    armHttpRestore();
    return;
  }
#if ENABLE_WIFI
  const bool linked = wifiRadioState() == WIFI_RADIO_CONNECTED;
#else
  const bool linked = true;
#endif
  if (linked && !isHttpServerRunning()) cmd_httpstart("");  // `openhttp`
  if (isHttpServerRunning()) {
    sHttpRestorePending.store(false);
  } else {
    armHttpRestore();
  }
}

void httpRestoreProc(void*) {
  if (!httpServerStopPending() && !isHttpServerRunning()) {
    const char* result = cmd_httpstart("");
    if (!isHttpServerRunning()) {
      logSystemEvent("C6", "HTTP server not restarted after the companion reset: %s", result ? result : "?");
    }
  }
}

// Main loop, between companion procedures.
void httpRestoreTick(uint32_t now) {
  if (!sHttpRestorePending.load()) return;
  if (now - sHttpRestoreArmedMs.load() >= kHttpRestoreWindowMs) {
    sHttpRestorePending.store(false);
    logSystemEvent("C6", "HTTP server not restarted after the companion reset (no Wi-Fi link within %lu s); "
                   "run openhttp", static_cast<unsigned long>(kHttpRestoreWindowMs / 1000));
    return;
  }
  if (httpServerStopPending()) return;
  if (isHttpServerRunning()) {
    sHttpRestorePending.store(false);
    return;
  }
#if ENABLE_WIFI
  if (wifiRadioDisplayState() != WIFI_RADIO_CONNECTED) return;
#endif
  if (submitDeferredToCmdExec(httpRestoreProc, nullptr)) sHttpRestorePending.store(false);
}
#endif

void restoreUsers(const RadioUsers& users) {
#if ENABLE_WIFI
  if (users.radioPoweredOff) {  // ESP-NOW first, then Wi-Fi, from its snapshot
    const char* reply = cmd_radiopower("on");
    logSystemEvent("C6", "radio users: radiopower on -> %s", reply ? reply : "(null)");
  }
#endif
#if ENABLE_ESPNOW
  if (users.espnow && !isEspNowInitialized()) cmd_espnow_init("");
#endif
#if ENABLE_WIFI
  // After the companion resets, its Wi-Fi driver can come back started but
  // not joined, and `radiopower on` then finds the radio already on and joins
  // nothing (bench 2026-11-18, after c6update: no network until a reboot).
  // Join again when the device was on a network before the reset. Ask the
  // companion, not WiFi.isConnected(): the host-side connected flag survives
  // the companion reset and still reads true here.
  wifi_ap_record_t ap;
  const bool joinedNow = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  if (users.wifiJoined && !joinedNow) {
    logSystemEvent("C6", "radio users: Wi-Fi not joined after the companion reset; joining again");
    setupWifi();
  }
#endif
#if ENABLE_BLUETOOTH
  if (users.bleServer) {
    if (initBluetooth()) startBleAdvertising();
  } else if (users.g2Client) {
    // The shared client stack; the devices reopen through the boot reconnect
    // and their reseeks (each admission opens its device). The reconnect only
    // arms them, after its own settle time; nothing here waits.
    if (bleStackUp()) bleBootReconnect();
  }
#endif
#if ENABLE_HTTP_SERVER
  // Last, so DHCP has had the BLE restore's time too. Without this the web UI
  // stayed down after every companion reset with Wi-Fi up (c6restart, c6hold
  // off, the automatic recoveries; bench 2026-11-08: Wi-Fi back, port 80
  // refused until a reboot).
  if (users.http) restartHttpServer();
#endif
}

// The boot would have started these; the companion came up too late for it.
void bringUpConfiguredUsers() {
  RadioUsers wanted;
#if ENABLE_WIFI
  wanted.wifi = gSettings.wifiAutoStart;
#endif
#if ENABLE_ESPNOW
  wanted.espnow = gSettings.espnowAutoStart;
#endif
#if ENABLE_BLUETOOTH
  if (gSettings.bleAutoStart) {
    wanted.bleServer = gSettings.bleMode == BLE_MODE_SERVER;
    wanted.g2Client = gSettings.bleMode == BLE_MODE_G2_CLIENT;
  }
#endif
  const RadioUsers running = snapshotUsers();
#if ENABLE_WIFI
  if (wanted.wifi && !running.wifi) setupWifi();
#endif
#if ENABLE_ESPNOW
  if (wanted.espnow && !running.espnow) cmd_espnow_init("");
#endif
#if ENABLE_BLUETOOTH
  if (wanted.bleServer && !running.bleServer) {
    if (initBluetooth()) startBleAdvertising();
  } else if (wanted.g2Client && !running.g2Client) {
    // The shared stack, then each peer with auto-reconnect on opens its own
    // device, as at boot (armed here, opened by the reconnect tick).
    if (bleStackUp()) bleBootReconnect();
  }

#endif
}

// ---- after the transport is up --------------------------------------------
void confirmPendingImage() {
  const RadioCompanionIdentity& id = radioHalIdentity();
  if (!id.infoKnown || id.imageState != ESP_NOW_HOSTED_IMAGE_PENDING_VERIFY) return;
  const esp_err_t err = radioHalBridgeConfirmImage();
  if (err == ESP_OK) {
    logSystemEvent("C6", "companion image confirmed (slot %u, %s)", id.runningSlot, id.build);
    systemEventPost(SYSEVT_COMPANION_UPDATED, id.build, "confirmed");
    radioHalRefreshIdentity();
  } else {
    logSystemEvent("C6", "companion image confirmation failed: %s", esp_err_to_name(err));
  }
}

void reportIdentity() {
  const RadioCompanionIdentity& id = radioHalIdentity();
  char subject[48];
  snprintf(subject, sizeof(subject), "%" PRIu32 ".%" PRIu32 ".%" PRIu32, id.major, id.minor, id.patch);
  systemEventPost(SYSEVT_COMPANION_ONLINE, subject, radioHalBridgeStateName(id.bridge));
  if (id.versionKnown && !id.versionMatches && !sMismatchReported) {
    sMismatchReported = true;
    systemEventPost(SYSEVT_COMPANION_MISMATCH, subject, HW1_C6_HOSTED_TAG);
    logSystemEvent("C6", "companion runs ESP-Hosted %s, qualified %s", subject, HW1_C6_HOSTED_TAG);
  }
  if (id.bridge == RadioBridgeState::Absent && !sBridgeAbsentReported) {
    sBridgeAbsentReported = true;
    logSystemEvent("C6", "companion firmware has no ESP-NOW bridge; Wi-Fi/BLE only (tools/p4/companion)");
  }
  confirmPendingImage();
}

// The transport came up on its own (a feature started it after an idle
// close): the companion rebooted, so its monitoring configuration is gone.
void onTransportResumed() {
  radioHalRefreshIdentity();
  applyPolicyFromSettings();
  reportIdentity();
  sEverOnline = true;
}

// ---- procedures (run on the command executor task) -------------------------
void finishOp() {
  sOp.store(static_cast<uint8_t>(Op::None));
  sOpInFlight.store(false);
}

void startProc(void*) {
  // Offline means the transport is dead or never came up; Arduino may still
  // consider Hosted initialised. Tear it down as lost so the start is real.
  radioHalMarkTransportLost();
  radioHalStopTransport();
  const bool ok = radioHalStartTransport() == ESP_OK;
  withMonitor([&](CompanionMonitor& m) { m.onStartResult(millis(), ok); });
  if (ok) {
    applyPolicyFromSettings();
    reportIdentity();
    setLastResult("start: companion online");
    if (!sEverOnline) bringUpConfiguredUsers();  // the boot skipped them
    sEverOnline = true;
  } else {
    setLastResult("start: companion did not answer");
    systemEventPost(SYSEVT_COMPANION_OFFLINE, "start_failed", "no answer on SDIO");
  }
  finishOp();
}

void recoverProc(void*) {
  RadioUsers users = snapshotUsers();
  // A companion that still answers (manual restart, watchdog miss on a live
  // link) gets a clean stop: the BLE host must retire its controller through
  // real acknowledgements or it cannot be reopened safely. Only a dead link is
  // torn down as lost, where every remote call would just time out.
  if (!radioHalTransportUp()) radioHalMarkTransportLost();
  logSystemEvent("C6", "recovery: stopping radio users (espnow=%d wifi=%d ble=%d g2=%d)", users.espnow,
                 users.wifi, users.bleServer, users.g2Client);
  stopUsers(users);
  radioHalStopTransport();
  const bool ok = radioHalStartTransport() == ESP_OK;
  // Record the result first: the radio gate consults the monitor state, and
  // the users restored below must not be refused as "still recovering".
  withMonitor([&](CompanionMonitor& m) { m.onRecoveryResult(millis(), ok); });
  if (ok) {
    applyPolicyFromSettings();
    reportIdentity();
    restoreUsers(users);
    setLastResult("recovery: companion back, radio restored");
    logSystemEvent("C6", "recovery complete");
  } else {
    setLastResult("recovery: companion did not come back");
    systemEventPost(SYSEVT_COMPANION_OFFLINE, "recovery_failed", "no answer on SDIO");
    logSystemEvent("C6", "recovery failed: companion did not answer");
  }
  finishOp();
}

void holdProc(void*) {
  sHeldUsers = snapshotUsers();
  stopUsers(sHeldUsers);
  radioHalStopTransport();
  const esp_err_t err = radioHalHold(true);
  if (err == ESP_OK) {
    withMonitor([&](CompanionMonitor& m) { m.onHold(millis()); });
    setLastResult("hold: companion held in reset");
    systemEventPost(SYSEVT_COMPANION_OFFLINE, "held", "radio off by request");
  } else {
    setLastResult("hold: failed");
  }
  finishOp();
}

void releaseProc(void*) {
  radioHalHold(false);
  withMonitor([&](CompanionMonitor& m) {
    m.onRelease(millis());
    m.onStartAttempt(millis());
  });
  const bool ok = radioHalStartTransport() == ESP_OK;
  withMonitor([&](CompanionMonitor& m) { m.onStartResult(millis(), ok); });
  if (ok) {
    applyPolicyFromSettings();
    reportIdentity();
    restoreUsers(sHeldUsers);
    sHeldUsers = RadioUsers();
    setLastResult("release: companion online");
  } else {
    setLastResult("release: companion did not answer");
  }
  finishOp();
}

// ---- firmware update ---------------------------------------------------------
struct UpdateJob {
  String path;
  AuthContext ctx;  // the caller's identity, for the guarded file open
};

// A candidate file must be an ESP32-C6 application image that carries this
// bridge; anything else would leave the board without ESP-NOW or without a
// radio at all until the next cable flash.
bool validateImage(File& file, size_t size, char* why, size_t whyCap) {
  if (size < 4096 || size > kMaxImageBytes) {
    snprintf(why, whyCap, "size %u bytes is not a C6 application image", static_cast<unsigned>(size));
    return false;
  }
  esp_image_header_t header;
  if (file.read(reinterpret_cast<uint8_t*>(&header), sizeof(header)) != sizeof(header)) {
    snprintf(why, whyCap, "could not read the image header");
    return false;
  }
  if (header.magic != ESP_IMAGE_HEADER_MAGIC) {
    snprintf(why, whyCap, "not an ESP firmware image (magic 0x%02X)", header.magic);
    return false;
  }
  if (header.chip_id != ESP_CHIP_ID_ESP32C6) {
    snprintf(why, whyCap, "image is for chip id 0x%04X, not the ESP32-C6", static_cast<unsigned>(header.chip_id));
    return false;
  }
  const char* marker = ESP_NOW_HOSTED_BRIDGE_MARKER;
  const size_t markerLen = strlen(marker);
  uint8_t* buf = static_cast<uint8_t*>(ps_alloc(kUpdateChunk + markerLen, AllocPref::PreferPsram, "c6.scan"));
  if (!buf) {
    snprintf(why, whyCap, "out of memory for the image scan");
    return false;
  }
  bool found = false;
  size_t carry = 0;
  file.seek(0);
  while (!found) {
    const size_t got = file.read(buf + carry, kUpdateChunk);
    if (got == 0) break;
    const size_t total = carry + got;
    for (size_t i = 0; i + markerLen <= total; i++) {
      if (memcmp(buf + i, marker, markerLen) == 0) {
        found = true;
        break;
      }
    }
    carry = total >= markerLen - 1 ? markerLen - 1 : total;
    memmove(buf, buf + total - carry, carry);
  }
  free(buf);
  file.seek(0);
  if (!found) {
    snprintf(why, whyCap, "image carries no HardwareOne ESP-NOW bridge (%s)", marker);
    return false;
  }
  return true;
}

// After activate: the companion reboots after about 2 s, starts in under 1 s
// and confirms itself 4 s later (the bridge's SELF_CONFIRM_MS). 10 s covers it
// with margin; the link is down for that time either way.
constexpr uint32_t kUpdateRebootWaitMs = 10000;

void updateProc(void* arg) {
  UpdateJob* job = static_cast<UpdateJob*>(arg);
  char why[128] = {};
  bool ok = false;
  File file = VFS::openGuarded(job->path, "r", job->ctx);
  if (!file) {
    snprintf(why, sizeof(why), "cannot open %s", job->path.c_str());
  } else if (!validateImage(file, file.size(), why, sizeof(why))) {
    // why is set
  } else {
    const size_t size = file.size();
    withMonitor([&](CompanionMonitor& m) { m.onUpdateStarted(); });
    // ESP-NOW and BLE would compete with the transfer for the link and are
    // interrupted by the companion's reboot anyway. Wi-Fi may stay up: the
    // transport carries the update whether or not Wi-Fi uses it. A boot
    // connect still hunting is stopped, though: its driver restarts (and the
    // IDLE-recovery deinit) would run during the transfer.
#if ENABLE_WIFI
    stopBootWifiConnect();
#endif
    // The slot the companion runs now; after the update it must run the other one.
    const RadioCompanionIdentity& before = radioHalIdentity();
    const uint8_t slotBefore = before.infoKnown ? before.runningSlot : 0xff;
    RadioUsers users = snapshotUsers();
#if ENABLE_BLUETOOTH
    shutDownBleForCompanionReset(users);  // the companion reboots into the new image
#endif
#if ENABLE_ESPNOW
    if (users.espnow) cmd_espnow_deinit("");
#endif
    // Power Wi-Fi (and the web server) down before the transfer, while the
    // companion still answers, as c6restart does. Two orders failed on the
    // bench (2026-11-18): stopping them after activate, when the companion had
    // already rebooted itself, left the host's Wi-Fi state stale (the radio
    // counted as on, re-joining failed with "failed to re-arm STA mode", no
    // network until a reboot); stopping them between the transfer and
    // activate could close the transport, and reopening it reset the
    // companion and lost the activation. Wi-Fi is down for the transfer; it
    // drops during the companion's reboot anyway.
    {
      RadioUsers rest = users;  // ESP-NOW and BLE are already down
      rest.espnow = false;
      rest.bleServer = false;
      rest.g2Client = false;
      stopUsers(rest);
      users.radioPoweredOff = rest.radioPoweredOff;
      users.http = rest.http;
    }
    // Closing the radio users can close the transport too (Arduino deinits
    // Hosted when nothing uses it); the transfer needs it up.
    esp_err_t err = radioHalTransportUp() ? ESP_OK : radioHalStartUpdateTransport();
    BROADCAST_PRINTF("[C6] Updating companion firmware from %s (%u bytes)", job->path.c_str(),
                     static_cast<unsigned>(size));
    uint8_t* buf = static_cast<uint8_t*>(ps_alloc(kUpdateChunk, AllocPref::PreferPsram, "c6.update"));
    if (err == ESP_OK) err = buf ? radioHalUpdateBegin() : ESP_ERR_NO_MEM;
    size_t sent = 0;
    uint8_t lastPercent = 0;
    while (err == ESP_OK && sent < size) {
      const size_t got = file.read(buf, kUpdateChunk);
      if (got == 0) {
        err = ESP_ERR_INVALID_SIZE;
        break;
      }
      err = radioHalUpdateWrite(buf, got);
      sent += got;
      const uint8_t percent = static_cast<uint8_t>((sent * 100) / size);
      if (percent / 10 != lastPercent / 10) {
        BROADCAST_PRINTF("[C6] %u%%", percent);
        lastPercent = percent;
      }
    }
    if (buf) free(buf);
    if (err == ESP_OK) err = radioHalUpdateEnd();
    if (err == ESP_OK) err = radioHalUpdateActivate();
    if (err != ESP_OK) {
      snprintf(why, sizeof(why), "transfer failed after %u bytes: %s", static_cast<unsigned>(sent),
               esp_err_to_name(err));
      if (!radioHalTransportUp()) {
        // The link failed during the transfer (bench 2026-11-18: SDIO write
        // timeouts at 10 %). Restart it: the companion resets onto its old
        // image (the new one was never activated), and restoreUsers below
        // powers Wi-Fi up again from the snapshot taken before the transfer.
        radioHalMarkTransportLost();
        radioHalStopTransport();
        if (radioHalStartTransport() != ESP_OK) {
          snprintf(why, sizeof(why), "transfer failed after %u bytes: %s; the companion did not come back",
                   static_cast<unsigned>(sent), esp_err_to_name(err));
        }
      }
      withMonitor([&](CompanionMonitor& m) { m.onUpdateFinished(millis(), radioHalTransportUp()); });
      restoreUsers(users);  // after the state change: the radio gate reads it
    } else {
      // The companion reboots into the new image two seconds after activate.
      // Rebuilding the link resets it once more (Hosted resets the companion on
      // every transport start), and a reset before the new image is confirmed
      // makes the rollback bootloader return to the old image. The bridge
      // therefore confirms its own image once it has run a few seconds after a
      // pending boot (SELF_CONFIRM_MS in esp_now_hosted_slave.c); wait past that point first.
      BROADCAST_PRINTF("[C6] Image accepted; waiting for the companion to start it");
      vTaskDelay(pdMS_TO_TICKS(kUpdateRebootWaitMs));
      radioHalMarkTransportLost();  // the radio users were stopped before activate
      radioHalStopTransport();
      ok = radioHalStartTransport() == ESP_OK;
      // State first, then the users: the radio gate must not refuse them.
      withMonitor([&](CompanionMonitor& m) { m.onUpdateFinished(millis(), radioHalTransportUp()); });
      if (ok) {
        applyPolicyFromSettings();
        const RadioCompanionIdentity& id = radioHalIdentity();
        if (id.infoKnown && slotBefore != 0xff && id.runningSlot == slotBefore) {
          // Same slot as before the transfer: the new image did not stay.
          snprintf(why, sizeof(why),
                   "the companion is back on its previous image (slot %u); the new one did not start or was not confirmed",
                   static_cast<unsigned>(slotBefore));
          ok = false;
        } else if (id.bridge == RadioBridgeState::Present || id.bridge == RadioBridgeState::PresentNoInfo) {
          confirmPendingImage();
          systemEventPost(SYSEVT_COMPANION_UPDATED, id.build, "running");
          logSystemEvent("C6", "companion updated to %s (Hosted %" PRIu32 ".%" PRIu32 ".%" PRIu32 ")", id.build,
                         id.major, id.minor, id.patch);
        } else {
          // Never confirmed: the bootloader rolls back on the next reset.
          snprintf(why, sizeof(why),
                   "new image answers Hosted but not the bridge; it rolls back on the next companion reset");
          ok = false;
        }
        reportIdentity();
        restoreUsers(users);
      } else {
        snprintf(why, sizeof(why), "companion did not come back after the update");
      }
    }
  }
  if (file) file.close();
  if (ok) {
    setLastResult("update: companion updated and confirmed");
    BROADCAST_PRINTF("[C6] Update complete");
  } else {
    char text[160];
    snprintf(text, sizeof(text), "update: %s", why);
    setLastResult(text);
    BROADCAST_PRINTF("[C6] Update failed: %s", why);
    logSystemEvent("C6", "companion update failed: %s", why);
  }
  delete job;
  finishOp();
}

bool submitOp(Op op, ExecReq::DeferredFn fn, void* arg) {
  if (sRestarting.load()) return false;  // the P4 restarts; the companion stays held
  bool expected = false;
  if (!sOpInFlight.compare_exchange_strong(expected, true)) return false;
  sOp.store(static_cast<uint8_t>(op));
  if (!submitDeferredToCmdExec(fn, arg)) {
    finishOp();
    return false;
  }
  return true;
}

const char* opName(Op op) {
  switch (op) {
    case Op::Start: return "start";
    case Op::Recover: return "recovery";
    case Op::Hold: return "hold";
    case Op::Release: return "release";
    case Op::Update: return "update";
    default: return "none";
  }
}

// ---- console mirror and lifetime fault counts ------------------------------
// A fault (not the setting or the boot) wants the mirror.
bool mirrorArmed() {
  portENTER_CRITICAL(&sLock);
  const bool armed = sMirror.armed();
  portEXIT_CRITICAL(&sLock);
  return armed;
}

// Why the mirror is on or off, as c6status json reports it.
const char* mirrorReason() {
  if (!radioHalConsoleMirrorSupported()) return "unsupported";
  if (!radioHalConsoleMirrorOn()) return "off";
  if (gSettings.c6ConsoleMirror) return "saved";
  return mirrorArmed() ? "fault" : "boot";
}

// The same for people (c6status, c6console).
const char* mirrorText() {
  if (!radioHalConsoleMirrorSupported()) return "not available on this board";
  if (!radioHalConsoleMirrorOn()) {
    return gSettings.c6ConsoleMirror ? "off (c6console is on, but the mirror did not start)"
                                     : "off (runs during boot; starts by itself after a companion fault)";
  }
  if (gSettings.c6ConsoleMirror) return "on (saved: c6console on; c6console off makes it fault-only)";
  return mirrorArmed() ? "on after a companion fault (stops once the companion has been healthy for 10 minutes)"
                       : "on for the boot (stops when boot ends)";
}

// cmd_exec, like `c6console`: after boot every start and stop of the mirror
// runs on this one task (radioHalConsoleMirror has no lock, and a stop waits
// up to about 220 ms for the mirror task, which the main loop must not).
// arg: non-null to start, null to stop.
void consoleMirrorProc(void* arg) {
  portENTER_CRITICAL(&sLock);
  const bool armed = sMirror.armed();
  portEXIT_CRITICAL(&sLock);
  // On during boot (owner decision B13), and after it for a fault or the setting.
  const bool booting = bootDebugInProgress();
  const bool wanted = armed || gSettings.c6ConsoleMirror || booting;
  if (arg) {
    if (!wanted || radioHalConsoleMirrorOn()) return;  // `c6console off` came first, or it runs already
    const esp_err_t err = radioHalConsoleMirror(true);
    if (err == ESP_OK) {
      if (gSettings.c6ConsoleMirror) {
        logSystemEvent("C6", "console mirror on (c6console on)");
      } else if (!armed) {
        logSystemEvent("C6", "console mirror on for the boot; it stops when boot ends");
      } else {
        logSystemEvent("C6", "console mirror on after a companion fault; it stops once the companion has been "
                             "healthy for 10 minutes (c6console on keeps it)");
      }
    } else if (err != ESP_ERR_NOT_SUPPORTED) {
      // One attempt per arming (the policy does not ask again): no retry loop
      // when the internal memory for it is not there.
      logSystemEvent("C6", "console mirror not started: %s", esp_err_to_name(err));
    }
    return;
  }
  if (wanted || !radioHalConsoleMirrorOn()) return;  // a fault or `c6console on` came since the stop was asked
  radioHalConsoleMirror(false);
  logSystemEvent("C6", "console mirror off: boot ended, no companion fault for 10 minutes, or the saved setting "
                       "was switched off");
}

// A fault for the lifetime counts. Plain assignments, as HardwareOne.cpp does
// for crashCount: setSetting() would post a setting-changed event per field
// and write the file on the caller's task. The save follows from cmd_exec.
void noteLifetimeFault(uint32_t outages, uint32_t reboots) {
  gSettings.c6OutageCount += outages;
  gSettings.c6RebootCount += reboots;
  // The time belongs to this fault. With no clock it becomes 0 ("not
  // recorded"): an earlier fault's time must not be shown as the last one.
  gSettings.c6LastFaultEpochMs = Clock::epochMillisOrZero();
  sFaultCountsDirty.store(true);
}

// cmd_exec: the ordinary settings save. It is never run on the main loop: the
// writer asks Wi-Fi for the SSID while Wi-Fi counts as joined, and with a
// dead companion that request waits out its timeout.
void faultCountsSaveProc(void*) {
  if (!requestSettingsPersist()) {
    logSystemEvent("C6", "companion fault counts not saved yet; the settings writer retries");
  }
}

// Main loop (from dispatch) and boot init. Gives new faults to the mirror
// policy and to the lifetime counts, hands the mirror's start or stop to
// cmd_exec, and, when `quiet` (no companion action starts in this tick),
// queues the save of changed counts. Never blocks.
void serviceFaults(uint32_t now, bool quiet) {
  const CompanionStats stats = monitorStats();
  const CompanionState state = monitorState();
  if (stats.outages != sOutagesCounted) {
    noteLifetimeFault(stats.outages - sOutagesCounted, 0);
    sOutagesCounted = stats.outages;
  }
  const bool fault = stats.faults != sFaultsSeen;
  sFaultsSeen = stats.faults;
  const bool running = radioHalConsoleMirrorOn();
  portENTER_CRITICAL(&sLock);
  if (fault) sMirror.onFault(now);
  // The boot counts as the setting being on (B13): the mirror runs until boot
  // ends, then the policy stops it unless the setting or a fault wants it.
  const MirrorStep step = sMirror.tick(now, state, gSettings.c6ConsoleMirror || bootDebugInProgress(), running);
  portEXIT_CRITICAL(&sLock);
  if (step != MirrorStep::None &&
      !submitDeferredToCmdExec(consoleMirrorProc, step == MirrorStep::Start ? &sMirror : nullptr)) {
    portENTER_CRITICAL(&sLock);
    sMirror.notTaken(step);  // the queue was full: offered again next tick
    portEXIT_CRITICAL(&sLock);
  }
  if (quiet && sFaultCountsDirty.load() && submitDeferredToCmdExec(faultCountsSaveProc, nullptr)) {
    sFaultCountsDirty.store(false);
  }
}

// ---- event processing on the main loop ------------------------------------
void handleEvent(const RadioHalEventData& event, uint32_t now) {
  switch (event.type) {
    case RadioHalEvent::TransportUp: {
      const CompanionState before = monitorState();
      withMonitor([&](CompanionMonitor& m) { m.onTransportUp(now); });
      // A feature re-opened the transport after an idle close: the companion
      // rebooted for it, so its identity and monitoring must be re-read.
      if (before == CompanionState::Idle && !sOpInFlight.load()) onTransportResumed();
      // Every fresh Hosted session (a recovery, a release, an idle reopen)
      // sets rpc_core/rpc_rsp/rpc_evt back to WARN in esp_hosted_init(): the
      // radio stack tags take their flag's (or saved esplog) level again.
      applyRadioStackLogLevels();
      break;
    }
    case RadioHalEvent::TransportDown:
      withMonitor([&](CompanionMonitor& m) { m.onTransportDown(now); });
      break;
    case RadioHalEvent::TransportFailure:
      withMonitor([&](CompanionMonitor& m) { m.onTransportFailure(now); });
      applyRadioStackLogLevels();  // a failed session start ran esp_hosted_init too
      if (!sOpInFlight.load()) {
        systemEventPost(SYSEVT_COMPANION_OFFLINE, "transport_failure", "SDIO link failed");
        logSystemEvent("C6", "transport failure");
      }
      break;
    case RadioHalEvent::Heartbeat:
      withMonitor([&](CompanionMonitor& m) { m.onHeartbeat(now, event.value); });
      break;
    case RadioHalEvent::CompanionBoot: {
      const CompanionState before = monitorState();
      const bool expected = sOpInFlight.load() || before != CompanionState::Online;
      withMonitor([&](CompanionMonitor& m) { m.onCompanionBoot(now, static_cast<uint8_t>(event.value), expected); });
      systemEventPost(SYSEVT_COMPANION_RESTARTED, radioHalResetReasonLabel(static_cast<uint8_t>(event.value)),
                      expected ? "expected" : "unexpected");
      if (!expected) {
        logSystemEvent("C6", "companion reset unexpectedly (%s)",
                       radioHalResetReasonLabel(static_cast<uint8_t>(event.value)));
      }
      break;
    }
    case RadioHalEvent::Memory:
      // The companion reports only after its internal 8-bit or DMA heap fell
      // under the threshold, so every report is an alarm. event.value is its
      // whole free heap, which can stay above the threshold then.
      if (now - sLastLowMemoryEventMs > kLowMemoryEventCooldownMs) {
        sLastLowMemoryEventMs = now;
        char free[16], minimum[16];
        snprintf(free, sizeof(free), "%" PRIu32, event.value);
        snprintf(minimum, sizeof(minimum), "%" PRIu32, event.value2);
        systemEventPost(SYSEVT_COMPANION_LOW_MEMORY, free, minimum);
      }
      break;
  }
}

void dispatch(CompanionAction action, uint32_t now) {
  // Before the action: a recovery's mirror start is queued ahead of the
  // recovery itself, so the mirror shows the companion's restart. Not before
  // a reboot: nothing is counted or queued in a boot that is about to end
  // (the next boot counts the outage and the reboot from the RTC marker).
  if (action != CompanionAction::HardReboot) serviceFaults(now, action == CompanionAction::None);
  switch (action) {
    case CompanionAction::None:
      break;
    case CompanionAction::StartTransport:
      withMonitor([&](CompanionMonitor& m) { m.onStartAttempt(now); });
      logSystemEvent("C6", "retrying the companion transport");
      if (!submitOp(Op::Start, startProc, nullptr)) {
        withMonitor([&](CompanionMonitor& m) { m.onStartResult(now, false); });
      }
      break;
    case CompanionAction::Recover: {
      const CompanionStats stats = monitorStats();
      withMonitor([&](CompanionMonitor& m) { m.onRecoveryStarted(now); });
      systemEventPost(SYSEVT_COMPANION_OFFLINE, companionOutageName(stats.lastOutage), "recovering");
      logSystemEvent("C6", "companion outage (%s): soft recovery", companionOutageName(stats.lastOutage));
      if (!submitOp(Op::Recover, recoverProc, nullptr)) {
        withMonitor([&](CompanionMonitor& m) { m.onRecoveryResult(now, false); });
      }
      break;
    }
    case CompanionAction::HardReboot: {
      const CompanionStats stats = monitorStats();
      systemEventPost(SYSEVT_COMPANION_REBOOT, companionOutageName(stats.lastOutage), "soft recovery kept failing");
      logSystemEvent("C6", "rebooting: companion outage (%s) after %" PRIu32 " soft recoveries",
                     companionOutageName(stats.lastOutage), stats.softRecoveries);
      broadcastOutput("[C6] Companion keeps failing; rebooting to recover the radio");
      // The marker tells the next boot this reboot was for the companion.
      // rebootDevice finalizes a recording in progress, records the reason and
      // flushes the event log, then waits 750 ms for output before restarting.
      gCompanionRebootMarker = kRebootMarker;
      char detail[96];
      snprintf(detail, sizeof(detail), "companion outage (%s) after %" PRIu32 " soft recoveries",
               companionOutageName(stats.lastOutage), stats.softRecoveries);
      rebootDevice("c6-companion", detail, 750);
      break;
    }
    case CompanionAction::Hold:
      if (anyRadioUser()) break;  // a feature came back while idle; keep the transport
      if (radioHalHold(true) == ESP_OK) {
        withMonitor([&](CompanionMonitor& m) { m.onHold(now); });
        logSystemEvent("C6", "idle: companion held in reset");
      }
      break;
  }
}

// ---- status ------------------------------------------------------------------
void fillStatus(JsonObject out, bool full) {
  const uint32_t now = millis();
  const CompanionState state = monitorState();
  const CompanionStats stats = monitorStats();
  const RadioCompanionIdentity& id = radioHalIdentity();
  out["backend"] = "hosted";
  out["state"] = companionStateName(state);
  out["transport_up"] = radioHalTransportUp();
  out["held"] = radioHalHeld();
  out["operation"] = opName(static_cast<Op>(sOp.load()));
  out["outage"] = companionOutageName(stats.lastOutage);
  out["auto_recover"] = (bool)gSettings.c6AutoRecover;
  out["auto_hold"] = (bool)gSettings.c6AutoHold;
  out["reboot_escalation"] = sHardRebootAllowed;
  out["console_mirror"] = radioHalConsoleMirrorOn();
  JsonObject fw = out["firmware"].to<JsonObject>();
  if (id.versionKnown) {
    char v[24];
    snprintf(v, sizeof(v), "%" PRIu32 ".%" PRIu32 ".%" PRIu32, id.major, id.minor, id.patch);
    fw["hosted"] = v;
    fw["match"] = id.versionMatches;
  }
  fw["expected"] = HW1_C6_HOSTED_TAG;
  if (id.descKnown) {
    fw["project"] = id.project;
    fw["version"] = id.version;
    fw["idf"] = id.idf;
    fw["built"] = String(id.date) + " " + id.time;
  }
  JsonObject bridge = out["bridge"].to<JsonObject>();
  bridge["state"] = radioHalBridgeStateName(id.bridge);
  if (id.infoKnown) {
    bridge["wire"] = id.bridgeWire;
    bridge["image_state"] = id.imageState == ESP_NOW_HOSTED_IMAGE_PENDING_VERIFY ? "pending"
                            : id.imageState == ESP_NOW_HOSTED_IMAGE_INVALID         ? "invalid"
                            : id.imageState == ESP_NOW_HOSTED_IMAGE_VALID           ? "valid"
                                                                                    : "unknown";
    bridge["slot"] = id.runningSlot;
    bridge["build"] = id.build;
    bridge["ble_max_connections"] = id.bleMaxConnections;  // 0: not reported
  }
  out["ble_links"] = radioHalCompanionBleLinks();
  JsonObject hb = out["heartbeat"].to<JsonObject>();
  hb["interval_sec"] = gSettings.c6HeartbeatSec;
  hb["seen"] = stats.heartbeatsSeen;
  hb["age_ms"] = stats.heartbeatsSeen ? (unsigned long)(now - stats.lastHeartbeatAt) : 0;
  {
    portENTER_CRITICAL(&sLock);
    const uint32_t missed = sMonitor.missedHeartbeats(now);
    portEXIT_CRITICAL(&sLock);
    hb["missed"] = missed;
  }
  out["boot_count"] = stats.bootCount;
  out["last_reset_reason"] = radioHalResetReasonLabel(stats.lastResetReason);
  if (!full) return;
  if (id.chipKnown) {
    JsonObject chip = out["chip"].to<JsonObject>();
    chip["id"] = id.chipId;
    chip["name"] = id.chip;
  }
  if (id.infoKnown) {
    JsonObject live = out["companion"].to<JsonObject>();
    live["uptime_ms"] = id.uptimeMs;
    live["free_heap"] = id.freeHeap;
    live["min_free_heap"] = id.minFreeHeap;
    live["cpu_mhz"] = id.cpuMhz;
    live["reset_reason"] = radioHalResetReasonLabel(id.resetReason);
    live["native_espnow"] = id.nativeEspNowVersion;
  }
  const RadioCompanionMemory& mem = radioHalLastMemory();
  if (mem.known) {
    JsonObject m = out["memory"].to<JsonObject>();
    m["free"] = mem.freeHeap;
    m["min_free"] = mem.minFreeHeap;
    m["internal_free"] = mem.internalFree;
    m["internal_largest"] = mem.internalLargest;
    m["age_ms"] = (unsigned long)(now - mem.atMs);
  }
  RadioBridgeStats bs;
  radioHalBridgeStats(bs);
  JsonObject counters = out["bridge_counters"].to<JsonObject>();
  counters["timeouts"] = bs.timeouts;
  counters["transport_errors"] = bs.transportErrors;
  counters["events_dropped"] = bs.eventsDropped;
  counters["malformed"] = bs.malformed;
  counters["stale"] = bs.stale;
  counters["hci_tx_down_drops"] = bs.hciTxDownDrops;
  JsonObject rec = out["recovery"].to<JsonObject>();
  rec["start_attempts"] = stats.startAttempts;
  rec["start_failures"] = stats.startFailures;
  rec["soft"] = stats.softRecoveries;
  rec["failed"] = stats.recoveriesFailed;
  rec["hard_requested"] = stats.hardRebootsRequested;
  // Incidents: this boot, and kept across restarts (settings rows, saved after a fault).
  rec["outages"] = stats.outages;
  rec["lifetime_outages"] = gSettings.c6OutageCount;
  rec["lifetime_reboots"] = gSettings.c6RebootCount;
  if (gSettings.c6LastFaultEpochMs > 0) {
    rec["last_fault_epoch_ms"] = gSettings.c6LastFaultEpochMs;
  } else {
    rec["last_fault_epoch_ms"] = nullptr;  // none yet, or the clock was not set at the time
  }
  rec["outage_age_ms"] = stats.lastOutage == CompanionOutage::None ? 0 : (unsigned long)(now - stats.lastOutageAt);
  rec["next_retry_ms"] = stats.retryPending ? (long)(stats.nextRetryAt - now) : 0;
  rec["online_age_ms"] = state == CompanionState::Online ? (unsigned long)(now - stats.onlineSince) : 0;
  rec["events_dropped"] = sEventsDropped;
  out["console_mirror_reason"] = mirrorReason();  // off | saved | fault | unsupported
  char last[sizeof(sLastResult)];
  portENTER_CRITICAL(&sLock);
  memcpy(last, sLastResult, sizeof(last));
  portEXIT_CRITICAL(&sLock);
  out["last_result"] = last;  // char[]: ArduinoJson copies it
}

// ---- commands ---------------------------------------------------------------
const char* cmd_c6status(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // A live view costs a few round trips; refresh when the companion answers.
  if (radioHalTransportUp() && !sOpInFlight.load()) {
    radioHalRefreshIdentity();
    RadioCompanionMemory mem;
    radioHalQueryMemory(mem);
  }
  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    JsonObject root = doc.to<JsonObject>();
    root["schema"] = 1;
    fillStatus(root, true);
    // A document that lost fields, or one the buffer would cut, is not returned.
    if (doc.overflowed()) return kCommandReplyOutOfMemory;
    if (measureJson(doc) >= 2048) {
      return "Error: Companion status too large for the reply. Run c6status without json.";
    }
    static char* buf = nullptr;
    if (!buf) buf = static_cast<char*>(ps_alloc(2048, AllocPref::PreferPsram, "c6status.json"));
    if (!buf) return kCommandReplyOutOfMemory;
    serializeJson(doc, buf, 2048);
    return buf;
  }
  const uint32_t now = millis();
  const CompanionState state = monitorState();
  const CompanionStats stats = monitorStats();
  const RadioCompanionIdentity& id = radioHalIdentity();
  broadcastOutput("ESP32-C6 radio companion:");
  BROADCAST_PRINTF("  State: %s%s%s", companionStateName(state), radioHalHeld() ? " (held in reset)" : "",
                   sOpInFlight.load() ? " (busy)" : "");
  if (id.versionKnown) {
    BROADCAST_PRINTF("  Hosted firmware: %" PRIu32 ".%" PRIu32 ".%" PRIu32 " (%s %s)", id.major, id.minor, id.patch,
                     id.versionMatches ? "matches" : "differs from", HW1_C6_HOSTED_TAG);
  } else {
    broadcastOutput("  Hosted firmware: unknown (companion never answered)");
  }
  if (id.descKnown) BROADCAST_PRINTF("  Image: %s %s, IDF %s, built %s %s", id.project, id.version, id.idf, id.date, id.time);
  if (id.chipKnown) BROADCAST_PRINTF("  Chip: %s (0x%04" PRIX32 ")", id.chip, id.chipId);
  BROADCAST_PRINTF("  ESP-NOW bridge: %s", radioHalBridgeStateName(id.bridge));
  if (id.infoKnown && id.bleMaxConnections) {
    BROADCAST_PRINTF("  BLE links: %u (companion reports %u, this image is built for %d)", radioHalCompanionBleLinks(),
                     id.bleMaxConnections, HW1_C6_BLE_MAX_CONNECTIONS);
  } else {
    BROADCAST_PRINTF("  BLE links: %u (companion does not report its limit, this image is built for %d)",
                     radioHalCompanionBleLinks(), HW1_C6_BLE_MAX_CONNECTIONS);
  }
  if (id.infoKnown) {
    BROADCAST_PRINTF("  Running slot: ota_%u, image %s, build %s", id.runningSlot,
                     id.imageState == ESP_NOW_HOSTED_IMAGE_PENDING_VERIFY ? "pending confirmation"
                     : id.imageState == ESP_NOW_HOSTED_IMAGE_INVALID         ? "invalid"
                                                                             : "valid",
                     id.build);
    BROADCAST_PRINTF("  Companion uptime: %" PRIu32 " s, CPU %" PRIu32 " MHz, last reset: %s", id.uptimeMs / 1000, id.cpuMhz,
                     radioHalResetReasonLabel(id.resetReason));
    BROADCAST_PRINTF("  Companion heap: %" PRIu32 " free, %" PRIu32 " minimum", id.freeHeap, id.minFreeHeap);
  }
  const RadioCompanionMemory& mem = radioHalLastMemory();
  if (mem.known) {
    BROADCAST_PRINTF("  Memory monitor: %" PRIu32 " internal free (largest %" PRIu32 "), free heap %" PRIu32,
                     mem.internalFree, mem.internalLargest, mem.freeHeap);
  }
  if (gSettings.c6HeartbeatSec > 0) {
    portENTER_CRITICAL(&sLock);
    const uint32_t missed = sMonitor.missedHeartbeats(now);
    portEXIT_CRITICAL(&sLock);
    BROADCAST_PRINTF("  Heartbeat: every %d s, %" PRIu32 " seen, last %lu ms ago, %" PRIu32 " missed",
                     gSettings.c6HeartbeatSec, stats.heartbeatsSeen,
                     stats.heartbeatsSeen ? (unsigned long)(now - stats.lastHeartbeatAt) : 0UL, missed);
  } else {
    broadcastOutput("  Heartbeat: disabled (c6heartbeat <seconds> to enable)");
  }
  BROADCAST_PRINTF("  Companion boots seen: %" PRIu32 " (last reason: %s)", stats.bootCount,
                   radioHalResetReasonLabel(stats.lastResetReason));
  RadioBridgeStats bs;
  radioHalBridgeStats(bs);
  BROADCAST_PRINTF("  Bridge counters: %" PRIu32 " timeouts, %" PRIu32 " transport errors, %" PRIu32
                   " dropped events, %" PRIu32 " BLE HCI packets dropped while the link was down",
                   bs.timeouts, bs.transportErrors, bs.eventsDropped, bs.hciTxDownDrops);
  BROADCAST_PRINTF("  Recovery: %" PRIu32 " outages, %" PRIu32 " starts (%" PRIu32 " failed), %" PRIu32
                   " soft recoveries (%" PRIu32 " failed), %" PRIu32 " reboots requested; last outage: %s",
                   stats.outages, stats.startAttempts, stats.startFailures, stats.softRecoveries,
                   stats.recoveriesFailed, stats.hardRebootsRequested, companionOutageName(stats.lastOutage));
  if (stats.retryPending) BROADCAST_PRINTF("  Next start attempt in %ld ms", (long)(stats.nextRetryAt - now));
  {
    // Kept across restarts (saved after a fault). The line above is this boot only.
    char when[24] = "";
    if (gSettings.c6LastFaultEpochMs > 0) {
      Clock::formatIso8601Local(static_cast<time_t>(gSettings.c6LastFaultEpochMs / 1000), when, sizeof(when));
    }
    const bool any = gSettings.c6OutageCount || gSettings.c6RebootCount;
    BROADCAST_PRINTF("  Lifetime: %" PRIu32 " outages, %" PRIu32 " restarts of this device for the companion; last fault: %s",
                     gSettings.c6OutageCount, gSettings.c6RebootCount,
                     when[0] ? when : any ? "time not recorded (the clock was not set)" : "none");
  }
  BROADCAST_PRINTF("  Auto-recover: %s, auto-hold when idle: %s, reboot escalation: %s",
                   gSettings.c6AutoRecover ? "on" : "off", gSettings.c6AutoHold ? "on" : "off",
                   sHardRebootAllowed ? "armed" : "off until the next restart");
  BROADCAST_PRINTF("  Console mirror: %s", mirrorText());
  char last[sizeof(sLastResult)];
  portENTER_CRITICAL(&sLock);
  memcpy(last, sLastResult, sizeof(last));
  portEXIT_CRITICAL(&sLock);
  BROADCAST_PRINTF("  Last operation: %s", last);
  return "OK";
}

const char* cmd_c6restart(const String&) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (otaSafetyIsPendingVerification()) return "Error: refused while the new firmware is in OTA health probation";
  const CompanionState state = monitorState();
  if (state == CompanionState::Updating) return "Error: a companion update is in progress";
  withMonitor([&](CompanionMonitor& m) {
    m.onManualStartRequested();
    m.onRecoveryStarted(millis());
  });
  logSystemEvent("C6", "manual restart requested");
  if (!submitOp(Op::Recover, recoverProc, nullptr)) {
    withMonitor([&](CompanionMonitor& m) { m.onRecoveryResult(millis(), false); });
    return "Error: another companion operation is running";
  }
  return "Restarting the C6 companion; radio features come back when it answers (watch c6status)";
}

const char* cmd_c6hold(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(argsInput);
  String arg = a.arg(0);
  arg.toLowerCase();
  const bool held = radioHalHeld();
  if (arg.length() == 0) {
    return held ? "C6 is held in reset (c6hold off to release)" : "C6 is running (c6hold on to hold it in reset)";
  }
  const int want = parseBoolArg(arg);
  if (want < 0) return kCommandReplyNotOnOff;
  const bool wantHold = want == 1;
  if (wantHold == held) {
    return wantHold ? "Error: The C6 is already held in reset. Release it with 'c6hold off'."
                    : "Error: The C6 is already running. Hold it in reset with 'c6hold on'.";
  }
  if (monitorState() == CompanionState::Updating) return "Error: a companion update is in progress";
  if (wantHold) {
    if (!submitOp(Op::Hold, holdProc, nullptr)) return "Error: another companion operation is running";
    return "Holding the C6 in reset: Wi-Fi, Bluetooth and ESP-NOW stop (c6hold off restores them)";
  }
  withMonitor([&](CompanionMonitor& m) { m.onManualStartRequested(); });
  if (!submitOp(Op::Release, releaseProc, nullptr)) return "Error: another companion operation is running";
  return "Releasing the C6 and restoring the radio features that were running";
}

const char* cmd_c6update(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(argsInput);
  String path;
  const char* quoted = requireQuotedPath(a, 0, path);
  if (quoted) return quoted;
  if (otaSafetyIsPendingVerification()) return "Error: refused while the new firmware is in OTA health probation";
  // The worker validates the image before opening an explicit legacy update link.
  if (sOpInFlight.load()) return "Error: another companion operation is running";
  if (!VFS::existsGuarded(path, currentAuthContext())) return "Error: file not found or not permitted";
  UpdateJob* job = new (std::nothrow) UpdateJob();
  if (!job) return "Error: out of memory";
  job->path = path;
  job->ctx = currentAuthContext();
  if (!submitOp(Op::Update, updateProc, job)) {
    delete job;
    return "Error: another companion operation is running";
  }
  return "C6 update started: the image is checked, streamed, activated and confirmed; ESP-NOW and Bluetooth "
         "pause until the companion is back (watch c6status)";
}

const char* cmd_c6confirm(const String&) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!radioHalEspNowAvailable()) return "Error: the companion bridge is not answering";
  const esp_err_t err = radioHalBridgeConfirmImage();
  if (err == ESP_ERR_NOT_SUPPORTED) return "Error: the companion firmware does not support image confirmation";
  if (err != ESP_OK) {
    if (!ensureDebugBuffer()) return "Error: confirmation failed";
    snprintf(getDebugBuffer(), 1024, "Error: confirmation failed: %s", esp_err_to_name(err));
    return getDebugBuffer();
  }
  radioHalRefreshIdentity();
  return "Companion image confirmed; it will not roll back";
}

const char* setBoolSetting(const String& argsInput, bool& field, const char* label) {
  CommandArgs a(argsInput);
  String arg = a.arg(0);
  arg.toLowerCase();
  if (arg.length() == 0) {
    if (!ensureDebugBuffer()) return field ? "on" : "off";
    snprintf(getDebugBuffer(), 1024, "%s: %s", label, field ? "on" : "off");
    return getDebugBuffer();
  }
  const int want = parseBoolArg(arg);
  if (want < 0) return kCommandReplyNotOnOff;
  const bool value = want == 1;
  setSetting(field, value);
  applyPolicyFromSettings();
  if (!ensureDebugBuffer()) return "OK";
  snprintf(getDebugBuffer(), 1024, "%s: %s", label, value ? "on" : "off");
  return getDebugBuffer();
}

const char* cmd_c6console(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(argsInput);
  String arg = a.arg(0);
  arg.toLowerCase();
  if (arg.length() == 0) {
    if (!ensureDebugBuffer()) return radioHalConsoleMirrorOn() ? "C6 console mirror: on" : "C6 console mirror: off";
    snprintf(getDebugBuffer(), 1024,
             "C6 console mirror: %s. While on, the companion's errors appear as C6> lines; debugwifidriver or "
             "debugbluetoothcore shows the rest",
             mirrorText());
    return getDebugBuffer();
  }
  const int want = parseBoolArg(arg);
  if (want < 0) return kCommandReplyNotOnOff;
  const bool on = want == 1;
  if (!on) {
    // Off by hand also ends a mirror a fault started; the next fault starts it again.
    portENTER_CRITICAL(&sLock);
    sMirror.onUserOff();
    portEXIT_CRITICAL(&sLock);
  }
  const esp_err_t err = radioHalConsoleMirror(on);
  if (err != ESP_OK) {
    if (!ensureDebugBuffer()) return "Error: console mirror failed";
    snprintf(getDebugBuffer(), 1024, "Error: console mirror failed: %s", esp_err_to_name(err));
    return getDebugBuffer();
  }
  setSetting(gSettings.c6ConsoleMirror, on);  // the boot follows it (radioCompanionBootInit)
  return on ? "C6 console mirror on (saved): it stays on, also after a restart. The companion's errors and crash "
              "reports appear as C6> lines; debugwifidriver or debugbluetoothcore shows the rest"
            : "C6 console mirror off (saved): it runs during boot, starts by itself after a companion fault and "
              "stops once the companion has been healthy for 10 minutes";
}

const char* cmd_c6autorecover(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return setBoolSetting(argsInput, gSettings.c6AutoRecover, "Companion auto-recover");
}

const char* cmd_c6autohold(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return setBoolSetting(argsInput, gSettings.c6AutoHold, "Companion auto-hold when idle");
}

const char* cmd_c6heartbeat(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(argsInput);
  String arg = a.arg(0);
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  if (arg.length() == 0) {
    snprintf(getDebugBuffer(), 1024, "Companion heartbeat: %d s (0 = off)", gSettings.c6HeartbeatSec);
    return getDebugBuffer();
  }
  int seconds = 0;
  if (!parseIntArg(arg, 0, 60, seconds)) return "Usage: c6heartbeat <0..60>";
  setSetting(gSettings.c6HeartbeatSec, seconds);
  applyPolicyFromSettings();
  snprintf(getDebugBuffer(), 1024, "Companion heartbeat: %d s%s", seconds,
           seconds ? "" : " (watchdog off; unresponsive companions are only noticed by a failed request)");
  return getDebugBuffer();
}

}  // namespace

// ---- public API --------------------------------------------------------------
void radioCompanionBootInit() {
  if (sBootInitDone) return;
  bool rebootedForCompanion = false;
  if (gCompanionRebootMarker == kRebootMarker) {
    // The last thing the previous boot did was reboot for this companion. A
    // second one would not help; keep retrying slowly instead.
    gCompanionRebootMarker = 0;
    sHardRebootAllowed = false;
    rebootedForCompanion = true;
    logSystemEvent("C6", "previous boot ended in a reboot for the companion; automatic reboots are off until the next restart");
  }
  radioHalSetEventHandler(onHalEvent);
  applyPolicyFromSettings();
  const bool up = radioHalPrepared() && radioHalTransportUp();
  withMonitor([&](CompanionMonitor& m) { m.onBootResult(millis(), up); });
  sBootInitDone = true;
  // The console mirror runs for the boot (B13): radioHalPrepare starts it
  // before its first attempt, so the C6's own boot messages are seen on
  // every boot. From here the policy decides (serviceFaults): the boot window
  // keeps it until setup() ends; then a saved `c6console on` keeps it, and so
  // does a fault: a boot attempt that failed, a companion that did not come
  // up (the monitor counted it just above), or a previous boot that ended in
  // a reboot for the companion. Otherwise it stops on cmd_exec.
  if (rebootedForCompanion) {
    // The outage that asked for the reboot, and the reboot: that boot ended
    // before either could be saved. Only counted here; the save is queued
    // from the main loop (nothing is written during boot).
    noteLifetimeFault(1, 1);
  }
  if (rebootedForCompanion || radioHalBootRetried()) {
    const uint32_t now = millis();
    portENTER_CRITICAL(&sLock);
    sMirror.onFault(now);
    portEXIT_CRITICAL(&sLock);
  }
  serviceFaults(millis(), /*quiet=*/false);
  if (up) {
    sEverOnline = true;
    reportIdentity();
    setLastResult("boot: companion online");
  } else {
    setLastResult("boot: companion did not answer");
    systemEventPost(SYSEVT_COMPANION_OFFLINE, "boot_failed", "no answer on SDIO");
    logSystemEvent("C6", "companion did not answer at boot; radio features skipped, retrying in the background");
  }
}

void radioCompanionLogBootSummary() {
  const RadioCompanionIdentity& id = radioHalIdentity();
  RadioBridgeStats bs;
  radioHalBridgeStats(bs);
  ESP_LOGI(kTag, "RADIO_STATS backend=hosted state=%s hosted=%" PRIu32 ".%" PRIu32 ".%" PRIu32 " match=%d bridge=%s",
           companionStateName(monitorState()), id.major, id.minor, id.patch, id.versionMatches,
           radioHalBridgeStateName(id.bridge));
  ESP_LOGI(kTag, "BRIDGE_STATS malformed=%" PRIu32 " stale=%" PRIu32 " event_drops=%" PRIu32 " timeouts=%" PRIu32
                 " transport_errors=%" PRIu32,
           bs.malformed, bs.stale, bs.eventsDropped, bs.timeouts, bs.transportErrors);
}

void radioCompanionTick() {
  if (!sBootInitDone || sRestarting.load()) return;
  const uint32_t now = millis();
  RadioHalEventData event;
  while (popEvent(event)) handleEvent(event, now);
  if (sOpInFlight.load()) return;  // a procedure owns the transport right now
#if ENABLE_HTTP_SERVER
  httpRestoreTick(now);
#endif
  CompanionAction action;
  portENTER_CRITICAL(&sLock);
  action = sMonitor.tick(now);
  portEXIT_CRITICAL(&sLock);
  dispatch(action, now);
}

bool radioCompanionOnline() { return monitorState() == CompanionState::Online && radioHalTransportUp(); }

bool radioCompanionBlocksRadio(const char** reason) {
  if (reason) *reason = nullptr;
  if (sRestarting.load()) {
    if (reason) *reason = "the device is restarting";
    return true;
  }
  if (!sBootInitDone) return false;  // before boot init, the HAL state alone decides
  const CompanionState state = monitorState();
  switch (state) {
    case CompanionState::Online:
    case CompanionState::Idle:
      return false;
    case CompanionState::Held:
      if (sOpInFlight.load()) {
        if (reason) *reason = "the C6 companion is busy";
        return true;
      }
      // A feature start is a request to wake the companion: do it now.
      radioHalHold(false);
      withMonitor([&](CompanionMonitor& m) {
        m.onRelease(millis());
        m.onStartAttempt(millis());
      });
      if (radioHalStartTransport() == ESP_OK) {
        withMonitor([&](CompanionMonitor& m) { m.onStartResult(millis(), true); });
        applyPolicyFromSettings();
        reportIdentity();
        return false;
      }
      withMonitor([&](CompanionMonitor& m) { m.onStartResult(millis(), false); });
      if (reason) *reason = "the C6 companion did not answer after release";
      return true;
    case CompanionState::Starting:
      if (reason) *reason = "the C6 companion is starting";
      return true;
    case CompanionState::Recovering:
      if (reason) *reason = "the C6 companion is recovering";
      return true;
    case CompanionState::Updating:
      if (reason) *reason = "the C6 companion is being updated";
      return true;
    case CompanionState::Offline:
    default:
      if (reason) *reason = "the C6 radio companion is offline (c6status; c6restart to retry now)";
      return true;
  }
}

void radioCompanionBeforeLightSleep() {
  withMonitor([&](CompanionMonitor& m) { m.onWatchdogPaused(millis()); });
}

void radioCompanionAfterLightSleep() {
  withMonitor([&](CompanionMonitor& m) { m.onWatchdogResumed(millis()); });
}

void radioCompanionBeforeDeepSleep() {
  // Deep sleep is "off": nothing on the P4 will use the radio until the next
  // boot, which resets the companion anyway. Stop its users so the companion
  // is not left serving a vanished host, then hold it in reset through sleep.
  if (sOpInFlight.load()) return;
  RadioUsers users = snapshotUsers();
  stopUsers(users);
  radioHalStopTransport();
  radioHalPrepareForDeepSleep();
}

void radioCompanionBeforeRestart() {
  // The P4 restarts next (rebootDevice). Unlike deep sleep, the users are not
  // stopped: their owners can block for seconds or refuse (the reboot may be
  // escaping a stuck BLE worker or a dead companion), and a restart must not
  // depend on them. What matters is that the SDMMC host is idle when
  // esp_restart() resets it, so the companion is silenced at the source and
  // nothing here starts it again. Blocks for Hosted's TX flush (about 100 ms,
  // only while the link was up) and a few GPIO writes.
  sRestarting.store(true);
  radioHalSilenceForRestart();
}

void radioCompanionJson(JsonObject out) { fillStatus(out, false); }

const CommandEntry companionCommands[] = {
  { "c6status",      "ESP32-C6 companion status: firmware, bridge, heartbeat, memory, recovery (add 'json').", false, cmd_c6status },
  { "c6restart",     "Restart the C6 companion in place (radio features stop and come back).", true, cmd_c6restart },
  { "c6hold",        "Hold the C6 in reset (radio fully off) or release it: c6hold [on|off].", true, cmd_c6hold,
    "Usage: c6hold [on|off]\n  on  - stop Wi-Fi, Bluetooth and ESP-NOW and hold the companion in reset\n  off - release it and restore what was running", /*requiresSuperAdmin=*/true },
  { "c6update",      "Flash companion firmware from a file over SDIO: c6update \"<path>\".", true, cmd_c6update,
    "Usage: c6update \"/sd/firmware/network_adapter.bin\"\nThe file must be an ESP32-C6 image built by tools/p4/companion (it is checked for the ESP-NOW bridge marker before anything is sent).", true },
  { "c6confirm",     "Confirm the companion's running image so it cannot roll back.", true, cmd_c6confirm, nullptr, /*requiresSuperAdmin=*/true },
  { "c6console",     "Keep the C6's own console mirrored into the P4 log: c6console [on|off] (persists). Off: only during boot and for 10 minutes after a companion fault.", true, cmd_c6console,
    "Usage: c6console [on|off]\n  on  - mirror the companion's console as C6> lines all the time (uses about 6 KB of internal memory)\n  off - mirror it only during boot and after a companion fault, until the companion has been healthy for 10 minutes (the default)" },
  { "c6autorecover", "Auto-recover the companion after an outage: c6autorecover [on|off] (persists).", true, cmd_c6autorecover },
  { "c6autohold",    "Hold the companion in reset while no radio feature runs: c6autohold [on|off] (persists).", true, cmd_c6autohold },
  { "c6heartbeat",   "Companion heartbeat interval in seconds, 0 disables the watchdog: c6heartbeat <0..60> (persists).", true, cmd_c6heartbeat },
};
const size_t companionCommandsCount = sizeof(companionCommands) / sizeof(companionCommands[0]);

static const SettingEntry kCompanionSettingsEntries[] = {
  { "c6AutoRecover",  SETTING_BOOL, &gSettings.c6AutoRecover,  1, 0, nullptr, 0, 1,  "Auto-recover after an outage", nullptr, false, nullptr, "c6autorecover" },
  { "c6AutoHold",     SETTING_BOOL, &gSettings.c6AutoHold,     0, 0, nullptr, 0, 1,  "Hold in reset while idle",      nullptr, false, nullptr, "c6autohold" },
  { "c6HeartbeatSec", SETTING_INT,  &gSettings.c6HeartbeatSec, 5, 0, nullptr, 0, 60, "Heartbeat interval (s, 0=off)", nullptr, false, nullptr, "c6heartbeat" },
  { "c6ConsoleMirror", SETTING_BOOL, &gSettings.c6ConsoleMirror, 0, 0, nullptr, 0, 1, "Keep the C6 console mirrored", nullptr, false, nullptr, "c6console" },
  // Fault history kept across restarts: read-only, no command (c6status shows
  // them). Assigned in noteLifetimeFault, never through setSetting.
  { "c6OutageCount",       SETTING_U32, &gSettings.c6OutageCount,       0, 0, nullptr, 0, 0, "Companion outages (lifetime)",          nullptr, false, nullptr, nullptr, true },
  { "c6RebootCount",       SETTING_U32, &gSettings.c6RebootCount,       0, 0, nullptr, 0, 0, "Restarts for the companion (lifetime)", nullptr, false, nullptr, nullptr, true },
  { "c6LastFaultEpochMs",  SETTING_EPOCH_MS, &gSettings.c6LastFaultEpochMs, 0, 0, nullptr, 0, 0, "Last companion fault (UTC epoch ms)", nullptr, false, nullptr, nullptr, true },
};

extern const SettingsModule companionSettingsModule = {
  "companion",
  "network.companion",
  kCompanionSettingsEntries,
  sizeof(kCompanionSettingsEntries) / sizeof(kCompanionSettingsEntries[0]),
  radioCompanionOnline,
  "ESP32-C6 radio companion"
};

#endif  // HW1_RADIO_COMPANION
