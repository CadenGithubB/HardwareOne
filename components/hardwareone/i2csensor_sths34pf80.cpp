#include "System_BuildConfig.h"
#include "System_Events.h"  // systemEventPost — event register producer

#if ENABLE_PRESENCE_SENSOR

#include <Arduino.h>
#include <Wire.h>
#include <freertos/semphr.h>

#include "i2csensor_sths34pf80.h"
#include "System_Command.h"
#include "System_Debug.h"
#include "System_I2C.h"
#include "System_MemoryMonitor.h"
#include "System_Mutex.h"
#include "System_Settings.h"
#include "System_TaskUtils.h"
#include "System_Utils.h"
#include "System_CommandRegistry.h"

// External dependencies provided by System_I2C.h:
// sensorStatusBumpWith, gSensorPollingPaused

// ============================================================================
// STHS34PF80 Register Definitions
// ============================================================================

// Device identification
#define STHS34PF80_WHO_AM_I       0x0F
#define STHS34PF80_WHO_AM_I_VALUE 0xD3

// Control registers
#define STHS34PF80_CTRL1          0x20
#define STHS34PF80_CTRL2          0x21
#define STHS34PF80_CTRL3          0x22

// Status register
#define STHS34PF80_STATUS         0x23

// Output data registers
#define STHS34PF80_TOBJECT_L      0x26
#define STHS34PF80_TOBJECT_H      0x27
#define STHS34PF80_TAMBIENT_L     0x28
#define STHS34PF80_TAMBIENT_H     0x29
#define STHS34PF80_TOBJ_COMP_L    0x38
#define STHS34PF80_TOBJ_COMP_H    0x39
#define STHS34PF80_TPRESENCE_L    0x3A
#define STHS34PF80_TPRESENCE_H    0x3B
#define STHS34PF80_TMOTION_L      0x3C
#define STHS34PF80_TMOTION_H      0x3D
#define STHS34PF80_TAMB_SHOCK_L   0x3E
#define STHS34PF80_TAMB_SHOCK_H   0x3F

// Function status register
#define STHS34PF80_FUNC_STATUS    0x25

// ODR values for CTRL1
#define STHS34PF80_ODR_OFF        0x00
#define STHS34PF80_ODR_0_25HZ     0x01
#define STHS34PF80_ODR_0_5HZ      0x02
#define STHS34PF80_ODR_1HZ        0x03
#define STHS34PF80_ODR_2HZ        0x04
#define STHS34PF80_ODR_4HZ        0x05
#define STHS34PF80_ODR_8HZ        0x06
#define STHS34PF80_ODR_15HZ       0x07
#define STHS34PF80_ODR_30HZ       0x08

// ============================================================================
// Presence Sensor Cache (owned by this module)
// ============================================================================
// The mutex is created on first start and retained across stops so readers can
// safely copy the invalidated reading. No caller owns or holds this lock.
static PresenceCache sPresenceCache{};
static SemaphoreHandle_t sPresenceCacheMutex = nullptr;

bool presenceCacheSnapshot(PresenceCache& out, uint32_t timeoutMs) {
  out = {};
  SensorCacheGuard guard(sPresenceCacheMutex, pdMS_TO_TICKS(timeoutMs), "presence.snapshot");
  if (!guard.held) return false;
  out = sPresenceCache;
  return true;
}

static bool presenceInvalidateCache() {
  SensorCacheGuard guard(sPresenceCacheMutex, pdMS_TO_TICKS(50), "presence.invalidate");
  if (!guard.held) return false;
  sPresenceCache.dataValid = false;
  return true;
}

// Presence sensor state
bool gPresenceRunning = false;
bool gPresenceConnected = false;
unsigned long gPresenceLastStopTime = 0;
TaskHandle_t gPresenceTaskHandle = nullptr;

// Task creation now handled by createPresenceTask() in System_TaskUtils.cpp

// ============================================================================
// STHS34PF80 Modular Settings Registration
// ============================================================================

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kPresenceSettingEntries[] = {
  { "presenceAutoStart", SETTING_BOOL, &gSettings.presenceAutoStart, 0, 0, nullptr, 0, 1, "Auto-start after boot", nullptr, false, nullptr, "presenceautostart" },
  { "presenceDevicePollMs", SETTING_INT, &gSettings.presenceDevicePollMs, 100, 0, nullptr, 50, 5000, "Poll Interval (ms)", nullptr, false, nullptr, "presencedevicepollms" },
};

static bool isPresenceConnected() {
  return gPresenceConnected;
}

// Columns: name, jsonSection, entries, count, isConnected, description
extern const SettingsModule presenceSettingsModule = {
  "presence",
  "hardware.sensors.presence",
  kPresenceSettingEntries,
  sizeof(kPresenceSettingEntries) / sizeof(kPresenceSettingEntries[0]),
  isPresenceConnected,
  "STHS34PF80 IR presence and motion sensor"
};

// ============================================================================
// Low-level I2C Helper Functions
// ============================================================================
// Resolves the STHS34PF80's bus + TwoWire* from settings (gSettings.presenceBus).
// Returns false (outputs unchanged) when the bus isn't initialized.
static bool presenceResolveBus(uint8_t* outBus, TwoWire** outWire) {
  const uint8_t bus = (uint8_t)gSettings.presenceBus;
  TwoWire* w = i2c() ? i2c()->getWire(bus) : nullptr;
  if (!w) return false;
  *outBus = bus;
  *outWire = w;
  return true;
}

// Raw register helpers. The caller must already own the configured bus through
// one manager transaction; these helpers deliberately do not acquire it again.
static bool writeRegister(TwoWire& wire, uint8_t reg, uint8_t value) {
  wire.beginTransmission(I2C_ADDR_PRESENCE);
  wire.write(reg);
  wire.write(value);
  return (wire.endTransmission() == 0);
}

static bool readRegister(TwoWire& wire, uint8_t reg, uint8_t* value) {
  wire.beginTransmission(I2C_ADDR_PRESENCE);
  wire.write(reg);
  if (wire.endTransmission(false) != 0) return false;

  if (wire.requestFrom(I2C_ADDR_PRESENCE, (uint8_t)1) != 1) return false;
  *value = wire.read();
  return true;
}

static bool readRegisters(TwoWire& wire, uint8_t reg, uint8_t* buffer, uint8_t len) {
  wire.beginTransmission(I2C_ADDR_PRESENCE);
  wire.write(reg);
  if (wire.endTransmission(false) != 0) return false;

  if (wire.requestFrom(I2C_ADDR_PRESENCE, len) != len) return false;
  for (uint8_t i = 0; i < len; i++) {
    buffer[i] = wire.read();
  }
  return true;
}

static bool readInt16(TwoWire& wire, uint8_t regL, int16_t* value) {
  uint8_t buf[2];
  if (!readRegisters(wire, regL, buf, 2)) return false;
  *value = (int16_t)(buf[0] | (buf[1] << 8));
  return true;
}

// ============================================================================
// Presence Sensor Command Handlers
// ============================================================================

const char* cmd_presencestart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (const char* error = i2cOpenCloseArgError(I2C_DEVICE_PRESENCE, argsInput, "openpresence")) return error;
  return cmd_sensorstart_queued(I2C_DEVICE_PRESENCE, "Presence", "openpresence@enqueue",
      "the sensor opens in the background - read it with 'presenceread' once it is up");
}

const char* cmd_presencestop(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (const char* error = i2cOpenCloseArgError(I2C_DEVICE_PRESENCE, argsInput, "closepresence")) return error;
  return cmd_sensorstop_queued(I2C_DEVICE_PRESENCE, "Presence");
}

const char* cmd_presenceread(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (argWantsJson(argsInput)) {
    if (!ensureDebugBuffer()) return SENSOR_JSON_NOBUF;
    int n = presenceBuildDataJson(getDebugBuffer(), 1024);  // shared builder (also feeds sensors json)
    return (n > 0) ? getDebugBuffer() : SENSOR_JSON_UNAVAILABLE;
  }

  if (!gPresenceConnected || !gPresenceRunning) {
    return "Error: [PRESENCE] Sensor not running - use 'openpresence' first";
  }
  
  if (!ensureDebugBuffer()) return "Error: [PRESENCE] Debug buffer unavailable";
  
  PresenceCache presence;
  if (presenceCacheSnapshot(presence, 100)) {
    // No sample since the sensor was opened: the cache holds zeros.
    if (!presence.dataValid) return "Error: [PRESENCE] No reading yet. Retry shortly.";
    snprintf(getDebugBuffer(), 1024,
      "[PRESENCE] Ambient: %.2f°C | Presence: %d %s | Motion: %d %s | TShock: %d %s",
      presence.ambientTemp,
      presence.presenceValue,
      presence.presenceDetected ? "[DETECTED]" : "",
      presence.motionValue,
      presence.motionDetected ? "[DETECTED]" : "",
      presence.tempShockValue,
      presence.tempShockDetected ? "[DETECTED]" : "");
    return getDebugBuffer();
  }

  return "Error: [PRESENCE] Could not read cache";
}

const char* cmd_presencestatus(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (argWantsJson(argsInput)) {
    if (!ensureDebugBuffer()) return SENSOR_JSON_NOBUF;
    int n = presenceBuildDataJson(getDebugBuffer(), 1024);
    return (n > 0) ? getDebugBuffer() : SENSOR_JSON_UNAVAILABLE;
  }

  if (!ensureDebugBuffer()) return "Error: [PRESENCE] Debug buffer unavailable";
  
  PresenceCache presence;
  // A failed copy reports no available reading while retaining lifecycle status.
  (void)presenceCacheSnapshot(presence);
  snprintf(getDebugBuffer(), 1024,
    "[PRESENCE] Status: connected=%d running=%d taskHandle=%p dataValid=%d",
    gPresenceConnected, gPresenceRunning, (void*)gPresenceTaskHandle,
    presence.dataValid);
  return getDebugBuffer();
}

// ============================================================================
// Presence Sensor Initialization and Reading Functions
// ============================================================================

bool presenceStartInternal() {
  if (gPresenceRunning) return true;
  // A stopped task owns its resources until cleanup publishes a null handle.
  if (gPresenceTaskHandle != nullptr) return false;

  // Check memory before creating task
  if (!checkMemoryAvailable("presence", nullptr)) {
    ERROR_PRESENCEF("Error: Insufficient memory for presence sensor");
    return false;
  }

  // Create cache mutex if not already created
  if (!sPresenceCacheMutex) {
    sPresenceCacheMutex = xSemaphoreCreateMutex();
    if (!sPresenceCacheMutex) {
      ERROR_PRESENCEF("Error: Failed to create cache mutex");
      return false;
    }
    DEBUG_PRESENCE_LIFECYCLEF("[PRESENCE] Cache mutex created");
  }

  // Clean up stale cache
  {
    SensorCacheGuard g(sPresenceCacheMutex, pdMS_TO_TICKS(100), "presence.cleanStaleCache");
    if (!g.held) {
      ERROR_PRESENCEF("Error: Could not clear stale presence readings");
      return false;
    }
    sPresenceCache = {};
  }
  INFO_PRESENCE_LIFECYCLEF("Cleaned up stale cache");

  // Initialize sensor synchronously
  if (!gPresenceConnected) {
    if (!presenceInit()) {
      ERROR_PRESENCEF("Error: Failed to initialize STHS34PF80 sensor");
      return false;
    }
  }

  // Set enabled BEFORE creating task - task checks gPresenceRunning on first iteration
  // and will immediately delete itself if it's still false
  gPresenceRunning = true;

  // Create task
  if (!createPresenceTask()) {
    gPresenceRunning = false;
    gPresenceConnected = false;
    ERROR_PRESENCEF("Error: Failed to create presence task");
    return false;
  }
  sensorStatusBumpWith("PRESENCE initialized");
  INFO_PRESENCE_LIFECYCLEF("Sensor started successfully");
  return true;
}

bool presenceInit() {
  if (gPresenceConnected) {
    return true;
  }

  uint8_t bus; TwoWire* wire;
  if (!presenceResolveBus(&bus, &wire)) {
    ERROR_PRESENCEF("Presence bus %d is not initialized", gSettings.presenceBus);
    return false;
  }

  bool initialized = i2cTaskWithTimeout(bus, I2C_ADDR_PRESENCE, 100000, 500, [&]() -> bool {
    // Check WHO_AM_I
    uint8_t whoami;
    if (!readRegister(*wire, STHS34PF80_WHO_AM_I, &whoami)) {
      ERROR_PRESENCEF("Failed to read WHO_AM_I");
      return false;
    }
    
    if (whoami != STHS34PF80_WHO_AM_I_VALUE) {
      ERROR_PRESENCEF("Wrong WHO_AM_I: 0x%02X (expected 0x%02X)", whoami, STHS34PF80_WHO_AM_I_VALUE);
      return false;
    }
    
    INFO_PRESENCE_LIFECYCLEF("WHO_AM_I verified: 0x%02X", whoami);
    
    // Configure CTRL1: ODR 8 Hz (the fastest the default averaging allows), BDU enabled
    // Bits [3:0] = ODR, Bit 4 = BDU, Bits [7:5] reserved (0)
    uint8_t ctrl1 = 0x10 | STHS34PF80_ODR_8HZ;
    if (!writeRegister(*wire, STHS34PF80_CTRL1, ctrl1)) {
      ERROR_PRESENCEF("Failed to configure CTRL1");
      return false;
    }
    
    // Configure CTRL2: Enable presence, motion, and ambient shock detection
    // Defaults are usually fine, but ensure FUNC_CFG_ACCESS is 0
    if (!writeRegister(*wire, STHS34PF80_CTRL2, 0x00)) {
      ERROR_PRESENCEF("Failed to configure CTRL2");
      return false;
    }
    
    gPresenceConnected = true;
    return true;
  });

  // Promote the lazily-created health record to the sensor's real name on the
  // same configured bus. Timing policy belongs to each transaction, not here.
  if (initialized) {
    I2cDeviceManager* mgr = I2cDeviceManager::getInstance();
    if (mgr) mgr->registerDevice(I2C_ADDR_PRESENCE, "STHS34PF80", bus);
  }
  return initialized;
}

// Event-latch state for presence/motion detected/cleared. File-scope so a
// sensor restart resets it — function-local statics survived auto-disable and
// replayed a stale "cleared" edge with a fresh timestamp at the next start.
static bool sPresenceEvtPresent = false;
static uint8_t sPresenceEvtClearPolls = 0;
static bool sMotionActive = false;

bool presencePoll() {
  if (!gPresenceConnected) return false;

  uint8_t bus; TwoWire* wire;
  if (!presenceResolveBus(&bus, &wire)) return false;

  bool dataReady = false;
  uint8_t funcStatus = 0;
  int16_t ambientRaw = 0;
  int16_t objectRaw = 0;
  int16_t compObjRaw = 0;
  int16_t presenceVal = 0;
  int16_t motionVal = 0;
  int16_t tempShockVal = 0;

  bool transactionOk = i2cTaskWithTimeout(bus, I2C_ADDR_PRESENCE, 100000, 100, [&]() -> bool {
    // Read status first
    uint8_t status;
    if (!readRegister(*wire, STHS34PF80_STATUS, &status)) {
      return false;
    }

    // Check if data is ready (bit 2 = DRDY)
    if (!(status & 0x04)) {
      return true;  // No new data, but I2C transaction succeeded
    }

    // Read function status for detection flags
    if (!readRegister(*wire, STHS34PF80_FUNC_STATUS, &funcStatus)) {
      return false;
    }

    if (!readInt16(*wire, STHS34PF80_TAMBIENT_L, &ambientRaw) ||
        !readInt16(*wire, STHS34PF80_TOBJECT_L, &objectRaw) ||
        !readInt16(*wire, STHS34PF80_TOBJ_COMP_L, &compObjRaw) ||
        !readInt16(*wire, STHS34PF80_TPRESENCE_L, &presenceVal) ||
        !readInt16(*wire, STHS34PF80_TMOTION_L, &motionVal) ||
        !readInt16(*wire, STHS34PF80_TAMB_SHOCK_L, &tempShockVal)) {
      return false;
    }
    dataReady = true;
    return true;
  });

  if (!transactionOk || !dataReady) return transactionOk;

  float ambient = ambientRaw / 100.0f;
  float compObj = compObjRaw / 100.0f;

  // Extract detection flags from FUNC_STATUS
  // Current mapping: bit 2 = presence, bit 1 = motion, bit 0 = ambient shock
  bool presence = (funcStatus & 0x04) != 0;
  bool motion = (funcStatus & 0x02) != 0;
  bool tempShock = (funcStatus & 0x01) != 0;

  // Update cache after releasing the I2C bus, so cache contention cannot hold
  // up unrelated devices sharing that bus.
  {
    SensorCacheGuard g(sPresenceCacheMutex, pdMS_TO_TICKS(50), "presence.pollWrite");
    if (g.held) {
      sPresenceCache.ambientTemp = ambient;
      sPresenceCache.objectTemp = objectRaw;
      sPresenceCache.compObjectTemp = compObj;
      sPresenceCache.presenceValue = presenceVal;
      sPresenceCache.motionValue = motionVal;
      sPresenceCache.tempShockValue = tempShockVal;
      sPresenceCache.presenceDetected = presence;
      sPresenceCache.motionDetected = motion;
      sPresenceCache.tempShockDetected = tempShock;
      sPresenceCache.lastUpdate = millis();
      sPresenceCache.dataValid = true;
    }
  }

  // Bus events: rising edge posts immediately (HW level-flag holds while
  // someone is present, so this fires once per arrival). Falling edge is
  // held down for 10 consecutive clear polls (~1-2s) so brief dropouts at
  // the detection margin don't flap cleared/detected pairs into the ring.
  {
    if (presence) {
      sPresenceEvtClearPolls = 0;
      if (!sPresenceEvtPresent) {
        sPresenceEvtPresent = true;
        char sv[12];
        snprintf(sv, sizeof(sv), "%d", (int)presenceVal);
        systemEventPost(SYSEVT_PRESENCE_DETECTED, sv);
      }
    } else if (sPresenceEvtPresent) {
      if (++sPresenceEvtClearPolls >= 10) {
        sPresenceEvtPresent = false;
        sPresenceEvtClearPolls = 0;
        systemEventPost(SYSEVT_PRESENCE_CLEARED);
      }
    }
  }

  // Motion algorithm flag (FUNC_STATUS bit 1) is distinct from presence.
  // Edge-latch it so we post once per rise/fall, not every poll.
  if (motion != sMotionActive) {
    sMotionActive = motion;
    systemEventPost(SYSEVT_MOTION_DETECTED, motion ? "detected" : "cleared");
  }

  return true;
}

// ============================================================================
// Presence Command Registry
// ============================================================================

const char* cmd_presenceautostart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  String arg = argsInput; arg.trim();
  if (arg.length() == 0) {
    return gSettings.presenceAutoStart ? "[Presence] Auto-start: enabled" : "[Presence] Auto-start: disabled";
  }
  arg.toLowerCase();
  if (argIsOn(arg)) {
    setSetting(gSettings.presenceAutoStart, true);
    return "[Presence] Auto-start enabled";
  } else if (argIsOff(arg)) {
    setSetting(gSettings.presenceAutoStart, false);
    return "[Presence] Auto-start disabled";
  }
  return "Error: invalid arguments — Usage: presenceautostart [on|off]";
}

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
// Bus routing for this device. Lives here rather than in System_I2C.cpp so it
// compiles out with the driver — see i2cSetDeviceBusAndReport in System_I2C.h.
static const char* cmd_presencebus(const String& a) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  return i2cSetDeviceBusAndReport(gSettings.presenceBus, a, "presenceBus", i2cInstanceOwner(I2C_DEVICE_PRESENCE, 1));
}

const CommandEntry presenceCommands[] = {
  // 3-level voice: "sensor" -> "presence" -> "open/close"
  { "openpresence", "Start STHS34PF80 IR presence/motion sensor.", true, cmd_presencestart },
  { "closepresence", "Stop STHS34PF80 sensor.", true, cmd_presencestop },
  { "presenceread", "Read STHS34PF80 presence/motion/temperature data. (add 'json' for JSON output)", false, cmd_presenceread },
  { "presencestatus", "Show STHS34PF80 sensor status. (add 'json' for JSON output)", false, cmd_presencestatus },
  
  // Auto-start
  { "presenceautostart", "Enable/disable presence auto-start after boot [on|off]", true, cmd_presenceautostart, "Usage: presenceautostart [on|off]" },
  { "presencebus", "Route STHS34PF80 presence to bus: <0|1> (reboot required)", true, cmd_presencebus, "Usage: presencebus <0|1>" },
};

const size_t presenceCommandsCount = sizeof(presenceCommands) / sizeof(presenceCommands[0]);

// Registration handled by kCommandModules[] in System_Utils.cpp

// ============================================================================
// JSON building for ESP-NOW streaming
// ============================================================================

int presenceBuildDataJson(char* buf, size_t bufSize) {
  if (!buf || bufSize == 0) return 0;
  
  PresenceCache presence;
  if (!presenceCacheSnapshot(presence, 50)) {
    // Cache-lock timeout: not-ready envelope (was: return 0 / no output).
    int pos = sensorEnvelopeBegin(buf, bufSize, false, gPresenceConnected, 0);
    if (pos == 0) return 0;
    int n = snprintf(buf + pos, bufSize - pos,
                     ",\"ambient\":0,\"presence\":0,\"presenceDetected\":false,"
                     "\"motion\":0,\"motionDetected\":false,\"tempShock\":0,\"tempShockDetected\":false}");
    if (n < 0 || (size_t)n >= bufSize - pos) return 0;
    return pos + n;
  }

  int pos = sensorEnvelopeBegin(buf, bufSize, presence.dataValid, gPresenceConnected, presence.lastUpdate);
  if (pos == 0) return 0;
  int n = snprintf(buf + pos, bufSize - pos,
                   ",\"ambient\":%.2f,\"presence\":%d,\"presenceDetected\":%s,"
                   "\"motion\":%d,\"motionDetected\":%s,\"tempShock\":%d,\"tempShockDetected\":%s}",
                   presence.ambientTemp,
                   presence.presenceValue, presence.presenceDetected ? "true" : "false",
                   presence.motionValue, presence.motionDetected ? "true" : "false",
                   presence.tempShockValue, presence.tempShockDetected ? "true" : "false");
  if (n < 0 || (size_t)n >= bufSize - pos) return 0;
  return pos + n;
}

// ============================================================================
// Presence Task Implementation
// ============================================================================

void presenceTask(void* parameter) {
  sPresenceEvtPresent = false;
  sPresenceEvtClearPolls = 0;
  sMotionActive = false;
  INFO_PRESENCE_LIFECYCLEF("Task started (handle=%p, stack=%u bytes)",
                (void*)xTaskGetCurrentTaskHandle(), 
                (unsigned)uxTaskGetStackHighWaterMark(nullptr));
  INFO_PRESENCE_LIFECYCLEF("[MODULAR] presenceTask() running from i2csensor_sths34pf80.cpp");
  
  unsigned long lastPresenceRead = 0;
  unsigned long lastStackLog = 0;

  while (true) {
    // Check if sensor disabled for graceful shutdown
    if (!gPresenceRunning) {
      gPresenceConnected = false;
      // Invalidate under the same lock as readers. Defer task cleanup when a
      // copy is in flight; each wait is bounded and no unlocked write is needed.
      if (!presenceInvalidateCache()) {
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      SENSOR_TASK_EXIT(PRESENCE, gPresenceTaskHandle);
    }

    // Stack watermark tracking + safety bailout
    unsigned long nowMs = millis();
    if ((nowMs - lastStackLog) >= 10000) {
      lastStackLog = nowMs;
      // 'continue' (not 'break') so the top-of-loop shutdown runs the clean
      // SENSOR_TASK_EXIT (vTaskDelete) path instead of returning from the task
      // function with a near-overflowed stack (IllegalInstruction panic).
      if (checkTaskStackSafety("presence", PRESENCE_STACK_WORDS, &gPresenceRunning)) continue;
      if (gPresenceRunning && isDebugFlagSet(DEBUG_PERFORMANCE)) {
        UBaseType_t watermark = uxTaskGetStackHighWaterMark(nullptr);
        DEBUG_PERFORMANCEF("[STACK] sensor_presence watermark=%u bytes", (unsigned)watermark);
      }
      if (gPresenceRunning && isDebugFlagSet(DEBUG_MEMORY)) {
        DEBUG_MEMORY_HEAPF("[HEAP] sensor_presence: free=%u min=%u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
      }
    }
    
    // presencePoll() owns one bus-aware transaction for all register reads.
    if (gPresenceRunning && gPresenceConnected &&
        !pollPaused((uint8_t)gSettings.presenceBus)) {
      unsigned long presencePollMs = (gSettings.presenceDevicePollMs > 0) ? (unsigned long)gSettings.presenceDevicePollMs : 100;
      
      if ((nowMs - lastPresenceRead) >= presencePollMs) {
        bool ok = presencePoll();
        
        if (ok) {
          // ESP-NOW broadcaster obtains a snapshot through presenceBuildDataJson().
        } else {
          if (i2cShouldAutoDisable(I2C_ADDR_PRESENCE,
                                   (uint8_t)gSettings.presenceBus)) {
            uint8_t errors = i2cGetConsecutiveErrors(I2C_ADDR_PRESENCE,
                                                     (uint8_t)gSettings.presenceBus);
            noteSensorAutoDisabled(I2C_DEVICE_PRESENCE);  // before the flag: see System_I2C.h
            gPresenceRunning = false;
            gPresenceConnected = false;
            sensorStatusBumpWith("presence@auto_disabled");
            DEBUG_PRESENCE_LIFECYCLEF("Presence auto-disabled after %u consecutive I2C failures", errors);
            logSystemEvent("SENSOR", "Presence auto-disabled after %u consecutive I2C failures", errors);
            { char det[24]; snprintf(det, sizeof(det), "%u I2C errors", errors);
              systemEventPost(SYSEVT_SENSOR_FAULT, "Presence", det); }
            // 'continue' (not 'break') — see the same note on the stack-safety
            // bailout above. `break` here left the while(true) loop and RETURNED
            // from the task entry point, which FreeRTOS turns into a jump to
            // address 0 (InstrFetchProhibited panic + reboot) rather than a task
            // exit. It also skipped the cache-invalidate the shutdown path
            // performs. gPresenceRunning is cleared above, so the top-of-loop
            // check now runs the clean SENSOR_TASK_EXIT.
            continue;
          }
        }
        lastPresenceRead = nowMs;
      }
    }
    
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ============================================================================
// Presence OLED Mode Registration
// ============================================================================

#if ENABLE_OLED_DISPLAY
#include "i2csensor_sths34pf80_oled.h"
#endif // ENABLE_OLED_DISPLAY

#endif // ENABLE_PRESENCE_SENSOR
