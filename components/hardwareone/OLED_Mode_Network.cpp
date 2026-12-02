// OLED_Mode_Network.cpp — Network / Mesh / Web / ESP-NOW / Remote-Sensors modes
//
// This file registers the following OLED modes:
//   OLED_NETWORK_INFO       — WiFi menu (scrollable, Power-style; owns the Add-WiFi
//                             keyboard flow)
//   OLED_NETWORK_STATUS     — WiFi status detail (pushed sub-mode, read-only)
//   OLED_NETWORK_WIFI_LIST / _REMOVE / _SCAN — saved-network and scan pickers
//   OLED_MESH_STATUS        — Mesh role + peer count (read-only)
//   OLED_WEB_STATS          — Web menu (server, Auto Start, HTTPS); OLED_WEB_STATUS detail
//   OLED_ESPNOW             — ESP-NOW peer/state UI (delegates to OLED_ESPNow)
//   OLED_REMOTE_SENSORS     — Bonded device sensor data (scrollable)
//
// Standards followed (matches OLED_Mode_Power.cpp / OLED_Mode_SetPattern.cpp):
//   • Every scrollable list uses OledScrollState — no hand-rolled selection ints,
//     no "---" placeholder hacks, no render-time state mutation.
//   • Sub-screens are real OLED enum values entered via requestOledMode(); B back
//     pops via the global mode stack. No gShowing* flag soup.
//   • Keyboard flow follows the codebase-wide overlay pattern: input is intercepted
//     centrally by processOledInput() when oledKeyboardIsActive(); each frame the
//     mode polls oledKeyboardIsCompleted()/IsCancelled() to advance its state
//     machine. The active mode's display func short-circuits to oledKeyboardDisplay
//     while the keyboard is up (the "defensive curtain").

#include "OLED_Display.h"
#include "System_BuildConfig.h"

#if ENABLE_OLED_DISPLAY

#include <Adafruit_SSD1306.h>
#include "OLED_Utils.h"
#include "HAL_Input.h"
#include "System_MemUtil.h"
#include "System_Settings.h"
#include "System_Utils.h"
#include "System_User.h"
#include "i2csensor_ano_encoder.h" // ANO_BTN_* bit defines (live outside the
                                   // ENABLE_ANO_ENCODER guard) — the master decodes a
                                   // remote peer's ANO input regardless of its own input HW
#include <math.h>                  // cosf/sinf for the remote ANO rotary dial
#include "System_I2C.h"            // OLED_TRANSACTION (i2cDeviceTransactionVoid)
#include "System_WiFi.h"           // ensureWiFiInitialized, scan operations
#include "network/wifi/System_WiFiNetworks.h"   // credential-free saved-network snapshots
#include "OLED_UI.h"               // oledToastShow — Add-WiFi refusals and replies
#include "OLED_SettingsEditor.h"   // openSettingsEditorForModule — WiFi and Web settings rows
#include "OLED_ESPNow.h"
#include "System_ESPNow.h"
#include "System_SensorJsonKeys.h"   // the senders' key names (displayRemoteSensors reads them)
#include "WebServer_Server.h"

#include "System_Net.h"

void oledCommandHoldInput();  // OLED_Utils.cpp: the global SELECT waits for the reply
#if ENABLE_WIFI
#include <WiFi.h>
#endif

#if ENABLE_ESPNOW
#include "System_ESPNow.h"
#include <esp_wifi.h>
#endif

// ============================================================================
// Two-phase network render data
// ============================================================================
// Gathered in prepareNetworkData() OUTSIDE the I2C transaction (so WiFi API
// calls don't block the gamepad), then read by the OLED_NETWORK_INFO main
// menu and the OLED_NETWORK_STATUS detail screen.

struct NetworkRenderData {
  bool wifiConnected;  // CONNECTION axis: associated to an AP
  bool radioOn;        // RADIO axis: powered up at all (WiFi or ESP-NOW)
  char ssid[16];
  char ip[16];
  char gateway[16];
  char mac[18];
  int rssi;
  int channel;
  bool valid;
};
static NetworkRenderData sNetworkRenderData = {};

void prepareNetworkData() {
#if ENABLE_WIFI
  // Runs every frame. SSID and RSSI each query the driver, an RPC to the C6 on
  // the P4, so refresh them once a second, and at once on a new association.
  static uint32_t sDetailsStamp = 0;
  const bool detailsDue = everyMs(&sDetailsStamp, 1000);
  const bool wasConnected = sNetworkRenderData.wifiConnected;
  sNetworkRenderData.wifiConnected = wifiStaJoined();
  sNetworkRenderData.radioOn = wifiRadioDisplayOn();

  if (sNetworkRenderData.wifiConnected && (detailsDue || !wasConnected)) {
    String ssid = wifiStaSsid();
    if (ssid.length() > 15) ssid = ssid.substring(0, 15);
    strncpy(sNetworkRenderData.ssid, ssid.c_str(), 15);
    sNetworkRenderData.ssid[15] = '\0';

    String ip = netLocalIpText();
    strncpy(sNetworkRenderData.ip, ip.c_str(), 15);
    sNetworkRenderData.ip[15] = '\0';

    sNetworkRenderData.rssi = wifiStaRssi();

    String gateway = netGatewayIpText();
    strncpy(sNetworkRenderData.gateway, gateway.c_str(), 15);
    sNetworkRenderData.gateway[15] = '\0';
    sNetworkRenderData.channel = wifiStaChannel();
  }
  if (sNetworkRenderData.radioOn && (detailsDue || sNetworkRenderData.mac[0] == '\0')) {
    String mac = wifiStaMacText();
    strncpy(sNetworkRenderData.mac, mac.c_str(), 17);
    sNetworkRenderData.mac[17] = '\0';
  }
  sNetworkRenderData.valid = true;
#else
  sNetworkRenderData.wifiConnected = false;
  sNetworkRenderData.radioOn = false;
  sNetworkRenderData.valid = true;
#endif
}

// ============================================================================
// OLED_NETWORK_INFO — WiFi menu (Power-style OledScrollState)
// ============================================================================
// The glasses' WiFi page in the same order (G2_Page_Network.cpp showWifiMenu):
// radio, connect or disconnect, status, scan, saved networks, Auto Start; plus
// the add and remove pickers and the module settings. The web server moved to
// the Web menu. Rows rebuild every frame from current state; each carries a
// NetworkMainAction in a parallel array so input dispatches without re-parsing.

enum NetworkMainAction {
  NET_ACT_RADIO,
  NET_ACT_CONNECT_BEST,
  NET_ACT_DISCONNECT,
  NET_ACT_VIEW_STATUS,
  NET_ACT_SCAN,
  NET_ACT_SAVED,
  NET_ACT_ADD,
  NET_ACT_REMOVE,
  NET_ACT_AUTO_START,
  NET_ACT_SETTINGS,
};

EXT_RAM_BSS_ATTR static OledScrollState sNetworkMainScroll;
EXT_RAM_BSS_ATTR static NetworkMainAction sNetworkMainActions[OLED_SCROLL_MAX_ITEMS];
static bool sNetworkMainInitialized = false;

// Defined with the Add-WiFi flow and the scan picker below; Add Network and
// Scan Networks start them from this menu.
static bool wifiAddKeyboardTick(bool* handled);
static void startWifiAddSsid();
static void startWifiScan();

static void initNetworkMainScroll() {
  if (sNetworkMainInitialized) return;
  // One status line above the list, as on the Power menu.
  const int visible = (OLED_CONTENT_HEIGHT - 8) / 8;
  oledScrollInit(&sNetworkMainScroll, nullptr, visible > 0 ? visible : 1);
  sNetworkMainInitialized = true;
}

static void populateNetworkMainMenu() {
  initNetworkMainScroll();
  oledScrollClearKeepSelection(&sNetworkMainScroll);

  auto addAction = [&](const char* label, NetworkMainAction act) {
    if (oledScrollAddItem(&sNetworkMainScroll, label)) {
      int idx = sNetworkMainScroll.itemCount - 1;
      if (idx >= 0 && idx < (int)(sizeof(sNetworkMainActions) / sizeof(sNetworkMainActions[0]))) {
        sNetworkMainActions[idx] = act;
      }
    }
  };

#if ENABLE_WIFI
  addAction(sNetworkRenderData.radioOn ? "Radio: ON" : "Radio: OFF", NET_ACT_RADIO);
  if (sNetworkRenderData.wifiConnected) addAction("Disconnect", NET_ACT_DISCONNECT);
  else addAction("Connect", NET_ACT_CONNECT_BEST);
  addAction("Status", NET_ACT_VIEW_STATUS);
  addAction("Scan Networks", NET_ACT_SCAN);
  addAction("Saved Networks", NET_ACT_SAVED);
  addAction("Add Network", NET_ACT_ADD);
  addAction("Remove Network", NET_ACT_REMOVE);
  addAction(gSettings.wifiAutoStart ? "Auto Start: ON" : "Auto Start: OFF", NET_ACT_AUTO_START);
  addAction("Settings", NET_ACT_SETTINGS);
#endif

  // Cursor preserved across the rebuild; clamp in case an item disappeared.
  oledScrollClampSelection(&sNetworkMainScroll);
}

// Render the WiFi menu from pre-gathered data (called INSIDE I2C transaction)
void displayNetworkInfoRendered() {
  if (!oledDisplay || !oledConnected) return;

  // Add Network's keyboard flow runs inside this mode.
  if (oledKeyboardDrawIfActive(oledDisplay)) return;

  if (!sNetworkRenderData.valid) {
    oledDisplay->setTextSize(1);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println("Network data");
    oledDisplay->println("unavailable");
    return;
  }

  populateNetworkMainMenu();

  oledDisplay->setTextSize(1);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);

#if ENABLE_WIFI
  // Status line: the network and its signal, or which axis is down (radio
  // power vs connection; "No WiFi" is a radio up for ESP-NOW only).
  if (sNetworkRenderData.wifiConnected) {
    char rssi[12];
    snprintf(rssi, sizeof(rssi), "%ddBm", sNetworkRenderData.rssi);
    const int room = oledCols() - 1 - (int)strlen(rssi);
    char line[24];
    snprintf(line, sizeof(line), "%.*s %s", room > 0 ? room : 0,
             sNetworkRenderData.ssid, rssi);
    oledDisplay->print(line);
  } else {
    oledDisplay->print(sNetworkRenderData.radioOn ? "No WiFi" : "Radio off");
  }
  oledScrollRenderSimple(oledDisplay, &sNetworkMainScroll, true, OLED_CONTENT_START_Y + 8);
#else
  oledDisplay->println("WiFi: Disabled");
  oledDisplay->println();
  oledDisplay->println("Compile with");
  oledDisplay->println("ENABLE_WIFI=1");
#endif
}

// The radio carries WiFi and ESP-NOW, so turning it off asks first. Network
// actions run in the background (executeOledCommand), which toasts the
// outcome; the rows then show the new state.
static void radioOffConfirmed(void* userData) {
  (void)userData;
  executeOledCommand("radiopower off");
}

static bool networkMainInputHandler(int /*deltaX*/, int /*deltaY*/, uint32_t newlyPressed) {
  if (oledGuestBlocksMutate()) return true;
  // Add Network's keyboard flow owns input while it is up.
  bool kbHandled;
  if (wifiAddKeyboardTick(&kbHandled)) return kbHandled;

  initNetworkMainScroll();
  if (oledScrollHandleNav(&sNetworkMainScroll)) return true;

  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    int idx = sNetworkMainScroll.selectedIndex;
    if (idx < 0 || idx >= sNetworkMainScroll.itemCount) return true;
    switch (sNetworkMainActions[idx]) {
      case NET_ACT_RADIO:
        if (sNetworkRenderData.radioOn) {
          oledConfirmRequest("Turn radio off?", "Stops WiFi + ESP-NOW", radioOffConfirmed,
                             nullptr, false);
        } else {
          executeOledCommand("radiopower on");
        }
        break;
      case NET_ACT_CONNECT_BEST:
        executeOledCommand("openwifi --best");
        break;
      case NET_ACT_DISCONNECT:
        // Drop the AP but keep the radio (and the web server) up.
        executeOledCommand("wifidisconnect");
        break;
      case NET_ACT_VIEW_STATUS:
        requestOledMode(OLED_NETWORK_STATUS, "network.status");
        break;
      case NET_ACT_SCAN:
        startWifiScan();
        break;
      case NET_ACT_SAVED:
        requestOledMode(OLED_NETWORK_WIFI_LIST, "network.wifi.list");
        break;
      case NET_ACT_ADD:
        startWifiAddSsid();
        break;
      case NET_ACT_REMOVE:
        requestOledMode(OLED_NETWORK_WIFI_REMOVE, "network.wifi.remove");
        break;
      case NET_ACT_AUTO_START:
        executeOledCommand(gSettings.wifiAutoStart ? "wifiautostart 0" : "wifiautostart 1");
        break;
      case NET_ACT_SETTINGS:
        if (openSettingsEditorForModule("wifi")) {
          requestOledMode(OLED_SETTINGS, "network.settings");
        }
        break;
    }
    return true;
  }

  // B: return false so the global handler calls oledMenuBack() (Power pattern).
  return false;
}

// ============================================================================
// OLED_NETWORK_STATUS — WiFi status detail (pushed sub-mode, read-only)
// ============================================================================
// The glasses' WiFi Status page. More lines than the 128x64 panel shows, so the
// lines live in an OledScrollState drawn without a cursor; up/down move the
// window a line at a time.

EXT_RAM_BSS_ATTR static OledScrollState sNetStatusScroll;
EXT_RAM_BSS_ATTR static char sNetStatusLines[8][24];
static bool sNetStatusInitialized = false;

static void displayNetworkStatusRendered() {
  if (!oledDisplay || !oledConnected) return;

  oledDisplay->setTextSize(1);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);

  if (!sNetworkRenderData.valid) {
    oledDisplay->println("Status data");
    oledDisplay->println("unavailable");
    return;
  }

#if ENABLE_WIFI
  if (!sNetStatusInitialized) {
    const int visible = OLED_CONTENT_HEIGHT / 8;
    oledScrollInit(&sNetStatusScroll, nullptr, visible > 0 ? visible : 1);
    sNetStatusInitialized = true;
  }
  oledScrollClearKeepSelection(&sNetStatusScroll);
  int n = 0;
  auto line = [&](const char* text) {
    if (n >= (int)(sizeof(sNetStatusLines) / sizeof(sNetStatusLines[0]))) return;
    snprintf(sNetStatusLines[n], sizeof(sNetStatusLines[n]), "%s", text);
    oledScrollAddItem(&sNetStatusScroll, sNetStatusLines[n], nullptr, false);
    ++n;
  };
  char buf[24];
  // Two separate axes: RADIO power, then WiFi CONNECTION.
  line(sNetworkRenderData.radioOn ? "Radio: ON" : "Radio: OFF");
  line(sNetworkRenderData.wifiConnected ? "State: connected" : "State: offline");
  if (sNetworkRenderData.wifiConnected) {
    snprintf(buf, sizeof(buf), "SSID: %s", sNetworkRenderData.ssid); line(buf);
    snprintf(buf, sizeof(buf), "IP: %s", sNetworkRenderData.ip); line(buf);
    snprintf(buf, sizeof(buf), "GW: %s", sNetworkRenderData.gateway); line(buf);
    snprintf(buf, sizeof(buf), "RSSI: %ddBm ch%d", sNetworkRenderData.rssi,
             sNetworkRenderData.channel);
    line(buf);
  }
  if (sNetworkRenderData.mac[0]) {
    snprintf(buf, sizeof(buf), "MAC %s", sNetworkRenderData.mac); line(buf);
  }
  oledScrollClampSelection(&sNetStatusScroll);
  oledScrollRenderSimple(oledDisplay, &sNetStatusScroll, /*showSelection=*/false);
#else
  oledDisplay->println("WiFi: Disabled");
#endif
}

// Up/down move the window; B falls through to the global oledMenuBack() pop.
static bool networkStatusInputHandler(int /*deltaX*/, int /*deltaY*/, uint32_t /*newlyPressed*/) {
  if (!sNetStatusInitialized) return false;
  const int maxTop = sNetStatusScroll.itemCount > sNetStatusScroll.visibleLines
                     ? sNetStatusScroll.itemCount - sNetStatusScroll.visibleLines : 0;
  int top = sNetStatusScroll.scrollOffset;
  if (gNavEvents.up && top > 0) --top;
  else if (gNavEvents.down && top < maxTop) ++top;
  else return false;
  sNetStatusScroll.scrollOffset = top;
  sNetStatusScroll.selectedIndex = top;
  return true;
}

// ============================================================================
// Add-WiFi keyboard flow, saved-network and scan pickers
// ============================================================================
// "Add Network" (WiFi menu) and a scan pick launch a multi-step keyboard flow,
// mirroring OLED_Mode_SetPattern.cpp: one step enum + one sKeyboardActive
// bool. The central input pump owns input while the keyboard is up; the mode
// that started it polls completion per frame to advance SSID → PASS → submit.

enum WifiAddStep {
  WIFI_ADD_NONE,
  WIFI_ADD_SSID,
  WIFI_ADD_PASS,
};

static WifiAddStep sWifiAddStep = WIFI_ADD_NONE;
static bool sWifiKeyboardActive = false;
static bool sWifiAddConnectAfter = false;   // true when password flow began from a scan pick
static String sWifiAddSsid = "";
static String sWifiAddPass = "";
static TransportSessionEpoch sWifiAddEpoch = kNoTransportSessionEpoch;
// wifiadd (its line carries the passphrase) or its chained connect is running:
// the Add-WiFi screens hold input until the last reply.
static bool sWifiAddWaiting = false;

// Saved-networks picker (shared by the List + Remove sub-modes) and scan-results
// picker. Both are plain OledScrollState lists rendered the SAME way as this menu
// and the Power submenus (oledScrollRenderSimple) — no separate popup mechanism.
EXT_RAM_BSS_ATTR static OledScrollState sSavedNetScroll;
static bool sSavedNetInitialized = false;
EXT_RAM_BSS_ATTR static WifiNetworkSnapshot sSavedNetSnapshot;  // PSRAM: presentation copy, no credentials
static bool sSavedNetSnapshotValid = false;
EXT_RAM_BSS_ATTR static OledScrollState sWifiScanScroll;
static bool sWifiScanInitialized = false;

// Scan results: bare SSID (for connect/add) + display label with signal bars.
// Kept in stable storage because OledScrollState items store pointers, not copies.
EXT_RAM_BSS_ATTR static char sWifiScanSsids[16][33];
EXT_RAM_BSS_ATTR static char sWifiScanLabels[16][40];
EXT_RAM_BSS_ATTR static char sWifiScanFailure[40];
static int  sWifiScanCount = 0;

// Pending removal identity + confirm-prompt buffer. oledConfirmRequest stores the
// prompt as a const char* pointer (it does NOT copy), so the buffer must persist.
static uint32_t sPendingRemoveId = 0;
static char   sRemovePromptBuf[40];

static void startWifiAddSsid() {
  String sessionUser;
  bool sessionAuthed = false;
  sWifiAddEpoch = localDisplayTransportSessionSnapshot(sessionUser, sessionAuthed);
  secureClearString(sessionUser);
  (void)sessionAuthed;  // AuthBypass also owns a real policy-scoped epoch.
  sWifiAddStep = WIFI_ADD_SSID;
  sWifiAddConnectAfter = false;  // manual Add = save only (unchanged behavior)
  secureClearString(sWifiAddSsid);
  secureClearString(sWifiAddPass);
  oledKeyboardInit("Enter SSID:", "", OLED_KEYBOARD_MAX_LENGTH,
                   OledKeyboardDictationPolicy::ALLOW_PLAINTEXT);
  sWifiKeyboardActive = true;
}

static void startWifiAddPass() {
  sWifiAddStep = WIFI_ADD_PASS;
  oledKeyboardInit("Enter Password:", "", OLED_KEYBOARD_MAX_LENGTH,
                   OledKeyboardDictationPolicy::DENY, /*masked=*/true);
  sWifiKeyboardActive = true;
}

// Ends the flow. A command's done uses this one: the flow's keyboard closed
// when it completed, and the keyboard may now be another screen's.
static void wifiAddClear() {
  sWifiAddStep = WIFI_ADD_NONE;
  sWifiKeyboardActive = false;
  sWifiAddConnectAfter = false;
  sWifiAddWaiting = false;
  secureClearString(sWifiAddSsid);
  secureClearString(sWifiAddPass);
  sWifiAddEpoch = kNoTransportSessionEpoch;
}

static void wifiAddReset() {
  wifiAddClear();
  oledKeyboardReset();
}

static void wifiAddShowOutcome(bool ok, const char* toast) {
  oledToastShow(toast, ok ? 2500 : oled_message::kErrorDurationMs,
                ok ? OledUiIcon::SUCCESS : OledUiIcon::ERROR);
}

// Display task, when `openwifi --best` ends. A reply for a replaced session
// shows nothing; that session's reset already ended the flow.
static void wifiAddConnectDone(bool ok, const char* reply, const void* /*context*/) {
  sWifiAddWaiting = false;
  if (!reply) return;
  char toast[oled_message::kMessageBytes] = {};
  oledCommandReplyText(ok, reply, "Connected", "Connect failed", toast, sizeof(toast));
  wifiAddClear();
  wifiAddShowOutcome(ok, toast);
}

// Display task, when `wifiadd` ends; a scan pick then connects.
static void wifiAddSavedDone(bool ok, const char* reply, const void* /*context*/) {
  sWifiAddWaiting = false;
  if (!reply) return;
  // The owner's reply becomes the toast text (OLED_Utils mapping).
  char toast[oled_message::kMessageBytes] = {};
  oledCommandReplyText(ok, reply, "Network saved", "Add failed", toast, sizeof(toast));
  if (ok && sWifiAddConnectAfter &&
      oledRunCommandAsyncForSession("openwifi --best", sWifiAddEpoch, wifiAddConnectDone,
                                    nullptr, /*quietRefusal=*/true)) {
    sWifiAddWaiting = true;
    oledCommandHoldInput();
    return;
  }
  wifiAddClear();
  wifiAddShowOutcome(ok, toast);
}

void oledNetworkModeResetSessionState() {
  wifiAddReset();
  sPendingRemoveId = 0;
  if (sSavedNetInitialized) oledScrollClearKeepSelection(&sSavedNetScroll);
  sSavedNetSnapshot = WifiNetworkSnapshot{};
  sSavedNetSnapshotValid = false;
  memset(sRemovePromptBuf, 0, sizeof(sRemovePromptBuf));
}

// The saved-network owner decides what a field cannot carry on the wifiadd
// line (a `"`, a control character: wifiNetworkFieldProblem) and writes that
// line (wifiAddCommandLine); the form refuses such a field before any line is
// built and only words the refusal. Returns the toast text, else nullptr.
static const char* wifiAddFieldRefusal(WifiFieldProblem problem) {
  switch (problem) {
    case WifiFieldProblem::Quote: return "Quote not allowed";
    case WifiFieldProblem::ControlCharacter: return "Invalid character";
    default: return nullptr;
  }
}

// Pre-fill the SSID from a scan pick and jump straight to password entry. A
// scanned SSID the command line cannot carry is refused before the keyboard.
static void startWifiAddFromScan(const char* ssid) {
  const char* refusal = wifiAddFieldRefusal(wifiNetworkFieldProblem(ssid));
  if (refusal) {
    oledToastShow(refusal, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
    return;
  }
  String sessionUser;
  bool sessionAuthed = false;
  sWifiAddEpoch = localDisplayTransportSessionSnapshot(sessionUser, sessionAuthed);
  secureClearString(sessionUser);
  (void)sessionAuthed;  // AuthBypass also owns a real policy-scoped epoch.
  sWifiAddStep = WIFI_ADD_PASS;
  sWifiAddConnectAfter = true;   // scan pick = save AND connect
  sWifiAddSsid = String(ssid);
  secureClearString(sWifiAddPass);
  oledKeyboardInit("Enter Password:", "", OLED_KEYBOARD_MAX_LENGTH,
                   OledKeyboardDictationPolicy::DENY, /*masked=*/true);
  sWifiKeyboardActive = true;
}

// Drive the Add-WiFi keyboard state machine. Shared by manual "Add Network" and
// the scan-pick flow. Returns true if the keyboard flow is active (caller should
// `return *handled`); false if no flow is active (caller continues normally).
static bool wifiAddKeyboardTick(bool* handled) {
  if (sWifiAddWaiting) {
    *handled = true;
    return true;
  }
  if (!sWifiKeyboardActive) return false;
  *handled = false;
  if (oledKeyboardIsCompleted()) {
    const TransportSessionEpoch sessionEpoch = sWifiAddEpoch;
    if (!transportSessionEpochIsLive(
            SOURCE_LOCAL_DISPLAY, sessionEpoch)) {
      wifiAddReset();
      *handled = true;
      return true;
    }
    String text = String(oledKeyboardGetText());
    oledKeyboardReset();
    sWifiKeyboardActive = false;
    if (sWifiAddStep == WIFI_ADD_SSID) {
      const char* refusal = wifiAddFieldRefusal(wifiNetworkFieldProblem(text.c_str()));
      if (refusal) {
        wifiAddReset();
        oledToastShow(refusal, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      } else {
        sWifiAddSsid = text;
        startWifiAddPass();
      }
    } else if (sWifiAddStep == WIFI_ADD_PASS) {
      sWifiAddPass = text;
      secureClearString(text);
      // Structured add: the owner writes the line (no priority or hidden
      // flag, as the form always sent) or refuses a field it cannot carry.
      String command;
      const char* refusal = wifiAddFieldRefusal(wifiAddCommandLine(
          sWifiAddSsid, sWifiAddPass, /*priority=*/0, /*hidden=*/false, command));
      if (refusal) {
        wifiAddReset();
        oledToastShow(refusal, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      } else {
        // The command carries the exact display session; its reply comes in
        // wifiAddSavedDone. Nothing started ("Busy") ends the flow.
        const bool started = oledRunCommandAsyncForSession(
            command.c_str(), sessionEpoch, wifiAddSavedDone, nullptr, /*quietRefusal=*/true);
        secureClearString(command);
        secureClearString(sWifiAddPass);
        if (started) {
          sWifiAddWaiting = true;
          oledCommandHoldInput();
        } else {
          wifiAddReset();
        }
      }
    } else {
      secureClearString(text);
      wifiAddReset();
    }
    *handled = true;
  } else if (oledKeyboardIsCancelled()) {
    wifiAddReset();
    *handled = true;
  }
  return true;
}

// ============================================================================
// OLED_NETWORK_WIFI_LIST / OLED_NETWORK_WIFI_REMOVE — saved-network pickers
// ============================================================================
// Plain OledScrollState lists, pushed via requestOledMode and popped by the
// global B handler — identical mechanism to the WiFi menu and Power submenus.
// Both render the same saved-network list (shared display); they differ only in
// the A action: List connects, Remove confirms+deletes via oledConfirmRequest.

static void populateSavedNetScroll() {
  if (!sSavedNetInitialized) {
    oledScrollInit(&sSavedNetScroll, nullptr, OLED_CONTENT_HEIGHT / 8);
    sSavedNetInitialized = true;
  }
  oledScrollClearKeepSelection(&sSavedNetScroll);
  sSavedNetSnapshotValid = wifiNetworkSnapshot(sSavedNetSnapshot);
  for (int i = 0; i < sSavedNetSnapshot.count && i < OLED_SCROLL_MAX_ITEMS; i++) {
    oledScrollAddItem(&sSavedNetScroll, sSavedNetSnapshot.entries[i].ssid.c_str());
  }
  oledScrollClampSelection(&sSavedNetScroll);
}

static void savedNetworksOnEnter(bool isForward) {
  // Capture once per visit: labels and actions refer to the same entries even
  // if another interface reorders or removes a network while this menu is open.
  if (isForward || !sSavedNetSnapshotValid) {
    populateSavedNetScroll();
    sSavedNetScroll.selectedIndex = 0;
    sSavedNetScroll.scrollOffset = 0;
  }
}

// Shared display for List + Remove (the header names which one).
static void displaySavedNetworksRendered() {
  if (!oledDisplay || !oledConnected) return;
  if (!sSavedNetSnapshotValid || sSavedNetScroll.itemCount == 0) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println(sSavedNetSnapshotValid ? "No saved networks" : "Saved list unavailable");
    return;
  }
  oledScrollRenderSimple(oledDisplay, &sSavedNetScroll);
}

static bool networkWifiListInputHandler(int /*dx*/, int /*dy*/, uint32_t newlyPressed) {
  if (oledGuestBlocksMutate()) return true;
  if (oledScrollHandleNav(&sSavedNetScroll)) return true;
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    int sel = sSavedNetScroll.selectedIndex;
    if (sSavedNetSnapshotValid && sel >= 0 && sel < sSavedNetSnapshot.count) {
      // The command resolves this boot-local identity when it executes. A
      // removed entry fails instead of connecting a different network by index.
      executeOledCommand("openwifi --saved-id " + String(sSavedNetSnapshot.entries[sel].id));
      oledMenuBack();  // pop back to the WiFi menu after kicking off the connect
    }
    return true;
  }
  return false;  // B → global pop
}

// The list is read again once the removal has ended, success or not, while
// the Remove page is still up.
static void wifiRemoveDone(bool /*ok*/, const char* /*reply*/, const void* /*context*/) {
  if (currentOledMode != OLED_NETWORK_WIFI_REMOVE) return;
  populateSavedNetScroll();
  oledMarkDirty();
}

static void onWifiRemoveConfirmed(void* /*ud*/) {
  if (sPendingRemoveId != 0) {
    const String cmd = "wifirmid " + String(sPendingRemoveId);
    sPendingRemoveId = 0;
    (void)oledRunCommandAsync(cmd.c_str(), wifiRemoveDone, nullptr);
  }
}

static bool networkWifiRemoveInputHandler(int /*dx*/, int /*dy*/, uint32_t newlyPressed) {
  if (oledGuestBlocksMutate()) return true;
  if (oledScrollHandleNav(&sSavedNetScroll)) return true;
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    int sel = sSavedNetScroll.selectedIndex;
    if (sSavedNetSnapshotValid && sel >= 0 && sel < sSavedNetSnapshot.count) {
      const SavedWifiNetwork& selected = sSavedNetSnapshot.entries[sel];
      sPendingRemoveId = selected.id;
      snprintf(sRemovePromptBuf, sizeof(sRemovePromptBuf), "Delete %s?", selected.ssid.c_str());
      oledConfirmRequest(sRemovePromptBuf, nullptr, onWifiRemoveConfirmed, nullptr, /*defaultYes=*/false);
    }
    return true;
  }
  return false;  // B → global pop
}

// ============================================================================
// OLED_NETWORK_WIFI_SCAN — nearby-AP picker (pushed sub-mode)
// ============================================================================

static void populateWifiScanScroll() {
  if (!sWifiScanInitialized) {
    oledScrollInit(&sWifiScanScroll, nullptr, OLED_CONTENT_HEIGHT / 8);
    sWifiScanInitialized = true;
  }
  oledScrollClearKeepSelection(&sWifiScanScroll);
  for (int i = 0; i < sWifiScanCount; i++) {
    oledScrollAddItem(&sWifiScanScroll, sWifiScanLabels[i]);  // "SSID +++"
  }
  oledScrollClampSelection(&sWifiScanScroll);
}

static void displayNetworkWifiScanRendered() {
  if (!oledDisplay || !oledConnected) return;
  // Defensive curtain for the password keyboard (after picking a network).
  if (oledKeyboardDrawIfActive(oledDisplay)) return;
  populateWifiScanScroll();
  if (sWifiScanScroll.itemCount == 0) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println(sWifiScanFailure[0]
                             ? sWifiScanFailure
                             : "No networks found");
    return;
  }
  oledScrollRenderSimple(oledDisplay, &sWifiScanScroll);
}

static bool networkWifiScanInputHandler(int /*dx*/, int /*dy*/, uint32_t newlyPressed) {
  if (oledGuestBlocksMutate()) return true;
  // Password keyboard flow (shared with manual Add) runs first.
  bool kbHandled;
  if (wifiAddKeyboardTick(&kbHandled)) return kbHandled;

  if (oledScrollHandleNav(&sWifiScanScroll)) return true;
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    int sel = sWifiScanScroll.selectedIndex;
    if (sel >= 0 && sel < sWifiScanCount) {
      startWifiAddFromScan(sWifiScanSsids[sel]);  // pre-fill SSID → password
    }
    return true;
  }
  return false;  // B → global pop
}

#if ENABLE_WIFI
static bool cacheOledWifiScanRecord(const WifiScanRecord& record,
                                    uint16_t /*index*/, uint16_t /*total*/,
                                    void* /*context*/) {
  if (record.ssid[0] == '\0') return true;  // named picker skips hidden APs
  if (sWifiScanCount >= 16) return false;

  memcpy(sWifiScanSsids[sWifiScanCount], record.ssid,
         sizeof(sWifiScanSsids[sWifiScanCount]));
  sWifiScanSsids[sWifiScanCount][32] = '\0';
  const char* bars = (record.rssi > -50) ? " +++"
                    : (record.rssi > -70) ? " ++" : " +";
  snprintf(sWifiScanLabels[sWifiScanCount],
           sizeof(sWifiScanLabels[sWifiScanCount]), "%.32s%s",
           sWifiScanSsids[sWifiScanCount], bars);
  ++sWifiScanCount;
  return sWifiScanCount < 16;
}
#endif

// Blocking WiFi scan, then push the scan sub-mode showing the results.
static void startWifiScan() {
  // Immediate "Scanning..." feedback before the blocking scan (mirrors the
  // first-time-setup wizard's getOledWifiSelection()).
  if (oledDisplay) {
    OLED_TRANSACTION(
      oledDisplay->fillRect(0, 0, oledDisplay->width(), oledDisplay->height(), DISPLAY_COLOR_BLACK);
      oledDisplay->setTextSize(1);
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
      oledDisplay->print("Scanning WiFi...");
      oledDisplay->display();
    );
  }

  sWifiScanCount = 0;
  sWifiScanFailure[0] = '\0';
#if ENABLE_WIFI
  if (!ensureWifiInitialized()) {
    snprintf(sWifiScanFailure, sizeof(sWifiScanFailure),
             "WiFi unavailable");
  } else {
    const WifiScanResult result = wifiScanForEach(
        /*includeHidden=*/true, cacheOledWifiScanRecord, nullptr,
        /*acquireTimeoutMs=*/0);
    if (!result.ok()) {
      // Do not expose a prefix of a failed driver walk as a selectable list.
      sWifiScanCount = 0;
      snprintf(sWifiScanFailure, sizeof(sWifiScanFailure),
               "Scan %s; try again", wifiScanStatusText(result.status));
      DEBUG_WIFIF("OLED WiFi scan failed (%s, driver=%ld)",
                  wifiScanStatusText(result.status),
                  (long)result.driverError);
    }
  }
#endif

  sWifiScanScroll.selectedIndex = 0;
  sWifiScanScroll.scrollOffset = 0;
  requestOledMode(OLED_NETWORK_WIFI_SCAN, "network.wifi.scan");
}

// ============================================================================
// OLED_ESPNOW — delegates to OLED_ESPNow module
// ============================================================================

// Entry hook for OLED_ESPNOW. Previously duplicated in cmd_oledmode AND the
// menu-select path (and skipped entirely on back-nav). Now owned here: on a
// fresh visit, show the init prompt if ESP-NOW isn't up yet, else (re)build the
// device-list view. Gated on isForward so backing into the mode preserves state.
static void espnowOnEnter(bool isForward) {
#if ENABLE_ESPNOW
  if (!isForward) return;
  if (!gEspNow || !gEspNow->initialized) {
    oledEspNowShowInitPrompt();
  } else {
    oledEspNowInit();
  }
#endif
}

void displayEspNow() {
#if !ENABLE_ESPNOW
  enterUnavailablePage(OLED_ESPNOW, MenuAvailability::NOT_BUILT, "ESP-NOW", "Disabled at\ncompile time");
  return;
#else
  // Defensive curtain — keyboard is used for device-name entry on first setup.
  if (oledKeyboardDrawIfActive(oledDisplay)) return;

  if (!gEspNow || !gEspNow->initialized) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println("ESP-NOW not");
    oledDisplay->println("initialized");
    oledDisplay->println();
    // Match what Y actually does (see the OLED_ESPNOW Y handler in
    // processOledInput): if a device name already exists, Y runs "openespnow"
    // directly; only a first-time, unnamed device opens the name keyboard.
    if (gSettings.espnowDeviceName.length() > 0) {
      oledDisplay->println("Press Y to");
      oledDisplay->println("initialize ESP-NOW");
    } else {
      oledDisplay->println("Press Y to enter");
      oledDisplay->println("device name");
    }
    return;
  }

  oledEspNowDisplay(oledDisplay);
#endif // ENABLE_ESPNOW
}

// ============================================================================
// OLED_WEB_STATS — Web menu, OLED_WEB_STATUS — Web status (two-phase rendering)
// ============================================================================
// The menu follows the glasses' HTTP(S) page (G2_Page_Network.cpp showHttpMenu):
// start or stop the server, Auto Start, HTTPS (builds with it), plus Status and
// the module settings. The menu is always enterable; it used to open only while
// the server ran, so there was no way to start it or set Auto Start from here.

#include "WebServer_Server.h"  // server, SessionEntry, MAX_SESSIONS, gSessions

struct WebStatsRenderData {
  int activeSessions;
  int totalSessions;
  int failedLoginAttempts;
  bool httpServerRunning;
  bool https;
  bool wifiConnected;
  char ip[16];
  bool valid;
};
static WebStatsRenderData sWebStatsRenderData = {};

// Gathered OUTSIDE the I2C transaction (WiFi API calls), like the WiFi menu.
void prepareWebStatsData() {
  sWebStatsRenderData.activeSessions = 0;
  sWebStatsRenderData.totalSessions = 0;

  if (gSessions) {
    for (int i = 0; i < MAX_SESSIONS; i++) {
      if (gSessions[i].sid.length() > 0) {
        sWebStatsRenderData.totalSessions++;
        unsigned long now = millis();
        if (!(gSessions[i].expiresAt > 0 && (long)(now - gSessions[i].expiresAt) >= 0)) {
          sWebStatsRenderData.activeSessions++;
        }
      }
    }
  }

#if ENABLE_HTTP_SERVER
  sWebStatsRenderData.httpServerRunning = (server != nullptr);
  sWebStatsRenderData.https = gServerIsHttps;
  // System_User's credential attempt table (System_User.h): failed credential
  // attempts on every transport since boot. Monotonic, unlike a peer's
  // windowed failure count, which clears on success; this is the "did anyone
  // hammer my login?" audit number.
  sWebStatsRenderData.failedLoginAttempts = (int)getTotalFailedLoginCount();
#else
  sWebStatsRenderData.httpServerRunning = false;
  sWebStatsRenderData.https = false;
  sWebStatsRenderData.failedLoginAttempts = 0;
#endif

#if ENABLE_WIFI
  // The address is a driver query (an RPC on the P4): refresh once a second.
  static uint32_t sIpStamp = 0;
  const bool wasConnected = sWebStatsRenderData.wifiConnected;
  sWebStatsRenderData.wifiConnected = netUp();
  if (sWebStatsRenderData.wifiConnected && (everyMs(&sIpStamp, 1000) || !wasConnected)) {
    String ip = netLocalIpText();
    strncpy(sWebStatsRenderData.ip, ip.c_str(), 15);
    sWebStatsRenderData.ip[15] = '\0';
  }
#else
  sWebStatsRenderData.wifiConnected = false;
#endif

  sWebStatsRenderData.valid = true;
}

enum WebMenuAction {
  WEB_ACT_SERVER,
  WEB_ACT_AUTO_START,
  WEB_ACT_HTTPS,
  WEB_ACT_STATUS,
  WEB_ACT_SETTINGS,
};

EXT_RAM_BSS_ATTR static OledScrollState sWebMenuScroll;
EXT_RAM_BSS_ATTR static WebMenuAction sWebMenuActions[OLED_SCROLL_MAX_ITEMS];
static bool sWebMenuInitialized = false;

static void populateWebMenu() {
  if (!sWebMenuInitialized) {
    const int visible = (OLED_CONTENT_HEIGHT - 8) / 8;   // one status line above
    oledScrollInit(&sWebMenuScroll, nullptr, visible > 0 ? visible : 1);
    sWebMenuInitialized = true;
  }
  oledScrollClearKeepSelection(&sWebMenuScroll);
  auto addAction = [&](const char* label, WebMenuAction act) {
    if (oledScrollAddItem(&sWebMenuScroll, label)) {
      const int idx = sWebMenuScroll.itemCount - 1;
      if (idx >= 0 && idx < (int)(sizeof(sWebMenuActions) / sizeof(sWebMenuActions[0]))) {
        sWebMenuActions[idx] = act;
      }
    }
  };
#if ENABLE_HTTP_SERVER
  if (sWebStatsRenderData.httpServerRunning) {
    addAction(sWebStatsRenderData.https ? "Stop HTTPS" : "Stop HTTP", WEB_ACT_SERVER);
  } else {
    addAction(gSettings.httpsEnabled ? "Start HTTPS" : "Start HTTP", WEB_ACT_SERVER);
  }
  addAction(gSettings.httpAutoStart ? "Auto Start: ON" : "Auto Start: OFF", WEB_ACT_AUTO_START);
#if ENABLE_HTTPS
  // The glasses list this row without the build check and send a command an
  // HTTP-only build does not have; here it follows the command.
  addAction(gSettings.httpsEnabled ? "HTTPS: ON" : "HTTPS: OFF", WEB_ACT_HTTPS);
#endif
  addAction("Status", WEB_ACT_STATUS);
  addAction("Settings", WEB_ACT_SETTINGS);
#endif
  oledScrollClampSelection(&sWebMenuScroll);
}

void displayWebStatsRendered() {
  if (!oledDisplay || !oledConnected) return;
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);

  if (!sWebStatsRenderData.valid) {
    oledDisplay->println("Web data unavailable");
    return;
  }

  populateWebMenu();
  // Status line: where the server answers, or why it does not.
  char line[24];
  if (sWebStatsRenderData.httpServerRunning && sWebStatsRenderData.wifiConnected) {
    snprintf(line, sizeof(line), "%s %s", sWebStatsRenderData.https ? "HTTPS" : "HTTP",
             sWebStatsRenderData.ip);
  } else if (sWebStatsRenderData.httpServerRunning) {
    snprintf(line, sizeof(line), "%s (no WiFi)", sWebStatsRenderData.https ? "HTTPS" : "HTTP");
  } else {
    snprintf(line, sizeof(line), "%s",
             sWebStatsRenderData.wifiConnected ? "Server stopped" : "Stopped (no WiFi)");
  }
  const int listY = oledPrintStatus(oledDisplay, OLED_CONTENT_START_Y, line);
  oledScrollRenderSimple(oledDisplay, &sWebMenuScroll, true, listY);
}

#if ENABLE_HTTP_SERVER
// The command runs in the background and toasts its outcome; the menu's rows
// show the new state.
static void webServerStartConfirmed(void* userData) {
  (void)userData;
  executeOledCommand("openhttp");
}

static void webServerStopConfirmed(void* userData) {
  (void)userData;
  executeOledCommand("closehttp");
}
#endif

#if ENABLE_HTTPS
static void httpsToggleDone(bool ok, const char* /*reply*/, const void* /*context*/) {
  if (ok) oledToastShow("Reboot to apply", 2500);
}
#endif

static bool webMenuInputHandler(int /*deltaX*/, int /*deltaY*/, uint32_t newlyPressed) {
  if (oledGuestBlocksMutate()) return true;
  if (!sWebMenuInitialized) return false;
  if (oledScrollHandleNav(&sWebMenuScroll)) return true;
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    const int idx = sWebMenuScroll.selectedIndex;
    if (idx < 0 || idx >= sWebMenuScroll.itemCount) return true;
    switch (sWebMenuActions[idx]) {
      case WEB_ACT_SERVER:
#if ENABLE_HTTP_SERVER
        if (sWebStatsRenderData.httpServerRunning) {
          oledConfirmRequest("Stop web server?", nullptr, webServerStopConfirmed, nullptr, false);
        } else {
          oledConfirmRequest("Start web server?", nullptr, webServerStartConfirmed, nullptr);
        }
#endif
        break;
      case WEB_ACT_AUTO_START:
        executeOledCommand(gSettings.httpAutoStart ? "httpautostart 0" : "httpautostart 1");
        break;
      case WEB_ACT_HTTPS:
#if ENABLE_HTTPS
        (void)oledRunCommandAsync(gSettings.httpsEnabled ? "httpsenabled 0" : "httpsenabled 1",
                                  httpsToggleDone, nullptr);
#endif
        break;
      case WEB_ACT_STATUS:
        requestOledMode(OLED_WEB_STATUS, "web.status");
        break;
      case WEB_ACT_SETTINGS:
        if (openSettingsEditorForModule("http")) {
          requestOledMode(OLED_SETTINGS, "web.settings");
        }
        break;
    }
    return true;
  }
  return false;   // B: the global handler pops back
}

// The server's state, address and sessions; read-only (B falls through to back).
static void displayWebStatusRendered() {
  if (!oledDisplay || !oledConnected) return;
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
  if (!sWebStatsRenderData.valid) {
    oledDisplay->println("Web data unavailable");
    return;
  }
  oledDisplay->print("Server: ");
  oledDisplay->println(!sWebStatsRenderData.httpServerRunning ? "Stopped"
                       : sWebStatsRenderData.https ? "HTTPS" : "HTTP");
  if (sWebStatsRenderData.wifiConnected) {
    oledDisplay->print("IP: ");
    oledDisplay->println(sWebStatsRenderData.ip);
  } else {
    oledDisplay->println("IP: no WiFi");
  }
  oledDisplay->print("Active: ");
  oledDisplay->print(sWebStatsRenderData.activeSessions);
  oledDisplay->print("/");
  oledDisplay->print(MAX_SESSIONS);
  oledDisplay->println(" users");
  oledDisplay->print("Total: ");
  oledDisplay->print(sWebStatsRenderData.totalSessions);
  oledDisplay->println(" sessions");
  oledDisplay->print("Failed logins: ");
  oledDisplay->println(sWebStatsRenderData.failedLoginAttempts);
}

// ============================================================================
// OLED_MESH_STATUS — mesh role + peer states (read-only, two-phase rendering)
// ============================================================================

struct MeshStatusRenderData {
  bool espNowEnabled;
  bool meshEnabled;
  char myName[12];
  char masterName[12];
  int meshRole;
  bool isWorker;
  EspNowPeerCounts peers;   // paired peers by state (System_ESPNow_PeerStateCore.h)
  bool valid;
};
static MeshStatusRenderData sMeshStatusRenderData = {};

void prepareMeshStatusData() {
#if ENABLE_ESPNOW
  sMeshStatusRenderData.espNowEnabled = (gEspNow && gEspNow->initialized);
  sMeshStatusRenderData.meshEnabled = meshEnabled();

  if (sMeshStatusRenderData.espNowEnabled && sMeshStatusRenderData.meshEnabled) {
    // ESP-NOW's cached address (it is running here): no driver query, which is
    // a round trip to the radio co-processor on a Hosted board, per repaint.
    uint8_t myMac[6] = {};
    (void)espnowSelfStaMac(myMac);
    String myName = getEspNowDeviceName(myMac);
    if (myName.length() == 0) {
      myName = macToDisplayStr(myMac).substring(8);
    }
    if (myName.length() > 11) {
      myName = myName.substring(0, 11);
    }
    strncpy(sMeshStatusRenderData.myName, myName.c_str(), 11);
    sMeshStatusRenderData.myName[11] = '\0';

    sMeshStatusRenderData.meshRole = gSettings.meshRole;
    sMeshStatusRenderData.isWorker = (gSettings.meshRole == MESH_ROLE_WORKER && gSettings.meshMasterMac.length() > 0);

    if (sMeshStatusRenderData.isWorker) {
      uint8_t masterMac[6];
      macFromHexString(gSettings.meshMasterMac, masterMac);
      String masterName = getEspNowDeviceName(masterMac);
      if (masterName.length() == 0) {
        masterName = gSettings.meshMasterMac.substring(8);
      }
      if (masterName.length() > 11) {
        masterName = masterName.substring(0, 11);
      }
      strncpy(sMeshStatusRenderData.masterName, masterName.c_str(), 11);
      sMeshStatusRenderData.masterName[11] = '\0';
    }

    sMeshStatusRenderData.peers = espnowPeerCounts();
  }

  sMeshStatusRenderData.valid = true;
#else
  sMeshStatusRenderData.espNowEnabled = false;
  sMeshStatusRenderData.valid = true;
#endif
}

void displayMeshStatusRendered() {
  if (!oledDisplay || !oledConnected) return;

  if (!sMeshStatusRenderData.valid) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println("Mesh Error");
    return;
  }

  oledDisplay->setTextSize(1);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);

#if ENABLE_ESPNOW
  if (!sMeshStatusRenderData.espNowEnabled) {
    oledDisplay->println("ESP-NOW not init");
    return;
  }

  if (!sMeshStatusRenderData.meshEnabled) {
    oledDisplay->println("Mesh disabled");
    oledDisplay->println();
    oledDisplay->println("Use 'espnowmode'");
    oledDisplay->println("to enable mesh");
    return;
  }

  if (sMeshStatusRenderData.isWorker) {
    oledDisplay->print(sMeshStatusRenderData.masterName);
    oledDisplay->println(" [M]");
    oledDisplay->print("  ");
    oledDisplay->print(sMeshStatusRenderData.myName);
    oledDisplay->println(" [W]");
  } else {
    oledDisplay->print(sMeshStatusRenderData.myName);
    if (sMeshStatusRenderData.meshRole == MESH_ROLE_MASTER) {
      oledDisplay->println(" [M]");
    } else if (sMeshStatusRenderData.meshRole == MESH_ROLE_BACKUP_MASTER) {
      oledDisplay->println(" [B]");
    } else {
      oledDisplay->println(" [W]");
    }
  }

  // Peers by state: online (heartbeat and session), connecting (heartbeat,
  // no session yet), offline. A state with no peer gets no row.
  const EspNowPeerCounts& peers = sMeshStatusRenderData.peers;
  if (peers.paired() == 0) {
    oledDisplay->println("  No peers");
  } else {
    const char* indent = sMeshStatusRenderData.isWorker ? "    " : "  ";
    const struct { int count; EspNowPeerState state; } rows[] = {
      {peers.online, EspNowPeerState::Online},
      {peers.connecting, EspNowPeerState::Connecting},
      {peers.offline, EspNowPeerState::Offline},
    };
    for (const auto& row : rows) {
      if (row.count == 0) continue;
      char line[22];
      snprintf(line, sizeof(line), "%s%d %s", indent, row.count, espnowPeerStateName(row.state));
      oledDisplay->println(line);
    }
  }
#else
  oledDisplay->println("ESP-NOW disabled");
#endif
}

// ============================================================================
// OLED_REMOTE_SENSORS — bonded device sensor data (scrollable detail screens)
// ============================================================================
// Each "row" of the OledScrollState is one cached sensor entry; we use the
// scroll state purely as a navigation model (selectedIndex + wrap-around +
// oledScrollHandleNav) and render the *current* entry's bespoke detail view
// ourselves (sensors have wildly different layouts — joystick, dial, lat/lon,
// distance bar, etc.). This keeps navigation idiomatic without forcing a
// list-renderer onto detail screens.

#if ENABLE_ESPNOW
#include "System_ESPNow_Sensors.h"
#include <ArduinoJson.h>

EXT_RAM_BSS_ATTR static OledScrollState sRemoteSensorScroll;
static bool sRemoteSensorScrollInitialized = false;

// The latest reading's text of the sensor on screen: a copy taken under the
// table's lock (PSRAM; the OLED task is the only user).
EXT_RAM_BSS_ATTR static char sRemoteSensorText[espnowsensor::kReadingMaxBytes + 1];

static int collectConnectedRemoteSensors(uint8_t* outValidIndices, int maxOut) {
  if (!outValidIndices || maxOut <= 0) return 0;
  int validCount = 0;
  const int slots = remoteSensorSlotCount();
  for (int i = 0; i < slots && validCount < maxOut; i++) {
    // Full mirror: list every CONNECTED (present) remote sensor — including
    // disabled ones — not just the actively-streaming ones, matching the web.
    // A sensor not heard from for the presence time is left out; this page
    // does not change the table (the writer reuses such a slot).
    RemoteSensorInfo e;
    if (!remoteSensorInfoAt(i, &e)) continue;
    outValidIndices[validCount++] = (uint8_t)i;
  }
  return validCount;
}

static void populateRemoteSensorScroll(int validCount) {
  if (!sRemoteSensorScrollInitialized) {
    oledScrollInit(&sRemoteSensorScroll, nullptr, /*visibleLines=*/1);
    sRemoteSensorScrollInitialized = true;
  }
  // Only rebuild the (placeholder) item list if the count changed — we don't
  // render this list, we just need .itemCount/.selectedIndex right for nav.
  if (sRemoteSensorScroll.itemCount != validCount) {
    oledScrollClearKeepSelection(&sRemoteSensorScroll);
    for (int i = 0; i < validCount; i++) {
      oledScrollAddItem(&sRemoteSensorScroll, "");  // navigation-only placeholders
    }
    oledScrollClampSelection(&sRemoteSensorScroll);
  }
}

void displayRemoteSensors() {
  if (!oledDisplay) return;

  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  oledDisplay->setCursor(0, OLED_CONTENT_START_Y);

  // Check if ESP-NOW is configured for receiving sensor data
  bool meshOn = meshEnabled();
  bool isMeshMaster = (gSettings.meshRole == MESH_ROLE_MASTER);
#if ENABLE_BONDED_MODE
  bool isPairedMaster = (gSettings.bondModeEnabled && isBondMaster());
#else
  bool isPairedMaster = false;
#endif
  bool canReceiveSensors = (meshOn && isMeshMaster) || isPairedMaster;

  if (!canReceiveSensors) {
    oledDisplay->setCursor(0, 14);
#if ENABLE_BONDED_MODE
    if (gSettings.bondModeEnabled) {
      oledDisplay->println("Bonded as worker.");
      oledDisplay->println("");
      oledDisplay->println("Workers send data,");
      oledDisplay->println("masters receive.");
      oledDisplay->println("");
      oledDisplay->println("Use 'bondstream' to");
      oledDisplay->println("send sensor data.");
    } else
#endif // ENABLE_BONDED_MODE
    if (meshOn && !isMeshMaster) {
      oledDisplay->println("Not a master device!");
      oledDisplay->println("");
      oledDisplay->println("To set as master:");
      oledDisplay->println(" espnowmeshrole master");
    } else {
      oledDisplay->println("No remote source.");
      oledDisplay->println("");
      oledDisplay->println("Enable mesh mode:");
      oledDisplay->println(" espnowmode mesh");
#if ENABLE_BONDED_MODE
      oledDisplay->println("Or bond with device:");
      oledDisplay->println(" bondconnect <dev>");
#endif
    }
    return;
  }

  uint8_t validIndices[REMOTE_SENSOR_SLOTS_MAX];
  int validCount = collectConnectedRemoteSensors(validIndices,
                     (int)(sizeof(validIndices) / sizeof(validIndices[0])));

  if (validCount == 0) {
    oledDisplay->setCursor(0, 14);
    oledDisplay->println("No remote sensors");
    oledDisplay->println("connected yet.");
    oledDisplay->println("");
    oledDisplay->println("Waiting for workers");
    oledDisplay->println("to send sensor data...");
    return;
  }

  populateRemoteSensorScroll(validCount);

  // Display current sensor — selection lives in the scroll state.
  int sel = sRemoteSensorScroll.selectedIndex;
  if (sel < 0 || sel >= validCount) sel = 0;
  int idx = validIndices[sel];
  // A copy of the slot and of its text: the table can change while this draws.
  RemoteSensorInfo entryInfo;
  if (!remoteSensorInfoAt(idx, &entryInfo)) return;  // gone since the list was made
  const RemoteSensorInfo* entry = &entryInfo;
  remoteSensorCopyText(entry->deviceMac, remoteSensorInfoVia(*entry), entry->sensorType, sRemoteSensorText,
                       sizeof(sRemoteSensorText));

  // Device name and sensor type
  oledDisplay->setCursor(0, 12);
  oledDisplay->print(entry->deviceName);
  if (remoteSensorInfoVia(*entry)) oledDisplay->print("*");  // forwarded by a bond master
  oledDisplay->print(" - ");
  oledDisplay->println(sensorTypeToString(entry->sensorType));

  // Streaming state (mirrors the web dot): only render live data when fresh.
  // A connected sensor that isn't streaming shows "Disabled" so present-but-off
  // is clearly distinct from active — rather than rendering a stale frame.
  bool freshData = entry->fresh;
  if (!freshData) {
    oledDisplay->setCursor(0, 28);
    oledDisplay->println(entry->enabled ? "Streaming starting..." : "Disabled (not streaming)");
    return;
  }

  // Parse and display sensor data based on type
  if (entry->jsonLength > 0) {
    PSRAM_JSON_DOC(doc);
    if (deserializeJson(doc, sRemoteSensorText) == DeserializationError::Ok) {
      switch (entry->sensorType) {
        case REMOTE_SENSOR_INPUT: {
          // Two distinct input devices both stream as REMOTE_SENSOR_INPUT:
          //   gamepad : {"x":N,"y":N,"buttons":B}        (buttons active-LOW)
          //   ANO enc : {"pos":N,"axis":0,"buttons":B}   (buttons active-HIGH)
          // Detect the ANO shape by the presence of "pos" (gamepad never sends it)
          // and render the matching widget. Before this split, ANO data fell into
          // the gamepad joystick layout below: x/y defaulted to 512 (dead-center
          // stick) and the gamepad button-bit mapping mislabeled the ANO buttons.
          if (!doc[HW1_SK_POS].isNull()) {
            // ---- ANO rotary encoder widget ----
            long     pos  = doc[HW1_SK_POS]     | 0L;
            uint32_t b    = doc[HW1_SK_BUTTONS] | 0u;   // active-HIGH: set bit = pressed

            // Left column: position ("axis" stays in the reading, always 0).
            oledDisplay->setCursor(0, 24);
            oledDisplay->print("Pos: ");
            oledDisplay->print(pos);

            // Right side: a rotary dial whose needle tracks pos folded into one
            // revolution. encoderPosition is a monotonic absolute count, so we
            // mod it into the ANO's 24 detents/rev to get a needle that visibly
            // sweeps as the knob turns. Divisor is purely cosmetic.
            const int cx = 108, cy = 32, r = 11;
            oledDisplay->drawCircle(cx, cy, r, DISPLAY_COLOR_WHITE);
            long detent = ((pos % 24) + 24) % 24;  // 0..23, correct for negative pos
            float ang = (float)detent * (2.0f * (float)M_PI / 24.0f) - (float)M_PI / 2.0f;  // 0 at 12 o'clock
            int nx = cx + (int)(cosf(ang) * (float)(r - 2));
            int ny = cy + (int)(sinf(ang) * (float)(r - 2));
            oledDisplay->drawLine(cx, cy, nx, ny, DISPLAY_COLOR_WHITE);
            oledDisplay->fillCircle(nx, ny, 1, DISPLAY_COLOR_WHITE);

            // Bottom row: button labels, BOXED (inverted) while held. ANO is
            // active-HIGH so a set bit means pressed (opposite of the gamepad).
            struct BtnCell { const char* label; uint32_t bit; };
            static const BtnCell kAnoBtns[] = {
              { "IN", ANO_BTN_IN },   { "UP", ANO_BTN_UP },   { "DN", ANO_BTN_DOWN },
              { "L",  ANO_BTN_LEFT }, { "R",  ANO_BTN_RIGHT }, { "St", ANO_VIRT_START },
            };
            int bx = 0;
            const int by = 48;
            for (const BtnCell& cell : kAnoBtns) {
              int w = (int)strlen(cell.label) * 6 + 2;  // 6px/char (size-1 font) + pad
              bool pressed = (b & cell.bit) != 0;
              if (pressed) {
                oledDisplay->fillRect(bx, by - 1, w, 10, DISPLAY_COLOR_WHITE);
                oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
              }
              oledDisplay->setCursor(bx + 1, by);
              oledDisplay->print(cell.label);
              if (pressed) oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);  // restore
              bx += w + 2;
            }
            break;
          }

          // ---- gamepad joystick widget (buttons active-LOW) ----
          int x = doc[HW1_SK_X] | 512;
          int y = doc[HW1_SK_Y] | 512;
          uint32_t buttons = doc[HW1_SK_BUTTONS] | 0xFFFFFFFF;

          // Draw joystick position (small box)
          int joyX = 10 + ((x * 20) / 1023);
          int joyY = 35 + ((y * 15) / 1023);
          oledDisplay->drawRect(10, 35, 22, 17, DISPLAY_COLOR_WHITE);
          oledDisplay->fillCircle(joyX, joyY, 2, DISPLAY_COLOR_WHITE);

          oledDisplay->setCursor(40, 28);
          oledDisplay->print("X:");
          oledDisplay->print(x);
          oledDisplay->setCursor(40, 38);
          oledDisplay->print("Y:");
          oledDisplay->print(y);

          // Button indicators
          oledDisplay->setCursor(85, 28);
          oledDisplay->print((buttons & (1<<6)) ? " " : "X");
          oledDisplay->print((buttons & (1<<2)) ? " " : "Y");
          oledDisplay->setCursor(85, 38);
          oledDisplay->print((buttons & (1<<5)) ? " " : "A");
          oledDisplay->print((buttons & (1<<1)) ? " " : "B");
          oledDisplay->setCursor(85, 48);
          oledDisplay->print((buttons & (1<<0)) ? " " : "Sel");
          oledDisplay->print((buttons & (1<<16)) ? " " : "St");
          break;
        }

        case REMOTE_SENSOR_IMU: {
          // IMU JSON: {"ori":{"yaw":..,"pitch":..,"roll":..},...}
          JsonObject ori = doc[HW1_SK_ORI];
          float roll = ori[HW1_SK_ROLL] | 0.0f;
          float pitch = ori[HW1_SK_PITCH] | 0.0f;
          float yaw = ori[HW1_SK_YAW] | 0.0f;

          oledDisplay->setCursor(0, 24);
          oledDisplay->print("Roll:  ");
          oledDisplay->print(roll, 1);
          oledDisplay->println(" deg");
          oledDisplay->print("Pitch: ");
          oledDisplay->print(pitch, 1);
          oledDisplay->println(" deg");
          oledDisplay->print("Yaw:   ");
          oledDisplay->print(yaw, 1);
          oledDisplay->println(" deg");
          break;
        }

        case REMOTE_SENSOR_GPS: {
          // GPS JSON: {"fix":1,"sats":8,"lat":..,"lon":..,...}
          float lat = doc[HW1_SK_LAT] | 0.0f;
          float lon = doc[HW1_SK_LON] | 0.0f;
          int sats = doc[HW1_SK_SATS] | 0;
          int fix = doc[HW1_SK_FIX] | 0;

          oledDisplay->setCursor(0, 24);
          oledDisplay->print("Lat: ");
          oledDisplay->println(lat, 5);
          oledDisplay->print("Lon: ");
          oledDisplay->println(lon, 5);
          oledDisplay->print("Sats: ");
          oledDisplay->print(sats);
          oledDisplay->print(fix ? " (Fix)" : " (No fix)");
          break;
        }

        case REMOTE_SENSOR_TOF: {
          // ToF JSON: {"objects":[{"distance_mm":123,"status":0},...]}
          JsonArray objects = doc[HW1_SK_OBJECTS];
          if (objects.size() > 0) {
            // Objects are now detected-only, so objects[0] existing IS a detection
            // (the per-object "detected" flag was dropped).
            JsonObject obj = objects[0];
            int dist = obj[HW1_SK_DISTANCE_MM] | 0;
            int status = obj[HW1_SK_STATUS] | -1;

            oledDisplay->setCursor(0, 28);
            oledDisplay->print("Distance: ");
            oledDisplay->print(dist);
            oledDisplay->println(" mm");
            oledDisplay->print("Status: ");
            oledDisplay->println(status == 0 ? "OK" : "Error");
          } else {
            oledDisplay->setCursor(0, 28);
            oledDisplay->println("No object detected");
          }
          break;
        }

        case REMOTE_SENSOR_FMRADIO: {
          // FM JSON: {"frequency":101.5,"rssi":45,"station":"..."}
          float freq = doc[HW1_SK_FREQUENCY] | 0.0f;
          int rssi = doc[HW1_SK_RSSI] | 0;
          const char* station = doc[HW1_SK_STATION] | "";

          oledDisplay->setCursor(0, 24);
          oledDisplay->print("Freq: ");
          oledDisplay->print(freq, 1);
          oledDisplay->println(" MHz");
          oledDisplay->print("RSSI: ");
          oledDisplay->println(rssi);
          if (strlen(station) > 0) {
            oledDisplay->print("Stn: ");
            oledDisplay->println(station);
          }
          break;
        }

        default: {
          // Generic readable key:value rendering — covers RTC, APDS, Presence,
          // Thermal, and any future sensor without a hard-coded per-type case.
          // Walks the cached JSON via the shared formatter so it stays current
          // with whatever the producer emits. (Gamepad/IMU/GPS/ToF/FM keep their
          // bespoke layouts above.)
          char lines[128];
          formatRemoteSensorReadable(sRemoteSensorText, lines, sizeof(lines), 4);
          oledDisplay->setCursor(0, 24);
          oledDisplay->print(lines);  // newline-separated; GFX advances on '\n'
          break;
        }
      }
    }
  } else {
    oledDisplay->setCursor(0, 24);
    oledDisplay->println("No data");
  }

  // Navigation hint
  oledDisplay->setCursor(0, OLED_CONTENT_HEIGHT - 8);
  oledDisplay->print(sel + 1);
  oledDisplay->print("/");
  oledDisplay->print(validCount);
}

static bool remoteSensorsInputHandler(int /*deltaX*/, int /*deltaY*/, uint32_t /*newlyPressed*/) {
  // Count valid entries; only enable nav if there are >=2 entries to switch between.
  uint8_t dummy[REMOTE_SENSOR_SLOTS_MAX];
  int validCount = collectConnectedRemoteSensors(dummy, (int)(sizeof(dummy) / sizeof(dummy[0])));
  if (validCount == 0) return false;

  populateRemoteSensorScroll(validCount);
  return oledScrollHandleNav(&sRemoteSensorScroll);
}

// Remote Sensors OLED mode entry (bond mode: shows bonded device sensor data)
static const OledModeEntry kRemoteSensorsOledModes[] = {
  {
    OLED_REMOTE_SENSORS,       // mode enum
    "Bond",                    // menu name (shows bonded device capabilities)
    "notify_sensor",           // icon name
    displayRemoteSensors,      // displayFunc
    nullptr,                   // availFunc: none, the screen shows the setup text itself
    remoteSensorsInputHandler, // inputFunc
    true,                      // showInMenu
    30,                        // menuOrder
    nullptr                    // dynamic hints
  }
};

REGISTER_OLED_MODE_MODULE(kRemoteSensorsOledModes,
                          sizeof(kRemoteSensorsOledModes) / sizeof(kRemoteSensorsOledModes[0]),
                          "RemoteSensors");

#endif // ENABLE_ESPNOW

// ============================================================================
// Mode Registration — every screen is its own enum entry
// ============================================================================
// Columns: mode, name, iconName, displayFunc, availFunc, inputFunc,
//          showInMenu, menuOrder, hints, onEnter

static const OledModeEntry kNetworkModes[] = {
  { OLED_NETWORK_INFO,      "WiFi",    "wifi",          displayNetworkInfoRendered,
    nullptr, networkMainInputHandler,     false, -1, "A:Select B:Back" },
  { OLED_NETWORK_STATUS,    "WiFi Status", "wifi",      displayNetworkStatusRendered,
    nullptr, networkStatusInputHandler,   false, -1, "\x18\x19:Scroll B:Back" },
  { OLED_NETWORK_WIFI_LIST, "Saved",   "wifi",          displaySavedNetworksRendered,
    nullptr, networkWifiListInputHandler,   false, -1, "A:Connect B:Back", savedNetworksOnEnter },
  { OLED_NETWORK_WIFI_REMOVE,"Remove", "wifi",          displaySavedNetworksRendered,
    nullptr, networkWifiRemoveInputHandler, false, -1, "A:Delete B:Back", savedNetworksOnEnter },
  { OLED_NETWORK_WIFI_SCAN, "Scan",    "wifi",          displayNetworkWifiScanRendered,
    nullptr, networkWifiScanInputHandler,   false, -1, "A:Add B:Back" },
  { OLED_MESH_STATUS,       "Mesh",    "wifi",          displayMeshStatusRendered,
    nullptr, nullptr,                     false, -1, "B:Back" },
  { OLED_WEB_STATS,         "Web",     "web",           displayWebStatsRendered,
    nullptr, webMenuInputHandler,         false, -1, "A:Select B:Back" },
  { OLED_WEB_STATUS,        "Web Status", "web",        displayWebStatusRendered,
    nullptr, nullptr,                     false, -1, "B:Back" },
  { OLED_ESPNOW,            "ESP-NOW", "notify_espnow", displayEspNow,
    nullptr, nullptr,                     false, -1, nullptr, espnowOnEnter },  // dynamic hints in OLED_Utils.cpp
};

REGISTER_OLED_MODE_MODULE(kNetworkModes,
                          sizeof(kNetworkModes) / sizeof(kNetworkModes[0]),
                          "Network");

#endif // ENABLE_OLED_DISPLAY
