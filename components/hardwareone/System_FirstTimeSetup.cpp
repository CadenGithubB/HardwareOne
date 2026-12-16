#include "OLED_Touch.h"
/**
 * @file first_time_setup.cpp
 * @brief First-time device setup and initialization
 * 
 * Handles initial device configuration when no user data exists.
 * Prompts for admin credentials and WiFi settings via serial console.
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include "WebServer_Handle.h"
#include "System_Utils.h"   // rebootDevice()
#include "System_User.h"    // isReservedUsername, isValidPublicUsername, isValidPublicPassword
#include "System_VFS.h"   // VFS::*Guarded + systemAuth (Phase 2 perm refactor)
#include "System_StatePaths.h"  // the state file paths the setup replies quote

#include "OLED_Display.h"
#include "OLED_FirstTimeSetup.h"
#include "System_BuildConfig.h"
#include "System_Clock.h"      // Clock::isSynced
#include "System_Debug.h"
#include "System_DeviceName.h"  // the device-name rule
#include "System_SelfDevice.h"  // deviceName (the fallback), deviceNameSet, deviceNameApply
#include "System_BootState.h"  // bootStateGetBootCount — boot counter lives in NVS, not users.json
#include "System_FirstTimeSetup.h"
#include "System_MemUtil.h"
#include "System_I2C.h"
#if ENABLE_OLED_INPUT
#include "HAL_Input.h"
#endif
#include "System_Settings.h"
#include "System_UserSettings.h"
#include "System_ConfigLoad.h"     // kStateSchema: the first key of each file written here
#include "System_AuthIdentity.h"  // bumpIdentityGeneration: the roster was just created
#include "OLED_SetupWizard.h"
#include "System_SetupWizard.h"
#include "System_FeatureRegistry.h"
#include "System_WiFi.h"
#include "network/wifi/System_WiFiNetworks.h"
#include "System_NTP.h"
#if ENABLE_AUTOMATION
#include "System_Automation.h"
#endif
#include "System_Net.h"
#if ENABLE_WIFI
#include <WiFi.h>
#endif
#if ENABLE_MIGRATION_TOOL
#include "WebServer_MigrationTool.h"
#endif

// ============================================================================
// Global Variables
// ============================================================================

bool gFirstTimeSetupPerformed = false;
volatile FirstTimeSetupState gFirstTimeSetupState = SETUP_NOT_NEEDED;
volatile SetupProgressStage gSetupProgressStage = SETUP_PROMPT_USERNAME;
volatile bool gAcceptingRestore = false;
volatile bool gRestoreComplete = false;
const char* PENDING_CRED_SETUP_FILE = "/system/.pending_credential_setup";

// DEBUG_SYSTEMF now defined in debug_system.h with performance optimizations

// BROADCAST_PRINTF now defined in debug_system.h with performance optimizations

// ============================================================================
// First-Time Setup Implementation
// ============================================================================

// ============================================================================
// State Management Implementation
// ============================================================================

static const SetupModeOption kSetupModes[] = {
  {SETUP_MODE_BASIC, "Basic Setup", "Choose a preset and create your login"},
  {SETUP_MODE_ADVANCED, "Advanced Setup", "Configure features and create your login"},
#if ENABLE_MIGRATION_TOOL && ENABLE_WIFI
  {SETUP_MODE_IMPORT, "Import from Backup", "Restore settings from a .hwbackup file"},
#endif
};

size_t getSetupModeCount() { return sizeof(kSetupModes) / sizeof(kSetupModes[0]); }

const SetupModeOption* getSetupModeOption(size_t index) {
  return index < getSetupModeCount() ? &kSetupModes[index] : nullptr;
}

bool parseSetupModeInput(const String& input, SetupMode& mode) {
  String choice = input;
  if (choice.length() != input.length()) return false;
  choice.trim();
  SetupMode requested;
  if (choice.length() == 0 || choice == "1" || choice.equalsIgnoreCase("basic")) {
    requested = SETUP_MODE_BASIC;
  } else if (choice == "2" || choice.equalsIgnoreCase("advanced")) {
    requested = SETUP_MODE_ADVANCED;
  } else if (choice == "3" || choice.equalsIgnoreCase("restore") || choice.equalsIgnoreCase("import")) {
    requested = SETUP_MODE_IMPORT;
  } else {
    return false;
  }
  for (const auto& option : kSetupModes) {
    if (option.mode == requested) { mode = requested; return true; }
  }
  return false;
}

static bool ownerCredentialSetupPending();  // G-38, defined beside the owner flow

void detectFirstTimeSetupState() {
  // Use USERS_JSON_FILE as the determinant - this is the actual indicator
  // that first-time setup has been completed. Settings can exist without users.
  bool usersExist = VFS::existsGuarded(USERS_JSON_FILE, VFS::systemAuth(VFS::Scopes::USERS, "setup.detect"));
  gFirstTimeSetupState = usersExist ? SETUP_NOT_NEEDED : SETUP_REQUIRED;
  // G-38: a provisioned device whose owner credential was quarantined runs
  // the credential-only setup, so the owner is never left without a login.
  const bool ownerRecovery = usersExist && ownerCredentialSetupPending();
  if (ownerRecovery) gFirstTimeSetupState = SETUP_REQUIRED;

  DEBUG_SYSTEMF("[SETUP_STATE] Early detection: %s (users file exists: %s)",
                gFirstTimeSetupState == SETUP_NOT_NEEDED ? "NOT_NEEDED" : "REQUIRED",
                usersExist ? "YES" : "NO");

  // SETUP_REQUIRED is only ever established here (direct assignment above,
  // not via the setter), so the durable event is emitted here too.
  if (ownerRecovery) {
    logSystemEvent("SETUP", "owner credential setup required (user_settings/1.json was quarantined)");
    broadcastOutput("");
    broadcastOutput("=== OWNER LOGIN NEEDS A NEW PASSWORD ===");
    broadcastOutput("The owner's login file was unreadable and was moved aside.");
    broadcastOutput("========================================");
    broadcastOutput("");
    return;
  }
  if (gFirstTimeSetupState == SETUP_REQUIRED) {
    logSystemEvent("SETUP", "first-time setup required (users.json absent)");
  }
  
  // Also broadcast to serial for immediate feedback
  if (gFirstTimeSetupState == SETUP_REQUIRED) {
    broadcastOutput("");
    broadcastOutput("=== FIRST-TIME SETUP DETECTED ===");
    broadcastOutput("Users file not found - setup required");
    broadcastOutput("OLED should show setup message");
    broadcastOutput("===================================");
    broadcastOutput("");
  }
}

bool isFirstTimeSetup() {
  return gFirstTimeSetupState != SETUP_NOT_NEEDED;
}

void setFirstTimeSetupState(FirstTimeSetupState state) {
  FirstTimeSetupState prev = gFirstTimeSetupState;
  gFirstTimeSetupState = state;
  DEBUG_SYSTEMF("[SETUP_STATE] State changed to: %d", (int)state);
  // Durable record of setup lifecycle, on real transitions only (wizard
  // back-navigation re-enters IN_PROGRESS repeatedly). SETUP_NOT_NEEDED is
  // every normal boot (noise) and SETUP_REQUIRED is only set by direct
  // assignment in detectFirstTimeSetupState(), which logs its own event.
  if (state == prev) return;
  if (state == SETUP_IN_PROGRESS) logSystemEvent("SETUP", "first-time setup started");
  if (state == SETUP_COMPLETE)    logSystemEvent("SETUP", "first-time setup complete");
}

void setSetupProgressStage(SetupProgressStage stage) {
  gSetupProgressStage = stage;
  DEBUG_SYSTEMF("[SETUP_PROGRESS] Stage changed to: %d", (int)stage);
}

const char* getSetupProgressMessage(SetupProgressStage stage) {
  static const char* messages[] = {
    "Enter username...",      // SETUP_PROMPT_USERNAME
    "Enter password...",      // SETUP_PROMPT_PASSWORD  
    "Configure WiFi...",      // SETUP_PROMPT_WIFI
    "Configure hardware...",  // SETUP_PROMPT_HARDWARE
    "Saving settings...",     // SETUP_SAVING_CONFIG
    "Setup complete!"         // SETUP_FINISHED
  };
  
  if (stage < sizeof(messages) / sizeof(messages[0])) {
    return messages[stage];
  }
  return "Unknown stage...";
}

static void clearOledIfActive() {
#if ENABLE_OLED_DISPLAY
  if (gDisplay && oledConnected && gOledRunning) {
    displayClear();
    displayUpdate();
  }
#endif
}

static void rebootWithMessage(const char* message) {
  broadcastOutput("");
  broadcastOutput(message);
  clearOledIfActive();
  // Durable REBOOT audit line + stash the reason so the next boot posts
  // SYSEVT_REBOOT (reason=setup); rebootDevice() flushes then restarts.
  char detail[128];
  snprintf(detail, sizeof(detail), "setup restart: %s", message ? message : "(no message)");
  rebootDevice("setup", detail, 1000);
}

static void noteNtpStateBeforeSetupReboot() {
#if ENABLE_WIFI
  const NtpRuntimeStatus status = getNtpRuntimeStatus();
  if (status.awaitingLateReply) {
    broadcastOutput("No NTP reply arrived before restart; reboot ends this SNTP client instance.");
  }
#endif
}

// ============================================================================
// First-Time Setup Implementation
// ============================================================================

#if ENABLE_WIFI
// Serial WiFi scan + pick for "Import from Backup" when ENABLE_OLED_DISPLAY is off
// (getOledWifiSelection lives in OLED_FirstTimeSetup.cpp and is not built).
static bool serialWifiSelectionForRestore(String& outSsid) {
  outSsid = "";
  while (true) {
    // The shared helper copies only the numbered SSIDs to PSRAM and releases
    // Arduino's global scan result before this human-input wait begins.
    int namedCount = wifiScanPrintNamed(20);
    broadcastOutput("Enter a number, type an SSID to join manually, 'rescan', or 'b' to go back:");

    String input = waitForSerialInputBlocking();
    input.trim();

    if (input.equalsIgnoreCase("b") || input.equalsIgnoreCase("back")) {
      wifiScanClearNamed();
      return false;
    }
    if (input.length() == 0) {
      wifiScanClearNamed();
      return false;
    }
    if (input.equalsIgnoreCase("rescan")) {
      wifiScanClearNamed();
      continue;
    }

    // Bare in-range integer -> Nth named network; anything else -> typed SSID.
    String ssid = input;
    int idx = input.toInt();
    if (idx >= 1 && idx <= namedCount && String(idx) == input) {
      if (!wifiScanGetNamedSsid(idx - 1, ssid)) {
        wifiScanClearNamed();
        broadcastOutput("WiFi list expired; scanning again.");
        continue;
      }
    }
    wifiScanClearNamed();
    ssid.trim();
    if (ssid.length() == 0) {
      broadcastOutput("SSID cannot be empty - please try again.");
      continue;
    }
    outSsid = ssid;
    return true;
  }
}
#endif // ENABLE_WIFI

// Migration restore handler registration (from WebServer_MigrationTool.cpp)
#if ENABLE_MIGRATION_TOOL
#include "WebServer_MigrationTool.h"
#endif

// The device-name step (the ESP-NOW name, Bluetooth name and Wi-Fi hostname).
// The suggested name is the one in use (the stored name, else HardwareOne-B2C3);
// an empty Enter or the OLED confirm takes it. Returns false on 'b' / Back.
static bool askSetupDeviceName(String& out) {
  const String suggested = SelfDevice::deviceName();
  char prompt[96];
  snprintf(prompt, sizeof(prompt), "Device name (Enter for %s, 'b' to go back): ", suggested.c_str());
  broadcastOutput("");
  broadcastOutput("Name this device. The name is its ESP-NOW name, Bluetooth name and Wi-Fi hostname.");
#if ENABLE_OLED_DISPLAY
  String shown = suggested;
  const char* title = "Device Name:";
#endif
  for (;;) {
    String typed;
    bool back = false;
    broadcastOutput(prompt);
#if ENABLE_OLED_DISPLAY
    if (gOledRunning && oledConnected) {
      typed = getOledTextInput(title, false, shown.c_str(), static_cast<int>(devicename::kMaxLen), &back, false);
    } else
#endif
    {
      typed = waitForSerialInputBlocking();
      typed.trim();
      back = typed.equalsIgnoreCase("b") || typed.equalsIgnoreCase("back");
    }
    if (back) return false;
    typed.trim();
    if (typed.length() == 0) typed = suggested;
    const devicename::Fault fault = devicename::check(typed.c_str());
    if (fault == devicename::Fault::None) {
      out = typed;
      return true;
    }
    broadcastOutput(String("Error: ") + devicename::faultText(fault) + " " + devicename::kRuleText);
#if ENABLE_OLED_DISPLAY
    shown = typed;
    title = "Use A-Z 0-9 -:";  // the rule, short enough for the title row
#endif
  }
}

// Stores the name the one way the firmware does: the setting, then the hand-on.
static void saveSetupDeviceName(const String& name) {
  if (gSettings.espnowDeviceName == name) return;
  setSetting(gSettings.espnowDeviceName, name);
  char warn[200];
  deviceNameApply(gSettings.espnowDeviceName, warn, sizeof(warn));
  broadcastOutput(String("Device name set to ") + gSettings.espnowDeviceName + "." + warn);
}

// Shared by Basic/Advanced setup and the post-restore credential flow. Publish
// the first admin only after its credentials are stored; callers may finish
// setup only when this operation succeeds.
static bool createInitialAdminUser(const String& username, const String& plaintextPassword, bool useDarkTheme) {
  if (username.length() == 0 || plaintextPassword.length() == 0) {
    broadcastOutput("Error: Admin username and password cannot be blank");
    return false;
  }
  // The first admin is created outside the public account path, so apply the
  // same rules here: a reserved sentinel name (system, AuthBypass, the bond
  // admin) would lock the device out of every login, and a short password is
  // refused everywhere else. Readiness P1-3 (G-52).
  String nameError;
  if (isReservedUsername(username) || !isValidPublicUsername(username, &nameError)) {
    char msg[160];
    snprintf(msg, sizeof(msg), "Error: Admin username not allowed%s%s",
             nameError.length() ? ": " : " (reserved name)", nameError.length() ? nameError.c_str() : "");
    broadcastOutput(msg);
    return false;
  }
  if (!isValidPublicPassword(plaintextPassword)) {
    char msg[96];
    snprintf(msg, sizeof(msg), "Error: Admin password must be %u to %u characters",
             (unsigned)kPublicPasswordMinLen, (unsigned)kPublicPasswordMaxLen);
    broadcastOutput(msg);
    return false;
  }
  String hashedPassword = hashUserPassword(plaintextPassword);
  if (hashedPassword.length() == 0) {
    broadcastOutput("Error: Failed to prepare admin password");
    return false;
  }

  PSRAM_JSON_DOC(doc);
  doc["schema"] = ConfigLoad::kStateSchema;
  doc["nextId"] = 2;

  JsonArray users = doc["users"].to<JsonArray>();
  JsonObject admin = users.add<JsonObject>();
  admin["id"] = 1;
  admin["username"] = username;
  admin["role"] = kRoleSuperAdmin;  // first user is the device owner → top tier
  admin["createdAtEpochMs"] = nullptr;       // resolved lazily via boot anchor
  admin["createdBy"] = "firstsetup";          // provenance: onboarding wizard owner
  admin["createdAtSource"] = "pending";       // time-derivation status (see resolver)
  admin["createdMs"] = millis();
  admin["ntpAnchorId"] = gNtpAnchorId;
  admin["bootCount"] = 1;
  // Boot anchors live in their own file (BOOT_ANCHORS_FILE), not users.json.

  // Prepare the complete user index before any writes. A nonempty but truncated
  // JSON string must never become the file that marks setup complete.
  if (doc.overflowed()) {
    broadcastOutput("Error: Failed to prepare initial user record");
    return false;
  }
  String json;
  const size_t expected = measureJson(doc);
  if (expected == 0 || !json.reserve(expected) ||
      serializeJson(doc, json) != expected || json.length() != expected) {
    broadcastOutput("Error: Failed to serialize initial user record");
    return false;
  }

  // ORDER IS LOAD-BEARING.
  // detectFirstTimeSetupState() keys strictly on users.json, so users.json is
  // the "setup complete" commit token. Writing it before the credential would
  // let a power cut in between leave a device that believes setup is done but
  // can authenticate nobody, and never re-runs setup — an unrecoverable lockout.
  // Credential first; users.json last and only on success.
  {
    // Per-user settings hold the (hashed) password and theme.
    PSRAM_JSON_DOC(defaults);
    defaults["schema"] = ConfigLoad::kStateSchema;
    defaults["theme"] = useDarkTheme ? "dark" : "light";
    defaults["password"] = hashedPassword;
    if (!saveUserSettings(1, defaults)) {
      broadcastOutput("Error: Failed to create user settings");
      // Withhold users.json so the device stays SETUP_REQUIRED and the owner
      // gets another attempt, rather than committing an unusable account.
      return false;
    }
  }

  // Atomic create (tmp + rename) — the commit token. A failed publication leaves
  // only an orphan credential file, which the next setup attempt can replace.
  if (!writeTextAtomic(USERS_JSON_FILE, json, VFS::systemAuth(VFS::Scopes::USERS, "setup.users_write"))) {
    broadcastOutput("Error: Failed to write users.json");
    return false;
  }
  broadcastOutput("Saved " HW1_USERS_JSON_PATH);
  // A new roster: every cached account verdict (System_User authority cache,
  // display session role) must be refilled from it.
  bumpIdentityGeneration("user.setup");

  // Re-sync the RAM global to the authoritative NVS counter (loadAndIncrementBootSeq
  // already loaded it). Must NOT hardcode 1 — the device may have power-cycled
  // several times before setup completed, and telemetry/heartbeats read this.
  gBootCounter = bootStateGetBootCount();
  if (Clock::isSynced()) {
    resolvePendingUserCreationTimes();  // resolve creation timestamp if the clock is already set
  }
  return true;
}

// G-38: the owner (user 1) is the one account no other login can repair:
// roleMutation and deleteMutation in System_User.cpp refuse to touch it, and
// userresetpassword and factoryreset need an admin login. So when its
// credential file is quarantined as unreadable, the loader arms this marker
// and the next boot asks for a new owner password instead of leaving a cable
// erase as the only way back. Any other account is reset by the owner.
bool armOwnerCredentialSetup() {
  return writeTextAtomic(PENDING_CRED_SETUP_FILE, "1",
                         VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "setup.owner_cred_marker"));
}

// Called from detectFirstTimeSetupState() on a provisioned device. Parses the
// owner's file first, so a damaged one is quarantined (and the marker armed)
// at boot rather than at the first failed login. The marker counts only while
// user 1 has no credential file: never prompt over one that exists.
static bool ownerCredentialSetupPending() {
  {
    PSRAM_JSON_DOC(probe);
    (void)loadUserSettings(1, probe);
  }
  const auto markerAuth = VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "setup.owner_cred_marker");
  if (!VFS::existsGuarded(PENDING_CRED_SETUP_FILE, markerAuth)) return false;
  if (VFS::existsGuarded(getUserSettingsPath(1).c_str(),
                         VFS::systemAuth(VFS::Scopes::USERS, "setup.owner_cred_check"))) {
    VFS::removeGuarded(PENDING_CRED_SETUP_FILE, markerAuth);  // stale: the owner has a login file again
    return false;
  }
  return true;
}

// G-38 owner recovery: users.json and every other file stay as they are; only
// user_settings/1.json is written, with a new password and the default theme
// (the quarantined copy holds the old preferences). Returns false on cancel or
// a failed save; the marker then stays and the next boot asks again.
static bool setOwnerCredentialAgain() {
  setFirstTimeSetupState(SETUP_IN_PROGRESS);

  broadcastOutput("");
  broadcastOutput("========================================");
  broadcastOutput("  OWNER LOGIN UNREADABLE - NEW PASSWORD");
  broadcastOutput("========================================");
  broadcastOutput("The owner account's login file could not be read and was moved aside.");
  broadcastOutput("Set a new owner password. Other accounts and settings are unchanged.");
  broadcastOutput("");
#if ENABLE_OLED_DISPLAY
  if (gOledRunning && oledConnected) {
    showOledMessage("Owner login lost\n\nSet a new\nowner password", false);
  }
#endif

  setSetupProgressStage(SETUP_PROMPT_PASSWORD);
  String hashedPassword;
  while (hashedPassword.length() == 0) {
    String p = "";
#if ENABLE_OLED_DISPLAY
    if (gOledRunning && oledConnected) {
      bool cancelled = false;
      p = getOledTextInput("Owner Password:", true, "", static_cast<int>(kPublicPasswordMaxLen), &cancelled, false);
      if (cancelled) return false;
    } else {
#endif
      broadcastOutput("Enter new owner password: ");
      p = waitForSerialInputBlocking();
#if ENABLE_OLED_DISPLAY
    }
#endif
    p.trim();
    if (!isValidPublicPassword(p)) {
      char msg[96];
      snprintf(msg, sizeof(msg), "Error: Owner password must be %u to %u characters",
               (unsigned)kPublicPasswordMinLen, (unsigned)kPublicPasswordMaxLen);
      broadcastOutput(msg);
      continue;
    }
    hashedPassword = hashUserPassword(p);
    if (hashedPassword.length() == 0) {
      broadcastOutput("Error: Failed to prepare owner password");
      return false;
    }
  }

  {
    PSRAM_JSON_DOC(record);
    record["schema"] = ConfigLoad::kStateSchema;
    record["theme"] = "light";
    record["password"] = hashedPassword;
    if (record.overflowed() || !saveUserSettings(1, record)) {
      broadcastOutput("Error: Failed to save the owner password");
      return false;
    }
  }
  // A leftover marker is harmless: ownerCredentialSetupPending drops it once
  // the owner has a credential file.
  VFS::removeGuarded(PENDING_CRED_SETUP_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "setup.owner_cred_marker"));
  bumpIdentityGeneration("user.owner_credential");
  logSystemEvent("SETUP", "owner password set again after its credential file was quarantined");
  setSetupProgressStage(SETUP_FINISHED);
  setFirstTimeSetupState(SETUP_NOT_NEEDED);
  broadcastOutput("Owner password set. Log in with it.");
  return true;
}

// Streamlined post-restore login setup. Runs when a cross-device (partial) restore
// left settings in place but no user credentials. Collects just username + password,
// creates the admin, and reboots into the (now fully configured) device. Returns
// false if the user backed out or creation failed, so the caller falls back to the
// normal setup menu. With ownerRecovery (G-38: users.json exists, the owner's
// credential was quarantined) it re-credentials the existing owner instead.
static bool runPostRestoreCredentialSetup(bool ownerRecovery = false) {
  if (ownerRecovery) return setOwnerCredentialAgain();
#if ENABLE_MIGRATION_TOOL
  setFirstTimeSetupState(SETUP_IN_PROGRESS);

  broadcastOutput("");
  broadcastOutput("========================================");
  broadcastOutput("  RESTORE COMPLETE - CREATE YOUR LOGIN");
  broadcastOutput("========================================");
  broadcastOutput("Your settings were restored from a backup.");
  broadcastOutput("This device needs its own admin login.");
  broadcastOutput("");
#if ENABLE_OLED_DISPLAY
  if (gOledRunning && oledConnected) {
    showOledMessage("Restore done!\n\nCreate your\nadmin login", false);
  }
#endif

  // Username (cancel/back -> fall back to the full setup menu)
  setSetupProgressStage(SETUP_PROMPT_USERNAME);
  String u = "";
  while (u.length() == 0) {
#if ENABLE_OLED_DISPLAY
    if (gOledRunning && oledConnected) {
      bool cancelled = false;
      u = getOledTextInput("Admin Username:", false, "", 32, &cancelled, false);
      if (cancelled) return false;
    } else {
#endif
      broadcastOutput("Enter admin username: ");
      u = waitForSerialInputBlocking();
#if ENABLE_OLED_DISPLAY
    }
#endif
    u.trim();
  }

  // Password
  setSetupProgressStage(SETUP_PROMPT_PASSWORD);
  String p = "";
  while (p.length() == 0) {
#if ENABLE_OLED_DISPLAY
    if (gOledRunning && oledConnected) {
      bool cancelled = false;
      p = getOledTextInput("Admin Password:", true, "", static_cast<int>(kPublicPasswordMaxLen), &cancelled, false);
      if (cancelled) return false;
    } else {
#endif
      broadcastOutput("Enter admin password: ");
      p = waitForSerialInputBlocking();
#if ENABLE_OLED_DISPLAY
    }
#endif
    p.trim();
  }

  // The restored settings are loaded; a backup without a device name is asked here.
  if (!SelfDevice::deviceNameSet()) {
    String name;
    if (!askSetupDeviceName(name)) return false;
    saveSetupDeviceName(name);
  }

  if (!createInitialAdminUser(u, p, /*useDarkTheme=*/false)) {
    broadcastOutput("Error: Could not create admin user. Falling back to full setup.");
    return false;
  }

  setSetupProgressStage(SETUP_FINISHED);
  setFirstTimeSetupState(SETUP_NOT_NEEDED);
  gFirstTimeSetupPerformed = true;  // suppress stale-cookie notice; WiFi connects next boot
  rebootWithMessage("Login created. Rebooting with your restored settings...");
  return true;  // unreached (rebootWithMessage restarts)
#else
  return false;
#endif  // ENABLE_MIGRATION_TOOL
}

// The credential-setup marker's two meanings. Returns true when setup is done
// for this boot and the caller must not show the full menu.
static bool runPendingCredentialSetup() {
  const auto markerAuth = VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "setup.restore.cred_marker");
  if (!VFS::existsGuarded(PENDING_CRED_SETUP_FILE, markerAuth)) return false;
  // G-38: with users.json present the marker is owner recovery. The full menu
  // never runs then: it would write a new users.json over the existing roster.
  if (VFS::existsGuarded(USERS_JSON_FILE, VFS::systemAuth(VFS::Scopes::USERS, "setup.detect"))) {
    if (!runPostRestoreCredentialSetup(/*ownerRecovery=*/true)) {
      broadcastOutput("Owner password not set. The next boot asks again.");
      setFirstTimeSetupState(SETUP_NOT_NEEDED);
    }
    return true;
  }
#if ENABLE_MIGRATION_TOOL
  // A cross-device (partial) restore writes settings but intentionally skips user
  // credentials, leaving users.json absent. Instead of the full Basic/Advanced/Import
  // menu, guide the user through creating just their admin login.
  // Clear the marker first so a power-cycle mid-flow falls back to the normal menu
  // (prevents a boot loop).
  VFS::removeGuarded(PENDING_CRED_SETUP_FILE, markerAuth);
  return runPostRestoreCredentialSetup();  // true is unreached (success reboots)
  // Backed out / failed -> the caller continues to the normal setup menu.
#else
  return false;
#endif
}

void firstTimeSetupIfNeeded() {
  // Check current state instead of filesystem
  if (gFirstTimeSetupState == SETUP_NOT_NEEDED) {
    return;  // Already configured
  }

  if (runPendingCredentialSetup()) return;

  // Outer restart loop — re-entered if user presses B / types 'back' during restore wait
  while (true) {

  bool goBack = false;

  // Update state for OLED animation
  setFirstTimeSetupState(SETUP_IN_PROGRESS);
  
  broadcastOutput("");
  broadcastOutput("FIRST-TIME SETUP");
  broadcastOutput("----------------");
  
  // ============================================================================
  // Setup Mode Selection: Basic vs Advanced vs Import from Backup
  // ============================================================================
  int setupMode = SETUP_MODE_BASIC;
  
#if ENABLE_OLED_DISPLAY
  // Use OLED selection if available
  if (gOledRunning && oledConnected) {
    getOledSetupModeSelection(setupMode);
  } else {
#endif
    // Serial-only mode selection
    broadcastOutput("");
    broadcastOutput("Select setup mode:");
    for (size_t i = 0; i < getSetupModeCount(); ++i) {
      const SetupModeOption* option = getSetupModeOption(i);
      char line[128];
      snprintf(line, sizeof(line), "  %u. %s - %s", (unsigned)i + 1, option->label, option->description);
      broadcastOutput(line);
    }
    char prompt[64];
    snprintf(prompt, sizeof(prompt), "Enter 1-%u (default: 1): ", (unsigned)getSetupModeCount());
    broadcastOutput(prompt);
    SetupMode selected = SETUP_MODE_BASIC;
    while (!parseSetupModeInput(waitForSerialInputBlocking(), selected)) {
      broadcastOutput("Choose one of the listed setup modes.");
    }
    setupMode = selected;
#if ENABLE_OLED_DISPLAY
  }
#endif

  // ============================================================================
  // Handle "Import from Backup" mode
  // ============================================================================
  if (setupMode == SETUP_MODE_IMPORT) {
    broadcastOutput("Import from Backup selected.");
    broadcastOutput("");

#if ENABLE_MIGRATION_TOOL && ENABLE_WIFI
    // Step 1: Collect WiFi credentials — reuse the same scan+select UI as the setup wizard
    broadcastOutput("WiFi is required for the Migration Tool to connect.");
    broadcastOutput("");

    String restoreSsid = "";
    String restorePass = "";
    bool wifiSelected = false;

    while (!wifiSelected) {
      // Network selection (scan + pick from list)
#if ENABLE_OLED_DISPLAY
      if (!getOledWifiSelection(restoreSsid)) {
        // User pressed B / cancelled — go back to setup mode selection
        goBack = true;
        break;
      }
#elif ENABLE_WIFI
      if (!serialWifiSelectionForRestore(restoreSsid)) {
        goBack = true;
        break;
      }
#else
      broadcastOutput("Error: WiFi not enabled in this build; cannot import from backup.");
      goBack = true;
      break;
#endif

      // Password entry (B goes back to network list)
      bool passwordCancelled = false;
#if ENABLE_OLED_DISPLAY
      if (gOledRunning && oledConnected) {
        restorePass = getOledTextInput("WiFi Password:", true, "", 64, &passwordCancelled);
      } else {
#endif
        broadcastOutput("Enter WiFi Password (blank for open, 'back' to re-select): ");
        restorePass = waitForSerialInputBlocking();
        restorePass.trim();
        if (restorePass.equalsIgnoreCase("back") || restorePass.equalsIgnoreCase("b")) {
          passwordCancelled = true;
        }
#if ENABLE_OLED_DISPLAY
      }
#endif

      if (passwordCancelled) {
        restoreSsid = "";
        restorePass = "";
        continue;  // Loop back to network selection
      }

      wifiSelected = true;
    }

    if (goBack) {
      continue;  // Restart outer setup loop
    }

    // Step 2: Save WiFi credentials and connect using the proven connection infrastructure
    broadcastOutput(String("Connecting to WiFi: ") + LogSafeText(restoreSsid).c_str());
#if ENABLE_OLED_DISPLAY
    showOledMessage((String("Connecting WiFi:\n") + LogSafeText(restoreSsid).c_str()).c_str(), false);
#endif

    const WifiNetworkSaveResult wifiSaved =
        saveSetupWifiNetwork(restoreSsid, restorePass);
    broadcastOutput(wifiNetworkSaveResultMessage(wifiSaved));
    if (wifiSaved != WifiNetworkSaveResult::Accepted) {
      broadcastOutput("Returning to setup mode selection.");
#if ENABLE_OLED_DISPLAY
      showOledMessage("WiFi save failed\nReturning to\nsetup menu", true);
#endif
      continue;
    }
    broadcastOutput(String("WiFi network: ") + LogSafeText(restoreSsid).c_str());

    // Use the project's standard WiFi connection (ESP-IDF API internally).
    // The wizard runs on the boot task, so a console keystroke may skip it.
    setupWifi(kWifiConnectHuntBudgetMs, WifiConnectOrigin::BOOT);

    if (WiFi.status() != WL_CONNECTED) {
      broadcastOutput("Error: Failed to connect to WiFi. Cannot use Import from Backup.");
      broadcastOutput("Falling back to Basic Setup.");
#if ENABLE_OLED_DISPLAY
      showOledMessage("WiFi connect\nfailed!\n\nFalling back to\nBasic Setup", true);
#endif
      setupMode = 0;
    } else {
      String ipStr = netLocalIpText();
      broadcastOutput("WiFi connected! IP: " + ipStr);

      // Step 3: Start the minimal restore-only HTTP server
      // This exposes ONLY /api/ping and /api/restore — no other pages are accessible.
      gAcceptingRestore = true;
      gRestoreComplete = false;
      startRestoreOnlyHttpServer();

      broadcastOutput("");
      broadcastOutput("========================================");
      broadcastOutput("  RESTORE MODE ACTIVE");
      broadcastOutput("========================================");
      broadcastOutput("");
      broadcastOutput("Device IP:    " + ipStr);
      broadcastOutput(String("Restore code: ") + migrationRestoreCode());
      broadcastOutput("");
      broadcastOutput("Enter both in the Migration Tool. The device takes a backup only");
      broadcastOutput("with this code. Type 'newcode' here for a new one.");
      broadcastOutput("");
      broadcastOutput("IMPORTANT: Do NOT connect to this device directly.");
      broadcastOutput("Instead, use the HardwareOne Migration Tool browser application");
      broadcastOutput("to send your .hwbackup file to this IP address.");
      broadcastOutput("");
      broadcastOutput("After the tool uploads the backup, confirm on this device");
      broadcastOutput("(OLED Yes/No, or type 'yes' / 'no' on serial) before files are written.");
      broadcastOutput("");
      broadcastOutput("Download Migration Tool:");
      broadcastOutput("  https://github.com/CadenGithubB/HardwareOne-Migration-Tool");
      broadcastOutput("");
      broadcastOutput("Press 'back' (serial) or B (gamepad) to return to setup menu.");
      broadcastOutput("========================================");
      broadcastOutput("");

#if ENABLE_OLED_DISPLAY
      // The full restore message doesn't fit the OLED (showOledMessage shows ~5
      // lines), so present it as flip-able pages — A = next, B = back. Serial
      // (above) shows the whole thing at once. Pages are rendered in the wait loop.
      String rtitles[3] = { "Restore Mode", "Code", "Get the Tool" };
      String rbodies[3];
      rbodies[0] = "Send a .hwbackup via Migration Tool, then confirm on OLED/serial.";
      rbodies[1] = "  " + ipStr + "\nCode " + migrationRestoreCode() +
                   "\n\nEnter both in the\nMigration Tool.";
      rbodies[2] = "github.com/\nCadenGithubB/\nHardwareOne-\nMigration-Tool";
      const int RPAGES = 3;
      int rpage = 0;
      int lastRpage = -1;
#endif

      // Step 5: Poll until restore completes or user presses B / types 'back'.
      // Upload only stages the backup; OLED/serial confirm applies it.
#if ENABLE_OLED_INPUT
      uint32_t lastBtnState = 0xFFFFFFFF;
      bool btnStateInit = false;
#endif
#if ENABLE_OLED_DISPLAY
      bool codeLockShown = false;
#endif
      while (!gRestoreComplete && !goBack) {
#if ENABLE_OLED_DISPLAY
        // Too many wrong codes closed the upload: say so where the code was.
        if (migrationRestoreCodeLocked() && !codeLockShown) {
          rbodies[1] = "Too many wrong\ncodes. Type\nnewcode on serial\nor press B.";
          rpage = 1;
          lastRpage = -1;
          codeLockShown = true;
        }
#endif
        if (migrationRestoreAwaitingConfirm()) {
          broadcastOutput("");
          // Provenance first, so a bundle raced in by someone else on the LAN
          // is visible before the operator accepts it.
          broadcastOutput("Backup staged " + migrationStagedSummary());
          broadcastOutput(migrationStagedCheckAdvice());
          broadcastOutput("Confirm to write files and reboot.");
#if ENABLE_OLED_DISPLAY
          // Default No — LAN upload alone must not apply. Serial y/n also works
          // inside getOledYesNoPrompt (OLED path listens to serial too).
          bool confirmed = getOledYesNoPrompt(migrationStagedOledPrompt().c_str(), false);
#else
          broadcastOutput("Type 'yes' to apply, or 'no' to discard: ");
          String line = waitForSerialInputBlocking();
          line.trim();
          line.toLowerCase();
          bool confirmed = (line == "y" || line == "yes");
#endif
          // A backup without a device name gets one before anything is written:
          // into its settings.json, or the device's own when it carries none.
          String restoreName;
          bool backupHasSettings = false;
          if (confirmed && !migrationStagedDeviceNameSet(&backupHasSettings)) {
            broadcastOutput("The backup has no device name.");
            if (!askSetupDeviceName(restoreName)) confirmed = false;
          }
          if (confirmed) {
            broadcastOutput("Applying restore...");
#if ENABLE_OLED_DISPLAY
            showOledMessage("Applying\nrestore...", false);
#endif
            const bool applied = applyStagedMigrationRestore(backupHasSettings ? restoreName.c_str() : nullptr);
            if (applied && !backupHasSettings && restoreName.length()) saveSetupDeviceName(restoreName);
            if (!applied) {
              broadcastOutput("Restore apply failed. Waiting for another backup...");
#if ENABLE_OLED_DISPLAY
              lastRpage = -1;  // force help page redraw
#endif
            }
          } else {
            discardStagedMigrationRestore();
            broadcastOutput("Restore discarded. Waiting for another backup...");
#if ENABLE_OLED_DISPLAY
            showOledMessage("Restore\ndiscarded", true);
            lastRpage = -1;
#endif
          }
          continue;
        }

#if ENABLE_OLED_DISPLAY
        // Render the current help page (only when it changes, to avoid flicker)
        if (rpage != lastRpage) {
          drawSetupInfoPage(rtitles[rpage].c_str(), rbodies[rpage].c_str(),
                            "Joy:flip B:back", rpage + 1, RPAGES);
          lastRpage = rpage;
        }
#endif
        delay(100);

        // Serial 'back' escape
        if (Serial.available()) {
          String line = Serial.readStringUntil('\n');
          line.trim();
          if (line.equalsIgnoreCase("back") || line.equalsIgnoreCase("cancel")) {
            goBack = true;
          } else if (line.equalsIgnoreCase("newcode")) {
            migrationNewRestoreCode();
            broadcastOutput(String("New restore code: ") + migrationRestoreCode());
#if ENABLE_OLED_DISPLAY
            rbodies[1] = "  " + ipStr + "\nCode " + migrationRestoreCode() +
                         "\n\nEnter both in the\nMigration Tool.";
            rpage = 1;
            lastRpage = -1;
            codeLockShown = false;
#endif
          }
        }

#if ENABLE_OLED_INPUT
#if ENABLE_OLED_DISPLAY
        // Joystick up/down flips the help pages — same control as the archetype cards.
        {
          JoystickNav nav = readWizardJoystickNav();
          if (nav.down)    { rpage = (rpage + 1) % RPAGES; }
          else if (nav.up) { rpage = (rpage + RPAGES - 1) % RPAGES; }
        }
#endif
        // Back actions can be short wheel gestures; consume the shared latch.
        if (!goBack) {
          const uint32_t newPressed = oledWizardButtonPresses(lastBtnState, btnStateInit);
          if (INPUT_CHECK(newPressed, INPUT_BUTTON_B)) goBack = true;
        }
#endif
      }

      // Gate 3: Stop the restore-only server entirely
      gAcceptingRestore = false;
      stopRestoreOnlyHttpServer();

      if (goBack) {
        broadcastOutput("");
        broadcastOutput("Returning to setup mode selection...");
#if ENABLE_OLED_DISPLAY
        showOledMessage("Returning to\nsetup menu...", false);
#endif
        continue;  // Restart outer while(true) loop
      }

      broadcastOutput("");
      broadcastOutput("Restore complete! Files written to device.");
      broadcastOutput("Rebooting to apply restored settings...");

      gFirstTimeSetupPerformed = true;
      setFirstTimeSetupState(SETUP_COMPLETE);
      rebootWithMessage("Rebooting with restored settings...");
      return;  // rebootWithMessage calls ESP.restart()
    }
#else
    broadcastOutput("Error: HTTP server or WiFi not enabled. Cannot use Import from Backup.");
    broadcastOutput("Falling back to Basic Setup.");
    setupMode = 0;
#endif
  }

  if (goBack) continue;  // Jump back to mode selection

  bool advancedSetup = (setupMode == SETUP_MODE_ADVANCED);

  // Basic (setupMode 0) -> Level 2: pick a deployment archetype, seed its bundle.
  // (Advanced runs the classic manual wizard; Import was handled above.)
  if (setupMode == SETUP_MODE_BASIC) {
    int archIdx = 0;
#if ENABLE_OLED_DISPLAY
    if (gOledRunning && oledConnected) {
      archIdx = getOledArchetypeSelection();   // index, or -1 = back
    } else {
#endif
      broadcastOutput("");
      broadcastOutput("What will you use this device for?");
      int avail[16];
      int navail = 0;
      for (size_t i = 0; i < setupArchetypesCount && navail < 16; i++) {
        if (!setupArchetypeAvailable(&setupArchetypes[i])) continue;  // hide uncompiled
        avail[navail++] = (int)i;
        char ln[176];
        snprintf(ln, sizeof(ln), "  %d. %s - %s", navail,
                 setupArchetypes[i].name, setupArchetypes[i].blurb);
        broadcastOutput(ln);
      }
      broadcastOutput("Enter a number, or 'b' to go back (default: 1): ");
      String ai = waitForSerialInputBlocking();
      ai.trim();
      if (ai.equalsIgnoreCase("b") || ai.equalsIgnoreCase("back")) {
        archIdx = -1;
      } else {
        int num = ai.toInt();
        archIdx = (navail > 0 && num >= 1 && num <= navail) ? avail[num - 1]
                                                            : (navail > 0 ? avail[0] : 0);
      }
#if ENABLE_OLED_DISPLAY
    }
#endif
    if (archIdx < 0) continue;  // back -> re-show the Basic/Advanced/Import menu
    int seeded = applyArchetypeSeed(&setupArchetypes[archIdx]);
    char msg[80];
    snprintf(msg, sizeof(msg), "%s selected (%d features pre-enabled).",
             setupArchetypes[archIdx].name, seeded);
    broadcastOutput(msg);
  } else {
    broadcastOutput("Advanced setup selected.");
  }
  broadcastOutput("");
  
  // Username stage ('b' on serial / B button on OLED goes back to the menu)
  setSetupProgressStage(SETUP_PROMPT_USERNAME);
  // A display build prints its prompt inside getOledTextInput, panel or not.
#if !ENABLE_OLED_DISPLAY
  if (!(gOledRunning && oledConnected)) {
    broadcastOutput("Enter admin username ('b' to go back): ");
  }
#endif
  String u = "";
  bool setupBack = false;
  while (u.length() == 0) {
#if ENABLE_OLED_DISPLAY
    bool cancelled = false;
    u = getOledTextInput("Admin Username:", false, "", 32, &cancelled, false);
    if (cancelled) { setupBack = true; break; }
#else
    u = waitForSerialInputBlocking();
    u.trim();
    if (u.equalsIgnoreCase("b") || u.equalsIgnoreCase("back")) { setupBack = true; break; }
#endif
    u.trim();
    if (u.length() == 0) {
      if (!(gOledRunning && oledConnected)) {
        broadcastOutput("Username cannot be blank ('b' to go back): ");
      }
#if ENABLE_OLED_DISPLAY
      showOledMessage("Username cannot\nbe blank!", true);
#endif
    }
  }
  if (setupBack) continue;  // back to the Basic/Advanced/Import menu

  // Password stage ('b' on serial / B button on OLED goes back to the menu)
  setSetupProgressStage(SETUP_PROMPT_PASSWORD);
  String p = "";
  setupBack = false;
  while (p.length() == 0) {
#if !ENABLE_OLED_DISPLAY
    if (!(gOledRunning && oledConnected)) {
      broadcastOutput("Enter admin password ('b' to go back): ");
    }
#endif
#if ENABLE_OLED_DISPLAY
    bool cancelled = false;
    p = getOledTextInput("Admin Password:", true, "", static_cast<int>(kPublicPasswordMaxLen), &cancelled, false);
    if (cancelled) { setupBack = true; break; }
#else
    p = waitForSerialInputBlocking();
    p.trim();
    if (p.equalsIgnoreCase("b") || p.equalsIgnoreCase("back")) { setupBack = true; break; }
#endif
    p.trim();
    if (p.length() == 0) {
      if (!(gOledRunning && oledConnected)) {
        broadcastOutput("Password cannot be blank ('b' to go back): ");
      }
#if ENABLE_OLED_DISPLAY
      showOledMessage("Password cannot\nbe blank!", true);
#endif
    }
  }
  if (setupBack) continue;  // back to the Basic/Advanced/Import menu

  // ============================================================================
  // Feature Configuration Wizard (Advanced mode only)
  // ============================================================================
  bool wifiConfigured = false;
  bool useDarkTheme = false;  // Theme preference (used when creating user settings)
  
  if (advancedSetup) {
    setSetupProgressStage(SETUP_PROMPT_HARDWARE);
    broadcastOutput("");
    broadcastOutput("Feature Configuration...");

    SetupWizardResult wizardResult = runAndApplyFeatureWizard();
    if (!wizardResult.applied) {
      // Cancelled, Back off the first page, or the save was refused: the wizard
      // already said which. Offer the menu again instead of finishing Advanced
      // setup with defaults the user never accepted.
      continue;  // back to the Basic/Advanced/Import menu
    }
    wifiConfigured = wizardResult.wifiConfigured && wizardResult.wifiSsid.length() > 0;
  } else {
    // Basic setup - use sensible defaults
    broadcastOutput("");
    broadcastOutput("Using default settings (Basic mode)");
    gSettings.httpAutoStart = true;
  }

  // Device name: Basic always asks; Advanced asks when its wizard left none
  // (the ESP-NOW page and the System page's row both set it). 'b' goes back
  // to the menu. ESP-NOW refuses to start at boot without a stored name.
  if (!advancedSetup || !SelfDevice::deviceNameSet()) {
    String name;
    if (!askSetupDeviceName(name)) continue;  // back to the Basic/Advanced/Import menu
    saveSetupDeviceName(name);
  }

  // ============================================================================
  // Theme (both Basic and Advanced modes)
  // ============================================================================

#if ENABLE_HTTP_SERVER
  // Theme preference (for web UI only — skipped if web server is disabled)
  broadcastOutput("");
  broadcastOutput("========================================");
  broadcastOutput("       WEB UI THEME");
  broadcastOutput("========================================");
  broadcastOutput(" 1. Light (default)");
  broadcastOutput(" 2. Dark");
  broadcastOutput("----------------------------------------");
  broadcastOutput("Enter 1 or 2: ");
  String themeInput = "";
#if ENABLE_OLED_DISPLAY
  bool darkSelected = false;
  if (gOledRunning && oledConnected && getOledThemeSelection(darkSelected)) {
    themeInput = darkSelected ? "2" : "1";
  } else {
    themeInput = waitForSerialInputBlocking();
  }
#else
  themeInput = waitForSerialInputBlocking();
#endif
  themeInput.trim();
  useDarkTheme = (themeInput == "2" || themeInput.equalsIgnoreCase("dark"));
  broadcastOutput(useDarkTheme ? "Theme set to: Dark" : "Theme set to: Light");
#endif // ENABLE_HTTP_SERVER
  
  // WiFi credentials are saved inside runAndApplyFeatureWizard() when configured.
  // When not configured, ensure auto-reconnect is off so the device doesn't
  // attempt to connect with no stored credentials.
  if (!wifiConfigured) {
    gSettings.wifiAutoStart = false;
    broadcastOutput("WiFi setup skipped");
  }
  
  // Check if I2C was disabled via wizard
  bool i2cDisabledByUser = !gSettings.i2cEnabled;
  
  // Saving configuration stage
  setSetupProgressStage(SETUP_SAVING_CONFIG);
  broadcastOutput("Saving configuration...");

  // Setup never finishes without a device name.
  if (!SelfDevice::deviceNameSet()) {
    broadcastOutput("Error: No device name is set. Returning to setup menu.");
    continue;
  }

  if (!createInitialAdminUser(u, p, useDarkTheme)) {
    broadcastOutput("Error: Could not create admin user. Returning to setup menu.");
    continue;
  }

  // Create automations.json (empty) on first-time setup
 #if ENABLE_AUTOMATION
  if (!VFS::existsGuarded(AUTOMATIONS_JSON_FILE, VFS::systemAuth(VFS::Scopes::SYSTEM_STATE, "setup.automations.init"))) {
    String a = automationsEmptyStoreJson();
    if (!writeAutomationsJsonAtomic(a)) {
      broadcastOutput("Error: Failed to write automations.json");
    } else {
      broadcastOutput("Created " HW1_AUTOMATIONS_JSON_PATH);
    }
  }
 #endif

  // Setup complete!
  setSetupProgressStage(SETUP_FINISHED);
  setFirstTimeSetupState(SETUP_NOT_NEEDED);  // Back to normal state
  gFirstTimeSetupPerformed = true;  // Suppress stale-cookie "device restarted" message on fresh setup
  
  broadcastOutput("");
  broadcastOutput("FIRST-TIME SETUP COMPLETE!");
  
  // Always save settings after wizard completes
  
  // Debug: Print sensor auto-start values before saving
  INFO_SYSTEMF("[FTS] Before save: i2cBus=%d", gSettings.i2cEnabled ? 1 : 0);
  INFO_SYSTEMF("[FTS] Sensors: thermal=%d tof=%d imu=%d gps=%d fmradio=%d apds=%d gamepad=%d rtc=%d presence=%d",
                gSettings.thermalAutoStart ? 1 : 0,
                gSettings.tofAutoStart ? 1 : 0,
                gSettings.imuAutoStart ? 1 : 0,
                gSettings.gpsAutoStart ? 1 : 0,
                gSettings.fmRadioAutoStart ? 1 : 0,
                gSettings.apdsAutoStart ? 1 : 0,
                gSettings.inputAutoStart ? 1 : 0,
                gSettings.rtcAutoStart ? 1 : 0,
                gSettings.presenceAutoStart ? 1 : 0);
  
  if (!requestSettingsPersist()) {
    // The refused save retained its background retry; tell the operator the
    // wizard's choices are not on disk yet instead of implying they are.
    WARN_SYSTEMF("[FTS] settings not persisted now; the settings writer retries");
    broadcastOutput("Warning: settings could not be saved yet; a retry is scheduled.");
  }
  applySettings();  // Apply log level and other debug settings immediately

  // Connect WiFi and check for an NTP reply before any potential reboot.
  // WiFi was already initialized for network scanning during setup.
  // This ensures user creation timestamps are resolved to real dates
  // even when the setup wizard triggers a reboot (I2C/OLED/gamepad).
  if (wifiConfigured) {
    broadcastOutput("Connecting WiFi and checking for an NTP reply before setup finishes...");
    // Handles WiFi connect + NTP sync + timestamp resolution. The wizard runs
    // on the boot task, so a console keystroke may skip the connect.
#if ENABLE_WIFI
    connectToBestWifiNetwork(kWifiConnectHuntBudgetMs, WifiConnectOrigin::BOOT);
#else
    connectToBestWifiNetwork();
#endif
  }

  // If user disabled I2C, reboot so it takes effect from boot
  if (i2cDisabledByUser) {
    noteNtpStateBeforeSetupReboot();
    // Clear the OLED before reboot so the previous setup text doesn't remain
    // visible on the next boot when OLED init is skipped.
    rebootWithMessage("Rebooting to apply I2C disabled setting...");
    // Will not return - device reboots
  }
  
  // OLED and gamepad are always started during first time setup if hardware is
  // detected (OLED for boot animation, gamepad for menu navigation). If the
  // user did not select them, reboot so the next boot starts clean — stopping
  // them in-place would fragment the heap; a reboot is cheaper.
  // Also reboot if user turned the OLED on at boot but it's not connected
  // (wasn't initialized during setup because settings weren't loaded yet).
  bool needsRebootForHardware = false;
#if ENABLE_OLED_DISPLAY
  if (oledConnected && !gSettings.oledAutoStart) {
    needsRebootForHardware = true;
  }
  if (!oledConnected && gSettings.oledAutoStart) {
    needsRebootForHardware = true;
  }
#endif
#if ENABLE_OLED_INPUT
  if (gInputRunning && !gSettings.inputAutoStart) {
    needsRebootForHardware = true;
  }
#endif

  if (needsRebootForHardware) {
    noteNtpStateBeforeSetupReboot();
    rebootWithMessage("Rebooting to apply hardware settings...");
    // Will not return - device reboots
  }

  broadcastOutput("");

  break;  // Setup completed normally — exit the restart loop
  } // end while(true) restart loop
}
