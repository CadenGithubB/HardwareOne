#include "BLE_Server.h"
#include "OLED_Touch.h"
/**
 * System Setup Wizard Implementation
 * 
 * Core logic for setup wizard - display agnostic
 */

#include "System_SetupWizard.h"
#include "System_Clock.h"        // Clock::setTimeZone: the zone step's write
#include "System_DeviceName.h"   // the device-name rule, the suggestion from a label
#include "System_SelfDevice.h"   // SelfDevice::deviceName: the name in use (or the fallback)
#include "BLE_LinkStatusCore.h"  // Bluetooth mode labels
#include "System_Utils.h"  // waitForSerialInputBlocking
#include "System_MemUtil.h"
#include <esp_attr.h>
#include <cerrno>
#include <cstdlib>
#include <strings.h>
#include "System_FeatureRegistry.h"
#include "System_Settings.h"
#include "System_ESPNow.h"   // espnowMetadataFieldOk: the label, room and zone rule
#include "System_BuildConfig.h"
#include "System_Debug.h"
#include "System_NTP.h"
#include "network/wifi/System_WiFiNetworks.h"
#if ENABLE_HTTPS
#include "System_WiFi.h"
#endif

#include "System_Net.h"
#include "System_WiFi.h"

#if ENABLE_OLED_DISPLAY
#include "OLED_SetupWizard.h"
#include "HAL_Display.h"
#include "HAL_Input.h"
#include "OLED_Display.h"
// OLED page handlers for ESP-NOW and MQTT (defined in OLED_SetupWizard.cpp)
void handleOledEspNowPage(SetupWizardResult& result, bool& running);
void handleOledMqttPage(SetupWizardResult& result, bool& running);
#endif

// ============================================================================
// Setup Archetypes (deployment presets) — see System_SetupWizard.h
// ============================================================================
static const char* const kSeedHandheld[] = { "wifi", "http", "i2c", "oled", "input", "automation", nullptr };
static const char* const kSeedHeadless[] = { "wifi", "http", "espnow", "bluetooth", nullptr };
static const char* const kSeedGlasses[]  = { "wifi", "http", "i2c", "bluetooth", "automation", nullptr };
static const char* const kSeedMesh[]     = { "wifi", "espnow", "i2c", "automation", nullptr };

// requiredFeatures: ALL must be compiled, else the archetype is hidden.
static const char* const kReqHandheld[] = { "oled", "input", nullptr };  // local display + non-serial input
static const char* const kReqGlasses[]  = { "bluetooth", nullptr };
static const char* const kReqMesh[]     = { "espnow", nullptr };

const SetupArchetype setupArchetypes[] = {
  { "handheld", "Standard Handheld",
    "Board + OLED + gamepad + sensors. Local menu and web UI - the full handheld.",
    kSeedHandheld, kReqHandheld },
  { "headless", "Headless Node",
    "No local screen or sensor bus. Managed over WiFi/web, Bluetooth, and ESP-NOW.",
    kSeedHeadless, nullptr },
  { "glasses", "G2 Companion",
    "Drives Even G2 smart glasses over Bluetooth, plus WiFi + web UI.",
    kSeedGlasses, kReqGlasses },
  { "mesh", "Meshed Node",
    "Pairs with your other Hardware One devices over an ESP-NOW mesh.",
    kSeedMesh, kReqMesh },
};
const size_t setupArchetypesCount = sizeof(setupArchetypes) / sizeof(setupArchetypes[0]);

bool setupArchetypeAvailable(const SetupArchetype* a) {
  if (!a) return false;
  if (!a->requiredFeatures) return true;  // general-purpose: always offered
  for (const char* const* p = a->requiredFeatures; *p; ++p) {
    const FeatureEntry* f = getFeatureById(*p);
    if (!f || !isFeatureCompiled(f)) return false;
  }
  return true;
}

// Enable an archetype's seed features (set each persisted flag). At first-boot
// setup these take effect on the post-setup boot (reboot-gated WiFi/OLED/I2C
// likewise). Detected sensors are NOT touched here — applyDetectedHardware()
// handles those. No-op for Advanced/Import. Returns the number of features enabled.
int applyArchetypeSeed(const SetupArchetype* a) {
  if (!a || !a->seedFeatures) return 0;
  int n = 0;
  for (const char* const* p = a->seedFeatures; *p; ++p) {
    const FeatureEntry* f = getFeatureById(*p);
    if (f && isFeatureCompiled(f) && f->enabledSetting) { *f->enabledSetting = true; n++; }
  }
  if (n && !requestSettingsPersist()) {
    WARN_STORAGEF("[Wizard] archetype seed not persisted now; the settings writer retries");
  }
  return n;
}

// ============================================================================
// Time Zone Data
// ============================================================================

// The zone list is the clock's one table of zone names
// (clockcore::kTimeZoneNames in System_ClockCore.h), which the settings list
// is built from as well. Each name carries its POSIX rule, daylight time
// included; only the rule is stored. A typed rule (the timezone command)
// shows as itself until the user steps to a name.
static const TimeZoneName* const kWizardTimezones = clockcore::kTimeZoneNames;
static const size_t kWizardTimezoneCount = clockcore::kTimeZoneNameCount;

// ============================================================================
// Log Level Data
// ============================================================================

static const char* sLogLevelNames[] = {
  "ERROR",   // Only errors
  "WARN",    // Errors + warnings
  "INFO",    // Normal operation
  "DEBUG"    // Verbose
};
static const size_t kLogLevelCount = 4;

// ============================================================================
// NTP Presets
// ============================================================================

static const char* const kNtpPresets[] = {
  "pool.ntp.org",
  "us.pool.ntp.org",
  "europe.pool.ntp.org",
  "time.google.com",
  "time.cloudflare.com"
};
static const size_t kNtpPresetCount = sizeof(kNtpPresets) / sizeof(kNtpPresets[0]);

// ============================================================================
// LED Startup Effects
// ============================================================================

static const char* const kLedEffects[] = {
  "none",
  "rainbow",
  "pulse",
  "fade",
  "blink",
  "strobe"
};
static const size_t kLedEffectCount = sizeof(kLedEffects) / sizeof(kLedEffects[0]);

// ============================================================================
// Page Order (for dynamic navigation)
// ============================================================================

static const SetupWizardPage kPageOrder[] = {
  WIZARD_PAGE_CONNECTIONS,
  WIZARD_PAGE_WIFI,
  WIZARD_PAGE_WEBMODE,
  WIZARD_PAGE_BTMODE,
  WIZARD_PAGE_ESPNOW,
  WIZARD_PAGE_MQTT,
  WIZARD_PAGE_DISPLAY,
  WIZARD_PAGE_SENSORS,
  WIZARD_PAGE_SYSTEM,
};
static const size_t kPageOrderCount = sizeof(kPageOrder) / sizeof(kPageOrder[0]);

// ============================================================================
// Wizard State
// ============================================================================

static SetupWizardPage sCurrentPage = WIZARD_PAGE_CONNECTIONS;
static int sCurrentSelection = 0;
static int sScrollOffset = 0;
// The entry the time zone row shows. initSetupWizard sets it from the stored
// rule; -1 for a rule no name has (stepping then starts at the first name).
static int sTimezoneSelection = -1;
static int sLogLevelSelection = 3;  // DEBUG default (all logging enabled)
static int sNtpSelection = 0;       // pool.ntp.org default
static int sLedEffectSelection = 1; // rainbow default
static char sWizardDeviceName[devicename::kFieldLen] = "";  // a device name (31 bytes) + NUL

// Ordinary page rows share one model. This storage is dormant after setup.
// Capacity failures invalidate the draft and are reported; no feature is silently
// omitted if the registry grows beyond a page's capacity.
static constexpr size_t kWizardGroupCount = 4;
static constexpr size_t kWizardRowsPerGroup = 24;
EXT_RAM_BSS_ATTR static WizardMenuItem wizardRows[kWizardGroupCount][kWizardRowsPerGroup];
static size_t sWizardRowCounts[kWizardGroupCount] = {};

static int wizardGroupIndex(SetupWizardPage page) {
  switch (page) {
    case WIZARD_PAGE_CONNECTIONS: return 0;
    case WIZARD_PAGE_DISPLAY: return 1;
    case WIZARD_PAGE_SENSORS: return 2;
    case WIZARD_PAGE_SYSTEM: return 3;
    default: return -1;
  }
}

// One draft for the active wizard, shared by serial and local display controls.
// Feature metadata remains in its registry; only values and their initial state
// live here. The bound pointers in page rows point to these copies.
struct WizardBoolDraft {
  bool* live = nullptr;
  bool initial = false;
  bool value = false;
};
struct WizardDraft {
  SetupWizardResult initial;
  SetupWizardResult values;
  WizardBoolDraft booleans[56]; // compiled registry flags plus separate startup choices
  size_t boolCount = 0;
  bool active = false;
  bool valid = true;
  char deviceNameBaseline[sizeof(sWizardDeviceName)] = {}; // last accepted text-buffer value
};
static WizardDraft sWizardDraft;

struct WizardStringBinding {
  String* live;
  String SetupWizardResult::*field;
};
static const WizardStringBinding kWizardStringBindings[] = {
  { &gSettings.espnowDeviceName, &SetupWizardResult::deviceName },
  { &gSettings.espnowFriendlyName, &SetupWizardResult::espnowFriendlyName },
  { &gSettings.espnowRoom, &SetupWizardResult::espnowRoom },
  { &gSettings.espnowZone, &SetupWizardResult::espnowZone },
  { &gSettings.mqttHost, &SetupWizardResult::mqttHost },
  { &gSettings.mqttUser, &SetupWizardResult::mqttUser },
  { &gSettings.mqttPassword, &SetupWizardResult::mqttPassword },
  { &gSettings.ntpServer, &SetupWizardResult::ntpServer },
  { &gSettings.timeZone, &SetupWizardResult::timeZone },
#if ENABLE_NEOPIXEL
  { &gSettings.ledStartupEffect, &SetupWizardResult::ledStartupEffect },
#endif
};

static bool copyWizardString(String& target, const String& value) {
  if (!target.reserve(value.length())) {
    sWizardDraft.valid = false;
    return false;
  }
  target = value;
  if (target != value) sWizardDraft.valid = false;
  return sWizardDraft.valid;
}

static bool copyWizardString(String& target, const char* value) {
  const size_t length = strlen(value);
  if (!target.reserve(length)) {
    sWizardDraft.valid = false;
    return false;
  }
  target = value;
  if (target.length() != length || strcmp(target.c_str(), value) != 0) sWizardDraft.valid = false;
  return sWizardDraft.valid;
}

static bool* wizardBoolDraft(bool* live) {
  if (!live || !sWizardDraft.active) return nullptr;
  for (size_t i = 0; i < sWizardDraft.boolCount; ++i) {
    if (sWizardDraft.booleans[i].live == live) return &sWizardDraft.booleans[i].value;
  }
  if (sWizardDraft.boolCount == sizeof(sWizardDraft.booleans) / sizeof(sWizardDraft.booleans[0])) {
    broadcastOutput("[Setup] Too many setting choices; setup cannot be saved.");
    sWizardDraft.valid = false;
    return nullptr;
  }
  auto& choice = sWizardDraft.booleans[sWizardDraft.boolCount++];
  choice = {live, *live, *live};
  return &choice.value;
}

const SetupWizardResult& getWizardDraftValues() { return sWizardDraft.values; }

void discardSetupWizard() {
  sWizardDraft.active = false;
  // Release page credentials and choices, including after timeout/session loss.
  sWizardDraft.values = SetupWizardResult{};
  sWizardDraft.initial = SetupWizardResult{};
  sWizardDraft.boolCount = 0;
  sWizardDraft.valid = true;
  sWizardDeviceName[0] = '\0';
}

static void initWizardDraft() {
  discardSetupWizard();
  sWizardDraft.active = true;
  auto& values = sWizardDraft.values;
  values.logLevel = gSettings.logLevel;
  values.httpsEnabled = gSettings.httpsEnabled;
  values.bleMode = gSettings.bleMode;
  values.espnowStationary = gSettings.espnowStationary;
  values.mqttPort = gSettings.mqttPort;
  sWizardDraft.initial = values;
  for (const auto& binding : kWizardStringBindings) {
    copyWizardString(values.*binding.field, *binding.live);
    copyWizardString(sWizardDraft.initial.*binding.field, *binding.live);
  }
  for (size_t i = 0; i < getFeatureCount(); ++i) {
    const FeatureEntry* feature = getFeatureByIndex(i);
    if (feature && isFeatureCompiled(feature)) wizardBoolDraft(feature->enabledSetting);
  }
#if ENABLE_ESPNOW
  wizardBoolDraft(&gSettings.espnowmesh);
#endif
}

bool wizardFeatureEnabled(const char* featureId) {
  const FeatureEntry* feature = getFeatureById(featureId);
  if (!feature || !isFeatureCompiled(feature)) return false;
  if (!feature->enabledSetting) return true;
  if (!sWizardDraft.active) return isFeatureEnabled(feature);
  const bool* value = wizardBoolDraft(feature->enabledSetting);
  return value && *value;
}

void wizardSetFeatureEnabled(const char* featureId, bool enabled) {
  const FeatureEntry* feature = getFeatureById(featureId);
  if (!feature || !isFeatureCompiled(feature)) return;
  bool* value = wizardBoolDraft(feature->enabledSetting);
  if (value) *value = enabled;
}

void wizardSkipMqttPage() {
  if (getWizardDraftValues().mqttHost.length() == 0) wizardSetFeatureEnabled("mqtt", false);
}

bool wizardParseMqttPort(const String& input, int& port) {
  String value = input;
  if (value.length() != input.length()) return false;
  value.trim();
  if (value.isEmpty()) { port = 0; return true; }
  char* end = nullptr;
  errno = 0;
  const long parsed = strtol(value.c_str(), &end, 10);
  if (end != value.c_str() + value.length() || errno == ERANGE || parsed < 1 || parsed > 65535) return false;
  port = (int)parsed;
  return true;
}

// ============================================================================
// State Accessors
// ============================================================================

SetupWizardPage getWizardCurrentPage() { return sCurrentPage; }
int getWizardCurrentSelection() { return sCurrentSelection; }
int getWizardScrollOffset() { return sScrollOffset; }

void setWizardCurrentPage(SetupWizardPage page) { sCurrentPage = page; }
void setWizardCurrentSelection(int sel) { sCurrentSelection = sel; }
void setWizardScrollOffset(int offset) { sScrollOffset = offset; }

const char* getWizardPageTitle(SetupWizardPage page) {
  switch (page) {
    case WIZARD_PAGE_CONNECTIONS: return "Connections";
    case WIZARD_PAGE_WIFI: return "WiFi Setup";
    case WIZARD_PAGE_WEBMODE: return "Web Mode";
    case WIZARD_PAGE_BTMODE: return "Bluetooth Mode";
    case WIZARD_PAGE_ESPNOW: return "ESP-NOW Identity";
    case WIZARD_PAGE_MQTT: return "MQTT Broker";
    case WIZARD_PAGE_DISPLAY: return "Display & Controls";
    case WIZARD_PAGE_SENSORS: return "Sensors";
    case WIZARD_PAGE_SYSTEM: return "System";
    default: return "Setup";
  }
}

bool wizardIsGroupPage(SetupWizardPage page) { return wizardGroupIndex(page) >= 0; }

size_t getWizardMenuItemCount(SetupWizardPage page) {
  const int group = wizardGroupIndex(page);
  return group >= 0 ? sWizardRowCounts[group] : 0;
}

const WizardMenuItem* getWizardMenuItem(SetupWizardPage page, int index) {
  const int group = wizardGroupIndex(page);
  if (group < 0 || index < 0 || index >= (int)sWizardRowCounts[group]) return nullptr;
  return &wizardRows[group][index];
}

bool wizardFormatMenuItem(SetupWizardPage page, int index,
                          char* label, size_t labelCap,
                          char* value, size_t valueCap) {
  if (!label || !labelCap || !value || !valueCap) return false;
  label[0] = value[0] = '\0';
  const WizardMenuItem* item = getWizardMenuItem(page, index);
  if (!item) return false;
  snprintf(label, labelCap, "%s", item->label);
  const auto& draft = getWizardDraftValues();
  switch (item->type) {
    case WIZARD_ITEM_TOGGLE:
      snprintf(value, valueCap, "%s", item->setting && *item->setting ? "On" : "Off");
      break;
    case WIZARD_ITEM_STARTUP:
      snprintf(value, valueCap, "%s", item->setting && *item->setting ? "Boot on" : "Boot off");
      break;
    case WIZARD_ITEM_TIMEZONE:
      // A typed rule is displayed as-is until the user steps to a name.
      if (sTimezoneSelection >= 0 && sTimezoneSelection < (int)kWizardTimezoneCount &&
          draft.timeZone == kWizardTimezones[sTimezoneSelection].rule) {
        snprintf(value, valueCap, "%s", kWizardTimezones[sTimezoneSelection].name);
      } else {
        snprintf(value, valueCap, "%s", draft.timeZone.c_str());
      }
      break;
    case WIZARD_ITEM_LOGLEVEL:
      if (draft.logLevel >= 0 && draft.logLevel < (int)kLogLevelCount)
        snprintf(value, valueCap, "%s", sLogLevelNames[draft.logLevel]);
      else snprintf(value, valueCap, "%d", draft.logLevel);
      break;
    case WIZARD_ITEM_NTP:
      snprintf(value, valueCap, "%s", draft.ntpServer.c_str());
      break;
    case WIZARD_ITEM_LED_EFFECT:
      snprintf(value, valueCap, "%s", draft.ledStartupEffect.c_str());
      break;
    case WIZARD_ITEM_DEVICE_NAME:
      // The fallback the wizard starts from reads "HardwareOne-B2C3 (default)".
      devicename::displayText(sWizardDeviceName, !wizardDeviceNameIsDefault(), value, valueCap);
      break;
  }
  return true;
}

size_t getTimezoneCount() { return kWizardTimezoneCount; }
const TimeZoneName* getTimezones() { return kWizardTimezones; }
int getWizardTimezoneSelection() { return sTimezoneSelection; }
void setWizardTimezoneSelection(int sel) {
  if (sel < 0 || sel >= (int)kWizardTimezoneCount || !sWizardDraft.active) return;
  sTimezoneSelection = sel;
  copyWizardString(sWizardDraft.values.timeZone, kWizardTimezones[sel].rule);
}
int getWizardLogLevelSelection() { return sLogLevelSelection; }
void setWizardLogLevelSelection(int sel) {
  if (sel < 0 || sel >= (int)kLogLevelCount || !sWizardDraft.active) return;
  sLogLevelSelection = sel;
  sWizardDraft.values.logLevel = sel;
}
const char** getLogLevelNames() { return (const char**)sLogLevelNames; }
size_t getLogLevelCount() { return kLogLevelCount; }

int getWizardNtpSelection() { return sNtpSelection; }
void setWizardNtpSelection(int sel) {
  if (sel < 0 || sel >= (int)kNtpPresetCount || !sWizardDraft.active) return;
  sNtpSelection = sel;
  copyWizardString(sWizardDraft.values.ntpServer, kNtpPresets[sel]);
}
int getWizardLedEffectSelection() { return sLedEffectSelection; }
void setWizardLedEffectSelection(int sel) {
  if (sel < 0 || sel >= (int)kLedEffectCount || !sWizardDraft.active) return;
  sLedEffectSelection = sel;
  copyWizardString(sWizardDraft.values.ledStartupEffect, kLedEffects[sel]);
}
const char* const* getNtpPresets() { return kNtpPresets; }
size_t getNtpPresetCount() { return kNtpPresetCount; }
const char* const* getLedEffects() { return kLedEffects; }
size_t getLedEffectCount() { return kLedEffectCount; }

const char* getWizardDeviceName() { return sWizardDeviceName; }
char* getWizardDeviceNameBuf() { return sWizardDeviceName; }

bool wizardDeviceNameIsDefault() {
  // No valid name in the draft (none stored, none chosen on an earlier page)
  // and the buffer still the fallback it was started with.
  return sWizardDeviceName[0] && !devicename::valid(sWizardDraft.values.deviceName.c_str()) &&
         strcmp(sWizardDeviceName, sWizardDraft.deviceNameBaseline) == 0;
}

// ============================================================================
// Heap Bar Helper
// ============================================================================
 
 static uint32_t sWizardBaselineKb = 0;
 static bool sWizardBaselineCalibrated = false;
 
 static uint32_t getWizardInfrastructureCostKb() {
   uint32_t infraKb = 0;
 #if ENABLE_OLED_DISPLAY
   const FeatureEntry* i2cFeature = getFeatureById("i2c");
   if (i2cFeature && isFeatureCompiled(i2cFeature)) infraKb += i2cFeature->heapCostKb;
 
   const FeatureEntry* oledFeature = getFeatureById("oled");
   if (oledFeature && isFeatureCompiled(oledFeature)) infraKb += oledFeature->heapCostKb;
 
   const FeatureEntry* inputFeature = getFeatureById("input");
   if (inputFeature && isFeatureCompiled(inputFeature)) infraKb += inputFeature->heapCostKb;
 #endif
   return infraKb;
 }
 
 static void calibrateWizardBaseline() {
   // Internal 8-bit only (see hw1InternalFreeBytes, System_MemUtil.h) — the
   // old ESP.* calls overstated total by ~59 KB and free by ~26 KB, which
   // skewed every wizard heap bar.
   uint32_t totalHeapKb = (uint32_t)(hw1InternalTotalBytes() / 1024);
   if (totalHeapKb == 0) totalHeapKb = 1;
 
   const size_t wizTotal = hw1InternalTotalBytes();
   const size_t wizFree  = hw1InternalFreeBytes();
   uint32_t usedNowKb = (uint32_t)((wizTotal > wizFree ? wizTotal - wizFree : 0) / 1024);
   uint32_t infraKb = getWizardInfrastructureCostKb();
 
   sWizardBaselineKb = (usedNowKb > infraKb) ? (usedNowKb - infraKb) : 0;
   if (sWizardBaselineKb > totalHeapKb) sWizardBaselineKb = totalHeapKb;
   sWizardBaselineCalibrated = true;
 }

uint32_t wizardEnabledModeExtraHeapKb();  // defined with the mode-menu table below

void getHeapBarData(uint32_t* enabledKb, uint32_t* maxKb, int* percentage) {
  uint32_t totalHeapKb = (uint32_t)(hw1InternalTotalBytes() / 1024);
  if (totalHeapKb == 0) totalHeapKb = 1;

   if (!sWizardBaselineCalibrated) {
     calibrateWizardBaseline();
   }

  // Feature-granular base + the selected sub-mode's extra (HTTPS/G2) so the bar
  // reflects mode choices, not just which features are on.
  uint32_t enabledCostKb = wizardEnabledModeExtraHeapKb();
  for (size_t i = 0; i < getFeatureCount(); ++i) {
    const FeatureEntry* feature = getFeatureByIndex(i);
    if (feature && wizardFeatureEnabled(feature->id)) enabledCostKb += feature->heapCostKb;
  }
  uint32_t estimatedUsedKb = sWizardBaselineKb + enabledCostKb;
  if (estimatedUsedKb > totalHeapKb) estimatedUsedKb = totalHeapKb;

  *enabledKb = estimatedUsedKb;
  *maxKb = totalHeapKb;
  *percentage = (estimatedUsedKb * 100) / totalHeapKb;
}

// ============================================================================
// Initialize Wizard
// ============================================================================

// The registry owns availability and settings. These two small mappings own
// wizard presentation only; display/input do not inherit the registry's sensor
// category, and AutoStart-backed rows must say that they affect boot behavior.
static SetupWizardPage wizardFeaturePage(const FeatureEntry& feature) {
  if (feature.category == FEATURE_CAT_NETWORK) return WIZARD_PAGE_CONNECTIONS;
  if (feature.category == FEATURE_CAT_DISPLAY || strcmp(feature.id, "i2c") == 0 ||
      strcmp(feature.id, "input") == 0) return WIZARD_PAGE_DISPLAY;
  if (feature.category == FEATURE_CAT_SENSOR) return WIZARD_PAGE_SENSORS;
  return WIZARD_PAGE_SYSTEM;
}

// A feature row's switch is its start-at-boot setting. The I2C bus is the one
// row whose switch says whether the hardware is used at all.
static WizardMenuItemType wizardFeatureItemType(const FeatureEntry& feature) {
  if (strcmp(feature.id, "i2c") == 0) return WIZARD_ITEM_TOGGLE;
  return WIZARD_ITEM_STARTUP;
}

static bool wizardInsertItem(SetupWizardPage page, size_t index, const WizardMenuItem& item) {
  const int group = wizardGroupIndex(page);
  if (group < 0) return false;
  size_t& count = sWizardRowCounts[group];
  if (count == kWizardRowsPerGroup) {
    broadcastOutput("[Setup] Too many menu items; setup cannot be saved.");
    sWizardDraft.valid = false;
    return false;
  }
  if (index > count) index = count;
  for (size_t i = count; i > index; --i) wizardRows[group][i] = wizardRows[group][i - 1];
  wizardRows[group][index] = item;
  ++count;
  return true;
}

static void wizardInsertAfter(SetupWizardPage page, const char* parentId, const WizardMenuItem& item) {
  for (size_t i = 0; i < getWizardMenuItemCount(page); ++i) {
    if (strcmp(getWizardMenuItem(page, (int)i)->id, parentId) == 0) {
      wizardInsertItem(page, i + 1, item);
      return;
    }
  }
}

void initSetupWizard() {
  initWizardDraft();
  memset(sWizardRowCounts, 0, sizeof(sWizardRowCounts));

  const auto& draft = getWizardDraftValues();
  // The device name the wizard starts from: the stored one when it passes the
  // rule, else the name in use (the fallback HardwareOne-B2C3, which is
  // stored only when it is chosen or when the ESP-NOW page needs a name).
  const String inUse = SelfDevice::deviceName();
  const char* curName = devicename::valid(draft.deviceName.c_str()) ? draft.deviceName.c_str() : inUse.c_str();
  strlcpy(sWizardDeviceName, curName, sizeof(sWizardDeviceName));
  memcpy(sWizardDraft.deviceNameBaseline, sWizardDeviceName, sizeof(sWizardDeviceName));

  sWizardBaselineKb = 0;
  sWizardBaselineCalibrated = false;
  calibrateWizardBaseline();

  // Registry rows are alphabetical within each group. Companion choices are
  // then inserted beside their parent so related controls remain together.
  for (size_t i = 0; i < getFeatureCount(); ++i) {
    const FeatureEntry* feature = getFeatureByIndex(i);
    if (!feature || !isFeatureCompiled(feature) || !feature->enabledSetting) continue;
    const SetupWizardPage page = wizardFeaturePage(*feature);
    const char* label = strcmp(feature->id, "http") == 0 ? "Web Interface" : feature->name;
    const WizardMenuItem item = {feature->id, label, wizardFeatureItemType(*feature),
                                 wizardBoolDraft(feature->enabledSetting), feature->heapCostKb};
    size_t index = 0;
    while (index < getWizardMenuItemCount(page) &&
           strcasecmp(getWizardMenuItem(page, (int)index)->label, label) <= 0) ++index;
    wizardInsertItem(page, index, item);
  }
#if ENABLE_ESPNOW
  wizardInsertAfter(WIZARD_PAGE_CONNECTIONS, "espnow",
                    {"espnow_mesh", "ESP-NOW mesh", WIZARD_ITEM_TOGGLE, wizardBoolDraft(&gSettings.espnowmesh), 0});
#endif
#if ENABLE_NEOPIXEL
  wizardInsertAfter(WIZARD_PAGE_DISPLAY, "led",
                    {"led_effect", "LED effect", WIZARD_ITEM_LED_EFFECT, nullptr, 0});
#endif
  wizardInsertItem(WIZARD_PAGE_SYSTEM, getWizardMenuItemCount(WIZARD_PAGE_SYSTEM),
                   {"device_name", "Device name", WIZARD_ITEM_DEVICE_NAME, nullptr, 0});
  wizardInsertItem(WIZARD_PAGE_SYSTEM, getWizardMenuItemCount(WIZARD_PAGE_SYSTEM),
                   {"timezone", "Timezone", WIZARD_ITEM_TIMEZONE, nullptr, 0});
#if ENABLE_WIFI
  const FeatureEntry* wifiFeature = getFeatureById("wifi");
  if (wifiFeature && isFeatureCompiled(wifiFeature)) {
    wizardInsertItem(WIZARD_PAGE_SYSTEM, getWizardMenuItemCount(WIZARD_PAGE_SYSTEM),
                     {"ntp", "NTP server", WIZARD_ITEM_NTP, nullptr, 0});
  }
#endif
  wizardInsertItem(WIZARD_PAGE_SYSTEM, getWizardMenuItemCount(WIZARD_PAGE_SYSTEM),
                   {"loglevel", "Log level", WIZARD_ITEM_LOGLEVEL, nullptr, 0});

  sCurrentPage = WIZARD_PAGE_SYSTEM;
  for (const SetupWizardPage page : kPageOrder) {
    if (wizardIsPageVisible(page)) { sCurrentPage = page; break; }
  }
  sCurrentSelection = 0;
  sScrollOffset = 0;
  sLogLevelSelection = (draft.logLevel >= 0 && draft.logLevel < (int)kLogLevelCount) ? draft.logLevel : 3;
  sNtpSelection = 0;
  sLedEffectSelection = 1;
  // Only the rule is stored, and names can share one (Paris and Berlin): the
  // row re-opens on the first name with the stored rule, or -1 for a typed rule.
  sTimezoneSelection = clockcore::timeZoneNameIndexForRule(draft.timeZone.c_str());
  for (size_t i = 0; i < kNtpPresetCount; ++i) {
    if (draft.ntpServer == kNtpPresets[i]) { sNtpSelection = i; break; }
  }
  for (size_t i = 0; i < kLedEffectCount; ++i) {
    if (draft.ledStartupEffect == kLedEffects[i]) { sLedEffectSelection = i; break; }
  }
}

// ============================================================================
// Page Visibility & Dynamic Navigation
// ============================================================================

bool wizardShouldShowEspNow() {
#if ENABLE_ESPNOW
  const FeatureEntry* f = getFeatureById("espnow");
  return f && wizardFeatureEnabled(f->id);
#else
  return false;
#endif
}

bool wizardShouldShowMqtt() {
#if ENABLE_MQTT
  const FeatureEntry* f = getFeatureById("mqtt");
  return f && wizardFeatureEnabled(f->id);
#else
  return false;
#endif
}

const char* wizardSetDeviceName(const char* typed) {
  const devicename::Fault fault = devicename::check(typed);
  if (fault != devicename::Fault::None) return devicename::faultText(fault);
  strlcpy(sWizardDeviceName, typed, sizeof(sWizardDeviceName));
  return nullptr;
}

void wizardSuggestDeviceName(const char* label, char (&out)[32]) {
  devicename::suggestFromLabel(label, out);
  if (out[0]) return;
  const String current = getWizardDraftValues().deviceName;
  if (devicename::valid(current.c_str())) {
    strlcpy(out, current.c_str(), sizeof(out));
  } else {
    strlcpy(out, SelfDevice::deviceName().c_str(), sizeof(out));
  }
}

bool wizardStageEspNowSettings(const SetupWizardResult& result) {
  if (!sWizardDraft.active) return false;
  auto& draft = sWizardDraft.values;
  // Every refusal comes before anything is staged, so a refused page leaves
  // the draft (and the name the System page set) as it was.
  if (result.deviceName.length() > 0 && !devicename::valid(result.deviceName.c_str())) return false;
  // ESP-NOW does not start without a name: one typed, or the offered one confirmed.
  if (result.deviceName.length() == 0 && !devicename::valid(draft.deviceName.c_str())) {
    broadcastOutput("ESP-NOW needs a device name: type one, or press Enter at the name prompt to take the one offered.");
    return false;
  }
#if ENABLE_ESPNOW
  // The label, room and zone follow the rule their commands apply
  // (espnowfriendlyname/espnowroom/espnowzone): a value it refuses is not
  // staged, and the page says why and asks for the fields again.
  const struct {
    EspNowMetaField field;
    const String& value;
  } meta[] = {{EspNowMetaField::FriendlyName, result.espnowFriendlyName},
              {EspNowMetaField::Room, result.espnowRoom},
              {EspNowMetaField::Zone, result.espnowZone}};
  for (const auto& m : meta) {
    char why[96];
    if (m.value.length() && !espnowMetadataFieldOk(m.field, m.value.c_str(), why, sizeof(why))) {
      broadcastOutput(why);
      return false;
    }
  }
#endif
  // The device name and the display label are separate: the name is the one
  // the page confirmed (it passed the rule there), never derived from the
  // label here. A page finished early keeps the name it had.
  if (result.deviceName.length() > 0) copyWizardString(draft.deviceName, result.deviceName);
  if (result.espnowFriendlyName.length()) copyWizardString(draft.espnowFriendlyName, result.espnowFriendlyName);
  if (result.espnowRoom.length()) copyWizardString(draft.espnowRoom, result.espnowRoom);
  if (result.espnowZone.length()) copyWizardString(draft.espnowZone, result.espnowZone);
  draft.espnowStationary = result.espnowStationary;
  strlcpy(sWizardDeviceName, draft.deviceName.c_str(), sizeof(sWizardDeviceName));
  memcpy(sWizardDraft.deviceNameBaseline, sWizardDeviceName, sizeof(sWizardDeviceName));
  return sWizardDraft.valid;
}

bool wizardStageMqttSettings(const SetupWizardResult& result) {
  if (!sWizardDraft.active || result.mqttPort < 0 || result.mqttPort > 65535) return false;
  auto& draft = sWizardDraft.values;
  if (result.mqttHost.length()) copyWizardString(draft.mqttHost, result.mqttHost);
  if (result.mqttPort > 0) draft.mqttPort = result.mqttPort;
  if (result.mqttUser.length()) copyWizardString(draft.mqttUser, result.mqttUser);
  if (result.mqttPassword.length()) copyWizardString(draft.mqttPassword, result.mqttPassword);
  return sWizardDraft.valid;
}

// ---- Shared "enable -> pick a mode" table (used by BOTH wizard engines) ----
// Web Interface -> HTTP/HTTPS (bound to httpsEnabled); Bluetooth -> App
// console/Glasses/Phone pipe (bound to bleMode). The blocking FTS wizard and the
// CLI-mode `featuresetup` command both read this same table so their behaviour
// is identical.
// Per-mode extraHeapKb: estimated RAM the mode adds over the feature's base.
// HTTPS +20KB (mbedTLS session buffers, ~20KB each per HEAP_OPTIMIZATION_FINDINGS);
// G2 +10KB (glasses protocol state + persistent heartbeat worker over a plain
// BLE server). Baseline modes (HTTP, App console) add 0.
#if ENABLE_HTTP_SERVER && ENABLE_HTTPS
static const WizardModeOption kWebModes[] = { {"HTTP", 0, 0}, {"HTTPS", 1, 20} };
#endif
#if ENABLE_BLUETOOTH && (ENABLE_G2_GLASSES || ENABLE_BLE_PHONE_PIPE)
// Each boot role is named in BLE_LinkStatusCore.h's words: "App console" (the
// server) and "Glasses" ("Glasses+pipe" in a pipe build, "Phone pipe" in a
// pipe build without the glasses) for the shared client
// stack that glasses, ring and phone open on. Shown only when a client device
// is compiled in (otherwise the server is the only role).
static const char* btModeLabel(int mode) {
  return hw1link::roleText(hw1link::roleOfMode(mode, ENABLE_BLE_PHONE_PIPE, ENABLE_G2_GLASSES));
}
static const WizardModeOption kBtModes[] = {
  {btModeLabel(BLE_MODE_SERVER), BLE_MODE_SERVER, 0},
  {btModeLabel(BLE_MODE_G2_CLIENT), BLE_MODE_G2_CLIENT, 10},
};
#endif

static const WizardModeMenu kModeMenus[] = {
#if ENABLE_HTTP_SERVER && ENABLE_HTTPS
  { "http",      "Web Mode",       kWebModes, 2, &sWizardDraft.values.httpsEnabled, nullptr },
#endif
#if ENABLE_BLUETOOTH && (ENABLE_G2_GLASSES || ENABLE_BLE_PHONE_PIPE)
  { "bluetooth", "Bluetooth Mode", kBtModes, sizeof(kBtModes)/sizeof(kBtModes[0]), nullptr, &sWizardDraft.values.bleMode },
#endif
};
static const size_t kModeMenuCount = sizeof(kModeMenus) / sizeof(kModeMenus[0]);

const WizardModeMenu* wizardModeMenuForFeature(const char* id) {
  if (!id) return nullptr;
  for (size_t i = 0; i < kModeMenuCount; i++) {
    if (strcmp(kModeMenus[i].featureId, id) == 0) return &kModeMenus[i];
  }
  return nullptr;
}

const WizardModeMenu* wizardModeMenuForPage(SetupWizardPage page) {
  if (page == WIZARD_PAGE_WEBMODE) return wizardModeMenuForFeature("http");
  if (page == WIZARD_PAGE_BTMODE)  return wizardModeMenuForFeature("bluetooth");
  return nullptr;
}

int wizardModeCurrentIndex(const WizardModeMenu* m) {
  if (!m) return 0;
  int cur = m->boolSetting ? (*m->boolSetting ? 1 : 0) : *m->intSetting;
  for (int i = 0; i < m->modeCount; i++) {
    if (m->modes[i].value == cur) return i;
  }
  return 0;
}

void wizardModeApply(const WizardModeMenu* m, int idx) {
  if (!m || idx < 0 || idx >= m->modeCount) return;
  int v = m->modes[idx].value;
  if (m->boolSetting)     *m->boolSetting = (v != 0);
  else if (m->intSetting) *m->intSetting  = v;
}

// Sum the extraHeapKb of the currently-selected mode for every enabled feature
// that has a mode menu (HTTPS over HTTP, G2 over BLE server). Feature-granular
// getEnabledFeaturesHeapEstimate() can't see this, so the wizard heap bar folds
// it in to reflect the mode choice. Returns 0 when no moded feature is enabled.
uint32_t wizardEnabledModeExtraHeapKb() {
  uint32_t extra = 0;
  for (size_t i = 0; i < kModeMenuCount; i++) {
    const WizardModeMenu* m = &kModeMenus[i];
    const FeatureEntry* f = getFeatureById(m->featureId);
    if (!f || !wizardFeatureEnabled(f->id)) continue;
    extra += m->modes[wizardModeCurrentIndex(m)].extraHeapKb;
  }
  return extra;
}

// The mode-picker pages are visible whenever their feature is enabled — on
// every build, OLED or headless. Both engines dispatch WEBMODE/BTMODE through
// the same OLED-if-connected-else-serial split as ESP-NOW/MQTT/WiFi (see
// runSetupWizard), so there's always a working handler regardless of whether
// a display is compiled in or physically present. Both engines navigate via
// wizardAdvanceFrom, which respects this — no engine-specific flag needed.
bool wizardShouldShowWebMode() {
#if ENABLE_HTTP_SERVER && ENABLE_HTTPS
  return wizardFeatureEnabled("http") && wizardModeMenuForFeature("http") != nullptr;
#else
  return false;
#endif
}

bool wizardShouldShowBtMode() {
#if ENABLE_BLUETOOTH && (ENABLE_G2_GLASSES || ENABLE_BLE_PHONE_PIPE)
  return wizardFeatureEnabled("bluetooth") && wizardModeMenuForFeature("bluetooth") != nullptr;
#else
  return false;
#endif
}

bool wizardIsPageVisible(SetupWizardPage page) {
  if (wizardIsGroupPage(page)) return getWizardMenuItemCount(page) > 0;
  switch (page) {
    case WIZARD_PAGE_WEBMODE:
      return wizardShouldShowWebMode();
    case WIZARD_PAGE_BTMODE:
      return wizardShouldShowBtMode();
    case WIZARD_PAGE_ESPNOW:
      return wizardShouldShowEspNow();
    case WIZARD_PAGE_MQTT:
      return wizardShouldShowMqtt();
    case WIZARD_PAGE_WIFI:
      return wizardShouldShowWifi();
    default:
      return false;
  }
}

SetupWizardPage wizardAdvanceFrom(SetupWizardPage current) {
  bool found = false;
  for (size_t i = 0; i < kPageOrderCount; i++) {
    if (kPageOrder[i] == current) { found = true; continue; }
    if (found && wizardIsPageVisible(kPageOrder[i])) return kPageOrder[i];
  }
  return WIZARD_PAGE_COUNT; // no next page — signals completion
}

SetupWizardPage wizardRetreatFrom(SetupWizardPage current) {
  // Walk backward through kPageOrder
  bool found = false;
  for (int i = (int)kPageOrderCount - 1; i >= 0; i--) {
    if (kPageOrder[i] == current) { found = true; continue; }
    if (found && wizardIsPageVisible(kPageOrder[i])) return kPageOrder[i];
  }
  return current; // already at first page
}

int getWizardTotalPages() {
  int count = 0;
  for (size_t i = 0; i < kPageOrderCount; i++) {
    if (wizardIsPageVisible(kPageOrder[i])) count++;
  }
  return count;
}

int getWizardPageNumber(SetupWizardPage page) {
  int num = 0;
  for (size_t i = 0; i < kPageOrderCount; i++) {
    if (wizardIsPageVisible(kPageOrder[i])) {
      num++;
      if (kPageOrder[i] == page) return num;
    }
  }
  return 1; // fallback
}

// ============================================================================
// Wizard Actions
// ============================================================================

bool wizardActivateCurrentItem() {
  if (!sWizardDraft.active) return false;
  const WizardMenuItem* item = getWizardMenuItem(sCurrentPage, sCurrentSelection);
  if (!item) return false;
  switch (item->type) {
    case WIZARD_ITEM_TOGGLE:
    case WIZARD_ITEM_STARTUP: {
      const FeatureEntry* feature = getFeatureById(item->id);
      if (feature && (feature->flags & FEATURE_FLAG_ESSENTIAL)) return false;
      if (!item->setting) return false;
      *item->setting = !*item->setting;
      return true;
    }
    case WIZARD_ITEM_TIMEZONE:
      setWizardTimezoneSelection((sTimezoneSelection + 1) % kWizardTimezoneCount);
      return true;
    case WIZARD_ITEM_LOGLEVEL:
      setWizardLogLevelSelection((sLogLevelSelection + 1) % kLogLevelCount);
      return true;
    case WIZARD_ITEM_NTP:
      setWizardNtpSelection((sNtpSelection + 1) % kNtpPresetCount);
      return true;
    case WIZARD_ITEM_LED_EFFECT:
      setWizardLedEffectSelection((sLedEffectSelection + 1) % kLedEffectCount);
      return true;
    case WIZARD_ITEM_DEVICE_NAME:
      return false; // Adapter opens text input using getWizardDeviceNameBuf().
  }
  return false;
}

bool wizardMoveUp() {
  if (sCurrentSelection > 0 && sCurrentSelection < (int)getWizardMenuItemCount(sCurrentPage)) {
    --sCurrentSelection;
    if (sCurrentSelection < sScrollOffset) sScrollOffset = sCurrentSelection;
    return true;
  }
  return false;
}

bool wizardMoveDown() {
  if (sCurrentSelection >= 0 && sCurrentSelection < (int)getWizardMenuItemCount(sCurrentPage) - 1) {
    ++sCurrentSelection;
    if (sCurrentSelection >= sScrollOffset + 4) sScrollOffset = sCurrentSelection - 3;
    return true;
  }
  return false;
}

bool wizardIsFirstPage() { return wizardRetreatFrom(sCurrentPage) == sCurrentPage; }

bool wizardShouldShowWifi() {
#if ENABLE_WIFI
  const FeatureEntry* wifiFeature = getFeatureById("wifi");
  return wifiFeature && wizardFeatureEnabled(wifiFeature->id);
#else
  return false;
#endif
}

static void wizardCollectDeviceName() {
  auto& draft = sWizardDraft.values;
  if (sWizardDeviceName[0] &&
      strcmp(sWizardDeviceName, sWizardDraft.deviceNameBaseline) != 0) {
    // Every input path checks the name (wizardSetDeviceName); a buffer edited
    // past it is not taken.
    if (!devicename::valid(sWizardDeviceName)) {
      memcpy(sWizardDeviceName, sWizardDraft.deviceNameBaseline, sizeof(sWizardDeviceName));
      return;
    }
    copyWizardString(draft.deviceName, sWizardDeviceName);
    memcpy(sWizardDraft.deviceNameBaseline, sWizardDeviceName, sizeof(sWizardDeviceName));
  }
}

static void wizardCollectSystemChoices(SetupWizardResult& result) {
  wizardCollectDeviceName();
  const auto& draft = sWizardDraft.values;
  copyWizardString(result.timeZone, draft.timeZone);
  // The name the user stepped to, when it is the one in the draft (Berlin
  // stays Berlin, not the first name with its rule); else the first name with
  // the rule; else, for a typed rule, the rule itself.
  int entry = -1;
  if (sTimezoneSelection >= 0 && sTimezoneSelection < (int)kWizardTimezoneCount &&
      draft.timeZone == kWizardTimezones[sTimezoneSelection].rule) {
    entry = sTimezoneSelection;
  } else {
    entry = clockcore::timeZoneNameIndexForRule(draft.timeZone.c_str());
  }
  if (entry >= 0) {
    copyWizardString(result.timeZoneName, kWizardTimezones[entry].name);
  } else {
    copyWizardString(result.timeZoneName, draft.timeZone);
  }
}

bool wizardNextPage(SetupWizardResult& result) {
  if (!sWizardDraft.active) { result.completed = false; return false; }
  if (sCurrentPage == WIZARD_PAGE_SYSTEM) wizardCollectSystemChoices(result);

  const SetupWizardPage next = wizardAdvanceFrom(sCurrentPage);
  if (next == WIZARD_PAGE_COUNT) {
    if (!sWizardDraft.valid) {
      // A draft that failed to stage can never be applied. Leave through the
      // cancel exit every adapter already has instead of parking Finish on
      // the last page with a silent "cancelled" outcome.
      broadcastOutput("Error: setup choices could not be staged; no changes saved. Reopen setup to try again.");
      requestWizardCancel();
    }
    result.completed = sWizardDraft.valid;
    return false;
  }
  result.completed = false;
  sCurrentPage = next;
  sCurrentSelection = 0;
  sScrollOffset = 0;
  return true;
}

bool wizardPrevPage() {
  if (sCurrentPage == WIZARD_PAGE_SYSTEM) wizardCollectDeviceName();
  SetupWizardPage prev = wizardRetreatFrom(sCurrentPage);
  if (prev == sCurrentPage) return false; // already at first page

  sCurrentPage = prev;
  sCurrentSelection = 0;
  sScrollOffset = 0;
  return true;
}

// ============================================================================
// Serial Console Wizard
// ============================================================================

// Both wizard engines print the same titles, rows, values and navigation.
void printSerialPageStatus() {
  const SetupWizardPage page = getWizardCurrentPage();
  const int selection = getWizardCurrentSelection();
  char line[160];
  broadcastOutput("");
  broadcastOutput("========================================");
  snprintf(line, sizeof(line), "  SETUP %d/%d: %s", getWizardPageNumber(page), getWizardTotalPages(), getWizardPageTitle(page));
  broadcastOutput(line);
  for (size_t i = 0; i < getWizardMenuItemCount(page); ++i) {
    char label[48], value[80];
    if (wizardFormatMenuItem(page, (int)i, label, sizeof(label), value, sizeof(value))) {
      snprintf(line, sizeof(line), " %s%zu. %s: %s", (int)i == selection ? ">" : " ", i + 1, label, value);
      broadcastOutput(line);
    }
  }
  broadcastOutput("----------------------------------------");
  snprintf(line, sizeof(line), "Serial: # to edit, 'n' %s, 'b' %s, 'cancel' discard",
           wizardAdvanceFrom(page) == WIZARD_PAGE_COUNT ? "finish" : "next",
           wizardIsFirstPage() ? "cancel" : "back");
  broadcastOutput(line);
#if ENABLE_OLED_DISPLAY
  snprintf(line, sizeof(line), "OLED:   Joystick + A=Edit, Right=%s",
           wizardAdvanceFrom(page) == WIZARD_PAGE_COUNT ? "Finish" : "Next");
  broadcastOutput(line);
#endif
  broadcastOutput("> ");
}

bool wizardHandleCancelInput(const String& input) {
  noteWizardInputActivity();
  String command = input;
  command.trim();
  if (!command.equalsIgnoreCase("cancel")) return false;
  requestWizardCancel();
  return true;
}

static String waitForWizardInput() {
  const String input = waitForSerialInputBlocking();
  if (isWizardCancelRequested() || wizardHandleCancelInput(input)) return String();
  return input;
}

// Password prompts take the typed text literally: "cancel" is a password here,
// never a command. Only the idle timeout can cancel a secret prompt.
static String waitForWizardSecret() {
  const String input = waitForSerialInputBlocking();
  if (isWizardCancelRequested()) return String();
  noteWizardInputActivity();
  return input;
}

// Serial ESP-NOW identity page
static void handleSerialEspNowPage(SetupWizardResult& result, bool& running) {
  result.espnowFriendlyName = "";
  result.espnowRoom = "";
  result.espnowZone = "";
  result.espnowStationary = getWizardDraftValues().espnowStationary;
  int pageNum = getWizardPageNumber(WIZARD_PAGE_ESPNOW);
  int totalPages = getWizardTotalPages();

  Serial.println();
  Serial.printf("=== ESP-NOW Identity (SETUP %d/%d) ===\n", pageNum, totalPages);
  Serial.println("Assign an optional identity for this device in the ESP-NOW mesh.");
  Serial.println("----------------------------------------");
  Serial.println(" c = Configure (enter fields)");
  Serial.println(" n = Next (skip)");
  Serial.println(" b = Back");
  Serial.print("Choice: ");
  String introChoice = waitForWizardInput();
  introChoice.trim();
  String deviceName;
  if (introChoice.equalsIgnoreCase("b") || introChoice.equalsIgnoreCase("back")) {
    wizardPrevPage();
    return;
  }
  if (introChoice.equalsIgnoreCase("n") || introChoice.equalsIgnoreCase("next") || introChoice.length() == 0) {
    // Explicit skip (or blank/Enter) — ESP-NOW is unconfigured, so it does not
    // start at boot (it can't start without a name).
    wizardSetFeatureEnabled("espnow", false);
    if (!wizardNextPage(result)) running = false;
    return;
  }

  Serial.println("----------------------------------------");
  Serial.println("All fields optional. Enter to skip field, 'n' to finish, 'b' to go back.");
  Serial.println("----------------------------------------");

  result.deviceName = "";
  String friendlyInput;
  bool finishAfterName = false;
  if (introChoice.equalsIgnoreCase("c") || introChoice.equalsIgnoreCase("configure")) {
    const String currentLabel = getWizardDraftValues().espnowFriendlyName;
    Serial.printf("Display label (free text, e.g. 'My Kitchen') [%s]: ", currentLabel.c_str());
    friendlyInput = waitForWizardInput();
    friendlyInput.trim();
    if (friendlyInput.equalsIgnoreCase("b") || friendlyInput.equalsIgnoreCase("back")) {
      wizardPrevPage(); return;
    }
    if (friendlyInput.equalsIgnoreCase("n")) {
      result.espnowFriendlyName = "";  // Early finish keeps the current name and label.
      if (devicename::valid(getWizardDraftValues().deviceName.c_str())) goto espnow_done;
      finishAfterName = true;  // no name yet: the name prompt still comes
      friendlyInput = "";
    }
    if (friendlyInput.length() == 0) friendlyInput = currentLabel;
  } else {
    // Not b/n/c — the user almost certainly typed a name directly at the
    // Choice: prompt instead of answering the c/n/b menu. Treat it as the
    // label and continue into the configure flow rather than silently
    // skipping (which used to also disable ESP-NOW) on what's very likely a
    // menu mix-up, not an intentional skip.
    friendlyInput = introChoice;
    Serial.printf("Display label: %s\n", friendlyInput.c_str());
  }
  result.espnowFriendlyName = friendlyInput;
  {
    // The device name (ESP-NOW, Bluetooth, Wi-Fi hostname), offered from the
    // label; Enter accepts it. A name the rule refuses is asked again.
    char suggested[32];
    wizardSuggestDeviceName(friendlyInput.c_str(), suggested);
    for (;;) {
      Serial.printf("Device name (1-31 letters, digits, '-') [%s]: ", suggested);
      deviceName = waitForWizardInput();
      deviceName.trim();
      if (isWizardCancelRequested()) goto espnow_done;
      if (deviceName.equalsIgnoreCase("b") || deviceName.equalsIgnoreCase("back")) {
        wizardPrevPage(); return;
      }
      // Enter, or 'n' (finish), takes the offered name.
      const bool finish = deviceName.equalsIgnoreCase("n");
      if (deviceName.length() == 0 || finish) deviceName = suggested;
      if (finish) {
        result.deviceName = deviceName;
        goto espnow_done;
      }
      const devicename::Fault fault = devicename::check(deviceName.c_str());
      if (fault == devicename::Fault::None) break;
      Serial.printf("%s %s\n", devicename::faultText(fault), devicename::kRuleText);
    }
    result.deviceName = deviceName;
    if (finishAfterName) goto espnow_done;
  }

  { Serial.print("Room (e.g. 'Living Room'): ");
  String room = waitForWizardInput();
  room.trim();
  if (room.equalsIgnoreCase("b") || room.equalsIgnoreCase("back")) {
    wizardPrevPage(); return;
  }
  if (room.equalsIgnoreCase("n")) goto espnow_done;
  result.espnowRoom = room; }

  { Serial.print("Zone (e.g. 'North Wall'): ");
  String zone = waitForWizardInput();
  zone.trim();
  if (zone.equalsIgnoreCase("b") || zone.equalsIgnoreCase("back")) {
    wizardPrevPage(); return;
  }
  if (zone.equalsIgnoreCase("n")) goto espnow_done;
  result.espnowZone = zone; }

  { Serial.print("The device will be — (m)obile or (s)tationary [Enter keeps current]: ");
  String stat = waitForWizardInput();
  stat.trim();
  if (stat.equalsIgnoreCase("b") || stat.equalsIgnoreCase("back")) {
    wizardPrevPage(); return;
  }
  if (stat.length()) result.espnowStationary = (stat.equalsIgnoreCase("s") || stat.equalsIgnoreCase("stationary")); }

espnow_done:
  // If the wizard timed out partway through this page (waitForSerialInputBlocking
  // returns empty + sets the cancel flag), don't write any of the fields the
  // user didn't actually confirm. The outer loop will pick up the cancel flag
  // next iteration and abort the whole wizard.
  if (isWizardCancelRequested()) {
    running = false;
    return;
  }

  if (!wizardStageEspNowSettings(result)) {
    Serial.println("Error: could not stage ESP-NOW choices.");
    return;
  }

  Serial.println("ESP-NOW identity configured.");

  // Advance to next page
  if (!wizardNextPage(result)) {
    running = false;
  }
}

// Serial MQTT broker page
static void handleSerialMqttPage(SetupWizardResult& result, bool& running) {
  result.mqttHost = "";
  result.mqttUser = "";
  result.mqttPassword = "";
  result.mqttPort = 0;
  int pageNum = getWizardPageNumber(WIZARD_PAGE_MQTT);
  int totalPages = getWizardTotalPages();

  Serial.println();
  Serial.printf("=== MQTT Broker (SETUP %d/%d) ===\n", pageNum, totalPages);
  Serial.println("Configure a MQTT broker for this device to publish data.");
  Serial.println("----------------------------------------");
  Serial.println(" c = Configure (enter broker details)");
  Serial.println(getWizardDraftValues().mqttHost.length() > 0 ? " n = Next (keep current broker)"
                                                              : " n = Next (skip)");
  Serial.println(" b = Back");
  Serial.print("Choice: ");
  String introChoice = waitForWizardInput();
  introChoice.trim();
  if (introChoice.equalsIgnoreCase("b") || introChoice.equalsIgnoreCase("back")) {
    wizardPrevPage();
    return;
  }
  if (!introChoice.equalsIgnoreCase("c") && !introChoice.equalsIgnoreCase("configure")) {
    // Skip: a configured broker stays as it is; a broker-less draft also loses
    // auto-start (the owner's rule, shared with the other engines).
    wizardSkipMqttPage();
    if (!wizardNextPage(result)) running = false;
    return;
  }

  Serial.println("----------------------------------------");
  Serial.println("Press Enter to use defaults, 'b' to go back.");
  Serial.println("----------------------------------------");

  Serial.printf("Host (default: %s): ", getWizardDraftValues().mqttHost.length() > 0 ? getWizardDraftValues().mqttHost.c_str() : "none");
  String host = waitForWizardInput();
  host.trim();
  if (host.equalsIgnoreCase("b") || host.equalsIgnoreCase("back")) {
    wizardPrevPage();
    return;
  }
  result.mqttHost = host;

  Serial.printf("Port (current: %d; Enter keeps it): ", getWizardDraftValues().mqttPort);
  String portStr = waitForWizardInput();
  portStr.trim();
  if (portStr.equalsIgnoreCase("b") || portStr.equalsIgnoreCase("back")) {
    wizardPrevPage();
    return;
  }
  if (!wizardParseMqttPort(portStr, result.mqttPort)) {
    Serial.println("Error: MQTT port must be a decimal number from 1 to 65535.");
    return;
  }

  Serial.print("Username (blank = keep current): ");
  String user = waitForWizardInput();
  user.trim();
  if (user.equalsIgnoreCase("b") || user.equalsIgnoreCase("back")) {
    wizardPrevPage();
    return;
  }
  result.mqttUser = user;

  if (user.length() > 0) {
    Serial.print("Password: ");
    String pass = waitForWizardSecret();
    pass.trim();
    if (pass.equalsIgnoreCase("b") || pass.equalsIgnoreCase("back")) {
      wizardPrevPage();
      return;
    }
    result.mqttPassword = pass;
  }

  // Mirror the ESP-NOW page: if we timed out partway, don't half-apply
  // settings — let the outer loop catch the cancel flag and abort.
  if (isWizardCancelRequested()) {
    running = false;
    return;
  }

  if (!wizardStageMqttSettings(result)) {
    Serial.println("Error: could not stage MQTT choices.");
    return;
  }

  Serial.println("MQTT broker configured.");

  // Advance to next page
  if (!wizardNextPage(result)) {
    running = false;
  }
}

#if ENABLE_WIFI
// Shared WiFi scan-and-list printer — see System_SetupWizard.h for contract.
// Numbers NAMED networks only; hidden (empty-SSID) APs are collapsed into a
// single "(+H hidden ...)" line so a numbered pick can never yield a blank
// SSID. Only the copied SSID cache survives wifiScanForEach(); Arduino's
// global result block is released before the function returns.
static constexpr int kWizardNamedWifiCapacity = 24;
EXT_RAM_BSS_ATTR static char sWizardNamedWifi[kWizardNamedWifiCapacity][33];
static int sWizardNamedWifiCount = 0;

struct WizardWifiScanContext {
  int cap;
  int storedNamed;
  int totalNamed;
  int hiddenCount;
  int8_t rssi[kWizardNamedWifiCapacity];
  uint8_t authMode[kWizardNamedWifiCapacity];
};

static bool collectWizardWifiRecord(const WifiScanRecord& record,
                                    uint16_t /*index*/, uint16_t /*total*/,
                                    void* context) {
  WizardWifiScanContext* scan = static_cast<WizardWifiScanContext*>(context);
  if (record.ssid[0] == '\0') {
    scan->hiddenCount++;
    return true;
  }

  scan->totalNamed++;
  if (scan->storedNamed >= scan->cap) return true;

  int slot = scan->storedNamed++;
  strlcpy(sWizardNamedWifi[slot], record.ssid,
          sizeof(sWizardNamedWifi[slot]));
  scan->rssi[slot] = record.rssi;
  scan->authMode[slot] = record.authMode;
  return true;
}

void wifiScanClearNamed() {
  memset(sWizardNamedWifi, 0, sizeof(sWizardNamedWifi));
  sWizardNamedWifiCount = 0;
}

bool wifiScanGetNamedSsid(int zeroBasedIndex, String& outSsid) {
  outSsid = "";
  if (zeroBasedIndex < 0 || zeroBasedIndex >= sWizardNamedWifiCount) {
    return false;
  }
  outSsid = sWizardNamedWifi[zeroBasedIndex];
  return outSsid.length() > 0;
}

int wifiScanPrintNamed(int namedCap) {
  wifiScanClearNamed();
  if (namedCap < 0) namedCap = 0;
  if (namedCap > kWizardNamedWifiCapacity) {
    namedCap = kWizardNamedWifiCapacity;
  }

  WizardWifiScanContext scan = {};
  scan.cap = namedCap;
  WifiScanResult result = wifiScanForEach(
      /*includeHidden=*/true, collectWizardWifiRecord, &scan);
  if (!result.ok()) {
    broadcastOutput(String("WiFi scan unavailable: ") +
                    wifiScanStatusText(result.status));
    return 0;
  }

  sWizardNamedWifiCount = scan.storedNamed;
  if (scan.storedNamed > 0) {
    broadcastOutput(String("Found ") + scan.totalNamed + " network(s):");
    for (int j = 0; j < scan.storedNamed; j++) {
      char line[96];
      snprintf(line, sizeof(line), "  %d. %-24.32s  %lddBm  %s",
               j + 1, LogSafeText(sWizardNamedWifi[j]).c_str(), (long)scan.rssi[j],
               scan.authMode[j] == 0 ? "Open" : "Secured");
      broadcastOutput(line);
    }
    if (scan.totalNamed > scan.storedNamed) {
      broadcastOutput(String("  (... and ") +
                      (scan.totalNamed - scan.storedNamed) +
                      " more named — type the exact SSID to join)");
    }
  } else {
    broadcastOutput("No named WiFi networks found.");
  }
  if (scan.hiddenCount > 0) {
    broadcastOutput(String("  (+") + scan.hiddenCount + " hidden network" +
                    (scan.hiddenCount == 1 ? "" : "s") +
                    " — type the exact SSID to join)");
  }
  return scan.storedNamed;
}
#endif

// Serial WiFi page helper - full scan + numbered list
static void handleSerialWifiPage(SetupWizardResult& result, bool& running) {
  int pageNum = getWizardPageNumber(WIZARD_PAGE_WIFI);
  int totalPages = getWizardTotalPages();
  Serial.println();
  Serial.printf("=== WiFi Setup (SETUP %d/%d) ===\n", pageNum, totalPages);
  bool wifiPageDone = false;
  while (!wifiPageDone) {
#if ENABLE_WIFI
    int namedCount = wifiScanPrintNamed(24);
    Serial.println("----------------------------------------");
    Serial.println("Enter number, SSID directly, 'rescan', or 'skip':");
    Serial.println("('b' or 'back' to return to previous page)");
    Serial.print("> ");
    String ssidInput = waitForWizardInput();
    // Honor wizard-input timeout (CLI featuresetup installs one; FTS doesn't).
    if (isWizardCancelRequested()) {
      wifiScanClearNamed();
      result.completed = false;
      running = false;
      return;
    }
    if (ssidInput.equalsIgnoreCase("b") || ssidInput.equalsIgnoreCase("back")) {
      wifiScanClearNamed();
      wizardPrevPage();
      wifiPageDone = true;
      continue;
    }
    if (ssidInput.equalsIgnoreCase("rescan")) {
      wifiScanClearNamed();
      continue;
    }
    if (ssidInput.equalsIgnoreCase("skip") || ssidInput.length() == 0) {
      wifiScanClearNamed();
      result.wifiConfigured = false;
      result.wifiSsid = "";
      result.wifiPassword = "";
      if (!wizardNextPage(result)) running = false;
      wifiPageDone = true;
      continue;
    }
    String ssid = ssidInput;
    int idx = ssidInput.toInt();
    // Map a bare in-range integer to the Nth NAMED network; anything else
    // (incl. SSIDs that start with a digit, e.g. "2WIRE") is a typed SSID.
    if (idx >= 1 && idx <= namedCount && String(idx) == ssidInput) {
      if (!wifiScanGetNamedSsid(idx - 1, ssid)) {
        wifiScanClearNamed();
        Serial.println("WiFi list expired; scanning again.");
        continue;
      }
    }
    wifiScanClearNamed();
    if (ssid.length() > 0) {
      Serial.println("Enter WiFi password (or 'b' to go back):");
      Serial.print("> ");
      String pass = waitForWizardSecret();
      if (isWizardCancelRequested()) {
        result.completed = false;
        running = false;
        return;
      }
      if (pass.equalsIgnoreCase("b") || pass.equalsIgnoreCase("back")) {
        continue;
      }
      result.wifiSsid = ssid;
      result.wifiPassword = pass;
      result.wifiConfigured = true;
    }
    if (!wizardNextPage(result)) running = false;
    wifiPageDone = true;
#else
    Serial.println("WiFi not compiled in this build.");
    if (!wizardNextPage(result)) running = false;
    wifiPageDone = true;
#endif
  }
}

// Serial Web/Bluetooth mode picker (HTTP vs HTTPS, Server vs G2 Bluetooth).
// Mirrors handleModePage()'s serial branch (OLED_SetupWizard.cpp) so headless
// (ENABLE_OLED_DISPLAY=0) builds and OLED builds with no display physically
// connected get the same choice — the OLED is an optional accessory, not a
// requirement for full first-time setup (matches the ESPNOW/MQTT/WiFi split
// above: one always-compiled serial handler, one optional richer OLED one).
static void handleSerialModePage(SetupWizardPage page, SetupWizardResult& result, bool& running) {
  const WizardModeMenu* sub = wizardModeMenuForPage(page);
  if (!sub) { if (!wizardNextPage(result)) running = false; return; }  // nothing to pick — skip

  int sel = wizardModeCurrentIndex(sub);
  int lastPrinted = -1;

  while (true) {
    if (isWizardCancelRequested()) { result.completed = false; running = false; return; }
    if (sel != lastPrinted) {
      Serial.println();
      Serial.printf("=== SETUP %d/%d: %s ===\n", getWizardPageNumber(page), getWizardTotalPages(), sub->title);
      for (int i = 0; i < sub->modeCount; i++) {
        Serial.printf(" %s%d. [%s] %s\n", sel == i ? ">" : " ", i + 1,
                      sel == i ? "X" : " ", sub->modes[i].label);
      }
      Serial.println("----------------------------------------");
      Serial.println("Serial: # to select, 'n' next, 'b' back, 'cancel' discard");
      Serial.print("> ");
      lastPrinted = sel;
    }

    String input = waitForWizardInput();
    input.trim();
    if (input.equalsIgnoreCase("b") || input.equalsIgnoreCase("back")) { wizardPrevPage(); return; }
    if (input.equalsIgnoreCase("n") || input.equalsIgnoreCase("next")) {
      wizardModeApply(sub, sel);
      if (!wizardNextPage(result)) running = false;
      return;
    }
    int n = input.toInt();
    if (n >= 1 && n <= sub->modeCount) {
      sel = n - 1;
      wizardModeApply(sub, sel);
      lastPrinted = -1;  // force re-render with the new selection
    }
  }
}

// ============================================================================
// THE unified wizard - single implementation for all builds
// Serial is always active. When ENABLE_OLED_DISPLAY=1 and display is connected,
// OLED rendering + joystick input are layered on top automatically.
// ============================================================================

SetupWizardResult runSetupWizard() {
  SetupWizardResult result{};
  result.completed = false;
  result.wifiConfigured = false;
  result.wifiSsid = "";
  result.wifiPassword = "";
  result.deviceName = "HardwareOne";
  result.timeZone = "UTC0";
  result.timeZoneName = "UTC";
  result.espnowStationary = false;
  result.mqttPort = 0;

  initSetupWizard();

#if ENABLE_OLED_DISPLAY
  resetWizardJoystickState();
  uint32_t lastButtons = 0;
  bool lastButtonsInitialized = false;
#endif

  Serial.println();
  Serial.println("========================================");
  Serial.println("       SETUP WIZARD    ");
  Serial.println("========================================");
  Serial.println("Configure which features to enable.");
  Serial.println();

  SetupWizardPage lastPrintedPage = WIZARD_PAGE_COUNT;
  int lastPrintedSel = -1;
  bool running = true;

  while (running) {
    // Cancel escape: the flag is set by a typed cancel, or by
    // waitForSerialInputBlocking after an idle timeout when the caller
    // installs one (see runAndApplyFeatureWizard; first-time setup installs
    // none). Leaves without saving anything.
    if (isWizardCancelRequested()) {
      result.completed = false;
      running = false;
      break;
    }

    SetupWizardPage currentPage = getWizardCurrentPage();
    int currentSel = getWizardCurrentSelection();

    // ------------------------------------------------------------------
    // 1. Pages with their own input loop (ESP-NOW, MQTT, WiFi)
    // ------------------------------------------------------------------
    // Web Interface / Bluetooth mode picker — conditional page handled as a
    // self-contained blocking sub-flow, same split as ESP-NOW/MQTT/WiFi below:
    // the OLED-rich version only runs when a display is actually connected,
    // otherwise the always-compiled serial handler covers it.
    if (currentPage == WIZARD_PAGE_WEBMODE || currentPage == WIZARD_PAGE_BTMODE) {
#if ENABLE_OLED_DISPLAY
      if (oledDisplay && oledConnected) {
        handleModePage(currentPage, result, running);
        lastPrintedPage = WIZARD_PAGE_COUNT;
        continue;
      }
#endif
      handleSerialModePage(currentPage, result, running);
      lastPrintedPage = WIZARD_PAGE_COUNT;
      continue;
    }

    if (currentPage == WIZARD_PAGE_ESPNOW) {
#if ENABLE_OLED_DISPLAY
      if (oledDisplay && oledConnected) {
        handleOledEspNowPage(result, running);
        lastPrintedPage = WIZARD_PAGE_COUNT;
        continue;
      }
#endif
      handleSerialEspNowPage(result, running);
      lastPrintedPage = WIZARD_PAGE_COUNT;
      continue;
    }

    if (currentPage == WIZARD_PAGE_MQTT) {
#if ENABLE_OLED_DISPLAY
      if (oledDisplay && oledConnected) {
        handleOledMqttPage(result, running);
        lastPrintedPage = WIZARD_PAGE_COUNT;
        continue;
      }
#endif
      handleSerialMqttPage(result, running);
      lastPrintedPage = WIZARD_PAGE_COUNT;
      continue;
    }

    if (currentPage == WIZARD_PAGE_WIFI) {
#if ENABLE_OLED_DISPLAY
      if (oledDisplay && oledConnected) {
        renderWifiPage(result); // Accept/Skip/Back all use shared page navigation.
        if (result.completed || isWizardCancelRequested()) running = false;
        lastPrintedPage = WIZARD_PAGE_COUNT;  // Force reprint on return
        continue;
      }
#endif
      handleSerialWifiPage(result, running);
      lastPrintedPage = WIZARD_PAGE_COUNT;
      continue;
    }

    // ------------------------------------------------------------------
    // 2. OLED rendering for ordinary groups (when display connected)
    // ------------------------------------------------------------------
#if ENABLE_OLED_DISPLAY
    if (oledDisplay && oledConnected) {
      if (wizardIsGroupPage(currentPage)) renderWizardPage();
      else running = false;
    }
#endif

    if (!running) break;

    // ------------------------------------------------------------------
    // 3. Serial: print page state when it changes
    // ------------------------------------------------------------------
    if (currentPage != lastPrintedPage || currentSel != lastPrintedSel) {
      printSerialPageStatus();
      lastPrintedPage = currentPage;
      lastPrintedSel = currentSel;
    }

    delay(50);

    // ------------------------------------------------------------------
    // 4. Serial input (n/b/number) - works in all builds
    // ------------------------------------------------------------------
    bool serialHandled = false;
    if (Serial.available()) {
      String input = Serial.readStringUntil('\n');
      if (wizardHandleCancelInput(input)) { result.completed = false; break; }
      input.trim();
      input.toLowerCase();

      if (input == "n" || input == "next") {
        if (!wizardNextPage(result)) running = false;
        serialHandled = true;
      } else if (input == "b" || input == "back") {
        if (!wizardPrevPage()) requestWizardCancel();
        serialHandled = true;
      } else if (input.length() > 0) {
        const long number = input.toInt();
        if (number > 0 && number <= (long)getWizardMenuItemCount(currentPage) && String(number) == input) {
          const WizardMenuItem* item = getWizardMenuItem(currentPage, (int)number - 1);
          setWizardCurrentSelection((int)number - 1);
          if (item->type == WIZARD_ITEM_DEVICE_NAME) {
            Serial.printf("Device Name (1-31 letters, digits, '-') [%s%s]: ", sWizardDeviceName,
                          wizardDeviceNameIsDefault() ? devicename::kDefaultMark : "");
            String newName = waitForWizardInput();
            newName.trim();
            if (!isWizardCancelRequested() && newName.length() > 0) {
              if (const char* refused = wizardSetDeviceName(newName.c_str())) {
                Serial.printf("Not changed: %s\n", refused);
              }
            }
          } else {
            wizardActivateCurrentItem();
          }
          serialHandled = true;
        }
      }

      if (serialHandled) {
        lastPrintedSel = -1;  // Force reprint after change
        continue;
      }
    }

    // ------------------------------------------------------------------
    // 5. Joystick/button input (OLED builds only, when display connected)
    // ------------------------------------------------------------------
#if ENABLE_OLED_DISPLAY
    if (oledDisplay && oledConnected) {
      const uint32_t newButtons = oledWizardButtonPresses(lastButtons, lastButtonsInitialized);
      if (newButtons) noteWizardInputActivity();

      JoystickNav nav = readWizardJoystickNav();
      bool hasInput = (newButtons != 0) || nav.up || nav.down || nav.left || nav.right;
      if (!hasInput) continue;

      const bool handled = handleWizardPageInput(newButtons, nav, result);
      if (result.completed || isWizardCancelRequested()) running = false;

      if (handled) {
        lastPrintedSel = -1;
        delay(150);
      }
    }
#endif
  }

  if (!result.completed || isWizardCancelRequested()) { result = {}; discardSetupWizard(); }
  return result;
}

bool wizardSaveAndApplySettings(SetupWizardResult& result) {
  if (!result.completed || isWizardCancelRequested()) {
    result = {};
    discardSetupWizard();
    return false;
  }
  if (!sWizardDraft.active) { result = {}; return false; }
  wizardCollectSystemChoices(result);
  const auto& draft = sWizardDraft.values;
  const auto& initial = sWizardDraft.initial;
  const bool invalid = !sWizardDraft.valid ||
      (draft.logLevel != initial.logLevel && (draft.logLevel < 0 || draft.logLevel >= (int)kLogLevelCount)) ||
      (draft.bleMode != initial.bleMode && !bleModeIsAvailable(draft.bleMode)) ||
      (draft.mqttPort != initial.mqttPort && (draft.mqttPort < 1 || draft.mqttPort > 65535));
  // Reserve every edited destination before publishing any value. A failed
  // String copy must not turn Apply into a partial configuration change.
  bool ready = !invalid;
  for (const auto& binding : kWizardStringBindings) {
    if (draft.*binding.field != initial.*binding.field &&
        !binding.live->reserve((draft.*binding.field).length())) ready = false;
  }
  if (!ready) {
    broadcastOutput("Error: setup choices could not be applied. No changes applied.");
    result = {};
    discardSetupWizard();
    return false;
  }

  // Short synchronous scope, never held while waiting for user input. It is
  // private to this task and leaves any caller-owned batch intact. When the
  // batch table is full the scope stays inactive and the same values publish
  // one file at a time; the draft was validated and reserved above either way.
  SettingsWriteScope writes;
  const bool batched = writes.active();
  if (!batched) WARN_STORAGEF("[Wizard] settings scope unavailable; applying setup unbatched");
  for (size_t i = 0; i < sWizardDraft.boolCount; ++i) {
    const auto& choice = sWizardDraft.booleans[i];
    if (choice.value != choice.initial) setSetting(*choice.live, choice.value);
  }
  for (const auto& binding : kWizardStringBindings) {
    if (draft.*binding.field == initial.*binding.field) continue;
    if (binding.live == &gSettings.timeZone) {
      // The zone is written by its owner, under the setting's lock, and put
      // in effect there (the draft holds a rule from the name table).
      char refusal[320];
      if (const char* refused = Clock::setTimeZone(draft.timeZone.c_str(), refusal, sizeof(refusal))) {
        broadcastOutput(refused);
      }
      continue;
    }
    setSetting(*binding.live, draft.*binding.field);
  }
  if (draft.logLevel != initial.logLevel) setDebugSetting(gSettings.logLevel, draft.logLevel);
  if (draft.httpsEnabled != initial.httpsEnabled) setSetting(gSettings.httpsEnabled, draft.httpsEnabled);
  if (draft.bleMode != initial.bleMode) setSetting(gSettings.bleMode, draft.bleMode);
  if (draft.espnowStationary != initial.espnowStationary) setSetting(gSettings.espnowStationary, draft.espnowStationary);
  if (draft.mqttPort != initial.mqttPort) setSetting(gSettings.mqttPort, draft.mqttPort);

  // A network is saved only while the final draft still shows the Wi-Fi page:
  // Wi-Fi switched off on a later Back drops credentials entered earlier, and
  // the caller reads the same answer back from the result.
  const bool saveWifi = wizardShouldShowWifi() && result.wifiConfigured && result.wifiSsid.length() > 0;
#if ENABLE_WIFI
  if (saveWifi) {
    const WifiNetworkSaveResult wifiSaved = saveSetupWifiNetwork(result.wifiSsid, result.wifiPassword);
    broadcastOutput(wifiNetworkSaveResultMessage(wifiSaved));
    if (wifiSaved == WifiNetworkSaveResult::Accepted) broadcastOutput("WiFi network: " + result.wifiSsid);
  }
#endif
  if (!saveWifi) {
    result.wifiConfigured = false;
    result.wifiSsid = "";
    result.wifiPassword = "";
  }
  if (batched && !writes.finish()) {
    broadcastOutput("Warning: one or more setup settings files could not be saved; retry is pending.");
  }
  // These live actions happen only after successful draft acceptance. A failed
  // disk write retains the accepted live values and the Settings owner's retry.
  applySettings();
  // A new device name goes to ESP-NOW and to Wi-Fi as the hostname before the
  // setup connects (the boot set the hostname before the wizard ran), with the
  // warning when another device this one knows has the name.
  if (draft.deviceName != initial.deviceName) {
    char warn[200];
    deviceNameApply(gSettings.espnowDeviceName, warn, sizeof(warn));
    if (warn[0]) broadcastOutput(String("Device name set to ") + gSettings.espnowDeviceName + "." + warn);
  }
#if ENABLE_WIFI
  if (netUp()) setupNtp();
#endif
#if ENABLE_HTTPS
  if (gSettings.httpAutoStart && gSettings.httpsEnabled) {
    broadcastOutput("[Wizard] HTTPS selected - generating self-signed certificate (ECDSA, ~1s)...");
    broadcastOutput(cmd_certgen(String("")));
    // The web UI is HTTPS or off from here on (no plain-HTTP fallback).
    broadcastOutput("[Wizard] Open https://<device IP>/ and accept the browser's self-signed "
                    "certificate warning once. If HTTPS cannot start, the web UI stays off: "
                    "run 'certgen' then 'openhttp', or 'httpsenabled 0'.");
  }
#endif
  discardSetupWizard();
  result.applied = true;
  return true;
}

// ============================================================================
// Blocking first-time setup entry point. The CLI uses System_SetupWizardMode;
// both engines save completed results through wizardSaveAndApplySettings.
// ============================================================================

// "Wizard owns Serial" flag — see header for rationale. RAII-style
// management via runAndApplyFeatureWizard ensures it's always cleared
// even on early-return paths.
volatile bool gWizardOwnsSerial = false;

SetupWizardResult runAndApplyFeatureWizard(unsigned long idleTimeoutMs) {
  // Install the wizard-input timeout BEFORE entering runSetupWizard. The
  // setter also clears any stale cancel flag from a prior wizard run.
  // idleTimeoutMs=0 means waitForSerialInputBlocking() waits forever (FTS
  // boot behavior). Non-zero means we cancel the wizard after that many
  // milliseconds of idleness.
  setSerialWaitTimeout(idleTimeoutMs);

  // Claim Serial. While this is true, the main loop's CLI-input section
  // skips its drain, so every byte the user types reaches the wizard.
  gWizardOwnsSerial = true;

  SetupWizardResult result = runSetupWizard();

  gWizardOwnsSerial = false;

  // Always reset to "wait forever" after the wizard returns so a later
  // FTS-style use of waitForSerialInputBlocking() doesn't inherit a stale
  // timeout.
  const bool cancelled = isWizardCancelRequested();
  setSerialWaitTimeout(0);

  if (cancelled) {
    broadcastOutput("Feature setup cancelled or timed out. No changes saved.");
    result = {};
    discardSetupWizard();
    return result;
  }

  if (!result.completed) {
    result = {};
    broadcastOutput("Feature setup cancelled. No changes saved.");
    discardSetupWizard();
    return result;
  }

  uint32_t usedKb = 0, totalKb = 1;
  int pct = 0;
  getHeapBarData(&usedKb, &totalKb, &pct);
  if (!wizardSaveAndApplySettings(result)) return result;

  broadcastOutput("Feature configuration complete.");
  broadcastOutput("Time zone: " + result.timeZoneName + " (" + result.timeZone + ")");
  {
    uint32_t estFreeKb = (usedKb >= totalKb) ? 0 : (totalKb - usedKb);
    char buf[64];
    snprintf(buf, sizeof(buf), "Estimated free internal RAM: ~%lu KB", (unsigned long)estFreeKb);
    broadcastOutput(buf);
  }

  return result;
}
