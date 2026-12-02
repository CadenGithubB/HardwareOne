// =============================================================================
// Settings-editor core — display-independent helpers (see header)
// =============================================================================
// Compiled on every board. Bodies were lifted verbatim from
// OLED_SettingsEditor.cpp (which is OLED-only) so the G2 lens can share them.

#include "System_SettingsEditorCore.h"

#include <Arduino.h>
#include <cstring>
#include <strings.h>   // strcasecmp

#include "System_BuildConfig.h"
#include "System_ClockCore.h" // the zone names: the time-zone row's current option
#include "System_Command.h"   // findCommand

// -----------------------------------------------------------------------------
// Visibility
// -----------------------------------------------------------------------------
bool settingsEditorIsVisible(const SettingEntry* entry) {
  if (!entry || !entry->jsonKey) return true;
  if (!entry->supported()) return false;

  // A sensor's I2C clock row exists only in a build with that sensor and stays
  // listed while the sensor is stopped, so the clock can be lowered after read
  // errors.
  return true;
}

// -----------------------------------------------------------------------------
// Editability
// -----------------------------------------------------------------------------
bool settingsEditorIsEditable(const SettingEntry* entry, uint32_t typeMask) {
  if (!entry) return false;
  if (entry->readOnly || entry->isSecret) return false;
  if ((typeMask & (1u << (uint32_t)entry->type)) == 0) return false;
  return settingsEditorIsVisible(entry);
}

// -----------------------------------------------------------------------------
// Width-correct current-value read
// -----------------------------------------------------------------------------
int settingsEditorCurrentValue(const SettingEntry* entry) {
  if (!entry || !entry->valuePtr) return 0;

  switch (entry->type) {
    case SETTING_INT:  return *((int*)entry->valuePtr);
    case SETTING_U8:   return (int)*((uint8_t*)entry->valuePtr);
    case SETTING_U16:  return (int)*((uint16_t*)entry->valuePtr);
    case SETTING_U32:  return (int)*((uint32_t*)entry->valuePtr);
    case SETTING_BOOL: return *((bool*)entry->valuePtr) ? 1 : 0;
    default:           return 0;
  }
}

// -----------------------------------------------------------------------------
// Enum "options" parser
// -----------------------------------------------------------------------------
bool settingsEditorHasEnumOptions(const SettingEntry* entry) {
  if (!entry || !entry->optionsText() || !entry->optionsText()[0]) return false;
  if (strncmp(entry->optionsText(), "bitmask:", 8) == 0) return false;
  return true;
}

int settingsEditorEnumCount(const char* options) {
  if (!options || !options[0]) return 0;
  int count = 1;
  for (const char* p = options; *p; p++) {
    if (*p == ',') count++;
  }
  return count;
}

bool settingsEditorEnumAt(const char* options, int idx,
                          char* valueOut, size_t valueCap,
                          char* labelOut, size_t labelCap) {
  if (!options || idx < 0) return false;
  const char* tokStart = options;
  for (int i = 0; i < idx; i++) {
    const char* comma = strchr(tokStart, ',');
    if (!comma) return false;
    tokStart = comma + 1;
  }
  const char* tokEnd = strchr(tokStart, ',');
  size_t tokLen = tokEnd ? (size_t)(tokEnd - tokStart) : strlen(tokStart);

  // Split on '|' (legacy ':' fallback) within the token.
  const char* sep = (const char*)memchr(tokStart, '|', tokLen);
  if (!sep) sep = (const char*)memchr(tokStart, ':', tokLen);

  const char* valStart = tokStart;
  size_t valLen = sep ? (size_t)(sep - tokStart) : tokLen;
  const char* labStart = sep ? (sep + 1) : tokStart;
  size_t labLen = sep ? (tokLen - valLen - 1) : tokLen;

  if (valueOut && valueCap > 0) {
    if (valLen >= valueCap) valLen = valueCap - 1;
    memcpy(valueOut, valStart, valLen);
    valueOut[valLen] = '\0';
  }
  if (labelOut && labelCap > 0) {
    if (labLen >= labelCap) labLen = labelCap - 1;
    memcpy(labelOut, labStart, labLen);
    labelOut[labLen] = '\0';
  }
  return true;
}

int settingsEditorEnumIndexForCurrent(const SettingEntry* entry) {
  if (!entry || !entry->optionsText() || !entry->valuePtr) return -1;
  char cur[clockcore::kTzRuleMax + 2];
  if (entry->type == SETTING_STRING) {
    const char* value = ((String*)entry->valuePtr)->c_str();
    // The time zone stores its rule and offers names: the current option is
    // the first name with that rule (a typed rule matches none). The remote
    // editor's entries carry the same key.
    if (entry->jsonKey && strcmp(entry->jsonKey, "timeZone") == 0) {
      const int named = clockcore::timeZoneNameIndexForRule(value);
      if (named < 0) return -1;
      value = clockcore::kTimeZoneNames[named].name;
    }
    snprintf(cur, sizeof(cur), "%s", value);
  } else {
    snprintf(cur, sizeof(cur), "%d", settingsEditorCurrentValue(entry));
  }
  const int n = settingsEditorEnumCount(entry->optionsText());
  char val[48];
  for (int i = 0; i < n; i++) {
    if (settingsEditorEnumAt(entry->optionsText(), i, val, sizeof(val), nullptr, 0) &&
        strcasecmp(val, cur) == 0) {
      return i;
    }
  }
  return -1;
}

// -----------------------------------------------------------------------------
// Command resolution
// -----------------------------------------------------------------------------
// cmdKey ONLY — never fall back to jsonKey. The fallback used to make a row
// "editable" by firing whatever command happened to share its jsonKey, which is
// how a debug row keyed "capture" fired the camera's `capture` verb and took a
// real photo. An audit of all 407 controls found 243 writes silently discarded
// and 6 firing the wrong command (docs/CONTROLS_WRITE_INTEGRITY.md).
//
// Returning nullptr here is the SAFE answer: callers render "No command" and the
// row becomes read-only, instead of doing something unrelated. A row that should
// be editable earns it by declaring a real cmdKey.
const char* settingsEditorCommandName(const SettingEntry* entry) {
  if (!entry) return nullptr;
  return entry->cmdKey;
}

bool settingsEditorHasCommand(const SettingEntry* entry) {
  const char* cmdName = settingsEditorCommandName(entry);
  if (!cmdName || !cmdName[0]) return false;
  return findCommand(String(cmdName)) != nullptr;
}
