/**
 * WiFi System - WiFi management and command handlers
 * 
 * This file contains WiFi connection management, network scanning,
 * and all WiFi-related command handlers.
 */

#include "WebServer_Handle.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include "System_Events.h"  // systemEventPost — event register producer
#include "System_BuildConfig.h"

#if ENABLE_WIFI

#include "System_WiFi.h"
#include "System_WiFiRehuntPolicy.h"  // when a lost connection is followed by a hunt
#include "System_WiFiServicesPolicy.h"  // whether a later join starts the web server
#include "System_RamFlush.h"  // ramFlushResolve(RF_HTTP) — HTTP autostart as boot resolves it
#include "System_TaskUtils.h"  // xTaskCreateLogged, WIFI_REHUNT_STACK_WORDS
#include "System_ESPNow.h"  // espnowOwnsRadio — radio ownership (stub when ESP-NOW is compiled out)
#include "network/wifi/System_WiFiNetworksInternal.h"
#include "System_Settings.h"      // Unified settings persistence
#include "System_Debug.h"  // For DEBUG_WIFIF and BROADCAST_PRINTF macros
#include "System_Utils.h"  // For RETURN_VALID_IF_VALIDATE_CSTR macro + argWantsJson
#include "System_RadioCompanion.h"  // radio companion gate (P4X-EYE); no-op with an on-chip radio
#include "HAL_Board.h"              // the antenna switch
#include "HAL_Radio.h"              // radioHalTransportUp for the coexistence tag
#include "System_OTASafety.h"  // otaSafetySetupRemainingMs — boot connect budget on a trial image
#include "System_AuthIdentity.h"  // currentCommandContext — which transport asked for a connect
#include "System_Clock.h"  // Clock::syncSource ledger for ntpstatus
#include "System_NTP.h"
#include "System_MemUtil.h"  // PSRAM_JSON_DOC
#include "System_CommandTypes.h"  // CMD_RESULT_MAX — json branch returns the document
#include <atomic>
#include <optional>
#include <ArduinoJson.h>
#include "System_Command.h"
#include "System_Notifications.h"
#include "System_Filesystem.h"  // filesystemReady
#include "System_Mutex.h"       // FsLockGuard — certificate File operations
#include "System_I2C_Manager.h"  // I2CDeviceManager — pause polling around WiFi mode changes
#include "System_PollPause.h"    // pollPause/pollResume — the depth-counted pause, not the i2cpause latch
#include <WiFi.h>
#include <WiFiGeneric.h>
#include <esp_err.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "mbedtls/platform_util.h"  // mbedtls_platform_zeroize — key PEM copy, STA config
#if ENABLE_HTTPS
#include <FS.h>
#include "System_VFS.h"   // VFS::*Guarded + systemAuth (Phase 2 perm refactor)
#include "System_HttpsCertPaths.h"  // HW1_HTTPS_CERT_PATH, HW1_HTTPS_KEY_PATH
#include <time.h>
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/ecp.h"
#endif
#include "System_MemDiag.h"
#include "System_CommandRegistry.h"
#include "System_ESPNow_Sensors.h"
#include "System_Logging.h"
#include "WebServer_Server.h"

// Debug system globals and macros from debug_system.h (gDebugFlags, gDebugOutputQueue, DEBUG_WIFIF, etc.)

// Settings struct and gSettings are now in settings.h

// WebMirror buffer not used in wifi_system - removed to avoid incomplete type issues

// ============================================================================
// Forward Declarations for WiFi Helper Functions
// ============================================================================

// Limits shared by every attempt of one connect request: when the whole request
// must stop, and whether a serial keystroke may cancel it. The budget bounds the
// hunt as a whole; each attempt keeps its own per-attempt window inside it.
struct WifiConnectBounds {
  unsigned long startMs = 0;
  uint32_t budgetMs = 0;
  bool consoleCancels = false;
  bool supersedable = false;  // a BACKGROUND connect: a radio command may stop it

  uint32_t remainingMs() const {
    const unsigned long used = millis() - startMs;
    return used >= budgetMs ? 0 : budgetMs - static_cast<uint32_t>(used);
  }
  bool expired() const { return remainingMs() == 0; }
};

// Once the driver's scan has found no AP with the requested SSID it reports
// WL_NO_SSID_AVAIL. Waiting out the full attempt window then only delays the
// next saved network; this grace lets one more scan cycle finish first.
static constexpr uint32_t kWifiNoSsidGraceMs = 3000;

// Setup work that follows the boot connect (NTP, servers, sensors, radios) has
// to fit inside the probation setup window too. Keep this much of it free.
static constexpr uint32_t kWifiBootSetupReserveMs = 90000;

// Only a connect that owns the console may read it: the boot sequence (the main
// task is inside the connect) or a command typed at the serial console (the main
// loop is blocked waiting for it). Every other origin leaves the console to the
// main loop, so a keystroke there neither cancels the hunt nor goes missing.
static bool wifiConsoleCancelApplies(WifiConnectOrigin origin) {
  if (origin == WifiConnectOrigin::BOOT) return true;
  if (origin == WifiConnectOrigin::BACKGROUND) return false;
  const CommandContext* ctx = static_cast<const CommandContext*>(currentCommandContext());
  return ctx && ctx->origin == ORIGIN_SERIAL;
}

static WifiConnectBounds wifiConnectBounds(uint32_t budgetMs, WifiConnectOrigin origin) {
  WifiConnectBounds bounds;
  bounds.startMs = millis();
  bounds.budgetMs = budgetMs;
  bounds.consoleCancels = wifiConsoleCancelApplies(origin);
  bounds.supersedable = origin == WifiConnectOrigin::BACKGROUND;
  return bounds;
}

// The BACKGROUND connect's lifetime as superseding commands see it. Active
// covers exactly the span in which the hunt may hold the radio; a command sets
// the request and waits for active to clear (wifiSupersedeBackgroundConnect).
static std::atomic<bool> sBackgroundConnectActive{false};
static std::atomic<bool> sBackgroundConnectSuperseded{false};
// The boot connect's own span inside setupWifi (the rehunt's BACKGROUND hunt
// does not set it). A join made in it belongs to boot, which starts the
// network services for it; see wifiReconcileNetworkServicesJob.
static std::atomic<bool> sBackgroundConnectIsBoot{false};

static bool wifiConnectSuperseded(const WifiConnectBounds& bounds) {
  return bounds.supersedable && sBackgroundConnectSuperseded.load(std::memory_order_acquire);
}

// delay() that a superseding command can cut short. Returns false when the
// wait ended because the connect was superseded. Waits outside a BACKGROUND
// connect are plain delays.
static bool wifiConnectWait(unsigned long ms, const WifiConnectBounds& bounds) {
  if (!bounds.supersedable) {
    delay(ms);
    return true;
  }
  while (ms > 0) {
    if (wifiConnectSuperseded(bounds)) return false;
    const unsigned long step = ms < 100 ? ms : 100;
    delay(step);
    ms -= step;
  }
  return !wifiConnectSuperseded(bounds);
}

// Console bytes a connect read while it watched for a cancel key. A connect
// that owns the console (wifiConsoleCancelApplies) is the only reader then: the
// main loop is blocked on the serial command, or at boot has not started. So
// the connect has to read the bytes to find Ctrl-C or Esc, and keeps every
// other byte here; the main loop's CLI drain takes these before Serial, so a
// line typed during the connect still arrives whole and in order. One writer
// (the connect) and one reader (the main loop).
struct WifiConsoleTypeahead {
  static constexpr uint16_t kSize = 128;
  char bytes[kSize];
  std::atomic<uint16_t> head{0};  // next write
  std::atomic<uint16_t> tail{0};  // next read

  bool full() const {
    return (head.load(std::memory_order_relaxed) + 1) % kSize ==
           tail.load(std::memory_order_acquire);
  }
  // Room for n more bytes (one slot always stays empty).
  bool hasRoom(uint16_t n) const {
    const uint16_t used = (head.load(std::memory_order_relaxed) + kSize -
                           tail.load(std::memory_order_acquire)) % kSize;
    return uint16_t(kSize - 1 - used) >= n;
  }
  void push(char c) {
    const uint16_t at = head.load(std::memory_order_relaxed);
    bytes[at] = c;
    head.store((at + 1) % kSize, std::memory_order_release);
  }
  bool pop(char& c) {
    const uint16_t at = tail.load(std::memory_order_relaxed);
    if (at == head.load(std::memory_order_acquire)) return false;
    c = bytes[at];
    tail.store((at + 1) % kSize, std::memory_order_release);
    return true;
  }
};
static WifiConsoleTypeahead sWifiConsoleTypeahead;

bool wifiConsoleTypeaheadPop(char& c) { return sWifiConsoleTypeahead.pop(c); }

// How long an Esc waits for the byte that would make it an escape sequence.
// A terminal sends a key's whole sequence (an arrow is ESC '[' 'A') at once.
static constexpr uint32_t kWifiConsoleEscapeWaitMs = 50;

// True once Ctrl-C (0x03) or Esc (0x1B) has arrived on the console; that key is
// consumed. An Esc followed within kWifiConsoleEscapeWaitMs by '[' or 'O' is an
// escape sequence (an arrow or function key), not a cancel: it goes to the
// typeahead whole, the rest of the sequence as ordinary bytes. A lone Esc
// cancels; a byte other than '[' or 'O' right after it is kept for the CLI.
// Other bytes go to the typeahead. When it is full (an Esc needs room for two)
// the rest stays unread in the UART buffer for the main loop, so nothing is
// dropped (a cancel key behind them is then not seen).
static bool wifiConsoleCancelKeyPressed() {
  while (Serial.available() > 0 && !sWifiConsoleTypeahead.full()) {
    if (Serial.peek() == 0x1B) {
      if (!sWifiConsoleTypeahead.hasRoom(2)) break;
      (void)Serial.read();
      const unsigned long escAtMs = millis();
      while (Serial.available() <= 0 && millis() - escAtMs < kWifiConsoleEscapeWaitMs) delay(1);
      const int next = Serial.available() > 0 ? Serial.read() : -1;
      if (next == '[' || next == 'O') {
        sWifiConsoleTypeahead.push(static_cast<char>(0x1B));
        sWifiConsoleTypeahead.push(static_cast<char>(next));
        continue;
      }
      if (next >= 0 && next != 0x03 && next != 0x1B) {
        sWifiConsoleTypeahead.push(static_cast<char>(next));
      }
      return true;
    }
    const int c = Serial.read();
    if (c < 0) break;
    if (c == 0x03) return true;
    sWifiConsoleTypeahead.push(static_cast<char>(c));
  }
  return false;
}

// Helper functions defined later in this file
static const char* wifiStatusToString(wl_status_t status);
static void wifiEnsureIdle(unsigned long waitMs);
static bool connectWifiTarget(const WifiConnectionTarget& network, unsigned long timeoutMs, bool showPriority);
static bool connectWifiTargetWithin(const WifiConnectionTarget& network, unsigned long timeoutMs,
                                    bool showPriority, const WifiConnectBounds& bounds);
bool connectWifiIndex(int index0based, unsigned long timeoutMs, bool showPriority = false);
static bool connectWifiId(uint32_t id, unsigned long timeoutMs, bool showPriority,
                          const WifiConnectBounds& bounds);
bool connectWifiSsid(const String& ssid, unsigned long timeoutMs);

// Global flags
volatile bool gWifiUserCancelled = false;
bool gSkipNtpInWifiConnect = false;

// WiFi initialization state (lazy initialization like sensor tasks)
static std::atomic<bool> sWifiInitialized{false};

// Coexistence mirror (wifiCoexTag): STA/AP/association bits kept by an
// Arduino Wi-Fi event handler, plus flags and counters this module sets around
// its one scan call and its connect attempts. Atomics only, so any task may
// read them.
#if ENABLE_BLE_COEX_RECORDS
namespace {
constexpr uint8_t kCoexStaUp = 1, kCoexApUp = 2, kCoexAssoc = 4, kCoexIp = 8;
std::atomic<uint8_t> sCoexMirror{0}, sCoexLastReason{0}, sCoexConnectDepth{0};
std::atomic<uint32_t> sCoexLastDiscMs{0};
std::atomic<uint16_t> sCoexScans{0}, sCoexConnects{0}, sCoexDisconnects{0};
std::atomic<bool> sCoexScanOnAir{false}, sCoexInstalled{false};
struct CoexScanOnAir {
  CoexScanOnAir() {
    sCoexScans.fetch_add(1, std::memory_order_relaxed);
    sCoexScanOnAir.store(true, std::memory_order_release);
  }
  ~CoexScanOnAir() { sCoexScanOnAir.store(false, std::memory_order_release); }
};
struct CoexConnectScope {
  CoexConnectScope() {
    sCoexConnects.fetch_add(1, std::memory_order_relaxed);
    sCoexConnectDepth.fetch_add(1);
  }
  ~CoexConnectScope() { sCoexConnectDepth.fetch_sub(1); }
};
}  // namespace
#else
namespace {
// Records compiled out: the scan and connect sites keep their scopes. The
// connect scope still counts attempts in flight, which wifiRehuntPoll reads,
// and the scan scope still marks a scan on air for the ESP-NOW channel follow
// (wifiStaBusyForChannelHunt).
std::atomic<uint8_t> sCoexConnectDepth{0};
std::atomic<bool> sCoexScanOnAir{false};
struct CoexScanOnAir {
  CoexScanOnAir() { sCoexScanOnAir.store(true, std::memory_order_release); }
  ~CoexScanOnAir() { sCoexScanOnAir.store(false, std::memory_order_release); }
};
struct CoexConnectScope {
  CoexConnectScope() { sCoexConnectDepth.fetch_add(1); }
  ~CoexConnectScope() { sCoexConnectDepth.fetch_sub(1); }
};
}  // namespace
#endif

// Last STA disconnect (millis() | 1, 0 = none), stamped in every Wi-Fi build by
// wifiEventLogger: the driver's auto-reconnect retries for a while after it.
static std::atomic<uint32_t> sStaLastDiscMs{0};

namespace {

// One static recursive lock coordinates explicit scans with driver/mode
// mutations. The metadata mux makes waiter preference deterministic: once a
// writer announces itself, a later scan cannot continually jump ahead of it.
static portMUX_TYPE sWifiCoordinatorMux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t sWifiCoordinatorMutexStorage;
static SemaphoreHandle_t sWifiCoordinatorMutex = nullptr;
static uint32_t sWifiMutationWaiters = 0;
static TaskHandle_t sWifiMutationOwner = nullptr;
static uint16_t sWifiMutationDepth = 0;
static bool sWifiScanActive = false;
static TaskHandle_t sWifiScanOwner = nullptr;

static SemaphoreHandle_t wifiCoordinatorMutex() {
  SemaphoreHandle_t mutex = nullptr;
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  if (!sWifiCoordinatorMutex) {
    sWifiCoordinatorMutex =
        xSemaphoreCreateRecursiveMutexStatic(&sWifiCoordinatorMutexStorage);
  }
  mutex = sWifiCoordinatorMutex;
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  return mutex;
}

static TickType_t wifiCoordinatorTicks(uint32_t timeoutMs) {
  if (timeoutMs == 0) return 0;
  TickType_t ticks = pdMS_TO_TICKS(timeoutMs);
  return ticks == 0 ? 1 : ticks;
}

static WifiScanStatus wifiScanStatusForDriverError(esp_err_t err) {
  switch (err) {
    case ESP_ERR_WIFI_STATE:
      return WifiScanStatus::BUSY;
    case ESP_ERR_WIFI_NOT_INIT:
    case ESP_ERR_WIFI_NOT_STARTED:
    case ESP_ERR_WIFI_MODE:
      return WifiScanStatus::RADIO_UNAVAILABLE;
    default:
      return WifiScanStatus::DRIVER_ERROR;
  }
}

static void wifiScanCoordinatorRelease() {
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  sWifiScanActive = false;
  sWifiScanOwner = nullptr;
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  xSemaphoreGiveRecursive(sWifiCoordinatorMutex);
}

}  // namespace

WifiRadioMutationGuard::WifiRadioMutationGuard(uint32_t timeoutMs) {
  SemaphoreHandle_t mutex = wifiCoordinatorMutex();
  if (!mutex) return;

  const TaskHandle_t self = xTaskGetCurrentTaskHandle();
  bool recursiveFromScan = false;
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  recursiveFromScan = sWifiScanActive && sWifiScanOwner == self;
  if (!recursiveFromScan) ++sWifiMutationWaiters;
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  if (recursiveFromScan) return;

  const bool locked =
      xSemaphoreTakeRecursive(mutex, wifiCoordinatorTicks(timeoutMs)) == pdTRUE;

  portENTER_CRITICAL(&sWifiCoordinatorMux);
  if (sWifiMutationWaiters > 0) --sWifiMutationWaiters;
  if (locked) {
    if (sWifiMutationDepth == 0) sWifiMutationOwner = self;
    ++sWifiMutationDepth;
  }
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  acquired_ = locked;
}

WifiRadioMutationGuard::~WifiRadioMutationGuard() {
  release();
}

void WifiRadioMutationGuard::release() {
  if (!acquired_) return;
  acquired_ = false;
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  if (sWifiMutationDepth > 0) {
    --sWifiMutationDepth;
    if (sWifiMutationDepth == 0) sWifiMutationOwner = nullptr;
  }
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  xSemaphoreGiveRecursive(sWifiCoordinatorMutex);
}

const char* wifiScanStatusText(WifiScanStatus status) {
  switch (status) {
    case WifiScanStatus::OK: return "ok";
    case WifiScanStatus::BUSY: return "busy";
    case WifiScanStatus::RADIO_UNAVAILABLE: return "radio unavailable";
    case WifiScanStatus::DRIVER_ERROR: return "driver error";
    case WifiScanStatus::INVALID_ARGUMENT: return "invalid argument";
  }
  return "unknown";
}

WifiScanResult wifiScanForEach(bool includeHidden, WifiScanVisitor visitor,
                               void* context, uint32_t acquireTimeoutMs) {
  WifiScanResult result{WifiScanStatus::INVALID_ARGUMENT, 0, 0,
                        ESP_ERR_INVALID_ARG};
  if (!visitor) return result;

  SemaphoreHandle_t mutex = wifiCoordinatorMutex();
  if (!mutex) {
    result.status = WifiScanStatus::DRIVER_ERROR;
    result.driverError = ESP_ERR_NO_MEM;
    return result;
  }

  const TaskHandle_t self = xTaskGetCurrentTaskHandle();
  bool reject = false;
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  reject = (sWifiScanActive && sWifiScanOwner == self) ||
           (sWifiMutationDepth > 0 && sWifiMutationOwner == self) ||
           sWifiMutationWaiters > 0;
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  if (reject ||
      xSemaphoreTakeRecursive(mutex,
                              wifiCoordinatorTicks(acquireTimeoutMs)) != pdTRUE) {
    result.status = WifiScanStatus::BUSY;
    result.driverError = ESP_ERR_WIFI_STATE;
    return result;
  }

  // Re-check after acquiring: a mutation may have announced itself while this
  // scan was blocked behind a prior holder. Yield to it instead of leapfrogging.
  portENTER_CRITICAL(&sWifiCoordinatorMux);
  reject = sWifiMutationWaiters > 0 || sWifiMutationDepth > 0 ||
           sWifiScanActive;
  if (!reject) {
    sWifiScanActive = true;
    sWifiScanOwner = self;
  }
  portEXIT_CRITICAL(&sWifiCoordinatorMux);
  if (reject) {
    xSemaphoreGiveRecursive(mutex);
    result.status = WifiScanStatus::BUSY;
    result.driverError = ESP_ERR_WIFI_STATE;
    return result;
  }

  // A scan started through Arduino owns different global status/result state.
  // Do not touch its bit or buffer; fail closed until that foreign scan ends.
  if (WiFiGenericClass::getStatusBits() & WIFI_SCANNING_BIT) {
    wifiScanCoordinatorRelease();
    result.status = WifiScanStatus::BUSY;
    result.driverError = ESP_ERR_WIFI_STATE;
    return result;
  }

  bool scanAttempted = false;
  bool scanOwnsApList = false;
  if (!WiFi.enableSTA(true)) {
    result.status = WifiScanStatus::RADIO_UNAVAILABLE;
    result.driverError = ESP_ERR_WIFI_NOT_STARTED;
  } else {
    wifi_scan_config_t config = {};
    config.channel = 0;
    config.show_hidden = includeHidden;
    config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    config.scan_time.active.min = 100;
    config.scan_time.active.max = 300;

    scanAttempted = true;
    esp_err_t err;
    {
      CoexScanOnAir coexScan;  // the blocking scan is the only one on air
      err = esp_wifi_scan_start(&config, /*block=*/true);
    }
    if (err == ESP_ERR_WIFI_TIMEOUT) {
      // A timed-out blocking call may leave the driver scan alive and its AP
      // list allocated. Stop it before clearing and releasing the coordinator.
      const esp_err_t stopErr = esp_wifi_scan_stop();
      if (stopErr != ESP_OK) {
        DEBUG_WIFIF("[WiFi scan] timeout cleanup stop returned %s (%ld)",
                    esp_err_to_name(stopErr), (long)stopErr);
      }
      scanOwnsApList = true;
      result.status = WifiScanStatus::DRIVER_ERROR;
      result.driverError = err;
    } else if (err != ESP_OK) {
      result.status = wifiScanStatusForDriverError(err);
      result.driverError = err;
    } else {
      scanOwnsApList = true;
      uint16_t count = 0;
      err = esp_wifi_scan_get_ap_num(&count);
      if (err != ESP_OK) {
        result.status = wifiScanStatusForDriverError(err);
        result.driverError = err;
      } else {
        result.status = WifiScanStatus::OK;
        result.driverError = ESP_OK;
        result.found = count;
        for (uint16_t i = 0; i < count; ++i) {
          wifi_ap_record_t ap = {};
          err = esp_wifi_scan_get_ap_record(&ap);
          if (err != ESP_OK) {
            result.status = wifiScanStatusForDriverError(err);
            result.driverError = err;
            break;
          }

          WifiScanRecord record = {};
          memcpy(record.ssid, ap.ssid, sizeof(record.ssid));
          record.ssid[sizeof(record.ssid) - 1] = '\0';
          memcpy(record.bssid, ap.bssid, sizeof(record.bssid));
          record.rssi = ap.rssi;
          record.channel = ap.primary;
          record.authMode = static_cast<uint8_t>(ap.authmode);

          ++result.delivered;
          if (!visitor(record, i, count, context)) break;
        }
        // get_ap_record() releases each record as it is consumed. A complete
        // walk (including a zero-result scan) leaves no driver list to clear;
        // an early visitor stop or read error leaves cleanup ownership here.
        if (result.delivered == count) scanOwnsApList = false;
      }
    }
  }

  if (scanOwnsApList) {
    const esp_err_t clearErr = esp_wifi_clear_ap_list();
    if (clearErr != ESP_OK) {
      DEBUG_WIFIF("[WiFi scan] AP-list cleanup returned %s (%ld)",
                  esp_err_to_name(clearErr), (long)clearErr);
      // Never report a successful bounded-lifetime scan if its driver-owned
      // tail could not be released. Radio teardown errors typically mean the
      // driver already freed it, but callers still receive an honest failure.
      result.status = WifiScanStatus::DRIVER_ERROR;
      result.driverError = clearErr;
    }
  }

  wifiScanCoordinatorRelease();
  if (scanAttempted) espnowNoteWifiChannelMayHaveChanged();
  return result;
}

// ============================================================================
// WiFi Command Handlers
// ============================================================================

// Serializes a json reply into the debug buffer. serializeJson writes no NUL
// when the output fills the buffer, so a document that does not fit becomes
// `tooLarge`, never a cut or unterminated reply. A document that could not
// allocate (overflowed) is out of memory, not too large.
static const char* wifiJsonReply(const JsonDocument& doc, const char* tooLarge) {
  if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
  if (doc.overflowed()) return kCommandReplyOutOfMemory;
  const size_t n = serializeJson(doc, getDebugBuffer(), GLOBAL_DEBUG_BUFFER_SIZE);
  if (n == 0 || n >= GLOBAL_DEBUG_BUFFER_SIZE) return tooLarge;
  return getDebugBuffer();
}

const char* cmd_wifiinfo(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // The saved list is copied only where it is shown (not connected). A failed
  // copy (heap pressure) degrades that one field; the status itself stays.
  // JSON: returned to the caller only. The text path below still uses
  // broadcastOutput exactly as before, so plain `wifistatus` is unchanged.
  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    bool conn = WiFi.isConnected();
    doc["connected"] = conn;
    if (conn) {
      doc["ssid"] = WiFi.SSID();
      doc["ip"]   = WiFi.localIP().toString();
      doc["rssi"] = WiFi.RSSI();
    } else {
      // Top-priority saved network (array is priority-sorted). The old
      // gSettings.wifiSsid here was a dead legacy field frozen at "" — it
      // showed a blank even with networks saved. The key is omitted (as when
      // connected) if the saved list cannot be copied.
      WifiNetworkSnapshot saved;
      if (wifiNetworkSnapshot(saved)) {
        doc["savedSsid"] = (saved.count > 0) ? saved.entries[0].ssid : String("");
      }
    }
    doc["radioOn"] = wifiRadioOn();  // RADIO axis (power) — separate from `connected` (association)
    doc["radioHeldForEspnow"] = (wifiRadioState() == WIFI_RADIO_UP_FOR_ESPNOW);
    doc["mac"] = WiFi.macAddress();
    return wifiJsonReply(doc, "Error: Status does not fit in one reply. Retry wifistatus json.");
  }

  // Two separate axes, always shown: RADIO power, then WiFi connection.
  broadcastOutput(wifiRadioOn() ? "Radio: ON" : "Radio: OFF");

  if (WiFi.isConnected()) {
    broadcastOutput("WiFi Status:");
    snprintf(getDebugBuffer(), 1024, "  SSID: %s", WiFi.SSID().c_str());
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "  IP: %s", WiFi.localIP().toString().c_str());
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "  RSSI: %d dBm", WiFi.RSSI());
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "  MAC: %s", WiFi.macAddress().c_str());
    broadcastOutput(getDebugBuffer());
  } else {
    broadcastOutput(wifiRadioState() == WIFI_RADIO_UP_FOR_ESPNOW
                      ? "WiFi: Not connected (radio up, held for ESP-NOW)"
                      : "WiFi: Not connected");
    WifiNetworkSnapshot saved;
    const bool listed = wifiNetworkSnapshot(saved);
    snprintf(getDebugBuffer(), 1024, "  Saved SSID: %s",
             !listed ? "(unavailable)" : (saved.count > 0) ? saved.entries[0].ssid.c_str() : "(none)");
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "  MAC: %s", WiFi.macAddress().c_str());
    broadcastOutput(getDebugBuffer());
  }

  return "[WiFi] Status displayed";
}

const char* cmd_wifilist(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  WifiNetworkSnapshot saved;
  if (!wifiNetworkSnapshot(saved)) return "Error: saved WiFi networks unavailable";

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    JsonArray arr = doc["networks"].to<JsonArray>();
    for (int i = 0; i < saved.count; ++i) {
      JsonObject o = arr.add<JsonObject>();
      o["index"]    = i + 1;
      o["priority"] = saved.entries[i].priority;
      o["ssid"]     = saved.entries[i].ssid;
      o["hidden"]   = saved.entries[i].hidden;
      o["primary"]  = (i == 0);
    }
    doc["count"] = saved.count;
    doc["hint"] = "current connection: 'wifistatus'; connect: 'openwifi'";
    return wifiJsonReply(doc, "Error: Network list does not fit in one reply. "
                              "Remove a saved network with wifirm.");
  }

  // Networks already loaded from settings.json by readSettingsJson()
  if (saved.count == 0) {
    broadcastOutput("No saved networks.");
    return "[WiFi] Network list displayed";
  }

  broadcastOutput("Saved Networks (priority asc, numbered)");
  broadcastOutput("Use 'openwifi --index <N>' to connect to a specific entry.");

  for (int i = 0; i < saved.count; ++i) {
    if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

    // Build the line in gDebugBuffer
    char* buf = getDebugBuffer();
    int len = snprintf(buf, 1024, "  %d. [%d] '%s'",
                       i + 1, saved.entries[i].priority, saved.entries[i].ssid.c_str());

    if (saved.entries[i].hidden && len < 1020) {
      len += snprintf(buf + len, 1024 - len, " (hidden)");
    }

    if (i == 0 && len < 1010) {
      len += snprintf(buf + len, 1024 - len, "  <- primary");
    }

    broadcastOutput(buf);
  }

  emitListingTrailer("saved WiFi networks", "current connection: 'wifistatus'; connect: 'openwifi'");
  return "[WiFi] Network list displayed";
}

const char* cmd_wifiadd(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // Saved-network validation and storage belong to System_WiFiNetworks.
  
  // wifiadd <ssid> <pass> [priority] [hidden0|1]
  CommandArgs a(originalCmd);
  if (!a.hasMinArgs(2) || a.count() > 4) {
    return "Error: invalid arguments — Usage: wifiadd <ssid> <pass> [priority] [hidden0|1]";
  }
  String ssid = a.arg(0);
  const String& pass = a.arg(1);  // no copy: `a` wipes the line when it goes
  int pri = 0;  // 0: not given
  if (a.has(2)) {
    if (!parseIntArg(a.arg(2), pri)) return kCommandReplyNotANumber;
    if (pri < 1) return "Error: Priority must be 1 or higher. Give 1 for the first network to try.";
  }
  bool hid = ssid.length() == 0;
  if (a.has(3)) {
    const int hidden = parseBoolArg(a.arg(3));
    if (hidden < 0) return kCommandReplyNotOnOff;
    hid = (hidden == 1);
  }
  // Networks already in memory from settings.json. upsert fails for several
  // distinct reasons — distinguish them, or a full list shows the blank-SSID text
  // (the real "list full" line only went to broadcastOutput, which G2/web
  // callers reading the return value never see).
  WifiUpsertOutcome outcome;
  if (!upsertWifiNetwork(ssid, pass, pri, hid, a.has(3), &outcome)) {
    if (ssid.length() == 0) return "Error: cannot add a WiFi network with a blank SSID";
    // Mirror upsertWifiNetwork's length guards. Without these the caller would
    // fall through to the list-full text and report the wrong reason.
    if (ssid.length() > 32) {
      snprintf(getDebugBuffer(), 1024,
               "Error: WiFi name is %u characters — the 802.11 maximum is 32",
               (unsigned)ssid.length());
      return getDebugBuffer();
    }
    if (pass.length() > 64) {
      snprintf(getDebugBuffer(), 1024,
               "Error: WiFi password is %u characters — the maximum is 64",
               (unsigned)pass.length());
      return getDebugBuffer();
    }
    if (ssid.indexOf('"') >= 0 || pass.indexOf('"') >= 0) {
      return "Error: WiFi name and password cannot contain a double-quote (\")";
    }
    if (wifiNetworkFieldProblem(ssid.c_str()) != WifiFieldProblem::None ||
        wifiNetworkFieldProblem(pass.c_str()) != WifiFieldProblem::None) {
      return "Error: WiFi name and password cannot contain control characters";
    }
    snprintf(getDebugBuffer(), 1024,
             "Error: saved-network list is full (%d) — remove one with wifirm first", MAX_WIFI_NETWORKS);
    return getDebugBuffer();
  }
  sortWifiByPriority();
  if (!saveWifiNetworks()) {
    snprintf(getDebugBuffer(), 1024,
             "Error: '%s' added in memory but saving settings.json FAILED — it will be lost on reboot",
             ssid.c_str());
    return getDebugBuffer();
  }
  systemEventPost(SYSEVT_WIFI_NET_ADDED, ssid.c_str());
  snprintf(getDebugBuffer(), 1024, "Saved network '%s' with priority %d%s%s",
           ssid.c_str(), outcome.priority, outcome.hidden ? " (hidden)" : "",
           outcome.keptPassword ? " (stored password kept; to replace it run wifirm, then wifiadd)" : "");
  return getDebugBuffer();
}

// IDs come from a displayed snapshot and are valid only for this boot.
static uint32_t parseSavedNetworkId(const String& text) {
  if (text.length() == 0) return 0;
  uint32_t value = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const char digit = text[i];
    if (digit < '0' || digit > '9' || value > (UINT32_MAX - (digit - '0')) / 10) return 0;
    value = value * 10 + (digit - '0');
  }
  return value;
}

static const char* finishWifiRemoval(bool ok, const String& ssid) {
  if (ok) {
    if (!saveWifiNetworks()) {
      // RAM is already mutated; without the file write the network resurrects
      // on reboot — say so instead of lying with an OK.
      snprintf(getDebugBuffer(), 1024,
               "Error: removed '%s' from memory but saving settings.json FAILED — it will return after a reboot",
               ssid.c_str());
      return getDebugBuffer();
    }
    systemEventPost(SYSEVT_WIFI_NET_REMOVED, ssid.c_str());
    snprintf(getDebugBuffer(), 1024, "Removed network '%s'", ssid.c_str());
    return getDebugBuffer();
  } else {
    snprintf(getDebugBuffer(), 1024, "Error: Network not found: '%s'", ssid.c_str());
    return getDebugBuffer();
  }
}

const char* cmd_wifirm(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String ssid = originalCmd;
  ssid.trim();
  // Preserve both quoted names and the raw remainder for names with spaces.
  if (ssid.length() >= 2 && ssid.startsWith("\"") && ssid.endsWith("\"")) {
    ssid = ssid.substring(1, ssid.length() - 1);
  }
  if (ssid.length() == 0) return "Error: invalid arguments — Usage: wifirm <ssid>";
  return finishWifiRemoval(removeWifiNetwork(ssid), ssid);
}

// Separate command preserves wifirm's raw-SSID syntax, including flag-like names.
static const char* cmd_wifirmid(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String argument = originalCmd;
  argument.trim();
  const uint32_t id = parseSavedNetworkId(argument);
  if (!id) return "Error: invalid arguments — Usage: wifirmid <saved-id>";
  String ssid;
  if (!removeWifiNetworkById(id, &ssid)) return "Error: selected WiFi network no longer exists; refresh the list";
  return finishWifiRemoval(true, ssid);
}

const char* cmd_wifipromote(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // The saved-network owner applies the priority change under its list lock.
  
  // wifipromote <ssid> [newPriority]
  CommandArgs a(originalCmd);
  if (!a.hasMinArgs(1) || a.count() > 2) {
    return "Error: invalid arguments — Usage: wifipromote <ssid> [newPriority]";
  }
  String ssid = a.arg(0);
  int newPri = 1;
  if (a.has(1)) {
    if (!parseIntArg(a.arg(1), newPri)) return kCommandReplyNotANumber;
    if (newPri < 1) return "Error: Priority must be 1 or higher. Give 1 to make the network primary.";
  }
  // Networks already in memory from settings.json
  if (!setWifiNetworkPriority(ssid, newPri)) {
    snprintf(getDebugBuffer(), 1024, "Error: Network not found: '%s'", ssid.c_str());
    return getDebugBuffer();
  }
  sortWifiByPriority();
  if (!saveWifiNetworks()) {
    snprintf(getDebugBuffer(), 1024,
             "Error: priority updated in memory but saving settings.json FAILED — it will revert on reboot");
    return getDebugBuffer();
  }
  snprintf(getDebugBuffer(), 1024, "Priority updated for '%s' -> %d", ssid.c_str(), newPri);
  return getDebugBuffer();
}

// Core WiFi connection logic - shared by command and boot sequence
// Returns true if connected, false otherwise. The whole hunt stops at budgetMs
// even when saved networks remain untried; origin decides console cancellation.
bool connectToBestWifiNetwork(uint32_t budgetMs, WifiConnectOrigin origin) {
  const WifiConnectBounds bounds = wifiConnectBounds(budgetMs, origin);
  // Defensively re-arm the STA interface. If a caller previously did
  // WiFi.disconnect(true) / WIFI_OFF, WiFi.status() would report WL_STOPPED for
  // the whole timeout. When ESP-NOW owns the radio (running, or a close still
  // pending) it is already up in WIFI_AP_STA — keep that (WIFI_STA would drop
  // the hidden AP that parks the ESP-NOW channel); otherwise ensure STA. Do this
  // even with no saved networks: an explicit openwifi still means "enable WiFi"
  // and must leave Scan usable.
  {
    WifiRadioMutationGuard radioGuard;
    if (!radioGuard.acquired()) {
      WARN_WIFIF("[WiFi] radio busy; cannot re-arm STA for connection");
      return false;
    }
    if (!WiFi.mode(espnowOwnsRadio() ? WIFI_AP_STA : WIFI_STA)) {
      ERROR_WIFIF("[WiFi] failed to re-arm STA mode for connection");
      return false;
    }
  }

  sortWifiByPriority();
  WifiNetworkSnapshot saved;
  // A failed copy is transient heap pressure, not "no networks": retry once.
  if (!wifiNetworkSnapshot(saved)) {
    delay(50);
    if (!wifiNetworkSnapshot(saved)) {
      WARN_WIFIF("[WiFi] Saved-network list could not be copied; connect skipped");
      return false;
    }
  }
  if (saved.count == 0) return false;
  gWifiUserCancelled = false;
  bool connected = false;

  // A BACKGROUND hunt runs beside screens that can start a scan. It keeps the
  // radio across the pause between saved networks, so a scan cannot slip in
  // there and make the next attempt give up as busy. The coordinator is
  // recursive; each attempt takes it again inside this hold.
  std::optional<WifiRadioMutationGuard> huntGuard;
  if (bounds.supersedable) huntGuard.emplace();

  for (int i = 0; i < saved.count && !connected; ++i) {
    if (wifiConnectSuperseded(bounds)) break;
    // Brief pause between trying different saved networks. A network whose
    // attempt could not even start inside the budget is reported, not tried.
    const uint32_t pauseMs = i > 0 ? 2000 : 0;
    if (bounds.remainingMs() <= pauseMs) {
      BROADCAST_PRINTF("WiFi connect budget (%lu s) used up; %d saved network(s) not tried",
                       (unsigned long)(bounds.budgetMs / 1000), saved.count - i);
      break;
    }
    if (pauseMs && !wifiConnectWait(pauseMs, bounds)) break;
    // 25 s, not 12 s. The driver's own 4-way-handshake timeout is 10 s and it
    // retries internally; a 12 s budget (12.5 s from esp_wifi_connect() — the
    // 500 ms settle is spent before the deadline clock starts) fits exactly ONE
    // handshake cycle and then kills the driver's second attempt mid-flight.
    // MEASURED 2026-08-18: 204 at 10.0 s, driver re-attempted at 10.1 s, and
    // this timeout disconnected it 2.4 s later — logged as "run -> init (0x0)",
    // reason 0 meaning WE dropped it, not the AP. A fresh attempt then joined
    // in 40 ms. 25 s gives the driver room for two full cycles.
    connected = connectWifiId(saved.entries[i].id, 35000, true, bounds);

    if (gWifiUserCancelled) {
      WifiRadioMutationGuard radioGuard;
      if (radioGuard.acquired()) {
        esp_wifi_disconnect();
        WiFi.disconnect();
      } else {
        WARN_WIFIF("[WiFi] cancellation cleanup deferred: radio busy");
      }
      delay(100);
      // The attempt has already said "cancelled by user"; the caller's reply
      // says it again for the command.
      return false;
    }
    if (!connected && wifiConnectSuperseded(bounds)) break;
  }
  huntGuard.reset();

  if (!connected && wifiConnectSuperseded(bounds)) {
    // The superseding command is waiting for the radio; leave it unassociated
    // and let that command decide what happens next.
    WifiRadioMutationGuard radioGuard;
    if (radioGuard.acquired()) esp_wifi_disconnect();
    broadcastOutput("WiFi background connect stopped by a WiFi command");
    return false;
  }

  // A BACKGROUND connect belongs to the boot sequence, which syncs the clock
  // itself once the hunt has finished.
  if (connected && !gSkipNtpInWifiConnect && origin != WifiConnectOrigin::BACKGROUND) {
    syncNtpAndResolve();
  }

  return connected;
}

// Runtime-only radio-power (airplane mode) state. NEVER persisted; reset every
// boot. sRadioForcedOff is true ONLY while a `radiopower off` power-down is in
// effect — it is cleared the instant the radio is brought back up by ANY path
// (radiopower on, openwifi below) so a later `radiopower on` can never replay a
// snapshot that predates an unrelated radio-down (closewifi/closeespnow).
static bool sRadioForcedOff  = false;
static bool sRadioPrevEspNow = false;  // ESP-NOW was up when we powered off
static bool sRadioPrevWifi   = false;  // WiFi was active (connected OR auto-reconnecting) when we powered off
static bool sRadioPrevStaIdle = false; // STA was powered but intentionally unassociated
// A failed bounded ESP-NOW close leaves a retryable live lifecycle even though
// its public initialized flag is already false. Preserve the original restore
// snapshot until radiopower off either completes or is explicitly superseded.
static bool sRadioPowerOffPending = false;

static void clearRadioRestoreSnapshot() {
  sRadioForcedOff = false;
  sRadioPowerOffPending = false;
  sRadioPrevEspNow = false;
  sRadioPrevWifi = false;
  sRadioPrevStaIdle = false;
}

bool wifiRadioForcedOff() { return sRadioForcedOff; }

#if ENABLE_BLE_COEX_RECORDS
// Runs on Arduino's arduino_events task, whose stack is small: atomics only.
static void wifiCoexEvent(arduino_event_id_t event, arduino_event_info_t info) {
  uint8_t set = 0, clear = 0;
  switch (event) {
    // A fresh start can't be associated: this also clears bits left by a
    // companion that restarted without a STA_STOP.
    case ARDUINO_EVENT_WIFI_STA_START: set = kCoexStaUp; clear = kCoexAssoc | kCoexIp; break;
    case ARDUINO_EVENT_WIFI_STA_STOP: clear = kCoexStaUp | kCoexAssoc | kCoexIp; break;
    case ARDUINO_EVENT_WIFI_AP_START: set = kCoexApUp; break;
    case ARDUINO_EVENT_WIFI_AP_STOP: clear = kCoexApUp; break;
    case ARDUINO_EVENT_WIFI_STA_CONNECTED: set = kCoexAssoc; break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      clear = kCoexAssoc | kCoexIp;
      sCoexLastReason.store(uint8_t(info.wifi_sta_disconnected.reason));
      sCoexLastDiscMs.store(millis() | 1u, std::memory_order_release);
      sCoexDisconnects.fetch_add(1, std::memory_order_relaxed);
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP: set = kCoexIp; break;
    case ARDUINO_EVENT_WIFI_STA_LOST_IP: clear = kCoexIp; break;
    // Arduino can drop an AP_STOP whose handler it unregistered while the
    // event was queued (a mode change); its WIFI_OFF arrives in order.
    case ARDUINO_EVENT_WIFI_OFF: clear = kCoexStaUp | kCoexApUp | kCoexAssoc | kCoexIp; break;
    default: return;
  }
  if (clear) sCoexMirror.fetch_and(uint8_t(~clear));
  if (set) sCoexMirror.fetch_or(set);
}

// Arduino's event list, not the default event loop: registering creates no
// loop or task on a boot that never starts Wi-Fi, and every radio start
// (Wi-Fi or ESP-NOW) goes through Arduino, which delivers STA/AP_START here.
bool wifiCoexMirrorInstall() {
  if (sCoexInstalled.exchange(true, std::memory_order_acq_rel)) return true;
  if (WiFi.onEvent(wifiCoexEvent)) return true;
  sCoexInstalled.store(false, std::memory_order_release);
  return false;
}

WifiCoexTag wifiCoexTag() {
  const uint8_t mirror = sCoexMirror.load(std::memory_order_acquire);
  const uint32_t lastDisc = sCoexLastDiscMs.load(std::memory_order_acquire);
  WifiCoexInputs in;
  in.installed = sCoexInstalled.load(std::memory_order_acquire);
  in.transportUp = radioHalTransportUp();  // a spinlock read on the P4; true on native radios
  in.staUp = mirror & kCoexStaUp;
  in.apUp = mirror & kCoexApUp;
  in.associated = mirror & kCoexAssoc;
  in.hasIp = mirror & kCoexIp;
  in.scanOnAir = sCoexScanOnAir.load(std::memory_order_acquire);
  in.connecting = sCoexConnectDepth.load() != 0;
  in.bootHunt = sBackgroundConnectActive.load(std::memory_order_acquire);
  // Arduino's flag defaults to true before Wi-Fi was ever started.
  in.reconnectArmed = sWifiInitialized.load() && WiFi.getAutoReconnect();
  in.forcedOff = sRadioForcedOff;
  in.espnow = espnowOwnsRadio();
  in.lastReason = sCoexLastReason.load();
  in.lastDiscAgeMs = lastDisc ? uint32_t(millis() - lastDisc) : UINT32_MAX;
  in.scans = sCoexScans.load(std::memory_order_relaxed);
  in.connects = sCoexConnects.load(std::memory_order_relaxed);
  in.disconnects = sCoexDisconnects.load(std::memory_order_relaxed);
  return wifiCoexClassify(in);
}
#endif  // ENABLE_BLE_COEX_RECORDS

// One diagnostic owner for Wi-Fi connect and radio-enable entry paths.
// Do not replace a known refusal with a list of unrelated possible causes.
static const char* wifiStartFailure(const char* fallback) {
  const char* companionReason = nullptr;
  if (radioCompanionBlocksRadio(&companionReason) && companionReason) {
    if (!ensureDebugBuffer()) return "Error: Radio companion unavailable. Retry shortly.";
    snprintf(getDebugBuffer(), 1024, "Error: %s", companionReason);
    return getDebugBuffer();
  }
  return fallback;
}

const char* cmd_wificonnect(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  // Ensure WiFi is initialized (lazy init)
  if (!ensureWifiInitialized()) {
    return wifiStartFailure("Error: Wi-Fi radio could not start. Retry shortly.");
  }

  // Re-arm the runtime reconnect hunt that closewifi disables, if the user
  // wants it. Independent of the boot-autostart setting: wifiAutoStart decides
  // whether we connect at boot, wifiAutoReconnect decides whether we keep
  // hunting after an unexpected drop.
  WiFi.setAutoReconnect(gSettings.wifiAutoReconnect);
  // An explicit open supersedes a previously failed radiopower-off transaction.
  // ESP-NOW's own pending close remains visible through espnowShutdownPending;
  // only the stale "restore what was running" snapshot is discarded here.
  clearRadioRestoreSnapshot();

  CommandArgs a(originalCmd);
  String prevSsid = WiFi.isConnected() ? WiFi.SSID() : String("");
  bool connected = false;

  // Preserve CLI indexes; UI snapshots use a stable saved-entry ID.
  bool useBest = false;
  int index1 = -1;
  WifiConnectionTarget selected;
  bool useSavedId = false;
  String firstArg = a.arg(0);
  if (a.count() == 0) {
    useBest = true;  // default behavior
  } else if (firstArg == "--best") {
    useBest = true;
  } else if (firstArg == "--saved-id") {
    const uint32_t id = parseSavedNetworkId(a.arg(1));
    if (a.count() != 2 || !id) return "Usage: openwifi --saved-id <id>";
    if (!wifiNetworkConnectionById(id, selected)) return "Error: selected WiFi network no longer exists; refresh the list";
    useSavedId = true;
  } else if (firstArg == "--index") {
    if (wifiNetworkCount() == 0) return "Error: No saved Wi-Fi networks. Add one in Wi-Fi settings.";
    index1 = a.argInt(1, 0);
    if (index1 <= 0 || index1 > wifiNetworkCount()) {
      if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
      snprintf(getDebugBuffer(), 1024, "Usage: openwifi --index <1..%d>", wifiNetworkCount());
      return getDebugBuffer();
    }
  } else {
    // Legacy: numeric positional index
    int sel = 0;
    if (parseIntArg(firstArg, sel) && sel > 0) {
      if (wifiNetworkCount() == 0) return "Error: No saved Wi-Fi networks. Add one in Wi-Fi settings.";
      index1 = sel;
    } else {
      if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
      snprintf(getDebugBuffer(), 1024, "Usage: openwifi [--best | --index <1..%d> | --saved-id <id>]", wifiNetworkCount());
      return getDebugBuffer();
    }
  }

  // A valid connect request replaces a boot connect still hunting in the
  // background (after the arguments are checked, so a typo cancels nothing).
  if (!wifiSupersedeBackgroundConnect()) {
    return "Error: WiFi background connect is still stopping; retry openwifi";
  }

  // A serial-console request can be cancelled from the console (the attempt
  // reads only Ctrl-C and Esc; other keys are kept for the CLI).
  gWifiUserCancelled = false;
  if (wifiNetworkCount() > 0 && wifiConsoleCancelApplies(WifiConnectOrigin::COMMAND)) {
    broadcastOutput("(Ctrl-C or Esc cancels)");
  }

  if (useBest) {
    // Use shared connection logic
    connected = connectToBestWifiNetwork();
  } else if (useSavedId || index1 > 0) {
    // 25 s, not 12 s. The driver's own 4-way-handshake timeout is 10 s and it
    // retries internally; a 12 s budget (12.5 s from esp_wifi_connect() — the
    // 500 ms settle is spent before the deadline clock starts) fits exactly ONE
    // handshake cycle and then kills the driver's second attempt mid-flight.
    // MEASURED 2026-08-18: 204 at 10.0 s, driver re-attempted at 10.1 s, and
    // this timeout disconnected it 2.4 s later — logged as "run -> init (0x0)",
    // reason 0 meaning WE dropped it, not the AP. A fresh attempt then joined
    // in 40 ms. 25 s gives the driver room for two full cycles.
    connected = useSavedId ? connectWifiTarget(selected, 35000, false)
                           : connectWifiIndex(index1 - 1, 35000);
    // A cancel stops here: no rollback join for the user to wait out.
    if (!connected && !gWifiUserCancelled && prevSsid.length() > 0) {
      connectWifiSsid(prevSsid, 15000);
    }
  }

  if (connected) {
    return "[WiFi] Connected successfully";
  }
  if (gWifiUserCancelled) {
    return "WiFi connect cancelled. Not connected; run openwifi to try again.";
  }

  if (useBest) {
    WifiNetworkSnapshot saved;
    if (!wifiNetworkSnapshot(saved))
      return "Error: Saved Wi-Fi list unavailable. Try again.";
    if (saved.count == 0)
      return "Error: No saved Wi-Fi networks. Add one in Wi-Fi settings.";
  }
  broadcastOutput("Failed to connect");
  if (prevSsid.length() > 0) {
    broadcastOutput("Attempted rollback to previous connection");
  }
  broadcastOutput("Check 'wifistatus' for status");
  return "Error: Could not join a saved network. Check signal and password.";
}

static bool wifiRehuntWanted();  // below, beside the rehunt state

const char* cmd_closewifi(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  // A boot connect or a rehunt still trying counts as WiFi in use: closewifi
  // stops it, which is a real action even before any association.
  const bool hadAttempt = wifiBackgroundConnectActive() || wifiRehuntWanted();

  // Stop a boot connect still hunting in the background before closing.
  if (!wifiSupersedeBackgroundConnect()) {
    return "Error: WiFi background connect is still stopping; retry closewifi";
  }

  // Check if WiFi is initialized before attempting disconnect
  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) != ESP_OK) {
    // No driver and no radio: there is nothing to close.
    if (!wifiRadioOn()) return "Error: WiFi is not running. Start it with 'openwifi'.";
    return "Error: WiFi is not initialized. Start it with 'openwifi'.";
  }

  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    return "Error: WiFi radio busy (scan or connection in progress); retry closewifi";
  }

  // Stop the RUNTIME reconnect hunt so the driver stops scanning for the lost AP.
  // On a single radio that scan hops channels and can knock a pinned ESP-NOW
  // channel off the air. This is a runtime flag ONLY — it is not persisted and
  // does NOT change boot autostart (gSettings.wifiAutoStart); a reboot brings
  // WiFi back exactly as configured. openwifi re-arms it.
  WiFi.setAutoReconnect(false);

  // A closeespnow that timed out leaves espnow_task/espnow_tx and the esp_now
  // driver alive with isEspNowInitialized() == false; powering the radio down
  // under them would esp_wifi_deinit() beneath a live esp_now_send(). The
  // owner's predicate counts that state as holding the radio.
  const bool espnowHoldsRadio = espnowOwnsRadio();
  // With ESP-NOW holding the radio, closewifi only drops the association. With
  // none and no attempt to stop, WiFi is not running from the user's side: the
  // not-running Error (the owner's 2026-11-18 rule), and no
  // SYSEVT_WIFI_DISCONNECTED for a link that never was. The HTTP server is
  // still stopped when it runs, since closewifi promises that.
  const bool wasAssociated = WiFi.isConnected();
  if (espnowHoldsRadio && !wasAssociated && !hadAttempt) {
    radioGuard.release();
 #if ENABLE_HTTP_SERVER
    if (isHttpServerRunning()) {
      httpServerStopSafe();
      return "WiFi was not connected (radio held for ESP-NOW). HTTP server stopped, web output off.";
    }
 #endif
    return "Error: WiFi is not connected (radio held for ESP-NOW). Connect with 'openwifi'.";
  }
  if (espnowHoldsRadio) {
    // ESP-NOW owns the radio — drop the association but KEEP the radio up (mode,
    // driver, PS untouched). The WIFI_STA_DISCONNECTED event re-pins the ESP-NOW
    // channel on espnow_task.
    WiFi.disconnect();   // association drop only
  } else {
    // Nothing else needs the radio — power it down for real.
    //
    // WiFi.disconnect(true) ALONE is not a power-down. It reaches STAClass::end()
    // -> enableSTA(false) -> mode(current & ~WIFI_MODE_STA) (WiFiGeneric.cpp),
    // which only clears the STA bit. From plain WIFI_MODE_STA that lands in NULL
    // and does stop the radio — but from the WIFI_MODE_APSTA a previous ESP-NOW
    // session leaves behind (deinitEspNow restores no mode), it lands in
    // WIFI_MODE_AP: radio still powered, hidden channel-parking AP still
    // beaconing, while this command reported "WiFi off."
    //
    // ORDER IS LOAD-BEARING — a bare WiFi.mode(WIFI_OFF) here PANICS.
    // mode(NULL) from a mode that still has the AP bit takes WiFiGeneric.cpp's
    // `cm && !m` branch -> espWiFiStop() -> esp_wifi_stop() AND, with no drain in
    // between, wifiLowLevelDeinit(), which esp_netif_destroy_default_wifi()s BOTH
    // netifs. But esp_wifi_stop() only POSTS WIFI_EVENT_AP_STOP; the AP netif's
    // dhcps_stop() runs later on sys_evt out of esp_netif_action_stop() — against
    // an esp_netif this task already freed. Observed as a use-after-free: the
    // freed block was reused for JSON and the stale callback jumped to 0x222c226e
    // ('n","'), IllegalInstruction. Only the AP carries a DHCP server, which is
    // why the plain-STA shape below has always been safe.
    //
    // So: drop the AP as a REAL mode change (mode stays non-NULL -> no deinit),
    // let AP_STOP drain, then do the historically safe STA power-down.
    // WiFi.mode(WIFI_STA) rather than a raw esp_wifi_set_mode so AP.onDisable()
    // runs and Arduino's own AP netif bookkeeping does not dangle.
    //
    // A WiFi mode change also disables Core-0 interrupts, so pause I2C polling
    // first (same discipline as radioPowerOff and initEspNow).
    I2cDeviceManager* mgr = I2cDeviceManager::getInstance();
    if (mgr) pollPause();
    vTaskDelay(pdMS_TO_TICKS(50));  // let in-flight I2C transactions complete

    wifi_mode_t curMode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&curMode) == ESP_OK && (curMode & WIFI_MODE_AP)) {
      WiFi.mode(WIFI_STA);              // AP down, driver still up — no deinit
      vTaskDelay(pdMS_TO_TICKS(150));   // sys_evt drains AP_STOP -> dhcps_stop
    }

    // STA -> NULL. This does deinit, but with no AP netif left there is no
    // pending stop to race. WIFI_OFF afterwards would be a no-op.
    WiFi.disconnect(true);
    if (mgr) pollResume();
  }
  radioGuard.release();

  // The power-down is skipped when the link does not drop in time; answer from
  // the radio, and leave the HTTP server up for the retry.
  if (!espnowHoldsRadio && wifiRadioOn()) {
    return "Error: WiFi radio did not power down. Check wifistatus and retry closewifi.";
  }

  // Stop HTTP only after the guarded radio mutation succeeds. A BUSY result
  // above must leave the existing network service usable, not partially close
  // it. httpServerStopSafe() itself remains outside the WiFi coordinator.
 #if ENABLE_HTTP_SERVER
  httpServerStopSafe();
 #endif
  // Note: Web mirror buffer clearing removed - handled by debug_system.cpp
  // EVT-4: an association that dropped posts wifi_disconnected from the
  // driver's STA_DISCONNECTED edge (wifiEventLogDrain, with the SSID and
  // reason); posting it here too doubled it. Only a radio that held no link
  // (a stopped attempt) is reported here.
  if (!wasAssociated) systemEventPost(SYSEVT_WIFI_DISCONNECTED);

  if (espnowHoldsRadio) {
 #if ENABLE_HTTP_SERVER
    return "WiFi disconnected (radio held for ESP-NOW). HTTP server stopped, web output off.";
 #else
    return "WiFi disconnected (radio held for ESP-NOW).";
 #endif
  }

 #if ENABLE_HTTP_SERVER
  return "WiFi off. HTTP server stopped and web output disabled to free heap.";
 #else
  return "WiFi off.";
 #endif
}

// Single source of truth for WiFi radio state (see System_WiFi.h). Derived from
// live radio/association state only — no persisted flag.
//
// On the P4 the driver runs on the C6, so every esp_wifi_* query is an RPC, and
// one against a deinitialized driver logs on both chips. WiFi.isConnected()
// reads Arduino's event bits, and WiFi.getMode() answers NULL from Arduino's own
// init/start flags without a driver call once the radio is stopped. Every radio
// start and stop in this firmware goes through WiFi.mode(), so those flags
// follow the driver; only a started, unassociated radio asks it for the mode.
static WifiRadioState unassociatedRadioState(bool driverUp) {
  if (!driverUp) return WIFI_RADIO_OFF;
  if (isEspNowInitialized()) return WIFI_RADIO_UP_FOR_ESPNOW;
  return WIFI_RADIO_UP_DISCONNECTED;
}

WifiRadioState wifiRadioState() {
  if (WiFi.isConnected()) return WIFI_RADIO_CONNECTED;
  return unassociatedRadioState(WiFi.getMode() != WIFI_MODE_NULL);
}

// Screens redraw every frame, which on the P4 would be an RPC per frame while
// the radio is up but unassociated. Reuse the driver's answer for up to a
// second. WiFi.mode() sets or clears an interface's netif as it enables or
// disables it, so a radio toggle changes the key and the next frame reads fresh.
static constexpr uint32_t kRadioDisplayMaxAgeMs = 1000;
static portMUX_TYPE sRadioDisplayMux = portMUX_INITIALIZER_UNLOCKED;
struct RadioDisplayRead {
  const void* sta;
  const void* ap;
  uint32_t atMs;
  bool driverUp;
  bool valid;
};
static RadioDisplayRead sRadioDisplayRead = {};

WifiRadioState wifiRadioDisplayState() {
  if (WiFi.isConnected()) return WIFI_RADIO_CONNECTED;
  const void* sta = WiFi.STA.netif();
  const void* ap = WiFi.AP.netif();
  const uint32_t now = millis();
  portENTER_CRITICAL(&sRadioDisplayMux);
  const RadioDisplayRead last = sRadioDisplayRead;
  portEXIT_CRITICAL(&sRadioDisplayMux);
  if (last.valid && last.sta == sta && last.ap == ap && now - last.atMs < kRadioDisplayMaxAgeMs) {
    return unassociatedRadioState(last.driverUp);
  }
  const bool driverUp = WiFi.getMode() != WIFI_MODE_NULL;  // outside the lock: may be an RPC
  portENTER_CRITICAL(&sRadioDisplayMux);
  sRadioDisplayRead = {sta, ap, now, driverUp, true};
  portEXIT_CRITICAL(&sRadioDisplayMux);
  return unassociatedRadioState(driverUp);
}

bool wifiRadioDisplayOn() { return wifiRadioDisplayState() != WIFI_RADIO_OFF; }

// True whenever the 2.4GHz radio is powered up at all — connected to an AP,
// up-but-unassociated for WiFi, OR held by ESP-NOW. False ONLY when the radio
// is fully powered down. This is the RADIO axis; WiFi.isConnected() is the
// separate CONNECTION axis. Every surface shows the two side by side.
bool wifiRadioOn() { return wifiRadioState() != WIFI_RADIO_OFF; }

// ---------------------------------------------------------------------------
// Radio power toggle (airplane mode). RUNTIME ONLY: these never persist and
// never touch gSettings autostart flags — turning the radio off once must never
// disable radio-on-boot (same discipline as closewifi's WiFi.setAutoReconnect).
// Because ESP-NOW owns the radio, powering off must tear ESP-NOW down too. Power
// on restores what was running IF we are the ones who powered it off (sRadioForcedOff
// latch, declared above near cmd_wificonnect); otherwise it brings up the
// configured default without resurrecting a manually-stopped subsystem.
// ---------------------------------------------------------------------------

enum class RadioPowerOffResult : uint8_t {
  OK,
  ESPNOW_BUSY,
  WIFI_BUSY,
};

// Fully power the radio DOWN: drop WiFi, tear ESP-NOW down (it holds the radio),
// and WIFI_OFF so even ESP-NOW's parked hidden AP stops transmitting.
static RadioPowerOffResult radioPowerOff() {
  // Capture WiFi INTENT, not just association: an armed auto-reconnect means WiFi
  // is "active" even while out of range (the out-and-about case), so it must be
  // restored on power-on — otherwise the device would never rejoin home range.
  if (!sRadioPowerOffPending) {
    sRadioPrevStaIdle = wifiRadioState() == WIFI_RADIO_UP_DISCONNECTED;
    // sWifiInitialized gates getAutoReconnect() because Arduino's STAClass
    // constructor defaults _autoReconnect to TRUE (STA.cpp:231) and this
    // firmware only ever writes it from a WiFi lifecycle path. Without the
    // guard, a device that never armed WiFi this boot (ESP-NOW up, WiFi idle)
    // captured intent=true and a later `radiopower on` ran a full blocking
    // connect sweep nobody asked for. Same guarded expression, same reason, as
    // cmd_wifiautoreconnect below.
    sRadioPrevWifi = WiFi.isConnected() || (sWifiInitialized && WiFi.getAutoReconnect());
#if ENABLE_ESPNOW
    sRadioPrevEspNow = isEspNowInitialized();
#else
    sRadioPrevEspNow = false;
#endif
    sRadioPowerOffPending = true;
  }

#if ENABLE_ESPNOW
  // Stop ESP-NOW FIRST — it parks the radio in AP_STA. deinit leaves the radio
  // in AP_STA, so we still have to power it down explicitly below. A bounded
  // quiescence failure retains live/retryable ESP-NOW resources; never kill the
  // WiFi driver underneath them or falsely report airplane mode success.
  if (espnowOwnsRadio()) {
    const char* closeResult = cmd_espnow_deinit("");
    if (!closeResult || commandReplyIsFailure(closeResult)) {
      sRadioForcedOff = false;
      return RadioPowerOffResult::ESPNOW_BUSY;
    }
  }
#endif

  // Do not hold the WiFi coordinator across ESP-NOW quiescence or HTTP
  // teardown. Only the final destructive driver transition needs exclusion
  // from a live explicit scan.
  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    // Preserve the pending restore snapshot exactly as captured. A retry can
    // finish the transaction after the scan/connection releases the radio.
    return RadioPowerOffResult::WIFI_BUSY;
  }
  const bool wasAssociated = WiFi.isConnected();  // the driver posts its own disconnect

  // Stop the runtime reconnect hunt only after the fence succeeds. A BUSY
  // result must not partially alter the still-live WiFi runtime state.
  WiFi.setAutoReconnect(false);

  // Power the radio fully down, AP first. See the long note in
  // cmd_closewifi: mode(NULL) while the AP bit is still set frees both
  // esp_netifs synchronously while WIFI_EVENT_AP_STOP is still queued on
  // sys_evt, and the AP netif's deferred dhcps_stop() then runs against freed
  // memory. ESP-NOW is torn down above, so its channel-parking AP is exactly
  // the AP at risk here. A WiFi mode change disables Core-0 interrupts, so
  // pause I2C polling exactly like initEspNow does.
  I2cDeviceManager* mgr = I2cDeviceManager::getInstance();
  if (mgr) pollPause();
  vTaskDelay(pdMS_TO_TICKS(50));  // let in-flight I2C transactions complete

  wifi_mode_t curMode = WIFI_MODE_NULL;
  if (esp_wifi_get_mode(&curMode) == ESP_OK && (curMode & WIFI_MODE_AP)) {
    WiFi.mode(WIFI_STA);              // AP down, driver still up — no deinit
    vTaskDelay(pdMS_TO_TICKS(150));   // sys_evt drains AP_STOP -> dhcps_stop
  }

  WiFi.disconnect(true);          // STA -> NULL; no AP netif left to race
  if (mgr) pollResume();
  radioGuard.release();

  // The radio mutation succeeded; now tear down HTTP + web output without
  // holding the coordinator (httpServerStopSafe may defer to the main loop).
 #if ENABLE_HTTP_SERVER
  httpServerStopSafe();
 #endif

  sRadioPowerOffPending = false;
  sRadioForcedOff = true;  // completed off-state now owns the restore snapshot
  // EVT-4: a link that was up posts wifi_disconnected from the driver's edge
  // (wifiEventLogDrain); only a radio without one is reported here.
  if (!wasAssociated) systemEventPost(SYSEVT_WIFI_DISCONNECTED);
  return RadioPowerOffResult::OK;
}

// Power an unassociated STA back up without starting a connection attempt. This
// is intentionally separate from ensureWifiInitialized(): after radiopower off,
// the application-level initialization latch can still be true while the live
// driver mode is WIFI_OFF.
static bool ensureStaRadioMode() {
  if (wifiRadioOn()) return true;
  {
    const char* companionReason = nullptr;
    if (radioCompanionBlocksRadio(&companionReason)) {
      WARN_WIFIF("[WiFi] radio enable refused: %s", companionReason);
      return false;
    }
  }

  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    WARN_WIFIF("[WiFi] radio busy; cannot enable STA mode");
    return false;
  }
  if (!WiFi.mode(WIFI_STA)) {
    ERROR_WIFIF("[WiFi] failed to enable STA mode");
    return false;
  }
  return true;
}

// Bring the radio back UP. If WE powered it off (sRadioForcedOff), restore exactly
// what was running; otherwise the radio reached OFF by another path and there is no
// trustworthy snapshot, so bring up the configured default. Keep an owned restore
// snapshot until the live radio is actually up, so a busy coordinator or mode
// failure remains retryable and cannot be reported as success.
static bool radioPowerOn() {
  const bool ownedOff = sRadioForcedOff;   // did radiopower off cause this off-state?
  const bool restoreEspNow = sRadioPrevEspNow;
  const bool restoreWifi = sRadioPrevWifi;
  const bool restoreStaIdle = sRadioPrevStaIdle;

  if (ownedOff) {
    // Restore exactly what was torn down. ESP-NOW first: cmd_espnow_init sets
    // WIFI_AP_STA + PS_NONE + re-inits the mesh itself (no prior WiFi connect
    // needed); identity/keys survive in RAM so no re-provision is required.
#if ENABLE_ESPNOW
    if (restoreEspNow && !isEspNowInitialized()) cmd_espnow_init("");
#endif
    // ESP-NOW may already have brought the shared radio up. Otherwise restore
    // the prior WiFi-owned radio state.
    if ((restoreStaIdle || restoreWifi) && !wifiRadioOn() && !ensureStaRadioMode()) {
      return false;
    }
    if (restoreWifi) {
      WiFi.setAutoReconnect(gSettings.wifiAutoReconnect);  // honour the user's hunt preference
      setupWifi();                  // sets mode (AP_STA if ESP-NOW up, else STA), re-associates
    }
    const bool restored = wifiRadioOn();
    if (restored) clearRadioRestoreSnapshot();
    return restored;
  }

  // The radio was off for some OTHER reason (closewifi/closeespnow, or boot-idle),
  // so there is no reliable "what was running" snapshot. Bring WiFi up to the
  // CONFIGURED default (network connectivity is the expected "Radio ON" result),
  // but do NOT auto-start ESP-NOW — that sensitive auth/RCE channel must be started
  // explicitly (openespnow), never silently resurrected. Reads gSettings only;
  // never ramFlushResolve, never writes settings (boot autostart stays independent).
  // "Radio ON" must power the radio even when boot auto-start is disabled; it
  // simply leaves STA unassociated in that case. This also makes Scan usable.
  if (!ensureStaRadioMode()) return false;
  if (gSettings.wifiAutoStart) {
    WiFi.setAutoReconnect(gSettings.wifiAutoReconnect);
    setupWifi();
  }
  const bool enabled = wifiRadioOn();
  if (enabled) clearRadioRestoreSnapshot();
  return enabled;
}

// `radiopower [on|off|toggle]` — the airplane-mode switch. Distinct from
// closewifi (which only drops the AP): this powers the WHOLE radio, ESP-NOW
// included. Runtime only — the radio returns to its configured state on reboot.
const char* cmd_radiopower(const String& originalCmd) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(originalCmd);
  if (a.count() > 1) return "Usage: radiopower [on|off|toggle]";
  String arg = a.arg(0);
  arg.toLowerCase();

  // A boot connect still hunting in the background is the radio being on, even
  // in the moments its own mode changes leave wifiRadioOn() false.
  const bool radioOn = wifiRadioOn() || wifiBackgroundConnectActive();
  bool wantOn;
  if (arg == "toggle" || arg.length() == 0) {
    wantOn = !radioOn;
  } else {
    const int parsed = parseBoolArg(arg);
    if (parsed < 0) return kCommandReplyNotOnOff;
    wantOn = (parsed == 1);
  }

  if (wantOn) {
    if (radioOn) {
      // Treat an explicit ON as cancellation of a failed OFF transaction. The
      // radio never went down, so there is nothing to restore later. That
      // cancellation is the one thing an ON does here.
      const bool cancelledOff = sRadioPowerOffPending;
      clearRadioRestoreSnapshot();
      if (cancelledOff) return "Radio stays on. The unfinished radiopower off was cancelled.";
      return "Error: The radio is already on. Turn it off first with 'radiopower off'.";
    }
    if (!radioPowerOn()) {
      return wifiStartFailure("Error: Radio could not start. Retry or check Radio Status.");
    }
    memDiagCheckpoint("radiopower-on");
    return "Radio on (runtime only).";
  }
  // Stop a boot connect still hunting in the background before deciding the
  // radio is already off and powering it down.
  if (!wifiSupersedeBackgroundConnect()) {
    return "Error: WiFi background connect is still stopping; radio remains on. Retry radiopower off.";
  }
  if (!wifiRadioOn() && !sRadioPowerOffPending) {
    // A boot connect stopped just above was the radio being on.
    if (radioOn) return "Radio off. The WiFi boot connect was stopped (runtime only; radio returns on next boot).";
    return "Error: The radio is already off. Turn it on with 'radiopower on'.";
  }
  const RadioPowerOffResult offResult = radioPowerOff();
  if (offResult == RadioPowerOffResult::ESPNOW_BUSY) {
    return "Error: ESP-NOW did not quiesce; radio remains on. Retry radiopower off.";
  }
  if (offResult == RadioPowerOffResult::WIFI_BUSY) {
    return "Error: WiFi scan/connection is busy; radio remains on. Retry radiopower off.";
  }
  return "Radio off — WiFi + ESP-NOW powered down (runtime only; radio returns on next boot).";
}

// Drop the current AP association but KEEP the radio (STA mode) on, and leave
// the HTTP server + web output running — unlike closewifi (cmd_closewifi),
// which tears those down to free heap. Use this to disconnect from one network
// and reconnect/scan to another without re-enabling WiFi.
const char* cmd_wifidisconnect(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // A boot connect or a rehunt still trying is a connection this command
  // stops, even before any association.
  const bool hadAttempt = wifiBackgroundConnectActive() || wifiRehuntWanted();
  // Stop a boot connect still hunting in the background before dropping.
  if (!wifiSupersedeBackgroundConnect()) {
    return "Error: WiFi background connect is still stopping; retry wifidisconnect";
  }
  // The device is asked to stay unassociated: a hunt still pending from an
  // earlier lost connection must not bring it back.
  wifiRehuntCancel();
  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) != ESP_OK) {
    // No driver and no radio: there is no association to drop.
    if (!wifiRadioOn()) {
      return hadAttempt ? "WiFi connect attempt stopped (radio off)."
                        : "Error: WiFi is not connected (radio off). Connect with 'openwifi'.";
    }
    return "Error: WiFi is not initialized. Connect with 'openwifi'.";
  }
  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    return "Error: WiFi radio busy (scan or connection in progress); retry wifidisconnect";
  }
  // Read before the drop: an attempt still in flight is cancelled below either
  // way, but with no association the command did not disconnect anything.
  const bool wasConnected = WiFi.isConnected();
  WiFi.disconnect(false);   // false = do NOT power down the radio
  // The driver reports the drop through an event; give a slow one up to half
  // a second before the answer is read from the link.
  for (int i = 0; i < 10 && WiFi.isConnected(); ++i) vTaskDelay(pdMS_TO_TICKS(50));
  radioGuard.release();
  if (WiFi.isConnected()) {
    return "Error: WiFi did not disconnect. Check wifistatus and retry wifidisconnect.";
  }
  if (!wasConnected) {
    return hadAttempt ? "WiFi connect attempt stopped (radio still on)."
                      : "Error: WiFi is not connected. Connect with 'openwifi'.";
  }
  // EVT-4: wifi_disconnected comes from the driver's STA_DISCONNECTED edge
  // (wifiEventLogDrain), once, with the SSID and reason.
  return wifiRadioOn() ? "WiFi disconnected (radio still on)." : "WiFi disconnected.";
}

namespace {

static void formatWifiBssid(const uint8_t bssid[6], char out[18]) {
  macToDisplay(bssid, out, 18);
}

struct WifiScanJsonContext {
  JsonArray networks;
};

static bool appendWifiScanJson(const WifiScanRecord& record,
                               uint16_t /*index*/, uint16_t /*total*/,
                               void* opaque) {
  auto* context = static_cast<WifiScanJsonContext*>(opaque);
  JsonObject object = context->networks.add<JsonObject>();
  // ArduinoJson copies mutable char* into the document but stores const char*
  // by pointer. record lives on the scan walker's stack and is reused for
  // every AP, so its ssid must be staged through a mutable buffer (as bssid
  // and auth already are) or all rows alias one dead stack slot.
  char ssid[sizeof(record.ssid)];
  char bssid[18];
  char auth[4];
  strlcpy(ssid, record.ssid, sizeof(ssid));
  formatWifiBssid(record.bssid, bssid);
  snprintf(auth, sizeof(auth), "%u", (unsigned)record.authMode);
  object["ssid"] = ssid;
  object["rssi"] = (long)record.rssi;
  object["bssid"] = bssid;
  object["channel"] = (long)record.channel;
  object["auth"] = auth;  // numeric string, preserving the command schema
  return true;
}

struct WifiScanTextContext {
  bool headerPrinted;
};

static bool emitWifiScanText(const WifiScanRecord& record, uint16_t index,
                             uint16_t total, void* opaque) {
  auto* context = static_cast<WifiScanTextContext*>(opaque);
  if (!context->headerPrinted) {
    snprintf(getDebugBuffer(), 1024, "%u networks found:", (unsigned)total);
    broadcastOutput(getDebugBuffer());
    context->headerPrinted = true;
  }

  char bssid[18];
  formatWifiBssid(record.bssid, bssid);
  snprintf(getDebugBuffer(), 1024, "  %u) '%s'  RSSI=%ld  BSSID=%s",
           (unsigned)index + 1, LogSafeText(record.ssid).c_str(), (long)record.rssi, bssid);
  broadcastOutput(getDebugBuffer());
  return true;
}

// The reply for a scan that did not run, in both forms: the status is the reason.
static const char* wifiScanFailureReply(const WifiScanResult& scan) {
  if (!ensureDebugBuffer()) return "Error: WiFi scan failed. Retry wifiscan.";
  snprintf(getDebugBuffer(), 1024, "Error: WiFi scan failed (%s). Retry wifiscan.",
           wifiScanStatusText(scan.status));
  return getDebugBuffer();
}

}  // namespace

const char* cmd_wifiscan(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  // Ensure WiFi is initialized (lazy init) before scanning
  if (!ensureWifiInitialized()) {
    return wifiStartFailure("Error: WiFi could not start. Check radiopower, then retry wifiscan.");
  }
  
  String args = argsInput;
  args.trim();
  bool json = argWantsJson(args);

  if (json) {
    // Build {"schema":1,"networks":[...]} (array under a key, per the
    // object-only JSON contract; web/app read .networks).
    //
    // Built with ArduinoJson rather than snprintf'd by hand. The old form
    // pasted the SSID in raw with %s between two quote characters, so ANY
    // network whose name contained a " or \ terminated the string early and
    // corrupted the whole document — for every caller, at any network count,
    // and triggerable by anyone in radio range simply by naming their AP.
    // It also grew a static String without bound, so a dense area silently
    // overflowed the response buffer.
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    JsonArray nets = doc["networks"].to<JsonArray>();
    WifiScanJsonContext context{nets};
    const WifiScanResult scan = wifiScanForEach(
        /*includeHidden=*/true, appendWifiScanJson, &context);
    // A scan that did not run is a failure with its reason, as in the text
    // form, so a caller can tell it from an empty RF environment.
    if (!scan.ok()) return wifiScanFailureReply(scan);

    PSRAM_STATIC_BUF(jbuf, CMD_RESULT_MAX);
    // Trim the array to fit BEFORE serializing the wrapper. The reserve covers
    // {"schema":1,"networks":} plus the "dropped" field added below.
    const size_t kWrapperReserve = 64;
    int dropped = serializeJsonArrayWithRepair(
        nets, jbuf, jbuf_SIZE - kWrapperReserve, "wifiscan");
    if (dropped > 0) doc["dropped"] = dropped;   // say so rather than truncate in silence
    size_t len = serializeJson(doc, jbuf, jbuf_SIZE);
    if (len == 0 || len >= jbuf_SIZE - 1) return "Error: wifi scan result outgrew the response buffer";
    return jbuf;
  } else {
    WifiScanTextContext context{false};
    const WifiScanResult scan = wifiScanForEach(
        /*includeHidden=*/true, emitWifiScanText, &context);
    if (!scan.ok()) return wifiScanFailureReply(scan);
    if (!context.headerPrinted) {
      snprintf(getDebugBuffer(), 1024, "%u networks found:",
               (unsigned)scan.found);
      broadcastOutput(getDebugBuffer());
    }

    emitListingTrailer("nearby WiFi networks", "current connection: 'wifistatus'; connect: 'openwifi'");
    snprintf(getDebugBuffer(), 1024, "Scan complete: %u networks found",
             (unsigned)scan.found);
    return getDebugBuffer();
  }
}

const char* cmd_wifitxpower(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: wifitxpower <2..21>";
  float dBm = 0.0f;
  if (!parseFloatArg(valStr, dBm)) return kCommandReplyNotADecimal;
  // The driver takes quarter-dBm steps from 8 (2 dBm) to 84 (21 dBm, hardware dependent).
  if (dBm < 2.0f || dBm > 21.0f) {
    return "Error: TX power must be 2 to 21 dBm. Give a value in that range.";
  }
  const int q = (int)roundf(dBm * 4.0f);
  esp_err_t err = esp_wifi_set_max_tx_power((int8_t)q);
  if (err != ESP_OK) {
    snprintf(getDebugBuffer(), 1024,
             "Error: TX power not set (%s). Turn the radio on with radiopower on, then retry.",
             esp_err_to_name(err));
    return getDebugBuffer();
  }
  snprintf(getDebugBuffer(), 1024, "TX power set to %.2f dBm (raw=%d)", q / 4.0f, q);
  return getDebugBuffer();
}

esp_err_t wifiFormatTxPower(char* buf, size_t cap, int8_t* rawOut) {
  if (!buf || cap == 0) return ESP_ERR_INVALID_ARG;
  int8_t q = 0;
  esp_err_t err = esp_wifi_get_max_tx_power(&q);
  if (err != ESP_OK) return err;
  if (rawOut) *rawOut = q;
  snprintf(buf, cap, "%.2f dBm", q / 4.0f);  // quarter-dBm -> dBm, the one divide
  return ESP_OK;
}

const char* cmd_wifigettxpower(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  char txt[24];
  int8_t q = 0;
  esp_err_t err = wifiFormatTxPower(txt, sizeof(txt), &q);
  if (err != ESP_OK) {
    snprintf(getDebugBuffer(), 1024,
             "Error: TX power not read (%s). Turn the radio on with radiopower on, then retry.",
             esp_err_to_name(err));
    return getDebugBuffer();
  }
  snprintf(getDebugBuffer(), 1024, "TX power: %s (raw=%d)", txt, (int)q);
  return getDebugBuffer();
}

const char* cmd_wifiautoreconnect(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  
  String valStr = argsInput;
  valStr.trim();
  const int v = parseBoolArg(valStr);
  if (v < 0) return kCommandReplyNotOnOff;
  setSetting(gSettings.wifiAutoReconnect, v == 1);

  // Push into the driver when STA is live or the hunt is already armed.
  // After closewifi (disconnected + hunt off) we only persist — openwifi /
  // setupWifi re-arm from the setting. Re-arming here would undo closewifi.
  if (sWifiInitialized && (WiFi.isConnected() || WiFi.getAutoReconnect())) {
    WiFi.setAutoReconnect(gSettings.wifiAutoReconnect);
  }

  return gSettings.wifiAutoReconnect ? "wifiAutoReconnect set to 1" : "wifiAutoReconnect set to 0";
}

const char* cmd_wifiexternalantenna(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!wifiHasAntennaSwitch()) return "Error: this board has no antenna switch.";
  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) {
    return gSettings.wifiExternalAntenna ? "Antenna: external (u.FL)" : "Antenna: on-board";
  }
  const int v = parseBoolArg(valStr);
  if (v < 0) return kCommandReplyNotOnOff;
  setSetting(gSettings.wifiExternalAntenna, v == 1);
  return gSettings.wifiExternalAntenna ? "wifiExternalAntenna set to 1 (external u.FL antenna after reboot)"
                                       : "wifiExternalAntenna set to 0 (on-board antenna after reboot)";
}

// ============================================================================
// WiFi Helper Functions
// ============================================================================

// (filesystemReady is provided by System_Filesystem.h, included at top of file)


// Helper to decode WiFi status codes for debugging
static const char* wifiStatusToString(wl_status_t status) {
  switch (status) {
    case WL_IDLE_STATUS: return "IDLE";
    case WL_NO_SSID_AVAIL: return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED: return "SCAN_COMPLETED";
    case WL_CONNECTED: return "CONNECTED";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    default: return "UNKNOWN";
  }
}

// Ensure STA is not mid-connection before starting a new one
static void wifiEnsureIdle(unsigned long waitMs) {
  // Stop any ongoing connection attempt
  wl_status_t beforeStatus = WiFi.status();
  DEBUG_WIFIF("[wifiEnsureIdle] Status before disconnect: %s (%d)",
              wifiStatusToString(beforeStatus), beforeStatus);

  esp_wifi_disconnect();
  unsigned long start = millis();
  // Give the driver a moment to settle
  while (millis() - start < waitMs) {
    // Consider idle if not connected; Arduino core does not expose a 'connecting' state distinctly
    if (WiFi.status() != WL_CONNECTED) break;
    delay(20);
  }

  wl_status_t afterStatus = WiFi.status();
  DEBUG_WIFIF("[wifiEnsureIdle] Status after disconnect: %s (%d), elapsed=%lums",
              wifiStatusToString(afterStatus), afterStatus, millis() - start);
}

// Arduino-ESP32 deliberately replaces IDF's large static WiFi buffer profile
// with this leaner runtime profile unless the application explicitly requests
// static buffers. Raw recovery calls must do the same: WIFI_INIT_CONFIG_DEFAULT
// alone would try to reserve the sdkconfig defaults after BLE and the rest of
// the firmware are already resident, which can fail with ESP_ERR_NO_MEM.
static wifi_init_config_t makeArduinoCompatibleWifiInitConfig() {
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  if (!WiFiGenericClass::useStaticBuffers()) {
    cfg.static_tx_buf_num = 0;
    cfg.dynamic_tx_buf_num = 32;
    cfg.tx_buf_type = 1;
    cfg.cache_tx_buf_num = 4;
    cfg.static_rx_buf_num = 4;
    cfg.dynamic_rx_buf_num = 32;
  }
  return cfg;
}

// Connect to a saved network by index (0-based).
// If showPriority is true, displays priority in connection message (for --best mode)
// Returns: true if connected, false if failed or user cancelled
bool connectWifiIndex(int index0based, unsigned long timeoutMs, bool showPriority) {
  WifiConnectionTarget network;
  if (!wifiNetworkConnectionByIndex(index0based, network)) return false;
  return connectWifiTarget(network, timeoutMs, showPriority);
}

static bool connectWifiId(uint32_t id, unsigned long timeoutMs, bool showPriority,
                          const WifiConnectBounds& bounds) {
  WifiConnectionTarget network;
  if (!wifiNetworkConnectionById(id, network)) return false;
  return connectWifiTargetWithin(network, timeoutMs, showPriority, bounds);
}

// A single-target connect (openwifi --index/--saved-id, the rollback to the
// previous SSID) is its own request: it gets the default budget and resolves
// console cancellation from the command that asked for it.
static bool connectWifiTarget(const WifiConnectionTarget& nw, unsigned long timeoutMs, bool showPriority) {
  return connectWifiTargetWithin(nw, timeoutMs, showPriority,
                                 wifiConnectBounds(kWifiConnectHuntBudgetMs, WifiConnectOrigin::COMMAND));
}

static bool connectWifiTargetWithin(const WifiConnectionTarget& nw, unsigned long timeoutMs,
                                    bool showPriority, const WifiConnectBounds& bounds) {
  const int index0based = nw.index;
  DEBUG_WIFIF("[connectWiFiTargetWithin] Attempting connection to [%d] SSID='%s'", index0based + 1, nw.ssid.c_str());

  // Display connection message with or without priority
  if (showPriority) {
    BROADCAST_PRINTF("Connecting to '%s' (priority %d) ...", nw.ssid.c_str(), nw.priority);
  } else {
    BROADCAST_PRINTF("Connecting to [%d] '%s'...", index0based + 1, nw.ssid.c_str());
  }

  // Connection setup, retries, and the IDLE-bug recovery path all mutate the
  // same single driver used by explicit scans. Keep that full transaction
  // indivisible; bounded acquisition makes callers retry instead of waiting
  // behind a multi-channel scan indefinitely.
  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    WARN_WIFIF("[connectWiFiTargetWithin] WiFi radio busy; connection not started");
    broadcastOutput("WiFi radio busy (scan or another connection in progress); retrying later.");
    return false;
  }
  CoexConnectScope coexConnect;  // the whole attempt, retries included

  // Ensure previous attempts are not in-progress
  DEBUG_WIFIF("[connectWiFiTargetWithin] Ensuring WiFi idle state");
  wifiEnsureIdle(200);

  // Debug: Show SSID and password details
  DEBUG_WIFIF("[connectWiFiTargetWithin] SSID: '%s' (length=%d)", nw.ssid.c_str(), nw.ssid.length());
  DEBUG_WIFIF("[connectWiFiTargetWithin] Password length: %d", nw.password.length());
  // DEBUG_WIFIF("[connectWifiIndex] Password (VISIBLE): '%s'", nw.password.c_str());  // SECURITY: Uncomment only for troubleshooting

  // Validate credentials are not empty
  if (nw.ssid.length() == 0) {
    ERROR_WIFIF("SSID is empty!");
    broadcastOutput("Error: SSID is empty");
    return false;
  }
  if (nw.password.length() == 0) {
    DEBUG_WIFIF("[connectWiFiTargetWithin] WARNING: Password is empty (open network?)");
  }

  // CRITICAL: Use ESP-IDF WiFi API directly to bypass Arduino WiFi library bug
  // The Arduino WiFi.begin() sometimes fails to start the connection state machine
  // Solution: Use esp_wifi_* functions directly for reliable connection
  DEBUG_WIFIF("[connectWiFiTargetWithin] Current WiFi mode before reset: %d", WiFi.getMode());
  DEBUG_WIFIF("[connectWiFiTargetWithin] Using ESP-IDF WiFi API for connection...");

  // A pending ESP-NOW close still holds the radio: stopping or deinitializing
  // the driver below would run beneath its retained runtime.
  const bool espnowHoldsRadio = espnowOwnsRadio();

  // Step 1: Stop any existing connection
  esp_err_t err = esp_wifi_disconnect();
  DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_disconnect() returned: %d", err);
  delay(100);

  if (!espnowHoldsRadio) {
    // Steps 2-4: full driver restart to STA — a workaround for an Arduino begin()
    // state-machine bug. Only safe when ESP-NOW is NOT on the radio: esp_wifi_stop
    // + set_mode(STA) would black out the mesh (peers ride WIFI_IF_STA) and drop
    // the hidden AP that parks the ESP-NOW channel, and AP_STA would never be
    // restored afterward.
    err = esp_wifi_stop();
    DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_stop() returned: %d", err);
    delay(200);  // Longer delay for full stop
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_set_mode(STA) returned: %d", err);
    err = esp_wifi_start();
    DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_start() returned: %d", err);
    delay(300);  // Longer delay for WiFi radio to initialize
  } else {
    // ESP-NOW owns the radio (AP_STA, already started). Keep it — the STA
    // interface is live; we reconfigure + connect on it below. The AP follows the
    // STA to the joined channel, and the STA GOT_IP event re-syncs the ESP-NOW
    // channel (espnowNoteWifiChannelMayHaveChanged).
    DEBUG_WIFIF("[connectWiFiTargetWithin] ESP-NOW holds radio — keeping AP_STA, skipping stop/restart");
    delay(50);
  }

  // Step 5: Configure WiFi credentials using ESP-IDF
  wifi_config_t wifi_config = {};
  // Clears the PSK copy on every return; declared here so the recovery
  // esp_wifi_set_config further down still sees it.
  struct CfgWipe {wifi_config_t& c;~CfgWipe(){mbedtls_platform_zeroize(&c, sizeof(c));}} cfgWipe{wifi_config};
  memset(&wifi_config, 0, sizeof(wifi_config_t));

  // Copy SSID
  // Fixed-width fields, NOT C strings: a full-width value carries no NUL.
  // wifi_sta_config_t has no ssid_len companion (unlike wifi_ap_config_t), so
  // the driver derives the length as min(strnlen(ssid,32),32) — reserving a
  // terminator with `- 1` made a legal 32-char SSID join as 31 chars and fail
  // forever. Arduino's own fill does the same full-width copy
  // (libraries/WiFi/src/STA.cpp:35-47, called with 32/64 at :394/:397).
  //
  // Do NOT re-add a `buf[len] = 0` here: at full width that writes
  // sta.ssid[32], which IS sta.password[0] (the two arrays are adjacent in
  // esp_wifi_types_generic.h). The memset above already supplies the
  // terminator for anything shorter than the field.
  size_t ssid_len = min((size_t)nw.ssid.length(), sizeof(wifi_config.sta.ssid));
  memcpy(wifi_config.sta.ssid, nw.ssid.c_str(), ssid_len);

  // Copy password (use decrypted version)
  // Same contract as the SSID above. Only a 64-hex-digit raw PSK reaches full
  // width; every legal 8-63 char ASCII passphrase is unaffected either way.
  size_t pass_len = min((size_t)nw.password.length(), sizeof(wifi_config.sta.password));
  memcpy(wifi_config.sta.password, nw.password.c_str(), pass_len);

  // WPA_WPA2_PSK (auto-detect) for a network with a password. A saved open
  // network has none: any threshold above OPEN makes the driver skip its AP.
  // An entry whose password could not be decrypted is empty too, but it was
  // saved as protected and keeps the threshold: never an open AP of that name.
  const bool openNetwork = (pass_len == 0) && !nw.passwordUnreadable;
  wifi_config.sta.threshold.authmode = openNetwork ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA_WPA2_PSK;
  wifi_config.sta.pmf_cfg.capable = true;
  wifi_config.sta.pmf_cfg.required = false;

  // CRITICAL: Set scan method to FAST to reduce connection time and improve reliability
  // ALL_CHANNEL can take too long and cause timeouts
  wifi_config.sta.scan_method = WIFI_FAST_SCAN;
  wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;  // Connect to strongest signal

  DEBUG_WIFIF("[connectWiFiTargetWithin] Configuring WiFi:");
  // %.*s, never %s: a full-width SSID has no terminator and sta.password
  // follows it in memory, so %s would print the plaintext PSK into the
  // PSRAM-backed debug queue — defeating the redaction two lines below.
  DEBUG_WIFIF("[connectWiFiTargetWithin]   SSID: '%.*s' (len=%d)",
              (int)ssid_len, wifi_config.sta.ssid, ssid_len);
  // Length only — the plaintext PSK must not enter the (PSRAM-backed) debug
  // queue. Same redaction rationale as the commented-out line above at the
  // String-level dump.
  DEBUG_WIFIF("[connectWiFiTargetWithin]   Password: (redacted, len=%d)", pass_len);
  DEBUG_WIFIF("[connectWiFiTargetWithin]   Auth mode: %s", openNetwork ? "OPEN" : "WPA_WPA2_PSK");
  DEBUG_WIFIF("[connectWiFiTargetWithin]   Scan method: FAST, Sort: BY_SIGNAL");

  err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
  DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_set_config() returned: %d", err);

  // Multi-attempt retry loop with exponential backoff.
  //
  // WINDOW SIZING (callers pass 35000 ms; see :587 and :692). The driver's own
  // handshake timer is 10 s and it retries INTERNALLY, so a per-attempt window
  // must be a whole multiple of 10 s plus slack. Anything else guarantees that
  // one driver cycle gets cut off mid-flight, which the log shows as
  // "run -> init (0x0)" -- reason 0, i.e. WE hung up, not the AP.
  //
  // History: 12 s clipped cycle 2 (fixed 2026-08-18 by moving to 25 s, when
  // cycle 2 was succeeding at ~10.15 s). MEASURED 2026-08-26 on the same board
  // and AP, the link degraded to needing cycle 3, and 25 s clipped THAT one at
  // 5.12 s in -- the same bug one cycle deeper. 35 s fits three full cycles
  // with 5 s of slack, so a cycle completing at 30.x s is not clipped by
  // timing jitter. 30 s would be exactly three cycles and no margin.
  //
  // This buys time for a link that is genuinely marginal; it does not make the
  // link better. The root cause is still open.
  //
  // PHY CALIBRATION IS EXONERATED -- do not chase it. An earlier version of
  // this comment, and the project memory note, blamed "the PHY calibration blob
  // that never survives a power cycle". That is factually wrong and cost time:
  //   * The cold-boot log line reads mode(0). phy_init.c:916 forces
  //     calibration_mode to PHY_RF_CAL_FULL(=2) whenever the NVS load fails, so
  //     mode(0) PROVES esp_phy_load_cal_data_from_nvs() returned ESP_OK. The
  //     blob persists, and its version/MAC/length all matched.
  //   * register_chipv7_phy (closed-source libphy, disassembled 2026-08-26) has
  //     two paths to ESP_CAL_DATA_CHECK_FAIL: a checksum at +0x11a, and a DRIFT
  //     check at +0x20c that compares a pre-calibration snapshot against live
  //     values after rf_init/bb_init, flagging any field that moved by >= 5
  //     (11 `blti a10,5` guards). The checksum path reads only bytes identical
  //     on warm and cold boots, so it would fire on EVERY boot; the message
  //     appears only on cold boots, so the DRIFT path is the one firing.
  //   * rf_cal_data_recovery at +0x1b6 loads the stored trim into hardware
  //     BEFORE rf_init. The radio then runs on freshly measured values. The
  //     message means the drift detector worked, not that anything was lost.
  //   * Observed directly: boot #50 (soft reset) ACCEPTED its calibration and
  //     still failed the handshake identically to boot #51, which rejected and
  //     recalibrated. Calibration state does not predict the WiFi outcome.
  //
  // BETTER LEAD, untested: makeArduinoCompatibleWifiInitConfig() below sets
  // cfg.static_rx_buf_num = 4 while CONFIG_ESP_WIFI_RX_BA_WIN stays 16.
  // esp_wifi/Kconfig:39 says static RX buffers should be >= the BA window.
  // Starving RX under a retransmit-heavy weak link is a plausible way to drop
  // EAPOL frames and produce exactly this reason-204 signature. Needs an A/B,
  // and 16 static RX buffers are internal-DRAM DMA memory on a DRAM-tight
  // board -- measure the heap before committing to it.
  const int kMaxWifiAttempts = 3;
  unsigned long retryBackoffMs = 1500;
  // Set when a radio command superseded a BACKGROUND connect. The attempt ends
  // without a failure report; the driver repair below still runs.
  bool superseded = false;

  for (int attempt = 1; attempt <= kMaxWifiAttempts; ++attempt) {
    if (attempt > 1) {
      // The request's deadline bounds the retries too: a retry that could not
      // outlast its own backoff is not started.
      if (bounds.remainingMs() <= retryBackoffMs) {
        WARN_WIFIF("[connectWiFiTargetWithin] connect deadline reached; not retrying '%s' (%d/%d)",
                   nw.ssid.c_str(), attempt, kMaxWifiAttempts);
        break;
      }
      BROADCAST_PRINTF("Retrying '%s' (%d/%d)...", nw.ssid.c_str(), attempt, kMaxWifiAttempts);
      DEBUG_WIFIF("[connectWiFiTargetWithin] Backing off %lums before retry", retryBackoffMs);
      if (!wifiConnectWait(retryBackoffMs, bounds)) {
        superseded = true;
        break;
      }
      retryBackoffMs = min(retryBackoffMs * 2, (unsigned long)8000);
    }

    // Step 6: Connect
    //
    // Power save MUST be off before the 4-way handshake, not after it.
    // MEASURED 2026-08-18: joins to a marginal AP failed with
    // WIFI_REASON_HANDSHAKE_TIMEOUT (204 — logged by the driver as
    // "run -> init (0xcc00)") exactly 10000 ms after "assoc -> run", with no
    // intermediate state change, i.e. the handshake made ZERO progress. The
    // same AP then joined in 40 ms at an equal or WORSE RSSI, so this was never
    // a signal threshold.
    //
    // Cause: the stop/start above fires ARDUINO_EVENT_WIFI_STA_START, and the
    // Arduino core's STA event handler unconditionally re-applies its cached
    // sleep mode — which defaults to WIFI_PS_MIN_MODEM. So the station dozed
    // between DTIMs across the exact window the AP sends EAPOL M1. A missed M1
    // (and its retries) leaves the supplicant waiting out the full 10 s timer.
    //
    // setSleep() rather than a bare esp_wifi_set_ps(): it updates the core's
    // CACHED value, so a later STA_START re-applies NONE instead of reverting
    // to MIN_MODEM. A bare set_ps here would be silently undone by the next
    // start. This also matches what the success path at the bottom of this
    // function already wanted for an unrelated reason (periph_spinlock
    // contention vs I2C recovery tripping the interrupt WDT) — it was just
    // applied too late to help the handshake.
    // esp_wifi_set_ps() DIRECTLY, not WiFi.setSleep(): the Arduino core's
    // setSleep(wifi_ps_type_t) IGNORES ITS ARGUMENT when the STA is already
    // started — it only assigns _sleepEnabled on the !started() branch, then
    // calls esp_wifi_set_ps(_sleepEnabled) with the OLD cached value
    // (WiFiGeneric.cpp:681-695). Since we call this after esp_wifi_start(),
    // setSleep(WIFI_PS_NONE) silently re-applied MIN_MODEM — observed on
    // hardware as "Set ps type: 1" immediately after the call.
    //
    // HONEST SCOPE: this did NOT fix the handshake timeouts. Attempts that ran
    // with PS confirmed off (type 0) still hit reason 204 on their first
    // handshake cycle, so modem sleep was not the cause. Kept because running
    // the 4-way handshake under modem sleep is wrong regardless, and because
    // the success path below wants PS off anyway for the interrupt-WDT reason
    // documented there. The fix that actually works is the 25 s window.
    esp_wifi_set_ps(WIFI_PS_NONE);
    DEBUG_WIFIF("[connectWiFiTargetWithin] power save disabled before connect");

    DEBUG_WIFIF("[connectWiFiTargetWithin] Calling esp_wifi_connect()...");
    err = esp_wifi_connect();
    DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_connect() returned: %d (%s)", err,
                err == ESP_OK ? "ESP_OK" : "ERROR");

    // CRITICAL: Give the driver MORE time to scan channels and find the AP
    // The ESP32 needs time to scan for the SSID beacon
    delay(500);  // Increased from 100ms to 500ms
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi status 500ms after connect(): %s (%d)",
                wifiStatusToString(WiFi.status()), WiFi.status());

    unsigned long start = millis();
    int statusCheckCount = 0;
    wl_status_t lastStatus = WiFi.status();
    DEBUG_WIFIF("[connectWiFiTargetWithin] Initial WiFi status after esp_wifi_connect(): %s (%d)",
                wifiStatusToString(lastStatus), lastStatus);

    // Track if we hit the IDLE bug (status STAYS in IDLE for too long)
    bool hitIdleBug = false;
    unsigned long firstIdleTime = 0;  // When we first saw IDLE status
    // First time the driver reported that no AP carries this SSID.
    bool noSsidSeen = false;
    unsigned long noSsidSinceMs = 0;

    // The per-attempt window stays whole for a link that is associating or
    // handshaking; only the request's deadline may cut it short.
    while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs && !bounds.expired()) {
      delay(200);
      statusCheckCount++;

      wl_status_t currentStatus = WiFi.status();

      // NO_SSID_AVAIL means a scan completed without finding the SSID. Give the
      // driver one more scan cycle, then move on instead of waiting out the
      // window; a wrong password reports differently and keeps the full window.
      if (currentStatus == WL_NO_SSID_AVAIL) {
        if (!noSsidSeen) {
          noSsidSeen = true;
          noSsidSinceMs = millis();
        } else if (millis() - noSsidSinceMs >= kWifiNoSsidGraceMs) {
          DEBUG_WIFIF("[connectWiFiTargetWithin] SSID not found; ending attempt after %lums grace",
                      millis() - noSsidSinceMs);
          break;
        }
      }

      // Track IDLE status timing
      if (currentStatus == WL_IDLE_STATUS) {
        if (firstIdleTime == 0) {
          firstIdleTime = millis();
          DEBUG_WIFIF("[connectWiFiTargetWithin] First IDLE status seen at %lums", millis() - start);
        }
      } else {
        // If we leave IDLE, reset the timer (this is normal during scanning)
        firstIdleTime = 0;
      }

      // CRITICAL: Detect ESP32 WiFi IDLE bug
      // Only trigger if status STAYS in IDLE for 3+ seconds (not just transitions through it)
      if (currentStatus == WL_IDLE_STATUS && firstIdleTime > 0 && (millis() - firstIdleTime) > 3000 && !hitIdleBug) {
        hitIdleBug = true;
        DEBUG_WIFIF("[connectWiFiTargetWithin] ⚠ ESP32 IDLE BUG DETECTED - stuck in IDLE for %lums",
                    millis() - firstIdleTime);

        if (espnowHoldsRadio) {
          // Cannot nuke the driver: ESP-NOW is registered against it, so
          // esp_wifi_deinit() would wedge the mesh (left registered against a
          // destroyed driver). Fall back to a soft retry on the live driver.
          DEBUG_WIFIF("[connectWiFiTargetWithin] IDLE bug with ESP-NOW up — skipping deinit, soft-retrying connect");
          esp_wifi_disconnect();
          delay(50);
          esp_wifi_connect();
          delay(500);
          start = millis();
          statusCheckCount = 0;
        } else {
          // NUCLEAR OPTION: Complete WiFi deinit/reinit
          DEBUG_WIFIF("[connectWiFiTargetWithin] Doing COMPLETE WiFi deinit/reinit...");

          esp_wifi_disconnect();
          delay(50);
          esp_wifi_stop();
          delay(50);
          esp_wifi_deinit();  // Complete deinit
          delay(500);         // Wait for full cleanup

          DEBUG_WIFIF("[connectWiFiTargetWithin] Re-initializing WiFi subsystem...");
          wifi_init_config_t cfg = makeArduinoCompatibleWifiInitConfig();
          err = esp_wifi_init(&cfg);
          DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_init() returned: %d", err);
          if (err != ESP_OK) {
            ERROR_WIFIF("[connectWiFiTargetWithin] WiFi recovery init failed: %s (%d)",
                        esp_err_to_name(err), (int)err);
            break;
          }

          err = esp_wifi_set_mode(WIFI_MODE_STA);
          DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_set_mode(STA) returned: %d", err);

          err = esp_wifi_start();
          DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_start() returned: %d", err);
          delay(200);

          // Reconfigure credentials
          err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
          DEBUG_WIFIF("[connectWiFiTargetWithin] esp_wifi_set_config() returned: %d", err);

          // Try connecting again
          err = esp_wifi_connect();
          DEBUG_WIFIF("[connectWiFiTargetWithin] Retry esp_wifi_connect() returned: %d", err);
          delay(500);

          // Reset the timer so we get full timeout for the retry
          start = millis();
          statusCheckCount = 0;
        }
      }

      // Log every 2 seconds OR when status changes
      if (statusCheckCount % 10 == 0 || currentStatus != lastStatus) {
        DEBUG_WIFIF("[connectWiFiTargetWithin] Status: %s (%d), elapsed=%lums",
                    wifiStatusToString(currentStatus), currentStatus, millis() - start);
        lastStatus = currentStatus;
      }
      // Ctrl-C or a lone Esc cancels; an arrow or function key (Esc '[' or
      // Esc 'O' within kWifiConsoleEscapeWaitMs) does not. Only a request that
      // owns the console reads it (see wifiConsoleCancelApplies); otherwise the
      // main loop is the console's reader and a keystroke there is a command.
      // Other keys typed here, escape sequences included, reach the CLI
      // afterwards (wifiConsoleTypeaheadPop).
      if (bounds.consoleCancels && wifiConsoleCancelKeyPressed()) {
        DEBUG_WIFIF("[connectWiFiTargetWithin] Connection cancelled by user");
        gWifiUserCancelled = true;  // Set global flag for multi-attempt cancellation
        // Stop the driver's own join as well (the radio guard is held here),
        // or it may still associate after the "cancelled" line.
        esp_wifi_disconnect();
        broadcastOutput("*** WiFi connection cancelled by user ***");
        return false;  // connection cancelled
      }
      if (wifiConnectSuperseded(bounds)) {
        DEBUG_WIFIF("[connectWiFiTargetWithin] Background connect superseded by a WiFi command");
        superseded = true;
        break;
      }
      // progress dots omitted from unified output to reduce noise
    }

    if (superseded) break;

    if (WiFi.status() == WL_CONNECTED) {
      DEBUG_WIFIF("[connectWiFiTargetWithin] SUCCESS! Connected to '%s', IP=%s",
                  nw.ssid.c_str(), WiFi.localIP().toString().c_str());
      // Disable WiFi power save. WIFI_PS_MODEM (default) wakes/sleeps the modem
      // via periph_module_enable/disable, which acquires periph_spinlock. If I2C
      // error recovery simultaneously holds I2C_ENTER_CRITICAL on Core 0 waiting
      // for periph_spinlock, Core 0 spins with interrupts disabled and trips the
      // interrupt WDT. WIFI_PS_NONE eliminates this contention.
      esp_wifi_set_ps(WIFI_PS_NONE);
      BROADCAST_PRINTF("WiFi connected: %s", WiFi.localIP().toString().c_str());
      logSystemEvent("WIFI", "connected to '%s' (%s)",
                     nw.ssid.c_str(), WiFi.localIP().toString().c_str());
      // wifi_connected is posted from the GOT_IP edge (wifiEventLogger), which
      // this join also raised; posting here too would double it.
      // Nothing about the saved network changes with a connection, so nothing
      // is written here. (Until 2026-11-22 each join stamped the entry with
      // `lastConnected`, the uptime in ms, which no code read and which meant
      // nothing after a restart, and rewrote settings.json for it.)
      radioGuard.release();
      return true;
    }

    wl_status_t finalStatus = WiFi.status();
    WARN_WIFIF("Connection FAILED after %lums, final status=%s (%d)",
               millis() - start, wifiStatusToString(finalStatus), finalStatus);

    // Bail out early on "driver dead" statuses: WL_STOPPED (254,
    // driver explicitly stopped) and WL_NO_SHIELD (255, WiFi class
    // not initialised). Retrying just spins the same 12 s timeout
    // and ramps heap pressure — the next attempt's deinit/reinit
    // can hit malloc-buffer-fail when BLE is also active. Caller
    // should re-arm WiFi.mode(WIFI_STA) and try again from scratch.
    if (finalStatus == WL_STOPPED || finalStatus == WL_NO_SHIELD) {
      WARN_WIFIF("WiFi driver not running (status=%d) — aborting retry loop",
                 finalStatus);
      break;
    }

    // Stop the driver from auto-retrying with bad credentials.
    // disconnect(false) keeps the station driver up so the next
    // attempt's esp_wifi_connect fires against a live stack;
    // disconnect(true) used to set WIFI_OFF here, which made the
    // next attempt's WiFi.status() report WL_STOPPED for the full
    // 12 s timeout (same heap-exhaustion path as above).
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK) {
      WiFi.disconnect(false);
    } else {
      DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi already deinitialized, skipping disconnect");
    }

    // Additional diagnostics
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi diagnostics: RSSI=%ld, Channel=%ld",
                (long)WiFi.RSSI(), (long)WiFi.channel());

    // Check WiFi driver state
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi mode at failure: %d", WiFi.getMode());
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi isConnected(): %s", WiFi.isConnected() ? "true" : "false");
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi SSID(): '%s'", WiFi.SSID().c_str());

  }

  // All attempts exhausted - ensure WiFi is left in a usable state
  // If IDLE bug recovery deinitialized WiFi, reinitialize it so other commands work
  DEBUG_WIFIF("[connectWiFiTargetWithin] All attempts failed, ensuring WiFi is in usable state");
  
  // Check if WiFi is deinitialized and reinit if needed
  wifi_mode_t mode;
  if (esp_wifi_get_mode(&mode) != ESP_OK) {
    DEBUG_WIFIF("[connectWiFiTargetWithin] WiFi was deinitialized, reinitializing...");
    wifi_init_config_t cfg = makeArduinoCompatibleWifiInitConfig();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
      ERROR_WIFIF("[connectWiFiTargetWithin] Final WiFi repair init failed: %s (%d)",
                  esp_err_to_name(err), (int)err);
    } else {
      err = esp_wifi_set_mode(WIFI_MODE_STA);
      DEBUG_WIFIF("[connectWiFiTargetWithin] Final repair set_mode returned: %d", err);
      if (err == ESP_OK) {
        err = esp_wifi_start();
        DEBUG_WIFIF("[connectWiFiTargetWithin] Final repair start returned: %d", err);
        if (err == ESP_OK) delay(100);
      }
    }
  }

  if (superseded) {
    radioGuard.release();
    return false;
  }

  if (showPriority) {
    BROADCAST_PRINTF("Failed connecting to '%s' after %d attempts - WiFi status: %d",
                     nw.ssid.c_str(), kMaxWifiAttempts, WiFi.status());
  } else {
    broadcastOutput("Connection failed after 3 attempts.");
  }
  {
    char det[32];
    snprintf(det, sizeof(det), "%d attempts, status=%d", kMaxWifiAttempts, (int)WiFi.status());
    systemEventPost(SYSEVT_WIFI_CONNECT_FAILED, nw.ssid.c_str(), det);
  }
  radioGuard.release();
  return false;
}

// Connect to a saved network by SSID.
bool connectWifiSsid(const String& ssid, unsigned long timeoutMs) {
  WifiConnectionTarget network;
  if (!wifiNetworkConnectionBySsid(ssid, network)) return false;
  return connectWifiTarget(network, timeoutMs, false);
}

// ============================================================================
// HTTP Server and NTP Commands
// ============================================================================

const char* cmd_ntpsync(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // Allow any authenticated user to sync NTP
  if (!WiFi.isConnected()) return "Error: WiFi not connected. Run openwifi, then ntpsync.";
  NtpSyncOutcome outcome = NtpSyncOutcome::Failed;
  bool ok = syncNtpAndResolve(&outcome);
  if (!ok) {
    cliHint("NTP needs an internet connection - check 'wifistatus' and connect with 'openwifi' if offline");
    return "Error: No NTP reply and no other time source. "
           "Check internet access and UDP port 123, then run ntpsync again.";
  }
  // No server reply is a failed sync, whatever kept the clock usable.
  const NtpRuntimeStatus runtime = getNtpRuntimeStatus();
  switch (outcome) {
    case NtpSyncOutcome::Reply:       return "NTP sync complete (server replied)";
    case NtpSyncOutcome::KeptPrior:
      return runtime.clientArmed
                 ? "Error: No NTP reply within the wait window. The clock kept its time and "
                   "the SNTP client keeps trying; check ntpstatus later."
                 : "Error: No NTP reply within the wait window. The clock kept its time; "
                   "check internet access and run ntpsync again.";
    case NtpSyncOutcome::RtcFallback:
      return runtime.clientArmed
                 ? "Error: No NTP reply within the wait window. Time was taken from the RTC and "
                   "the SNTP client keeps trying; check ntpstatus later."
                 : "Error: No NTP reply within the wait window. Time was taken from the RTC; "
                   "check internet access and run ntpsync again.";
    default:                          return "NTP sync complete";
  }
}

const char* cmd_ntpstatus(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  const NtpRuntimeStatus runtime = getNtpRuntimeStatus();

  char backupServers[64];
#if CONFIG_LWIP_SNTP_MAX_SERVERS >= 3
  strlcpy(backupServers, "time.google.com, time.cloudflare.com", sizeof(backupServers));
#elif CONFIG_LWIP_SNTP_MAX_SERVERS == 2
  strlcpy(backupServers, "time.google.com", sizeof(backupServers));
#else
  strlcpy(backupServers, "disabled in this build", sizeof(backupServers));
#endif

  // Shared tz label (the hand-rolled "UTC%+d:%02d" here lost the sign for
  // negative sub-hour offsets: -30 min printed as UTC+0:30).
  char tzStr[16];
  Clock::formatTzOffsetLabel(time(nullptr), tzStr, sizeof(tzStr));
  // The rule in effect; a stored text that does not parse is named as such.
  char zoneText[clockcore::kTzRuleMax + 1];
  Clock::timeZoneText(zoneText, sizeof(zoneText));
  char refusedZone[clockcore::kTzRuleMax + 2];
  char zoneNote[clockcore::kTzRuleMax + 64] = "";
  if (Clock::timeZoneRefused(refusedZone, sizeof(refusedZone))) {
    snprintf(zoneNote, sizeof(zoneNote), "; the stored '%s' is not a rule, UTC is in use", refusedZone);
  }

  // Current time via the one validity vocabulary — the old getLocalTime(10)
  // call busy-waited up to 10 ms re-checking a clock that doesn't change.
  time_t now = time(nullptr);
  char timeStr[32] = "Not synced";
  if (Clock::isValidEpoch(now)) {
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    strftime(timeStr, sizeof(timeStr), "%Y-%m-%d %H:%M:%S", &timeinfo);
  }

  char lastReplyStr[72] = "none this boot";
  if (runtime.replyCount > 0) {
    time_t replyTime = static_cast<time_t>(runtime.lastReplyEpoch);
    char replyWall[32] = "time unavailable";
    struct tm replyInfo;
    if (Clock::isValidEpoch(replyTime) && localtime_r(&replyTime, &replyInfo)) {
      strftime(replyWall, sizeof(replyWall), "%Y-%m-%d %H:%M:%S", &replyInfo);
    }
    snprintf(lastReplyStr, sizeof(lastReplyStr), "%s (%llus ago)",
             replyWall,
             static_cast<unsigned long long>(runtime.lastReplyAgeMs / 1000ULL));
  }

  snprintf(getDebugBuffer(), 1024,
    "NTP Status:\n"
    "  Primary server : %s\n"
    "  Backup servers : %s\n"
    "  Time zone      : %s (%s now%s)\n"
    "  Current time   : %s\n"
    "  Time source    : %s\n"
    "  SNTP client    : %s\n"
    "  NTP replies    : %lu this boot\n"
    "  Last NTP reply : %s\n"
    "  Foreground timeouts: %lu\n"
    "  Late replies   : %lu\n"
    "  Late-reply watch: %s\n"
    "  Clock marker   : %s\n"
    "  Boot anchor ID : %lu\n"
    "  Boot counter   : %lu\n"
    "  WiFi           : %s",
    gSettings.ntpServer.c_str(),
    backupServers,
    zoneText, tzStr, zoneNote,
    timeStr,
    Clock::syncSourceKeyNow(),
    runtime.clientArmed ? "armed" : "stopped",
    static_cast<unsigned long>(runtime.replyCount),
    lastReplyStr,
    static_cast<unsigned long>(runtime.foregroundTimeoutCount),
    static_cast<unsigned long>(runtime.lateReplyCount),
    runtime.awaitingLateReply ? "armed" : "not armed",
    gTimeSyncedMarkerWritten ? "written" : "not written",
    (unsigned long)gNtpAnchorId,
    (unsigned long)gBootCounter,
    WiFi.isConnected() ? WiFi.localIP().toString().c_str() : "not connected"
  );
  return getDebugBuffer();
}

#if ENABLE_HTTP_SERVER
// `closehttp` since the last `openhttp`: a later WiFi join leaves the server
// off (wifiReconcileNetworkServicesJob). Only these two commands change it;
// closewifi stopping the server does not. Read and written on cmd_exec only.
static bool sHttpUserClosed = false;

const char* cmd_httpstart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // The user wants the server again: later joins may start it.
  sHttpUserClosed = false;

  if (!WiFi.isConnected()) {
    cliHint("to connect, run 'openwifi'; check the result with 'wifistatus'");
    return "Error: WiFi not connected. Connect to WiFi before starting HTTP server.";
  }

  if (server != NULL) {
    return gServerIsHttps
        ? "Error: HTTPS server is already running. Stop it first with 'closehttp' to restart it."
        : "Error: HTTP server is already running. Stop it first with 'closehttp' to restart it.";
  }

  startHttpServer();
  
  // Check if server started successfully
  if (server != NULL) {
    if (!gServerIsHttps) return "HTTP server started";
    return webHttpsRedirectRunning()
        ? "HTTPS server started (port 80 redirects to it)"
        : "HTTPS server started on port 443. Warning: the port 80 redirect did not start, so http:// addresses get no answer.";
  }
  // HTTPS on but not startable: the server stays off rather than serving plain HTTP.
  if (const char* why = webServerStartFailure()) {
    if (!ensureDebugBuffer()) return "Error: HTTPS could not start; the web UI is off";
    snprintf(getDebugBuffer(), 1024,
             "Error: HTTPS could not start (%s); the web UI is off. "
             "Run 'certgen' then 'openhttp', or 'httpsenabled 0' then 'openhttp'.", why);
    return getDebugBuffer();
  }
  return "Error: Failed to start HTTP server";
}

const char* cmd_httpstop(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  // Off until openhttp: a later WiFi join does not start it again.
  sHttpUserClosed = true;

  if (server == NULL) {
    return "Error: HTTP server is not running. Start it with 'openhttp'.";
  }

  bool wasHttps = gServerIsHttps;
  // Clears the handle, the HTTPS flag, the web output lane and posts the
  // stopped event. Defers rather than deadlocking if a request is in flight.
  if (!httpServerStopSafe()) {
    return "[HTTP] Server stopping — deferred past an in-flight request";
  }

  return wasHttps ? "[HTTPS] Server stopped successfully" : "[HTTP] Server stopped successfully";
}

const char* cmd_httpstatus(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (argWantsJson(argsInput)) {
    const bool running = (server != NULL);
    snprintf(getDebugBuffer(), 1024,
             "{\"schema\":1,\"running\":%s,\"https\":%s,\"port\":%d}",
             running ? "true" : "false",
             gServerIsHttps ? "true" : "false",
             running ? (gServerIsHttps ? 443 : 80) : 0);
    return getDebugBuffer();
  }

  if (server != NULL) {
    return gServerIsHttps ? "HTTPS server: RUNNING (port 443)" : "HTTP server: RUNNING (port 80)";
  } else {
    return "HTTP server: STOPPED";
  }
}

#endif

#if ENABLE_HTTPS
const char* cmd_certinfo(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  if (!VFS::existsGuarded(HW1_HTTPS_CERT_PATH, VFS::systemAuth(VFS::Scopes::CERTS, "wifi.cert.info"))) {
    return "Error: No certificate found at " HW1_HTTPS_CERT_PATH;
  }

  File f = VFS::openGuarded(HW1_HTTPS_CERT_PATH, "r", VFS::systemAuth(VFS::Scopes::CERTS, "wifi.cert.info"));
  if (!f) return "Error: Cannot open certificate file";
  String certPem = f.readString();
  f.close();

  mbedtls_x509_crt crt;
  mbedtls_x509_crt_init(&crt);

  int ret = mbedtls_x509_crt_parse(&crt, (const unsigned char*)certPem.c_str(), certPem.length() + 1);
  if (ret != 0) {
    mbedtls_x509_crt_free(&crt);
    snprintf(gDebugBuffer, 1024, "Error: Failed to parse certificate (mbedTLS error -0x%04X)", (unsigned)-ret);
    return gDebugBuffer;
  }

  char subBuf[128], issBuf[128];
  mbedtls_x509_dn_gets(subBuf, sizeof(subBuf), &crt.subject);
  mbedtls_x509_dn_gets(issBuf, sizeof(issBuf), &crt.issuer);

  const char* keyType = mbedtls_pk_get_name(&crt.pk);
  size_t keyBits = mbedtls_pk_get_bitlen(&crt.pk);
  bool selfSigned = (strcmp(subBuf, issBuf) == 0);

  // Calculate days until expiry
  const char* expiryStatus;
  char expiryBuf[64];
  time_t now = time(NULL);
  if (!Clock::isValidEpoch(now)) {  // System_Clock owns "is the clock set"
    expiryStatus = "unknown (time not set)";
  } else {
    // An X.509 validity time is UTC. (mktime read it as local time, so the
    // expiry was off by the timezone offset.)
    const time_t expTime = (time_t)clockcore::epochFromCivilUtc(
        crt.valid_to.year, crt.valid_to.mon, crt.valid_to.day,
        crt.valid_to.hour, crt.valid_to.min, crt.valid_to.sec);
    if (expTime <= now) {
      expiryStatus = "EXPIRED";
    } else {
      int daysLeft = (int)((expTime - now) / 86400);
      snprintf(expiryBuf, sizeof(expiryBuf), "%d days remaining", daysLeft);
      expiryStatus = expiryBuf;
    }
  }

  snprintf(gDebugBuffer, 1024,
    "HTTPS Certificate:\n"
    "  Subject: %s\n"
    "  Issuer:  %s%s\n"
    "  Key:     %s (%zu bits)\n"
    "  Valid:   %04d-%02d-%02d to %04d-%02d-%02d\n"
    "  Expiry:  %s",
    subBuf,
    issBuf, selfSigned ? " (self-signed)" : "",
    keyType, keyBits,
    crt.valid_from.year, crt.valid_from.mon, crt.valid_from.day,
    crt.valid_to.year, crt.valid_to.mon, crt.valid_to.day,
    expiryStatus);

  mbedtls_x509_crt_free(&crt);
  return gDebugBuffer;
}

const char* cmd_certgen(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  // Parse key type: default ECDSA P-256, optional "rsa" for RSA-2048
  String arg = argsInput;
  arg.trim();
  if (arg.length() && !arg.equalsIgnoreCase("rsa")) {
    return "Error: Unknown key type. Use certgen or certgen rsa.";
  }
  bool useRsa = (arg.equalsIgnoreCase("rsa"));

  if (useRsa) {
    broadcastOutput("Generating RSA-2048 key pair... this may take 30-60 seconds");
  } else {
    broadcastOutput("Generating ECDSA P-256 key pair...");
  }

  // PSRAM-allocate all mbedTLS contexts to avoid stack overflow in cmd_exec (18KB stack)
  // mbedtls_entropy_context alone is ~1KB, plus ctr_drbg + x509write_cert + internal call depth
  // Use PSRAM instead of DRAM to preserve precious internal RAM
  int ret = 0;
  mbedtls_pk_context* key = (mbedtls_pk_context*)ps_alloc(sizeof(mbedtls_pk_context), AllocPref::RequirePsram, "wifi.cert.key");
  mbedtls_x509write_cert* crt = (mbedtls_x509write_cert*)ps_alloc(sizeof(mbedtls_x509write_cert), AllocPref::RequirePsram, "wifi.cert.crt");
  mbedtls_entropy_context* entropy = (mbedtls_entropy_context*)ps_alloc(sizeof(mbedtls_entropy_context), AllocPref::RequirePsram, "wifi.cert.entropy");
  mbedtls_ctr_drbg_context* ctr_drbg = (mbedtls_ctr_drbg_context*)ps_alloc(sizeof(mbedtls_ctr_drbg_context), AllocPref::RequirePsram, "wifi.cert.drbg");
  unsigned char* certPem = NULL;
  unsigned char* keyPem = NULL;
  bool fixedWindow = true;

  if (!key || !crt || !entropy || !ctr_drbg) {
    heap_caps_free(key); heap_caps_free(crt); heap_caps_free(entropy); heap_caps_free(ctr_drbg);
    snprintf(gDebugBuffer, 1024, "Error: Failed to allocate mbedTLS contexts in PSRAM");
    return gDebugBuffer;
  }

  mbedtls_pk_init(key);
  mbedtls_x509write_crt_init(crt);
  mbedtls_entropy_init(entropy);
  mbedtls_ctr_drbg_init(ctr_drbg);

  // Seed RNG
  ret = mbedtls_ctr_drbg_seed(ctr_drbg, mbedtls_entropy_func, entropy,
                                (const unsigned char*)"hwone_certgen", 13);
  if (ret != 0) {
    snprintf(gDebugBuffer, 1024, "Error: RNG seed failed (mbedTLS -0x%04X)", (unsigned)-ret);
    goto cleanup;
  }

  if (useRsa) {
    // Generate RSA 2048-bit key pair
    ret = mbedtls_pk_setup(key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: RSA PK setup failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
    ret = mbedtls_rsa_gen_key(mbedtls_pk_rsa(*key), mbedtls_ctr_drbg_random, ctr_drbg, 2048, 65537);
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: RSA keygen failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
  } else {
    // Generate ECDSA P-256 key pair (much faster than RSA)
    ret = mbedtls_pk_setup(key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY));
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: EC PK setup failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
    ret = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(*key),
                               mbedtls_ctr_drbg_random, ctr_drbg);
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: EC keygen failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
  }

  broadcastOutput("Key generated. Building self-signed certificate...");

  // Configure certificate
  mbedtls_x509write_crt_set_version(crt, MBEDTLS_X509_CRT_VERSION_3);
  mbedtls_x509write_crt_set_md_alg(crt, MBEDTLS_MD_SHA256);
  mbedtls_x509write_crt_set_subject_key(crt, key);
  mbedtls_x509write_crt_set_issuer_key(crt, key);

  ret = mbedtls_x509write_crt_set_subject_name(crt, "CN=HardwareOne,O=HardwareOne");
  if (ret != 0) {
    snprintf(gDebugBuffer, 1024, "Error: set subject failed (mbedTLS -0x%04X)", (unsigned)-ret);
    goto cleanup;
  }
  ret = mbedtls_x509write_crt_set_issuer_name(crt, "CN=HardwareOne,O=HardwareOne");
  if (ret != 0) {
    snprintf(gDebugBuffer, 1024, "Error: set issuer failed (mbedTLS -0x%04X)", (unsigned)-ret);
    goto cleanup;
  }

  // Random serial number
  {
    unsigned char serial[8];
    mbedtls_ctr_drbg_random(ctr_drbg, serial, sizeof(serial));
    serial[0] &= 0x7F;  // Ensure positive per X.509
    ret = mbedtls_x509write_crt_set_serial_raw(crt, serial, sizeof(serial));
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: set serial failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
  }

  // Validity: 10 years from now when a local source set the clock this boot
  // (RTC, timeset, CM5). Otherwise the fixed window from 2024-03-01: SNTP is
  // unauthenticated (an on-path attacker at first setup could date the
  // certificate into the future), and a clock carried over a restart or taken
  // from the mesh or the ring is not vouched for. The source is read after
  // the time, so a step between the two reads falls back too.
  {
    time_t now = time(NULL);
    const Clock::SyncSource src = Clock::syncSource();
    fixedWindow = !Clock::isValidEpoch(now) ||
                  (src != Clock::SYNC_RTC && src != Clock::SYNC_MANUAL && src != Clock::SYNC_CM5);
    if (fixedWindow) now = 1709251200;
    struct tm tmStart, tmEnd;
    time_t expiry = now + (3650LL * 86400);
    gmtime_r(&now, &tmStart);
    gmtime_r(&expiry, &tmEnd);
    char notBefore[16], notAfter[16];
    strftime(notBefore, sizeof(notBefore), "%Y%m%d%H%M%S", &tmStart);
    strftime(notAfter, sizeof(notAfter), "%Y%m%d%H%M%S", &tmEnd);
    ret = mbedtls_x509write_crt_set_validity(crt, notBefore, notAfter);
    if (ret != 0) {
      snprintf(gDebugBuffer, 1024, "Error: set validity failed (mbedTLS -0x%04X)", (unsigned)-ret);
      goto cleanup;
    }
  }

  // Extensions
  mbedtls_x509write_crt_set_basic_constraints(crt, 0, -1);
  mbedtls_x509write_crt_set_subject_key_identifier(crt);
  mbedtls_x509write_crt_set_authority_key_identifier(crt);

  // Write certificate and key to PEM format (PSRAM-allocated)
  certPem = (unsigned char*)ps_alloc(4096, AllocPref::RequirePsram, "wifi.cert.pem");
  keyPem = (unsigned char*)ps_alloc(4096, AllocPref::RequirePsram, "wifi.key.pem");
  if (!certPem || !keyPem) {
    snprintf(gDebugBuffer, 1024, "Error: Failed to allocate PEM buffers in PSRAM");
    goto cleanup;
  }

  ret = mbedtls_x509write_crt_pem(crt, certPem, 4096, mbedtls_ctr_drbg_random, ctr_drbg);
  if (ret != 0) {
    snprintf(gDebugBuffer, 1024, "Error: write cert PEM failed (mbedTLS -0x%04X)", (unsigned)-ret);
    goto cleanup;
  }

  ret = mbedtls_pk_write_key_pem(key, keyPem, 4096);
  if (ret != 0) {
    snprintf(gDebugBuffer, 1024, "Error: write key PEM failed (mbedTLS -0x%04X)", (unsigned)-ret);
    goto cleanup;
  }

  // Save to filesystem
  {
    FsLockGuard fsGuard("wifi.cert.generate");
    // /system is created at boot (fs.init.mkdirs); only ensure the certs dir.
    if (!VFS::existsGuarded("/system/certs", VFS::systemAuth(VFS::Scopes::CERTS, "wifi.cert.gen"))) VFS::mkdirGuarded("/system/certs", VFS::systemAuth(VFS::Scopes::CERTS, "wifi.cert.gen"));

    // Stage both files as checked temps (writeText verifies the byte count and
    // size) before replacing either, so a full filesystem or a short write
    // leaves the previous key and certificate in place as a matching pair.
    // Only a failed second rename can leave a new key beside the old
    // certificate. HTTPS start refuses a pair that does not match
    // (webLoadHttpsCertPair), so the web server then stays off (no HTTP
    // fallback) until certgen succeeds or httpsEnabled is set to 0.
    const AuthContext certAuth = VFS::systemAuth(VFS::Scopes::CERTS, "wifi.cert.gen");
    const String keyPath = HW1_HTTPS_KEY_PATH;
    const String certPath = HW1_HTTPS_CERT_PATH;
    const String keyTmp = HW1_HTTPS_KEY_PATH ".tmp";
    const String certTmp = HW1_HTTPS_CERT_PATH ".tmp";
    const size_t keyLen = strnlen((const char*)keyPem, 4096);
    const size_t certLen = strnlen((const char*)certPem, 4096);
    String keyText;
    String certText;
    const bool staged = keyText.concat((const char*)keyPem, (unsigned int)keyLen) &&
                        certText.concat((const char*)certPem, (unsigned int)certLen) &&
                        writeText(keyTmp.c_str(), keyText, certAuth) &&
                        writeText(certTmp.c_str(), certText, certAuth);
    // The String holds the private key in plain text; wipe it before it is freed.
    if (keyText.length()) mbedtls_platform_zeroize(keyText.begin(), keyText.length());
    if (!staged || !VFS::renameGuarded(keyTmp, keyPath, certAuth)) {
      VFS::removeGuarded(keyTmp, certAuth);
      VFS::removeGuarded(certTmp, certAuth);
      snprintf(gDebugBuffer, 1024,
               "Error: Cannot save the new key and certificate (filesystem full?); previous key and certificate kept");
      goto cleanup;
    }
    if (!VFS::renameGuarded(certTmp, certPath, certAuth)) {
      VFS::removeGuarded(certTmp, certAuth);
      snprintf(gDebugBuffer, 1024,
               "Error: New key saved but the certificate could not be moved into place, so they no longer match. "
               "With httpsenabled 1 the web UI stays off at its next start until certgen succeeds "
               "(or set httpsenabled 0).");
      goto cleanup;
    }
  }

  snprintf(gDebugBuffer, 1024,
    "Self-signed %s certificate generated and saved:\n"
    "  Cert: " HW1_HTTPS_CERT_PATH "\n"
    "  Key:  " HW1_HTTPS_KEY_PATH "\n"
    "%s"
    "Run 'certinfo' to view details.\n"
    "Enable HTTPS: httpsenabled 1\n"
    "Then reboot (from the web UI), or closehttp + openhttp from serial or the OLED\n"
    "(just 'openhttp' if the web UI is off).\n"
    "Browsers warn about a self-signed certificate: accept it once per browser.",
    useRsa ? "RSA-2048" : "ECDSA P-256",
    fixedWindow ? "  Valid 2024-03-01 to 2034-02-27 (the clock source is not trusted for certificate dates)\n" : "");
  systemEventPost(SYSEVT_CERT_GENERATED, "HardwareOne", useRsa ? "RSA-2048" : "ECDSA P-256");

cleanup:
  heap_caps_free(certPem);
  // keyPem holds the private key in plain text; wipe it before it is freed.
  if (keyPem) mbedtls_platform_zeroize(keyPem, 4096);
  heap_caps_free(keyPem);
  mbedtls_x509write_crt_free(crt);
  mbedtls_pk_free(key);
  mbedtls_ctr_drbg_free(ctr_drbg);
  mbedtls_entropy_free(entropy);
  heap_caps_free(crt);
  heap_caps_free(key);
  heap_caps_free(ctr_drbg);
  heap_caps_free(entropy);
  return gDebugBuffer;
}

#else
static constexpr char kHttpsNotInBuild[] =
    "Error: HTTPS is not in this build. Rebuild with HTTPS enabled to use it.";
const char* cmd_certinfo(const String& argsInput) { (void)argsInput; RETURN_VALID_IF_VALIDATE_CSTR(); return kHttpsNotInBuild; }
const char* cmd_certgen(const String& argsInput) { (void)argsInput; RETURN_VALID_IF_VALIDATE_CSTR(); return kHttpsNotInBuild; }
#endif

#if !ENABLE_HTTP_SERVER
static constexpr char kHttpServerNotInBuild[] =
    "Error: The HTTP server is not in this build. Rebuild with the HTTP server enabled to use it.";
const char* cmd_httpstart(const String& argsInput) { (void)argsInput; RETURN_VALID_IF_VALIDATE_CSTR(); return kHttpServerNotInBuild; }
const char* cmd_httpstop(const String& argsInput) { (void)argsInput; RETURN_VALID_IF_VALIDATE_CSTR(); return kHttpServerNotInBuild; }
const char* cmd_httpstatus(const String& argsInput) { RETURN_VALID_IF_VALIDATE_CSTR(); return argWantsJson(argsInput) ? "{\"schema\":1,\"running\":false,\"compiled\":false}" : "HTTP server: DISABLED"; }
#endif

// ============================================================================
// WiFi Command Registry
// ============================================================================

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
const CommandEntry wifiCommands[] = {
  // Network Management
  { "wifistatus", "Show current WiFi connection info. (add 'json' for JSON output)", false, cmd_wifiinfo },
  { "wifilist", "List saved WiFi networks. (add 'json' for JSON output)", false, cmd_wifilist },
  { "wifiadd", "Add WiFi network: <ssid> <pass> [priority] [hidden]", true, cmd_wifiadd, "Usage: wifiadd <ssid> <pass> [priority] [hidden0|1]" },
  { "wifirm", "Remove WiFi network: <ssid>", true, cmd_wifirm, "Usage: wifirm <ssid>" },
  { "wifirmid", "Remove a saved WiFi entry by its saved id (ids come from a screen's saved list and are valid for this boot only).", true, cmd_wifirmid, "Usage: wifirmid <saved-id>" },
  { "wifipromote", "Promote WiFi to top priority: <ssid> [newPriority]", true, cmd_wifipromote, "Usage: wifipromote <ssid> [newPriority]" },
  
  // Connection Control — lifecycle open/close is admin-only (status/scan stay open)
  { "openwifi", "Connect to WiFi: [--best | --index <N> | --saved-id <id>] (default: best; ids come from a screen's saved list and are valid for this boot only)", true, cmd_wificonnect, "Usage: openwifi [--best | --index <1..N> | --saved-id <id>]" },
  { "closewifi", "Disconnect from WiFi (also stops HTTP server + web output to free heap).", true, cmd_closewifi },
  { "wifidisconnect", "Disconnect from the current network but keep the radio on (HTTP/web stay up).", true, cmd_wifidisconnect },
  { "radiopower", "Power the whole 2.4GHz radio on/off (airplane mode; also stops/restores ESP-NOW; runtime only, not persisted): [on|off|toggle]", true, cmd_radiopower, "Usage: radiopower [on|off|toggle]" },
  { "wifiscan", "Scan for available WiFi networks. (add 'json' for JSON output)", false, cmd_wifiscan },
  { "wifigettxpower", "Report the current WiFi TX power in dBm (read-only; set it with 'wifitxpower').", true, cmd_wifigettxpower, "Usage: wifigettxpower  (no arguments)" },
  
  // Network Services
  { "ntpsync",   "Sync time with NTP server.",               false, cmd_ntpsync },
  { "ntpstatus", "Show NTP configuration and sync state.",   false, cmd_ntpstatus },
#if ENABLE_HTTP_SERVER
  { "openhttp", "Start the web server: HTTPS on 443 with port 80 redirecting when httpsenabled is 1 (left off with an error if HTTPS cannot start), else plain HTTP.", true, cmd_httpstart },
  { "closehttp", "Stop HTTP server; it stays off across later WiFi joins until openhttp.", true, cmd_httpstop },
  { "httpstatus", "Show HTTP server status. (add 'json' for JSON output)", false, cmd_httpstatus },
#endif
  { "certinfo", "Show HTTPS certificate details.", false, cmd_certinfo },
  { "certgen", "Generate a self-signed HTTPS certificate, replacing the current one: [rsa] (default: ECDSA P-256). Used at the next web server start: reboot (from the web UI), or closehttp + openhttp from serial or the OLED.", true, cmd_certgen, "Usage: certgen [rsa]  Default: ECDSA P-256 (~1s). Use 'certgen rsa' for RSA-2048 (~30-60s).", /*requiresSuperAdmin=*/true },
};

const size_t wifiCommandsCount = sizeof(wifiCommands) / sizeof(wifiCommands[0]);

// ============================================================================
// Command Registration
// ============================================================================
// Registration handled by kCommandModules[] in System_Utils.cpp

// ============================================================================
// WiFi Lazy Initialization (similar to sensor task pattern)
// ============================================================================

// Log-only WiFi event handler: emits exactly one [EVENT][WIFI] line per lost
// association. Edge-gated via sWasConnected so driver-level retry storms of
// ARDUINO_EVENT_WIFI_STA_DISCONNECTED don't repeat the line. No reconnect
// logic here — observation only.
//
// Runs on the arduino_events task, whose stack is deliberately small — and
// whose deepest code path this handler WAS: logSystemEvent stacks a 256 B
// line buffer plus vsnprintf frames, systemEventPost a ~164 B SystemEvent
// local, which overflowed the (then 4x-undersized) stack on every
// disconnect-while-connected. So the handler only snapshots the event into a
// single-slot pending struct; wifiEventLogDrain() on the main loop does the
// heavy logging (same defer-off-the-tiny-task pattern as the BTC-task
// tapDispatcherEnqueue* fix). Single slot is enough: the sWasConnected edge
// gate yields at most one snapshot per association.
static portMUX_TYPE sWifiDiscMux = portMUX_INITIALIZER_UNLOCKED;
static bool          sWifiDiscPending = false;
static bool          sWifiConnPending = false;   // GOT_IP edge: drained like the disconnect below
static bool          sWifiConnByBoot = false;    // that join was the boot connect's (boot starts its services)
static char          sWifiConnIp[16];
static char          sWifiDiscSsid[33];
static int           sWifiDiscReason = 0;
static uint32_t      sWifiDiscConnSecs = 0;

static void wifiEventLogger(arduino_event_id_t event, arduino_event_info_t info) {
  static bool sWasConnected = false;
  static uint32_t sConnectedAtMs = 0;
  if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    sWasConnected = true;
    sConnectedAtMs = millis();
    espnowNoteWifiChannelMayHaveChanged();  // radio just moved to the AP's channel
    // Every join lands here, commanded or the driver's own auto-reconnect, so
    // this edge (not connectWifiTarget) is where wifi_connected is posted.
    const String ip = IPAddress(info.got_ip.ip_info.ip.addr).toString();
    const bool byBoot = sBackgroundConnectIsBoot.load(std::memory_order_acquire);
    portENTER_CRITICAL(&sWifiDiscMux);
    snprintf(sWifiConnIp, sizeof(sWifiConnIp), "%s", ip.c_str());
    sWifiConnPending = true;
    sWifiConnByBoot = byBoot;
    portEXIT_CRITICAL(&sWifiDiscMux);
  } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    espnowNoteWifiChannelMayHaveChanged();  // left the AP — re-pin the preferred channel offline
    sStaLastDiscMs.store(millis() | 1u, std::memory_order_release);
    if (sWasConnected) {
      sWasConnected = false;
      uint8_t len = info.wifi_sta_disconnected.ssid_len;
      if (len > 32) len = 32;
      const uint32_t connSecs = (millis() - sConnectedAtMs) / 1000;
      portENTER_CRITICAL(&sWifiDiscMux);
      memcpy(sWifiDiscSsid, info.wifi_sta_disconnected.ssid, len);
      sWifiDiscSsid[len] = '\0';
      sWifiDiscReason   = (int)info.wifi_sta_disconnected.reason;
      sWifiDiscConnSecs = connSecs;
      sWifiDiscPending  = true;
      portEXIT_CRITICAL(&sWifiDiscMux);
    }
  }
}

// Main-loop drain for the snapshot above. A disconnect during shutdown may
// never get drained (esp_restart preempts the loop) — acceptable: that
// teardown is commanded, and the reboot itself is already logged.
static void wifiRehuntNoteDropped();

// Network services for a join made after boot: NTP and HTTP autostart used to
// run only in the boot sequence, so a device that joined later (the rehunt
// after a failed boot connect, the driver's own rejoin, the radio companion's
// restore, radiopower on, openwifi) had no clock sync and no web server until
// `ntpsync` and `openhttp`. Runs on cmd_exec, in order with every openhttp and
// closehttp (boot's own openhttp included). Joins the boot connect made are
// left to boot, which starts the services for them itself.
static void wifiReconcileNetworkServicesJob(void*) {
  if (!WiFi.isConnected()) return;  // dropped again before the job ran
  // NTP: arm the client when nothing has (no reply wait; lwIP keeps polling and
  // the main loop's ntpSyncDrainTick takes the reply).
  if (!getNtpRuntimeStatus().clientArmed) setupNtp();
#if ENABLE_HTTP_SERVER
  WifiServicesInputs in;
  // As boot resolves it. The RAM-flush overlay is not one-shot: it stands for
  // the whole boot, so a later join decides the same way boot did.
  in.autostart = ramFlushResolve(RF_HTTP, gSettings.httpAutoStart);
  in.running = isHttpServerRunning();
  in.userClosed = sHttpUserClosed;
  in.bootConnectActive = sBackgroundConnectIsBoot.load(std::memory_order_acquire);
  if (!wifiServicesShouldStartHttp(in)) return;
  startHttpServer();
  if (isHttpServerRunning()) {
    BROADCAST_PRINTF("%s%s", gServerIsHttps ? "HTTPS server started. Try: https://" : "HTTP server started. Try: http://",
                     WiFi.localIP().toString().c_str());
  } else {
    broadcastOutput("Error: HTTP server did not start after the WiFi join; run 'openhttp'");
  }
#endif
}

void wifiEventLogDrain() {
  {
    char ip[sizeof(sWifiConnIp)];
    bool conn = false;
    bool byBoot = false;
    portENTER_CRITICAL(&sWifiDiscMux);
    if (sWifiConnPending) {
      memcpy(ip, sWifiConnIp, sizeof(ip));
      sWifiConnPending = false;
      byBoot = sWifiConnByBoot;
      conn = true;
    }
    portEXIT_CRITICAL(&sWifiDiscMux);
    if (conn) {
      systemEventPost(SYSEVT_WIFI_CONNECTED, ip, WiFi.SSID().c_str());
      if (!byBoot && !submitDeferredToCmdExec(wifiReconcileNetworkServicesJob, nullptr)) {
        WARN_WIFIF("[WiFi] network services not checked after the join (command executor full)");
      }
    }
  }
  char ssid[sizeof(sWifiDiscSsid)];
  int reason = 0;
  uint32_t connSecs = 0;
  portENTER_CRITICAL(&sWifiDiscMux);
  if (!sWifiDiscPending) {
    portEXIT_CRITICAL(&sWifiDiscMux);
    return;
  }
  memcpy(ssid, sWifiDiscSsid, sizeof(ssid));
  reason = sWifiDiscReason;
  connSecs = sWifiDiscConnSecs;
  sWifiDiscPending = false;
  portEXIT_CRITICAL(&sWifiDiscMux);

  const char* reasonName = WiFi.disconnectReasonName(
      static_cast<wifi_err_reason_t>(reason));
  if (!reasonName || !reasonName[0]) reasonName = "UNKNOWN";
  logSystemEvent("WIFI", "connection lost: '%s' reason=%d/%s (connected %lus)",
                 ssid, reason, reasonName, (unsigned long)connSecs);
  char det[SYSEVT_DETAIL_LEN];
  snprintf(det, sizeof(det), "reason=%d/%s (connected %lus)",
           reason, reasonName, (unsigned long)connSecs);
  systemEventPost(SYSEVT_WIFI_DISCONNECTED, ssid, det);
  // ASSOC_LEAVE is what the device's own disconnects report (wifidisconnect,
  // closewifi, a switch to another network); the driver does not retry after
  // it either. Every other reason is a link the device still wants.
  if (reason != WIFI_REASON_ASSOC_LEAVE) wifiRehuntNoteDropped();
}

// ----------------------------------------------------------------------------
// Rehunt: a lost connection the driver has not restored, or a failed connect
// of setupWifi, is followed by a hunt across every saved network (rules in
// System_WiFiRehuntPolicy.h). The hunt is a BACKGROUND connect on its own
// short-lived task: no console reads and no NTP inside it (the join's
// network-services job arms NTP when it is not running, as after a boot that
// never connected), and every Wi-Fi command supersedes it exactly as it
// supersedes the boot connect.
static WifiRehuntPolicy sRehunt;
static portMUX_TYPE sRehuntMux = portMUX_INITIALIZER_UNLOCKED;

static void wifiRehuntNoteDropped() {
  portENTER_CRITICAL(&sRehuntMux);
  sRehunt.noteDropped(millis());
  portEXIT_CRITICAL(&sRehuntMux);
}

// setupWifi's connect failed (boot, the radio companion's restore, radiopower
// on, first-time setup). Its last attempt ended in a commanded disconnect, so
// the driver does not retry; without this nothing would until `openwifi`.
static void wifiRehuntNoteConnectFailed() {
  portENTER_CRITICAL(&sRehuntMux);
  sRehunt.noteConnectFailed(millis());
  portEXIT_CRITICAL(&sRehuntMux);
}

void wifiRehuntCancel() {
  portENTER_CRITICAL(&sRehuntMux);
  sRehunt.clear();
  portEXIT_CRITICAL(&sRehuntMux);
}

// A lost connection the device is still trying to get back (waiting for or
// running a hunt). wifidisconnect reports stopping it.
static bool wifiRehuntWanted() {
  portENTER_CRITICAL(&sRehuntMux);
  const bool wanted = sRehunt.wanted || sRehunt.hunting;
  portEXIT_CRITICAL(&sRehuntMux);
  return wanted;
}

static void wifiRehuntTask(void*) {
  {
    // A new task starts without the main task's SYSTEM identity.
    SYSTEM_IDENTITY_SCOPE("wifi.rehunt");
    // The driver may have rejoined between the poll and this task's first run.
    bool connected = WiFi.isConnected();
    bool hunted = false;
    if (!connected && !wifiBackgroundConnectSuperseded()) {
      hunted = true;
      connected = connectToBestWifiNetwork(WifiRehuntPolicy::kHuntBudgetMs,
                                           WifiConnectOrigin::BACKGROUND);
    }
    const bool superseded = wifiBackgroundConnectSuperseded();
    wifiBackgroundConnectReserve(false);
    portENTER_CRITICAL(&sRehuntMux);
    sRehunt.huntEnded(connected, superseded, millis());
    const uint8_t failed = sRehunt.failures;
    const uint32_t nextMs = sRehunt.waitMs();
    portEXIT_CRITICAL(&sRehuntMux);
    if (connected && hunted) {
      logSystemEvent("WIFI", "back online on '%s' after a hunt across the saved networks",
                     WiFi.SSID().c_str());
    } else if (!connected && !superseded && failed == 1) {
      // Once per outage: later hunts fail quietly so a long outage does not
      // fill the event log.
      logSystemEvent("WIFI", "no saved network in reach; hunting again in %lu s, then every %lu s at most",
                     (unsigned long)(nextMs / 1000),
                     (unsigned long)(WifiRehuntPolicy::kGapMs[2] / 1000));
    }
  }
  const UBaseType_t freeBytes = uxTaskGetStackHighWaterMark(nullptr);
  if (freeBytes < 1024) {
    WARN_SYSTEMF("[STACK] wifi_rehunt: only %lu of %lu bytes never used",
                 (unsigned long)freeBytes, (unsigned long)WIFI_REHUNT_STACK_WORDS);
  }
  vTaskDelete(nullptr);
}

void wifiRehuntPoll() {
  static uint32_t sLastPollMs = 0;
  if (uint32_t(loopLapMs() - sLastPollMs) < 1000) return;
  sLastPollMs = loopLapMs();
  // A fresh read: the policy compares it with its own stamp, which the hunt
  // task writes when it ends and may have written after this lap began.
  const uint32_t now = millis();

  portENTER_CRITICAL(&sRehuntMux);
  const bool waiting = sRehunt.wanted && !sRehunt.hunting;
  portEXIT_CRITICAL(&sRehuntMux);
  if (!waiting) return;

  WifiRehuntPolicy::Inputs in;
  in.connected = WiFi.isConnected();
  // The same reading of "wants to reconnect" as the radio status line; the
  // settings are checked too because closing Wi-Fi only clears the runtime flag.
  in.armed = gSettings.wifiAutoReconnect &&
             sWifiInitialized.load() && WiFi.getAutoReconnect();
  // Not while a boot connect or a commanded connect has the radio, and not
  // while the P4's radio companion is away (its restore reconnects by itself).
  // A mesh worker talking to its master keeps the radio on the master's
  // channel: the hunt would pull it away (owner rule 2026-11-19). `openwifi`
  // is a command and still scans.
  in.held = wifiBackgroundConnectActive() || sCoexConnectDepth.load() != 0 ||
            !radioCompanionOnline() || espnowWorkerHoldsWifiRetry();
  in.savedCount = wifiNetworkCount();

  portENTER_CRITICAL(&sRehuntMux);
  const bool start = sRehunt.poll(in, now);
  const bool first = sRehunt.failures == 0;
  portEXIT_CRITICAL(&sRehuntMux);
  if (!start) return;

  if (first) {
    logSystemEvent("WIFI", "still offline after %lu s; trying all %d saved networks",
                   (unsigned long)(WifiRehuntPolicy::kFirstDelayMs / 1000), in.savedCount);
  }
  // Reserved before the task exists, so a command that arrives first still
  // supersedes the hunt.
  wifiBackgroundConnectReserve(true);
  if (xTaskCreateLogged(wifiRehuntTask, "wifi_rehunt", WIFI_REHUNT_STACK_WORDS, nullptr,
                        TASK_PRIORITY_LOW, nullptr, "wifi rehunt", PRO_CORE) != pdPASS) {
    wifiBackgroundConnectReserve(false);
    portENTER_CRITICAL(&sRehuntMux);
    sRehunt.huntEnded(false, false, millis());
    portEXIT_CRITICAL(&sRehuntMux);
  }
}

// Ensure WiFi is initialized (lazy initialization to save ~32KB at boot)
bool ensureWifiInitialized() {
  if (sWifiInitialized) {
    DEBUG_WIFIF("[WiFi] Already initialized");
    return true;
  }
  // P4X-EYE: the radio is the C6 companion; never ask Arduino to open a
  // transport to a companion that is offline, restarting or being updated.
  {
    const char* companionReason = nullptr;
    if (radioCompanionBlocksRadio(&companionReason)) {
      WARN_SYSTEMF("[WiFi] refused: %s", companionReason);
      return false;
    }
  }

  WifiRadioMutationGuard radioGuard;
  if (!radioGuard.acquired()) {
    WARN_WIFIF("[WiFi] initialization deferred: radio busy");
    return false;
  }

  // Another task may have completed lazy initialization while this task was
  // waiting for the radio fence.
  if (sWifiInitialized) {
    DEBUG_WIFIF("[WiFi] Already initialized");
    return true;
  }

  DEBUG_WIFIF("[WiFi] Initializing WiFi subsystem (lazy init)");
  (void)wifiCoexMirrorInstall();  // boot installs it first; this covers late starts
  // Register the log-only event handler once per boot (guarded in case
  // sWifiInitialized is ever reset by a future deinit path).
  static bool sEventLoggerRegistered = false;
  if (!sEventLoggerRegistered) {
    sEventLoggerRegistered = true;
    WiFi.onEvent(wifiEventLogger, ARDUINO_EVENT_WIFI_STA_GOT_IP);
    WiFi.onEvent(wifiEventLogger, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  }
  // When ESP-NOW holds the radio (WIFI_AP_STA; running or a close still
  // pending), keep that mode — WIFI_STA would drop the hidden AP that parks the
  // ESP-NOW channel. This lazy init only owns the STA-side event handler +
  // latch in that case.
  const bool espnowHoldsRadio = espnowOwnsRadio();
  if (!WiFi.mode(espnowHoldsRadio ? WIFI_AP_STA : WIFI_STA)) {
    ERROR_WIFIF("[WiFi] failed to initialize WiFi radio mode");
    return false;
  }
  DEBUG_WIFIF("[WiFi] Mode set to %s", espnowHoldsRadio ? "WIFI_AP_STA (ESP-NOW up)" : "WIFI_STA");
  sWifiInitialized = true;
  radioGuard.release();

  broadcastOutput("WiFi subsystem initialized");
  return true;
}

// ============================================================================
// WiFi Setup (moved from .ino)
// ============================================================================

uint32_t wifiBootConnectBudgetMs() {
  const uint32_t remaining = otaSafetySetupRemainingMs();
  if (remaining == UINT32_MAX) return kWifiConnectHuntBudgetMs;
  const uint32_t available =
      remaining > kWifiBootSetupReserveMs ? remaining - kWifiBootSetupReserveMs : 0;
  return available < kWifiConnectHuntBudgetMs ? available : kWifiConnectHuntBudgetMs;
}

// Runtime re-connects (radiopower on, the radio companion's restore) use the
// default budget and resolve console cancellation from the calling command.
void setupWifi() {
  setupWifi(kWifiConnectHuntBudgetMs, WifiConnectOrigin::COMMAND);
}

void wifiBackgroundConnectReserve(bool reserve) {
  if (reserve) sBackgroundConnectSuperseded.store(false, std::memory_order_release);
  sBackgroundConnectActive.store(reserve, std::memory_order_release);
}

bool wifiBackgroundConnectActive() {
  return sBackgroundConnectActive.load(std::memory_order_acquire);
}

// ESP-NOW channel follow: true while esp_wifi_set_channel must not run (STA
// associated, connecting or scanning, or the driver's auto-reconnect retrying
// after a drop). Every Wi-Fi build: the coex tag alone reads Unknown without
// the BLE records, and Unknown is "no information", never idle. Callers ask
// when WiFi.status() is not WL_CONNECTED, which Arduino sets only on GOT_IP:
// associated without an IP (DHCP running, or the lease lost) is still the
// AP's channel, so it counts as busy (WiFi.STA.connected() is the netif's
// association bit, a local read, no RPC on the P4).
bool wifiStaBusyForChannelHunt() {
  if (wifiBackgroundConnectActive() || sCoexConnectDepth.load() != 0 ||
      sCoexScanOnAir.load(std::memory_order_acquire) || WiFi.STA.connected()) return true;
#if ENABLE_BLE_COEX_RECORDS
  const WifiCoex s = wifiCoexTag().state;
  if (s != WifiCoex::Unknown)
    return s == WifiCoex::Connecting || s == WifiCoex::Hunting || s == WifiCoex::Scanning ||
           s == WifiCoex::Associated;
#endif
  const uint32_t disc = sStaLastDiscMs.load(std::memory_order_acquire);
  return sWifiInitialized.load() && WiFi.getAutoReconnect() && disc &&
         uint32_t(millis() - disc) < kWifiCoexHuntWindowMs;
}

bool wifiBackgroundConnectSuperseded() {
  return sBackgroundConnectSuperseded.load(std::memory_order_acquire);
}

bool wifiSupersedeBackgroundConnect(uint32_t waitMs) {
  if (!sBackgroundConnectActive.load(std::memory_order_acquire)) return true;
  sBackgroundConnectSuperseded.store(true, std::memory_order_release);
  const unsigned long startMs = millis();
  while (sBackgroundConnectActive.load(std::memory_order_acquire)) {
    if (millis() - startMs >= waitMs) {
      WARN_WIFIF("[WiFi] background connect still holds the radio after %lums",
                 (unsigned long)waitMs);
      return false;
    }
    delay(20);
  }
  return true;
}

void setupWifi(uint32_t budgetMs, WifiConnectOrigin origin) {
  // A BACKGROUND connect stays visible to superseding commands until this call
  // returns, including every early return below. Its reservation began before
  // the boot task started (wifiBackgroundConnectReserve); a request made since
  // then still stands.
  struct BackgroundConnectScope {
    explicit BackgroundConnectScope(bool background) : background_(background) {
      if (background_) {
        sBackgroundConnectIsBoot.store(true, std::memory_order_release);
        sBackgroundConnectActive.store(true, std::memory_order_release);
      }
    }
    ~BackgroundConnectScope() {
      if (background_) {
        sBackgroundConnectActive.store(false, std::memory_order_release);
        sBackgroundConnectIsBoot.store(false, std::memory_order_release);
      }
    }
    const bool background_;
  } backgroundScope(origin == WifiConnectOrigin::BACKGROUND);
  if (origin == WifiConnectOrigin::BACKGROUND &&
      sBackgroundConnectSuperseded.load(std::memory_order_acquire)) {
    DEBUG_WIFIF("[WiFi Setup] Background connect superseded before it started");
    return;
  }

  // Ensure WiFi is initialized before attempting connection
  if (!ensureWifiInitialized()) {
    broadcastOutput("Error: Failed to initialize WiFi");
    return;
  }

  // Same as openwifi: arm/disarm the driver hunt from the persisted setting.
  // Boot used to skip this, so wifiautoreconnect 0 was ignored until a later
  // openwifi/closewifi cycle (Arduino default is typically reconnect-on).
  WiFi.setAutoReconnect(gSettings.wifiAutoReconnect);
  
  DEBUG_WIFIF("[WiFi Setup] Starting WiFi connection");

  // Inform user they can escape WiFi connection attempts, when this request
  // may read the console at all.
  if (wifiConsoleCancelApplies(origin)) {
    broadcastOutput("Starting WiFi connection... (Ctrl-C or Esc cancels)");
  } else {
    broadcastOutput("Starting WiFi connection...");
  }

  // WiFi networks already loaded by readSettingsJson() during boot. The count
  // gates the connect; a failed list copy only loses the first-SSID line.
  const int savedCount = wifiNetworkCount();
  DEBUG_WIFIF("[WiFi Setup] Using WiFi networks loaded from settings");
  DEBUG_WIFIF("[WiFi Setup] Found %d saved networks", savedCount);
  
  char debugBuf[128];
  snprintf(debugBuf, sizeof(debugBuf), "DEBUG: Found %d saved networks", savedCount);
  broadcastOutput(debugBuf);

  if (savedCount > 0) {
    WifiNetworkSnapshot saved;
    if (wifiNetworkSnapshot(saved) && saved.count > 0) {
      snprintf(debugBuf, sizeof(debugBuf), "DEBUG: First network SSID: '%s'", saved.entries[0].ssid.c_str());
      broadcastOutput(debugBuf);
      DEBUG_WIFIF("[WiFi Setup] First network: SSID='%s', priority=%d",
                  saved.entries[0].ssid.c_str(), saved.entries[0].priority);
    }
  }

  bool connected = false;
  gWifiUserCancelled = false;
  if (savedCount > 0) {
    broadcastOutput("Attempting WiFi connection directly...");
    DEBUG_WIFIF("[WiFi Setup] Calling connectToBestWiFiNetwork() directly");
    DEBUG_WIFIF("[DEBUG] About to call connectToBestWiFiNetwork");
    // Call WiFi connection function directly instead of going through command system
    // This avoids potential deadlock with command executor task during boot
    connected = connectToBestWifiNetwork(budgetMs, origin);
    DEBUG_WIFIF("[DEBUG] connectToBestWiFiNetwork returned");
    DEBUG_WIFIF("[WiFi Setup] Connection result: %s (status=%d)",
                connected ? "SUCCESS" : "FAILED", WiFi.status());
  } else {
    DEBUG_WIFIF("[WiFi Setup] No saved networks found - skipping connection");
  }

  if (!connected && origin == WifiConnectOrigin::BACKGROUND &&
      sBackgroundConnectSuperseded.load(std::memory_order_acquire)) {
    // A WiFi command took the radio over; it reports its own outcome.
    DEBUG_WIFIF("[WiFi Setup] Background connect superseded");
  } else if (!connected && gWifiUserCancelled) {
    broadcastOutput("WiFi connect cancelled; continuing without network");
  } else if (!connected) {
    broadcastOutput("WiFi connect timed out; continuing without network");
    // The attempt ended in a commanded disconnect, so the driver will not
    // retry. Hand it to the rehunt (first hunt 60 s from now, then the
    // backoff), as for a dropped link. Every board with wifiautoreconnect on.
    if (savedCount > 0 && gSettings.wifiAutoReconnect) {
      wifiRehuntNoteConnectFailed();
    }
    // Once-per-boot latch: setupWifi can also run via first-time setup.
    static bool sBootConnectFailLogged = false;
    if (!sBootConnectFailLogged) {
      sBootConnectFailLogged = true;
      logSystemEvent("WIFI", "boot connect failed — continuing offline (%d saved networks, final status=%d)",
                     savedCount, (int)WiFi.status());
    }
    DEBUG_WIFIF("[WiFi Setup] Final WiFi status: %d", WiFi.status());
  } else {
    DEBUG_WIFIF("[WiFi Setup] Connected to: %s, IP: %s",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
  }
}

// ============================================================================
// The station's own facts (System_WiFi.h)
// ============================================================================
bool wifiStaJoined() { return WiFi.isConnected(); }
String wifiStaSsid() { return WiFi.SSID(); }
String wifiStaBssidText() { return WiFi.BSSIDstr(); }
int8_t wifiStaRssi() { return WiFi.RSSI(); }
int32_t wifiStaChannel() { return WiFi.channel(); }
String wifiStaMacText() { return WiFi.macAddress(); }
void wifiStaMac(uint8_t mac[6]) { WiFi.macAddress(mac); }

// ============================================================================
// Antenna switch: the setting and its command; the pin is HAL_Board's
// ============================================================================

bool wifiHasAntennaSwitch() { return boardHasAntennaSwitch(); }

void wifiApplyAntennaSelection() {
  // Drive the switch only when the external antenna is chosen: the board's
  // pull-down already selects the on-board antenna, and leaving the pin
  // alone keeps an original FeatherS3 (no switch, same variant) untouched.
  if (!boardHasAntennaSwitch() || !gSettings.wifiExternalAntenna) return;
  const int pin = boardAntennaSelectExternal();
  DEBUG_WIFIF("[WiFi] External antenna selected (GPIO%d high)", pin);
  (void)pin;
}

// ============================================================================
// WiFi Settings Module
// ============================================================================

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kWifiSettingsEntries[] = {
  // Keys and section owned by hw1wifijson (System_WiFiNetworks.h); the backup
  // restore forces these three on by the same names.
  { hw1wifijson::kAutoStart,     SETTING_BOOL,   &gSettings.wifiAutoStart,     true, 0, nullptr, 0, 1, "Connect at boot", nullptr, false, nullptr, "wifiautostart" },
  { hw1wifijson::kAutoReconnect, SETTING_BOOL,   &gSettings.wifiAutoReconnect, true, 0, nullptr, 0, 1, "Auto-reconnect after drop", nullptr, false, nullptr, "wifiautoreconnect" },
  // Only on a board with an antenna switch (wifiHasAntennaSwitch).
  { "wifiExternalAntenna", SETTING_BOOL, &gSettings.wifiExternalAntenna, false, 0, nullptr, 0, 1, "Use the external (u.FL) antenna (reboot required)", nullptr, false, nullptr, "wifiexternalantenna", false, false, wifiHasAntennaSwitch },
  // The legacy single-network "ssid"/"password" rows are gone (removed
  // 2026-07-20): they were frozen at "" for the device's whole life — no
  // command could reach them (cmdKey=nullptr + readOnly) and real credentials
  // live in network.wifi.networks[]. Their only visible effect was a confusing
  // empty "WiFi SSID" row on every settings surface.
  // ntpServer + the time zone moved to clockSettingsModule ("system.time",
  // System_Clock.cpp): the timezone is meaningful on a radioless build (RTC +
  // manual time), but this module is inside #if ENABLE_WIFI, so a
  // NET_LEVEL_DISABLED / CUSTOM_ENABLE_NET_WIFI=0 build had no row to persist
  // it through and the setting reverted on every reboot.
};

static bool isWifiConnected() { return WiFi.status() == WL_CONNECTED; }

// Columns: name, jsonSection, entries, count, isConnected, description
extern const SettingsModule wifiSettingsModule = {
  "wifi",
  hw1wifijson::kModuleSection,
  kWifiSettingsEntries,
  sizeof(kWifiSettingsEntries) / sizeof(kWifiSettingsEntries[0]),
  isWifiConnected,
  "WiFi connection and network configuration"
};

// Module registered explicitly by registerAllSettingsModules() in System_Settings.cpp

// ============================================================================
// HTTP Settings Module
// ============================================================================
#if ENABLE_HTTP_SERVER

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kHttpSettingsEntries[] = {
  { "httpAutoStart", SETTING_BOOL, &gSettings.httpAutoStart, true, 0, nullptr, 0, 1, "Auto-start at boot", nullptr, false, nullptr, "httpautostart" },
#if ENABLE_HTTPS
  { "httpsEnabled", SETTING_BOOL, &gSettings.httpsEnabled, false, 0, nullptr, 0, 1, "HTTPS for the web UI (off by default; applies at the next server start)", nullptr, false, nullptr, "httpsenabled" },
#endif
  { "webCliHistorySize", SETTING_INT, &gSettings.webCliHistorySize, 10, 0, nullptr, 1, 100, "Web CLI history size", nullptr, false, nullptr, "webclihistorysize" },
};

// Columns: name, jsonSection, entries, count, isConnected, description
extern const SettingsModule httpSettingsModule = {
  "http",
  "network.http",
  kHttpSettingsEntries,
  sizeof(kHttpSettingsEntries) / sizeof(kHttpSettingsEntries[0]),
  isHttpServerRunning,
  "HTTP/HTTPS web server"
};

// Module registered explicitly by registerAllSettingsModules() in System_Settings.cpp
#endif // ENABLE_HTTP_SERVER

#endif // ENABLE_WIFI
