#include "System_Settings.h"
#include "System_InternalSecretString.h"        // Settings struct definition and function declarations
#include "System_UserSettings.h"   // Per-user settings declarations + transaction contract
#include "System_SettingsWriteBatchCore.h"
#include "System_ConfigLoad.h"   // ConfigLoad::Status — the load state that gates each writer
#include "System_ArgParse.h"    // parseIntArg — sttdecisionmod refuses 1-100
#include <cerrno>            // errno/ENOENT — distinguish absence from stat failure
#include <cmath>             // floorf — whole-number check in settingsTypeAccepted
#include <climits>           // INT_MIN/INT_MAX — same
#include <cstdint>
#include <sys/stat.h>        // stat — fail-closed per-user settings existence probe
#include "System_Events.h"  // systemEventPost — event register producer
#include "System_BuildConfig.h"   // ENABLE_WIFI, ENABLE_ESPNOW flags
#include "System_PollPause.h"     // pollPause/pollResume — global sensor-poll pause
#include "network/wifi/System_WiFiNetworks.h"  // saved-network settings JSON hooks
#include "System_Debug.h"    // DEBUG_* macros
#include "System_ESPNow.h" // EspNowMode enum
#include "System_ESPNow_Identity.h"  // espnowIdentityStoredSealedKey — the identity's vote in the key choice
#include "System_MemUtil.h"  // PSRAM_JSON_DOC macro
#include "System_Mutex.h"    // FsLockGuard — hold temp writes through promotion
#include "System_Utils.h"    // RETURN_VALID_IF_VALIDATE_CSTR macro
#include "System_RadioCompanion.h"  // companionSettingsModule (P4X-EYE)
#include "System_Clock.h"    // Clock::applyTimezone, setTimeZone: the zone rule
#include "System_NTP.h"
#include "BLE_Peers.h"       // bluetooth.peers JSON (de)serialization
#include "BLE_PhonePipeKeys.h"  // the pipe credential keys factory reset removes (every build)
#include "System_Command.h"
#include "System_SettingsEditorCore.h"  // settingsEditorHasCommand — schema cmdKey only for registered setters
#include "System_CommandTypes.h"
#include "System_AuthIdentity.h"
#include "System_Notifications.h"
#include "System_ESPSR.h"  // srSyncDebugLevel() — derive legacy gSrDebugLevel from flags
#include "System_SelfDevice.h"  // SelfDevice::firmwareVersion() — Stage 1 consolidation
#include "System_SensorLogging.h"  // Logger-owned settings editors
#include "System_Power.h"    // applyPowerMode — the saved mode is re-applied in applySettings
#include "System_UartLink.h"       // uartLinkStart/Stop/StatusLine — cmd_uartlink live apply
#include "System_User.h"           // rotate transport generations on auth-policy changes
#include "System_FirstTimeSetup.h"  // armOwnerCredentialSetup - owner credential recovery (G-38)
#include <FS.h>
#include "System_VFS.h"      // VFS::*Guarded + systemAuth (Phase 2 perm refactor)
#include <esp_system.h>
#include "mbedtls/gcm.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "esp_flash.h"
#include "esp_random.h"        // esp_fill_random: the random device key
#include "bootloader_random.h" // entropy source on for that draw
#include "soc/soc_caps.h"      // SOC_WIFI_SUPPORTED / SOC_BT_SUPPORTED
#include "nvs.h"               // the random device key's namespace
#include "System_NvsSchema.h"  // nvsschema::mayWrite
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include "System_Net.h"
#include "System_WiFi.h"
#if ENABLE_WIFI
  #include <WiFi.h>
  #include <WiFiUdp.h>
#endif

// ============================================================================
// Settings Implementation
// ============================================================================

// Note: Settings struct is defined in settings.h

// External dependencies from main .ino
// (filesystemReady is provided by System_Filesystem.h, included below)
#include "System_Filesystem.h"
#include "System_CommandRegistry.h"
#if ENABLE_LLM_BACKEND && ENABLE_LLM_SOURCE_HTTP
#include "System_LLMHttp.h"
#endif
#if ENABLE_MAPS
#include "System_Maps.h"
#endif

// ----------------------------------------------------------------------------
// Dotted-path JSON helpers
// ----------------------------------------------------------------------------
// SettingsModule::jsonSection now supports dotted paths like
// "hardware.sensors.camera" so settings can nest in JSON without bloating the
// flat top level. These two helpers walk such a path:
//   - jsonPathCreate: get-or-create each segment, returns the leaf JsonObject.
//   - jsonPathRead:   read-only traversal, returns null-variant on any miss.
// Path == nullptr or "" returns the document root (legacy behavior).
static JsonObject jsonPathCreate(JsonDocument& doc, const char* path) {
  if (!path || !*path) return doc.as<JsonObject>();
  JsonVariant current = doc.as<JsonVariant>();
  const char* segStart = path;
  while (true) {
    const char* dot = strchr(segStart, '.');
    size_t segLen = dot ? (size_t)(dot - segStart) : strlen(segStart);
    char segment[64];
    if (segLen == 0 || segLen >= sizeof(segment)) return JsonObject();
    memcpy(segment, segStart, segLen);
    segment[segLen] = '\0';
    JsonVariant next = current[segment];
    if (next.isNull() || !next.is<JsonObject>()) {
      next = current[segment].to<JsonObject>();
    }
    current = next;
    if (!dot) break;
    segStart = dot + 1;
  }
  return current.as<JsonObject>();
}

static JsonVariantConst jsonPathRead(const JsonDocument& doc, const char* path) {
  if (!path || !*path) return doc.as<JsonVariantConst>();
  JsonVariantConst current = doc.as<JsonVariantConst>();
  const char* segStart = path;
  while (true) {
    const char* dot = strchr(segStart, '.');
    size_t segLen = dot ? (size_t)(dot - segStart) : strlen(segStart);
    char segment[64];
    if (segLen == 0 || segLen >= sizeof(segment)) return JsonVariantConst();
    memcpy(segment, segStart, segLen);
    segment[segLen] = '\0';
    current = current[segment];
    if (current.isNull()) return current;
    if (!dot) break;
    segStart = dot + 1;
  }
  return current;
}
// gDebugFlags now from debug_system.h

// WiFi network constants - defined as macros in wifi_system.h (MAX_WIFI_NETWORKS)
// Debug flag constants - defined as macros in debug_system.h (DEBUG_*)
// Output flag constants - defined as macros in wifi_system.h (OUTPUT_*)
// ESP-NOW mode constants - defined as enum in espnow_system.h (ESPNOW_MODE_*)

// Settings batching is owner-scoped. The core is a fixed-allocation state
// machine; this adapter supplies the short critical section and all I/O.
// Filesystem writes are deliberately performed only after releasing the mux.

// True when that file's load found a newer schema (ConfigLoad::Status::Newer):
// its saves are refused for the whole boot, so a refused save arms no retry.
// Defined after sSettingsLoad and sDebugLoad below.
static bool settingsBatchFileNewer(uint8_t batchBit);

namespace {

using SettingsBatchCore = hw1_settings_batch::Core<16>;
using SettingsBatchOwner = hw1_settings_batch::Owner;
using SettingsBatchFinish = hw1_settings_batch::FinishResult;

static SettingsBatchCore sSettingsWriteBatches;
static portMUX_TYPE sSettingsWriteBatchMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t sNextSettingsWriteBatchId = 1;
static uint8_t sSettingsWritePendingRetryMask = 0;
static uint32_t sSettingsWriteRetryNotBeforeMs = 0;
static constexpr uint32_t kSettingsBatchMaxIdleMs = 120000;
static constexpr uint32_t kSettingsBatchTickIntervalMs = 1000;
static constexpr uint32_t kSettingsWriteRetryBackoffMs = 30000;

// Full settings writers build from shared live RAM and use fixed temporary
// paths. Serialize the complete operation, not just individual LittleFS calls,
// so two tasks cannot race through the same merge/build/rename sequence.
static StaticSemaphore_t sSettingsFileWriteMutexStorage;
static SemaphoreHandle_t sSettingsFileWriteMutex = nullptr;
static portMUX_TYPE sSettingsFileWriteMutexInitMux = portMUX_INITIALIZER_UNLOCKED;

static SemaphoreHandle_t settingsFileWriteMutex() {
  portENTER_CRITICAL(&sSettingsFileWriteMutexInitMux);
  if (!sSettingsFileWriteMutex) {
    sSettingsFileWriteMutex =
        xSemaphoreCreateRecursiveMutexStatic(&sSettingsFileWriteMutexStorage);
  }
  SemaphoreHandle_t mutex = sSettingsFileWriteMutex;
  portEXIT_CRITICAL(&sSettingsFileWriteMutexInitMux);
  return mutex;
}

class SettingsFileWriteGuard {
 public:
  explicit SettingsFileWriteGuard(TickType_t wait = portMAX_DELAY) {
    SemaphoreHandle_t mutex = settingsFileWriteMutex();
    locked_ = mutex && xSemaphoreTakeRecursive(mutex, wait) == pdTRUE;
  }
  ~SettingsFileWriteGuard() {
    if (locked_) xSemaphoreGiveRecursive(sSettingsFileWriteMutex);
  }
  explicit operator bool() const { return locked_; }

 private:
  bool locked_ = false;
};

static constexpr uint64_t kExplicitBatchDomain = UINT64_C(0x4857314241544348); // HW1BATCH
static constexpr uint64_t kSessionBatchDomain  = UINT64_C(0x485731534553534e); // HW1SESSN
static constexpr uint64_t kContextBatchDomain  = UINT64_C(0x485731434f4e5448); // HW1CONTH
static constexpr uint64_t kFnvOffset = UINT64_C(1469598103934665603);
static constexpr uint64_t kFnvPrime  = UINT64_C(1099511628211);

static void settingsOwnerHashByte(uint64_t& hash, uint8_t value) {
  hash ^= value;
  hash *= kFnvPrime;
}

static void settingsOwnerHashU32(uint64_t& hash, uint32_t value) {
  for (unsigned shift = 0; shift < 32; shift += 8) {
    settingsOwnerHashByte(hash, static_cast<uint8_t>(value >> shift));
  }
}

static void settingsOwnerHashString(uint64_t& hash, const String& value) {
  for (size_t i = 0; i < value.length(); ++i) {
    settingsOwnerHashByte(hash, static_cast<uint8_t>(value[i]));
  }
  // Preserve field boundaries so {"ab","c"} cannot alias {"a","bc"}.
  settingsOwnerHashByte(hash, 0xffu);
}

static void settingsOwnerHashCString(uint64_t& hash, const char* value) {
  if (value) {
    while (*value) {
      settingsOwnerHashByte(hash, static_cast<uint8_t>(*value++));
    }
  }
  settingsOwnerHashByte(hash, 0xffu);
}

static SettingsBatchOwner explicitSettingsBatchOwner(uint32_t batchId) {
  return {kExplicitBatchDomain, static_cast<uint64_t>(batchId)};
}

// TLS slots 0/1/2 belong to pthread, AuthIdentity and Events respectively.
// Slot 3 points to an active SettingsWriteScope's stack-owned batch ID. No task
// allocation or deletion callback is needed; every synchronous scope restores
// the previous pointer before leaving its stack frame.
static constexpr BaseType_t kSettingsScopeTlsSlot = 3;

static const uint32_t* currentSettingsScopeId() {
#if configNUM_THREAD_LOCAL_STORAGE_POINTERS > 3
  TaskHandle_t task = xTaskGetCurrentTaskHandle();
  return task ? static_cast<const uint32_t*>(
      pvTaskGetThreadLocalStoragePointer(task, kSettingsScopeTlsSlot)) : nullptr;
#else
  return nullptr;
#endif
}

static bool currentSettingsBatchOwner(SettingsBatchOwner& ownerOut) {
  if (const uint32_t* scopeId = currentSettingsScopeId()) {
    ownerOut = explicitSettingsBatchOwner(*scopeId);
    return true;
  }
  CommandContext* command =
      static_cast<CommandContext*>(currentCommandContext());
  if (command) {
    if (command->settingsBatchId != 0) {
      ownerOut = explicitSettingsBatchOwner(command->settingsBatchId);
      return true;
    }

    if (command->transportSessionEpoch != 0) {
      const uint64_t domain =
          kSessionBatchDomain ^
          (static_cast<uint64_t>(command->auth.transport) << 8) ^
          static_cast<uint64_t>(command->origin);
      ownerOut = {
          domain, static_cast<uint64_t>(command->transportSessionEpoch)};
      return true;
    }

    // Stateless Basic Auth and bonded ESP-NOW commands have no transport
    // epoch. Use a non-reversible value fingerprint of their stable source
    // identity. Do not include path/command/id: those change for every member
    // of the same beginwrite ... savesettings sequence.
    uint64_t fingerprint = kFnvOffset;
    settingsOwnerHashU32(fingerprint,
                         static_cast<uint32_t>(command->auth.transport));
    settingsOwnerHashU32(fingerprint,
                         static_cast<uint32_t>(command->origin));
    settingsOwnerHashString(fingerprint, command->auth.user);
    settingsOwnerHashString(fingerprint, command->auth.sid);
    settingsOwnerHashString(fingerprint, command->auth.ip);
    settingsOwnerHashCString(fingerprint, command->automationName);
    ownerOut = {kContextBatchDomain, fingerprint};
    return true;
  }

  // A background caller has no command ownership boundary. It must write
  // immediately; using task identity here would collapse every transport onto
  // cmd_exec and recreate the old process-global suppression bug.
  ownerOut = {};
  return false;
}

static bool beginSettingsWriteBatch(SettingsBatchOwner owner) {
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const bool ok = sSettingsWriteBatches.begin(
      owner, hw1_settings_batch::BeginMode::Idempotent,
      nowMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  return ok;
}

static SettingsBatchFinish finishSettingsWriteBatch(SettingsBatchOwner owner) {
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const SettingsBatchFinish result = sSettingsWriteBatches.finish(owner);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  return result;
}

static bool restoreSettingsWriteBatch(SettingsBatchOwner owner,
                                      uint8_t dirtyMask) {
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const bool restored = sSettingsWriteBatches.restore(
      owner, dirtyMask, nowMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  return restored;
}

static void retainSettingsWriteRetry(uint8_t dirtyMask) {
  uint8_t retainedMask = static_cast<uint8_t>(
      dirtyMask & hw1_settings_batch::ALL);
  // A file from a newer firmware stays unwritten until a reboot: retrying
  // every 30 s would only repeat the refusal.
  if (settingsBatchFileNewer(hw1_settings_batch::MAIN)) {
    retainedMask = static_cast<uint8_t>(retainedMask & ~hw1_settings_batch::MAIN);
  }
  if (settingsBatchFileNewer(hw1_settings_batch::DEBUG)) {
    retainedMask = static_cast<uint8_t>(retainedMask & ~hw1_settings_batch::DEBUG);
  }
  if (retainedMask == 0) return;

  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const bool wasEmpty = sSettingsWritePendingRetryMask == 0;
  sSettingsWritePendingRetryMask = static_cast<uint8_t>(
      sSettingsWritePendingRetryMask | retainedMask);
  // Do not postpone an already scheduled retry when another writer fails.
  // Once the pending mask is claimed by the tick it becomes empty, so a
  // repeated failure naturally schedules one new bounded attempt.
  if (wasEmpty) {
    sSettingsWriteRetryNotBeforeMs = nowMs + kSettingsWriteRetryBackoffMs;
  }
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
}

static void clearSettingsWriteRetry(uint8_t persistedMask) {
  persistedMask = static_cast<uint8_t>(
      persistedMask & hw1_settings_batch::ALL);
  if (persistedMask == 0) return;

  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  sSettingsWritePendingRetryMask = static_cast<uint8_t>(
      sSettingsWritePendingRetryMask & ~persistedMask);
  if (sSettingsWritePendingRetryMask == 0) {
    sSettingsWriteRetryNotBeforeMs = 0;
  }
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
}

static bool settingsWriteRetryDue(uint32_t nowMs) {
  return static_cast<int32_t>(
      nowMs - sSettingsWriteRetryNotBeforeMs) >= 0;
}

static bool flushSettingsDirtyMask(SettingsBatchOwner owner,
                                   uint8_t dirtyMask) {
  uint8_t failedMask = 0;
  // Keep the recursive writer lock through failure bookkeeping. Otherwise a
  // later full writer could succeed and clear an old retry just before this
  // caller restores that now-obsolete failure bit.
  SettingsFileWriteGuard flushGuard;
  if (!flushGuard) {
    failedMask = static_cast<uint8_t>(
        dirtyMask & hw1_settings_batch::ALL);
  } else {
    if ((dirtyMask & hw1_settings_batch::MAIN) && !writeSettingsJson()) {
      failedMask |= hw1_settings_batch::MAIN;
    }
    if ((dirtyMask & hw1_settings_batch::DEBUG) && !writeDebugJson()) {
      failedMask |= hw1_settings_batch::DEBUG;
    }
  }

  if (failedMask != 0 && !restoreSettingsWriteBatch(owner, failedMask)) {
    // Slot pressure must not erase durability intent. The owner boundary no
    // longer matters after a failed final flush, so a global retry mask is a
    // safe fixed-allocation fallback.
    retainSettingsWriteRetry(failedMask);
    ERROR_STORAGEF("Settings batch slots exhausted; retained failed write in "
                   "global retry mask (mask=0x%02x)", failedMask);
  }
  return failedMask == 0;
}

}  // namespace

SettingsWriteScope::SettingsWriteScope() {
#if configNUM_THREAD_LOCAL_STORAGE_POINTERS > 3
  TaskHandle_t task = xTaskGetCurrentTaskHandle();
  if (!task) return;
  previousScope_ = pvTaskGetThreadLocalStoragePointer(task, kSettingsScopeTlsSlot);
  batchId_ = previousScope_
      ? *static_cast<const uint32_t*>(previousScope_)
      : allocateSettingsWriteBatchId();
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  active_ = sSettingsWriteBatches.begin(
      explicitSettingsBatchOwner(batchId_),
      hw1_settings_batch::BeginMode::Nested, nowMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  if (!active_) return;
  task_ = task;
  vTaskSetThreadLocalStoragePointer(task, kSettingsScopeTlsSlot, &batchId_);
#endif
}

SettingsWriteScope::~SettingsWriteScope() {
  if (!active_) return;
  if (finish()) return;
#if configNUM_THREAD_LOCAL_STORAGE_POINTERS > 3
  if (!active_) return;  // finish() ran and reported a failed flush
  // finish() refused: this scope is being destroyed out of nesting order or on
  // a foreign task. Leaving its batch open with the task's scope pointer aimed
  // at this object's storage would dangle, so diagnose the misuse, close the
  // batch and clear the pointer; pending dirty bits are flushed conservatively.
  TaskHandle_t task = xTaskGetCurrentTaskHandle();
  if (task != task_) {
    ERROR_STORAGEF("SettingsWriteScope destroyed on a foreign task; its batch stays open until it expires");
    active_ = false;
    return;
  }
  ERROR_STORAGEF("SettingsWriteScope destroyed out of nesting order; closing its batch");
  const SettingsBatchOwner owner = explicitSettingsBatchOwner(batchId_);
  const SettingsBatchFinish finished = finishSettingsWriteBatch(owner);
  vTaskSetThreadLocalStoragePointer(task, kSettingsScopeTlsSlot, nullptr);
  active_ = false;
  const uint8_t dirtyMask = finished.found
      ? finished.dirtyMask : hw1_settings_batch::ALL;
  result_ = (finished.found && !finished.final) || dirtyMask == 0 ||
      flushSettingsDirtyMask(owner, dirtyMask);
#endif
}

bool SettingsWriteScope::finish() {
  if (!active_) return result_;
#if configNUM_THREAD_LOCAL_STORAGE_POINTERS > 3
  TaskHandle_t task = xTaskGetCurrentTaskHandle();
  if (task != task_ || currentSettingsScopeId() != &batchId_) return false;
  const SettingsBatchOwner owner = explicitSettingsBatchOwner(batchId_);
  const SettingsBatchFinish finished = finishSettingsWriteBatch(owner);
  vTaskSetThreadLocalStoragePointer(task, kSettingsScopeTlsSlot, previousScope_);
  active_ = false;
  // An unexpectedly expired slot may still have a writer in flight. Match the
  // command finalizer's conservative flush and serialize with that writer.
  const uint8_t dirtyMask = finished.found
      ? finished.dirtyMask : hw1_settings_batch::ALL;
  result_ = (finished.found && !finished.final) || dirtyMask == 0 ||
      flushSettingsDirtyMask(owner, dirtyMask);
#endif
  return result_;
}

bool requestSettingsPersist() {
  SettingsBatchOwner owner;
  if (!currentSettingsBatchOwner(owner)) {
    SettingsFileWriteGuard persistGuard;
    if (!persistGuard) {
      retainSettingsWriteRetry(hw1_settings_batch::MAIN);
      return false;
    }
    const bool ok = writeSettingsJson();
    if (!ok) retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return ok;
  }
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const hw1_settings_batch::NoteResult result =
      sSettingsWriteBatches.note(owner, hw1_settings_batch::MAIN,
                                 nowMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  if (result == hw1_settings_batch::NoteResult::Deferred) return true;
  SettingsFileWriteGuard persistGuard;
  if (!persistGuard) {
    retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return false;
  }
  const bool ok = writeSettingsJson();
  if (!ok) retainSettingsWriteRetry(hw1_settings_batch::MAIN);
  return ok;
}

bool requestDebugSettingsPersist() {
  SettingsBatchOwner owner;
  if (!currentSettingsBatchOwner(owner)) {
    SettingsFileWriteGuard persistGuard;
    if (!persistGuard) {
      retainSettingsWriteRetry(hw1_settings_batch::DEBUG);
      return false;
    }
    const bool ok = writeDebugJson();
    if (!ok) retainSettingsWriteRetry(hw1_settings_batch::DEBUG);
    return ok;
  }
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  const hw1_settings_batch::NoteResult result =
      sSettingsWriteBatches.note(owner, hw1_settings_batch::DEBUG,
                                 nowMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  if (result == hw1_settings_batch::NoteResult::Deferred) return true;
  SettingsFileWriteGuard persistGuard;
  if (!persistGuard) {
    retainSettingsWriteRetry(hw1_settings_batch::DEBUG);
    return false;
  }
  const bool ok = writeDebugJson();
  if (!ok) retainSettingsWriteRetry(hw1_settings_batch::DEBUG);
  return ok;
}

uint32_t allocateSettingsWriteBatchId() {
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  uint32_t batchId = sNextSettingsWriteBatchId++;
  if (batchId == 0) {
    batchId = sNextSettingsWriteBatchId++;
  }
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);
  return batchId;
}

void settingsWriteBatchTick() {
  static uint32_t lastTickMs = 0;
  const uint32_t tickStartMs = loopLapMs();
  if (static_cast<uint32_t>(tickStartMs - lastTickMs) <
      kSettingsBatchTickIntervalMs) {
    return;
  }
  lastTickMs = tickStartMs;

  // Do not destructively claim a retry until this task owns the full-writer
  // lane. A concurrent successful snapshot must be able to clear the pending
  // bit instead of racing a stale local copy into one more flash rewrite.
  // Zero wait keeps the main loop non-blocking; a busy writer simply moves the
  // housekeeping attempt to the next one-second tick.
  SettingsFileWriteGuard tickWriteGuard(0);
  if (!tickWriteGuard) return;

  hw1_settings_batch::ExpiredResult expired;
  uint8_t retryMask = 0;
  portENTER_CRITICAL(&sSettingsWriteBatchMux);
  // note() uses this same mux but intentionally does not take the file-writer
  // lane. Sample while holding the mux so no owner can publish a later touch
  // between this timestamp and takeExpired(); that unsigned age would
  // otherwise underflow and appear ~49 days old.
  const uint32_t nowMs = static_cast<uint32_t>(millis());
  if (sSettingsWritePendingRetryMask != 0 && settingsWriteRetryDue(nowMs)) {
    retryMask = sSettingsWritePendingRetryMask;
    sSettingsWritePendingRetryMask = 0;
    sSettingsWriteRetryNotBeforeMs = 0;
  }
  // Reap one owner even while a slot-pressure fallback is waiting for its
  // retry deadline; otherwise a full table plus a persistent write failure
  // could starve expiry forever.
  expired = sSettingsWriteBatches.takeExpired(
      nowMs, kSettingsBatchMaxIdleMs);
  portEXIT_CRITICAL(&sSettingsWriteBatchMux);

  if (expired.found && expired.dirtyMask == 0 && retryMask == 0) {
    WARN_STORAGEF("Expired idle settings batch with no pending files");
    return;
  }

  const uint8_t dirtyMask = static_cast<uint8_t>(
      retryMask | (expired.found ? expired.dirtyMask : 0));
  if (dirtyMask == 0) return;

  if (expired.found) {
    WARN_STORAGEF("Expiring idle settings batch after %lu ms (mask=0x%02x)",
                  static_cast<unsigned long>(kSettingsBatchMaxIdleMs),
                  expired.dirtyMask);
  }

  // Failed final writes no longer need their original ownership boundary. If
  // an expired dirty owner is available, reuse it for restoration; otherwise
  // use a reserved synthetic value (web IDs never allocate zero).
  const SettingsBatchOwner retryOwner =
      (expired.found && expired.dirtyMask != 0)
          ? expired.owner
          : SettingsBatchOwner{kExplicitBatchDomain, 0};
  (void)flushSettingsDirtyMask(retryOwner, dirtyMask);
}

// CommandEntry struct is defined in system_utils.h (included at top of file)

// ============================================================================
// Settings Command Implementations (moved from .ino)
// ============================================================================

const char* cmd_webclihistorysize(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: webclihistorysize <1..100>";
  int v = 0;
  if (!parseIntArg(valStr, v)) return kCommandReplyNotANumber;
  if (v < 1 || v > 100) return "Error: History size must be 1 to 100 lines. Give a value in that range.";
  setSetting(gSettings.webCliHistorySize, v);
  snprintf(getDebugBuffer(), 1024, "webCliHistorySize set to %d", v);
  return getDebugBuffer();
}

const char* cmd_oledclihistorysize(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: oledclihistorysize <10..100>";
  int v = 0;
  if (!parseIntArg(valStr, v)) return kCommandReplyNotANumber;
  // Minimum 10 lines for OLED
  if (v < 10 || v > 100) return "Error: History size must be 10 to 100 lines. Give a value in that range.";
  setSetting(gSettings.oledCliHistorySize, v);
  snprintf(getDebugBuffer(), 1024, "oledHistorySize set to %d (requires reboot)", v);
  return getDebugBuffer();
}

const char* cmd_outserial(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs ca(argsInput);
  String t1 = ca.arg(0);
  String t2 = ca.arg(1);
  bool modeTemp = false;
  // 0/off -> 0, 1/on -> 1, anything else or missing -> -1 (error)
  auto parseBit = [](const String& s) -> int { return parseBoolArg(s); };
  static const char* const kUsage = "Error: invalid arguments — Usage: outserial <0|1> [persist|temp]";
  if (ca.count() > 2) return kUsage;
  int v = -1;
  if (t1.equalsIgnoreCase("temp") || t1.equalsIgnoreCase("persist")) {
    modeTemp = t1.equalsIgnoreCase("temp");
    if (t2.length()) v = parseBit(t2);
  } else {
    if (t1.length()) v = parseBit(t1);
    // A second word that is neither mode is refused; read as persist it would
    // silence the serial console across boots.
    if (t2.length()) {
      if (t2.equalsIgnoreCase("temp")) modeTemp = true;
      else if (!t2.equalsIgnoreCase("persist")) return kUsage;
    }
  }
  if (v < 0) return kUsage;
  if (!v) {
    // The drain gates the UART on this bit, so once it clears, the command's
    // own reply can no longer reach a serial console. Print the confirmation
    // directly first so the console's last line explains why it went quiet.
    Serial.println(modeTemp ? "outSerial (runtime) set to 0"
                            : "outSerial (persisted) set to 0");
  }
  if (modeTemp) {
    if (v) gOutputFlags |= MSG_ROUTE_SERIAL;
    else gOutputFlags &= ~MSG_ROUTE_SERIAL;
    return v ? "outSerial (runtime) set to 1" : "outSerial (runtime) set to 0";
  } else {
    setSetting(gSettings.outSerial, (bool)(v != 0));
    if (v) gOutputFlags |= MSG_ROUTE_SERIAL;
    else gOutputFlags &= ~MSG_ROUTE_SERIAL;
    return gSettings.outSerial ? "outSerial (persisted) set to 1" : "outSerial (persisted) set to 0";
  }
}

// ============================================================================
// Settings Command Registry
// ============================================================================

const char* cmd_beginwrite(const String& argsInput);
const char* cmd_savesettings(const String& argsInput);
const char* cmd_serialrequireauth(const String&);
const char* cmd_displayrequireauth(const String&);
#ifdef UART_LINK_PORT
const char* cmd_uartlink(const String&);
const char* cmd_uartlinkbaud(const String&);
const char* cmd_uartrequireauth(const String&);
#endif
#if ENABLE_HTTP_SERVER
const char* cmd_httpAutoStart(const String& argsInput);
#endif
#if ENABLE_HTTPS
const char* cmd_httpsEnabled(const String& argsInput);
#endif

const char* cmd_controls(const String& argsInput);  // defined below; machine-readable control descriptor

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
const CommandEntry settingsCommands[] = {
  { "controls", "Per-module control descriptor (JSON): controls json [module]", false, cmd_controls, "Usage: controls json <module>  (e.g. 'controls json imu'); 'controls json' lists modules" },
  { "devicename", "Get/set the device name (ESP-NOW name, Bluetooth name, Wi-Fi hostname): 'devicename [name|clear]'.", true, cmd_devicename, "Usage: devicename [<name>|clear]   (1-31 letters, digits and '-'; not starting or ending with '-'; not clear/all/json/none or a MAC address; 'clear' while ESP-NOW is stopped)" },
#if ENABLE_WIFI
  // ---- WiFi Network Settings ----
  { "wifitxpower", "Set WiFi TX power: <dBm>", true, cmd_wifitxpower, "Usage: wifitxpower <2..21>" },
  { "wifiautoreconnect", "Keep hunting for the AP after an unexpected drop, and retry a failed boot connect (first hunt 60 s later, then 60 s, 120 s, every 300 s): <0|1>", true, cmd_wifiautoreconnect,
    "Usage: wifiautoreconnect <0|1>\n  Separate from wifiautostart: this is about recovering a dropped link, not connecting at boot." },
  { "wifiexternalantenna", "Use the external u.FL antenna instead of the on-board one (boards with an RF switch, the FeatherS3[D]; reboot required): [0|1]", true, cmd_wifiexternalantenna,
    "Usage: wifiexternalantenna [0|1]\n  No argument shows the saved choice. Takes effect at the next boot." },
  
  // ---- System Time Settings ----
  { "ntpserver", "Set NTP server: <hostname>", true, cmd_ntpserver, "Usage: ntpserver <host>" },
#endif
  { "timezone", "Show or set the time zone: [<zone name>|<POSIX rule>|list]", true, cmd_timezone,
    "Usage: timezone [<zone name>|<POSIX rule>|list]\n  No argument shows the rule, the offset now and whether daylight time is in effect.\n  A name (America/New_York; 'timezone list' shows them) or a rule (EST5EDT,M3.2.0,M11.1.0,\n  IST-5:30, <+0545>-5:45) sets it; the rule is what is stored. A rule's offset is hours\n  WEST of UTC; a change date is Mm.w.d[/time] (month, week 1-5 where 5 = last, weekday 0 = Sunday)." },
  
  // Note: Thermal and ToF sensor settings are now in their respective sensor files:
  // - thermal_sensor.cpp: thermalCommands[]
  // - tof_sensor.cpp: tofCommands[]
  
#if ENABLE_HTTP_SERVER
  { "httpautostart", "Auto-start HTTP server at boot and on any later WiFi join (unless closehttp was run since the last openhttp): <0|1>", true, cmd_httpAutoStart, "Usage: httpautostart <0|1>" },
#endif
#if ENABLE_HTTPS
  { "httpsenabled", "HTTPS for the web UI: <0|1> (off by default; applies at the next web server start: reboot, or closehttp + openhttp from serial or the OLED; with 1 a failed HTTPS start leaves the web UI off)", true, cmd_httpsEnabled, "Usage: httpsenabled <0|1>" },
#endif
  
  // Note: I2C settings are now handled by the modular registry in i2c_system.cpp
  
  // ---- CLI Settings ----
  { "webclihistorysize", "Set web CLI history size: <1..100>", true, cmd_webclihistorysize, "Usage: webclihistorysize <1..100>" },
  { "oledclihistorysize", "Set OLED CLI history size: <10..100>", true, cmd_oledclihistorysize, "Usage: oledclihistorysize <10..100>" },

  // ---- Output Settings ----
  { "outserial",          "Set serial output: <0|1> [persist|temp]", true, cmd_outserial, "Usage: outserial <0|1> [persist|temp]" },
  { "serialrequireauth",  "Require auth for serial: <0|1>", true, cmd_serialrequireauth, "Usage: serialrequireauth <0|1>", /*requiresSuperAdmin=*/true },
  { "displayrequireauth", "Require auth for display: <0|1>", true, cmd_displayrequireauth, "Usage: displayrequireauth <0|1>", /*requiresSuperAdmin=*/true },
#ifdef UART_LINK_PORT
  { "uartlink",           "UART host link: status | on | off", true, cmd_uartlink, "Usage: uartlink [status|on|off]" },
  { "uartlinkbaud",       "Set UART link baud (0=board default)", true, cmd_uartlinkbaud, "Usage: uartlinkbaud <0|9600-max>" },
  { "uartrequireauth",    "Require auth for UART link: <0|1>", true, cmd_uartrequireauth, "Usage: uartrequireauth <0|1>", /*requiresSuperAdmin=*/true },
#endif

  // ---- Batch write ----
  { "beginwrite",   "Start owner-scoped settings write coalescing until savesettings (not a RAM transaction).", true, cmd_beginwrite },
  { "savesettings", "Flush this source's changed settings files and end its coalescing scope.",                true, cmd_savesettings },
};

const size_t settingsCommandsCount = sizeof(settingsCommands) / sizeof(settingsCommands[0]);

// Registration handled by kCommandModules[] in System_Utils.cpp

// ============================================================================
// WiFi Password Encryption Helpers
// ============================================================================

// Cached device key. File-scope (not function-local) so selectDeviceKeyEpoch()
// can name its source and check it against the stored blobs.
static String sDeviceKey;
static bool sDeviceKeyInit = false;
static const char* sDeviceKeySource = "none";
// A cached key is not necessarily a checked one: getDeviceEncryptionKey()
// may have run before the stored blobs were available. The boot fallback
// below must not mistake that cache for the check.
static bool sDeviceKeyEpochSelected = false;

// Boards whose flash UID cannot be read use a random key drawn once and kept
// in this NVS namespace (blob "rndkey", 32 bytes), so the key never derives
// from the public MAC alone. `factoryreset all` erases it with the rest of
// NVS: the board then counts as a new device for backups.
static const char* kDeviceKeyNvsNamespace = "hw1devkey";
static const char* kDeviceKeyNvsKey = "rndkey";
constexpr size_t kDeviceKeyRandomLen = 32;

// Combine two hardware identifiers into the at-rest key:
// 1. eFuse MAC - unique per ESP32 chip (publicly visible via WiFi/BT)
// 2. Flash chip unique ID - unique per flash chip (NOT publicly visible,
//    requires physical SPI access to read)
// Not inlined (nor the random-key helper below): their buffers stay out of
// getDeviceEncryptionKey's frame, which sits on G2's counted stack path.
static __attribute__((noinline)) String deriveDeviceKeyFromIds(uint64_t chipId, uint64_t flashUid) {
  char combined[80];
  snprintf(combined, sizeof(combined), "%016llx:%016llx:HARDWAREONE_V1",
           (unsigned long long)chipId,
           (unsigned long long)flashUid);

  // Hash the combination with SHA-256 for a strong, deterministic key
  uint8_t hash[32];
  mbedtls_sha256((const uint8_t*)combined, strlen(combined), hash, 0);

  // Convert to hex string (64 chars)
  char hexBuf[65];
  for (int i = 0; i < 32; i++) {
    snprintf(hexBuf + (i * 2), 3, "%02x", hash[i]);
  }
  hexBuf[64] = '\0';
  mbedtls_platform_zeroize(hash, sizeof(hash));
  return String(hexBuf);
}

// The flash UID, or false when it cannot be read or is a blank value (0 or
// all-FF) that carries nothing secret. A few tries ride out a transient read
// failure, which would otherwise put this boot on the random key.
static bool readFlashUid(uint64_t& uid) {
  for (int attempt = 0; attempt < 3; ++attempt) {
    uint64_t v = 0;
    if (esp_flash_read_unique_chip_id(NULL, &v) == ESP_OK && v != 0 && v != UINT64_MAX) {
      uid = v;
      return true;
    }
  }
  uid = 0;
  return false;
}

// Reads this board's random device key, drawing and storing it the first
// time. False when NVS cannot give or keep one (the caller then has no key);
// an entry of the wrong size is never overwritten.
static bool loadOrCreateRandomDeviceKey(uint8_t out[kDeviceKeyRandomLen]) {
  nvs_handle_t h;
  if (nvs_open(kDeviceKeyNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return false;
  size_t len = kDeviceKeyRandomLen;
  esp_err_t err = nvs_get_blob(h, kDeviceKeyNvsKey, out, &len);
  if (err == ESP_OK && len == kDeviceKeyRandomLen) {
    nvs_close(h);
    return true;
  }
  if (err != ESP_ERR_NVS_NOT_FOUND || !nvsschema::mayWrite(h, kDeviceKeyNvsNamespace)) {
    nvs_close(h);
    mbedtls_platform_zeroize(out, kDeviceKeyRandomLen);
    return false;
  }
  // Drawn during boot, before the radios start: on radio targets the RNG is
  // only truly random with an entropy source on, so the SAR ADC source is
  // switched on for the draw (targets without a radio keep it on already).
#if SOC_WIFI_SUPPORTED || SOC_BT_SUPPORTED
  bootloader_random_enable();
#endif
  esp_fill_random(out, kDeviceKeyRandomLen);
#if SOC_WIFI_SUPPORTED || SOC_BT_SUPPORTED
  bootloader_random_disable();
#endif
  const bool ok = nvs_set_blob(h, kDeviceKeyNvsKey, out, kDeviceKeyRandomLen) == ESP_OK &&
                  nvs_commit(h) == ESP_OK;
  nvs_close(h);
  if (!ok) mbedtls_platform_zeroize(out, kDeviceKeyRandomLen);
  return ok;
}

// The random device key as key text (64 hex), or empty when there is none.
static __attribute__((noinline)) String randomDeviceKeyText() {
  uint8_t rnd[kDeviceKeyRandomLen];
  if (!loadOrCreateRandomDeviceKey(rnd)) return String();
  char hexBuf[kDeviceKeyRandomLen * 2 + 1];
  for (size_t i = 0; i < kDeviceKeyRandomLen; i++) {
    snprintf(hexBuf + (i * 2), 3, "%02x", rnd[i]);
  }
  String out(hexBuf);
  mbedtls_platform_zeroize(rnd, sizeof(rnd));
  mbedtls_platform_zeroize(hexBuf, sizeof(hexBuf));
  return out;
}

// Short non-reversible key identifier for durable logs: lets system-events.log
// show WHICH key each boot ran under without disclosing key material.
static String deviceKeyFingerprint(const String& keyMaterial) {
  uint8_t hash[32];
  mbedtls_sha256((const uint8_t*)keyMaterial.c_str(), keyMaterial.length(), hash, 0);
  char fp[9];
  for (int i = 0; i < 4; i++) {
    snprintf(fp + (i * 2), 3, "%02x", hash[i]);
  }
  fp[8] = '\0';
  return String(fp);
}

// Empty when no key is available (flash UID unreadable and NVS unusable):
// sealing and opening then fail for the rest of this boot. Not retried, so
// the entropy source is never switched on once the radios run.
String getDeviceEncryptionKey() {
  static bool sDeviceKeyUnavailable = false;
  // Cache the key so we only generate (and log) once per boot
  if (sDeviceKeyInit || sDeviceKeyUnavailable) {
    return sDeviceKey;
  }

  DEBUG_SYSTEMF("[Encryption] Generating device encryption key");

  uint64_t flashUid = 0;
  if (readFlashUid(flashUid)) {
    sDeviceKey = deriveDeviceKeyFromIds(ESP.getEfuseMac(), flashUid);
    sDeviceKeySource = "mac+flashUID";
  } else {
    sDeviceKey = randomDeviceKeyText();
    if (sDeviceKey.length() == 0) {
      ERROR_SYSTEMF("[Encryption] Flash UID unreadable and no stored random key: secrets cannot be sealed or opened");
      sDeviceKeyUnavailable = true;
      return String();
    }
    sDeviceKeySource = "random (NVS hw1devkey; flash UID unreadable)";
  }
  sDeviceKeyInit = true;
  DEBUG_SYSTEMF("[Encryption] Key generated, length=%d", sDeviceKey.length());
  return sDeviceKey;
}

String getDeviceFingerprint() {
  static String sFingerprint;
  if (sFingerprint.length() > 0) return sFingerprint;

  // Hash a known constant with the device encryption key to produce
  // a one-way fingerprint that is safe to include in backup files.
  // Cannot be reversed to recover the encryption key.
  String key = getDeviceEncryptionKey();
  if (key.length() == 0) return String();  // no key: never cache a shared fingerprint
  String input = key + ":HWBACKUP_DEVICE_FINGERPRINT_1";
  secureClearString(key);

  uint8_t hash[32];
  mbedtls_sha256((const uint8_t*)input.c_str(), input.length(), hash, 0);
  secureClearString(input);

  char hexBuf[65];
  for (int i = 0; i < 32; i++) {
    snprintf(hexBuf + (i * 2), 3, "%02x", hash[i]);
  }
  hexBuf[64] = '\0';

  sFingerprint = String(hexBuf);
  return sFingerprint;
}

// ---- The stored-secret envelope ---------------------------------------------
// "enc1:<key id: 8 hex>:<nonce: 24 hex>:<ciphertext, then a 16-byte tag, hex>"
// AES-256-GCM. The key is SHA-256("hw1-atrest-1-secret:" || device key text);
// the key id is the first 4 bytes of SHA-256("hw1-atrest-1-keyid:" || device
// key text) and names the key without giving it away, so a value sealed on
// another board (or under a key this board no longer uses) is told apart
// from a damaged one. The header text "enc1:<key id>" is the additional
// data, and the tag makes a changed or wrong-key value fail, never open as
// garbage. The digit after "enc" is the envelope version: a later release
// that needs another cipher or key writes "enc2:", which this firmware
// recognises as a sealed value (isDeviceCipherText), cannot open, and never
// overwrites (setSecret).
namespace {

constexpr size_t kSecretKeyIdHexLen = 8;
constexpr size_t kSecretNonceLen = 12;
constexpr size_t kSecretTagLen = 16;
constexpr char kSecretEnvelopeV1[] = "enc1:";
constexpr size_t kSecretEnvelopeV1Len = sizeof(kSecretEnvelopeV1) - 1;
// "enc1:" + key id + ":" + nonce + ":"
constexpr size_t kSecretHeaderLen = kSecretEnvelopeV1Len + kSecretKeyIdHexLen + 1 + kSecretNonceLen * 2 + 1;

enum class SecretOpen : uint8_t { Ok, NotSealed, NewerEnvelope, OtherKey, Damaged, NoMemory };

void secretLabelHash(const char* label, const String& keyMaterial, uint8_t out[32]) {
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, (const uint8_t*)label, strlen(label));
  mbedtls_sha256_update(&ctx, (const uint8_t*)keyMaterial.c_str(), keyMaterial.length());
  mbedtls_sha256_finish(&ctx, out);
  mbedtls_sha256_free(&ctx);
}

void secretKeyIdHex(const String& keyMaterial, char out[kSecretKeyIdHexLen + 1]) {
  uint8_t hash[32];
  secretLabelHash("hw1-atrest-1-keyid:", keyMaterial, hash);
  for (size_t i = 0; i < kSecretKeyIdHexLen / 2; ++i) snprintf(out + i * 2, 3, "%02x", hash[i]);
}

int secretHexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

bool secretHexDecode(const char* hex, uint8_t* out, size_t bytes) {
  for (size_t i = 0; i < bytes; ++i) {
    const int hi = secretHexNibble(hex[i * 2]);
    const int lo = hi < 0 ? -1 : secretHexNibble(hex[i * 2 + 1]);
    if (lo < 0) return false;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return true;
}

// Seals `len` bytes under `keyMaterial`. Empty on failure.
String secretSeal(const String& keyMaterial, const uint8_t* plain, size_t len) {
  char header[kSecretEnvelopeV1Len + kSecretKeyIdHexLen + 1];
  memcpy(header, kSecretEnvelopeV1, kSecretEnvelopeV1Len);
  secretKeyIdHex(keyMaterial, header + kSecretEnvelopeV1Len);

  uint8_t key[32];
  secretLabelHash("hw1-atrest-1-secret:", keyMaterial, key);
  uint8_t nonce[kSecretNonceLen];
  esp_fill_random(nonce, sizeof(nonce));

  uint8_t* sealed = (uint8_t*)ps_alloc(len + kSecretTagLen, AllocPref::PreferPsram, "secret.seal");
  if (!sealed) {
    mbedtls_platform_zeroize(key, sizeof(key));
    ERROR_MEMORYF("[secret] Failed to allocate the sealed buffer");
    return "";
  }
  mbedtls_gcm_context gcm;
  mbedtls_gcm_init(&gcm);
  int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
  if (ret == 0) {
    ret = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, len, nonce, sizeof(nonce),
                                    (const uint8_t*)header, strlen(header), plain, sealed,
                                    kSecretTagLen, sealed + len);
  }
  mbedtls_gcm_free(&gcm);
  mbedtls_platform_zeroize(key, sizeof(key));
  if (ret != 0) {
    free(sealed);
    ERROR_STORAGEF("[secret] Sealing failed: %d", ret);
    return "";
  }

  const size_t textLen = kSecretHeaderLen + (len + kSecretTagLen) * 2;
  char* text = (char*)ps_alloc(textLen + 1, AllocPref::PreferPsram, "secret.seal.text");
  if (!text) {
    free(sealed);
    ERROR_MEMORYF("[secret] Failed to allocate the result buffer");
    return "";
  }
  size_t pos = (size_t)snprintf(text, textLen + 1, "%s:", header);
  for (size_t i = 0; i < kSecretNonceLen; ++i) pos += (size_t)snprintf(text + pos, textLen + 1 - pos, "%02x", nonce[i]);
  text[pos++] = ':';
  for (size_t i = 0; i < len + kSecretTagLen; ++i) pos += (size_t)snprintf(text + pos, textLen + 1 - pos, "%02x", sealed[i]);
  text[pos] = '\0';
  String out(text);
  free(text);
  free(sealed);
  return out.length() == textLen ? out : String();
}

// Opens `blob` under `keyMaterial`. On Ok, *plainOut is a RequireInternal
// buffer of *lenOut bytes the caller zeroizes and frees (plaintext never goes
// to PSRAM). Pass plainOut == nullptr to only test the value.
SecretOpen secretOpen(const String& keyMaterial, const char* blob, uint8_t** plainOut, size_t* lenOut) {
  if (plainOut) *plainOut = nullptr;
  if (lenOut) *lenOut = 0;
  if (!isDeviceCipherText(blob)) return SecretOpen::NotSealed;
  if (strncmp(blob, kSecretEnvelopeV1, kSecretEnvelopeV1Len) != 0) return SecretOpen::NewerEnvelope;
  const size_t total = strlen(blob);
  if (total < kSecretHeaderLen + kSecretTagLen * 2 || ((total - kSecretHeaderLen) & 1) ||
      blob[kSecretEnvelopeV1Len + kSecretKeyIdHexLen] != ':' || blob[kSecretHeaderLen - 1] != ':') {
    return SecretOpen::Damaged;
  }
  char keyId[kSecretKeyIdHexLen + 1];
  secretKeyIdHex(keyMaterial, keyId);
  if (strncmp(blob + kSecretEnvelopeV1Len, keyId, kSecretKeyIdHexLen) != 0) return SecretOpen::OtherKey;

  uint8_t nonce[kSecretNonceLen];
  if (!secretHexDecode(blob + kSecretEnvelopeV1Len + kSecretKeyIdHexLen + 1, nonce, sizeof(nonce))) {
    return SecretOpen::Damaged;
  }
  const size_t sealedLen = (total - kSecretHeaderLen) / 2;
  const size_t len = sealedLen - kSecretTagLen;
  uint8_t* sealed = (uint8_t*)ps_alloc(sealedLen, AllocPref::PreferPsram, "secret.open");
  // One spare byte so a zero-length secret still gets a buffer.
  uint8_t* plain = (uint8_t*)ps_alloc(len + 1, AllocPref::RequireInternal, "secret.open.plain");
  if (!sealed || !plain) {
    if (sealed) free(sealed);
    if (plain) free(plain);
    return SecretOpen::NoMemory;
  }
  SecretOpen verdict = SecretOpen::Damaged;
  if (secretHexDecode(blob + kSecretHeaderLen, sealed, sealedLen)) {
    uint8_t key[32];
    secretLabelHash("hw1-atrest-1-secret:", keyMaterial, key);
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int ret = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (ret == 0) {
      ret = mbedtls_gcm_auth_decrypt(&gcm, len, nonce, sizeof(nonce), (const uint8_t*)blob,
                                     kSecretEnvelopeV1Len + kSecretKeyIdHexLen, sealed + len,
                                     kSecretTagLen, sealed, plain);
    }
    mbedtls_gcm_free(&gcm);
    mbedtls_platform_zeroize(key, sizeof(key));
    if (ret == 0) verdict = SecretOpen::Ok;
  }
  free(sealed);
  if (verdict != SecretOpen::Ok || !plainOut) {
    mbedtls_platform_zeroize(plain, len + 1);
    free(plain);
    return verdict;
  }
  *plainOut = plain;
  if (lenOut) *lenOut = len;
  return SecretOpen::Ok;
}

const char* secretOpenText(SecretOpen v) {
  switch (v) {
    case SecretOpen::Ok:            return "ok";
    case SecretOpen::NotSealed:     return "not a sealed value";
    case SecretOpen::NewerEnvelope: return "sealed by a newer firmware (unknown envelope version)";
    case SecretOpen::OtherKey:      return "sealed under another device key";
    case SecretOpen::Damaged:       return "damaged or changed";
    case SecretOpen::NoMemory:      return "out of memory";
  }
  return "?";
}

}  // namespace

String encryptString(const String& password) {
  if (password.length() == 0) return "";
  String keyMaterial = getDeviceEncryptionKey();
  if (keyMaterial.length() == 0) return "";  // no device key (logged there)
  String output = secretSeal(keyMaterial, (const uint8_t*)password.c_str(), password.length());
  secureClearString(keyMaterial);
  DEBUG_STORAGEF("[secret] String sealed (len=%d)", output.length());
  return output;
}

String decryptString(const String& encryptedPassword, bool internalResult) {
  if (encryptedPassword.length() == 0) {
    return "";
  }
  String keyMaterial = getDeviceEncryptionKey();
  if (keyMaterial.length() == 0) return "";  // no device key (logged there)
  uint8_t* plaintext = nullptr;
  size_t plaintextLen = 0;
  const SecretOpen verdict = secretOpen(keyMaterial, encryptedPassword.c_str(), &plaintext, &plaintextLen);
  secureClearString(keyMaterial);
  if (verdict != SecretOpen::Ok) {
    ERROR_STORAGEF("[secret] Stored secret not opened: %s", secretOpenText(verdict));
    return "";
  }
  // Construct the return value directly from the length-delimited plaintext;
  // avoid a second temporary heap buffer containing the same secret.
  String output = internalResult ? makeInternalSecretString((const char*)plaintext, plaintextLen)
                                 : String((const char*)plaintext, (unsigned int)plaintextLen);
  const bool outputOk = (plaintextLen == 0) || (output.length() == (unsigned int)plaintextLen);
  mbedtls_platform_zeroize(plaintext, plaintextLen + 1);
  free(plaintext);
  if (!outputOk) {
    secureClearString(output);
    ERROR_MEMORYF("[secret] Failed to allocate decrypted result string");
    return "";
  }
  return output;
}

bool setInternalSecretSetting(String& field,const String& value,const SettingEntry* entry) {
  if(field==value)return true;
  if(value.length()>128)return false;
  String replacement=makeInternalSecretString(value.c_str(),value.length());
  if(replacement.length()!=value.length())return false;
  secureClearString(field);field=static_cast<String&&>(replacement);
  finishSettingChange(&field,entry);return true;
}

// JSON-field secret helpers (declared in System_Settings.h). Encrypt-on-write /
// decrypt-on-read for recoverable secrets stored inside a JSON object — the
// array/struct equivalent of a SettingEntry isSecret flag. Empty plaintext is
// stored as "" (not an encrypted blob), and getSecret returns "" for an absent
// or empty field (decryptString opens only a sealed value).
// Count of stored AES blobs that failed to decrypt during this boot's load.
// While non-zero, the save path refuses to replace a stored blob with "" —
// the RAM emptiness is damage, not intent, and the blob is still recoverable
// once this boot's device key opens it again.
static int sSecretLoadFailures = 0;

int secretLoadFailureCount() { return sSecretLoadFailures; }

// How this boot's load of settings.json ended (System_ConfigLoad.h). RAM is a
// trustworthy source for a full rewrite only when it is savable(): either
// readSettingsJson() completed, or there is no settings.json (first boot,
// post-erase, or a damaged file that was moved aside). Otherwise the writer
// refuses, and buildSettingsJsonDoc skips the wifi-networks rebuild so a save
// can't wipe the on-disk list with a half-loaded RAM copy.
static ConfigLoad::Status sSettingsLoad = ConfigLoad::Status::NotLoaded;

void settingsMarkLoadedOk() { sSettingsLoad = ConfigLoad::Status::AbsentOk; }

// Same contract as sSettingsLoad, for debug.json. writeDebugJson() rebuilds
// the whole file from gSettings RAM, which after a failed read holds nothing but
// COMPILED DEFAULTS — so one corrupt debug.json plus one flag change silently
// flattens the operator's entire flag set. Absent counts as loaded (RAM is
// legitimately the truth on a fresh device), so bootstrap still works.
// Consequence, matching the settings precedent: a damaged file is moved aside
// and the flags restart from defaults; a file that could not be read this boot
// (open failure, out of memory) stays, and debug saves are refused until a boot
// reads it.
static ConfigLoad::Status sDebugLoad = ConfigLoad::Status::NotLoaded;

static bool settingsBatchFileNewer(uint8_t batchBit) {
  if (batchBit == hw1_settings_batch::MAIN) return sSettingsLoad == ConfigLoad::Status::Newer;
  if (batchBit == hw1_settings_batch::DEBUG) return sDebugLoad == ConfigLoad::Status::Newer;
  return false;
}

// Guarded secret write: never replaces a stored sealed value with "" after a
// damaged load, and never persists an empty result from a FAILED encryption
// of a non-empty value (encryptString returns "" on alloc/mbedtls errors).
// prevBlob is the value that was on disk for this key (from the merge-read).
void putSecretPreserving(JsonObject obj, const char* key, const String& plaintext, const String& prevBlob) {
  bool prevIsBlob = isDeviceCipherText(prevBlob);
  if (plaintext.length() > 0) {
    String enc = encryptString(plaintext);
    if (enc.length() == 0 && prevIsBlob) {
      obj[key] = prevBlob;
      logSystemEvent("SETTINGS", "secret '%s': encryption FAILED — kept previous stored value", key);
    } else {
      obj[key] = enc;
    }
  } else if (prevIsBlob && sSecretLoadFailures > 0) {
    obj[key] = prevBlob;
    logSystemEvent("SETTINGS", "secret '%s': empty after damaged load — kept previous stored value", key);
  } else {
    // Genuine empty (never set, or explicitly cleared on a healthy boot)
    obj[key] = String("");
  }
}

void putSecret(JsonObject obj, const char* key, const String& plaintext) {
  putSecretPreserving(obj, key, plaintext, String((const char*)(obj[key] | "")));
}

String getSecret(JsonObjectConst obj, const char* key) {
  const char* enc = obj[key] | "";
  return decryptString(String(enc));
}

// Does `blob` open under `keyMaterial`? Used by selectDeviceKeyEpoch to count
// the stored secrets this boot's key opens. The key id and the tag make this
// exact: a wrong key never passes.
static bool aesBlobDecryptsWith(const String& keyMaterial, const char* blob) {
  return secretOpen(keyMaterial, blob, nullptr, nullptr) == SecretOpen::Ok;
}

// ============================================================================
// Settings Defaults
// ============================================================================

void settingsDefaults() {
  DEBUG_STORAGEF("[Settings] Initializing default settings");

  // Register ALL settings modules BEFORE applying defaults
  // This ensures all compiled modules are registered even on fresh boot
  registerAllSettingsModules();

  // ============================================================================
  // Apply defaults from all registered settings modules
  // Each subsystem owns its own defaults in its respective file:
  // - cli (System_Command.cpp): historySize
  // - wifi (System_WiFi.cpp): ssid, password, autoReconnect
  // - clock (System_Clock.cpp): ntpServer, timeZone
  // - http (System_WiFi.cpp): autoStart
  // - espnow (System_ESPNow.cpp): enabled, mesh, userSync, device, mesh role/timing
  // - automation (System_Automation.cpp): enabled
  // - debug (System_Settings.cpp): all debug flags
  // - output (System_Settings.cpp): outSerial
  // - i2c (System_I2C.cpp): bus settings, clock speeds
  // - thermal (i2csensor_mlx90640.cpp): autoStart, polling, EWMA, rotation
  // - tof (i2csensor_vl53l4cx.cpp): autoStart, polling, stability, transition
  // - imu (HAL_Motion.cpp): autoStart, polling, EWMA, orientation correction
  // - gps (i2csensor_pa1010d.cpp): autoStart, polling
  // - apds (i2csensor_apds9960.cpp): autoStart, polling
  // - gamepad (i2csensor_seesaw.cpp): autoStart, polling
  // - fmradio (i2csensor_rda5807.cpp): autoStart, polling
  // - oled (OLED_Settings.cpp): enabled, autoInit, modes, brightness
  // - led (System_NeoPixel.cpp): brightness, startup effect/color/duration
  // - power (System_Power.cpp): mode, sleep cooldown, power-save timeout
  // - bluetooth (BLE_Server.cpp): autoStart, requireAuth, deviceName
  // ============================================================================
  applyRegisteredDefaults();
}

// ============================================================================
// Apply Settings to Runtime Flags
// ============================================================================

// Settings→flag map — generated from DBG_FLAG_LIST (System_DebugFlags.h).
// Every row bearing a settingsField expands to { offsetof(Settings, field),
// DEBUG_<SYM> }, compiler-verified against the struct; the DBG_NO_SETTING
// sentinel (control bits) expands to nothing. Fields that raise a flag a
// prior row already carries live in DBG_FLAG_EXTRA_SETTINGS (debugAuthCookies
// also raises DEBUG_AUTH). Deliberately unconditional: feature-gated flags
// (LLM) keep their rows on every build — zero conditional compilation inside
// generated tables, so one green build proves the whole map.
struct DebugFlagMapping { size_t settingOffset; DebugFlagMask flag; };
// DEBUG_##SYM is pasted HERE, at the first macro level, before SYM is ever
// re-scanned as a plain argument — several row symbols (INPUT, ...) collide
// with Arduino core macros and would otherwise expand to their pin-mode
// values inside the deferred call.
#define DBG_MAP_ROW_0(constName, field) { offsetof(Settings, field), constName },
#define DBG_MAP_ROW_1(constName, field)
#define DBG_MAP(SYM, bit, BANK, parentBit, tag, field, ...) \
  DBG_PP_CAT(DBG_MAP_ROW_, DBG_SF_IS_NONE(field))(DEBUG_##SYM, field)
#define DBG_MAP_EXTRA(field, SYM) { offsetof(Settings, field), DEBUG_##SYM },
static constexpr DebugFlagMapping kDebugMappings[] = {
  DBG_FLAG_LIST(DBG_MAP)
  DBG_FLAG_EXTRA_SETTINGS(DBG_MAP_EXTRA)
};
#undef DBG_MAP_EXTRA
#undef DBG_MAP
#undef DBG_MAP_ROW_1
#undef DBG_MAP_ROW_0
static constexpr size_t kDebugMappingCount = sizeof(kDebugMappings) / sizeof(kDebugMappings[0]);

// 127 = 126 settings-bearing flag rows + 1 extra; the ALWAYS control row
// contributes nothing. Row-for-row the hand table this replaces.
static_assert(kDebugMappingCount == 127,
              "settings→flag map row count changed — reconcile the settingsField column and DBG_FLAG_EXTRA_SETTINGS");

// Two rows mapping one Settings field means a transposed settingsField
// column or a duplicated extras row — multiple fields per flag are fine,
// multiple rows per field are not.
static constexpr bool dbgMapFieldsDistinct() {
  for (size_t i = 0; i < kDebugMappingCount; ++i)
    for (size_t j = i + 1; j < kDebugMappingCount; ++j)
      if (kDebugMappings[i].settingOffset == kDebugMappings[j].settingOffset) return false;
  return true;
}
static_assert(dbgMapFieldsDistinct(), "two settings→flag map rows claim the same Settings field");

void applySettings() {
  DEBUG_SYSTEMF("[applySettings] START");

  // Make the zone (and localtime_r()/mktime()) follow the configured rule from this point
  // on. Must happen before anything formats or schedules a local time —
  // without it the C library defaults to UTC and only setupNtp()'s
  // configTime() (WiFi-only) would ever correct it. See Clock::applyTimezone.
  Clock::applyTimezone();

  // Apply the one persisted output lane (SERIAL). Every other lane is
  // runtime state and must survive applySettings re-runs (setup wizard,
  // first-time setup): WEB tracks the HTTP server lifecycle (raised in
  // startHttpServer, cleared by httpstop/closewifi), FILE opens and closes
  // with `log start`/`log stop`, BLE and G2 are per-session opt-in streams
  // (outble/outg2). OLED is deliberately absent: the OLED console is gated
  // by msg->routing only — see the System_Debug.h charter.
  // One atomic update: applySettings runs on cmd_exec and on the main loop,
  // and a lane another task opens or closes meanwhile (`log start`, a BLE
  // session end) must stay as that task left it. A failed exchange reloads
  // outputLanes, so the next round starts from the newer value.
  const uint32_t runtimeLanes = MSG_ROUTE_WEB | MSG_ROUTE_FILE | MSG_ROUTE_BLE | MSG_ROUTE_G2;
  const uint32_t serialLane = gSettings.outSerial ? MSG_ROUTE_SERIAL : 0;
  uint32_t outputLanes = gOutputFlags.load();
  while (!gOutputFlags.compare_exchange_weak(outputLanes, (outputLanes & runtimeLanes) | serialLane)) {}

  // Apply debug settings to runtime flags using the generated map above.
  // Multiple settings can map to the same flag (debugAuth and
  // debugAuthCookies both → DEBUG_AUTH); the loop only ever ORs bits in,
  // so row order is immaterial.
  setDebugFlags(0);  // Start with no flags, then enable based on settings
  const uint8_t* base = reinterpret_cast<const uint8_t*>(&gSettings);
  for (const auto& m : kDebugMappings) {
    if (*reinterpret_cast<const bool*>(base + m.settingOffset)) {
      setDebugFlag(m.flag);
    }
  }

  // Mirror every bitless sub-flag from the persistent layer (gSettings) into
  // the runtime layer (gDebugSubFlags). The layers are distinct on purpose —
  // `temp` toggles write only the runtime member — and boot is the one point
  // where they must agree. Generated from DBG_SUBBOOL_LIST.
#define DBG_SUB_MIRROR(SYM, subField, settingsField, PARENT_SYM, ...) \
  gDebugSubFlags.subField = gSettings.settingsField;
  DBG_SUBBOOL_LIST(DBG_SUB_MIRROR)
#undef DBG_SUB_MIRROR

  // Recompute every aggregated parent bit (DBG_AGG_FAMILY_LIST). The full
  // sweep is safe here and only here: the mask was just rebuilt from
  // gSettings, so no temp-set bits exist to clobber — and bit==setting for
  // every mapped row, which reduces the BT/SR runtime child-bit terms to the
  // settings-only expressions this block previously spelled out per family.
  dbgRecomputeAllParents();
#if ENABLE_ESP_SR
  // Sync the legacy integer level from the new bool flags so existing
  // SR_DBG_L / SR_INFO_L call sites in System_ESPSR keep producing output.
  srSyncDebugLevel();
#endif

  // Apply severity-based log level from settings
  {
    int lvl = gSettings.logLevel;
    if (lvl < LOG_LEVEL_ERROR) lvl = LOG_LEVEL_ERROR;
    if (lvl > LOG_LEVEL_DEBUG) lvl = LOG_LEVEL_DEBUG;
    gSettings.logLevel = lvl;
    applyLogLevel((uint8_t)lvl);
  }

  // TLS/HTTPS framework log verbosity is gated by DEBUG_HTTPS, independent of
  // the global log level (mbedtls logs disconnects at ERROR, which the global
  // level can't drop below). OFF (default) → ESP_LOG_NONE for those tags.
  applyHttpsLogLevels(gSettings.debugHttps);

  // The radio stacks' own tags (ESP-Hosted, the C6 console, Bluedroid,
  // BLE_COEX): ERROR unless debugwifidriver / debugbluetoothcore is on, a saved
  // esplog level over both. The boot's esplog apply follows in hardwareone_setup().
  applyRadioStackLogLevels();

  DEBUG_SYSTEMF("[applySettings] Applied debug flags");

  // Apply ESP-NOW mode from settings (directly to gEspNow if initialized)
#if ENABLE_ESPNOW
  if (gEspNow) {
    gEspNow->mode = gSettings.espnowmesh ? ESPNOW_MODE_MESH : ESPNOW_MODE_DIRECT;
  }
#endif

  // Push persisted Maps defaults into the live runtime variables.
#if ENABLE_MAPS
  mapsApplyPersistedSettings();
#endif

  // Apply power mode from settings. The saved oledBrightness is the user's
  // value; re-applying the saved mode must not overwrite it.
  applyPowerMode(gSettings.powerMode, /*setDisplayBrightness=*/false);

  DEBUG_SYSTEMF("Settings applied (I2C hardware config skipped - requires sensor restart to apply)");
}

// ============================================================================
// Build Settings JSON Document
// ============================================================================

bool buildSettingsJsonDoc(JsonDocument& doc, bool excludePasswords, bool mainFileOnly) {
  // Stamp firmware version so we know which build last wrote this file
  doc["firmwareVersion"] = SelfDevice::firmwareVersion();

  // NOTE: All top-level settings are now owned by their respective modules.
  // NOTE: webCliHistorySize/oledCliHistorySize -> cli module
  // NOTE: all wifi settings -> wifi module

  // wifiPrimarySSID: runtime-only convenience field for web UI (not saved, not a setting)
#if ENABLE_WIFI
  // Only while joined: unjoined, SSID() asks the AP and gets an error (an RPC
  // to the C6 on the P4X-EYE) for an empty answer.
  if (wifiStaJoined()) {
    String cur = wifiStaSsid();
    if (cur.length() > 0) {
      doc["wifiPrimarySSID"] = cur;
    }
  }
#endif

  // NOTE: wifiAutoStart is owned by the wifi module (written under the
  //       "network.wifi" section). The legacy single-network wifiSsid/
  //       wifiPassword fields are gone (removed 2026-07-20).
  // NOTE: ntpServer + timeZone are owned by the clock module
  //       ("system.time"), which is registered unconditionally so the timezone
  //       still persists on a build with ENABLE_WIFI == 0.
  // NOTE: automationAutoStart is owned by the automation module.
  // NOTE: power{} is owned by the power module.

  // Debug flags are now handled by modular registry - no manual fallbacks needed
  // Output settings are now handled by modular registry - no manual fallbacks needed

  // Thermal settings now handled by modular registry
  // Write registered module settings here so section lands at the root,
  // before ToF/hardware/oled/wifiNetworks blocks
  {
    // mainFileOnly excludes own-file modules (debug) from settings.json; the
    // web/bond/G2 callers keep allFiles=true so their payloads still carry debug.
    size_t registeredCount = writeRegisteredSettings(doc, nullptr, /*allFiles=*/!mainFileOnly);
    if (registeredCount > 0) {
      DEBUG_STORAGEF("[Settings] Wrote %zu settings from registered modules", registeredCount);
    }
    
    // If building for web API, remove secret fields from all modules
    if (excludePasswords) {
      size_t modCount = 0;
      const SettingsModule** mods = getSettingsModules(modCount);
      for (size_t m = 0; m < modCount; m++) {
        const SettingsModule* mod = mods[m];
        if (!mod) continue;
        
        // Walk dotted jsonSection path (e.g. "hardware.sensors.camera")
        // Use create-or-get so we get a mutable handle for .remove() below.
        JsonObject section = jsonPathCreate(doc, mod->jsonSection);
        if (section.isNull()) continue;

        for (size_t i = 0; i < mod->count; i++) {
          const SettingEntry* e = &mod->entries[i];
          if (e->isSecret && e->type == SETTING_STRING) {
            // Remove secret field from web API response
            JsonObject target = section;
            if (e->group) {
              target = target[e->group].as<JsonObject>();
              if (target.isNull()) continue;
            }
            target.remove(e->jsonKey);
          }
        }
      }
    }
  }

  // BLE peers — nested under bluetooth.peers; serialised by BLE_Peers
  // since the structure is one level deeper than the SettingsModule
  // registry handles. See BLE_Peers.h.
#if ENABLE_BLUETOOTH
  blePeersWriteJson(doc);
#endif

  // ESP-NOW meshes — array-of-struct, serialised by System_ESPNow for the
  // same reason as BLE peers. Persists gSettings.meshes[] and the per-mesh
  // bond arrays under doc["espnow"]["meshes"] / doc["espnow"]["bondsByMesh"].
#if ENABLE_ESPNOW
  espnowMeshesWriteJson(doc, excludePasswords);
#endif

  // Only a completed load (or a confirmed absent file) makes RAM authoritative.
  // The owner also writes an empty list, so removing the last network persists,
  // and leaves the on-disk section intact when WiFi is unavailable.
  if (ConfigLoad::savable(sSettingsLoad)) {
    if (!wifiNetworksWriteJson(doc, excludePasswords)) return false;
  }
  return true;
}

// ============================================================================
// Write Settings to JSON File
// ============================================================================

struct JsonSnapshotWriteResult {
  const char* failure;
  size_t expectedBytes;
  size_t bytesWritten;
  size_t observedBytes;
  bool writeError;
};

// Callers serialize document preparation. The filesystem guard covers the
// temporary's lifetime and reuses an outer per-user transaction lock. Stream
// directly to File without allocating a second serialized document.
static JsonSnapshotWriteResult writeJsonSnapshot(const JsonDocument& doc,
                                                 const char* destination,
                                                 const char* temporary,
                                                 const char* owner) {
  const char* failure = doc.overflowed() ? "overflow" : nullptr;
  const size_t expectedBytes = failure ? 0 : measureJson(doc);
  size_t bytesWritten = 0;
  size_t observedBytes = 0;
  bool writeError = false;
  if (!failure && expectedBytes == 0) failure = "serialize";

  if (!failure) {
    // One lock covers the fixed temp's lifetime, including failed cleanup.
    // Guarded VFS calls reuse this lock when called from the same task.
    FsLockGuard guard(owner);
    File file = VFS::openGuarded(temporary, "w", VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, owner));
    if (!file || file.isDirectory()) {
      if (file) file.close();
      failure = "open";
    } else {
      bytesWritten = serializeJson(doc, file);
      file.flush();
      observedBytes = file.size();
      // Print's write-error flag is set only by subclasses that call
      // setWriteError(); the Arduino LittleFS/SD File never does, so on the
      // device the byte-count and size checks below are the real gate. The
      // term stays for File implementations that do report.
      writeError = file.getWriteError() != 0;
      file.close();

      // Arduino File cannot report flush/close success. Check every available
      // completion signal before allowing the temp to replace the live file.
      if (bytesWritten != expectedBytes || observedBytes != expectedBytes || writeError) {
        failure = "serialize";
      } else if (!VFS::renameGuarded(temporary, destination, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, owner))) {
        failure = "rename";
      }
    }
    if (failure) {
      // Best-effort cleanup never deletes or rewrites the previous snapshot.
      VFS::removeGuarded(temporary, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, owner));
    }
  }

  return {failure, expectedBytes, bytesWritten, observedBytes, writeError};
}

// Full settings writers hold SettingsFileWriteGuard across preparation and
// replacement. Their root temporary paths remain covered by boot cleanup.
// Keep their failure events separate from per-user saves and transactions.
static bool writeSettingsSnapshot(const JsonDocument& doc,
                                  const char* destination,
                                  const char* temporary,
                                  const char* owner) {
  const JsonSnapshotWriteResult result = writeJsonSnapshot(doc, destination, temporary, owner);
  if (!result.failure) return true;
  // Report after releasing the filesystem lock; never log document contents.
  ERROR_STORAGEF("Save failed for %s (%s): serialized=%zu, size=%zu, expected=%zu, writeError=%d",
                 destination, result.failure, result.bytesWritten, result.observedBytes,
                 result.expectedBytes, result.writeError);
  logSystemEvent("SETTINGS", "save FAILED for %s (%s): serialized=%zu, size=%zu, expected=%zu, writeError=%d",
                 destination, result.failure, result.bytesWritten, result.observedBytes,
                 result.expectedBytes, result.writeError);
  systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, result.failure, destination);
  return false;
}

// G-38: a settings or per-user credential file that no longer parses is moved
// aside, never deleted and never left in place. Left in place it froze the
// device: every settings save was refused (rightly, a rebuild from RAM would
// flatten it), so factoryreset could not persist its pipe-secret clear and
// stopped, and an unreadable user_settings/<id>.json failed every login of that
// account with no event. Once moved, the path is absent, which every loader
// already treats as the bootstrap case, and the damaged bytes stay readable in
// the file manager. The newest copy is <file>.corrupt-1; at most
// kCorruptQuarantineKeep are kept so a file that keeps failing cannot fill flash.
// Callers hold the filesystem lock and never quarantine a NoMemory parse (the
// file is intact; this boot is short of heap).
static constexpr unsigned kCorruptQuarantineKeep = 3;
// Makes room for a new kept copy <path>.<kind>-1: drops the oldest and shifts
// the rest up one. Returns the freed name.
static String rotateKeptCopies(const String& path, const char* kind, const AuthContext& auth) {
  auto slot = [&path, kind](unsigned n) {
    char name[96];
    snprintf(name, sizeof(name), "%s.%s-%u", path.c_str(), kind, n);
    return String(name);
  };
  const String oldest = slot(kCorruptQuarantineKeep);
  if (VFS::existsGuarded(oldest, auth)) (void)VFS::removeGuarded(oldest, auth);
  for (unsigned n = kCorruptQuarantineKeep - 1; n > 0; --n) {
    const String from = slot(n);
    if (VFS::existsGuarded(from, auth)) (void)VFS::renameGuarded(from, slot(n + 1), auth);
  }
  return slot(1);
}

bool quarantineCorruptFile(const String& path, const AuthContext& auth, String& movedTo) {
  movedTo = rotateKeptCopies(path, "corrupt", auth);
  return VFS::renameGuarded(path, movedTo, auth);
}

// See System_Settings.h. The copy is checked against the source's size before
// it counts; an incomplete one is removed.
bool keepPartialOriginal(const String& path, const AuthContext& auth, String& copiedTo) {
  copiedTo = rotateKeptCopies(path, "partial", auth);
  File in = VFS::openGuarded(path, "r", auth);
  if (!in) return false;
  const size_t expected = in.size();
  size_t copied = 0;
  bool complete = false;
  File out = VFS::openGuarded(copiedTo, "w", auth, true);
  if (out) {
    char chunk[256];
    size_t n;
    bool wrote = true;
    while (wrote && (n = in.readBytes(chunk, sizeof(chunk))) > 0) {
      wrote = out.write((const uint8_t*)chunk, n) == n;
      copied += n;
    }
    out.flush();
    complete = wrote && copied == expected && !out.getWriteError() && out.size() == expected;
    out.close();
  }
  in.close();
  if (!complete) (void)VFS::removeGuarded(copiedTo, auth);
  return complete;
}

// ConfigLoad::reportNewer (System_ConfigLoad.h). A path is remembered by a
// 32-bit hash, so a store that reads its file on every request (users.json,
// a collect index) says it once per boot, not once per read.
static constexpr uint8_t kNewerFileSlots = 16;
static uint32_t sNewerFileHashes[kNewerFileSlots] = {};
static uint8_t sNewerFileCount = 0;
static portMUX_TYPE sNewerFileMux = portMUX_INITIALIZER_UNLOCKED;

void ConfigLoad::reportNewer(const char* path, uint32_t schema) {
  if (!path) path = "?";
  uint32_t hash = 2166136261u;  // FNV-1a
  for (const char* c = path; *c; ++c) hash = (hash ^ (uint8_t)*c) * 16777619u;
  bool first = true;
  portENTER_CRITICAL(&sNewerFileMux);
  for (uint8_t i = 0; i < sNewerFileCount; ++i) {
    if (sNewerFileHashes[i] == hash) first = false;
  }
  if (first && sNewerFileCount < kNewerFileSlots) sNewerFileHashes[sNewerFileCount++] = hash;
  portEXIT_CRITICAL(&sNewerFileMux);
  if (!first) return;
  char what[24];
  if (schema == ConfigLoad::kSchemaNotANumber) strlcpy(what, "not a number", sizeof(what));
  else snprintf(what, sizeof(what), "%lu", (unsigned long)schema);
  WARN_STORAGEF("%s is from a newer firmware (schema %s; this one reads %lu): left unchanged and not saved",
                path, what, (unsigned long)ConfigLoad::kStateSchema);
  logSystemEvent("FS", "%s is from a newer firmware (schema %s; this one reads %lu): left unchanged, not saved",
                 path, what, (unsigned long)ConfigLoad::kStateSchema);
}

uint8_t ConfigLoad::newerFileCount() {
  portENTER_CRITICAL(&sNewerFileMux);
  const uint8_t n = sNewerFileCount;
  portEXIT_CRITICAL(&sNewerFileMux);
  return n;
}

// Set when readSettingsJson() found an on-disk firmwareVersion that differs
// from the running build. Cleared when settingsRestampFirmwareVersion()
// succeeds, or when a later complete writeSettingsJson() stamps the running
// version through buildSettingsJsonDoc(). A failed re-stamp leaves it set and
// arms the main-file retry; the next boot derives it again if that retry
// never lands.
static bool sSettingsVersionRestampPending = false;

static bool writeSettingsJsonImpl(bool clearPipeCredentials) {
  if (!filesystemReady) return false;

  SettingsFileWriteGuard writeGuard;
  if (!writeGuard) {
    ERROR_STORAGEF("Could not acquire settings file writer lock");
    return false;
  }

  // Refuse to rebuild the file from RAM when this boot never successfully read
  // it. A savable sSettingsLoad means exactly "RAM is a trustworthy source for a
  // full rewrite": Ok at the end of a successful load, AbsentOk on the no-file
  // boot path where RAM legitimately IS the truth.
  //
  // Without this, a single unreadable settings.json becomes permanent loss. RAM
  // holds nothing but compiled defaults, and buildSettingsJsonDoc() destroys
  // and rebuilds three sections from it - blePeersWriteJson() and
  // espnowMeshesWriteJson() both .to<>() their objects, and every registered
  // scalar is stamped from gSettings - so the merge-read cannot recover any of
  // it. On a WiFi device the trigger used to fire ~2 s into boot without anyone
  // asking for it: a successful association called saveWifiNetworks(), which
  // landed here (that save is gone since 2026-11-22; the next setting any
  // command changes lands here just the same). Bluetooth pairings and the
  // whole ESP-NOW mesh/bond config were gone before an operator could notice
  // the file was damaged.
  //
  // The guard belongs here rather than on each section: this is the single
  // choke point every destructive rebuild passes through, and covering the
  // registered scalars is only possible from here.
  //
  // Consequence worth knowing: after a failed load the device is read-only for
  // settings until it reboots with a readable file. That is the intended trade
  // - the damaged file is preserved for recovery instead of being flattened -
  // and the refusal is logged every time rather than being silent.
  if (sSettingsLoad == ConfigLoad::Status::Newer) {
    // Read-only for this boot: the file is a newer firmware's (reported once
    // at load). Settings changed meanwhile stay in RAM until a reboot.
    DEBUG_STORAGEF("[Settings] save skipped: settings.json is from a newer firmware");
    return false;
  }
  if (!ConfigLoad::savable(sSettingsLoad)) {
    ERROR_STORAGEF("save REFUSED: this boot never loaded settings.json (%s); "
                   "writing defaults would destroy peers/meshes on disk",
                   ConfigLoad::statusName(sSettingsLoad));
    logSystemEvent("SETTINGS",
                   "save REFUSED - this boot never loaded settings.json (%s); "
                   "writing defaults would destroy peers/meshes on disk",
                   ConfigLoad::statusName(sSettingsLoad));
    systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, "load_failed",
                    "refused to overwrite an unread settings.json");
    return false;
  }

  // Pause sensor polling during settings I/O. Kept as explicit pause/resume
  // (not the RAII guard) — this function has many exit paths that resume at
  // different points; mechanically swapping them would risk altering behavior.
  pollPause();

  DEBUG_STORAGEF("[Settings] Writing to file using ArduinoJson");

  // Build JSON document (5120 bytes for settings + encrypted WiFi passwords)
  PSRAM_JSON_DOC(doc);
  
  // CRITICAL: Read existing settings first to preserve orphaned sensor sections
  // This allows settings from disabled sensors to persist and show as grayed-out in UI
  if (VFS::existsGuarded(SETTINGS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.write"))) {
    fsLock("settings.read_for_merge");
    File existingFile = VFS::openGuarded(SETTINGS_JSON_FILE, "r", VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.write"));
    if (existingFile) {
      DeserializationError err = deserializeJson(doc, existingFile);
      existingFile.close();
      // G-38: a file damaged after this boot loaded it is quarantined, and the
      // save continues as for an absent file. RAM is authoritative here (the
      // load gate above passed), and the old bytes, including any orphaned
      // sections, survive in the quarantine copy rather than being flattened.
      // Without this every later save, factoryreset's included, was refused
      // until a reboot. NoMemory (file intact) and a failed rename still refuse.
      bool quarantined = false;
      if (err && err != DeserializationError::NoMemory) {
        String movedTo;
        quarantined = quarantineCorruptFile(
            SETTINGS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.write"), movedTo);
        if (quarantined) {
          doc.clear();
          ERROR_STORAGEF("on-disk settings.json is unparseable (%s) - quarantined to %s",
                         err.c_str(), movedTo.c_str());
          logSystemEvent("SETTINGS",
                         "on-disk settings.json unparseable (%s) - quarantined to %s; "
                         "saving the loaded settings", err.c_str(), movedTo.c_str());
          systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, SETTINGS_JSON_FILE,
                          "unparseable at save - quarantined");
        }
      }
      if (err && !quarantined) {
        // ABORT. This used to be `doc.clear(); // Start fresh if parse failed`
        // and then fall through to buildSettingsJsonDoc(), which is how an
        // unreadable settings.json got silently replaced by whatever RAM
        // happened to hold. The old log line said "unregistered sections
        // dropped", which badly understated it: with the document cleared,
        // EVERY section is dropped and only live RAM is written back. On a
        // boot whose load failed, live RAM is compiled defaults - so the file
        // came back valid, well-formed, and empty of the user's BLE peers,
        // ESP-NOW meshes and every registered setting.
        //
        // Observed 2026-08-07: an intentionally truncated settings.json
        // survived three reboots untouched, then one `wifiadd` triggered
        // saveWifiNetworks() -> here, and the file was gutted.
        //
        // Refusing is strictly better. A file we cannot parse is a file whose
        // contents we cannot preserve, so replacing it can only lose data.
        // (G-38: reached now only when the quarantine above could not move the
        // file aside, or the parse ran out of memory.)
        // ERROR_ rather than WARN_ so this reaches errors.log, which is fed by
        // the "[ERROR]" prefix in the log_out task.
        ERROR_STORAGEF("save REFUSED: on-disk settings.json is unparseable (%s) "
                       "- refusing to replace it from RAM", err.c_str());
        logSystemEvent("SETTINGS",
                       "save REFUSED - on-disk settings.json unparseable (%s); "
                       "file left intact for recovery", err.c_str());
        systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, "merge_read_failed",
                        "on-disk file unparseable; save refused");
        fsUnlock();
        pollResume();
        return false;
      } else if (!quarantined) {
        INFO_STORAGEF("Loaded existing settings for merge (preserving orphaned sections)");
      }
    } else {
      fsUnlock();
      ERROR_STORAGEF("save REFUSED: cannot open existing settings.json for merge");
      logSystemEvent("SETTINGS", "save REFUSED - cannot read existing settings.json; file left intact");
      systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, "merge_read_failed",
                      "cannot open existing settings.json; save refused");
      // A refused open is transient (descriptor or cache memory), unlike an
      // unparseable file: keep the main file dirty so the background retry
      // writes it once the open succeeds, whichever caller asked for this save.
      retainSettingsWriteRetry(hw1_settings_batch::MAIN);
      pollResume();
      return false;
    }
    fsUnlock();
  }

  // A file replaced since this boot loaded it (a restore) by one from a newer
  // firmware is left as it is.
  if (ConfigLoad::classifySchema(ConfigLoad::storedSchema(doc)) == ConfigLoad::Status::Newer) {
    ConfigLoad::reportNewer(SETTINGS_JSON_FILE, ConfigLoad::storedSchema(doc));
    pollResume();
    return false;
  }
  // First key of a new file; an existing marker keeps its place.
  doc["schema"] = ConfigLoad::kStateSchema;

  // Now build/overwrite with current settings (orphaned sections remain untouched).
  // mainFileOnly=true → debug is excluded (it persists in DEBUG_JSON_FILE now).
  if (!buildSettingsJsonDoc(doc, /*excludePasswords=*/false, /*mainFileOnly=*/true)) {
    ERROR_STORAGEF("Could not snapshot saved WiFi networks for settings");
    logSystemEvent("SETTINGS", "save FAILED (WiFi snapshot unavailable) — settings NOT persisted");
    systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, "snapshot", "settings.json");
    pollResume();
    return false;
  }

  if(clearPipeCredentials) {
    // Merge preserves disabled modules. Factory reset must also revoke a pipe
    // credential saved by an earlier Bluetooth-enabled firmware.
    // The key lists belong to the module that writes them (BLE_PhonePipeKeys.h).
    JsonObject bluetooth=doc["network"]["bluetooth"].as<JsonObject>();
    for(const char* key:hw1pipekeys::kPhonePipeSecretKeys)bluetooth.remove(key);
    JsonObject phone=bluetooth["peers"]["phone"].as<JsonObject>();
    for(const char* key:hw1pipekeys::kPhonePipeEnrollmentKeys)phone.remove(key);
  }

  // Remove runtime-only fields that must never be persisted to disk
  doc.remove("wifiPrimarySSID");

  // Debug now lives in DEBUG_JSON_FILE. Strip any stale system.debug block the
  // merge-read carried in from a pre-split settings.json so it can't linger here
  // or burn the 5120-byte budget. No-op once the on-disk file is already clean.
  { JsonObject sysObj = doc["system"].as<JsonObject>(); if (!sysObj.isNull()) sysObj.remove("debug"); }

  if (!writeSettingsSnapshot(doc, SETTINGS_JSON_FILE, "/system/settings.tmp", "settings.write")) {
    pollResume();
    return false;
  }

  // The full document carries the running firmwareVersion, so a pending
  // re-stamp is satisfied by this save (same writer guard as the re-stamp).
  sSettingsVersionRestampPending = false;
  DEBUG_STORAGEF("[Settings] Write complete");
  pollResume();
  
  // Recompute local settings hash so bond heartbeats reflect the change
#if ENABLE_ESPNOW && ENABLE_BONDED_MODE
  { extern void computeBondLocalSettingsHash(); computeBondLocalSettingsHash(); }
#endif

  // A complete full-file snapshot supersedes any older failed immediate write
  // for this file. Clear its retained retry bit while the shared writer guard
  // still establishes ordering with every other full writer.
  clearSettingsWriteRetry(hw1_settings_batch::MAIN);
  return true;
}

bool writeSettingsJson() {return writeSettingsJsonImpl(false);}
bool writeSettingsJsonForFactoryReset() {return writeSettingsJsonImpl(true);}
bool settingsJsonIsNewer() {return sSettingsLoad == ConfigLoad::Status::Newer;}

// ============================================================================
// Debug settings file (DEBUG_JSON_FILE = /system/debug.json)
// ============================================================================
// Debug flags were split out of settings.json: 157 flags were ~half of the
// shared 5120-byte settings doc and every toggle rewrote the whole file. They
// persist here instead. The debug module keeps jsonSection "system.debug", so
// the in-RAM buildSettingsJsonDoc(scope=ALL) doc feeding /api/settings, the bond
// mirror, and G2 is UNCHANGED — only the on-disk file layout differs. This file
// has no secrets and no cross-section invariants, so it needs no merge-read and
// no crypto: the debug module fully owns it.

static void buildDebugJsonDoc(JsonDocument& doc) {
  doc["schema"] = ConfigLoad::kStateSchema;
  doc["firmwareVersion"] = SelfDevice::firmwareVersion();
  registerAllSettingsModules();  // idempotent; safe if this runs before the main load
  writeRegisteredSettings(doc, DEBUG_JSON_FILE, /*allFiles=*/false);  // debug module only
}

bool writeDebugJson() {
  if (!filesystemReady) return false;

  SettingsFileWriteGuard writeGuard;
  if (!writeGuard) {
    ERROR_STORAGEF("Could not acquire settings file writer lock for debug.json");
    return false;
  }
  if (sDebugLoad == ConfigLoad::Status::Newer) {
    DEBUG_STORAGEF("[Settings] debug save skipped: debug.json is from a newer firmware");
    return false;
  }
  if (!ConfigLoad::savable(sDebugLoad)) {
    ERROR_STORAGEF("debug save REFUSED: this boot never loaded %s (%s); writing compiled "
                   "defaults would destroy the operator's flag set", DEBUG_JSON_FILE,
                   ConfigLoad::statusName(sDebugLoad));
    logSystemEvent("SETTINGS", "debug.json save REFUSED - this boot never loaded it (%s)",
                   ConfigLoad::statusName(sDebugLoad));
    systemEventPost(SYSEVT_SETTINGS_SAVE_FAILED, "load_failed", DEBUG_JSON_FILE);
    return false;
  }
  pollPause();

  PSRAM_JSON_DOC(doc);
  buildDebugJsonDoc(doc);

  if (!writeSettingsSnapshot(doc, DEBUG_JSON_FILE, "/system/debug.tmp", "settings.write")) {
    pollResume();
    return false;
  }

  pollResume();

  // A debug flag is a user-visible setting, so keep the bond dirty-hash in sync
  // (writeSettingsJson does the same). The hash content still includes debug via
  // buildSettingsJsonDoc(scope=ALL); this just re-fires the recompute trigger.
#if ENABLE_ESPNOW && ENABLE_BONDED_MODE
  { extern void computeBondLocalSettingsHash(); computeBondLocalSettingsHash(); }
#endif
  clearSettingsWriteRetry(hw1_settings_batch::DEBUG);
  return true;
}

bool readDebugJson() {
  if (!filesystemReady) {
    sDebugLoad = ConfigLoad::Status::NotMounted;
    return false;
  }
  if (!VFS::existsGuarded(DEBUG_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.read"))) {
    // Absent is a SAVABLE state — RAM is legitimately the truth on a fresh
    // device, and without this the first save could never create the file.
    sDebugLoad = ConfigLoad::Status::AbsentOk;
    return false;  // absent → debug stays on the defaults applied by settingsDefaults()
  }
  pollPause();

  File file = VFS::openGuarded(DEBUG_JSON_FILE, "r", VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.read"));
  if (!file) {
    ERROR_STORAGEF("Failed to open debug settings file");
    sDebugLoad = ConfigLoad::Status::OpenFailed;
    pollResume();
    return false;
  }
  PSRAM_JSON_DOC(doc);
  DeserializationError error = deserializeJson(doc, file);
  file.close();
  if (error) {
    ERROR_STORAGEF("Debug JSON parse error: %s", error.c_str());
    sDebugLoad = ConfigLoad::classifyParse(error);
    if (ConfigLoad::damaged(sDebugLoad)) {
      // Same recovery as settings.json: nothing has been read into RAM yet, so
      // with the damaged bytes moved aside the flags run on defaults as on a
      // fresh device and the caller seeds a new file.
      String movedTo;
      bool moved;
      {
        FsLockGuard guard("settings.quarantine");
        moved = quarantineCorruptFile(
            DEBUG_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.quarantine"), movedTo);
      }
      if (moved) {
        sDebugLoad = ConfigLoad::Status::AbsentOk;
        logSystemEvent("SETTINGS", "debug.json unparseable (%s) - quarantined to %s; "
                       "debug flags on defaults", error.c_str(), movedTo.c_str());
        systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, DEBUG_JSON_FILE,
                        "unparseable at boot - quarantined, defaults loaded");
      } else {
        logSystemEvent("SETTINGS", "debug.json unparseable (%s) - quarantine rename FAILED; "
                       "file left in place", error.c_str());
        systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, DEBUG_JSON_FILE,
                        "unparseable at boot - quarantine failed");
      }
    }
    pollResume();
    return false;
  }

  // A newer firmware's file is read for the flags this one knows and never
  // written back (read-only for this boot).
  const uint32_t schema = ConfigLoad::storedSchema(doc);
  const bool newer = ConfigLoad::classifySchema(schema) == ConfigLoad::Status::Newer;
  if (newer) ConfigLoad::reportNewer(DEBUG_JSON_FILE, schema);

  registerAllSettingsModules();  // idempotent; safe if this read runs standalone
  size_t n = readRegisteredSettings(doc, DEBUG_JSON_FILE, /*allFiles=*/false);
  DEBUG_STORAGEF("[Settings] Applied %zu debug settings from debug.json", n);

  // Parsed cleanly: RAM is now a trustworthy source, unless the file is newer.
  sDebugLoad = newer ? ConfigLoad::Status::Newer : ConfigLoad::Status::Ok;
  pollResume();
  return true;
}

// ============================================================================
// Device-key check (boot)
// ============================================================================
// The at-rest key is derived from eFuse MAC + the flash chip unique ID
// (esp_flash_read_unique_chip_id), or is the board's random NVS key when that
// UID cannot be read (getDeviceEncryptionKey). There is exactly one key per
// board: no MAC-only fallback is tried or adopted. Before anything decrypts,
// count how many stored blobs it opens and log that durably
// (system-events.log) on every boot. The stored blobs are the sealed values
// of settings.json and the ESP-NOW identity file's secret. Blobs that do not
// open stay on disk untouched (putSecretPreserving).

static void collectAesBlobs(JsonVariantConst v, String* out, int cap, int& n) {
  if (n >= cap) return;
  if (v.is<JsonObjectConst>()) {
    for (JsonPairConst kv : v.as<JsonObjectConst>()) collectAesBlobs(kv.value(), out, cap, n);
  } else if (v.is<JsonArrayConst>()) {
    for (JsonVariantConst e : v.as<JsonArrayConst>()) collectAesBlobs(e, out, cap, n);
  } else if (v.is<const char*>()) {
    const char* s = v.as<const char*>();
    if (isDeviceCipherText(s) && n < cap) out[n++] = s;
  }
}

static void selectDeviceKeyEpoch(const JsonDocument& doc) {
  sSecretLoadFailures = 0;

  String blobs[9];
  int nBlobs = 0;
  collectAesBlobs(doc.as<JsonVariantConst>(), blobs, 8, nBlobs);
#if ENABLE_ESPNOW
  // The ESP-NOW identity file's secret is sealed with the same device key and
  // may be the only sealed value on the device, so it is tested with the rest
  // (the last slot is kept for it).
  if (espnowIdentityStoredSealedKey(blobs[nBlobs])) nBlobs++;
#endif

  String key = getDeviceEncryptionKey();
  int okCount = 0;
  if (key.length() > 0) {
    for (int b = 0; b < nBlobs; b++) {
      if (aesBlobDecryptsWith(key, blobs[b].c_str())) okCount++;
    }
  }
  sDeviceKeyEpochSelected = true;

  if (key.length() == 0) {
    logSystemEvent("CRYPTO", "device key: NONE (flash UID unreadable, no NVS key) — %d stored secrets PRESERVED, not opened",
                   nBlobs);
  } else if (nBlobs == 0) {
    logSystemEvent("CRYPTO", "device key: %s (fp %s) — no stored secrets to validate against",
                   sDeviceKeySource, deviceKeyFingerprint(key).c_str());
  } else {
    logSystemEvent("CRYPTO", "device key: %s (fp %s) opens %d/%d stored secrets%s",
                   sDeviceKeySource, deviceKeyFingerprint(key).c_str(),
                   okCount, nBlobs,
                   okCount == nBlobs ? "" : " — UNREADABLE SECRETS PRESERVED, not clobbered");
  }
  secureClearString(key);
}

void ensureDeviceKeyEpochSelected() {
  if (sDeviceKeyEpochSelected) return;
  // A missing, unreadable or not-yet-parsed settings.json still gets the boot
  // check: selectDeviceKeyEpoch() always adds the ESP-NOW identity file's
  // sealed secret; this empty document simply means there are no settings
  // blobs to add. With no stored secrets at all, this only logs the key source.
  JsonDocument empty;
  selectDeviceKeyEpoch(empty);
}

// ============================================================================
// Read Settings from JSON File
// ============================================================================

// sSettingsVersionRestampPending is defined beside writeSettingsJson(), which
// also clears it: a complete full save stamps the running version.

bool settingsFirmwareVersionRestampPending() {
  return sSettingsVersionRestampPending;
}

// Update ONLY firmwareVersion in the on-disk document.
//
// writeSettingsJson() rebuilds the file from live RAM via buildSettingsJsonDoc(),
// which is unsafe to call at boot for two independent reasons: state that has
// not been populated yet would be persisted as defaults, and
// putSecretPreserving() writes an empty string for a secret whose plaintext is
// empty on a healthy load, which would blank a stored credential. This path
// re-serialises the PARSED FILE with one key changed, preserving other JSON
// values, including keys this build does not know. Formatting may change;
// no live settings values are consulted.
//
// Nuance worth knowing: if this image is an OTA trial that later fails
// probation, the file briefly claims a version that is no longer running. The
// restored firmware detects the mismatch on its next boot and re-stamps
// itself, so this self-corrects; it is not worth deferring to
// otaSystemOnImageMarkedValid(), which does not exist on non-OTA builds.
bool settingsRestampFirmwareVersion() {
  // Serialize the read as well as the replacement: a full save must not run
  // between this snapshot and its promotion and then be overwritten by it.
  SettingsFileWriteGuard writeGuard;
  if (!writeGuard) {
    ERROR_STORAGEF("Could not acquire settings file writer lock for version re-stamp");
    // The lock was not taken. Arm the same retry as requestSettingsPersist
    // only when a re-stamp is actually pending, so a no-op boot call that
    // loses the lock does not schedule a full rewrite.
    if (sSettingsVersionRestampPending) {
      retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    }
    return false;
  }
  if (!sSettingsVersionRestampPending) return true;
  if (!filesystemReady) {
    retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return false;
  }

  String json;
  if (!readText(SETTINGS_JSON_FILE, json, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.restamp")) || json.length() == 0) {
    retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return false;
  }

  PSRAM_JSON_DOC(doc);
  if (deserializeJson(doc, json) != DeserializationError::Ok) {
    retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return false;
  }
  doc["firmwareVersion"] = SelfDevice::firmwareVersion();

  // The shared snapshot writer stages and checks the replacement. A failed
  // re-stamp keeps the log-only report (not the full writers' error line and
  // save-failed event, which mean a user change was lost) and arms the same
  // main-file retry setSetting uses. This call still writes the parsed
  // document with one key changed; the retry, if it runs, is a full save.
  const JsonSnapshotWriteResult result =
      writeJsonSnapshot(doc, SETTINGS_JSON_FILE, "/system/settings.tmp", "settings.restamp");
  if (result.failure) {
    logSystemEvent("SETTINGS", "firmwareVersion re-stamp FAILED (%s): serialized=%zu, size=%zu, expected=%zu",
                   result.failure, result.bytesWritten, result.observedBytes, result.expectedBytes);
    retainSettingsWriteRetry(hw1_settings_batch::MAIN);
    return false;
  }
  sSettingsVersionRestampPending = false;
  logSystemEvent("SETTINGS", "firmwareVersion re-stamped to %s",
                 SelfDevice::firmwareVersion());
  return true;
}

bool readSettingsJson() {
  DEBUG_STORAGEF("[Settings] Loading from file using ArduinoJson");

  if (!filesystemReady) {
    DEBUG_STORAGEF("[Settings] Filesystem not ready");
    sSettingsLoad = ConfigLoad::Status::NotMounted;
    return false;
  }

  // Pause sensor polling during settings I/O. Kept as explicit pause/resume
  // (not the RAII guard) — this function has many exit paths that resume at
  // different points; mechanically swapping them would risk altering behavior.
  pollPause();

  if (!VFS::existsGuarded(SETTINGS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.read"))) {
    DEBUG_STORAGEF("[Settings] File does not exist: %s", SETTINGS_JSON_FILE);
    sSettingsLoad = ConfigLoad::Status::AbsentOk;
    pollResume();
    return false;
  }

  // Open file and parse JSON directly (no intermediate String)
  File file = VFS::openGuarded(SETTINGS_JSON_FILE, "r", VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.read"));
  if (!file) {
    ERROR_STORAGEF("Failed to open settings file");
    sSettingsLoad = ConfigLoad::Status::OpenFailed;
    pollResume();
    return false;
  }

  // Use JsonDocument for parsing settings JSON
  // Size calculated: ~2.5KB base settings + ~2KB for WiFi networks with encrypted strings
  // A sealed string is hex: twice its plaintext plus 71 characters of envelope
  PSRAM_JSON_DOC(doc);
  DeserializationError error = deserializeJson(doc, file);
  file.close();

  if (error) {
    ERROR_STORAGEF("JSON parse error: %s", error.c_str());
    sSettingsLoad = ConfigLoad::classifyParse(error);
    if (!ConfigLoad::damaged(sSettingsLoad)) {
      ERROR_STORAGEF("Not enough memory to parse the settings JSON document");
    } else {
      // G-38: damaged bytes are quarantined so this boot runs on defaults
      // exactly as a fresh device does (nothing has been read into RAM yet).
      // Left in place, the save gate kept the device settings-read-only and
      // factoryreset stopped at its pipe-secret persist, with no way out
      // short of a cable erase. The caller writes the defaults.
      String movedTo;
      bool moved;
      {
        FsLockGuard guard("settings.quarantine");
        moved = quarantineCorruptFile(
            SETTINGS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "settings.quarantine"), movedTo);
      }
      if (moved) {
        settingsMarkLoadedOk();  // the path is absent now: RAM is the truth, as on a fresh device
        logSystemEvent("SETTINGS", "settings.json unparseable (%s) - quarantined to %s; "
                       "running on defaults", error.c_str(), movedTo.c_str());
        systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, SETTINGS_JSON_FILE,
                        "unparseable at boot - quarantined, defaults loaded");
      } else {
        logSystemEvent("SETTINGS", "settings.json unparseable (%s) - quarantine rename FAILED; "
                       "file left in place", error.c_str());
        systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, SETTINGS_JSON_FILE,
                        "unparseable at boot - quarantine failed");
      }
    }
    pollResume();
    return false;
  }

  // Check for overflow
  if (doc.overflowed()) {
    DEBUG_STORAGEF("[Settings] WARNING: JSON document overflowed during parsing");
  }

  DEBUG_STORAGEF("[Settings] JSON parsed successfully, applying settings");

  // A newer firmware's file: the settings this firmware knows are applied and
  // the file is never written back this boot (read-only). Wi-Fi networks,
  // logins and the mesh keep working, so the newer firmware can be put back.
  const uint32_t settingsSchema = ConfigLoad::storedSchema(doc);
  const bool settingsNewer = ConfigLoad::classifySchema(settingsSchema) == ConfigLoad::Status::Newer;
  if (settingsNewer) ConfigLoad::reportNewer(SETTINGS_JSON_FILE, settingsSchema);

  // Check if settings were written by a different firmware version
  const char* savedVersion = doc["firmwareVersion"] | "";
  const char* runningVersion = SelfDevice::firmwareVersion();
  if (settingsNewer) {
    // No re-stamp: that would rewrite the newer file.
  } else if (savedVersion[0] == '\0') {
    INFO_STORAGEF("[Settings] No firmwareVersion in settings file (pre-versioning build)");
    // Same repeated-noise problem as the mismatch branch below: with no stamp
    // this line prints on every boot forever. Stamping it once ends that and
    // gives any future migration a floor to compare against.
    sSettingsVersionRestampPending = true;
  } else if (strcmp(savedVersion, runningVersion) != 0) {
    INFO_STORAGEF("[Settings] Settings written by v%s, running v%s", savedVersion, runningVersion);
    logSystemEvent("BOOT", "settings last saved by fw v%s (now running v%s)", savedVersion, runningVersion);
    { char verBuf[48]; snprintf(verBuf, sizeof(verBuf), "%s->%s", savedVersion, runningVersion); systemEventPost(SYSEVT_FIRMWARE_CHANGED, verBuf, "settings carried over from prior firmware"); }
    // Do NOT write here. At this point the file has been parsed but
    // readRegisteredSettings() has not run yet (~30 lines below), so RAM still
    // holds nothing but applyRegisteredDefaults() values - serialising it
    // would factory-reset the device on the first boot after any OTA. The
    // caller re-stamps the single key instead, once loading is complete.
    sSettingsVersionRestampPending = true;
  }

  registerAllSettingsModules();

  // Check the device key against the stored secrets BEFORE anything decrypts.
  // It also resets the damaged-secret count, so every reader below adds to it.
  selectDeviceKeyEpoch(doc);

  // BLE peers — read before registered-modules call to avoid races; the
  // peer modules will see the data populated when they bleRegisterPeer
  // during init.
#if ENABLE_BLUETOOTH
  blePeersReadJson(doc);
#endif

  // ESP-NOW meshes — array-of-struct, deserialised by System_ESPNow.
  // Reads gSettings.meshes[] and per-mesh bond arrays. fingerprint is
  // recomputed from the label inside the read function.
#if ENABLE_ESPNOW
  sSecretLoadFailures += espnowMeshesReadJson(doc);
#endif

  // Apply settings from registered modules first (handles defaults automatically).
  // Main-file modules only — debug loads separately from DEBUG_JSON_FILE.
  size_t registeredCount = readRegisteredSettings(doc, nullptr, /*allFiles=*/false);
  if (registeredCount > 0) {
    DEBUG_STORAGEF("[Settings] Applied %zu settings from registered modules", registeredCount);
  }

  // The network owner loads records after key selection above. Keep the shared
  // damaged-secret count here so all secret writers preserve recoverable blobs.
  sSecretLoadFailures += wifiNetworksReadJson(doc);

  DEBUG_STORAGEF("[Settings] Load complete");
  // Full-array rewrites (wifi networks) now trusted, unless the file is newer.
  sSettingsLoad = settingsNewer ? ConfigLoad::Status::Newer : ConfigLoad::Status::Ok;
  pollResume();
  return true;
}

// ============================================================================
// Settings command implementations (migrated from .ino)
// ============================================================================


const char* cmd_timezone(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* out = getDebugBuffer();
  const size_t cap = 1024;
  String arg = argsInput;
  arg.trim();

  if (arg.equalsIgnoreCase("list")) {
    // One name per line, with its rule: names are a way to type a rule. The
    // list is longer than the debug buffer: its own PSRAM buffer, kept.
    static constexpr size_t kListCap = 3072;
    static char* sList = nullptr;
    if (!sList) sList = (char*)ps_alloc(kListCap, AllocPref::PreferPsram, "timezone.list");
    if (!sList) return kCommandReplyOutOfMemory;
    size_t used = (size_t)snprintf(sList, kListCap, "Time zone names (timezone <name>):");
    for (size_t i = 0; i < clockcore::kTimeZoneNameCount; ++i) {
      const int n = snprintf(sList + used, kListCap - used, "\n  %-31s %s", clockcore::kTimeZoneNames[i].name,
                             clockcore::kTimeZoneNames[i].rule);
      if (n < 0 || (size_t)n >= kListCap - used) return "Error: the time zone list does not fit its buffer";
      used += (size_t)n;
    }
    return sList;
  }

  if (arg.length() > 0) {
    const char* refused = Clock::setTimeZone(arg.c_str(), out, cap);
    if (refused) return refused;
  }

  // The rule in effect, the offset now and whether daylight time is in
  // effect. A stored text that does not parse is not the zone: UTC is.
  const time_t now = time(nullptr);
  char label[16];
  Clock::formatTzOffsetLabel(now, label, sizeof(label));
  const clockcore::TzRule zone = Clock::timeZoneRule();
  char rule[clockcore::kTzRuleMax + 1];
  Clock::timeZoneText(rule, sizeof(rule));
  int n = snprintf(out, cap, "%sTime zone: %s (%s now, %s)", arg.length() ? "Set. " : "", rule, label,
                   !zone.hasDst ? "no daylight time" : (Clock::isDaylightAt(now) ? "daylight time" : "standard time"));
  char stored[clockcore::kTzRuleMax + 2];
  if (Clock::timeZoneRefused(stored, sizeof(stored)) && n > 0 && (size_t)n < cap) {
    snprintf(out + n, cap - n, "\nThe stored time zone '%s' is not a time zone rule, so UTC is in use. "
                               "Set the zone with 'timezone <name>' ('timezone list' shows them).", stored);
  }
  return out;
}

#if ENABLE_WIFI
const char* cmd_ntpserver(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: ntpserver <host>";
  const char* p = valStr.c_str();

  // Resolve host first
  IPAddress ntpIp;
  if (!netResolveHost(p, ntpIp)) {
    snprintf(getDebugBuffer(), 1024, "Error: Cannot resolve NTP server hostname '%s'", p);
    return getDebugBuffer();
  }

  // Send a minimal NTP request to verify reachability
  WiFiUDP udp;
  byte ntpPacket[48];
  memset(ntpPacket, 0, sizeof(ntpPacket));
  ntpPacket[0] = 0b11100011;
  ntpPacket[2] = 6;
  ntpPacket[3] = 0xEC;
  udp.begin(8888);
  if (!udp.beginPacket(ntpIp, 123)) {
    udp.stop();
    snprintf(getDebugBuffer(), 1024, "Error: Cannot connect to NTP server '%s'", p);
    return getDebugBuffer();
  }
  udp.write(ntpPacket, sizeof(ntpPacket));
  if (!udp.endPacket()) {
    udp.stop();
    snprintf(getDebugBuffer(), 1024, "Error: Failed to send NTP request to '%s'", p);
    return getDebugBuffer();
  }
  unsigned long startTime = millis();
  int packetSize = 0;
  while (millis() - startTime < 5000) {
    packetSize = udp.parsePacket();
    if (packetSize >= 48) break;
    delay(10);
  }
  udp.stop();
  if (packetSize < 48) {
    snprintf(getDebugBuffer(), 1024, "Error: No response from NTP server '%s'. Server may be down or not an NTP server.", p);
    return getDebugBuffer();
  }

  setSetting(gSettings.ntpServer, p);
  setupNtp();
  snprintf(getDebugBuffer(), 1024, "NTP server set to %s (connectivity verified)", p);
  return getDebugBuffer();
}
#else
const char* cmd_ntpserver(const String& argsInput) {
  return "Error: NTP server command requires WiFi to be enabled";
}
#endif // ENABLE_WIFI

#if ENABLE_HTTP_SERVER
const char* cmd_httpAutoStart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: httpautostart <0|1>";
  const int v = parseBoolArg(valStr);
  if (v < 0) return kCommandReplyNotOnOff;
  const bool enabled = (v == 1);
  setSetting(gSettings.httpAutoStart, enabled);
  snprintf(getDebugBuffer(), 1024, "httpautostart set to %s", enabled ? "1" : "0");
  return getDebugBuffer();
}
#endif

#if ENABLE_HTTPS
const char* cmd_httpsEnabled(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String valStr = argsInput;
  valStr.trim();
  if (valStr.length() == 0) return "Error: invalid arguments — Usage: httpsenabled <0|1>";
  const int v = parseBoolArg(valStr);
  if (v < 0) return kCommandReplyNotOnOff;
  const bool enabled = (v == 1);
  setSetting(gSettings.httpsEnabled, enabled);
  snprintf(getDebugBuffer(), 1024, "httpsenabled set to %s (applies at the next web server start: reboot, or closehttp + openhttp from serial or the OLED)", enabled ? "1" : "0");
  return getDebugBuffer();
}
#endif

// ============================================================================
// Modular Settings Registry Implementation
// ============================================================================

// ============================================================================
// Debug Settings Module (for modular settings registry)
// ============================================================================

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
//
// Generated from the X-macro tables in System_DebugFlags.h (C2). Two row
// pools hold one SettingEntry per settings-backed table row, in TABLE order
// (indexed by DbgFlagIdx / DbgSubIdx); kDebugSettingEntries then PICKS rows in
// the pre-C2 hand-table order, which is a UI property in its own right
// (esp-now lists stream first, automations scheduler-first, sensor groups sit
// in card order — none of it derivable from bit order, so the order lives in
// the pick list, not the tables). The three rows that are not flag/sub-backed
// (memorysampleintervalsec, webconsole, loglevel) stay hand-written, verbatim,
// in their historical positions.
//
// Registry strings (group, jsonKey, label, cmdKey) are VERBATIM transcriptions
// carried in the table columns — never computed from symbols (NTP ↔ group
// "datetime", DISPLAY ↔ group "oled"); renaming one renames persisted
// debug.json keys.
//
// Deliberately unconditional (zero conditional compilation inside generated
// tables): the former ENABLE_LLM_BACKEND and ENABLE_BLUETOOTH+ENABLE_G2_GLASSES
// gates around the llm and g2 groups are gone, so gated-off builds carry their
// 13 keys as inert-but-present settings — plan-sanctioned
// (docs/DEBUG_FLAG_XMACRO_PLAN.md §3), and one green build proves the whole
// registry.
//
// intDefault is ENABLE_DEBUG_ALL_BY_DEFAULT — 0 in ordinary builds — for every
// generated row (and for webConsole below); a test image built with it set to
// 1 boots with everything on. In ordinary builds the C2 defaults audit
// found registry-0 is the effective persisted default for all 159 bools
// (applyRegisteredDefaults() stomps every field with the registry default at
// each boot before debug.json loads). kBootDefaultDebugFlags
// (System_Debug.cpp) encodes a SECOND, intentionally different early-boot
// default policy for 29 flags and therefore stays hand-written — no dflt
// column exists.

// Row pools — every DBG_FLAG_LIST row bearing a settingsField and every
// DBG_SUBBOOL_LIST row becomes one SettingEntry; the ALWAYS control row
// (DBG_NO_SETTING) leaves a zeroed placeholder that nothing picks. The C1
// paste rule holds: cmdIdent is stringized and the string columns consumed at
// the FIRST macro level — the only non-string token reaching the deferred
// call is the settings field name (safe: same exposure as DBG_MAP above).
#define DBG_REG_ROW_0(field, cmdStr, group, jsonKey, label) \
  { jsonKey, SETTING_BOOL, &gSettings.field, ENABLE_DEBUG_ALL_BY_DEFAULT, 0, nullptr, 0, 1, label, nullptr, false, group, cmdStr },
#define DBG_REG_ROW_1(field, cmdStr, group, jsonKey, label) {},
#define DBG_REG(SYM, bit, BANK, parentBit, tag, field, cmdIdent, group, jsonKey, label) \
  DBG_PP_CAT(DBG_REG_ROW_, DBG_SF_IS_NONE(field))(field, #cmdIdent, group, jsonKey, label)
static constexpr SettingEntry kDbgFlagRegEntry[DBG_FLAG_COUNT] = {
  DBG_FLAG_LIST(DBG_REG)
};
#undef DBG_REG
#undef DBG_REG_ROW_1
#undef DBG_REG_ROW_0

#define DBG_REG_SUB(SYM, subField, field, PARENT_SYM, cmdIdent, group, jsonKey, label) \
  { jsonKey, SETTING_BOOL, &gSettings.field, ENABLE_DEBUG_ALL_BY_DEFAULT, 0, nullptr, 0, 1, label, nullptr, false, group, #cmdIdent },
static constexpr SettingEntry kDbgSubRegEntry[DBG_SUBBOOL_COUNT] = {
  DBG_SUBBOOL_LIST(DBG_REG_SUB)
};
#undef DBG_REG_SUB

// Pickers — SYM is pasted into its dense index at the FIRST macro level (the
// C1 lesson: row symbols like INPUT collide with core macros if a bare SYM is
// ever re-scanned inside a deferred call).
#define DBG_ROW(SYM)    kDbgFlagRegEntry[DBG_##SYM]
#define DBG_SUBROW(SYM) kDbgSubRegEntry[DBG_SUB_##SYM]

static constexpr SettingEntry kDebugSettingEntries[] = {
  // --- authentication group ---
  DBG_ROW(AUTH),
  DBG_SUBROW(AUTH_SESSIONS),
  DBG_SUBROW(AUTH_COOKIES),
  DBG_SUBROW(AUTH_LOGIN),
  DBG_SUBROW(AUTH_BOOTID),
  // --- http group ---
  DBG_ROW(HTTP),
  DBG_SUBROW(HTTP_HANDLERS),
  DBG_SUBROW(HTTP_REQUESTS),
  DBG_SUBROW(HTTP_RESPONSES),
  DBG_SUBROW(HTTP_STREAMING),
  // --- https group (TLS handshake + connection-error noise from ESP-IDF) ---
  DBG_ROW(HTTPS),
  // --- sse group ---
  DBG_ROW(SSE),
  DBG_SUBROW(SSE_CONNECTION),
  DBG_SUBROW(SSE_EVENTS),
  DBG_SUBROW(SSE_BROADCAST),
  // --- wifi group ---
  DBG_ROW(WIFI),
  DBG_SUBROW(WIFI_CONNECTION),
  DBG_SUBROW(WIFI_CONFIG),
  DBG_SUBROW(WIFI_SCANNING),
  DBG_SUBROW(WIFI_DRIVER),
  // --- storage group ---
  DBG_ROW(STORAGE),
  DBG_SUBROW(STORAGE_FILES),
  DBG_SUBROW(STORAGE_JSON),
  DBG_SUBROW(STORAGE_SETTINGS),
  DBG_SUBROW(STORAGE_MIGRATION),
  DBG_SUBROW(STORAGE_PERMISSIONS),
  // --- esp-now group ---
  DBG_ROW(ESPNOW_STREAM),
  DBG_ROW(ESPNOW_CORE),
  DBG_ROW(ESPNOW_ROUTER),
  DBG_ROW(ESPNOW_MESH),
  DBG_ROW(ESPNOW_TOPO),
  DBG_ROW(ESPNOW_METADATA),
  // --- bluetooth group ---
  DBG_ROW(BLUETOOTH),
  DBG_ROW(BLUETOOTH_CORE),
  DBG_ROW(BLUETOOTH_GATT),
  DBG_ROW(BLUETOOTH_DATA),
  // --- uart group ---
  DBG_ROW(UART),
  DBG_ROW(UART_LIFECYCLE),
  DBG_ROW(UART_CONTROL),
  // --- system group ---
  DBG_ROW(SYSTEM),
  DBG_SUBROW(SYSTEM_BOOT),
  DBG_SUBROW(SYSTEM_CONFIG),
  DBG_SUBROW(SYSTEM_TASKS),
  DBG_SUBROW(SYSTEM_HARDWARE),
  // --- users group ---
  DBG_ROW(USERS),
  DBG_SUBROW(USERS_MGMT),
  DBG_SUBROW(USERS_REGISTER),
  DBG_SUBROW(USERS_QUERY),
  // --- cli group ---
  DBG_ROW(CLI),
  DBG_SUBROW(CLI_EXECUTION),
  DBG_SUBROW(CLI_QUEUE),
  DBG_SUBROW(CLI_VALIDATION),
  // --- commands group (merged command-flow + command system) ---
  DBG_ROW(CMD_FLOW),
  DBG_ROW(COMMAND_SYSTEM),
  DBG_SUBROW(CMDFLOW_ROUTING),
  DBG_SUBROW(CMDFLOW_QUEUE),
  DBG_SUBROW(CMDFLOW_CONTEXT),
  // --- performance group ---
  DBG_ROW(PERFORMANCE),
  DBG_SUBROW(PERF_STACK),
  DBG_SUBROW(PERF_HEAP),
  DBG_SUBROW(PERF_TIMING),
  // --- automations group ---
  DBG_ROW(AUTOMATIONS),
  DBG_ROW(AUTO_SCHEDULER),
  DBG_ROW(AUTO_EXEC),
  DBG_ROW(AUTO_CONDITION),
  DBG_ROW(AUTO_TIMING),
  // --- per-sensor groups (each sensor gets its own card in the debug UI) ---
  DBG_ROW(CAMERA),
  DBG_ROW(CAMERA_LIFECYCLE),
  DBG_ROW(CAMERA_CAPTURE),
  DBG_ROW(CAMERA_SETTINGS),
  DBG_ROW(CAMERA_VIDEO),
  // DEBUG_DISPLAY now catches every OLED-internal log line (~106 callsites
  // across OLED_Utils.cpp): keyboard input, mode transitions + entry hooks,
  // menu construction, gamepad input handling on OLED, render dispatch, I2C
  // discovery + probe results, boot animation sequence. The earlier era when
  // OLED state events were misclassified through DEBUG_USERSF is gone (see
  // commit message for the migration).
  //
  // What this flag does NOT catch: events that *happen via* OLED but belong
  // to another subsystem semantically (login = USERS, settings save = SYSTEM,
  // map rendering = MAPS). Those still log through their owner flag — grep
  // `[CMD] *@oled:` in command-audit.log if you want every OLED-triggered
  // command regardless of the underlying event type.
  DBG_ROW(DISPLAY),
  DBG_ROW(NOTIFICATIONS),
  // --- microphone group ---
  DBG_ROW(MICROPHONE),
  DBG_ROW(MIC_LIFECYCLE),
  DBG_ROW(MIC_POLLING),
  DBG_ROW(MIC_VALUES),
  // --- gps group ---
  DBG_ROW(GPS),
  DBG_ROW(GPS_LIFECYCLE),
  DBG_ROW(GPS_POLLING),
  DBG_ROW(GPS_VALUES),
  // --- rtc group ---
  DBG_ROW(RTC),
  DBG_ROW(RTC_LIFECYCLE),
  DBG_ROW(RTC_POLLING),
  DBG_ROW(RTC_VALUES),
  // --- presence group ---
  DBG_ROW(PRESENCE),
  DBG_ROW(PRESENCE_LIFECYCLE),
  DBG_ROW(PRESENCE_POLLING),
  DBG_ROW(PRESENCE_VALUES),
  // --- fm radio group ---
  DBG_ROW(FMRADIO),
  DBG_ROW(FMRADIO_LIFECYCLE),
  DBG_ROW(FMRADIO_POLLING),
  DBG_ROW(FMRADIO_VALUES),
  // --- thermal group ---
  DBG_ROW(THERMAL),
  DBG_ROW(THERMAL_LIFECYCLE),
  DBG_ROW(THERMAL_POLLING),
  DBG_ROW(THERMAL_VALUES),
  // --- imu group ---
  DBG_ROW(IMU),
  DBG_ROW(IMU_LIFECYCLE),
  DBG_ROW(IMU_POLLING),
  DBG_ROW(IMU_VALUES),
  // --- input abstraction group (HAL_Input + OLED input dispatch) ---
  DBG_ROW(INPUT),
  DBG_ROW(INPUT_LIFECYCLE),
  DBG_ROW(INPUT_POLLING),
  DBG_ROW(INPUT_VALUES),
  // --- ANO encoder driver-specific group ---
  DBG_ROW(ANO_ENCODER),
  DBG_ROW(ANO_ENCODER_LIFECYCLE),
  DBG_ROW(ANO_ENCODER_POLLING),
  DBG_ROW(ANO_ENCODER_VALUES),
  // --- tof group ---
  DBG_ROW(TOF),
  DBG_ROW(TOF_LIFECYCLE),
  DBG_ROW(TOF_POLLING),
  DBG_ROW(TOF_VALUES),
  // --- apds group ---
  DBG_ROW(APDS),
  DBG_ROW(APDS_LIFECYCLE),
  DBG_ROW(APDS_POLLING),
  DBG_ROW(APDS_VALUES),
  // --- maps group ---
  DBG_ROW(MAPS),
  DBG_ROW(MAPS_LOADING),
  DBG_ROW(MAPS_RENDERING),
  DBG_ROW(MAPS_PERF),
  // --- llm group (on-device LLM) ---
  DBG_ROW(LLM),
  DBG_ROW(LLM_LOAD),
  DBG_ROW(LLM_TOKENIZER),
  DBG_ROW(LLM_FORWARD),
  DBG_ROW(LLM_GENERATE),
  DBG_ROW(LLM_MEMORY),
  // --- NTP / DateTime group ---
  DBG_ROW(NTP),
  DBG_SUBROW(NTP_SYNC),
  DBG_SUBROW(NTP_SETUP),
  DBG_SUBROW(NTP_ANCHOR),
  DBG_SUBROW(NTP_RESOLVE),
  // --- standalone (no group) ---
  DBG_ROW(LOGGER),
  DBG_ROW(MEMORY),
  DBG_ROW(MEMORY_HEAP),
  DBG_ROW(MEMORY_STACK),
  DBG_ROW(MEMORY_BUFFERS),
  { "sampleIntervalSec", SETTING_INT, &gSettings.memorySampleIntervalSec, 30, 0, nullptr, 0, 300, "Sample Interval (sec)", nullptr, false, "memory", "memorysampleintervalsec" },
  // --- g2 group (Even Realities G2 glasses) ---
  DBG_ROW(G2),
  DBG_ROW(G2_LIFECYCLE),
  DBG_ROW(G2_PROTOCOL),
  DBG_ROW(G2_EVENTS),
  DBG_ROW(G2_PAGES),
  DBG_ROW(G2_HEARTBEAT),
  DBG_ROW(G2_DUMP),
  // --- ring group (Even Realities R1 health ring) ---
  DBG_ROW(RING),
  DBG_ROW(RING_LIFECYCLE),
  DBG_ROW(RING_SETUP),
  DBG_ROW(RING_PROTOCOL),
  DBG_ROW(RING_TXN),
  DBG_ROW(RING_HEALTH),
  DBG_ROW(RING_DUMP),
  // --- espsr group (ESP-SR speech recognition) ---
  DBG_ROW(SR),
  DBG_ROW(SR_WAKE),
  DBG_ROW(SR_COMMAND),
  DBG_ROW(SR_AFE),
  DBG_ROW(SR_LIFECYCLE),
  DBG_ROW(SR_TUNING),
  DBG_ROW(I2C),
  DBG_ROW(I2C_BUS),
  DBG_ROW(I2C_DISCOVERY),
  DBG_ROW(I2C_AUTOSTART),
  DBG_ROW(MQTT),
  DBG_ROW(MQTT_CONNECTION),
  DBG_ROW(MQTT_PUBSUB),
  DBG_ROW(MQTT_DISCOVERY),
  DBG_ROW(MQTT_COMMANDS),
  // --- page group: developer-facing toggles for the served web pages ---
  // webConsole was previously in the output module's "channels" group, which
  // mislabelled it as a fourth output destination. It's actually just a flag
  // that controls whether the page's own JS console.log/warn/debug calls are
  // suppressed via a <script> injection (WebServer_Utils.cpp:515). Default
  // OFF = suppress; ON = allow normal JS console output. Does NOT route
  // firmware broadcastOutput anywhere — that's plumbed via MSG_ROUTE_*.
  { "webConsole", SETTING_BOOL, &gSettings.webConsoleDebug,     ENABLE_DEBUG_ALL_BY_DEFAULT, 0, nullptr, 0, 1, "Allow page console.log", nullptr, false, "page", "webconsole" },
  { "logLevel",         SETTING_INT,  &gSettings.logLevel,            3, 0, nullptr, 0, 3, "Log Level",            "0:error,1:warn,2:info,3:debug", false, nullptr, "loglevel" },
  // ESP-IDF log levels by tag, "tag:L,tag:L" (L = N/E/W/I/D/V); esplog edits
  // and validates it, the boot applies it after the firmware's own levels.
  { "espLogLevels",     SETTING_STRING, &gSettings.espLogLevels,      0, 0, "",      0, 0, "ESP-IDF log levels by tag", nullptr, false, nullptr, "esplog" },
  // Every debug output on during boot, saved as boot-debug-1.log (B13). The
  // boot reads its NVS copy (bootdebug keeps both); applies from the next boot.
  { "bootCapture",      SETTING_BOOL, &gSettings.bootDebugCapture,    1, 0, nullptr, 0, 1, "Boot debug file (next boot)", nullptr, false, "boot", "bootdebug" },
};
#undef DBG_SUBROW
#undef DBG_ROW

// Row accounting, pinned: 171 = 126 flag-backed + 40 bitless-sub + 5 hand rows.
static constexpr size_t kDbgRegGeneratedRows = (DBG_FLAG_COUNT - 1) + DBG_SUBBOOL_COUNT;  // ALWAYS emits no row
static constexpr size_t kDbgRegHandRows = 5;  // memorysampleintervalsec, webconsole, loglevel, esplog, bootdebug
static_assert(sizeof(kDebugSettingEntries) / sizeof(kDebugSettingEntries[0])
                  == kDbgRegGeneratedRows + kDbgRegHandRows,
              "debug registry row count drifted — a pick or table row changed without the other (or a hand row came/went without updating kDbgRegHandRows)");

// Every pool row is picked exactly once — a forgotten or doubled DBG_ROW /
// DBG_SUBROW is a build error, not a silently missing checkbox. Matching is
// by valuePtr (every pool pointer lands inside gSettings, so constexpr
// equality is well-defined); hand rows live in neither pool and are outside
// the check.
static constexpr bool dbgRegRowsPickedOnce() {
  for (int i = 0; i < DBG_FLAG_COUNT; ++i) {
    if (kDbgFlagRegEntry[i].valuePtr == nullptr) continue;  // ALWAYS placeholder
    int n = 0;
    for (const auto& e : kDebugSettingEntries)
      if (e.valuePtr == kDbgFlagRegEntry[i].valuePtr) ++n;
    if (n != 1) return false;
  }
  for (int i = 0; i < DBG_SUBBOOL_COUNT; ++i) {
    int n = 0;
    for (const auto& e : kDebugSettingEntries)
      if (e.valuePtr == kDbgSubRegEntry[i].valuePtr) ++n;
    if (n != 1) return false;
  }
  return true;
}
static_assert(dbgRegRowsPickedOnce(),
              "a generated registry row is missing from (or duplicated in) kDebugSettingEntries — reconcile the pick list with the tables");

// Generated rows carry non-empty registry strings. The logLevel hand row is
// deliberately OUTSIDE this check — its group is a null pointer (ungrouped/
// root), and a constexpr string walk over it would be a compile error, not a
// passing check.
static constexpr bool dbgRegColumnsPresent() {
  for (int i = 0; i < DBG_FLAG_COUNT; ++i) {
    const SettingEntry& e = kDbgFlagRegEntry[i];
    if (e.valuePtr == nullptr) continue;  // ALWAYS placeholder
    if (e.jsonKey == nullptr || e.jsonKey[0] == '\0') return false;
    if (e.group   == nullptr || e.group[0]   == '\0') return false;
    if (e.label   == nullptr || e.label[0]   == '\0') return false;
    if (e.cmdKey  == nullptr || e.cmdKey[0]  == '\0') return false;
  }
  for (int i = 0; i < DBG_SUBBOOL_COUNT; ++i) {
    const SettingEntry& e = kDbgSubRegEntry[i];
    if (e.jsonKey == nullptr || e.jsonKey[0] == '\0') return false;
    if (e.group   == nullptr || e.group[0]   == '\0') return false;
    if (e.label   == nullptr || e.label[0]   == '\0') return false;
    if (e.cmdKey  == nullptr || e.cmdKey[0]  == '\0') return false;
  }
  return true;
}
static_assert(dbgRegColumnsPresent(),
              "a generated registry row has a null/empty group, jsonKey, label, or cmdKey column");

// No two generated rows share (group, jsonKey) — that pair is the JSON
// nesting identity under "system.debug" (jsonKey alone repeats across ~30
// groups by design), so a transposed column would silently merge two
// settings into one persisted key.
static constexpr bool dbgRegGroupKeysUnique() {
  constexpr int nf = DBG_FLAG_COUNT, ns = DBG_SUBBOOL_COUNT;
  for (int i = 0; i < nf + ns; ++i) {
    const SettingEntry& a = (i < nf) ? kDbgFlagRegEntry[i] : kDbgSubRegEntry[i - nf];
    if (a.valuePtr == nullptr) continue;  // ALWAYS placeholder
    for (int j = i + 1; j < nf + ns; ++j) {
      const SettingEntry& b = (j < nf) ? kDbgFlagRegEntry[j] : kDbgSubRegEntry[j - nf];
      if (b.valuePtr == nullptr) continue;
      if (dbgStrEq(a.group, b.group) && dbgStrEq(a.jsonKey, b.jsonKey)) return false;
    }
  }
  return true;
}
static_assert(dbgRegGroupKeysUnique(), "two generated registry rows share (group, jsonKey)");

// Columns: name, jsonSection, entries, count, isConnected, description
static const SettingsModule kDebugSettingsModule = {
  "debug",
  "system.debug",
  kDebugSettingEntries,
  sizeof(kDebugSettingEntries) / sizeof(kDebugSettingEntries[0]),
  nullptr,  // Always available
  "Debug output flags for various subsystems",
  DEBUG_JSON_FILE  // split out of settings.json — persists in its own file
};

// ============================================================================
// Output Settings Module (for modular settings registry)
// ============================================================================

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kOutputSettingEntries[] = {
  // --- channels: the one persisted output lane ---
  // The group used to hold web/display/g2 rows too (plus webConsole, evicted
  // earlier for the same reason). All three were removed pre-1.0: delivery
  // never honored the web/display bits, and the g2 row's command (outg2)
  // never persisted, so the toggles were decorative. The surviving runtime
  // lanes are session/lifecycle-managed — see the System_Debug.h charter.
  { "serial",     SETTING_BOOL, &gSettings.outSerial,           1, 0, nullptr, 0, 1, "Serial Output",     nullptr, false, "channels", "outserial" },
#ifdef UART_LINK_PORT
  // UART host link (System_UartLink.cpp). Enabled is opt-in; baud 0 means
  // the board default (UART_LINK_BAUD_DEFAULT), max is per-chip
  // (classic ESP32 caps at 230400 for power-save-immune clocking).
  { "uartLinkEnabled", SETTING_BOOL, &gSettings.uartLinkEnabled, 0, 0, nullptr, 0, 1, "UART Link Enabled", nullptr, false, "channels", "uartlink" },
  { "uartLinkBaud",    SETTING_INT,  &gSettings.uartLinkBaud,    0, 0, nullptr, 0, UART_LINK_BAUD_MAX, "UART Link Baud (0=board default)", nullptr, false, "channels", "uartlinkbaud" },
#endif
  // --- auth: per-channel access gates ---
  { "serialRequireAuth",  SETTING_BOOL, &gSettings.serialRequireAuth,       1, 0, nullptr, 0, 1, "Serial Require Auth",  nullptr, false, "auth", "serialrequireauth" },
  { "displayRequireAuth", SETTING_BOOL, &gSettings.localDisplayRequireAuth, 1, 0, nullptr, 0, 1, "Display Require Auth", nullptr, false, "auth", "displayrequireauth" },
  { "sessionIdleWeb",     SETTING_INT,  &gSettings.sessionIdleWeb,          60, 0, nullptr, 0, 1440, "Web Idle Logout (min, 0=off)",    nullptr, false, "auth", "sessionidleweb" },
  { "sessionIdleSerial",  SETTING_INT,  &gSettings.sessionIdleSerial,       60, 0, nullptr, 0, 1440, "Serial Idle Logout (min, 0=off)", nullptr, false, "auth", "sessionidleserial" },
  { "sessionIdleBle",     SETTING_INT,  &gSettings.sessionIdleBle,          15, 0, nullptr, 0, 1440, "BLE Idle Logout (min, 0=off)",    nullptr, false, "auth", "sessionidleble" },
  { "sessionIdleDisplay", SETTING_INT,  &gSettings.sessionIdleDisplay,      60, 0, nullptr, 0, 1440, "Display Idle Logout (min, 0=off)", nullptr, false, "auth", "sessionidledisplay" },
#ifdef UART_LINK_PORT
  { "uartRequireAuth",    SETTING_BOOL, &gSettings.uartRequireAuth,         1, 0, nullptr, 0, 1, "UART Require Auth",  nullptr, false, "auth", "uartrequireauth" },
  { "sessionIdleUart",    SETTING_INT,  &gSettings.sessionIdleUart,         0, 0, nullptr, 0, 1440, "UART Idle Logout (min, 0=off)",   nullptr, false, "auth", "sessionidleuart" },
#endif
};

// Helper: find an output setting entry by jsonKey
static const SettingEntry* findOutputEntry(const char* key) {
  for (size_t i = 0; i < sizeof(kOutputSettingEntries)/sizeof(kOutputSettingEntries[0]); i++) {
    if (strcmp(kOutputSettingEntries[i].jsonKey, key) == 0) return &kOutputSettingEntries[i];
  }
  return nullptr;
}

const char* cmd_serialrequireauth(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const bool before = gSettings.serialRequireAuth;
  const char* result =
      handleSettingCommand(findOutputEntry("serialRequireAuth"), a);
  if (gSettings.serialRequireAuth != before)
    serialTransportAuthPolicyChanged();
  return result;
}

const char* cmd_displayrequireauth(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const bool before = gSettings.localDisplayRequireAuth;
  const char* result =
      handleSettingCommand(findOutputEntry("displayRequireAuth"), a);
  if (gSettings.localDisplayRequireAuth != before)
    localDisplayTransportAuthPolicyChanged();
  return result;
}

#ifdef UART_LINK_PORT
const char* cmd_uartrequireauth(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const bool before = gSettings.uartRequireAuth;
  const char* result =
      handleSettingCommand(findOutputEntry("uartRequireAuth"), a);
  if (gSettings.uartRequireAuth != before) uartLinkAuthPolicyChanged();
  return result;
}

// UART host link control: status (no args) / on / off. Persists via the
// registered setting, then applies live — no reboot needed either direction.
const char* cmd_uartlink(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs ca(argsInput);
  String t = ca.arg(0);
  t.toLowerCase();
  if (!t.length() || t == "status") return uartLinkStatusLine();
  // Port lifecycle is REQUESTED, not performed here: this handler runs on
  // cmd_exec while the drain runs on the loop task, and tearing the port
  // (and its line accumulator) down from another task while bytes are in
  // flight is heap corruption. uartLinkTick applies the request.
  if (argIsOn(t)) {
    (void)handleSettingCommand(findOutputEntry("uartLinkEnabled"), "1");
    uartLinkRequestStart();
    return "OK: UART link starting";
  }
  if (argIsOff(t)) {
    (void)handleSettingCommand(findOutputEntry("uartLinkEnabled"), "0");
    uartLinkRequestStop();
    // Note: a host that issued this over the link itself gets this reply only
    // if it drains before the next tick applies the stop — by design, the
    // command is a deliberate self-disconnect.
    return "OK: UART link stopping";
  }
  return "Error: invalid arguments — Usage: uartlink [status|on|off]";
}

const char* cmd_uartlinkbaud(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const int before = gSettings.uartLinkBaud;
  const char* r = handleSettingCommand(findOutputEntry("uartLinkBaud"), a);
  // Live-apply only an actual change by requesting a restart on the loop task.
  // A bare get, a rejected value or a re-set to the current baud must not
  // bounce the link (the reply string cannot tell those apart).
  if (gSettings.uartLinkBaud != before && uartLinkIsRunning()) {
    uartLinkRequestRestart();
  }
  return r;
}
#endif  // UART_LINK_PORT

// Columns: name, jsonSection, entries, count, isConnected, description
static const SettingsModule kOutputSettingsModule = {
  "output",
  "system.output",
  kOutputSettingEntries,
  sizeof(kOutputSettingEntries) / sizeof(kOutputSettingEntries[0]),
  nullptr,  // Always available
  "Serial/UART output routing and per-transport authentication and idle settings"
};

// Transcript-saving policy belongs to the shared settings registry, independent
// of the selected dictation provider. A running session keeps its latched value.
#if ENABLE_DICTATION || ENABLE_LOCAL_STT
static const SettingEntry kSttSettingEntries[] = {
  { "sttsavetranscripts", SETTING_BOOL, &gSettings.sttSaveTranscripts, 0, 0, nullptr, 0, 1, "Save STT transcripts", nullptr, false, nullptr, "sttsavetranscripts" },
  // Continuous speech detector (stt/stt_continuous_config.h), read at each session
  // start: onset and silence floors in frame-RMS counts, and the noise-window
  // percentile tracked as the room level. Bench knobs; defaults = shipped values.
  { "sttspeechfloor", SETTING_INT, &gSettings.sttSpeechFloor, 45, 0, nullptr, 1, 32767, "Speech onset floor (frame RMS)", nullptr, false, nullptr, "sttspeechfloor" },
  { "sttsilencefloor", SETTING_INT, &gSettings.sttSilenceFloor, 16, 0, nullptr, 1, 32767, "Silence floor (frame RMS)", nullptr, false, nullptr, "sttsilencefloor" },
  { "sttnoisepercentile", SETTING_INT, &gSettings.sttNoisePercentile, 25, 0, nullptr, 0, 50, "Room-level percentile", nullptr, false, nullptr, "sttnoisepercentile" },
  // Level-robust onset (stt/stt_segmenter.h): 0 = raw level only, 97 = default; its two
  // opt-in noise controls (a noisy-room mode, off by default) apply only while it is on.
  { "sttdecisionpre", SETTING_INT, &gSettings.sttDecisionPre, 97, 0, nullptr, 0, 100, "Level-robust onset (pre-emphasis x0.01, 0 = raw level only)", nullptr, false, nullptr, "sttdecisionpre" },
  { "sttdecisionmod", SETTING_INT, &gSettings.sttDecisionMod, 0, 0, nullptr, 0, 1000, "Onset modulation gate (ratio x0.01, 0 = off, 101-1000)", nullptr, false, nullptr, "sttdecisionmod" },
  { "sttdecisionhold", SETTING_BOOL, &gSettings.sttDecisionHold, 0, 0, nullptr, 0, 1, "Onset raw-latch hold", nullptr, false, nullptr, "sttdecisionhold" },
  // Automatic onboard-mic tuning for STT sessions (System_STT sttApplyMicTuning):
  // gain from the last sessions' levels, changed only when several agree, and a
  // 120 Hz high-pass. 0 = STT uses the saved pdmamplify / pdmhpf.
  { "sttautogain", SETTING_BOOL, &gSettings.sttAutoGain, 1, 0, nullptr, 0, 1, "Automatic mic gain for STT", nullptr, false, nullptr, "sttautogain" },
  // G2 glasses-mic profile: the same detector settings, used when a session runs on the glasses.
  { "sttg2speechfloor", SETTING_INT, &gSettings.sttG2SpeechFloor, 45, 0, nullptr, 1, 32767, "G2 mic: speech onset floor (frame RMS)", nullptr, false, nullptr, "sttg2speechfloor" },
  { "sttg2silencefloor", SETTING_INT, &gSettings.sttG2SilenceFloor, 16, 0, nullptr, 1, 32767, "G2 mic: silence floor (frame RMS)", nullptr, false, nullptr, "sttg2silencefloor" },
  { "sttg2noisepercentile", SETTING_INT, &gSettings.sttG2NoisePercentile, 25, 0, nullptr, 0, 50, "G2 mic: room-level percentile", nullptr, false, nullptr, "sttg2noisepercentile" },
  { "sttg2decisionpre", SETTING_INT, &gSettings.sttG2DecisionPre, 97, 0, nullptr, 0, 100, "G2 mic: level-robust onset (pre-emphasis x0.01, 0 = raw level only)", nullptr, false, nullptr, "sttg2decisionpre" },
  { "sttg2decisionmod", SETTING_INT, &gSettings.sttG2DecisionMod, 0, 0, nullptr, 0, 1000, "G2 mic: onset modulation gate (ratio x0.01, 0 = off, 101-1000)", nullptr, false, nullptr, "sttg2decisionmod" },
  { "sttg2decisionhold", SETTING_BOOL, &gSettings.sttG2DecisionHold, 0, 0, nullptr, 0, 1, "G2 mic: onset raw-latch hold", nullptr, false, nullptr, "sttg2decisionhold" },
  { "sttg2autogain", SETTING_BOOL, &gSettings.sttG2AutoGain, 1, 0, nullptr, 0, 1, "G2 mic: automatic PCM gain for STT", nullptr, false, nullptr, "sttg2autogain" },
  // Within-phrase leveler (System_STT.cpp): steps the session's audio x1..x8 every
  // 0.1 s, for the mic whose automatic gain is on. Off by default: on the Citrinet
  // bench (2026-11-17) it raised word errors in steady hiss.
  { "sttphraselevel", SETTING_BOOL, &gSettings.sttPhraseLevel, 0, 0, nullptr, 0, 1, "Within-phrase leveler for STT", nullptr, false, nullptr, "sttphraselevel" },
};

static const SettingsModule kSttSettingsModule = {
  "stt",
  "stt",
  kSttSettingEntries,
  sizeof(kSttSettingEntries) / sizeof(kSttSettingEntries[0]),
  nullptr,
  "Save recognized text; changes apply to the next STT session."
};
#endif

// G2 long-press ("hold") input on HW1 lens pages (G2_Glasses.cpp). These are
// HardwareOne-side policy: holds are only read from the glasses, and no hold
// setting is ever written to them. Read live by the hold dispatcher.
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
static const SettingEntry kG2HoldSettingEntries[] = {
  { "g2holdaction", SETTING_U8, &gSettings.g2HoldAction, HW1_G2_HOLD_ACTION_DEFAULT, 0, nullptr, 0, 1, "Hold action on HW1 lens pages", "0|Off,1|QuickNote", false, nullptr, "g2holdaction" },
  { "g2holdsource", SETTING_U8, &gSettings.g2HoldSource, 0, 0, nullptr, 0, 1, "Hold action source", "0|Ring only,1|Ring + temples", false, nullptr, "g2holdsource" },
  { "g2holdunprofiled", SETTING_BOOL, &gSettings.g2HoldUnprofiled, 0, 0, nullptr, 0, 1, "Allow hold actions on unprofiled glasses firmware (testing)", nullptr, false, nullptr, "g2holdunprofiled" },
};

static const SettingsModule kG2HoldSettingsModule = {
  "g2hold",
  "g2hold",
  kG2HoldSettingEntries,
  sizeof(kG2HoldSettingEntries) / sizeof(kG2HoldSettingEntries[0]),
  nullptr,
  "Ring/temple hold on HW1 lens pages; the ring is the trigger unless temples are allowed."
};
#endif

// QuickNote private spoken notes (System_QuickNote.cpp). Read when a note
// starts and on each service pass; a running note keeps its microphone.
#if ENABLE_QUICKNOTE
static const SettingEntry kQuickNoteSettingEntries[] = {
  { "notemaxsec", SETTING_U16, &gSettings.noteMaxSec, HW1_NOTE_MAX_SEC_DEFAULT, 0, nullptr, 10, 120, "Longest note (seconds)", nullptr, false, nullptr, "notemaxsec" },
  { "notemic", SETTING_U8, &gSettings.noteMic, 0, 0, nullptr, 0, 2, "Note microphone", "0|Auto,1|Glasses,2|Board mic", false, nullptr, "notemic" },
};

static const SettingsModule kQuickNoteSettingsModule = {
  "quicknote",
  "quicknote",
  kQuickNoteSettingEntries,
  sizeof(kQuickNoteSettingEntries) / sizeof(kQuickNoteSettingEntries[0]),
  nullptr,
  "Private spoken notes: the longest note and the microphone for CLI and web notes."
};
#endif

// ============================================================================
// Crash / Reset Tracking Settings Module
// ============================================================================

static const SettingEntry kCrashSettingEntries[] = {
  // crashCount + lastResetReason are populated by the boot path from RTC memory
  // (HardwareOne.cpp:1044), never set by user input. readOnly=true so the schema
  // marks them as display-only and the UI renders text instead of an editable input.
  { "crashCount", SETTING_INT, &gSettings.crashCount, 0, 0, nullptr, 0, 0xFFFF, "Abnormal Reset Count", nullptr, false, nullptr, nullptr, true },
  { "lastResetReason", SETTING_INT, &gSettings.lastResetReason, 0, 0, nullptr, 0, 0xFF, "Last Reset Reason", nullptr, false, nullptr, nullptr, true },
};

static const SettingsModule kCrashSettingsModule = {
  "crash",
  "crash",
  kCrashSettingEntries,
  sizeof(kCrashSettingEntries) / sizeof(kCrashSettingEntries[0]),
  nullptr,
  "Crash and reset tracking (populated from RTC memory on each boot)"
};

// Registry storage
EXT_RAM_BSS_ATTR static const SettingsModule* gSettingsModules[MAX_SETTINGS_MODULES];
static size_t sSettingsModuleCount = 0;
static bool sSettingsModulesRegistered = false;

void registerSettingsModule(const SettingsModule* module) {
  if (!module) return;
  if (sSettingsModuleCount >= MAX_SETTINGS_MODULES) {
    ERROR_SYSTEMF("Max settings modules reached");
    return;
  }
  // Check for duplicate registration
  for (size_t i = 0; i < sSettingsModuleCount; i++) {
    if (gSettingsModules[i] == module) return;  // Already registered
  }
  gSettingsModules[sSettingsModuleCount++] = module;
  DEBUG_SYSTEMF("[Settings] Registered module: %s (%zu entries)", module->name, module->count);
}

// ============================================================================
// Explicit Registration of ALL Settings Modules
// Called once early in boot to ensure all modules are available for defaults
// ============================================================================

void registerAllSettingsModules() {
  if (sSettingsModulesRegistered) return;  // Only register once
  sSettingsModulesRegistered = true;
  
  // Core system modules
  registerSettingsModule(&kCrashSettingsModule);
  registerSettingsModule(&kDebugSettingsModule);
  registerSettingsModule(&kOutputSettingsModule);
#if ENABLE_I2C_SYSTEM
  registerSettingsModule(&i2cSettingsModule);
#endif
  registerSettingsModule(&cliSettingsModule);
#if ENABLE_AUTOMATION
  registerSettingsModule(&automationSettingsModule);
#endif
  registerSettingsModule(&powerSettingsModule);
#if HW1_RADIO_COMPANION
  registerSettingsModule(&companionSettingsModule);  // ESP32-C6 radio companion (P4X-EYE)
#endif
  // Timezone must persist on radioless builds, so this is never #if-gated.
  registerSettingsModule(&clockSettingsModule);
  registerSettingsModule(&deviceSettingsModule);  // the device name (System_DeviceName.cpp)
#if ENABLE_NEOPIXEL
  registerSettingsModule(&ledSettingsModule);
#endif
  
  // Network modules
#if ENABLE_WIFI
  registerSettingsModule(&wifiSettingsModule);
#endif
#if ENABLE_HTTP_SERVER
  registerSettingsModule(&httpSettingsModule);
#endif
#if ENABLE_ESPNOW
  registerSettingsModule(&espnowSettingsModule);
#endif
#if ENABLE_ESPNOW_SEND
  registerSettingsModule(&catchupSettingsModule);   // file catch-up, device side
#endif
#if ENABLE_ESPNOW_COLLECT
  registerSettingsModule(&collectSettingsModule);   // file catch-up, collector side
#endif
#if ENABLE_MQTT
  registerSettingsModule(&mqttSettingsModule);
#endif
#if ENABLE_BLUETOOTH
  registerSettingsModule(&bluetoothSettingsModule);
#if ENABLE_G2_GLASSES
  registerSettingsModule(&g2DeviceSettingsModule);
#endif
#endif

  // Display modules
#if ENABLE_OLED_DISPLAY
  registerSettingsModule(&oledSettingsModule);
#endif

  // Sensor modules
#if ENABLE_THERMAL_SENSOR
  registerSettingsModule(&thermalSettingsModule);
#endif
#if ENABLE_TOF_SENSOR
  registerSettingsModule(&tofSettingsModule);
#endif
#if ENABLE_IMU_SENSOR
  registerSettingsModule(&imuSettingsModule);
#endif
#if ENABLE_OLED_INPUT
  registerSettingsModule(&inputSettingsModule);
#endif
#if ENABLE_ANO_ENCODER
  registerSettingsModule(&anoEncoderSettingsModule);
#endif
#if ENABLE_IMU_INPUT
  registerSettingsModule(&imuInputSettingsModule);
#endif
#if ENABLE_APDS_SENSOR
  registerSettingsModule(&apdsSettingsModule);
#endif
#if ENABLE_GPS_SENSOR
  registerSettingsModule(&gpsSettingsModule);
#endif
#if ENABLE_FM_RADIO
  registerSettingsModule(&fmRadioSettingsModule);
#endif
#if ENABLE_RTC_SENSOR
  registerSettingsModule(&rtcSettingsModule);
#endif

#if ENABLE_PRESENCE_SENSOR
  registerSettingsModule(&presenceSettingsModule);
#endif

#if ENABLE_LED_MATRIX
  registerSettingsModule(&matrixSettingsModule);
#endif

#if ENABLE_ENCODER
  registerSettingsModule(&encoderSettingsModule);
#endif

#if ENABLE_CAMERA_SENSOR
  registerSettingsModule(&cameraSettingsModule);
#endif
#if ENABLE_MICROPHONE
  registerSettingsModule(&micSettingsModule);
#endif
#if ENABLE_DICTATION || ENABLE_LOCAL_STT
  registerSettingsModule(&kSttSettingsModule);
#endif
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
  registerSettingsModule(&kG2HoldSettingsModule);
#endif
#if ENABLE_QUICKNOTE
  registerSettingsModule(&kQuickNoteSettingsModule);
#endif
#if ENABLE_EDGE_IMPULSE
  registerSettingsModule(&edgeImpulseSettingsModule);
#endif
#if ENABLE_ESP_SR
  registerSettingsModule(&espsrSettingsModule);
#endif

  // Logging modules
  registerSettingsModule(&sensorLogSettingsModule);
  registerSettingsModule(&systemLogSettingsModule);
  registerSettingsModule(&batteryLogSettingsModule);

  // Notification presentation (banners/toasts/queue + per-kind muting)
  registerSettingsModule(&notifSettingsModule);

#if ENABLE_LLM_BACKEND   // the FEATURE, not the engine: a CM5-only build still has these
  registerSettingsModule(&llmSettingsModule);
#endif

#if ENABLE_MAPS
  registerSettingsModule(&mapsSettingsModule);
#endif

  DEBUG_SYSTEMF("[Settings] All %zu modules registered", sSettingsModuleCount);
}


const SettingsModule** getSettingsModules(size_t& count) {
  count = sSettingsModuleCount;
  return gSettingsModules;
}

void applyRegisteredDefaults() {
  for (size_t m = 0; m < sSettingsModuleCount; m++) {
    const SettingsModule* mod = gSettingsModules[m];
    for (size_t i = 0; i < mod->count; i++) {
      const SettingEntry* e = &mod->entries[i];
      switch (e->type) {
        case SETTING_INT:
          *((int*)e->valuePtr) = e->intDefault;
          break;
        case SETTING_U8:
          // 1-byte write — anything wider would clobber adjacent fields.
          *((uint8_t*)e->valuePtr) = (uint8_t)e->intDefault;
          break;
        case SETTING_U16:
          *((uint16_t*)e->valuePtr) = (uint16_t)e->intDefault;
          break;
        case SETTING_U32:
          *((uint32_t*)e->valuePtr) = (uint32_t)e->intDefault;
          break;
        case SETTING_EPOCH_MS:
          *((int64_t*)e->valuePtr) = (int64_t)e->intDefault;
          break;
        case SETTING_FLOAT:
          *((float*)e->valuePtr) = e->floatDefault;
          break;
        case SETTING_BOOL:
          *((bool*)e->valuePtr) = (e->intDefault != 0);
          break;
        case SETTING_STRING:
          *((String*)e->valuePtr) = e->stringDefault ? e->stringDefault : "";
          break;
      }
    }
  }
}

// Task #71 — bounds-check integer settings on load.
//
// Write path (handleSettingCommand at the bottom of this file) rejects
// out-of-range values with an error message. Load path historically did
// not — so a manually-edited settings.json, an old-firmware-written value,
// or an on-disk bit flip could leave a setting outside its declared
// [minVal, maxVal] for the entire boot. CLI reads would then surface the
// invalid value to the user and the firmware would consume it for code
// paths that assumed validation.
//
// Strategy: clamp to the nearest boundary (don't reject — that would
// orphan the field to default, throwing away user intent for a single
// corrupt byte) and log loudly so the corruption is visible. A field
// with min=0/max=0 means "no bounds declared" and is left alone.
// These run from readRegisteredSettings(), which executes ~170 lines before
// initDebugSystem(). WARN_STORAGEF reaches debugQueuePrintf(), which returns
// immediately while the debug queue is null - so every clamp warning this
// helper has ever produced was discarded before reaching any sink. Use
// logSystemEvent(), which has the pre-init Serial + ring fallback.
static int settingsLoadClampInt(int raw, const SettingEntry* e) {
  if (e->minVal == 0 && e->maxVal == 0) return raw;  // no bounds declared
  if (raw < e->minVal) {
    logSystemEvent("SETTINGS", "%s on-disk value %d below min %d - clamping",
                   e->jsonKey, raw, e->minVal);
    return e->minVal;
  }
  if (raw > e->maxVal) {
    logSystemEvent("SETTINGS", "%s on-disk value %d above max %d - clamping",
                   e->jsonKey, raw, e->maxVal);
    return e->maxVal;
  }
  return raw;
}

// Type-mismatch gate for the on-disk -> RAM load.
//
// ArduinoJson's `val | fallback` idiom is literally `is<T>() ? as<T>() :
// fallback`, so a value of the WRONG type is indistinguishable from an absent
// one: both silently install the compiled default. On a cable-flashed device
// that was harmless. Under OTA, a setting whose SettingType changed between
// builds is a real upgrade path - it has already happened once here, when
// g2StreamToneMap went BOOL -> INT - and discarding a user's value without
// saying so is the kind of thing nobody finds for months.
//
// The accept rules are the library's own predicates, and two of them are the
// opposite of the obvious guess:
//   - is<float>() is a NumberBit mask, so INTEGERS SATISFY IT. That is not a
//     bug to warn about: the serializer strips trailing zeros, so this
//     firmware's own 2.0f is re-read as the integer 2. Warning on it would
//     fire for nearly every float setting on every boot.
//   - isBoolean() is an exact tag test, so a stored 0/1 does NOT satisfy
//     is<bool>(). That one IS real silent data loss.
// A numeric value that fails is<int>() but passes is<float>() is fractional or
// out of int range - a range fault, not a type fault. Saying so keeps the
// reader from hunting the wrong bug.
static uint32_t sSettingsTypeMismatches = 0;

enum SettingLoadVerdict : uint8_t {
  SETTING_LOAD_OK,       // tag matches; use `val` as-is
  SETTING_LOAD_REPAIR,   // wrong tag, losslessly recoverable; use `repaired`
  SETTING_LOAD_REJECT,   // wrong tag, not recoverable; keep compiled default
};

static SettingLoadVerdict settingsTypeCheck(JsonVariantConst val,
                                            const SettingEntry* e,
                                            int* repaired, const char** why) {
  switch (e->type) {
    case SETTING_INT: case SETTING_U8: case SETTING_U16: case SETTING_U32:
      if (val.is<int>()) return SETTING_LOAD_OK;
      if (val.is<float>()) {
        const float f = val.as<float>();
        if (f == floorf(f) && f >= (float)INT_MIN && f <= (float)INT_MAX) {
          *repaired = (int)f;             // 5.0 written for an int field
          return SETTING_LOAD_REPAIR;
        }
        *why = "number is fractional or out of int range";
        return SETTING_LOAD_REJECT;
      }
      *why = "value is not a number";
      return SETTING_LOAD_REJECT;
    case SETTING_EPOCH_MS:
      if (val.isNull() || val.is<int64_t>()) return SETTING_LOAD_OK;  // null = none
      *why = "value is not a whole number of milliseconds or null";
      return SETTING_LOAD_REJECT;
    case SETTING_FLOAT:
      if (val.is<float>()) return SETTING_LOAD_OK;  // integers included, by design
      *why = "value is not a number";
      return SETTING_LOAD_REJECT;
    case SETTING_BOOL:
      if (val.is<bool>()) return SETTING_LOAD_OK;
      if (val.is<int>()) {
        const int i = val.as<int>();
        if (i == 0 || i == 1) { *repaired = i; return SETTING_LOAD_REPAIR; }
      }
      *why = "value is not true/false";
      return SETTING_LOAD_REJECT;
    case SETTING_STRING:
      if (val.is<const char*>()) return SETTING_LOAD_OK;
      *why = "value is not a string";
      return SETTING_LOAD_REJECT;
  }
  return SETTING_LOAD_OK;
}

static float settingsLoadClampFloat(float raw, const SettingEntry* e) {
  if (e->minVal == 0 && e->maxVal == 0) return raw;
  if (raw < (float)e->minVal) {
    logSystemEvent("SETTINGS", "%s on-disk value %.3f below min %d - clamping",
                   e->jsonKey, raw, e->minVal);
    return (float)e->minVal;
  }
  if (raw > (float)e->maxVal) {
    logSystemEvent("SETTINGS", "%s on-disk value %.3f above max %d - clamping",
                   e->jsonKey, raw, e->maxVal);
    return (float)e->maxVal;
  }
  return raw;
}

size_t readRegisteredSettings(JsonDocument& doc, const char* onlyPersistFile, bool allFiles) {
  size_t count = 0;

  for (size_t m = 0; m < sSettingsModuleCount; m++) {
    const SettingsModule* mod = gSettingsModules[m];
    // Scope filter for the settings.json/debug.json split (see header):
    // allFiles=false selects a single persistence target.
    if (!allFiles) {
      if (onlyPersistFile == nullptr) { if (mod->persistFile != nullptr) continue; }
      else if (mod->persistFile == nullptr || strcmp(mod->persistFile, onlyPersistFile) != 0) continue;
    }
    // Walk dotted jsonSection path
    JsonVariantConst section = jsonPathRead(doc, mod->jsonSection);
    if (section.isNull()) continue;

    for (size_t i = 0; i < mod->count; i++) {
      const SettingEntry* e = &mod->entries[i];
      // Navigate to group sub-object if specified
      JsonVariantConst current = section;
      if (e->group) {
        current = current[e->group];
        if (current.isNull()) continue;
      }
      JsonVariantConst val = current[e->jsonKey];
      if (val.isNull()) continue;

      // Type gate, before the typed switch. The `continue` on REJECT is
      // load-bearing: falling through would hand the compiled default to
      // settingsLoadClamp*(), which can emit a bogus "below min" line when an
      // entry's own default sits outside its declared range, and would inflate
      // the applied-settings count returned to the caller.
      int repairedInt = 0;
      const char* why = "";
      const SettingLoadVerdict verdict =
          settingsTypeCheck(val, e, &repairedInt, &why);
      if (verdict == SETTING_LOAD_REJECT) {
        sSettingsTypeMismatches++;
        // Cap the named lines: the pre-init event ring keeps the FIRST 12
        // entries, so an unbounded flood would evict the boot record itself.
        if (sSettingsTypeMismatches <= 4) {
          logSystemEvent("SETTINGS", "%s: %s - keeping compiled default",
                         e->jsonKey, why);
        }
        continue;
      }
      const bool repaired = (verdict == SETTING_LOAD_REPAIR);

      switch (e->type) {
        case SETTING_INT: {
          int raw = repaired ? repairedInt : (val | e->intDefault);
          *((int*)e->valuePtr) = settingsLoadClampInt(raw, e);
          count++;
          break;
        }
        case SETTING_U8: {
          // Width-clamp first to guard against on-disk garbage from older
          // firmware that wrote 4 bytes into a 1-byte field, then range-clamp
          // via the shared helper (task #71). Both protections matter:
          //  - width-clamp recovers from struct corruption
          //  - range-clamp catches manual tampering / bit flips within range
          int raw = (int)((uint32_t)(repaired ? repairedInt
                                             : (val | e->intDefault)) & 0xFFu);
          *((uint8_t*)e->valuePtr) = (uint8_t)settingsLoadClampInt(raw, e);
          count++;
          break;
        }
        case SETTING_U16: {
          int raw = (int)((uint32_t)(repaired ? repairedInt
                                             : (val | e->intDefault)) & 0xFFFFu);
          *((uint16_t*)e->valuePtr) = (uint16_t)settingsLoadClampInt(raw, e);
          count++;
          break;
        }
        case SETTING_U32: {
          // SETTING_U32 values can exceed INT_MAX, so clamp via uint32 math.
          // Most U32 settings have maxVal that fits in int range anyway.
          uint32_t raw = repaired ? (uint32_t)repairedInt
                                  : (val | (uint32_t)e->intDefault);
          if (e->minVal != 0 || e->maxVal != 0) {
            // Use the signed-int helper when bounds fit; otherwise let raw
            // pass through (uint32 fields with bounds > INT_MAX are rare).
            int clamped = settingsLoadClampInt((int)raw, e);
            raw = (uint32_t)clamped;
          }
          *((uint32_t*)e->valuePtr) = raw;
          count++;
          break;
        }
        case SETTING_EPOCH_MS: {
          const int64_t raw = val | int64_t(0);
          *((int64_t*)e->valuePtr) = raw > 0 ? raw : 0;
          count++;
          break;
        }
        case SETTING_FLOAT: {
          float raw = val | e->floatDefault;
          *((float*)e->valuePtr) = settingsLoadClampFloat(raw, e);
          count++;
          break;
        }
        case SETTING_BOOL:
          *((bool*)e->valuePtr) = repaired ? (repairedInt != 0)
                                           : (val | (e->intDefault != 0));
          count++;
          break;
        case SETTING_STRING:
          if (e->isSecret) {
            // Decrypt secret strings when reading from disk
            const char* encrypted = val | (e->stringDefault ? e->stringDefault : "");
            String dec = decryptString(encrypted, e->internalSecret);
            if (isDeviceCipherText(encrypted) && dec.length() == 0) {
              sSecretLoadFailures++;
              logSystemEvent("CRYPTO", "secret '%s' failed to decrypt at load — stored blob preserved", e->jsonKey);
              systemEventPost(SYSEVT_SECRET_DECRYPT_FAILED, e->jsonKey, "stored blob preserved");
            }
            if(e->internalSecret) {
              secureClearString(*((String*)e->valuePtr));
              *((String*)e->valuePtr) = static_cast<String&&>(dec);
            } else *((String*)e->valuePtr) = dec;
            secureClearString(dec);
          } else {
            *((String*)e->valuePtr) = val | (e->stringDefault ? e->stringDefault : "");
          }
          count++;
          break;
      }
    }
  }
  if (sSettingsTypeMismatches > 4) {
    logSystemEvent("SETTINGS",
                   "%lu settings had wrong on-disk types; %lu not named above",
                   (unsigned long)sSettingsTypeMismatches,
                   (unsigned long)(sSettingsTypeMismatches - 4));
  }
#if ENABLE_LLM_BACKEND && ENABLE_LLM_SOURCE_HTTP
  llmHttpApplySettings();
#endif
  return count;
}

void printSettingsModuleSummary() {
  size_t count = 0;
  const SettingsModule** mods = getSettingsModules(count);
  DEBUG_SYSTEMF("[SettingsSystem] %zu modules registered", count);
  for (size_t i = 0; i < count; ++i) {
    const SettingsModule* m = mods[i];
    const char* sect = m->jsonSection ? m->jsonSection : "<root>";
    DEBUG_SYSTEMF("[SettingsSystem]   Module '%s' section '%s': %zu entries", m->name, sect, m->count);
  }
}

size_t writeRegisteredSettings(JsonDocument& doc, const char* onlyPersistFile, bool allFiles) {
  size_t count = 0;

  for (size_t m = 0; m < sSettingsModuleCount; m++) {
    const SettingsModule* mod = gSettingsModules[m];
    // Scope filter for the settings.json/debug.json split (see header):
    // allFiles=false selects a single persistence target.
    if (!allFiles) {
      if (onlyPersistFile == nullptr) { if (mod->persistFile != nullptr) continue; }
      else if (mod->persistFile == nullptr || strcmp(mod->persistFile, onlyPersistFile) != 0) continue;
    }
    // Walk dotted jsonSection path, creating intermediate objects as needed.
    // Empty/null jsonSection writes directly to the doc root.
    JsonObject section = jsonPathCreate(doc, mod->jsonSection);

    if (section.isNull()) {
      ERROR_STORAGEF("Failed to create section for module %s", mod->name);
      continue;
    }
    
    for (size_t i = 0; i < mod->count; i++) {
      const SettingEntry* e = &mod->entries[i];
      
      // Check for null pointer before dereferencing
      if (!e->valuePtr) {
        ERROR_STORAGEF("Null pointer for setting %s", e->jsonKey);
        continue;
      }
      
      // Navigate to group sub-object if specified
      JsonObject target = section;
      if (e->group) {
        JsonObject groupObj = target[e->group].as<JsonObject>();
        if (groupObj.isNull()) {
          groupObj = target[e->group].to<JsonObject>();
        }
        target = groupObj;
      }
      const char* leaf = e->jsonKey;
      
      switch (e->type) {
        case SETTING_INT:
          target[leaf] = *((int*)e->valuePtr);
          count++;
          break;
        case SETTING_U8:
          // Width-correct READ as well — historically read 4 bytes through
          // a uint8_t pointer, which produced a 4-byte JSON value (the high
          // 3 bytes being whatever happened to be in the adjacent fields).
          // That's how the on-disk corruption persisted across reboots.
          target[leaf] = (int)*((uint8_t*)e->valuePtr);
          count++;
          break;
        case SETTING_U16:
          target[leaf] = (int)*((uint16_t*)e->valuePtr);
          count++;
          break;
        case SETTING_U32:
          target[leaf] = (uint32_t)*((uint32_t*)e->valuePtr);
          count++;
          break;
        case SETTING_EPOCH_MS: {
          const int64_t v = *((int64_t*)e->valuePtr);
          if (v > 0) target[leaf] = v;
          else target[leaf] = nullptr;
          count++;
          break;
        }
        case SETTING_FLOAT:
          target[leaf] = *((float*)e->valuePtr);
          count++;
          break;
        case SETTING_BOOL:
          target[leaf] = *((bool*)e->valuePtr);
          count++;
          break;
        case SETTING_STRING:
          if (e->isSecret) {
            // Guarded write: never replaces the merge-read's stored blob with
            // "" after a damaged load or a failed encryption (target[leaf]
            // still holds the on-disk value here).
            putSecret(target, leaf, *((String*)e->valuePtr));
          } else {
            target[leaf] = *((String*)e->valuePtr);
          }
          count++;
          break;
      }
    }
  }
  return count;
}

// Generic commands retain their descriptor's event label, including aliases.
// Typed setters have only a field pointer and use its first registered row.
// Formatting and secret redaction are shared by both paths.
// The name a select-style setting gives `value` in its option list
// ("0:Off,1:Alert" or "0|Off,1|Alert"), copied to `out`. False when the
// setting has no list, is a bitmask, or the list does not name the value; the
// caller then shows the number.
bool settingOptionLabel(const SettingEntry* entry, long long value, char* out, size_t cap) {
  if (!entry || !out || cap == 0) return false;
  const char* opts = entry->optionsText();
  if (!opts || !opts[0] || strncmp(opts, "bitmask:", 8) == 0) return false;
  const char* p = opts;
  while (*p) {
    const char* end = strchr(p, ',');
    if (!end) end = p + strlen(p);
    const char* sep = p;
    while (sep < end && *sep != ':' && *sep != '|') sep++;
    if (sep < end && sep > p) {
      char* numEnd = nullptr;
      const long long n = strtoll(p, &numEnd, 0);
      const size_t len = (size_t)(end - sep - 1);
      if (numEnd == sep && n == value && len > 0) {
        const size_t copy = len < cap - 1 ? len : cap - 1;
        memcpy(out, sep + 1, copy);
        out[copy] = '\0';
        return true;
      }
    }
    p = *end ? end + 1 : end;
  }
  return false;
}

void notifySettingChanged(const void* fieldPtr, const SettingEntry* entry) {
  if (!fieldPtr) return;
  if (entry && entry->valuePtr != fieldPtr) return;
  for (size_t m = 0; !entry && m < sSettingsModuleCount; m++) {
    const SettingsModule* mod = gSettingsModules[m];
    if (!mod) continue;
    for (size_t i = 0; i < mod->count; i++) {
      if (mod->entries[i].valuePtr == fieldPtr) {
        entry = &mod->entries[i];
        break;
      }
    }
  }
  if (!entry) return;
  char val[SYSEVT_DETAIL_LEN];
  switch (entry->type) {
    case SETTING_INT:   snprintf(val, sizeof(val), "%d", *((const int*)fieldPtr)); break;
    case SETTING_U8:    snprintf(val, sizeof(val), "%u", (unsigned)*((const uint8_t*)fieldPtr)); break;
    case SETTING_U16:   snprintf(val, sizeof(val), "%u", (unsigned)*((const uint16_t*)fieldPtr)); break;
    case SETTING_U32:   snprintf(val, sizeof(val), "%lu", (unsigned long)*((const uint32_t*)fieldPtr)); break;
    case SETTING_EPOCH_MS: snprintf(val, sizeof(val), "%lld", (long long)*((const int64_t*)fieldPtr)); break;
    case SETTING_FLOAT: snprintf(val, sizeof(val), "%.3f", *((const float*)fieldPtr)); break;
    case SETTING_BOOL:  snprintf(val, sizeof(val), "%s", *((const bool*)fieldPtr) ? "on" : "off"); break;
    case SETTING_STRING:
      snprintf(val, sizeof(val), "%s", entry->isSecret ? "********" : ((const String*)fieldPtr)->c_str());
      break;
    default: return;
  }
  // A select-style number shows by its name ("Verbose", not "3").
  if (entry->type == SETTING_INT || entry->type == SETTING_U8 || entry->type == SETTING_U16 ||
      entry->type == SETTING_U32) {
    char name[SYSEVT_DETAIL_LEN];
    if (settingOptionLabel(entry, strtoll(val, nullptr, 10), name, sizeof(name))) strlcpy(val, name, sizeof(val));
  }
  // SET-6: the subject is the setting's command name (cmdKey, else jsonKey),
  // which is unique, not its label: nine rows share "Auto-start at boot".
  systemEventPost(SYSEVT_SETTING_CHANGED, entry->cmdKey ? entry->cmdKey : entry->jsonKey, val);
#if ENABLE_OLED_DISPLAY
  // A remote setting change must repaint without waiting for physical input.
  { extern void oledMarkDirty(); oledMarkDirty(); }
#endif
}

void finishSettingChange(const void* fieldPtr, const SettingEntry* entry) {
  (void)requestSettingsPersist();
  notifySettingChanged(fieldPtr, entry);
}

const char* handleSettingCommand(const SettingEntry* entry, const String& argsInput) {
  if(entry && entry->internalSecret)return "Error: use the dedicated secret command";
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!entry || !entry->valuePtr || !entry->jsonKey) return "Error: Setting unavailable";
  
  String valStr = argsInput;
  if (valStr.length() != argsInput.length()) return "Error: Not enough memory to update setting";
  valStr.trim();
  if (valStr.length() == 0) {
    // No argument - show current value
    EXT_RAM_BSS_ATTR static char buf[128];
    switch (entry->type) {
      case SETTING_INT:
        snprintf(buf, sizeof(buf), "%s = %d", entry->jsonKey, *((int*)entry->valuePtr));
        break;
      case SETTING_U8:
        snprintf(buf, sizeof(buf), "%s = %u", entry->jsonKey, (unsigned)*((uint8_t*)entry->valuePtr));
        break;
      case SETTING_U16:
        snprintf(buf, sizeof(buf), "%s = %u", entry->jsonKey, (unsigned)*((uint16_t*)entry->valuePtr));
        break;
      case SETTING_U32:
        snprintf(buf, sizeof(buf), "%s = %lu", entry->jsonKey, (unsigned long)*((uint32_t*)entry->valuePtr));
        break;
      case SETTING_EPOCH_MS:
        snprintf(buf, sizeof(buf), "%s = %lld", entry->jsonKey, (long long)*((int64_t*)entry->valuePtr));
        break;
      case SETTING_FLOAT:
        snprintf(buf, sizeof(buf), "%s = %.3f", entry->jsonKey, *((float*)entry->valuePtr));
        break;
      case SETTING_BOOL:
        snprintf(buf, sizeof(buf), "%s = %s", entry->jsonKey, *((bool*)entry->valuePtr) ? "true" : "false");
        break;
      case SETTING_STRING:
        if (entry->isSecret && ((String*)entry->valuePtr)->length() > 0) {
          snprintf(buf, sizeof(buf), "%s = ********", entry->jsonKey);
        } else {
          snprintf(buf, sizeof(buf), "%s = %s", entry->jsonKey, ((String*)entry->valuePtr)->c_str());
        }
        break;
      default: return "Error: Unknown setting type";
    }
    return buf;
  }
  if (entry->readOnly) return "Error: Setting is read-only";
  if (!entry->supported()) return "Error: Setting unavailable on this hardware. Check device capabilities.";
  
  const char* p = valStr.c_str();
  
  // Parse and validate based on type
  switch (entry->type) {
    case SETTING_INT:
    case SETTING_U8:
    case SETTING_U16:
    case SETTING_U32: {
      char* end = nullptr;
      errno = 0;
      const long long v = strtoll(p, &end, 10);
      if (end == p || end != p + valStr.length() || errno == ERANGE) return "Error: Expected a whole decimal number";
      const long long low = entry->type == SETTING_INT ? INT_MIN : 0;
      const long long high = entry->type == SETTING_INT ? INT_MAX :
                            entry->type == SETTING_U8 ? UINT8_MAX :
                            entry->type == SETTING_U16 ? UINT16_MAX : UINT32_MAX;
      if (v < low || v > high) return "Error: Value exceeds setting storage range";
      if (entry->minVal != 0 || entry->maxVal != 0) {
        if (v < entry->minVal || v > entry->maxVal) {
          EXT_RAM_BSS_ATTR static char errBuf[128];
          snprintf(errBuf, sizeof(errBuf), "Error: %s must be %d..%d", entry->jsonKey, entry->minVal, entry->maxVal);
          return errBuf;
        }
      }
      // Width-correct write — otherwise a uint8_t/uint16_t field would
      // overflow into adjacent struct members (the bug that caused the
      // 2026-05-18 heap-corruption / WDT crash on passphrase set).
      switch (entry->type) {
        case SETTING_INT: setSetting(*((int*)entry->valuePtr), (int)v, entry); break;
        case SETTING_U8:  setSetting(*((uint8_t*)entry->valuePtr), (uint8_t)v, entry); break;
        case SETTING_U16: setSetting(*((uint16_t*)entry->valuePtr), (uint16_t)v, entry); break;
        case SETTING_U32: setSetting(*((uint32_t*)entry->valuePtr), (uint32_t)v, entry); break;
        default: break;  // unreachable — outer switch already filtered
      }
      char optionName[48];
      if (settingOptionLabel(entry, v, optionName, sizeof(optionName))) {
        BROADCAST_PRINTF("%s set to %s", entry->jsonKey, optionName);
      } else {
        BROADCAST_PRINTF("%s set to %lld", entry->jsonKey, v);
      }
      return "[Settings] Configuration updated";
    }
    case SETTING_FLOAT: {
      char* end = nullptr;
      errno = 0;
      const float f = strtof(p, &end);
      if (end == p || end != p + valStr.length() || errno == ERANGE || !std::isfinite(f)) return "Error: Expected a finite number";
      if (entry->minVal != 0 || entry->maxVal != 0) {
        if (f < (float)entry->minVal || f > (float)entry->maxVal) {
          EXT_RAM_BSS_ATTR static char errBuf[128];
          snprintf(errBuf, sizeof(errBuf), "Error: %s must be %d..%d", entry->jsonKey, entry->minVal, entry->maxVal);
          return errBuf;
        }
      }
      setSetting(*((float*)entry->valuePtr), f, entry);
      BROADCAST_PRINTF("%s set to %.3f", entry->jsonKey, f);
      return "[Settings] Configuration updated";
    }
    case SETTING_BOOL: {
      const int parsed = parseBoolArg(valStr);
      if (parsed < 0) return "Error: Expected on/off, true/false, 1/0, or enable/disable";
      const bool v = parsed != 0;
      setSetting(*((bool*)entry->valuePtr), v, entry);
      BROADCAST_PRINTF("%s set to %s", entry->jsonKey, v ? "true" : "false");
      return "[Settings] Configuration updated";
    }
    case SETTING_STRING: {
      String& field = *((String*)entry->valuePtr);
      // Reserve before assignment: Arduino String otherwise invalidates the
      // previous value when its copy allocation fails.
      if (field != valStr && !field.reserve(valStr.length())) return "Error: Not enough memory to update setting";
      setSetting(field, valStr, entry);
      if (entry->isSecret) {
        BROADCAST_PRINTF("%s updated", entry->jsonKey);
      } else {
        BROADCAST_PRINTF("%s set to %s", entry->jsonKey, p);
      }
      return "[Settings] Configuration updated";
    }
    case SETTING_EPOCH_MS:
      return "Error: Setting is read-only";  // instants are written by the firmware only
  }
  return "Error: Unknown setting type";
}

// ============================================================================
// Settings-editor field commands
// ----------------------------------------------------------------------------
// Static, registered CLI commands — one per editable setting that had no
// dedicated module command — so the web/OLED settings screen can save those
// fields. NOT runtime auto-registration: these are real CommandEntry rows in a
// static table the skill scanner sees. Each looks up its OWN SettingEntry by
// its (unique) cmdKey and writes via handleSettingCommand. Settings that need a
// live apply action keep pointing their cmdKey at a dedicated command instead.
// ============================================================================
const SettingEntry* findSettingByCmdKey(const char* cmdKey) {
  if (!cmdKey || !cmdKey[0]) return nullptr;
  size_t n = 0;
  const SettingsModule** mods = getSettingsModules(n);
  for (size_t m = 0; m < n; m++) {
    const SettingsModule* mod = mods[m];
    if (!mod) continue;
    for (size_t i = 0; i < mod->count; i++) {
      const SettingEntry* e = &mod->entries[i];
      if (e->cmdKey && strcasecmp(e->cmdKey, cmdKey) == 0) return e;
    }
  }
  return nullptr;
}

#define SETTING_EDITOR_CMD(func, cmdKeyLit) \
  static const char* func(const String& a) { \
    RETURN_VALID_IF_VALIDATE_CSTR(); \
    const SettingEntry* e = findSettingByCmdKey(cmdKeyLit); \
    if (!e) return "Error: setting not found for this command"; \
    return handleSettingCommand(e, a); \
  }

SETTING_EDITOR_CMD(cmd_set_sessionidleweb,      "sessionidleweb")
SETTING_EDITOR_CMD(cmd_set_sessionidleserial,   "sessionidleserial")
SETTING_EDITOR_CMD(cmd_set_sessionidleble,      "sessionidleble")
SETTING_EDITOR_CMD(cmd_set_sessionidledisplay,  "sessionidledisplay")
#ifdef UART_LINK_PORT
SETTING_EDITOR_CMD(cmd_set_sessionidleuart,     "sessionidleuart")
#endif
SETTING_EDITOR_CMD(cmd_set_logcategorytags,     "logcategorytags")
SETTING_EDITOR_CMD(cmd_set_tofi2cclockhz,       "tofi2cclockhz")
SETTING_EDITOR_CMD(cmd_set_presencedevicepollms,"presencedevicepollms")
SETTING_EDITOR_CMD(cmd_set_apdsdevicepollms,    "apdsdevicepollms")
SETTING_EDITOR_CMD(cmd_set_gpsdevicepollms,     "gpsdevicepollms")
SETTING_EDITOR_CMD(cmd_set_sensorlogpath,       "sensorlogpath")
SETTING_EDITOR_CMD(cmd_set_eirequirelabels,     "eirequirelabels")
SETTING_EDITOR_CMD(cmd_set_eimaxdetections,     "eimaxdetections")
SETTING_EDITOR_CMD(cmd_set_eiinterval,          "eiinterval")
SETTING_EDITOR_CMD(cmd_set_srautostart,         "srautostart")
SETTING_EDITOR_CMD(cmd_set_srmodelsource,       "srmodelsource")
#if ENABLE_DICTATION || ENABLE_LOCAL_STT
SETTING_EDITOR_CMD(cmd_set_sttsavetranscripts,   "sttsavetranscripts")
SETTING_EDITOR_CMD(cmd_set_sttspeechfloor,       "sttspeechfloor")
SETTING_EDITOR_CMD(cmd_set_sttsilencefloor,      "sttsilencefloor")
SETTING_EDITOR_CMD(cmd_set_sttnoisepercentile,   "sttnoisepercentile")
SETTING_EDITOR_CMD(cmd_set_sttdecisionpre,       "sttdecisionpre")
SETTING_EDITOR_CMD(cmd_set_sttdecisionhold,      "sttdecisionhold")
SETTING_EDITOR_CMD(cmd_set_sttautogain,          "sttautogain")
SETTING_EDITOR_CMD(cmd_set_sttg2speechfloor,     "sttg2speechfloor")
SETTING_EDITOR_CMD(cmd_set_sttg2silencefloor,    "sttg2silencefloor")
SETTING_EDITOR_CMD(cmd_set_sttg2noisepercentile, "sttg2noisepercentile")
SETTING_EDITOR_CMD(cmd_set_sttg2decisionpre,     "sttg2decisionpre")
SETTING_EDITOR_CMD(cmd_set_sttg2decisionhold,    "sttg2decisionhold")
// The onset modulation gate's ratio must exceed 1.00 (stt/stt_segmenter.h): the
// editor refuses 1-100 (continuousSegmenterConfig lifts such a value read from a
// settings file to 101, the most permissive gate).
static const char* sttDecisionModCommand(const char* cmdKey, const String& a) {
  const SettingEntry* e = findSettingByCmdKey(cmdKey);
  if (!e) return "Error: setting not found for this command";
  String value = a;
  if (value.length() != a.length()) return "Error: Not enough memory to update setting";
  value.trim();
  int ratio = 0;
  if (value.length() && parseIntArg(value.c_str(), 1, 100, ratio)) {
    EXT_RAM_BSS_ATTR static char refused[96];
    snprintf(refused, sizeof(refused), "Error: %s must be 0 (off) or 101..1000", cmdKey);
    return refused;
  }
  return handleSettingCommand(e, a);
}
static const char* cmd_set_sttdecisionmod(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return sttDecisionModCommand("sttdecisionmod", a);
}
static const char* cmd_set_sttg2decisionmod(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return sttDecisionModCommand("sttg2decisionmod", a);
}
SETTING_EDITOR_CMD(cmd_set_sttg2autogain,        "sttg2autogain")
SETTING_EDITOR_CMD(cmd_set_sttphraselevel,       "sttphraselevel")
#endif
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
SETTING_EDITOR_CMD(cmd_set_g2holdaction,         "g2holdaction")
SETTING_EDITOR_CMD(cmd_set_g2holdsource,         "g2holdsource")
SETTING_EDITOR_CMD(cmd_set_g2holdunprofiled,     "g2holdunprofiled")
#endif
#if ENABLE_QUICKNOTE
SETTING_EDITOR_CMD(cmd_set_notemaxsec,           "notemaxsec")
SETTING_EDITOR_CMD(cmd_set_notemic,              "notemic")
#endif
SETTING_EDITOR_CMD(cmd_set_eventlog,            "eventlog")
SETTING_EDITOR_CMD(cmd_set_notifydevicebanners,        "notifydevicebanners")
SETTING_EDITOR_CMD(cmd_set_notifydevicetoasts,         "notifydevicetoasts")
SETTING_EDITOR_CMD(cmd_set_notifydevicequeue,          "notifydevicequeue")
SETTING_EDITOR_CMD(cmd_set_notifydeviceg2,             "notifydeviceg2")
SETTING_EDITOR_CMD(cmd_set_notifydeviceapp,            "notifydeviceapp")
// ESP-NOW frame capture. Both settings are READ by the capture path
// (System_ESPNow.cpp:5813) but nothing ever wrote them: their SettingEntry rows
// named these commands and the commands were never added, so the feature could
// not be switched on from any surface. Found by `settings_registry.py check`.
SETTING_EDITOR_CMD(cmd_set_espnowcapturetosd,          "espnowcapturetosd")
SETTING_EDITOR_CMD(cmd_set_espnowcaptureskipheartbeats, "espnowcaptureskipheartbeats")
SETTING_EDITOR_CMD(cmd_set_wifiautostart, "wifiautostart")
SETTING_EDITOR_CMD(cmd_set_espnowautostart, "espnowautostart")
SETTING_EDITOR_CMD(cmd_set_oledautostart, "oledautostart")
SETTING_EDITOR_CMD(cmd_set_eiautostart, "eiautostart")
SETTING_EDITOR_CMD(cmd_set_automationautostart, "automationautostart")

// System logging retains its persisted-flags editor; sensor-log editors live
// with their runtime policy in System_SensorLogging.
static const char* cmd_set_systemlogflags(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const SettingEntry* e = findSettingByCmdKey("systemlogflags");
  if (!e) return "Error: setting not found for this command";
  String value = a;
  value.trim();
  if (value.length() == 0) return handleSettingCommand(e, a);  // query: the live mask stays
  // Only a mask the parser accepts is stored, and only a stored mask is applied.
  DebugFlagMask mask = (DebugFlagMask)0;
  if (!parseSystemLogFlags(value, mask)) {
    return "Error: Not a hex mask. Give up to 64 hex digits, for example 0x15.";
  }
  const char* r = handleSettingCommand(e, a);
  if (!commandReplyIsFailure(r)) systemLogApplyPersistedFlags();
  return r;
}

const CommandEntry settingEditorCommands[] = {
  { "sessionidleweb",      "Set web CLI session idle-logout (min)",      true, cmd_set_sessionidleweb,      "Usage: sessionidleweb <0-1440>" },
  { "sessionidleserial",   "Set serial session idle-logout (min)",       true, cmd_set_sessionidleserial,   "Usage: sessionidleserial <0-1440>" },
  { "sessionidleble",      "Set BLE session idle-logout (min)",          true, cmd_set_sessionidleble,      "Usage: sessionidleble <0-1440>" },
  { "sessionidledisplay",  "Set OLED session idle-logout (min)",         true, cmd_set_sessionidledisplay,  "Usage: sessionidledisplay <0-1440>" },
#ifdef UART_LINK_PORT
  { "sessionidleuart",     "Set UART link session idle-logout (min)",    true, cmd_set_sessionidleuart,     "Usage: sessionidleuart <0-1440>" },
#endif
  { "logcategorytags",     "Set log category-tags flag (persist only)",  true, cmd_set_logcategorytags,     "Usage: logcategorytags <0|1>" },
  { "tofi2cclockhz",       "Set ToF I2C clock (Hz)",                     true, cmd_set_tofi2cclockhz,       "Usage: tofi2cclockhz <50000-400000>" },
  { "presencedevicepollms","Set presence sensor poll interval (ms)",     true, cmd_set_presencedevicepollms,"Usage: presencedevicepollms <50-5000>" },
  { "apdsdevicepollms",    "Set APDS poll interval (ms)",                true, cmd_set_apdsdevicepollms,    "Usage: apdsdevicepollms <value>" },
  { "gpsdevicepollms",     "Set GPS poll interval (ms)",                 true, cmd_set_gpsdevicepollms,     "Usage: gpsdevicepollms <value>" },
  { "sensorlogpath",       "Set default sensor-log file path",           true, cmd_set_sensorlogpath,       "Usage: sensorlogpath <\"/path\">" },
  { "sensorlogmask",       "Set sensor-log sensor bitmask",              true, cmd_sensorlogmask,       "Usage: sensorlogmask <0-255>" },
  { "sensorlogformat",     "Set sensor-log format (0=text,1=csv,2=track)", true, cmd_sensorlogformat,
    "Usage: sensorlogformat <0|1|2>\n  Track (2) replaces the saved sensor selection with GPS-only." },
  { "systemlogflags",      "Set system-log debug category mask (hex)",   true, cmd_set_systemlogflags,      "Usage: systemlogflags <0x...>" },
  { "eirequirelabels",     "Set Edge Impulse require-labels flag",       true, cmd_set_eirequirelabels,     "Usage: eirequirelabels <0|1>" },
  { "eimaxdetections",     "Set Edge Impulse max detections",            true, cmd_set_eimaxdetections,     "Usage: eimaxdetections <value>" },
  { "eiinterval",          "Set Edge Impulse inference interval (ms)",   true, cmd_set_eiinterval,          "Usage: eiinterval <100-10000>" },
  { "srautostart",         "Set ESP-SR auto-start flag",                 true, cmd_set_srautostart,         "Usage: srautostart <0|1>" },
  { "srmodelsource",       "Set ESP-SR model source",                    true, cmd_set_srmodelsource,       "Usage: srmodelsource <value>" },
#if ENABLE_DICTATION || ENABLE_LOCAL_STT
  { "sttsavetranscripts", "Save recognized text; changes apply to the next STT session.", true, cmd_set_sttsavetranscripts, "Usage: sttsavetranscripts [0|1]" },
  { "sttspeechfloor", "Continuous-STT speech onset floor in frame-RMS counts; applies to the next session.", true, cmd_set_sttspeechfloor, "Usage: sttspeechfloor [1-32767]" },
  { "sttsilencefloor", "Continuous-STT silence floor in frame-RMS counts; applies to the next session.", true, cmd_set_sttsilencefloor, "Usage: sttsilencefloor [1-32767]" },
  { "sttnoisepercentile", "Continuous-STT noise-window percentile used as the room level; applies to the next session.", true, cmd_set_sttnoisepercentile, "Usage: sttnoisepercentile [0-50]" },
  { "sttdecisionpre", "Continuous-STT level-robust onset: a phrase may also open on the pre-emphasised level, matched to the room (coefficient x0.01; 0 = raw level only, 97 = default); applies to the next session.", true, cmd_set_sttdecisionpre, "Usage: sttdecisionpre [0-100]" },
  { "sttdecisionmod", "Continuous-STT onset noise control: the pre-emphasised level votes only while its last 500 ms is modulated (ratio x0.01; 0 = off, the default). A noisy-room mode that gives back far speech; applies to the next session.", true, cmd_set_sttdecisionmod, "Usage: sttdecisionmod [0|101-1000]" },
  { "sttdecisionhold", "Continuous-STT onset noise control: a phrase only the pre-emphasised level opened needs the raw level to reach its onset rule before raw votes hold it open (0 = off, the default); applies to the next session.", true, cmd_set_sttdecisionhold, "Usage: sttdecisionhold [0|1]" },
  { "sttg2speechfloor", "G2 glasses-mic profile: speech onset floor in frame-RMS counts; applies to the next session.", true, cmd_set_sttg2speechfloor, "Usage: sttg2speechfloor [1-32767]" },
  { "sttg2silencefloor", "G2 glasses-mic profile: silence floor in frame-RMS counts; applies to the next session.", true, cmd_set_sttg2silencefloor, "Usage: sttg2silencefloor [1-32767]" },
  { "sttg2noisepercentile", "G2 glasses-mic profile: noise-window percentile used as the room level; applies to the next session.", true, cmd_set_sttg2noisepercentile, "Usage: sttg2noisepercentile [0-50]" },
  { "sttg2decisionpre", "G2 glasses-mic profile: level-robust onset (x0.01; 0 = raw level only, 97 = default); applies to the next session.", true, cmd_set_sttg2decisionpre, "Usage: sttg2decisionpre [0-100]" },
  { "sttg2decisionmod", "G2 glasses-mic profile: onset modulation gate (ratio x0.01; 0 = off, the default); applies to the next session.", true, cmd_set_sttg2decisionmod, "Usage: sttg2decisionmod [0|101-1000]" },
  { "sttg2decisionhold", "G2 glasses-mic profile: onset raw-latch hold (0 = off, the default); applies to the next session.", true, cmd_set_sttg2decisionhold, "Usage: sttg2decisionhold [0|1]" },
  { "sttg2autogain", "G2 glasses-mic profile: STT multiplies the glasses audio (1..8). Starts at x1 and changes only when several sessions agree. Applies to the next session.", true, cmd_set_sttg2autogain, "Usage: sttg2autogain [0|1]" },
  { "sttautogain", "STT picks its own onboard-mic gain (changed only when several sessions agree) and a 120 Hz high-pass; 0 = use pdmamplify/pdmhpf. Applies to the next session.", true, cmd_set_sttautogain, "Usage: sttautogain [0|1]" },
  { "sttphraselevel", "Within-phrase leveler: STT steps a session's audio x1..x8 every 0.1 s, for the mic whose automatic gain is on (0 = off, the default). Applies to the next session.", true, cmd_set_sttphraselevel, "Usage: sttphraselevel [0|1]" },
#endif
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
  { "g2holdaction",     "Set what a ring/temple hold on a HW1 lens page does", true, cmd_set_g2holdaction,
    "Usage: g2holdaction [0|1]\n  0 = Off, 1 = QuickNote; a page with its own hold handler always gets the hold first" },
  { "g2holdsource",     "Set which hold starts the hold action", true, cmd_set_g2holdsource,
    "Usage: g2holdsource [0|1]\n  0 = ring only, 1 = ring + temples; glasses firmware that reports no hold source accepts any" },
  { "g2holdunprofiled", "Allow hold actions on unprofiled glasses firmware (testing)", true, cmd_set_g2holdunprofiled,
    "Usage: g2holdunprofiled [0|1]\n  Profiled: both arms 2.2.9.22 or 2.3.2.14 (see g2hold status)" },
#endif
#if ENABLE_QUICKNOTE
  { "notemaxsec",       "Set the longest QuickNote, in seconds", true, cmd_set_notemaxsec,
    "Usage: notemaxsec [10-120]\n  Default 60 with on-device transcription, 30 with the Pi (which caps every note at 30)" },
  { "notemic",          "Set the microphone for CLI and web QuickNotes", true, cmd_set_notemic,
    "Usage: notemic [0|1|2]\n  0 = Auto (the paired wearer's glasses if connected, else the board mic), 1 = Glasses, 2 = Board mic\n  Notes started from the glasses always use the glasses mic" },
#endif
  { "eventlog",            "Enable/disable the structured event-history log (events.log)", true, cmd_set_eventlog,
    "Usage: eventlog <0|1>\n  One line per system event, durable across reboots. Display/behavior unaffected." },
  { "notifydevicebanners",        "Enable/disable OLED notification banners",   true, cmd_set_notifydevicebanners,        "Usage: notifydevicebanners <0|1>" },
  { "notifydevicetoasts",         "Enable/disable web notification toasts",     true, cmd_set_notifydevicetoasts,         "Usage: notifydevicetoasts <0|1>" },
  { "notifydevicequeue",          "Enable/disable the notification-center queue", true, cmd_set_notifydevicequeue,        "Usage: notifydevicequeue <0|1>" },
  { "notifydeviceg2",             "Enable/disable G2 lens notification cards",  true, cmd_set_notifydeviceg2,             "Usage: notifydeviceg2 <0|1>" },
  { "notifydeviceapp",            "Enable/disable Android app notification cards", true, cmd_set_notifydeviceapp,
    "Usage: notifydeviceapp <0|1>\n  Cards go only to BLE sessions that are logged in; an unauthenticated app sees none." },
  { "espnowcapturetosd",          "Capture ESP-NOW frames to the SD card",      true, cmd_set_espnowcapturetosd,          "Usage: espnowcapturetosd <0|1>\n  Needs an SD card mounted. Sent frames and frames received from paired devices are saved; capture stops at 64 MB per boot." },
  { "espnowcaptureskipheartbeats", "Omit heartbeat frames from the ESP-NOW capture", true, cmd_set_espnowcaptureskipheartbeats, "Usage: espnowcaptureskipheartbeats <0|1>" },
  { "wifiautostart", "Connect to a saved WiFi network at boot: <0|1>", true, cmd_set_wifiautostart, "Usage: wifiautostart <0|1>" },
  { "espnowautostart", "Start ESP-NOW at boot", true, cmd_set_espnowautostart, "Usage: espnowautostart <0|1>" },
  { "oledautostart", "Start the OLED display at boot", true, cmd_set_oledautostart, "Usage: oledautostart <0|1>" },
  { "eiautostart", "Load the default Edge Impulse model at boot", true, cmd_set_eiautostart, "Usage: eiautostart <0|1>" },
  { "automationautostart", "Start the automation scheduler at boot", true, cmd_set_automationautostart, "Usage: automationautostart <0|1>" },
  { "notifydevicekind",           "Set per-event notification visibility (device-wide)", true, cmd_notifydevicekind,
    "Usage: notifydevicekind [list [json]] | <kind> [all|admin|off]\n  Bare: show kinds not at level all; list: show every kind (json = machine form)\n  <kind> alone shows its level; with a level, sets and persists it\n  admin: only admin viewers see it; off: hidden for everyone\n  Levels affect notification displays - events and automations still fire" },
  { "notifyusermute",           "Mute event kinds from notifications for YOUR user", false, cmd_notifyusermute,
    "Usage: notifyusermute [<kind,kind,...>|set <kind> <on|off>|patch <+kind,-kind>|all|none]\n  Bare: show; a kind list replaces the current list; set: change one; patch: change several\n  all/none: mute every current kind/clear; applies only to your logged-in user\n  List valid kinds with 'events kinds'" },
  { "notifyusershow",           "Force event kinds through YOUR importance floor", false, cmd_notifyusershow,
    "Usage: notifyusershow [<kind,kind,...>|set <kind> <on|off>|patch <+kind,-kind>|all|none]\n  Bare: show; a kind list replaces the current list; set: change one; patch: change several\n  all/none: force every current kind/clear; overrides your notifylevel\n  List valid kinds with 'events kinds'" },
  { "notifylevel",              "Set YOUR notification importance floor",     false, cmd_notifylevel,
    "Usage: notifylevel [verbose|standard|alert]\n  Bare: show your current floor (default: standard)\n  verbose: everything; standard: skip routine chatter; alert: security/safety only\n  Nothing is lost - filtered kinds still reach the notification center and automations" },
};
const size_t settingEditorCommandsCount = sizeof(settingEditorCommands) / sizeof(settingEditorCommands[0]);

// ============================================================================
// Settings schema JSON — shared by the local /api/settings/schema web handler
// and the worker's sendBondSchema() (which serializes this to a file for
// transport across the bond). One source of truth means master and worker
// emit identical JSON shapes by construction.
// ============================================================================

// ============================================================================
// controls json — per-module control descriptor (metadata + CURRENT value)
// ============================================================================
// Drives the app's sensor/feature control panels: each entry carries the
// control type + range/options AND the live value, so sliders/steppers/selects/
// toggles render at their real position and two-way-bind. Set a value by
// sending `<key> <value>` — command matching is case-insensitive, so the
// camelCase jsonKey works directly as the command. Scoped to ONE module; the
// full settings surface across all modules would exceed the return/BLE buffer.
// Contract: docs/BLE_SENSOR_CONTROLS_CONTRACT.md.
// Returns false when no module has that name.
static bool buildModuleControlsJson(JsonDocument& doc, const char* moduleName) {
  doc["schema"] = 1;
  doc["module"] = moduleName;
  JsonArray entries = doc["entries"].to<JsonArray>();
  size_t modCount = 0;
  const SettingsModule** mods = getSettingsModules(modCount);
  for (size_t mi = 0; mi < modCount; mi++) {
    const SettingsModule* m = mods[mi];
    if (!m || !m->name || strcasecmp(m->name, moduleName) != 0) continue;
    if (m->description) doc["name"] = m->description;
    for (size_t i = 0; i < m->count; i++) {
      const SettingEntry* e = &m->entries[i];
      if (!e->supported()) continue;
      if (!e || !e->jsonKey || !e->valuePtr || e->isSecret) continue;  // never expose secrets
      JsonObject o = entries.add<JsonObject>();
      // "key" identifies the setting. It is NOT reliably the set command: the
      // command is cmdKey, and only ~20% of rows happen to have a jsonKey that
      // also resolves to a command that writes this setting (audit:
      // docs/CONTROLS_WRITE_INTEGRITY.md — 243/407 DEAD, 6 MISFIRE). A MISFIRE
      // is the dangerous case: the debug row jsonKey "capture" resolves to the
      // camera's `capture` verb, so toggling a log flag took a real photo.
      // Clients MUST send "cmd" and MUST NOT derive a command from "key".
      // Rows with no "cmd" are not settable and should render read-only.
      o["key"]   = e->jsonKey;
      // Only a command this build registers: a row whose setter is compiled
      // out goes without "cmd" and renders read-only.
      if (e->cmdKey && settingsEditorHasCommand(e)) o["cmd"] = e->cmdKey;
      o["label"] = e->label ? e->label : e->jsonKey;
      switch (e->type) {
        case SETTING_INT:    o["type"] = "int";    o["value"] = *(int*)e->valuePtr; break;
        case SETTING_U8:     o["type"] = "int";    o["value"] = (int)*(uint8_t*)e->valuePtr; break;
        case SETTING_U16:    o["type"] = "int";    o["value"] = (int)*(uint16_t*)e->valuePtr; break;
        case SETTING_U32:    o["type"] = "int";    o["value"] = (uint32_t)*(uint32_t*)e->valuePtr; break;
        case SETTING_EPOCH_MS: o["type"] = "int";  o["value"] = *(int64_t*)e->valuePtr; break;
        case SETTING_FLOAT:  o["type"] = "float";  o["value"] = *(float*)e->valuePtr; break;
        case SETTING_BOOL:   o["type"] = "bool";   o["value"] = *(bool*)e->valuePtr; break;
        case SETTING_STRING: o["type"] = "string"; o["value"] = *(String*)e->valuePtr; break;
      }
      if (e->type != SETTING_BOOL && e->type != SETTING_STRING &&
          (e->minVal != 0 || e->maxVal != 0)) {
        o["min"] = e->minVal;
        o["max"] = e->maxVal;
      }
      if (e->optionsText())  o["options"]  = e->optionsText();   // comma-separated -> select
      if (e->readOnly) o["readOnly"] = true;
      if (e->group)    o["group"]    = e->group;
    }
    return true;  // module found + emitted
  }
  return false;
}

// `controls json <module>` -> that module's controls (metadata + current value).
// `controls json` (no module) -> the list of available module names.
const char* cmd_controls(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String args = argsInput; args.trim();

  if (!argWantsJson(args)) {
    return "Error: invalid arguments — Usage: controls json <module>   (e.g. 'controls json imu')\n"
           "       controls json            (lists available modules)";
  }

  // Extract the module token (the first non-'json' token).
  String module = "";
  int start = 0;
  while (start < (int)args.length()) {
    int sp = args.indexOf(' ', start);
    if (sp < 0) sp = args.length();
    String tok = args.substring(start, sp);
    tok.trim();
    if (tok.length() && !tok.equalsIgnoreCase("json")) { module = tok; break; }
    start = sp + 1;
  }

  PSRAM_JSON_DOC(doc);
  if (module.length() == 0) {
    doc["schema"] = 1;
    JsonArray arr = doc["modules"].to<JsonArray>();
    size_t modCount = 0;
    const SettingsModule** mods = getSettingsModules(modCount);
    for (size_t mi = 0; mi < modCount; mi++) {
      if (mods[mi] && mods[mi]->name) arr.add(mods[mi]->name);
    }
  } else if (!buildModuleControlsJson(doc, module.c_str())) {
    return "Error: Unknown module. Run controls json to list the modules.";
  }
  if (doc.overflowed()) return kCommandReplyOutOfMemory;

  static char* controlsJsonBuf = nullptr;
  if (!controlsJsonBuf) controlsJsonBuf = (char*)ps_alloc(4096, AllocPref::PreferPsram, "controls.json");
  if (!controlsJsonBuf) return kCommandReplyOutOfMemory;
  // serializeJson cuts the text off in silence and leaves a full buffer
  // without a terminator, so a list that does not fit is refused.
  const size_t len = serializeJson(doc, controlsJsonBuf, 4096);
  if (len == 0 || len >= 4096 - 1) {
    return "Error: The control list of this module does not fit one reply. Use the web settings page for it.";
  }
  return controlsJsonBuf;
}

void buildSettingsSchemaJson(JsonDocument& doc) {
  JsonArray modules = doc["modules"].to<JsonArray>();

  size_t modCount = 0;
  const SettingsModule** mods = getSettingsModules(modCount);

  for (size_t m = 0; m < modCount; m++) {
    const SettingsModule* mod = mods[m];
    if (!mod) continue;

    JsonObject modObj = modules.add<JsonObject>();
    modObj["name"] = mod->name;
    modObj["section"] = mod->jsonSection ? mod->jsonSection : mod->name;
    modObj["description"] = mod->description ? mod->description : "";
    if (mod->isConnected) {
      modObj["connected"] = mod->isConnected();
    }

    JsonArray entries = modObj["entries"].to<JsonArray>();
    for (size_t i = 0; i < mod->count; i++) {
      const SettingEntry* e = &mod->entries[i];
      if (!e || !e->jsonKey || !e->supported()) continue;

      JsonObject entry = entries.add<JsonObject>();
      entry["key"] = e->jsonKey;
      entry["label"] = e->label ? e->label : e->jsonKey;

      switch (e->type) {
        case SETTING_INT:
        case SETTING_U8:
        case SETTING_U16:
        case SETTING_U32:
        case SETTING_EPOCH_MS: entry["type"] = "int"; break;
        case SETTING_FLOAT:  entry["type"] = "float"; break;
        case SETTING_BOOL:   entry["type"] = "bool"; break;
        case SETTING_STRING: entry["type"] = "string"; break;
      }

      if (e->isSecret) {
        entry["secret"] = true;
        // Report WHETHER a value exists, without ever exposing it, so the web UI
        // can show "(set)" vs "(not set)". The secret value itself is never
        // serialized to the web.
        if (e->type == SETTING_STRING && e->valuePtr)
          entry["set"] = (((String*)e->valuePtr)->length() > 0);
      }
      if (e->readOnly) entry["readOnly"] = true;
      if (e->group)    entry["group"] = e->group;
      // A row is settable only through a setter this build registers; a row
      // whose cmdKey names a compiled-out command carries none, so clients
      // (the web page, the bonded peer's OLED editor) show it read-only
      // instead of sending "Unknown command".
      if (e->cmdKey && settingsEditorHasCommand(e)) entry["cmdKey"] = e->cmdKey;

      if (e->type == SETTING_INT || e->type == SETTING_U8 ||
          e->type == SETTING_U16 || e->type == SETTING_U32 ||
          e->type == SETTING_FLOAT) {
        if (e->minVal != 0 || e->maxVal != 0) {
          entry["min"] = e->minVal;
          entry["max"] = e->maxVal;
        }
      }
      if (e->optionsText()) entry["options"] = e->optionsText();

      switch (e->type) {
        case SETTING_INT:
        case SETTING_U8:
        case SETTING_U16:
        case SETTING_U32:
        case SETTING_EPOCH_MS: entry["default"] = e->intDefault; break;
        case SETTING_FLOAT:  entry["default"] = e->floatDefault; break;
        case SETTING_BOOL:   entry["default"] = (bool)e->intDefault; break;
        case SETTING_STRING: entry["default"] = e->stringDefault ? e->stringDefault : ""; break;
      }
    }
  }

  doc["count"] = modCount;
}

// ============================================================================
// Per-User Settings (merged from user_settings.cpp)
// ============================================================================

#include "System_Mutex.h"  // For FsLockGuard

// ============================================================================
// Batch write commands
// ============================================================================

const char* cmd_beginwrite(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String args = argsInput;
  args.trim();
  if (args.length() != 0) {
    return "Error: invalid arguments — Usage: beginwrite";
  }
  SettingsBatchOwner owner;
  if (!currentSettingsBatchOwner(owner)) {
    return "Error: beginwrite requires a command source";
  }
  if (!beginSettingsWriteBatch(owner)) {
    return "Error: too many active settings batches; save or retry later";
  }
  return "Settings writes coalesced for this command source until savesettings";
}

const char* cmd_savesettings(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String args = argsInput;
  args.trim();
  if (args.length() != 0) {
    return "Error: invalid arguments — Usage: savesettings";
  }

  SettingsBatchOwner owner;
  const bool hasOwner = currentSettingsBatchOwner(owner);
  const SettingsBatchFinish finished =
      hasOwner ? finishSettingsWriteBatch(owner) : SettingsBatchFinish{};

  CommandContext* command =
      static_cast<CommandContext*>(currentCommandContext());
  const bool explicitRequestBatch = command && command->settingsBatchId != 0;

  if (!finished.found && explicitRequestBatch) {
    WARN_STORAGEF("Explicit settings batch %lu was no longer active; "
                  "forcing a conservative full flush",
                  static_cast<unsigned long>(command->settingsBatchId));
  }

  // Preserve standalone `savesettings` as an explicit compatibility flush.
  // A missing explicit request slot also flushes ALL conservatively: expiry
  // may have transferred that slot to the main-loop writer, and returning a
  // no-op here would let HTTP claim durability while that write was still in
  // flight (and could still fail). The shared writer guard serializes us with
  // the expiry attempt. The normal web path disarms its RAII finalizer after a
  // confirmed terminal save, so this conservative path is exceptional rather
  // than an extra write on every request.
  const uint8_t dirtyMask = finished.found
      ? finished.dirtyMask
      : hw1_settings_batch::ALL;
  if (finished.found && !finished.final) {
    return "Settings batch remains open";
  }
  if (dirtyMask == 0) return kSettingsReplySavedNoChange;
  if (!flushSettingsDirtyMask(owner, dirtyMask)) {
    return "Error: settings save failed; savesettings will retry pending files";
  }
  return kSettingsReplySaved;
}

// beginwrite and savesettings are registered in settingsCommands[] above.

// ============================================================================

String getUserSettingsPath(uint32_t userId) {
  char pathBuf[48];
  snprintf(pathBuf, sizeof(pathBuf), HW1_USER_SETTINGS_DIR "/%lu.json", (unsigned long)userId);
  return String(pathBuf);
}

// G-38: an unreadable per-user file used to fail that account's every login
// (isValidUser) and every password reset (the transaction refuses a failed
// load) with no event, so the owner saw only "wrong password". Quarantined, the
// path is absent: this load still fails, the event says why, and the next
// password set writes a fresh file. For any other account that is the owner's
// userresetpassword. Nobody can reset the owner (user 1), so its quarantine
// arms the credential-setup marker and the next boot asks for a new owner
// password (System_FirstTimeSetup). Caller holds the filesystem lock.
static void quarantineUserSettingsFile(uint32_t userId, const String& path, const char* why) {
  String movedTo;
  const bool moved = quarantineCorruptFile(
      path, VFS::systemAuth(VFS::Scopes::USERS, "user_settings.quarantine"), movedTo);
  ERROR_STORAGEF("[user] user_settings/%lu.json unreadable (%s)%s", (unsigned long)userId, why,
                 moved ? " - quarantined" : " - quarantine rename FAILED");
  if (moved && userId == 1) {
    const bool armed = armOwnerCredentialSetup();
    logSystemEvent("USERS", "user_settings/1.json (owner) unreadable (%s) - quarantined to %s; %s",
                   why, movedTo.c_str(),
                   armed ? "the next boot asks for a new owner password"
                         : "setup marker write FAILED, owner cannot log in");
  } else if (moved) {
    logSystemEvent("USERS", "user_settings/%lu.json unreadable (%s) - quarantined to %s; "
                   "this account cannot log in until its password is set again",
                   (unsigned long)userId, why, movedTo.c_str());
  } else {
    logSystemEvent("USERS", "user_settings/%lu.json unreadable (%s) - quarantine rename FAILED",
                   (unsigned long)userId, why);
  }
  systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, path.c_str(),
                  moved ? "unreadable credentials - quarantined; set the password again"
                        : "unreadable credentials - quarantine failed");
}

bool loadUserSettings(uint32_t userId, JsonDocument& doc) {
  doc.clear();
  if (!filesystemReady) return false;

  String path = getUserSettingsPath(userId);
  {
    FsLockGuard guard("user_settings.load");
    // `existsGuarded()==false` conflates genuine absence with storage/access
    // failures. A transaction must create `{}` only for confirmed ENOENT;
    // otherwise a transient probe failure could overwrite a real settings
    // file with a sparse patch. This physical path is trusted: it is derived
    // only from the numeric user ID and remains under the held FS mutex.
    const String physicalPath = String("/littlefs") + path;
    struct stat fileInfo = {};
    errno = 0;
    if (::stat(physicalPath.c_str(), &fileInfo) != 0) {
      if (errno != ENOENT) return false;
      doc.to<JsonObject>();
      doc["schema"] = ConfigLoad::kStateSchema;  // the first key of the file a save creates
      return true;
    }
    File f = VFS::openGuarded(path.c_str(), "r", VFS::systemAuth(VFS::Scopes::USERS, "user_settings.load"));
    if (!f) return false;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {
      doc.clear();
      // NoMemory: the file is intact, only this attempt ran short of heap.
      if (err != DeserializationError::NoMemory) quarantineUserSettingsFile(userId, path, err.c_str());
      return false;
    }

    // A present settings file must be an object. JSON null/arrays/scalars are
    // parseable but structurally corrupt; never flatten them into a new object
    // and save a credential or preference patch over the original bytes.
    // Checked under the lock so the quarantine moves the bytes just parsed.
    if (!doc.is<JsonObject>()) {
      doc.clear();
      quarantineUserSettingsFile(userId, path, "not an object");
      return false;
    }
    // A newer firmware's file is read (its password still logs in);
    // saveUserSettings() refuses the document, so it is never rewritten.
    const uint32_t schema = ConfigLoad::storedSchema(doc);
    if (ConfigLoad::classifySchema(schema) == ConfigLoad::Status::Newer) {
      ConfigLoad::reportNewer(path.c_str(), schema);
    }
  }
  return true;
}

namespace {

// Per-user notification preferences are a read-through cache over these files.
// Invalidate on every save outcome to fence in-flight cache loads, including
// failed saves. A transaction's outer filesystem guard remains held here.
struct UserPrefsInvalidateOnExit {
  ~UserPrefsInvalidateOnExit() { notifUserPrefsInvalidate(); }
};

}  // namespace

bool saveUserSettings(uint32_t userId, const JsonDocument& doc) {
  UserPrefsInvalidateOnExit invalidateOnExit;
  if (!filesystemReady) return false;

  String path = getUserSettingsPath(userId);
  // A document loaded from a newer firmware's file is not written back.
  if (ConfigLoad::classifySchema(ConfigLoad::storedSchema(doc)) == ConfigLoad::Status::Newer) {
    ConfigLoad::reportNewer(path.c_str(), ConfigLoad::storedSchema(doc));
    return false;
  }
  String tmp = path + ".tmp";
  return writeJsonSnapshot(doc, path.c_str(), tmp.c_str(), "user_settings.save").failure == nullptr;
}

UserSettingsTxnStatus runUserSettingsTransaction(uint32_t userId,
                                                 UserSettingsMutator mutator,
                                                 void* context) {
  if (!mutator) return UserSettingsTxnStatus::InvalidArgument;
  if (!filesystemReady) return UserSettingsTxnStatus::FilesystemUnavailable;

  // loadUserSettings() and saveUserSettings() take this same global lock. The
  // guard is task-reentrant, so this outer ownership spans the complete
  // load→mutate→save sequence without deadlocking the nested helpers.
  FsLockGuard transactionGuard("user_settings.transaction");
  if (!transactionGuard.held && !isFsLockedByCurrentTask()) {
    return UserSettingsTxnStatus::LockUnavailable;
  }

  PSRAM_JSON_DOC(base);
  if (!loadUserSettings(userId, base)) {
    return UserSettingsTxnStatus::LoadFailed;
  }
  if (!mutator(base, context) || base.overflowed()) {
    return UserSettingsTxnStatus::MutationRejected;
  }
  if (!saveUserSettings(userId, base)) {
    return UserSettingsTxnStatus::SaveFailed;
  }
  return UserSettingsTxnStatus::Committed;
}

namespace {

struct UserSettingsMergeContext {
  const JsonDocument* patch;
};

bool mergeUserSettingsMutation(JsonDocument& base, void* opaque) {
  const auto* context = static_cast<const UserSettingsMergeContext*>(opaque);
  if (!context || !context->patch || !context->patch->is<JsonObjectConst>()) {
    return false;
  }
  if (!base.is<JsonObject>()) return false;

  JsonObject dst = base.as<JsonObject>();
  for (JsonPairConst kv : context->patch->as<JsonObjectConst>()) {
    dst[kv.key()] = kv.value();
    if (base.overflowed()) return false;
  }
  return true;
}

}  // namespace

// Preferences a user may set through the generic merge (web
// /api/user/settings, notifylevel). The same file holds the password hashes
// and the forced-password-change flag, which only their owners in System_User
// write. Notification kind lists have their own validated transaction.
const char* userSettingsPatchRefusedKey(const JsonDocument& patch) {
  static const char* const kEditable[] = {
    "theme",
    "notifyLevel",
    "dashboardSystemLayout", "dashboardSystemHidden",
    "dashboardConnLayout",   "dashboardConnHidden",
    "dashboardSensorLayout", "dashboardSensorHidden",
  };
  if (!patch.is<JsonObjectConst>()) return "";
  for (JsonPairConst kv : patch.as<JsonObjectConst>()) {
    const char* key = kv.key().c_str();
    if (!key) return "";
    bool editable = false;
    for (const char* allowed : kEditable) {
      if (strcmp(key, allowed) == 0) {
        editable = true;
        break;
      }
    }
    if (!editable) return key;
  }
  return nullptr;
}

bool mergeAndSaveUserSettings(uint32_t userId, const JsonDocument& patch) {
  if (!filesystemReady) return false;
  if (!patch.is<JsonObjectConst>() || patch.overflowed()) return false;
  if (userSettingsPatchRefusedKey(patch) != nullptr) return false;

  UserSettingsMergeContext context{&patch};
  return runUserSettingsTransaction(userId, mergeUserSettingsMutation, &context) ==
         UserSettingsTxnStatus::Committed;
}
