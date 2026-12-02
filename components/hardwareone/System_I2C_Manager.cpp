/**
 * I2C Device Manager Implementation
 * Unified I2C subsystem controller — supports up to NUM_BUSES (currently 2)
 * independent I2C buses, each with its own mutex / Wire instance / clock
 * stack / metrics. Bus 0 = Wire1 (primary STEMMA QT / "I2C1"), bus 1 = Wire
 * (secondary STEMMA QT / "I2C2", only used on boards like the FeatherS3[D]).
 */

#include <new>
#include <Wire.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "System_Debug.h"
#include "System_Events.h"      // systemEventPost — sensor_unresponsive / sensor_recovered
#include "System_I2C_Manager.h"
#include "System_Logging.h"
#include "System_MemUtil.h"     // ps_alloc: the manager object lives in PSRAM
#include "System_Settings.h"
#include "HAL_Board.h"  // boardI2c2RailOn
#include "System_PollPause.h"   // pollPause/pollResume — global sensor-poll pause
#include "System_TaskUtils.h"   // taskStackRecord — taskstats stack-size registry
#include "System_I2C.h"

// I2C bus configuration (defaults, overridden by settings at runtime)
#define I2C_WIRE1_DEFAULT_FREQ 100000
// Separate from every transaction's bus-lock wait. This bounds the low-level
// Wire transfer itself and is intentionally not adapted from device health.
static constexpr uint32_t kI2cWireIoTimeoutMs = 100;

// (Removed i2cPortForBus + the legacy i2c_filter_enable() calls: on IDF >= 5.4
// Arduino's Wire uses the new i2c_master driver, which applies the glitch
// filter itself — esp32-hal-i2c-ng.c sets bus_config.glitch_ignore_cnt = 7 in
// i2cInit(). The old legacy-driver call would conflict with the master driver.)

// Singleton instance
I2cDeviceManager* I2cDeviceManager::instance = nullptr;

// ============================================================================
// Singleton Management
// ============================================================================

I2cDeviceManager::I2cDeviceManager()
  : deviceCount(0), managerMutex(nullptr),
    queueHead(0), queueTail(0), queueMutex(nullptr), pollingPaused(false) {
  // Per-bus arrays — zero everything, wire up Arduino TwoWire pointers.
  // wires[] are set here at construction (compile-time addresses) so the
  // table is always valid even before initBus() runs; busInitialized[] is
  // the gate that prevents transactions on an un-begun bus.
  for (uint8_t b = 0; b < NUM_BUSES; b++) {
    busMutexes[b]         = nullptr;
    currentClockHz[b]     = 0;
    defaultClockHz[b]     = I2C_WIRE1_DEFAULT_FREQ;
    busInitialized[b]     = false;
    lastRecoveryMs[b]     = 0;
    clockStackDepths[b]   = 0;
    memset(&busMetrics[b], 0, sizeof(busMetrics[b]));
    memset(clockStacks[b], 0, sizeof(clockStacks[b]));
  }
  wires[0] = &Wire1;  // bus 0 = primary  → Wire1 → ESP I2C_NUM_1
  wires[1] = &Wire;   // bus 1 = secondary → Wire  → ESP I2C_NUM_0
  memset(deviceQueue, 0, sizeof(deviceQueue));
  memset(pendingDeviceStops, 0, sizeof(pendingDeviceStops));
  memset(deviceStopQueuedAt, 0, sizeof(deviceStopQueuedAt));
}

void I2cDeviceManager::initialize() {
  if (instance) return;

  // PSRAM at the source: the registry, request ring and per-instance stop
  // arrays grow with the instance slots, and no ISR or cache-disabled path
  // reads any of it.
  void* storage = ps_alloc(sizeof(I2cDeviceManager), AllocPolicy::PreferPsram, "i2c.manager");
  if (!storage) {
    Serial.println("[I2C_MGR] FATAL: Failed to allocate manager");
    while(1) delay(1000);
  }
  instance = new (storage) I2cDeviceManager();

  // Create per-bus mutexes (cheap — single FreeRTOS mutex each, ~80 B).
  // Even if bus 1 is never used, the mutex sits idle costing little.
  for (uint8_t b = 0; b < NUM_BUSES; b++) {
    instance->busMutexes[b] = xSemaphoreCreateMutex();
    if (!instance->busMutexes[b]) {
      Serial.printf("[I2C_MGR] FATAL: Failed to create bus %u mutex\n", b);
      while(1) delay(1000);
    }
  }
  instance->managerMutex = xSemaphoreCreateMutex();
  instance->queueMutex   = xSemaphoreCreateMutex();

  if (!instance->managerMutex || !instance->queueMutex) {
    Serial.println("[I2C_MGR] FATAL: Failed to create manager/queue mutexes");
    while(1) delay(1000);
  }

  INFO_I2CF("Manager initialized successfully (NUM_BUSES=%u)", NUM_BUSES);
}

I2cDeviceManager* I2cDeviceManager::getInstance() {
  if (!instance) {
    initialize();
  }
  return instance;
}

// ============================================================================
// Device Registration
// ============================================================================

I2cDevice* I2cDeviceManager::registerDevice(uint8_t addr, const char* name,
                                             uint8_t busIdx) {
  if (!managerMutex) return nullptr;
  if (busIdx >= NUM_BUSES) busIdx = 0;  // clamp invalid bus to primary

  if (xSemaphoreTake(managerMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    // Devices are now keyed on (address, bus). Same physical address can
    // legitimately live on both buses (e.g., two DS3231 RTCs, one per bus)
    // and each gets its own I2cDevice slot with independent health tracking.
    for (int i = 0; i < deviceCount; i++) {
      if (devices[i].address == addr && devices[i].bus == busIdx) {
        // Update name if upgrading from "Auto" to a real name. Transaction
        // timing is never updated here because it is supplied per operation.
        if (strcmp(devices[i].name, "Auto") == 0 && strcmp(name, "Auto") != 0) {
          devices[i].name = name;
          INFO_I2CF("Updated device 0x%02X bus=%u: Auto -> %s",
                    addr, busIdx, name);
        }
        xSemaphoreGive(managerMutex);
        return &devices[i];
      }
    }

    if (deviceCount >= MAX_DEVICES) {
      ERROR_I2CF("Cannot register 0x%02X bus=%u - max devices reached", addr, busIdx);
      xSemaphoreGive(managerMutex);
      return nullptr;
    }

    I2cDevice* dev = &devices[deviceCount++];
    dev->init(addr, name, busIdx);

    INFO_I2CF("Registered device 0x%02X (%s) bus=%u", addr, name, busIdx);

    xSemaphoreGive(managerMutex);
    return dev;
  }

  return nullptr;
}

I2cDevice* I2cDeviceManager::getDevice(uint8_t addr, uint8_t busIdx) {
  if (busIdx >= NUM_BUSES) busIdx = 0;
  for (int i = 0; i < deviceCount; i++) {
    if (devices[i].address == addr && devices[i].bus == busIdx) {
      return &devices[i];
    }
  }
  return nullptr;
}

I2cDevice* I2cDeviceManager::getDeviceAnyBus(uint8_t addr) {
  // Buses in ascending order so a dual-registered address resolves to bus 0
  // deterministically (registration order in devices[] is not bus-ordered).
  for (uint8_t b = 0; b < NUM_BUSES; b++) {
    for (int i = 0; i < deviceCount; i++) {
      if (devices[i].address == addr && devices[i].bus == b) {
        return &devices[i];
      }
    }
  }
  return nullptr;
}

I2cDevice* I2cDeviceManager::getDeviceByName(const char* name) {
  if (!name) return nullptr;
  
  for (int i = 0; i < deviceCount; i++) {
    if (devices[i].name && strcmp(devices[i].name, name) == 0) {
      return &devices[i];
    }
  }
  return nullptr;
}

// ============================================================================
// Bus Operations
// ============================================================================

// Resolve the SDA/SCL pin pair for a given bus from settings. Bus 0 uses the
// primary I2C pins (gSettings.i2cSdaPin/SclPin); bus 1 uses the secondary
// (gSettings.i2c2SdaPin/SclPin). Returns false if the pins are unavailable
// (e.g., -1 on a board without a second port).
static bool busPinsFromSettings(uint8_t bus, int* sda, int* scl) {
  if (bus == 0) {
    *sda = gSettings.i2cSdaPin;
    *scl = gSettings.i2cSclPin;
  } else {
    *sda = gSettings.i2c2SdaPin;
    *scl = gSettings.i2c2SclPin;
  }
  return (*sda >= 0 && *scl >= 0);
}

// ---------------------------------------------------------------------------
// Force bus 0's I2C interrupt onto CPU1 (off the BLE controller's core)
// ---------------------------------------------------------------------------
// The legacy ESP-IDF I2C driver allocates its ISR with esp_intr_alloc(), which
// pins the interrupt to whichever core calls i2c_driver_install() — and that
// happens inside Arduino's TwoWire::begin() (via i2cInit). At boot, begin()
// runs on the main task, which lives on CPU0, the same core as the Bluedroid
// BLE controller (btdm_controller_task). Under RF coexistence a glitchy
// transaction on the gamepad bus (Wire1 / I2C_NUM_1) makes the legacy driver
// re-arm its command from inside the ISR — an interrupt storm that monopolizes
// CPU0 and trips the interrupt watchdog (Int WDT on CPU0). Running begin() on
// CPU1 moves that ISR off the BLE core so the storm can no longer starve it.
//
// TwoWire::begin() guards on `if (i2cIsInit(num))` — once we install on CPU1
// here, every later begin() (e.g. Adafruit_seesaw's own) is a no-op and won't
// drag the ISR back to CPU0. The only path that re-installs is the explicit
// end()+begin() in performBusRecovery(), which routes through here too.
//
// esp_ipc_call_blocking() isn't usable: the IPC task stack is only 1024 B and
// begin()/i2c_driver_install() needs more headroom. Spawn a short-lived task
// pinned to CPU1 with a real stack, run begin() on it, then let it self-delete.
namespace {
struct BusBeginReq {
  TwoWire* wire;
  int sda;
  int scl;
  SemaphoreHandle_t done;
};
void busBeginTask(void* arg) {
  BusBeginReq* req = static_cast<BusBeginReq*>(arg);
  req->wire->begin(req->sda, req->scl);
  xSemaphoreGive(req->done);   // begin() complete; req is no longer touched
  vTaskDelete(nullptr);
}
}  // namespace

// Run wire->begin(sda, scl) on CPU1 and block until it finishes. Falls back to
// a direct begin on the current core if the helper task can't be created.
static void beginBusOnCpu1(TwoWire* wire, int sda, int scl) {
  SemaphoreHandle_t done = xSemaphoreCreateBinary();
  if (!done) { wire->begin(sda, scl); return; }
  BusBeginReq req{ wire, sda, scl, done };
  TaskHandle_t th = nullptr;
  taskStackRecord("i2c0_begin", 4096);
  BaseType_t ok = xTaskCreatePinnedToCore(busBeginTask, "i2c0_begin", 4096,
                                          &req, 10, &th, 1 /* CPU1 */);
  if (ok != pdPASS) {
    vSemaphoreDelete(done);
    wire->begin(sda, scl);     // fallback: begin on the current core
    return;
  }
  xSemaphoreTake(done, portMAX_DELAY);   // req must outlive the task
  vSemaphoreDelete(done);
}

void I2cDeviceManager::initBus(uint8_t busIdx, int sdaPin, int sclPin, uint32_t hz) {
  if (busIdx >= NUM_BUSES) return;
  const int hardwarePort = busIdx == 0 ? 1 : 0;
  if (hardwarePort == CAMERA_SCCB_I2C_PORT && !CAMERA_SCCB_SHARED) {
    WARN_I2CF("Sensor bus %u (%s) unavailable: its controller is reserved for the camera",
              busIdx, busIdx == 0 ? "I2C1/Wire1" : "I2C2/Wire");
    return;
  }
  if (sdaPin < 0 || sclPin < 0) {
    INFO_I2CF("initBus skipped: bus %u pins invalid (sda=%d scl=%d)", busIdx, sdaPin, sclPin);
    return;
  }
  SemaphoreHandle_t mutex = busMutexes[busIdx];
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(2000)) != pdTRUE) return;
  struct Unlock { SemaphoreHandle_t mutex; ~Unlock(){xSemaphoreGive(mutex);} } unlock{mutex};
  if (busHasClients(busIdx)) {
    WARN_I2CF("Bus %u reconfiguration refused: active client; stop camera first", busIdx);
    return;
  }
  TwoWire* wire = wires[busIdx];
  if (!wire) return;

  // Power-gating: bus 1 on some boards (FeatherS3[D]) is powered through a
  // switchable LDO whose enable line is exposed as I2C2_POWER_PIN. Drive it
  // HIGH here, independent of NeoPixel state — previously this was a hidden
  // dependency where the bus only worked if the NeoPixel driver had run
  // first to assert the same physical pin. Now bus 1 owns the assertion
  // for the I2C2 role and the NeoPixel still asserts it for the LED role;
  // either alone keeps the rail up, both is idempotent.
  if (busIdx == 1) {
    const int railPin = boardI2c2RailOn();  // HAL_Board.h; -1 without a rail
    if (railPin >= 0) {
      delay(5);  // brief settle so the LDO is stable before we begin clocking
      INFO_I2CF("I2C2 power pin GPIO%d asserted HIGH (LDO2 enable)", railPin);
    }
  }

  if (busIdx == 0) {
    // Gamepad / Seesaw bus: install its ISR on CPU1, away from the BLE
    // controller on CPU0 (see beginBusOnCpu1 for the coexistence rationale).
    beginBusOnCpu1(wire, sdaPin, sclPin);
  } else {
    wire->begin(sdaPin, sclPin);
  }
  wire->setClock(hz);
  // 100ms TwoWire-level timeout — well under CONFIG_ESP_INT_WDT_TIMEOUT_MS
  // (1500ms) so a hung transaction won't trigger the interrupt watchdog.
  wire->setTimeOut(kI2cWireIoTimeoutMs);
  currentClockHz[busIdx] = hz;
  defaultClockHz[busIdx] = hz;
  busInitialized[busIdx] = true;

  // Glitch filter (ignore pulses < 7 APB cycles, ~88ns @ 80MHz; prevents EMI
  // spurious bus errors) is now applied by the i2c_master driver under Wire —
  // esp32-hal-i2c-ng.c sets glitch_ignore_cnt=7 in i2cInit(). No manual call.

  INFO_I2CF("Bus %u initialized: %s (SDA=%d, SCL=%d, %lu Hz)",
            busIdx, (busIdx == 0) ? "Wire1/I2C1" : "Wire/I2C2",
            sdaPin, sclPin, (unsigned long)hz);
  logSystemEvent("I2C", "bus %u online: %s (SDA=%d SCL=%d @ %lu Hz)",
                 busIdx, (busIdx == 0) ? "I2C1" : "I2C2",
                 sdaPin, sclPin, (unsigned long)hz);
}

void I2cDeviceManager::initBuses() {
  // Bus 0 (primary) — always initialized when I2C is enabled. The caller
  // (initI2cBuses in System_I2C.cpp) already gated on gI2cBusRunning.
  int sda0, scl0;
  if (busPinsFromSettings(0, &sda0, &scl0)) {
    initBus(0, sda0, scl0, I2C_WIRE1_DEFAULT_FREQ);
  } else {
    WARN_I2CF("Bus 0 pins not configured (sda=%d scl=%d) — primary I2C unavailable",
              sda0, scl0);
    logSystemEvent("I2C", "bus 0 init FAILED (pins sda=%d scl=%d) — every device on the primary bus is unavailable",
                   sda0, scl0);
  }

  // Bus 1 (secondary) — only when the user explicitly enabled it AND the
  // board defines valid pins. Skips silently otherwise (no error spam).
  if (gSettings.i2c2Enabled) {
    int sda1, scl1;
    if (busPinsFromSettings(1, &sda1, &scl1)) {
      initBus(1, sda1, scl1, I2C_WIRE1_DEFAULT_FREQ);
    } else {
      WARN_I2CF("i2c2BusEnabled but pins invalid (sda=%d scl=%d) — bus 1 NOT initialized; "
                "check I2C2 settings or use a board with a second port (e.g., FeatherS3[D])",
                sda1, scl1);
      // Symmetric with the bus-0 failure event: a user enabled I2C2 but its pins
      // are invalid, so every device on the secondary bus is silently unavailable.
      logSystemEvent("I2C", "bus 1 init FAILED (i2c2 enabled but pins sda=%d scl=%d invalid) — secondary bus unavailable",
                     sda1, scl1);
    }
  }

  delay(100);
}

bool I2cDeviceManager::retainBus(uint8_t busIdx) {
  if (busIdx >= NUM_BUSES) return false;
  auto mutex = busMutexes[busIdx];
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(500)) != pdTRUE) return false;
  const bool ready = busInitialized[busIdx] && wires[busIdx];
  if (ready) busClients[busIdx].fetch_add(1);
  xSemaphoreGive(mutex);
  return ready;
}
void I2cDeviceManager::releaseBus(uint8_t busIdx) {
  if (busIdx >= NUM_BUSES) return;
  auto mutex = busMutexes[busIdx];
  if (!mutex || xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) return;
  if (busClients[busIdx].load()) busClients[busIdx].fetch_sub(1);
  xSemaphoreGive(mutex);
}

I2cBusRecovery I2cDeviceManager::performBusRecovery(uint8_t busIdx) {
  if (busIdx >= NUM_BUSES) busIdx = 0;
  if (!busInitialized[busIdx]) {
    WARN_I2CF("Bus recovery skipped: bus %u not initialized", busIdx);
    return I2cBusRecovery::NotInitialized;
  }
  TwoWire* wire = wires[busIdx];
  SemaphoreHandle_t mutex = busMutexes[busIdx];
  int sdaPin, sclPin;
  if (!busPinsFromSettings(busIdx, &sdaPin, &sclPin)) {
    ERROR_I2CF("Bus recovery skipped: bus %u pins invalid", busIdx);
    return I2cBusRecovery::PinsInvalid;
  }

  WARN_I2CF("Performing bus %u recovery (SDA=%d SCL=%d)", busIdx, sdaPin, sclPin);

  // Pause polling for THIS bus only — recovery tears down and re-begins just
  // this bus's Wire, so only sensors on it must hold off; the other bus keeps
  // running. Uses the per-bus primitive directly (not pausePolling(), which is
  // the blanket method that also drives the i2cpause/i2cresume CLI latch — we
  // must not disturb that here). Ref-counted, so pair unconditionally.
  pollPause(busIdx);

  bool locked = (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(2000)) == pdTRUE);
  if (!locked) {
    pollResume(busIdx);
    ERROR_I2CF("Bus %u recovery failed - couldn't acquire mutex", busIdx);
    return I2cBusRecovery::Busy;
  }

  if (busHasClients(busIdx)) {
    xSemaphoreGive(mutex);
    pollResume(busIdx);
    WARN_I2CF("Bus %u recovery refused: active client; stop camera first", busIdx);
    return I2cBusRecovery::InUse;
  }

  // 1. End the bus session
  wire->end();
  delay(10);

  // 2. Manual clock toggle to release any device stuck mid-byte
  pinMode(sclPin, OUTPUT);
  pinMode(sdaPin, INPUT_PULLUP);

  for (int i = 0; i < 9; i++) {
    digitalWrite(sclPin, LOW);
    delayMicroseconds(5);
    digitalWrite(sclPin, HIGH);
    delayMicroseconds(5);

    if (digitalRead(sdaPin)) {
      INFO_I2CF("Bus %u SDA released after %d clock pulses", busIdx, i + 1);
      break;
    }
  }

  // 3. Generate STOP condition
  pinMode(sdaPin, OUTPUT);
  digitalWrite(sdaPin, LOW);
  delayMicroseconds(5);
  digitalWrite(sclPin, HIGH);
  delayMicroseconds(5);
  digitalWrite(sdaPin, HIGH);
  delayMicroseconds(5);

  // 4. Reinitialize this bus. Bus 0 re-installs its ISR on CPU1 (the end()
  //    above freed it); keep it off the BLE core across recovery too.
  if (busIdx == 0) {
    beginBusOnCpu1(wire, sdaPin, sclPin);
  } else {
    wire->begin(sdaPin, sclPin);
  }
  wire->setClock(defaultClockHz[busIdx]);
  wire->setTimeOut(kI2cWireIoTimeoutMs);
  currentClockHz[busIdx] = defaultClockHz[busIdx];
  // Glitch filter re-applied automatically by the i2c_master driver on the
  // wire->begin() above (esp32-hal-i2c-ng.c, glitch_ignore_cnt=7).
  delay(50);

  // 5. Reset health for devices on THIS bus only — devices on the other bus
  //    are unaffected by recovery here.
  for (int i = 0; i < deviceCount; i++) {
    if (devices[i].bus == busIdx) {
      devices[i].health.consecutiveErrors = 0;
      devices[i].health.degraded = false;
    }
  }

  xSemaphoreGive(mutex);

  pollResume(busIdx);

  // Stamp last so the cooldown measures from completion, not from entry.
  lastRecoveryMs[busIdx] = millis();

  INFO_I2CF("Bus %u recovery complete", busIdx);
  return I2cBusRecovery::Done;
}

// Minimum gap between two error-driven recoveries of the same bus. The
// BUS_ERROR path recovers on a single event with no threshold (unlike the
// NACK/TIMEOUT paths, which need 3 consecutive failures first), so without a
// cooldown a genuinely broken bus would recover in a tight loop — each attempt
// pausing polling, tearing down Wire, and bit-banging 9 clock pulses.
static const uint32_t kBusRecoveryCooldownMs = 5000;

bool I2cDeviceManager::busRecoveryThrottled(uint8_t busIdx) const {
  if (busIdx >= NUM_BUSES) return false;
  if (lastRecoveryMs[busIdx] == 0) return false;   // never recovered yet
  return (millis() - lastRecoveryMs[busIdx]) < kBusRecoveryCooldownMs;
}

uint8_t I2cDeviceManager::probeDeviceStatus(uint8_t bus, uint8_t addr) {
  if (bus >= NUM_BUSES || !wires[bus] || !busInitialized[bus]) return 4;
  // Address-only transaction: 9 clock bits, no payload. Cheap enough to run on
  // the failure path, and it answers exactly the question the classifier needs
  // — does this device still ACK its address, or is the bus itself unhappy?
  wires[bus]->beginTransmission(addr);
  return wires[bus]->endTransmission(true);
}

uint8_t I2cDeviceManager::probeAddress(uint8_t busIdx, uint8_t address,
                                       const I2cTransactionOptions& options) {
  if (busIdx >= NUM_BUSES || !busInitialized[busIdx] || !wires[busIdx] ||
      !busMutexes[busIdx]) {
    return 4;
  }

  SemaphoreHandle_t mutex = busMutexes[busIdx];
  if (xSemaphoreTake(mutex, pdMS_TO_TICKS(options.lockWaitMs)) != pdTRUE) {
    return 4;
  }

  const uint32_t clockHz = options.clockHz > 0 ? options.clockHz : 100000;
  if (!clockStackPush(busIdx, clockHz)) {
    xSemaphoreGive(mutex);
    return 4;
  }

  setBusClock(busIdx, clockHz);
  wires[busIdx]->beginTransmission(address);
  uint8_t status = wires[busIdx]->endTransmission(true);
  // Confirm a positive reply without reading device data. A QT Py scan showed
  // a transient ACK at an unattached address; arbitrary read-back is unsafe
  // for write-only devices and devices requiring a register-selection command.
  if (status == 0) {
    wires[busIdx]->beginTransmission(address);
    status = wires[busIdx]->endTransmission(true);
  }

  clockStackPop(busIdx);
  setBusClock(busIdx, clockStackTopOrDefault(busIdx));
  xSemaphoreGive(mutex);
  return status;
}

uint8_t i2cWriteThenReadHeld(TwoWire* wire, uint8_t address, const uint8_t* command,
                             size_t commandLen, uint32_t settleUs, uint8_t* reply,
                             size_t replyLen) {
  if (!wire || !command || commandLen == 0 || !reply || replyLen == 0 || replyLen > 32) return 4;
  wire->beginTransmission(address);
  const size_t written = wire->write(command, commandLen);
  uint8_t status = wire->endTransmission(true);
  if (status == 0 && written != commandLen) status = 4;
  if (status != 0) return status;
  delayMicroseconds(settleUs);
  const size_t got = wire->requestFrom(static_cast<uint16_t>(address), replyLen, true);
  if (got != replyLen) {
    while (wire->available()) wire->read();
    return 4;
  }
  for (size_t i = 0; i < replyLen; ++i) reply[i] = (uint8_t)wire->read();
  return 0;
}

uint8_t I2cDeviceManager::identityRead(uint8_t busIdx, uint8_t address, const uint8_t* command,
                                       size_t commandLen, uint32_t settleUs, uint8_t* reply,
                                       size_t replyLen, const I2cTransactionOptions& options) {
  if (busIdx >= NUM_BUSES || !busInitialized[busIdx] || !wires[busIdx] ||
      !busMutexes[busIdx] || !command || commandLen == 0 || !reply || replyLen == 0 ||
      replyLen > 32) {
    return 4;
  }

  SemaphoreHandle_t mutex = busMutexes[busIdx];
  if (xSemaphoreTake(mutex, pdMS_TO_TICKS(options.lockWaitMs)) != pdTRUE) {
    return 4;
  }

  const uint32_t clockHz = options.clockHz > 0 ? options.clockHz : 100000;
  if (!clockStackPush(busIdx, clockHz)) {
    xSemaphoreGive(mutex);
    return 4;
  }

  setBusClock(busIdx, clockHz);
  const uint8_t status = i2cWriteThenReadHeld(wires[busIdx], address, command, commandLen,
                                              settleUs, reply, replyLen);
  clockStackPop(busIdx);
  setBusClock(busIdx, clockStackTopOrDefault(busIdx));
  xSemaphoreGive(mutex);
  return status;
}

void I2cDeviceManager::checkBusRecoveryNeeded() {
  // Evaluate each bus independently. Each has its own mutex, Wire instance and
  // clock stack, so a degradation cascade on one says nothing about the other.
  // Before this was made bus-aware it counted every device in the registry and
  // then always recovered bus 0 (performBusRecovery's default arg) — a bus 1
  // cascade would tear down the healthy primary bus and leave the sick one
  // untouched.
  for (uint8_t b = 0; b < NUM_BUSES; b++) {
    if (!busInitialized[b]) continue;

    int total = 0;
    int degradedCount = 0;
    for (int i = 0; i < deviceCount; i++) {
      if (!devices[i].isInitialized() || devices[i].bus != b) continue;
      total++;
      if (devices[i].isDegraded()) degradedCount++;
    }
    if (total == 0 || degradedCount == 0) continue;

    float degradationPercent = (degradedCount * 100.0f) / total;

    // Quorum floor. The >66% rule assumes a populated bus: with the registry
    // now split per bus, a secondary bus holding one or two devices would hit
    // 100% on a single degraded device and trigger a full bus teardown — far
    // more trigger-happy than the whole-registry behavior this replaces. A
    // lone sick device is already covered by its own degrade / 30s-retry
    // cycle, so require a real quorum before escalating to the bus.
    if (total < 3 || degradedCount < 2) {
      INFO_I2CF("Bus %u health: %d/%d degraded (%.1f%%) - below quorum, no bus recovery",
                b, degradedCount, total, degradationPercent);
      continue;
    }

    // Trigger bus recovery if >66% degraded (2/3 threshold)
    if (degradationPercent > 66.0f) {
      ERROR_I2CF("CRITICAL: bus %u has %d/%d devices degraded (%.1f%%) - triggering bus recovery",
                 b, degradedCount, total, degradationPercent);
      performBusRecovery(b);
    } else {
      INFO_I2CF("Bus %u health: %d/%d devices degraded (%.1f%%) - recovery threshold not reached",
                b, degradedCount, total, degradationPercent);
    }
  }
}

// ============================================================================
// Clock Management
// ============================================================================

bool I2cDeviceManager::clockStackPush(uint8_t bus, uint32_t hz) {
  if (bus >= NUM_BUSES) return false;
  if (clockStackDepths[bus] >= CLOCK_STACK_MAX) {
    // IMPORTANT: do NOT use snprintf+char buffer here. clockStackPush is on
    // the hot path (every I2C transaction); GCC eagerly reserves the full
    // function frame at entry, so any local char[N] adds N bytes to EVERY
    // call, even when this defensive branch isn't taken. Surrounding log lines
    // already identify the bus, so the literal string is fine here.
    broadcastOutput("[I2C_MGR] CRITICAL: clock stack overflow - operation aborted");
    return false;
  }
  clockStacks[bus][clockStackDepths[bus]++] = hz;
  return true;
}

void I2cDeviceManager::clockStackPop(uint8_t bus) {
  if (bus >= NUM_BUSES) return;
  if (clockStackDepths[bus] > 0) {
    clockStackDepths[bus]--;
  }
}

uint32_t I2cDeviceManager::clockStackTopOrDefault(uint8_t bus) {
  if (bus >= NUM_BUSES) return I2C_WIRE1_DEFAULT_FREQ;
  return (clockStackDepths[bus] > 0)
           ? clockStacks[bus][clockStackDepths[bus] - 1]
           : defaultClockHz[bus];
}

void I2cDeviceManager::setBusClock(uint8_t bus, uint32_t hz) {
  if (bus >= NUM_BUSES || !wires[bus]) return;
  if (currentClockHz[bus] != hz) {
    wires[bus]->setClock(hz);
    currentClockHz[bus] = hz;
    delayMicroseconds(50);
  }
}

// ============================================================================
// Metrics Tracking
// ============================================================================

void I2cDeviceManager::updateMetrics(uint8_t bus, uint32_t waitUs, uint32_t txDurationUs, uint32_t clockHz) {
  if (bus >= NUM_BUSES) return;
  I2cBusMetrics& m = busMetrics[bus];

  // Mutex wait metrics
  if (waitUs > 0) m.mutexContentions++;
  if (waitUs > m.maxWaitTimeUs) m.maxWaitTimeUs = waitUs;
  m.avgWaitTimeUs = (m.avgWaitTimeUs * 7 + waitUs) / 8;

  // Transaction duration metrics
  if (txDurationUs > m.maxTransactionDurationUs) {
    m.maxTransactionDurationUs = txDurationUs;
  }
  m.avgTransactionDurationUs = (m.avgTransactionDurationUs * 7 + txDurationUs) / 8;

  // Estimate bytes transferred (rough; assumes 8 bit/byte + 1 ACK bit)
  uint32_t estimatedBytes = (txDurationUs * clockHz) / (8 * 1000000);
  if (estimatedBytes > 0) {
    m.totalBytesTransferred += estimatedBytes;
  }

  updateHistogram(bus, txDurationUs);
}

void I2cDeviceManager::updateHistogram(uint8_t bus, uint32_t txDurationUs) {
  if (bus >= NUM_BUSES) return;
  I2cBusMetrics& m = busMetrics[bus];
  if (txDurationUs < 100) {
    m.txDuration_0_100us++;
  } else if (txDurationUs < 500) {
    m.txDuration_100_500us++;
  } else if (txDurationUs < 2000) {
    m.txDuration_500_2000us++;
  } else {
    m.txDuration_2000plus_us++;
  }
}


// ============================================================================
// I2C Device Lifecycle Management
// ============================================================================

bool I2cDeviceManager::enqueueDeviceStart(I2cDeviceType sensor, uint8_t n) {
  // Refuse to enqueue if the bus is disabled — nothing will drain the queue
  const uint8_t slot = i2cSlot(sensor, n);
  if (!gI2cBusRunning || slot == kI2cNoSlot || !queueMutex) return false;
  
  if (xSemaphoreTake(queueMutex, portMAX_DELAY) == pdTRUE) {
    if (pendingDeviceStops[slot]) {
      xSemaphoreGive(queueMutex);
      return false;
    }
    // Admission is idempotent even when callers race between their status
    // check and enqueue, or when the ring is already full.
    for (int i = queueHead; i != queueTail; i = (i + 1) % DEVICE_QUEUE_SIZE) {
      if (deviceQueue[i].device == sensor && deviceQueue[i].n == n) {
        xSemaphoreGive(queueMutex);
        return true;
      }
    }
    int nextTail = (queueTail + 1) % DEVICE_QUEUE_SIZE;
    if (nextTail == queueHead) {
      xSemaphoreGive(queueMutex);
      return false;  // Queue full
    }
    
    deviceQueue[queueTail].device = sensor;
    deviceQueue[queueTail].queuedAt = millis();
    deviceQueue[queueTail].action = I2cDeviceRequestAction::Start;
    deviceQueue[queueTail].n = n;
    queueTail = nextTail;
    
    xSemaphoreGive(queueMutex);
    return true;
  }
  
  return false;
}

bool I2cDeviceManager::enqueueDeviceStop(I2cDeviceType sensor, uint8_t n) {
  const uint8_t slot = i2cSlot(sensor, n);
  if (slot == kI2cNoSlot || !queueMutex) return false;

  if (xSemaphoreTake(queueMutex, portMAX_DELAY) != pdTRUE) return false;

  // Compact in place from the head, retaining the order of other starts even
  // when the ring wraps. Remove every matching entry of this instance only,
  // including old duplicates; other instances of the type keep their starts.
  int write = queueHead;
  for (int read = queueHead; read != queueTail; read = (read + 1) % DEVICE_QUEUE_SIZE) {
    if (deviceQueue[read].device != sensor || deviceQueue[read].n != n) {
      deviceQueue[write] = deviceQueue[read];
      write = (write + 1) % DEVICE_QUEUE_SIZE;
    }
  }
  queueTail = write;
  if (!pendingDeviceStops[slot]) deviceStopQueuedAt[slot] = millis();
  pendingDeviceStops[slot] = true;
  xSemaphoreGive(queueMutex);
  return true;
}

bool I2cDeviceManager::dequeueDeviceRequest(I2cDeviceRequest* req) {
  if (!queueMutex || !req) return false;
  
  if (xSemaphoreTake(queueMutex, portMAX_DELAY) == pdTRUE) {
    for (uint8_t slot = 0; slot < kI2cSlotCount; ++slot) {
      if (!pendingDeviceStops[slot]) continue;
      I2cDeviceType sensor = I2C_DEVICE_COUNT;
      uint8_t n = 1;
      if (!i2cSlotToRef(slot, sensor, n)) continue;
      req->device = sensor;
      req->n = n;
      req->queuedAt = deviceStopQueuedAt[slot];
      req->action = I2cDeviceRequestAction::Stop;
      pendingDeviceStops[slot] = false;
      xSemaphoreGive(queueMutex);
      return true;
    }
    if (queueHead == queueTail) {
      xSemaphoreGive(queueMutex);
      return false;  // Queue empty
    }
    
    *req = deviceQueue[queueHead];
    queueHead = (queueHead + 1) % DEVICE_QUEUE_SIZE;
    
    xSemaphoreGive(queueMutex);
    return true;
  }
  
  return false;
}

bool I2cDeviceManager::hasPendingDeviceStop(I2cDeviceType sensor, uint8_t n) {
  const uint8_t slot = i2cSlot(sensor, n);
  if (slot == kI2cNoSlot || !queueMutex) return false;
  if (xSemaphoreTake(queueMutex, portMAX_DELAY) != pdTRUE) return false;
  const bool pending = pendingDeviceStops[slot];
  xSemaphoreGive(queueMutex);
  return pending;
}

bool I2cDeviceManager::isInQueue(I2cDeviceType sensor, uint8_t n) {
  if (i2cSlot(sensor, n) == kI2cNoSlot || !queueMutex) return false;
  
  bool found = false;
  if (xSemaphoreTake(queueMutex, portMAX_DELAY) == pdTRUE) {
    for (int i = queueHead; i != queueTail; i = (i + 1) % DEVICE_QUEUE_SIZE) {
      if (deviceQueue[i].device == sensor && deviceQueue[i].n == n) {
        found = true;
        break;
      }
    }
    xSemaphoreGive(queueMutex);
  }
  
  return found;
}

int I2cDeviceManager::getQueuePosition(I2cDeviceType sensor, uint8_t n) {
  if (i2cSlot(sensor, n) == kI2cNoSlot || !queueMutex) return -1;
  
  int pos = -1;
  if (xSemaphoreTake(queueMutex, portMAX_DELAY) == pdTRUE) {
    int idx = 1;
    for (int i = queueHead; i != queueTail; i = (i + 1) % DEVICE_QUEUE_SIZE) {
      if (deviceQueue[i].device == sensor && deviceQueue[i].n == n) {
        pos = idx;
        break;
      }
      idx++;
    }
    xSemaphoreGive(queueMutex);
  }
  
  return pos;
}

int I2cDeviceManager::getQueueDepth() {
  if (!queueMutex || xSemaphoreTake(queueMutex, portMAX_DELAY) != pdTRUE) return 0;
  const int depth = (queueTail - queueHead + DEVICE_QUEUE_SIZE) % DEVICE_QUEUE_SIZE;
  xSemaphoreGive(queueMutex);
  return depth;
}

// These delegate to the global pollPause/pollResume (System_PollPause.h) but
// also track the manager's own `pollingPaused` latch, which isPollingPaused()
// exposes so the i2cpause/i2cresume CLI commands stay idempotent (a double
// i2cpause must not push the global depth counter out of balance). Only that
// command pair calls them: every other pause uses pollPause/pollResume
// directly, because a resume here clears the latch while the depth stays held.
void I2cDeviceManager::pausePolling() {
  pollingPaused = true;
  pollPause();
  INFO_I2CF("Sensor polling paused");
}

void I2cDeviceManager::resumePolling() {
  pollingPaused = false;
  pollResume();
  INFO_I2CF("Sensor polling resumed");
}

// ============================================================================
// Device Discovery
// ============================================================================

void I2cDeviceManager::discoverDevices() {
  INFO_I2CF("Starting device discovery");
  
  // Discovery implementation will scan registered device addresses
  // For now, devices are pre-registered from database in initI2cManager()
  // Future: Add runtime scanning capability
  
  INFO_I2CF("Discovery complete - %d devices registered", deviceCount);
}

// ============================================================================
// Metrics Reset
// ============================================================================


// ============================================================================
// I2cDevice Implementation (merged from System_I2C_Device.cpp)
// ============================================================================

// Maps a TwoWire::endTransmission() status to an error class.
//
// The status set is core-specific, so this table is written against the
// arduino-esp32 build we actually compile with (IDF >= 5.4, i2c_master
// driver). Wire.cpp collapses esp_err_t into exactly four values:
//   ESP_OK                        -> 0
//   ESP_FAIL / ESP_ERR_NOT_FOUND  -> 2   (no ACK: device absent or silent)
//   ESP_ERR_TIMEOUT               -> 5   (bus timeout)
//   anything else                 -> 4   (driver-level failure)
//
// The previous table assumed generic Arduino AVR semantics (3 = NACK on data,
// 4 = buffer overflow) and additionally tried to match raw esp_err_t values
// 0x103/0x107 through a uint8_t parameter, which can never hold them — the
// compiler flagged both as unreachable. The practical consequence was that 5,
// the only timeout this core emits, fell through to `default` and a plain
// timeout was escalated to BUS_ERROR, which forces an immediate bus recovery.
I2cErrorType classifyI2cError(uint8_t wireStatus) {
  switch (wireStatus) {
    case 0:
      return I2cErrorType::NONE;
    case 1:
      // "Data too long for buffer" in the Arduino contract. This core never
      // returns it, but the value is kept mapped for any caller handing us a
      // status from a stock Arduino Wire implementation.
      return I2cErrorType::BUFFER_OVERFLOW;
    case 2:
      return I2cErrorType::NACK;
    case 5:
      return I2cErrorType::TIMEOUT;
    case 4:
    default:
      // Driver-level failure (bus in a bad state, slave mode, null buffer) —
      // not a simple device NACK, so treat it as a bus-level problem.
      return I2cErrorType::BUS_ERROR;
  }
}

I2cDevice::I2cDevice()
  : address(0), bus(0), name(nullptr), typeId(I2C_DEVICE_COUNT), instance(0) {
  memset(&health, 0, sizeof(health));
}

void I2cDevice::init(uint8_t addr, const char* deviceName, uint8_t busIdx) {
  address = addr;
  bus = (busIdx < I2cDeviceManager::NUM_BUSES) ? busIdx : 0;
  name = deviceName;
  typeId = I2C_DEVICE_COUNT;  // set by the driver that registered it, if any
  instance = 0;
  
  // Initialize health
  health.consecutiveErrors = 0;
  health.totalErrors = 0;
  health.degraded = false;
  health.reportedLost = false;
  health.lastErrorTime = 0;
  health.lastSuccessTime = 0;
  health.registrationTime = millis();
  health.nackCount = 0;
  health.timeoutCount = 0;
  health.busErrorCount = 0;
  health.lastErrorType = I2cErrorType::NONE;
}

// User-facing edges of device health. `degraded` cannot be the edge: it is set
// again by every failed retry (a degraded device is retried every 30 s) and
// attemptRecovery/i2crecover clear it without a success. So the announcement
// keeps its own latch: one sensor_unresponsive per outage, and only for a
// device that has answered since boot, because every compiled-in sensor is
// pre-registered whether or not it is plugged in.
static void postDeviceHealthEvent(uint8_t kind, const I2cDevice& dev, const char* cause) {
  char subject[24];
  if (dev.instance >= 2 &&
      i2cSlot(static_cast<I2cDeviceType>(dev.typeId), dev.instance) != kI2cNoSlot) {
    // A second instance of a type is named by its number ("Encoder 2");
    // instance 1 keeps the name its driver registered.
    i2cInstanceName(static_cast<I2cDeviceType>(dev.typeId), dev.instance, subject, sizeof(subject));
  } else if (dev.name && dev.name[0] && strcmp(dev.name, "Auto") != 0) {
    snprintf(subject, sizeof(subject), "%s", dev.name);
  } else {
    snprintf(subject, sizeof(subject), "I2C 0x%02X", dev.address);
  }
  char detail[24];
  if (cause) {
    snprintf(detail, sizeof(detail), "0x%02X bus %u %s", dev.address, (unsigned)dev.bus, cause);
  } else {
    snprintf(detail, sizeof(detail), "0x%02X bus %u", dev.address, (unsigned)dev.bus);
  }
  systemEventPost(kind, subject, detail);
}

static void announceUnresponsive(I2cDevice& dev, const char* cause) {
  if (dev.health.reportedLost || dev.health.lastSuccessTime == 0) return;
  dev.health.reportedLost = true;
  postDeviceHealthEvent(SYSEVT_SENSOR_UNRESPONSIVE, dev, cause);
}

void I2cDevice::recordSuccess() {
  health.consecutiveErrors = 0;
  health.lastSuccessTime = millis();

  if (health.degraded) {
    health.degraded = false;
    INFO_I2CF("Device 0x%02X (%s) recovered", address, name);
    logI2cRecovery(address, name, health.totalErrors);
  }
  if (health.reportedLost) {
    health.reportedLost = false;
    postDeviceHealthEvent(SYSEVT_SENSOR_RECOVERED, *this, nullptr);
  }
}

void I2cDevice::recordError(I2cErrorType errorType, uint8_t espError) {
  health.consecutiveErrors++;
  health.totalErrors++;
  health.lastErrorTime = millis();
  health.lastErrorType = errorType;
  
  // Type-specific error tracking and recovery
  switch (errorType) {
    case I2cErrorType::NACK:
      health.nackCount++;
      WARN_I2CF("Device 0x%02X (%s) NACK (count=%d, consecutive=%d)",
                address, name, health.nackCount, health.consecutiveErrors);
      
      if (health.consecutiveErrors >= 3) {
        health.degraded = true;
        ERROR_I2CF("Device 0x%02X (%s) marked DEGRADED after %d NACKs",
                   address, name, health.nackCount);
        logI2cError(address, name, health.consecutiveErrors, health.totalErrors, true);
        announceUnresponsive(*this, "nack");

        // Check if bus recovery is needed (decentralized check).
        // Note: checkBusRecoveryNeeded currently evaluates the WHOLE device
        // table; with dual-bus it may decide to recover, defaulting to
        // bus 0. If only this device's bus is sick, the BUS_ERROR branch
        // below routes recovery to the right bus directly.
        I2cDeviceManager::getInstance()->checkBusRecoveryNeeded();
      }
      break;
      
    case I2cErrorType::TIMEOUT:
      health.timeoutCount++;
      WARN_I2CF("Device 0x%02X (%s) TIMEOUT (count=%d, consecutive=%d)",
                address, name, health.timeoutCount, health.consecutiveErrors);
      
      if (health.consecutiveErrors >= 3) {
        health.degraded = true;
        ERROR_I2CF("Device 0x%02X (%s) marked DEGRADED after %d timeouts",
                   address, name, health.timeoutCount);
        logI2cError(address, name, health.consecutiveErrors, health.totalErrors, true);
        announceUnresponsive(*this, "timeout");

        // Check if bus recovery is needed (decentralized check).
        // Note: checkBusRecoveryNeeded currently evaluates the WHOLE device
        // table; with dual-bus it may decide to recover, defaulting to
        // bus 0. If only this device's bus is sick, the BUS_ERROR branch
        // below routes recovery to the right bus directly.
        I2cDeviceManager::getInstance()->checkBusRecoveryNeeded();
      }
      break;
      
    case I2cErrorType::BUS_ERROR:
      health.busErrorCount++;
      ERROR_I2CF("Device 0x%02X (%s) bus=%u BUS_ERROR (count=%d, espErr=0x%02X)",
                 address, name, bus, health.busErrorCount, espError);

      logI2cError(address, name, health.consecutiveErrors, health.totalErrors, false);

      // Trigger immediate bus recovery on THIS device's bus (was hardcoded
      // to bus 0 before dual-bus). A bus 1 device with a BUS_ERROR now
      // recovers bus 1 only; bus 0 devices keep running uninterrupted.
      //
      // Cooldown: this branch escalates on a single event with no consecutive
      // -failure threshold, so a persistently broken bus would otherwise
      // recover on every poll. Suppressed attempts are logged rather than
      // dropped silently, so the pattern is still visible in the log.
      {
        I2cDeviceManager* mgr = I2cDeviceManager::getInstance();
        if (mgr->busRecoveryThrottled(bus)) {
          WARN_I2CF("Device 0x%02X (%s) BUS_ERROR on bus %u - recovery suppressed (cooldown)",
                    address, name, bus);
        } else {
          mgr->performBusRecovery(bus);
        }
      }
      break;
      
    case I2cErrorType::BUFFER_OVERFLOW:
      ERROR_I2CF("Device 0x%02X (%s) BUFFER_OVERFLOW (espErr=0x%02X)",
                 address, name, espError);
      logI2cError(address, name, 0, health.totalErrors, false);
      break;
      
    case I2cErrorType::NONE:
      break;
  }
}

bool I2cDevice::isDegraded() const {
  if (!health.degraded) return false;
  
  // Auto-recovery after timeout
  const uint32_t RECOVERY_TIMEOUT_MS = 30000;
  if (millis() - health.lastErrorTime > RECOVERY_TIMEOUT_MS) {
    return false;  // Allow retry
  }
  
  return true;
}

void I2cDevice::attemptRecovery() {
  if (!health.degraded) return;
  
  INFO_I2CF("Device 0x%02X (%s) attempting recovery", address, name);
  health.degraded = false;
  health.consecutiveErrors = 0;
}

void I2cDevice::resetGracePeriod() {
  health.registrationTime = millis();
  health.consecutiveErrors = 0;
  health.degraded = false;
  INFO_I2CF("Device 0x%02X (%s) grace period reset", address, name);
}
