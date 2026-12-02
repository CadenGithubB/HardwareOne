#include "OLED_Touch.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include "OLED_MessageText.h"
#include "WebServer_Handle.h"
#include "HAL_Input.h"
#include "OLED_Utils.h"
#include "System_Events.h"  // systemEventPost — SYSEVT_DISPLAY_INIT_FAILED
#include "System_EventCatalog.h"  // shared indexed notification picker
#include "OLED_Display.h"
#include <esp_app_desc.h>
#include "OLED_UI.h"
#include "BLE_Server.h"
#if ENABLE_BLUETOOTH
#include "BLE_PhonePipe.h"  // phonePipeActive (oledBluetoothToggleCommand)
#include "G2_Glasses.h"     // isG2ClientInitialized (oledBluetoothToggleCommand)
#endif
#include "System_Battery.h"
#include "System_BuildConfig.h"
#include "System_Command.h"
#include "System_Deadline.h"  // deadlinePending: the timed dirty deadline
#include "System_Icons.h"
#include "System_RamFlush.h"
#include "System_Settings.h"
#include "System_ESPNow.h"
#include "System_Utils.h"  // For AuthContext
#include "System_CommandTypes.h"  // For Command, CommandContext
#include "System_PendingCommand.h"  // the OLED command in flight
#include "System_EventKindMask.h"
#include "System_FirstTimeSetup.h"
#include <algorithm>
#include "System_Dictation.h"  // KEYBOARD_MODE_MIC: dictation state + control
#include "OLED_ConsoleBuffer.h"
#include "OLED_TextField.h"
#include "OLED_HeaderCore.h"  // the header status bar: layout, title cut, drawing
#include "System_Camera_DVP.h"  // cameraCaptureBusy: the header's capture dot
#include "System_CommandLimits.h"  // CMD_RESULT_MAX: the oleddump reply
#include "OLED_Mode_Transcription.h"
#include "OLED_Mode_Camera.h"

#include <atomic>
#include "System_CommandRegistry.h"
#if ENABLE_OLED_DISPLAY
#include "i2csensor_ds3231.h"
#include "i2csensor_sths34pf80.h"
#include "i2csensor_vl53l4cx.h"
#endif

#if ENABLE_OLED_DISPLAY
// Auth/session changes may originate on cmd_exec. That task owns the
// synchronous authority cutover, but it must never mutate Arduino Strings,
// keyboard state, navigation, or the framebuffer owned by the main OLED loop.
// A generation counter coalesces requests and cannot lose a boundary that
// arrives while the main loop is applying the previous one.
static std::atomic<uint32_t> sOledSessionBoundaryRequested{0};
static uint32_t sOledSessionBoundaryApplied = 0;  // main-loop owned
static bool sOledSessionMirrorInitialized = false;  // main-loop owned
static TransportSessionEpoch sOledUiSessionEpoch = kNoTransportSessionEpoch;
static bool sOledUiSessionAuthed = false;
static std::atomic<TaskHandle_t> sOledOwnerTask{nullptr};
static void oledApplyPendingSessionBoundary();
static void oledBindOwnerTask();
static bool oledIsOwnerTask();
static bool oledSessionBoundaryPending();
// Display changes from other tasks travel to the owner as requests
// (oledPostOwnerRequest, beside the OLED CLI commands).
static void oledPostModeRequest(OledMode newMode, const char* reason, bool pushStack,
                                bool isBackNav, void (*prepare)());
static void oledApplyPendingOwnerRequests();
#endif

#if ENABLE_OLED_DISPLAY

#if ENABLE_WIFI
#include <WiFi.h>
#endif

#include <ArduinoJson.h>
#include "System_VFS.h"
#include "i2csensor_rda5807.h"

#include "OLED_ConsoleBuffer.h"
#include "OLED_Footer.h"
#include "OLED_SettingsEditor.h"
#include "OLED_RemoteSettings.h"
#include "System_Debug.h"
#include "System_FileManager.h"
#include "System_MemUtil.h"
#include "System_FirstTimeSetup.h"
#include "System_I2C.h"
#include "System_SensorLogging.h"
#include "System_User.h"
#include "System_Settings.h"
#include "System_User.h"
#include "System_Utils.h"

#if ENABLE_ESPNOW
#include "OLED_ESPNow.h"
#include "System_ESPNow.h"
#endif
#include "i2csensor_apds9960.h"
#if ENABLE_OLED_INPUT
// Includes the InputCache struct + gGamepad* extern declarations and
// JOYSTICK_CENTER/DEADZONE constants — used by both the seesaw gamepad and
// the ANO encoder driver (the ANO driver populates the gamepad-shaped cache
// so OLED_Utils stays driver-agnostic).
#include "i2csensor_seesaw.h"
#if ENABLE_ANO_ENCODER
#include "i2csensor_ano_encoder.h"
#endif
#endif
#include "HAL_Motion.h"
#include "i2csensor_mlx90640.h"
#include "i2csensor_vl53l4cx.h"
#include "i2csensor_ds3231.h"
#include "i2csensor_pa1010d.h"  // gGpsRunning, gGpsConnected

// =============================================================================
// Standardized Footer System Implementation
// =============================================================================

// Common footer presets
const OledFooterHints FOOTER_BACK_ONLY = { nullptr, "Back", nullptr, nullptr };
const OledFooterHints FOOTER_SELECT_BACK = { "Select", "Back", nullptr, nullptr };
const OledFooterHints FOOTER_CONFIRM_CANCEL = { "Confirm", "Cancel", nullptr, nullptr };
const OledFooterHints FOOTER_KEYBOARD = { "Done", "Back", nullptr, "Undo" };
const OledFooterHints FOOTER_DONE_BACK = { "Done", "Back", nullptr, nullptr };

void oledRenderFooter(Adafruit_SSD1306* display, const OledFooterHints* hints) {
  if (!display || !hints) return;
  
  // The footer band: the rule where the global footer draws its own, the
  // rows under it cleared. Portrait leaves this to the global footer's chips.
  if (oledPortrait()) return;
  const int ruleY = OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT;
  display->drawFastHLine(0, ruleY, SCREEN_WIDTH, DISPLAY_COLOR_WHITE);
  
  // Clear footer area (below separator line)
  display->fillRect(0, ruleY + 1, SCREEN_WIDTH, SCREEN_HEIGHT - ruleY - 1, DISPLAY_COLOR_BLACK);
  
  // Render button hints in compact format: "A:Sel B:Back Y:Set"
  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  display->setCursor(0, ruleY + 2);
  
  bool needSpace = false;
  
  if (hints->buttonA) {
    if (needSpace) display->print(" ");
    display->print("A:");
    display->print(hints->buttonA);
    needSpace = true;
  }
  
  if (hints->buttonB) {
    if (needSpace) display->print(" ");
    display->print("B:");
    display->print(hints->buttonB);
    needSpace = true;
  }
  
  if (hints->buttonX) {
    if (needSpace) display->print(" ");
    display->print("X:");
    display->print(hints->buttonX);
    needSpace = true;
  }
  
  if (hints->buttonY) {
    if (needSpace) display->print(" ");
    display->print("Y:");
    display->print(hints->buttonY);
  }
}

// =============================================================================
// Shared Drawing Utilities
// =============================================================================

void oledHeroCard(Adafruit_SSD1306* display, const char* label, const char* value, const char* unit,
                  bool leftAligned) {
  namespace P = oled_layout::portrait;
  if (!display) return;
  display->setTextColor(DISPLAY_COLOR_WHITE);
  display->setTextSize(1);
  if (label && label[0]) {
    const int cols = oled_layout::cellsIn(SCREEN_WIDTH - P::kTextX);
    const int band = (P::kHeroValueY - P::kHeroLabelY) / 8;
    // A label that fits the row stays on the historical cursor. A longer one
    // stays in the rows between the label and the size-2 value.
    if (band < 1 || (int)strlen(label) <= cols) {
      display->setCursor(P::kTextX, P::kHeroLabelY);
      display->print(label);
    } else {
      const auto lines = oled_message::wrap<oled_layout::kBandStore>(label, cols, band);
      int ly = P::kHeroLabelY;
      for (int i = 0; i < lines.count; ++i) {
        display->setCursor(P::kTextX, ly);
        display->print(lines.text[i]);
        ly += 8;
      }
    }
  }
  if (value && value[0]) {
    char shown[P::kHeroValueMaxGlyphs + 1];
    snprintf(shown, sizeof(shown), "%s", value);
    const int n = (int)strlen(shown);
    display->setTextSize(2);
    display->setCursor(leftAligned ? P::kTextX : P::heroValueX(n), P::kHeroValueY);
    display->print(shown);
    display->setTextSize(1);
  }
  if (unit && unit[0]) {
    const int n = (int)strlen(unit);
    display->setCursor(leftAligned ? P::kTextX : P::heroUnitX(n), P::kHeroUnitY);
    display->print(unit);
  }
}

int oledKvRow(Adafruit_SSD1306* display, int y, const char* label, const char* value) {
  namespace P = oled_layout::portrait;
  if (!display) return y + 8;
  const int cols = oledCols();
  const int lastX = SCREEN_WIDTH - 5;  // x59 in portrait
  const int ln = label ? (int)strlen(label) : 0;
  int vn = value ? (int)strlen(value) : 0;
  if (vn > cols) vn = cols;
  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  if (ln) {
    display->setCursor(P::kTextX, y);
    display->printf("%.*s", cols, label);
  }
  if (!vn) return y + 8;
  if (oled_layout::kvRows(ln, vn, cols) == 2) y += 8;
  display->setCursor(oled_layout::rightAlignX(vn, lastX), y);
  display->printf("%.*s", vn, value);
  return y + 8;
}

int oledPrintWrapped(Adafruit_SSD1306* display, int x, int y, const char* text, int maxLines, int pitch) {
  if (!display || !text) return y;
  if (pitch < 1) pitch = 8;
  const auto g = oled_layout::geometryFor(SCREEN_WIDTH, SCREEN_HEIGHT);
  const int fit = oled_layout::rowsInBand(g, y, pitch);
  if (maxLines > fit) maxLines = fit;
  if (maxLines < 1) return y;
  const auto lines =
      oled_message::wrap<oled_layout::kBandStore>(text, oled_layout::cellsIn(SCREEN_WIDTH - x), maxLines);
  for (int i = 0; i < lines.count; ++i) {
    display->setCursor(x, y);
    display->print(lines.text[i]);
    y += pitch;
  }
  return y;
}

int oledPrintStatus(Adafruit_SSD1306* display, int y, const char* text) {
  if (!display) return y;
  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  if (!text || !text[0]) return y + 8;
  const auto g = oled_layout::geometryFor(SCREEN_WIDTH, SCREEN_HEIGHT);
  const int cols = oled_layout::cellsIn(g.width);
  // One row that already fits keeps the list exactly one row below.
  if ((int)strlen(text) <= cols) {
    display->setCursor(0, y);
    display->print(text);
    return y + 8;
  }
  const int band = oled_layout::rowsInBand(g, y, 8);
  const int cap = band > 1 ? band - 1 : (band > 0 ? band : 1);
  const int next = oledPrintWrapped(display, 0, y, text, cap, 8);
  return next > y ? next : y + 8;
}

int oledDrawLoginField(Adafruit_SSD1306* display, int y, const char* text, bool selected) {
  if (!display || !text) return y;
  const auto g = oled_layout::geometryFor(SCREEN_WIDTH, SCREEN_HEIGHT);
  const int cols = oled_layout::cellsIn(g.width);
  if (cols < 1) return y;
  display->setTextSize(1);
  const int len = (int)strlen(text);
  if (len <= cols) {
    if (selected) {
      display->fillRect(0, y, SCREEN_WIDTH, 8, DISPLAY_COLOR_WHITE);
      display->setTextColor(DISPLAY_COLOR_BLACK);
    } else {
      display->setTextColor(DISPLAY_COLOR_WHITE);
    }
    display->setCursor(0, y);
    display->print(text);
    display->setTextColor(DISPLAY_COLOR_WHITE);
    return y + 12;
  }
  const int room = oled_layout::rowsInBand(g, y, 8);
  if (room < 1) return y;
  if (selected) display->fillRect(0, y, SCREEN_WIDTH, 8, DISPLAY_COLOR_WHITE);
  const auto lines = oled_message::wrap<oled_layout::kBandStore>(text, cols, room);
  for (int i = 0; i < lines.count; ++i) {
    display->setTextColor(selected && i == 0 ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE);
    display->setCursor(0, y);
    display->print(lines.text[i]);
    y += 8;
  }
  display->setTextColor(DISPLAY_COLOR_WHITE);
  return y;
}

void oledMeter(Adafruit_SSD1306* display, int y, int height, long value, long maxValue) {
  if (!display || height < 3) return;
  const int x = 1, w = SCREEN_WIDTH - 4;
  display->drawRect(x, y, w, height, DISPLAY_COLOR_WHITE);
  const int fill = oled_layout::gaugeFill(value, maxValue, w - 4);
  if (fill > 0) display->fillRect(x + 2, y + 2, fill, height - 4, DISPLAY_COLOR_WHITE);
}

void oledDrawBar(Adafruit_SSD1306* display, int x, int y, int width, int height,
                 int value, int maxValue, const char* label) {
  if (!display || maxValue <= 0) return;
  if (value < 0) value = 0;
  if (value > maxValue) value = maxValue;
  
  // Draw outline
  display->drawRect(x, y, width, height, DISPLAY_COLOR_WHITE);
  
  // Fill proportionally
  int fillWidth = (width - 2) * value / maxValue;
  if (fillWidth > 0) {
    display->fillRect(x + 1, y + 1, fillWidth, height - 2, DISPLAY_COLOR_WHITE);
  }
  
  // Optional label to the right of the bar
  if (label) {
    display->setCursor(x + width + 2, y + (height > 8 ? (height - 8) / 2 : 0));
    display->setTextSize(1);
    display->setTextColor(DISPLAY_COLOR_WHITE);
    display->print(label);
  }
}

// =============================================================================
// Standardized Header System Implementation
// =============================================================================

// Forward declaration for mode name lookup
static const char* getOledModeName(OledMode mode);

// Notification-center view — ring-backed since the Phase-1 cutover.
// There is no separate queue storage anymore: the view materializes the
// newest OLED_NOTIFICATION_MAX queue-enabled events straight from the event
// register, and two watermarks replace per-entry state (read = seq at/below
// sNotifReadSeq; cleared = hidden at/below sNotifClearedSeq). Same public
// API as the old array, so the viewer code below is unchanged.
EXT_RAM_BSS_ATTR static OledNotification sNotifView[OLED_NOTIFICATION_MAX];
static int sNotifViewCount = 0;
static uint32_t sNotifReadSeq = 0;
static uint32_t sNotifClearedSeq = 0;
// Rebuild cache keys — skip the ring walk when nothing changed. The view is
// viewer-dependent (per-user mutes, admin-only kinds), so the key includes
// the notification prefs generation and the logged-in OLED user.
static uint32_t sNotifViewAtSeq = UINT32_MAX;
static uint32_t sNotifViewAtRead = UINT32_MAX;
static uint32_t sNotifViewAtCleared = UINT32_MAX;
static uint32_t sNotifViewAtGen = 0;
static char sNotifViewAtUser[SYSEVT_WHO_LEN] = "";

static void notifViewRebuild() {
  uint32_t latest = systemEventLatestSeq();
  const char* viewerName = gLocalDisplayAuthed ? gLocalDisplayUser.c_str() : "";
  if (latest == sNotifViewAtSeq && sNotifReadSeq == sNotifViewAtRead &&
      sNotifClearedSeq == sNotifViewAtCleared &&
      notifPrefsGeneration() == sNotifViewAtGen &&
      strncmp(viewerName, sNotifViewAtUser, sizeof(sNotifViewAtUser) - 1) == 0) {
    return;
  }
  NotifViewer viewer;
  notifViewerResolve(viewerName, viewer);
  sNotifViewCount = 0;
  SystemEvent ev;
  for (uint32_t seq = latest; seq > sNotifClearedSeq && sNotifViewCount < OLED_NOTIFICATION_MAX; seq--) {
    if (!systemEventGetBySeq(seq, &ev)) break;  // fell off the ring
    NotifRule rule = notifRuleForViewer(ev.kind, viewer);
    if (!(rule.sinks & NSINK_QUEUE)) continue;
    OledNotification& n = sNotifView[sNotifViewCount++];
    notifFormatEvent(ev, n.message, sizeof(n.message));
    // subsource shows the who identity when present, else stays empty (the
    // source interface renders separately via n.source).
    strncpy(n.subsource, ev.who, OLED_NOTIFICATION_SUBSOURCE_LEN - 1);
    n.subsource[OLED_NOTIFICATION_SUBSOURCE_LEN - 1] = '\0';
    n.timestampMs = ev.tsMs;
    n.level = rule.level;
    n.source = ev.source;
    n.read = (ev.seq <= sNotifReadSeq);
  }
  sNotifViewAtSeq = latest;
  sNotifViewAtRead = sNotifReadSeq;
  sNotifViewAtCleared = sNotifClearedSeq;
  sNotifViewAtGen = notifPrefsGeneration();
  strlcpy(sNotifViewAtUser, viewerName, sizeof(sNotifViewAtUser));
}

int oledNotificationCount() {
  notifViewRebuild();
  return sNotifViewCount;
}

int oledNotificationUnreadCount() {
  notifViewRebuild();
  int unread = 0;
  for (int i = 0; i < sNotifViewCount; i++) {
    if (!sNotifView[i].read) unread++;
  }
  return unread;
}

void oledNotificationMarkAllRead() {
  sNotifReadSeq = systemEventLatestSeq();
}

void oledNotificationClear() {
  sNotifClearedSeq = systemEventLatestSeq();
  sNotifReadSeq = sNotifClearedSeq;
  oledEventBannersDismissThrough(sNotifClearedSeq);
}

uint32_t oledNotificationClearedSeq() {
  return sNotifClearedSeq;
}

const OledNotification* oledNotificationGet(int index) {
  notifViewRebuild();
  if (index < 0 || index >= sNotifViewCount) return nullptr;
  return &sNotifView[index];  // index 0 = newest
}

// Get mode name from current OLED mode
const char* oledGetCurrentModeName() {
  return getOledModeName(currentOledMode);
}

// The header is shown on every screen except the logo, the animations, the
// display-off mode and the on-screen keyboard (which owns the whole display).
static bool oledHeaderVisible() {
  return currentOledMode != OLED_ANIMATION &&
         currentOledMode != OLED_LOGO &&
         currentOledMode != OLED_OFF &&
         !oledKeyboardIsActive();
}

// The capture dot: one mark for "the microphone or the camera is in use",
// on every screen (owner, 2026-11-22). The microphone side is the audio HAL's
// capture phase, so it covers every reader of the shared source: recordings,
// dictation, local transcription, the wake word and the glasses' native
// stream. The camera side is the camera module's own busy answer (an open
// preview/stream session or a recording). Both are plain state reads.
static bool oledCaptureLive() {
  bool live = false;
#if ENABLE_MICROPHONE
  live = live || audioCaptureActive();
#endif
#if ENABLE_CAMERA_SENSOR
  live = live || cameraCaptureBusy();
#endif
  return live;
}

// What the bar shows besides the title. The frame and the staleness poll
// (oledIsDirty) both collect through here, so whatever the bar shows is
// exactly what is watched. Display task only (the unread count refreshes the
// notification view cache).
static void oledHeaderCollect(OledHeaderStatus& status) {
  status = OledHeaderStatus{};
  const BatteryState battery = getBatterySnapshot();
  oled_header::formatPower(battery.usbKnown && battery.usbPresent, battery.voltageAvailable,
                           battery.percentageValid, battery.percentageEstimated,
                           battery.percentage, status.power);
  const int unread = oledNotificationUnreadCount();
  status.unread = (uint8_t)(unread > 255 ? 255 : (unread < 0 ? 0 : unread));
  status.busy = oledCommandBusy();
  status.rec = oledCaptureLive();
}

// Signature of the status the last drawn bar showed.
static uint32_t sHeaderDrawnSig = 0;

static uint32_t oledHeaderSignatureNow() {
  OledHeaderStatus status;
  oledHeaderCollect(status);
  return oled_header::signature(status);
}

// The keyboard's top line shows busy and the capture dot too (owner,
// 2026-11-22); its own signature keeps it fresh while the bar is off. Only a
// line the last frame drew is watched (a keyboard drawn outside the frame
// loop must not keep the frame dirty).
static uint32_t sKeyboardLineDrawnSig = 0;
static bool sKeyboardLineShown = false;

static uint32_t oledKeyboardLineSignatureNow() {
  OledHeaderStatus status{};
  status.busy = oledCommandBusy();
  status.rec = oledCaptureLive();
  if (oledPortrait()) {
    // The portrait keyboard keeps the Notify slot of the status row.
    const int unread = oledNotificationUnreadCount();
    status.unread = (uint8_t)(unread > 255 ? 255 : (unread < 0 ? 0 : unread));
  }
  return oled_header::signature(status);
}

// The default title chain: menu, settings and file breadcrumbs, the picker,
// unavailable and ESP-NOW titles; anything else is the mode name (text left
// nullptr). The mode's headerFunc runs after this and may change any of it.
static void oledHeaderDefaultSpec(OledHeaderSpec& spec) {
  spec = OledHeaderSpec{};
  if (currentOledMode == OLED_MENU && oledMenuCategorySelected >= 0) {
    spec.prefix = "Menu>";
    spec.text = oledMenuCategories[oledMenuCategorySelected].name;
  } else if (currentOledMode == OLED_SETTINGS) {
    if (gSettingsEditor.currentModule && gSettingsEditor.state != SETTINGS_CATEGORY_SELECT) {
      spec.prefix = "Set>";
      spec.text = gSettingsEditor.currentModule->name;
    }
  } else if (currentOledMode == OLED_FILE_BROWSER) {
    // Picker-mode header takes priority: the picker title tells the user
    // WHAT they're picking (e.g. "Pick model"). Otherwise "Files>path", cut so
    // that the folder you are in stays visible.
    const char* pickerTitle = oledFilePickerTitle();
    const char* path = gOledFileManager ? gOledFileManager->getCurrentPath() : nullptr;
    if (pickerTitle && pickerTitle[0]) {
      spec.text = pickerTitle;
    } else if (path && path[0] && strcmp(path, "/") != 0) {
      spec.prefix = "Files>";
      spec.text = path;
      spec.cut = OledTitleCut::KeepPrefix;
    } else {
      spec.text = "Files";
    }
  } else if (currentOledMode == OLED_UNAVAILABLE && unavailableOledTitle.length() > 0) {
    // The unavailable overlay shows the semantic title (e.g. "Automations").
    spec.text = unavailableOledTitle.c_str();
#if ENABLE_ESPNOW
  } else if (currentOledMode == OLED_ESPNOW) {
    // The conversation view shows the interaction mode ("ESPNOW: Text").
    const char* espnowTitle = oledEspNowHeaderTitle();
    if (espnowTitle && espnowTitle[0]) spec.text = espnowTitle;
#endif
  }
}

// DEBUG_DISPLAY only, before the bar draws: a screen that left ink in the
// header band (y 0-9; y 0-19 in portrait) is logged once per mode and
// orientation, since the bar would hide it. getPixel reads logical
// coordinates, so the band is the one the viewer sees at any rotation. This
// catches computed coordinates; the host guard (test_oled_header.py) checks
// literal ones in the sources.
static void oledHeaderBandCheck(Adafruit_SSD1306* display) {
  if (!display || !isDebugFlagSet(DEBUG_DISPLAY)) return;
  static uint32_t sReported[2][4] = {};  // [portrait] one bit per mode id below 128
  const int mode = (int)currentOledMode;
  uint32_t* reported = sReported[oledPortrait() ? 1 : 0];
  if (mode < 0 || mode >= 128 || (reported[mode >> 5] & (1u << (mode & 31)))) return;
  const int band = OLED_HEADER_HEIGHT;
  for (int y = 0; y < band; ++y) {
    for (int x = 0; x < SCREEN_WIDTH; ++x) {
      if (!display->getPixel(x, y)) continue;
      reported[mode >> 5] |= 1u << (mode & 31);
      DEBUG_DISPLAYF("[OLED_HEADER] mode %d drew in y0-%d (first lit pixel %d,%d)", mode, band - 1, x, y);
      return;
    }
  }
}

int oledRenderHeader(Adafruit_SSD1306* display) {
  static_assert(DISPLAY_WIDTH == oled_header::kWidth && oled_layout::kHeaderHeight == oled_header::kHeight,
                "the landscape header bar is laid out for a 128 x 10 band");
  if (!display) return OLED_HEADER_HEIGHT;
  OledHeaderSpec spec;
  oledHeaderDefaultSpec(spec);
  const OledModeEntry* entry = findOledMode(currentOledMode);
  if (entry && entry->headerFunc) entry->headerFunc(spec);
  OledHeaderStatus status;
  oledHeaderCollect(status);
  if (oledPortrait()) {
    oled_header::tall::Frame tall;
    oled_header::tall::compose(spec, status, oledGetCurrentModeName(), tall);
    oled_header::tall::draw(*display, tall, SCREEN_WIDTH, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK);
    sHeaderDrawnSig = oled_header::signature(status);
    return OLED_HEADER_HEIGHT;
  }
  oled_header::Frame frame;
  oled_header::compose(spec, status, oledGetCurrentModeName(), frame);
  oled_header::draw(*display, frame, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK);
  sHeaderDrawnSig = oled_header::signature(status);
  return OLED_HEADER_HEIGHT;
}

// =============================================================================
// Notifications Mode Display
// =============================================================================

static int sNotificationsScrollOffset = 0;
static int sNotificationsSelectedIndex = 0;
static bool sNotificationsShowingDetail = false;

// ---------------------------------------------------------------------------
// Notification config sub-tree (Y from the list view). Two flows on the
// settings-editor pick-list pattern:
//   My mutes     — any logged-in user; boolean toggle per kind; saves one
//                  bounded delta via `notifyusermute set <kind> <on|off>`.
//   Device kinds — admin only; A cycles all→admin→off per kind via
//                  `notifydevicekind <kind> <level>`.
// Kind pickers are family-first, so the complete catalog never renders as one
// flat wall. State lives at file scope so the central hint fallback switch can
// read it.
// ---------------------------------------------------------------------------
enum NcLevel : uint8_t { NC_NONE = 0, NC_ROOT, NC_FAM, NC_KINDS };
static NcLevel sNcLevel = NC_NONE;
static bool    sNcFlowDevice = false;    // false = My mutes, true = Device kinds
static bool    sNcIsAdmin = false;       // snapshotted on config entry
static int     sNcCursor = 0;
static int     sNcScroll = 0;
static size_t  sNcFamilyIndex = SIZE_MAX;  // selected provider ordinal
static NotifViewer sNcViewer;            // mute-mask snapshot for rendering
static uint32_t    sNcViewerGen = 0;

static void ncResolveViewer() {
  notifViewerResolve(gLocalDisplayAuthed ? gLocalDisplayUser.c_str() : "", sNcViewer);
  sNcViewerGen = notifPrefsGeneration();
}

static bool ncFamilyAt(int index, SystemEventCatalogFamilyInfo* out) {
  return index >= 0 &&
         systemEventCatalogFamilyAt(static_cast<size_t>(index), out);
}

static bool ncSelectedFamily(SystemEventCatalogFamilyInfo* out) {
  return systemEventCatalogFamilyAt(sNcFamilyIndex, out);
}

static int ncKindCount() {
  SystemEventCatalogFamilyInfo family{};
  return ncSelectedFamily(&family)
             ? static_cast<int>(family.kindCount)
             : 0;
}

static bool ncKindAt(int index, SystemEventCatalogKindInfo* out) {
  if (index < 0 || !out) return false;
  SystemEventCatalogFamilyInfo family{};
  return ncSelectedFamily(&family) &&
         systemEventCatalogFamilyKindAt(
             family.id, static_cast<size_t>(index), out);
}

// The committed save invalidated the prefs cache; only a successful command
// may replace the viewer snapshot used for the next redraw.
static void ncToggleMuteDone(bool ok, const char* /*reply*/, const void* /*context*/) {
  if (!ok) return;
  ncResolveViewer();
  oledMarkDirty();
}

// Toggle one kind in MY mute list through the shared bounded mutation path.
// This deliberately never rebuilds a whole-catalog command: that can exceed
// CMD_INPUT_MAX and historically copied the viewer through a four-word mask.
static void ncToggleMute(const SystemEventCatalogKindInfo& kind) {
  const uint8_t kindId = static_cast<uint8_t>(kind.id);
  const bool selectedWasMuted = eventKindMaskTest(sNcViewer.muteMask, kindId);
  String cmd = String("notifyusermute set ") + kind.name +
               (selectedWasMuted ? " off" : " on");
  (void)oledRunCommandAsync(cmd.c_str(), ncToggleMuteDone, nullptr);
}

static void ncCycleDeviceLevel(const SystemEventCatalogKindInfo& kind) {
  const uint8_t kindId = static_cast<uint8_t>(kind.id);
  uint8_t next = (uint8_t)((notifDeviceKindLevel(kindId) + 1) % 3);  // all→admin→off→all
  String cmd = String("notifydevicekind ") + kind.name + " " + notifLevelToken(next);
  executeOledCommand(cmd);
  // cmd_notifydevicekind updates the RAM masks before persisting, so the
  // very next notifDeviceKindLevel read renders the new value.
}

static void ncDraw() {
  // External pref changes (web edit mid-session) — refresh the mute snapshot.
  if (sNcLevel == NC_KINDS && !sNcFlowDevice && sNcViewerGen != notifPrefsGeneration()) {
    ncResolveViewer();
  }

  int y = OLED_CONTENT_START_Y;
  const int lineH = 10;
  // Rows below the title line, as many as end above the footer: 3 on the
  // 64 px OLED (a fourth row at y=51 sat under the footer), 9 on the P4X-EYE.
  const int visible = oledVisibleRows(lineH, lineH);
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);

  // Title
  oledDisplay->setCursor(0, y);
  if (sNcLevel == NC_ROOT)      oledDisplay->print("Notif config");
  else if (sNcLevel == NC_FAM)  oledDisplay->print(sNcFlowDevice ? "Device: family" : "Mutes: family");
  else {
    SystemEventCatalogFamilyInfo family{};
    oledDisplay->print(ncSelectedFamily(&family) ? family.label : "?");
  }
  y += lineH;

  int count;
  if (sNcLevel == NC_ROOT)     count = sNcIsAdmin ? 2 : 1;
  else if (sNcLevel == NC_FAM) count = static_cast<int>(systemEventCatalogFamilyCount());
  else                         count = ncKindCount();

  if (sNcCursor >= count) sNcCursor = count > 0 ? count - 1 : 0;
  if (sNcCursor < sNcScroll) sNcScroll = sNcCursor;
  if (sNcCursor >= sNcScroll + visible) sNcScroll = sNcCursor - visible + 1;

  for (int row = 0; row < visible; row++) {
    int i = sNcScroll + row;
    if (i >= count) break;
    oledDisplay->setCursor(0, y);
    oledDisplay->print(i == sNcCursor ? ">" : " ");
    oledDisplay->setCursor(8, y);
    if (sNcLevel == NC_ROOT) {
      oledDisplay->print(i == 0 ? "My mutes" : "Device kinds");
    } else if (sNcLevel == NC_FAM) {
      SystemEventCatalogFamilyInfo family{};
      oledDisplay->print(ncFamilyAt(i, &family) ? family.label : "?");
    } else {
      SystemEventCatalogKindInfo kind{};
      if (!ncKindAt(i, &kind)) {
        oledDisplay->print("?");
      } else if (!sNcFlowDevice) {
        // "[x] kind" — checkbox from my mute mask
        oledDisplay->print(eventKindMaskTest(
            sNcViewer.muteMask, static_cast<uint8_t>(kind.id)) ? "[x] " : "[ ] ");
        oledDisplay->printf("%.*s", max(1, oledCols() - 6), kind.name);
      } else {
        // "kind" + right-aligned level token
        const char* tok = notifLevelToken(
            notifDeviceKindLevel(static_cast<uint8_t>(kind.id)));
        oledDisplay->printf("%.*s", max(1, oledCols() - 2 - (int)strlen(tok)), kind.name);
        oledDisplay->setCursor(SCREEN_WIDTH - (int)strlen(tok) * 6, y);
        oledDisplay->print(tok);
      }
    }
    y += lineH;
  }
}

// Input while the config sub-tree is active. Consumes everything (X must not
// fall through to clear-all); B walks back up and exits at the root.
static bool ncHandleInput(uint32_t newlyPressed) {
  int count;
  if (sNcLevel == NC_ROOT)     count = sNcIsAdmin ? 2 : 1;
  else if (sNcLevel == NC_FAM) count = static_cast<int>(systemEventCatalogFamilyCount());
  else                         count = ncKindCount();

  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    if (sNcLevel == NC_KINDS) {
      SystemEventCatalogFamilyInfo family{};
      sNcLevel = NC_FAM;
      sNcCursor = ncSelectedFamily(&family)
                      ? static_cast<int>(sNcFamilyIndex)
                      : 0;
      sNcScroll = 0;
    }
    else if (sNcLevel == NC_FAM)   { sNcLevel = NC_ROOT; sNcCursor = 0; sNcScroll = 0; }
    else                           { sNcLevel = NC_NONE; }
    return true;
  }
  if (gNavEvents.up && sNcCursor > 0)          { sNcCursor--; return true; }
  if (gNavEvents.down && sNcCursor < count - 1) { sNcCursor++; return true; }
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    if (sNcLevel == NC_ROOT) {
      sNcFlowDevice = (sNcCursor == 1);
      if (!sNcFlowDevice) ncResolveViewer();
      sNcFamilyIndex = SIZE_MAX;
      sNcLevel = NC_FAM; sNcCursor = 0; sNcScroll = 0;
    } else if (sNcLevel == NC_FAM) {
      SystemEventCatalogFamilyInfo family{};
      if (ncFamilyAt(sNcCursor, &family) && family.kindCount > 0) {
        sNcFamilyIndex = static_cast<size_t>(sNcCursor);
        sNcLevel = NC_KINDS; sNcCursor = 0; sNcScroll = 0;
      }
    } else {
      SystemEventCatalogKindInfo kind{};
      if (ncKindAt(sNcCursor, &kind)) {
        if (sNcFlowDevice) ncCycleDeviceLevel(kind);
        else               ncToggleMute(kind);
      }
    }
    return true;
  }
  return true;  // consume everything else while config is open
}

// Helper to get source name string
static const char* getNotificationSourceName(uint8_t source) {
  switch (source) {
    case NOTIF_SOURCE_CLI:    return "CLI";
    case NOTIF_SOURCE_OLED:   return "OLED";
    case NOTIF_SOURCE_WEB:    return "Web";
    case NOTIF_SOURCE_VOICE:  return "Voice";
    case NOTIF_SOURCE_REMOTE: return "Remote";
    case NOTIF_SOURCE_SYSTEM: return "System";
    case NOTIF_SOURCE_G2:     return "G2";
    default: return "Unknown";
  }
}

void displayNotifications() {
  if (!oledDisplay) return;

  // Config sub-tree curtain — MUST precede the count==0 early-out below,
  // which would otherwise mask the config screen on an empty queue.
  if (sNcLevel != NC_NONE) {
    ncDraw();
    return;
  }

  int count = oledNotificationCount();
  
  // Content starts after header
  int startY = OLED_CONTENT_START_Y;
  int lineHeight = 10;
  int maxVisible = (oledContentBottom() + 1 - startY) / lineHeight;  // 4 items; 8 in portrait
  
  if (count == 0) {
    oledDisplay->setCursor(0, startY + 10);
    oledDisplay->print("No notifications");
    sNotificationsShowingDetail = false;
    return;
  }
  
  // Clamp selected index
  if (sNotificationsSelectedIndex >= count) {
    sNotificationsSelectedIndex = count - 1;
  }
  if (sNotificationsSelectedIndex < 0) {
    sNotificationsSelectedIndex = 0;
  }
  
  // Show detail view if A was pressed
  if (sNotificationsShowingDetail) {
    const OledNotification* notif = oledNotificationGet(sNotificationsSelectedIndex);
    if (!notif) {
      sNotificationsShowingDetail = false;
      return;
    }
    
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);

    int y = startY;

    // Line 1: Source + timestamp (left) and n/N counter (right)
    char counterBuf[8];
    snprintf(counterBuf, sizeof(counterBuf), "%d/%d",
             sNotificationsSelectedIndex + 1, count);
    int counterX = SCREEN_WIDTH - (int)strlen(counterBuf) * 6;
    oledDisplay->setCursor(counterX, y);
    oledDisplay->print(counterBuf);

    oledDisplay->setCursor(0, y);
    oledDisplay->print(getNotificationSourceName(notif->source));
    // Portrait: the age goes on its own row (the counter shares the first).
    if (oledPortrait()) y += 9;
    oledDisplay->setCursor(oledPortrait() ? 0 : oledDisplay->getCursorX(), y);

    // Show elapsed time
    uint32_t elapsed = (millis() - notif->timestampMs) / 1000;
    if (elapsed < 60) {
      oledDisplay->print(" ");
      oledDisplay->print((int)elapsed);
      oledDisplay->print("s ago");
    } else if (elapsed < 3600) {
      oledDisplay->print(" ");
      oledDisplay->print((int)(elapsed / 60));
      oledDisplay->print("m ago");
    }
    y += 9;
    
    // Line 2: Subsource (IP/device/MAC) if present
    if (notif->subsource[0]) {
      oledDisplay->setCursor(0, y);
      if (!oledPortrait()) oledDisplay->print("From: ");
      const int room = oledPortrait() ? oledCols() : 19;
      char subsourceBuf[20];
      strncpy(subsourceBuf, notif->subsource, room);
      subsourceBuf[room] = '\0';
      oledDisplay->print(subsourceBuf);
      y += 9;
    }
    
    // Separator
    oledDisplay->drawFastHLine(0, y, SCREEN_WIDTH, DISPLAY_COLOR_WHITE);
    y += 2;
    
    // Message (word-wrapped, up to 3 lines; as many as fit in portrait)
    oledDisplay->setCursor(0, y);
    int charsPerLine = oledCols();
    const int maxLines = oledPortrait() ? (oledContentBottom() + 1 - y) / 8 : 3;
    int linesShown = 0;
    int msgLen = strlen(notif->message);
    for (int i = 0; i < msgLen && linesShown < maxLines; ) {
      int lineEnd = i + charsPerLine;
      if (lineEnd >= msgLen) {
        // Last line
        oledDisplay->print(&notif->message[i]);
        break;
      }
      // Find last space before lineEnd
      int breakPos = lineEnd;
      for (int j = lineEnd; j > i; j--) {
        if (notif->message[j] == ' ') {
          breakPos = j;
          break;
        }
      }
      // Print line
      char lineBuf[32];
      int lineLen = breakPos - i;
      if (lineLen > 31) lineLen = 31;
      strncpy(lineBuf, &notif->message[i], lineLen);
      lineBuf[lineLen] = '\0';
      oledDisplay->println(lineBuf);
      i = breakPos + 1;  // Skip space
      linesShown++;
    }
    
    return;
  }
  
  // List view - clamp scroll offset to keep selection visible
  if (sNotificationsSelectedIndex < sNotificationsScrollOffset) {
    sNotificationsScrollOffset = sNotificationsSelectedIndex;
  }
  if (sNotificationsSelectedIndex >= sNotificationsScrollOffset + maxVisible) {
    sNotificationsScrollOffset = sNotificationsSelectedIndex - maxVisible + 1;
  }
  
  // Draw notifications (newest first)
  for (int i = 0; i < maxVisible && (sNotificationsScrollOffset + i) < count; i++) {
    int notifIdx = sNotificationsScrollOffset + i;
    const OledNotification* notif = oledNotificationGet(notifIdx);
    if (!notif) continue;
    
    int y = startY + i * lineHeight;
    bool isSelected = (notifIdx == sNotificationsSelectedIndex);
    
    // Highlight selected item
    if (isSelected) {
      oledDisplay->fillRect(0, y, SCREEN_WIDTH - 10, lineHeight - 1, DISPLAY_COLOR_WHITE);
      oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
    } else {
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    }
    
    // Level indicator
    char levelChar = ' ';
    if (notif->level == 1) levelChar = '+';  // success
    else if (notif->level == 2) levelChar = '!';  // warning
    else if (notif->level == 3) levelChar = 'X';  // error
    
    // Unread indicator
    if (!notif->read && !isSelected) {
      oledDisplay->fillCircle(2, y + 3, 2, isSelected ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE);
    }
    
    oledDisplay->setCursor(6, y + 1);
    oledDisplay->print(levelChar);
    oledDisplay->print(' ');
    
    // Truncate message to fit (18 glyphs; 7 in portrait)
    const int room = oledCols() - 3;
    char msgBuf[20];
    strncpy(msgBuf, notif->message, room);
    msgBuf[room] = '\0';
    oledDisplay->print(msgBuf);
    
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  }
  
  // Scroll indicators
  if (sNotificationsScrollOffset > 0) {
    oledDisplay->setCursor(SCREEN_WIDTH - 8, startY);
    oledDisplay->print("\x18");  // Up arrow
  }
  if (sNotificationsScrollOffset + maxVisible < count) {
    oledDisplay->setCursor(SCREEN_WIDTH - 8, startY + (maxVisible - 1) * lineHeight);
    oledDisplay->print("\x19");  // Down arrow
  }
  
  // Mark all as read when viewing
  oledNotificationMarkAllRead();
}

bool handleNotificationsInput(int deltaX, int deltaY, uint32_t newlyPressed) {
  int count = oledNotificationCount();

  // Route everything to the config sub-tree while it's open.
  if (sNcLevel != NC_NONE) {
    return ncHandleInput(newlyPressed);
  }

  // Y from the list view: enter notification config. Guest gate first (the
  // whole sub-tree is mutation), then a real login — the OLED AuthBypass
  // identity isn't a roster account, so both commands would fail anyway.
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y) && !sNotificationsShowingDetail) {
    if (oledGuestBlocksMutate()) return true;
    if (!gLocalDisplayAuthed) {
      oledToastShow("Login required", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      return true;
    }
    sNcIsAdmin = isAdminUser(gLocalDisplayUser);  // snapshot once, not per frame
    ncResolveViewer();
    sNcFamilyIndex = SIZE_MAX;
    sNcLevel = NC_ROOT;
    sNcCursor = 0;
    sNcScroll = 0;
    return true;
  }

  // B button: Back from detail view or exit notifications
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    if (sNotificationsShowingDetail) {
      sNotificationsShowingDetail = false;
      return true;
    }
    return false;  // Let caller handle exit
  }
  
  // A button: Show detail view
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    if (!sNotificationsShowingDetail && count > 0) {
      sNotificationsShowingDetail = true;
      return true;
    }
    return false;
  }
  
  // X button: Clear all notifications (only in list view)
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X) && !sNotificationsShowingDetail) {
    // Clearing is a mutation. This path calls oledNotificationClear() directly
    // (not via a command), so it bypasses the command-layer guest gate —
    // guard it here so a view-only guest gets the toast instead of wiping the
    // queue. Viewing/scrolling (A/B/up/down above) stays allowed.
    if (oledGuestBlocksMutate()) return true;
    oledNotificationClear();
    sNotificationsScrollOffset = 0;
    sNotificationsSelectedIndex = 0;
    return true;
  }
  
  // In detail view: up/down scrolls between notifications. LEFT/RIGHT are
  // reserved for back/forward (B on ANO encoder) — must NOT be consumed
  // here or the centralized B-back fall-through never fires and the user
  // gets stuck on the page.
  if (sNotificationsShowingDetail) {
    if (gNavEvents.up && sNotificationsSelectedIndex > 0) {
      sNotificationsSelectedIndex--;
      return true;
    }
    if (gNavEvents.down && sNotificationsSelectedIndex < count - 1) {
      sNotificationsSelectedIndex++;
      return true;
    }
    return false;
  }

  // List view navigation (same rationale: up/down only, no axis conflation)
  if (gNavEvents.up && sNotificationsSelectedIndex > 0) {
    sNotificationsSelectedIndex--;
    return true;
  }
  if (gNavEvents.down && sNotificationsSelectedIndex < count - 1) {
    sNotificationsSelectedIndex++;
    return true;
  }
  
  // B button: Let global handler call oledMenuBack()
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    return false;
  }
  
  return false;
}

static bool notificationsRegisteredInputHandler(int deltaX, int deltaY, uint32_t newlyPressed) {
  return handleNotificationsInput(deltaX, deltaY, newlyPressed);
}

// Reset the config sub-tree on forward entry so a Home-escape mid-config
// can't leak state into the next visit (automationsOnEnter idiom).
static void notificationsOnEnter(bool isForward) {
  if (isForward) {
    sNcLevel = NC_NONE;
    sNcFamilyIndex = SIZE_MAX;
  }
}

// Columns: mode, name, iconName, displayFunc, availFunc, inputFunc, showInMenu, menuOrder, hints, onEnter
static const OledModeEntry kNotificationsModes[] = {
  { OLED_NOTIFICATIONS, "Notifications", "notify_sensor", displayNotifications, nullptr, notificationsRegisteredInputHandler, false, -1, nullptr, notificationsOnEnter },
};

REGISTER_OLED_MODE_MODULE(kNotificationsModes, sizeof(kNotificationsModes) / sizeof(kNotificationsModes[0]), "Notifications");

// =============================================================================
// Content Area System Implementation
// =============================================================================

// The content rows a scrolling page shows: the whole content area in
// landscape, y21-105 in portrait (y106 stays blank above the footer rule).
static int oledContentViewH() {
  return oledPortrait() ? oledContentBottom() - OLED_CONTENT_START_Y + 1 : OLED_CONTENT_HEIGHT;
}

void oledContentInit(OledContentArea* ctx, Adafruit_SSD1306* display) {
  if (!ctx) return;
  
  ctx->display = display;
  ctx->scrollOffset = 0;
  ctx->contentHeight = 0;
  ctx->cursorY = 0;
  ctx->needsScroll = false;
  ctx->scrollAtTop = true;
  ctx->scrollAtBottom = true;
}

void oledContentBegin(OledContentArea* ctx) {
  if (!ctx || !ctx->display) return;

  // Clear content area only (between header and footer)
  ctx->display->fillRect(0, OLED_CONTENT_START_Y, SCREEN_WIDTH, oledContentViewH(), DISPLAY_COLOR_BLACK);

  // cursorY is content-relative (0 = top of content area).
  // scrollOffset is how many pixels of content are hidden above the top edge.
  // Screen Y = OLED_CONTENT_START_Y + cursorY - scrollOffset.
  ctx->cursorY      = 0;
  ctx->contentHeight = 0;
  // scrollOffset is intentionally NOT reset here so scroll position persists between frames.
}

void oledContentEnd(OledContentArea* ctx) {
  if (!ctx || !ctx->display) return;

  // Update scroll state after all content has been measured
  oledContentUpdateScroll(ctx);

  // Draw scroll indicators using SSD1306 font arrows
  if (ctx->needsScroll) {
    const int indicatorX = SCREEN_WIDTH - 6;
    ctx->display->setTextColor(DISPLAY_COLOR_WHITE);

    // Up arrow at top of content area when not at the beginning
    if (!ctx->scrollAtTop) {
      ctx->display->setCursor(indicatorX, OLED_CONTENT_START_Y);
      ctx->display->print('\x18');  // ↑
    }

    // Down arrow at bottom of content area when more content remains
    if (!ctx->scrollAtBottom) {
      ctx->display->setCursor(indicatorX, OLED_CONTENT_START_Y + oledContentViewH() - 8);
      ctx->display->print('\x19');  // ↓
    }
  }
}

void oledContentSetCursor(OledContentArea* ctx, int16_t x, int16_t y) {
  if (!ctx || !ctx->display) return;

  // y is content-relative; translate to screen coordinates
  int16_t screenY = OLED_CONTENT_START_Y + y - ctx->scrollOffset;
  const int16_t topClip    = OLED_CONTENT_START_Y - 8;
  const int16_t bottomClip = OLED_CONTENT_START_Y + oledContentViewH();

  if (screenY >= topClip && screenY < bottomClip) {
    ctx->display->setCursor(x, screenY);
  }

  ctx->cursorY = y;  // Track content-relative position
}

void oledContentPrint(OledContentArea* ctx, const char* text, bool newline) {
  if (!ctx || !ctx->display || !text) return;

  // Translate content-relative cursorY to screen Y
  int16_t screenY = OLED_CONTENT_START_Y + ctx->cursorY - ctx->scrollOffset;
  const int16_t topClip    = OLED_CONTENT_START_Y - 8;
  const int16_t bottomClip = OLED_CONTENT_START_Y + oledContentViewH();

  if (oledPortrait()) {
    // Portrait: a line longer than the 10-cell row continues on the rows
    // under it (wrapped at a space where it can be), each its own 8 px row,
    // so nothing runs off the 64 px width.
    const auto lines = oled_message::wrap(text, oledCols(), 6);
    const int count = lines.count ? lines.count : 1;
    for (int i = 0; i < lines.count; ++i) {
      const int16_t rowY = screenY + 8 * i;
      if (rowY >= topClip && rowY < bottomClip) {
        ctx->display->setCursor(0, rowY);
        ctx->display->print(lines.text[i]);
      }
    }
    ctx->cursorY += 8 * count;
    if (ctx->cursorY > ctx->contentHeight) ctx->contentHeight = ctx->cursorY;
    return;
  }

  if (screenY >= topClip && screenY < bottomClip) {
    ctx->display->setCursor(0, screenY);
    if (newline) {
      ctx->display->println(text);
    } else {
      ctx->display->print(text);
    }
  }

  // Advance content-relative cursor by one text-size-1 line height
  ctx->cursorY += 8;

  // Track total content height (content-relative)
  if (ctx->cursorY > ctx->contentHeight) {
    ctx->contentHeight = ctx->cursorY;
  }
}

void oledContentPrintAt(OledContentArea* ctx, int16_t x, int16_t y, const char* text) {
  if (!ctx || !ctx->display || !text) return;

  // y is content-relative; translate to screen coordinates
  int16_t screenY = OLED_CONTENT_START_Y + y - ctx->scrollOffset;
  const int16_t topClip    = OLED_CONTENT_START_Y - 8;
  const int16_t bottomClip = OLED_CONTENT_START_Y + oledContentViewH();

  if (screenY >= topClip && screenY < bottomClip) {
    ctx->display->setCursor(x, screenY);
    ctx->display->print(text);
  }

  // Track content height (y is content-relative, add one line height)
  if (y + 8 > ctx->contentHeight) {
    ctx->contentHeight = y + 8;
  }
}

// scrollUp: user pressed UP — wants to see content above the current view.
// Decreases scrollOffset (fewer pixels hidden at top).
void oledContentScrollUp(OledContentArea* ctx, int lines) {
  if (!ctx) return;

  ctx->scrollOffset -= (lines * 8);
  if (ctx->scrollOffset < 0) ctx->scrollOffset = 0;

  oledContentUpdateScroll(ctx);
}

// scrollDown: user pressed DOWN — wants to see content below the current view.
// Increases scrollOffset (more pixels hidden at top, revealing content below).
void oledContentScrollDown(OledContentArea* ctx, int lines) {
  if (!ctx) return;

  ctx->scrollOffset += (lines * 8);

  int maxOffset = ctx->contentHeight - oledContentViewH();
  if (maxOffset < 0) maxOffset = 0;
  if (ctx->scrollOffset > maxOffset) ctx->scrollOffset = maxOffset;

  oledContentUpdateScroll(ctx);
}

void oledContentUpdateScroll(OledContentArea* ctx) {
  if (!ctx) return;

  ctx->needsScroll   = (ctx->contentHeight > oledContentViewH());
  ctx->scrollAtTop   = (ctx->scrollOffset == 0);

  int maxOffset = ctx->contentHeight - oledContentViewH();
  if (maxOffset < 0) maxOffset = 0;
  ctx->scrollAtBottom = (ctx->scrollOffset >= maxOffset);
}

// =============================================================================
// Modular Scrolling System Implementation
// =============================================================================

void oledScrollInit(OledScrollState* state, const char* title, int visibleLines) {
  if (!state) return;
  
  state->itemCount = 0;
  state->selectedIndex = 0;
  state->scrollOffset = 0;
  state->visibleLines = visibleLines > 0 ? visibleLines : oledVisibleRows(10, 1, 4);
  state->wrapAround = false;  // menus clamp at top/bottom (no wrap-around)
  state->title = title;  // Store pointer directly
  state->footer = nullptr;
  state->refreshCounter = 0;
  
  // Split-pane defaults (0 = full-width mode)
  state->listWidth = 0;
  state->separatorX = 0;
  state->iconSize = 32;
  state->singleLineItems = false;
  state->rightPaneDraw = nullptr;
  state->landscapeVisibleLines = 0;
  state->initInPortrait = oledPortrait();

  // Clear all items
  for (int i = 0; i < OLED_SCROLL_MAX_ITEMS; i++) {
    state->items[i].line1 = nullptr;
    state->items[i].line2 = nullptr;
    state->items[i].isSelectable = true;
    state->items[i].isHighlighted = false;
    state->items[i].userData = nullptr;
    state->items[i].icon = 0;
    state->items[i].iconName = nullptr;
    state->items[i].validationKey = 0;
  }
}

bool oledScrollAddItem(OledScrollState* state, const char* line1, const char* line2, 
                       bool selectable, void* userData) {
  if (!state || state->itemCount >= OLED_SCROLL_MAX_ITEMS) return false;
  
  int idx = state->itemCount;
  state->items[idx].line1 = line1;  // Store pointer directly (no copy)
  state->items[idx].line2 = line2;  // Store pointer directly (no copy)
  state->items[idx].isSelectable = selectable;
  state->items[idx].isHighlighted = false;
  state->items[idx].userData = userData;
  state->items[idx].icon = 0;
  state->items[idx].iconName = nullptr;
  state->items[idx].validationKey = state->refreshCounter;  // Mark with current refresh cycle
  
  state->itemCount++;
  return true;
}

void oledScrollClear(OledScrollState* state) {
  if (!state) return;
  state->itemCount = 0;
  state->selectedIndex = 0;
  state->scrollOffset = 0;
  state->refreshCounter++;  // Increment to invalidate old pointers
}

void oledScrollClearKeepSelection(OledScrollState* state) {
  if (!state) return;
  state->itemCount = 0;
  state->refreshCounter++;  // Invalidate old pointers
  // selectedIndex / scrollOffset deliberately preserved across the rebuild; they
  // are clamped back into range by oledScrollClampSelection() (auto-called from
  // oledScrollHandleNav / oledScrollRenderSimple, or explicitly by manual renders).
}

void oledScrollClampSelection(OledScrollState* state) {
  if (!state) return;
  if (state->itemCount <= 0) {
    state->selectedIndex = 0;
    state->scrollOffset = 0;
    return;
  }
  if (state->selectedIndex >= state->itemCount) state->selectedIndex = state->itemCount - 1;
  if (state->selectedIndex < 0) state->selectedIndex = 0;
  // Keep the selection inside the visible window.
  if (state->visibleLines > 0) {
    if (state->scrollOffset > state->selectedIndex) state->scrollOffset = state->selectedIndex;
    if (state->selectedIndex >= state->scrollOffset + state->visibleLines) {
      state->scrollOffset = state->selectedIndex - state->visibleLines + 1;
    }
    int maxOff = state->itemCount - state->visibleLines;
    if (maxOff < 0) maxOff = 0;
    if (state->scrollOffset > maxOff) state->scrollOffset = maxOff;
    if (state->scrollOffset < 0) state->scrollOffset = 0;
  }
}

void oledScrollUp(OledScrollState* state) {
  if (!state || state->itemCount == 0) return;
  
  if (state->selectedIndex > 0) {
    state->selectedIndex--;
  } else if (state->wrapAround) {
    state->selectedIndex = state->itemCount - 1;
  }
  
  // Adjust scroll offset if selection moved above visible area
  if (state->selectedIndex < state->scrollOffset) {
    state->scrollOffset = state->selectedIndex;
  }
  
  // Adjust scroll offset if selection moved below visible area (wrap case)
  if (state->wrapAround && state->selectedIndex == state->itemCount - 1) {
    state->scrollOffset = max(0, state->itemCount - state->visibleLines);
  }
}

void oledScrollDown(OledScrollState* state) {
  if (!state || state->itemCount == 0) return;
  
  if (state->selectedIndex < state->itemCount - 1) {
    state->selectedIndex++;
  } else if (state->wrapAround) {
    state->selectedIndex = 0;
  }
  
  // Adjust scroll offset if selection moved below visible area
  if (state->selectedIndex >= state->scrollOffset + state->visibleLines) {
    state->scrollOffset = state->selectedIndex - state->visibleLines + 1;
  }
  
  // Adjust scroll offset if selection moved above visible area (wrap case)
  if (state->wrapAround && state->selectedIndex == 0) {
    state->scrollOffset = 0;
  }
}

void oledScrollPageUp(OledScrollState* state) {
  if (!state || state->itemCount == 0) return;
  
  state->selectedIndex = max(0, state->selectedIndex - state->visibleLines);
  state->scrollOffset = max(0, state->scrollOffset - state->visibleLines);
}

void oledScrollPageDown(OledScrollState* state) {
  if (!state || state->itemCount == 0) return;
  
  state->selectedIndex = min(state->itemCount - 1, state->selectedIndex + state->visibleLines);
  state->scrollOffset = min(max(0, state->itemCount - state->visibleLines), 
                            state->scrollOffset + state->visibleLines);
}

OledScrollItem* oledScrollGetSelected(OledScrollState* state) {
  if (!state || state->itemCount == 0) return nullptr;
  if (state->selectedIndex < 0 || state->selectedIndex >= state->itemCount) return nullptr;
  return &state->items[state->selectedIndex];
}

OledScrollItem* oledScrollGetItem(OledScrollState* state, int index) {
  if (!state || index < 0 || index >= state->itemCount) return nullptr;
  return &state->items[index];
}

bool oledScrollHandleNav(OledScrollState* state, bool leftRightNav) {
  if (!state || state->itemCount == 0) return false;
  oledScrollClampSelection(state);  // fix a stale cursor after a keep-selection rebuild
  bool handled = false;
  if (gNavEvents.up || (leftRightNav && gNavEvents.left)) {
    oledScrollUp(state);
    handled = true;
  } else if (gNavEvents.down || (leftRightNav && gNavEvents.right)) {
    oledScrollDown(state);
    handled = true;
  }
  return handled;
}

int oledScrollCalculateVisibleLines(int displayHeight, int textSize, bool hasTitle, bool hasFooter) {
  int lineHeight = 8 * textSize;  // 8 pixels per line for size 1
  // Use content area height instead of full display height (reserves space for global footer)
  int availableHeight = OLED_CONTENT_HEIGHT;
  
  if (hasTitle) availableHeight -= lineHeight + 2;  // Title + spacing
  if (hasFooter) availableHeight -= lineHeight;  // Mode-specific footer (deprecated, use global footer)
  
  // Each list item takes 2 lines (line1 + line2)
  int itemHeight = lineHeight * 2;
  return max(1, availableHeight / itemHeight);
}

void oledScrollFitRowsTo(OledScrollState* state, int rowHeight, int topY) {
  if (!state || rowHeight <= 0) return;
  const int fit = max(1, (oledContentBottom() - topY + 1) / rowHeight);
  if (state->visibleLines != fit) {
    state->visibleLines = fit;
    oledScrollClampSelection(state);
  }
}

void oledScrollSetSplitPane(OledScrollState* state, int listWidth, int separatorX, int iconSize) {
  if (!state) return;
  state->listWidth = listWidth;
  state->separatorX = separatorX;
  state->iconSize = iconSize;
  state->singleLineItems = true;  // Split-pane defaults to single-line items
}

// The list's row count for the orientation it is drawn in: a portrait
// renderer sets its own count and keeps the screen's, which comes back as soon
// as the list is drawn in landscape again. Navigation reads visibleLines, so
// it pages by the rows on the screen.
static void oledScrollFitRows(OledScrollState* state, int portraitRows, int landscapeFit) {
  const int before = state->visibleLines;
  if (portraitRows > 0) {
    if (state->landscapeVisibleLines == 0) state->landscapeVisibleLines = state->visibleLines;
    state->visibleLines = portraitRows;
  } else {
    if (state->landscapeVisibleLines > 0) {
      state->visibleLines = state->landscapeVisibleLines;
      state->landscapeVisibleLines = 0;
    }
    // A list set up in portrait asked for portrait rows: in landscape it gets
    // at most the rows that fit (its own count was never a landscape one).
    if (state->initInPortrait) {
      if (landscapeFit > 0 && state->visibleLines > landscapeFit) state->visibleLines = landscapeFit;
      state->initInPortrait = false;
    }
  }
  if (state->visibleLines != before) oledScrollClampSelection(state);
}

// Portrait scrollbar: a 1 px track at x63 and a 2 px thumb at x62-63 over
// [top, top + span), drawn only when the list overflows.
static void oledScrollDrawPortraitBar(Adafruit_SSD1306* display, int top, int span, int visible,
                                      int total, int first) {
  if (total <= visible) return;
  const auto thumb = oled_layout::scrollThumb(top, span, visible, total, first);
  const int x = SCREEN_WIDTH - 1;
  if (thumb.y > top) display->drawFastVLine(x, top, thumb.y - top, DISPLAY_COLOR_WHITE);
  display->fillRect(x - 1, thumb.y, 2, thumb.h, DISPLAY_COLOR_WHITE);
  const int below = top + span - (thumb.y + thumb.h);
  if (below > 0) display->drawFastVLine(x, thumb.y + thumb.h, below, DISPLAY_COLOR_WHITE);
}

// Portrait lists (64 x 128). The split pane turns into a stacked pane: the
// selected item's 32 x 32 icon at (16, 22) with its badge and status dot to
// the right, a rule on y55, then 10 px rows from y57 (5 visible). Full-width
// lists keep their two-line items, 16 px each (5 visible), the selected one
// inverted across x0-60. Text sits on the 10-cell grid from x1.
static void oledScrollRenderPortrait(Adafruit_SSD1306* display, OledScrollState* state,
                                     bool showScrollbar, bool showSelection) {
  namespace P = oled_layout::portrait;
  const bool splitPane = state->listWidth > 0;
  const int bottom = oledContentBottom();
  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  if (splitPane) {
    const int top = P::kPaneListY;
    const int rows = (bottom - top + 2) / P::kListRowH;
    oledScrollFitRows(state, rows, 0);
    if (state->itemCount > 0) {
      OledScrollItem* selected = &state->items[state->selectedIndex];
      if (selected->iconName && selected->iconName[0] != '\0') {
        oledDrawIcon(display, selected->iconName, P::kPaneIconX, P::kPaneIconY, DISPLAY_COLOR_WHITE);
      }
      // The decorator puts its badge column 3 px right of areaX - 4.
      if (state->rightPaneDraw) state->rightPaneDraw(display, selected, P::kPaneBadgeX + 1, P::kPaneIconY, 32);
    }
    display->drawFastHLine(0, P::kPaneRuleY, SCREEN_WIDTH, DISPLAY_COLOR_WHITE);
    const int end = min(state->itemCount, state->scrollOffset + state->visibleLines);
    int y = top;
    for (int i = state->scrollOffset; i < end; ++i, y += P::kListRowH) {
      const bool inverse = showSelection && i == state->selectedIndex;
      if (inverse) display->fillRect(0, y, P::kListSelectW, P::kListRowH - 1, DISPLAY_COLOR_WHITE);
      const uint16_t ink = inverse ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
      oledTextFieldDraw(display, P::kTextX, y + 1, P::kListSelectW - P::kTextX - 1, state->items[i].line1,
                        ink, ink, inverse, state);
    }
    display->setTextColor(DISPLAY_COLOR_WHITE);
    oledScrollDrawPortraitBar(display, top, bottom - top + 1, state->visibleLines, state->itemCount,
                              state->scrollOffset);
    return;
  }
  int top = OLED_CONTENT_START_Y;
  if (state->title && state->title[0] != '\0') {
    oledTextFieldDraw(display, P::kTextX, top, P::kTextLastX, state->title, DISPLAY_COLOR_WHITE,
                      DISPLAY_COLOR_WHITE, false, state);
    top += 10;
  }
  const int itemH = 16;
  const int rows = max(1, (bottom - top + 1) / itemH);
  oledScrollFitRows(state, rows, 0);
  const int end = min(state->itemCount, state->scrollOffset + state->visibleLines);
  int y = top;
  for (int i = state->scrollOffset; i < end; ++i, y += itemH) {
    OledScrollItem* item = &state->items[i];
    const bool inverse = showSelection && i == state->selectedIndex;
    if (inverse) display->fillRect(0, y, P::kListSelectW, itemH, DISPLAY_COLOR_WHITE);
    const uint16_t ink = inverse ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
    const int textW = P::kListSelectW - P::kTextX - 1;
    oledTextFieldDraw(display, P::kTextX, y, textW,
                      (item->line1 && item->line1[0] != '\0') ? item->line1 : "---", ink, ink, inverse, state);
    oledTextFieldDraw(display, P::kTextX, y + 8, textW, item->line2, ink, ink, inverse, state);
  }
  display->setTextColor(DISPLAY_COLOR_WHITE);
  if (showScrollbar) {
    oledScrollDrawPortraitBar(display, top, bottom - top + 1, state->visibleLines, state->itemCount,
                              state->scrollOffset);
  }
}

void oledScrollRender(Adafruit_SSD1306* display, OledScrollState* state, 
                      bool showScrollbar, bool showSelection,
                      const OledFooterHints* footerHints) {
  if (!display || !state) return;
  if (oledPortrait()) {
    oledScrollRenderPortrait(display, state, showScrollbar, showSelection);
    if (footerHints) oledRenderFooter(display, footerHints);
    return;
  }
  {
    // The rows that fit this landscape canvas: 10 px rows in a split pane,
    // 16 px items (under an optional title) in a full-width list.
    const bool split = state->listWidth > 0;
    const bool titled = !split && state->title && state->title[0] != '\0';
    const int top = OLED_CONTENT_START_Y + (split ? 1 : (titled ? 10 : 0));
    const int fit = split ? (oledContentBottom() - top + 2) / 10 : (oledContentBottom() - top + 1) / 16;
    oledScrollFitRows(state, 0, max(1, fit));
  }
  
  bool splitPane = (state->listWidth > 0);
  int lineHeight = 8;  // For text size 1
  int itemHeight = splitPane ? 10 : (lineHeight * 2);  // Single-line or two-line
  
  // Starting Y position: the content area, under the global header (drawn
  // over y 0-9 after the mode). The full-width title used to start at y=0,
  // hidden by the header, with its items running into the footer.
  int yPos = OLED_CONTENT_START_Y + (splitPane ? 1 : 0);
  
  // Draw title if present (full-width mode only; split-pane uses global header)
  if (!splitPane && state->title && state->title[0] != '\0') {
    display->setTextSize(1);
    display->setCursor(0, yPos);
    display->print(state->title);
    yPos += lineHeight + 2;
  }
  
  // Draw vertical separator for split-pane
  if (splitPane && state->separatorX > 0) {
    display->drawFastVLine(state->separatorX, OLED_CONTENT_START_Y, OLED_CONTENT_HEIGHT, DISPLAY_COLOR_WHITE);
  }
  
  // Calculate visible range
  int visibleStart = state->scrollOffset;
  int visibleEnd = min(state->itemCount, state->scrollOffset + state->visibleLines);
  const bool scrollbarShown = !splitPane && showScrollbar && state->itemCount > state->visibleLines;
  
  display->setTextSize(1);
  
  // Draw visible items
  for (int i = visibleStart; i < visibleEnd; i++) {
    OledScrollItem* item = &state->items[i];
    bool isSelected = (i == state->selectedIndex);
    
    if (splitPane) {
      // Split-pane mode: inverse highlight, single line
      if (showSelection && isSelected) {
        display->fillRect(0, yPos, state->listWidth - 1, itemHeight - 1, DISPLAY_COLOR_WHITE);
        display->setTextColor(DISPLAY_COLOR_BLACK);
      } else {
        display->setTextColor(DISPLAY_COLOR_WHITE);
      }
      
      // The label is confined to the highlight bar: it never crosses the pane
      // separator or the icon pane; the selected row reveals a long label by
      // scrolling (OLED_TextField.h).
      {
        const bool inverse = showSelection && isSelected;
        const uint16_t ink = inverse ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
        oledTextFieldDraw(display, 2, yPos + 1, state->listWidth - 3, item->line1,
                          ink, ink, inverse, state);
      }

      yPos += itemHeight;
    } else {
      // Full-width mode: selection bar, two declared lines. Each line is its
      // own bounded field, ending before the scrollbar's columns; a selected
      // row's long lines scroll, never wrap into a third line.
      const bool inverse = showSelection && isSelected;
      if (inverse) display->fillRect(0, yPos, 3, lineHeight * 2, DISPLAY_COLOR_WHITE);
      const int textX = inverse ? 5 : 0;
      const int textW = SCREEN_WIDTH - textX - (scrollbarShown ? 2 : 0);  // the scrollbar's two columns
      oledTextFieldDraw(display, textX, yPos, textW,
                        (item->line1 && item->line1[0] != '\0') ? item->line1 : "---",
                        inverse ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE,
                        DISPLAY_COLOR_WHITE, inverse, state);
      yPos += lineHeight;
      oledTextFieldDraw(display, textX, yPos, textW, item->line2,
                        DISPLAY_COLOR_WHITE, DISPLAY_COLOR_WHITE, inverse, state);
      yPos += lineHeight;
    }
  }
  
  // Reset text color
  display->setTextColor(DISPLAY_COLOR_WHITE);
  
  // Draw selected item's icon + optional right-pane decoration (split-pane only)
  if (splitPane && state->itemCount > 0) {
    OledScrollItem* selected = &state->items[state->selectedIndex];
    int iconAreaX = state->separatorX + 4;
    int iconY = OLED_CONTENT_START_Y + (OLED_CONTENT_HEIGHT - state->iconSize) / 2;
    if (selected->iconName && selected->iconName[0] != '\0') {
      int iconX = iconAreaX + (SCREEN_WIDTH - iconAreaX - state->iconSize) / 2;
      oledDrawIcon(display, selected->iconName, iconX, iconY, DISPLAY_COLOR_WHITE);
    }
    // Right-pane decorator (e.g. availability badge + status text). Drawn after
    // the icon so it can overlay a corner badge and place text below the icon.
    if (state->rightPaneDraw) {
      state->rightPaneDraw(display, selected, iconAreaX, iconY, state->iconSize);
    }
  }
  
  // Draw scroll indicators
  if (state->itemCount > state->visibleLines) {
    if (splitPane) {
      // Arrow indicators near separator
      int arrowX = state->listWidth;
      if (state->scrollOffset > 0) {
        display->setCursor(arrowX, OLED_CONTENT_START_Y);
        display->print("\x18");
      }
      if (visibleEnd < state->itemCount) {
        display->setCursor(arrowX, OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT - 9);
        display->print("\x19");
      }
    } else if (showScrollbar) {
      // Scrollbar for full-width mode
      int scrollbarX = SCREEN_WIDTH - 1;
      bool hasTitle = (state->title && state->title[0] != '\0');
      // From under the title to the footer's top edge (drawOledFooter's
      // OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT, one above the content end).
      int scrollbarY = OLED_CONTENT_START_Y + (hasTitle ? 10 : 0);
      int scrollbarHeight = OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT - 1 - scrollbarY;
      
      display->drawFastVLine(scrollbarX, scrollbarY, scrollbarHeight, DISPLAY_COLOR_WHITE);
      
      int thumbHeight = max(4, (scrollbarHeight * state->visibleLines) / state->itemCount);
      int thumbY = scrollbarY + (scrollbarHeight - thumbHeight) * state->scrollOffset / 
                   max(1, state->itemCount - state->visibleLines);
      
      display->fillRect(scrollbarX - 1, thumbY, 3, thumbHeight, DISPLAY_COLOR_WHITE);
    }
  }
  
  // Render footer if hints provided
  if (footerHints) {
    oledRenderFooter(display, footerHints);
  }
}

// Lightweight single-line list renderer — see header for rationale. Compact
// counterpart to oledScrollRender(): one 8px line per item, "> " cursor prefix,
// so a 5-item menu shows all 5 at once (unlike oledScrollRender's 16px two-line
// items which only fit ~1-2 in the content area). Matches the Power / Network
// main-menu look exactly.
void oledScrollRenderSimple(Adafruit_SSD1306* display, OledScrollState* state,
                            bool showSelection, int startY) {
  if (!display || !state) return;
  oledScrollClampSelection(state);  // fix a stale cursor after a keep-selection rebuild

  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);

  if (oledPortrait()) {
    // Portrait: the rows run to the content bottom, the selected one marked
    // with '>' in its first cell; the label has the other 9 cells.
    namespace P = oled_layout::portrait;
    const int top = max(startY, (int)OLED_CONTENT_START_Y);
    const int bottom = oledContentBottom();
    oledScrollFitRows(state, max(1, (bottom - top + 1) / 8), 0);
    const int end = min(state->itemCount, state->scrollOffset + state->visibleLines);
    int y = top;
    for (int i = state->scrollOffset; i < end; ++i, y += 8) {
      const bool selected = showSelection && i == state->selectedIndex;
      if (selected) {
        display->setCursor(0, y);
        display->print(">");
      }
      oledTextFieldDraw(display, 7, y, P::kListSelectW - 7, state->items[i].line1, DISPLAY_COLOR_WHITE,
                        DISPLAY_COLOR_WHITE, selected, state);
    }
    oledScrollDrawPortraitBar(display, top, state->visibleLines * 8, state->visibleLines, state->itemCount,
                              state->scrollOffset);
    return;
  }
  oledScrollFitRows(state, 0, max(1, (oledContentBottom() - startY + 1) / 8));

  const int lineHeight = 8;
  int visibleStart = state->scrollOffset;
  int visibleEnd = min(state->itemCount, state->scrollOffset + state->visibleLines);
  // The label field starts after the two-glyph cursor column and ends before
  // the scrollbar's two columns when one is drawn (OLED_TextField.h); a glyph
  // cell already ends in a blank column, so 19 glyphs still fit beside it.
  const bool overflow = state->itemCount > state->visibleLines;
  const int textX = 12;
  const int textW = SCREEN_WIDTH - textX - (overflow ? 2 : 0);  // the scrollbar's two columns

  int yPos = startY;
  for (int i = visibleStart; i < visibleEnd; i++) {
    const bool selected = showSelection && i == state->selectedIndex;
    if (selected) {
      display->setCursor(0, yPos);
      display->print("> ");
    }
    oledTextFieldDraw(display, textX, yPos, textW, state->items[i].line1,
                      DISPLAY_COLOR_WHITE, DISPLAY_COLOR_WHITE, selected, state);
    yPos += lineHeight;
  }

  // Thin scrollbar only when the list overflows the visible window.
  if (state->itemCount > state->visibleLines) {
    int scrollbarX = SCREEN_WIDTH - 1;
    int barH = state->visibleLines * lineHeight;
    display->drawFastVLine(scrollbarX, startY, barH, DISPLAY_COLOR_WHITE);
    int thumbH = max(4, (barH * state->visibleLines) / state->itemCount);
    int thumbY = startY +
                 (barH - thumbH) * state->scrollOffset / max(1, state->itemCount - state->visibleLines);
    display->fillRect(scrollbarX - 1, thumbY, 3, thumbH, DISPLAY_COLOR_WHITE);
  }
}

// =============================================================================
// Virtual Keyboard Implementation
// =============================================================================

#include "System_Utils.h"

#include "i2csensor_seesaw.h"  // For JOYSTICK_DEADZONE

// Character grid layouts - three modes (3 rows each)
// Uppercase letters ONLY (10 columns x 3 rows)
const char OLED_KEYBOARD_CHARS_UPPER[OLED_KEYBOARD_ROWS][OLED_KEYBOARD_COLS] = {
  {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'},  // Row 0
  {'K', 'L', 'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T'},  // Row 1
  {'U', 'V', 'W', 'X', 'Y', 'Z', '.', ' ', '\b', '\t'}  // Row 2 (dot, space, DEL, MODE)
};

// Lowercase letters ONLY (10 columns x 3 rows)
const char OLED_KEYBOARD_CHARS_LOWER[OLED_KEYBOARD_ROWS][OLED_KEYBOARD_COLS] = {
  {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'},  // Row 0
  {'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't'},  // Row 1
  {'u', 'v', 'w', 'x', 'y', 'z', '.', ' ', '\b', '\t'}  // Row 2 (dot, space, DEL, MODE)
};

// Numbers and symbols ONLY (10 columns x 3 rows)
const char OLED_KEYBOARD_CHARS_NUMBERS[OLED_KEYBOARD_ROWS][OLED_KEYBOARD_COLS] = {
  {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9'},  // Row 0
  {'!', '@', '#', '$', '%', '^', '&', '*', '(', ')'},  // Row 1
  {'-', '_', '=', '+', '[', ']', '{', '}', ' ', '\t'}  // Row 2 (space at 8, MODE at 9)
};

// Punctuation page (10 columns x 3 rows). Complements the NUMBERS page, which
// already carries ! @ # $ % ^ & * ( ) - _ = + [ ] { }. This page adds the
// punctuation those pages lack — notably ':' for HH:MM times. Row 2 keeps SPACE
// at col 8 and MODE (\t) at col 9 to match the NUMBERS layout; backspace stays
// on the Y button (no in-grid DEL here, same as NUMBERS).
const char OLED_KEYBOARD_CHARS_SYMBOLS[OLED_KEYBOARD_ROWS][OLED_KEYBOARD_COLS] = {
  {':', ';', ',', '.', '/', '?', '!', '"', '\'', '`'},  // Row 0
  {'\\', '|', '<', '>', '(', ')', '{', '}', '[', ']'},  // Row 1
  {'~', '-', '_', '=', '+', '@', '#', '&', ' ', '\t'}   // Row 2 (space at 8, MODE at 9)
};

// Special character indicators
#define CHAR_SPACE ' '
#define CHAR_DONE '\n'   // Newline represents DONE
#define CHAR_MODE '\t'   // Tab represents MODE toggle
#define CHAR_BACK '\b'   // Not in grid, triggered by B button

// Pattern mode direction characters (stored as password text, hashed normally)
#define PATTERN_UP    '^'
#define PATTERN_DOWN  'v'
#define PATTERN_LEFT  '<'
#define PATTERN_RIGHT '>'

// Helper to get character at position based on current mode
static char getCharAt(int row, int col) {
  switch (gOledKeyboardState.mode) {
    case KEYBOARD_MODE_UPPERCASE: return OLED_KEYBOARD_CHARS_UPPER[row][col];
    case KEYBOARD_MODE_LOWERCASE: return OLED_KEYBOARD_CHARS_LOWER[row][col];
    case KEYBOARD_MODE_NUMBERS: return OLED_KEYBOARD_CHARS_NUMBERS[row][col];
    case KEYBOARD_MODE_SYMBOLS: return OLED_KEYBOARD_CHARS_SYMBOLS[row][col];
    case KEYBOARD_MODE_PATTERN: return '\0';  // No grid in pattern mode
    default: return OLED_KEYBOARD_CHARS_UPPER[row][col];
  }
}

// Global keyboard state
OledKeyboardState gOledKeyboardState;

void oledKeyboardInit(const char* title, const char* initialText, int maxLength,
                      OledKeyboardDictationPolicy dictationPolicy, bool masked) {
  // A new field starts clean: a FAILED dictation left over from the last one
  // must not greet the user on a page they just opened.
  dictationCancel();
  memset(gOledKeyboardState.text, 0, sizeof(gOledKeyboardState.text));
  gOledKeyboardState.textLength = 0;
  gOledKeyboardState.cursorX = 0;
  gOledKeyboardState.cursorY = 0;
  gOledKeyboardState.mode = KEYBOARD_MODE_LOWERCASE;  // Start with lowercase
  gOledKeyboardState.dictationPolicy = dictationPolicy;
  gOledKeyboardState.masked = masked;
  gOledKeyboardState.active = true;
  gOledKeyboardState.cancelled = false;
  gOledKeyboardState.completed = false;
  gOledKeyboardState.title = title ? String(title) : "Enter Text:";
  gOledKeyboardState.maxLength = min(maxLength, OLED_KEYBOARD_MAX_LENGTH);
  
  // Initialize autocomplete state
  gOledKeyboardState.autocompleteFunc = nullptr;
  gOledKeyboardState.autocompleteUserData = nullptr;
  gOledKeyboardState.showingSuggestions = false;
  gOledKeyboardState.suggestionCount = 0;
  gOledKeyboardState.selectedSuggestion = 0;
  memset(gOledKeyboardState.suggestions, 0, sizeof(gOledKeyboardState.suggestions));
  
  // Copy initial text if provided
  if (initialText && strlen(initialText) > 0) {
    strncpy(gOledKeyboardState.text, initialText, gOledKeyboardState.maxLength);
    gOledKeyboardState.textLength = strlen(gOledKeyboardState.text);
  }
}

void oledKeyboardReset() {
  // The keyboard is going away, so nothing is left to dictate INTO. Cheap
  // no-op unless a capture/transcription is actually in flight; catches the
  // consumers that reset directly without going through the mic-mode buttons.
  dictationCancel();
  gOledKeyboardState.active = false;
  gOledKeyboardState.cancelled = false;
  gOledKeyboardState.completed = false;
  memset(gOledKeyboardState.text, 0, sizeof(gOledKeyboardState.text));
  gOledKeyboardState.textLength = 0;
  gOledKeyboardState.cursorX = 0;
  gOledKeyboardState.cursorY = 0;
  gOledKeyboardState.mode = KEYBOARD_MODE_LOWERCASE;
  gOledKeyboardState.dictationPolicy =
      OledKeyboardDictationPolicy::DENY;
  gOledKeyboardState.masked = false;
  secureClearString(gOledKeyboardState.title);
  gOledKeyboardState.maxLength = 0;
  gOledKeyboardState.autocompleteFunc = nullptr;
  gOledKeyboardState.autocompleteUserData = nullptr;
  gOledKeyboardState.showingSuggestions = false;
  memset(gOledKeyboardState.suggestions, 0,
         sizeof(gOledKeyboardState.suggestions));
  gOledKeyboardState.suggestionCount = 0;
  gOledKeyboardState.selectedSuggestion = 0;
}

// Prints the field text at the display cursor: the last `maxChars` characters,
// or the first `maxChars` when `fromStart`. A masked field prints one '*' per
// character instead, so a secret never reaches the panel.
static void oledKeyboardPrintPreview(Adafruit_SSD1306* display, int maxChars,
                                     bool fromStart) {
  const int length = (int)strlen(gOledKeyboardState.text);
  const int shown = length < maxChars ? length : maxChars;
  const int first = fromStart ? 0 : length - shown;
  for (int i = first; i < first + shown; i++) {
    display->print(gOledKeyboardState.masked ? '*' : gOledKeyboardState.text[i]);
  }
}

// The keyboard's top line: the header core's keyboard profile (prompt cut
// with the one-cell mark; mode text at the right edge; busy and the capture
// dot between). Rows y..y+8; the preview box or list below is its rule.
static void oledKeyboardDrawLine(Adafruit_SSD1306* display, int y, const char* prompt,
                                 const char* mode) {
  OledHeaderStatus status{};
  status.busy = oledCommandBusy();
  status.rec = oledCaptureLive();
  oled_header::kb::Frame frame;
  oled_header::kb::compose(prompt, mode, status.rec, status.busy, frame);
  oled_header::kb::draw(*display, frame, y, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  sKeyboardLineDrawnSig = oled_header::signature(status);
  sKeyboardLineShown = true;
}

// Portrait keyboard (64 x 128): the status row keeps Busy, Rec and Notify and
// shows the page in the Power slot; the prompt has the title row; the preview
// box rect(0,20,64,11) shows the last 9 characters and the cursor; the 30
// keys sit in a 5 x 6 grid of 12 x 11 cells (x 2.., y 33..) with an inverted
// 11 x 11 cursor; the length counter is right-aligned on y99.
static void oledKeyboardDrawTop(Adafruit_SSD1306* display, const char* prompt, const char* mode) {
  OledHeaderStatus status{};
  status.busy = oledCommandBusy();
  status.rec = oledCaptureLive();
  const int unread = oledNotificationUnreadCount();
  status.unread = (uint8_t)(unread > 255 ? 255 : (unread < 0 ? 0 : unread));
  oled_header::tall::Frame frame;
  oled_header::tall::composeKeyboard(prompt, mode, status.rec, status.busy, status.unread, frame);
  oled_header::tall::draw(*display, frame, SCREEN_WIDTH, DISPLAY_COLOR_WHITE, DISPLAY_COLOR_BLACK, false);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  sKeyboardLineDrawnSig = oled_header::signature(status);
  sKeyboardLineShown = true;
}

static void oledKeyboardDrawPreviewPortrait(Adafruit_SSD1306* display) {
  display->drawRect(0, 20, SCREEN_WIDTH, 11, DISPLAY_COLOR_WHITE);
  display->setCursor(2, 22);
  oledKeyboardPrintPreview(display, oled_layout::cellsIn(SCREEN_WIDTH - 4) - 1, false);
  if ((millis() / 500) % 2 == 0) display->print("_");
}

static void oledKeyboardDisplayPortrait(Adafruit_SSD1306* display) {
  namespace P = oled_layout::portrait;
  const int w = SCREEN_WIDTH;
  if (gOledKeyboardState.showingSuggestions && gOledKeyboardState.suggestionCount > 0) {
    char typed[8];
    const int typedLen = (int)strlen(gOledKeyboardState.text);
    const int shown = typedLen < 7 ? typedLen : 7;
    for (int i = 0; i < shown; ++i) typed[i] = gOledKeyboardState.masked ? '*' : gOledKeyboardState.text[i];
    typed[shown] = '\0';
    oledKeyboardDrawTop(display, "Suggestions:", typed);
    const int rows = (P::kContentBottom + 1 - P::kContentY) / P::kListRowH;
    const int count = gOledKeyboardState.suggestionCount;
    int first = gOledKeyboardState.selectedSuggestion >= rows ? gOledKeyboardState.selectedSuggestion - rows + 1 : 0;
    for (int i = 0; i < rows && first + i < count; ++i) {
      const int idx = first + i;
      const int y = P::kContentY + i * P::kListRowH;
      const bool selected = idx == gOledKeyboardState.selectedSuggestion;
      if (selected) display->fillRect(0, y, P::kListSelectW, P::kListRowH - 1, DISPLAY_COLOR_WHITE);
      const char* suggestion = gOledKeyboardState.suggestions[idx];
      if (suggestion) {
        oledTextFieldDraw(display, P::kTextX, y + 1, P::kListSelectW - 2, suggestion,
                          selected ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE,
                          selected ? DISPLAY_COLOR_WHITE : DISPLAY_COLOR_BLACK, selected,
                          &gOledKeyboardState);
      }
    }
    display->setTextColor(DISPLAY_COLOR_WHITE);
    return;
  }

  if (gOledKeyboardState.mode == KEYBOARD_MODE_PATTERN) {
    oledKeyboardDrawTop(display, gOledKeyboardState.title.c_str(), "PAT");
    oledKeyboardDrawPreviewPortrait(display);
    const int cx = w / 2 - 3;
    const int cy = 46;
    display->setCursor(cx, cy); display->print("^");
    display->setCursor(cx - 14, cy + 12); display->print("<");
    display->setCursor(cx, cy + 12); display->print("+");
    display->setCursor(cx + 14, cy + 12); display->print(">");
    display->setCursor(cx, cy + 24); display->print("v");
    char buf[16];
    snprintf(buf, sizeof(buf), "%d moves", gOledKeyboardState.textLength);
    display->setCursor(oled_layout::centerX((int)strlen(buf), w), 92);
    display->print(buf);
    return;
  }

  if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC) {
    const DictationSnapshot snap = dictationSnapshotNow();
    oledKeyboardDrawTop(display, gOledKeyboardState.title.c_str(), snap.sourceName ? snap.sourceName : "MIC");
    oledKeyboardDrawPreviewPortrait(display);
    const int y = 36;
    display->setCursor(P::kTextX, y);
    if (snap.ownerSource != SOURCE_LOCAL_DISPLAY &&
        (snap.state == DictationState::RECORDING || snap.state == DictationState::WAITING)) {
      display->print("Mic busy");
      display->setCursor(P::kTextX, y + 9);
      display->print("on G2");
      return;
    }
    switch (snap.state) {
      case DictationState::RECORDING: {
        if (snap.preparing) { display->print("Starting.."); break; }
        display->fillCircle(4, y + 3, 3, DISPLAY_COLOR_WHITE);
        display->setCursor(12, y);
        char buf[16];
        snprintf(buf, sizeof(buf), "REC %lus", (unsigned long)(snap.elapsedMs / 1000));
        display->print(buf);
        const int barX = 1, barW = w - 4, barH = 7;
        display->drawRect(barX, y + 14, barW, barH, DISPLAY_COLOR_WHITE);
        const int fill = (snap.level * (barW - 2)) / 100;
        if (fill > 0) display->fillRect(barX + 1, y + 15, fill, barH - 2, DISPLAY_COLOR_WHITE);
        break;
      }
      case DictationState::WAITING:
        display->print(snap.continuous ? "Finishing" : "Working");
        display->setCursor(P::kTextX, y + 9);
        for (uint32_t i = 0; i < ((millis() / 400) % 4); ++i) display->print(".");
        break;
      case DictationState::FAILED: {
        display->print("Failed:");
        const auto lines = oled_message::wrap(snap.failure[0] ? snap.failure : "unknown", P::kCols, 4);
        for (int i = 0; i < lines.count; ++i) {
          display->setCursor(P::kTextX, y + 9 * (i + 1));
          display->print(lines.text[i]);
        }
        break;
      }
      case DictationState::IDLE:
      default:
        if (gOledKeyboardState.textLength >= gOledKeyboardState.maxLength) {
          display->print("Text full");
        } else {
          display->print("A: start");
          display->setCursor(P::kTextX, y + 9);
          display->print("speaking");
        }
        break;
    }
    return;
  }

  const char* modeStr = "";
  switch (gOledKeyboardState.mode) {
    case KEYBOARD_MODE_UPPERCASE: modeStr = "ABC"; break;
    case KEYBOARD_MODE_LOWERCASE: modeStr = "abc"; break;
    case KEYBOARD_MODE_NUMBERS: modeStr = "123"; break;
    case KEYBOARD_MODE_SYMBOLS: modeStr = "sym"; break;
    default: break;
  }
  oledKeyboardDrawTop(display, gOledKeyboardState.title.c_str(), modeStr);
  oledKeyboardDrawPreviewPortrait(display);
  const int cellW = 12, cellH = 11, gridX = 2, gridY = 33;
  const int cursorIndex = gOledKeyboardState.cursorY * OLED_KEYBOARD_COLS + gOledKeyboardState.cursorX;
  for (int index = 0; index < OLED_KEYBOARD_ROWS * OLED_KEYBOARD_COLS; ++index) {
    const int x = gridX + (index % oled_layout::kKeyboardPortraitCols) * cellW;
    const int y = gridY + (index / oled_layout::kKeyboardPortraitCols) * cellH;
    const char c = getCharAt(index / OLED_KEYBOARD_COLS, index % OLED_KEYBOARD_COLS);
    if (index == cursorIndex) {
      display->fillRect(x, y, cellW - 1, cellH, DISPLAY_COLOR_WHITE);
      display->setTextColor(DISPLAY_COLOR_BLACK);
    } else {
      display->setTextColor(DISPLAY_COLOR_WHITE);
    }
    display->setCursor(x + 3, y + 2);
    if (c == CHAR_SPACE) display->print("_");
    else if (c == CHAR_BACK) display->print("<");
    else if (c == CHAR_MODE) display->print("*");
    else display->print(c);
  }
  display->setTextColor(DISPLAY_COLOR_WHITE);
  char counter[12];
  snprintf(counter, sizeof(counter), "%d/%d", gOledKeyboardState.textLength, gOledKeyboardState.maxLength);
  display->setCursor(oled_layout::rightAlignX((int)strlen(counter), P::kTextLastX), 99);
  display->print(counter);
}

void oledKeyboardDisplay(Adafruit_SSD1306* display) {
  if (!display) return;
  
  display->setTextSize(1);
  display->setTextColor(DISPLAY_COLOR_WHITE);
  if (oledPortrait()) {
    oledKeyboardDisplayPortrait(display);
    return;
  }
  
  // Keyboard uses full screen (no header when active)
  const int keyboardStartY = 0;
  
  // If showing suggestions, render suggestion list instead of keyboard
  if (gOledKeyboardState.showingSuggestions && gOledKeyboardState.suggestionCount > 0) {
    // Top line: "Suggestions:" and the start of what was typed (masked
    // fields show '*') in the mode slot.
    char typed[oled_header::kb::kModeMaxGlyphs + 1];
    const int typedLen = (int)strlen(gOledKeyboardState.text);
    const int shown = typedLen < oled_header::kb::kModeMaxGlyphs ? typedLen : oled_header::kb::kModeMaxGlyphs;
    for (int i = 0; i < shown; ++i)
      typed[i] = gOledKeyboardState.masked ? '*' : gOledKeyboardState.text[i];
    typed[shown] = '\0';
    oledKeyboardDrawLine(display, keyboardStartY, "Suggestions:", typed);
    
    // List suggestions (up to 5 visible with full screen)
    int visibleCount = min(gOledKeyboardState.suggestionCount, 5);
    int startIdx = 0;
    if (gOledKeyboardState.selectedSuggestion >= 5) {
      startIdx = gOledKeyboardState.selectedSuggestion - 4;
    }
    
    for (int i = 0; i < visibleCount && (startIdx + i) < gOledKeyboardState.suggestionCount; i++) {
      int idx = startIdx + i;
      int y = keyboardStartY + 10 + i * 11;
      
      bool isSelected = (idx == gOledKeyboardState.selectedSuggestion);
      
      if (isSelected) {
        display->fillRect(0, y - 1, 128, 10, DISPLAY_COLOR_WHITE);
        display->setTextColor(DISPLAY_COLOR_BLACK, DISPLAY_COLOR_WHITE);
      } else {
        display->setTextColor(DISPLAY_COLOR_WHITE);
      }
      
      display->setCursor(2, y);
      const char* suggestion = gOledKeyboardState.suggestions[idx];
      if (suggestion) {
        // Truncate long names
        char truncated[22];
        strncpy(truncated, suggestion, 21);
        truncated[21] = '\0';
        display->print(truncated);
      }
      
      display->setTextColor(DISPLAY_COLOR_WHITE);
    }
    
    // Footer is drawn by drawOledFooter() in updateOledDisplay()
    return;
  }
  
  // Pattern mode display (replaces grid with compass/direction input)
  if (gOledKeyboardState.mode == KEYBOARD_MODE_PATTERN) {
    oledKeyboardDrawLine(display, keyboardStartY, gOledKeyboardState.title.c_str(), "PAT");

    // Text preview box - show pattern as arrow characters
    display->drawRect(0, keyboardStartY + 9, 128, 11, DISPLAY_COLOR_WHITE);
    display->setCursor(2, keyboardStartY + 11);
    oledKeyboardPrintPreview(display, 20, false);
    if ((millis() / 500) % 2 == 0) {
      display->print("_");
    }

    // Compass area
    int cx = 28;
    int compassY = keyboardStartY + 22;
    display->setCursor(cx, compassY);
    display->print("^");
    display->setCursor(cx - 12, compassY + 10);
    display->print("<");
    display->setCursor(cx, compassY + 10);
    display->print("+");
    display->setCursor(cx + 12, compassY + 10);
    display->print(">");
    display->setCursor(cx, compassY + 20);
    display->print("v");

    // Move count (right side)
    char buf[16];
    snprintf(buf, sizeof(buf), "%d moves", gOledKeyboardState.textLength);
    display->setCursor(64, compassY + 5);
    display->print(buf);

    return;
  }

  // Mic mode display (replaces grid with a record control + dictation state)
  if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC) {
    const DictationSnapshot snap = dictationSnapshotNow();

    // Which mic is actually live, in the mode slot where the grid pages show
    // their page. The wearer needs to know whether they are talking to
    // the board or to the glasses — the answer changes where they should aim
    // their voice, and it can change between one dictation and the next.
    oledKeyboardDrawLine(display, keyboardStartY, gOledKeyboardState.title.c_str(),
                         snap.sourceName ? snap.sourceName : "MIC");

    // Text preview box, same geometry as every other keyboard page.
    display->drawRect(0, keyboardStartY + 9, 128, 11, DISPLAY_COLOR_WHITE);
    display->setCursor(2, keyboardStartY + 11);
    oledKeyboardPrintPreview(display, 20, false);
    if ((millis() / 500) % 2 == 0) display->print("_");

    const int micY = keyboardStartY + 24;
    if (snap.ownerSource != SOURCE_LOCAL_DISPLAY &&
        (snap.state == DictationState::RECORDING ||
         snap.state == DictationState::WAITING)) {
      display->setCursor(0, micY);
      display->print("Mic busy on G2");
      return;
    }
    switch (snap.state) {
      case DictationState::RECORDING: {
        if (snap.preparing) {
          display->setCursor(0, micY);
          display->print("Starting mic...");
          break;
        }
        // Filled dot + elapsed seconds reads as "live" at a glance.
        display->fillCircle(5, micY + 3, 3, DISPLAY_COLOR_WHITE);
        display->setCursor(14, micY);
        char buf[24];
        snprintf(buf, sizeof(buf), "REC %lus",
                 (unsigned long)(snap.elapsedMs / 1000));
        display->print(buf);

        // Level meter: the one honest signal that audio is arriving at all.
        // A flat bar on a G2 source is how a dead BLE mic stream looks.
        const int barX = 66, barW = 60, barH = 7;
        display->drawRect(barX, micY - 1, barW, barH, DISPLAY_COLOR_WHITE);
        int fill = (snap.level * (barW - 2)) / 100;
        if (fill > 0) display->fillRect(barX + 1, micY, fill, barH - 2, DISPLAY_COLOR_WHITE);
        break;
      }
      case DictationState::WAITING:
        display->setCursor(0, micY);
        display->print(snap.continuous ? "Finishing" : "Transcribing");
        for (uint32_t i = 0; i < ((millis() / 400) % 4); ++i) display->print(".");
        break;
      case DictationState::FAILED:
        display->setCursor(0, micY);
        display->print("Failed:");
        display->setCursor(0, micY + 9);
        display->print(snap.failure[0] ? snap.failure : "unknown");
        break;
      case DictationState::IDLE:
      default:
        display->setCursor(0, micY);
        display->print(gOledKeyboardState.textLength >= gOledKeyboardState.maxLength
                           ? "Text field full" : "A: start speaking");
        break;
    }
    return;
  }

  // Normal keyboard display: the prompt and the keyboard page on the top line
  const char* modeStr = "";
  switch (gOledKeyboardState.mode) {
    case KEYBOARD_MODE_UPPERCASE: modeStr = "ABC"; break;
    case KEYBOARD_MODE_LOWERCASE: modeStr = "abc"; break;
    case KEYBOARD_MODE_NUMBERS: modeStr = "123"; break;
    case KEYBOARD_MODE_SYMBOLS: modeStr = "sym"; break;
    case KEYBOARD_MODE_PATTERN: modeStr = "PAT"; break;
    case KEYBOARD_MODE_MIC: modeStr = "MIC"; break;  // drawn by its own block
    case KEYBOARD_MODE_COUNT: break; // Should never happen
  }
  oledKeyboardDrawLine(display, keyboardStartY, gOledKeyboardState.title.c_str(), modeStr);
  
  // Draw text preview box
  display->drawRect(0, keyboardStartY + 9, 128, 11, DISPLAY_COLOR_WHITE);
  display->setCursor(2, keyboardStartY + 11);
  
  // Show current text (the last 20 characters) with cursor
  oledKeyboardPrintPreview(display, 20, false);
  
  // Show blinking cursor
  if ((millis() / 500) % 2 == 0) {
    display->print("_");
  }
  
  // Draw character grid (3 rows, now with more space from full screen)
  int startY = keyboardStartY + 22;
  int charWidth = 12;   // Width per character cell
  int charHeight = 10;  // Height per character row
  
  for (int row = 0; row < OLED_KEYBOARD_ROWS; row++) {
    for (int col = 0; col < OLED_KEYBOARD_COLS; col++) {
      int x = col * charWidth + 2;
      int y = startY + row * charHeight;
      
      char c = getCharAt(row, col);
      
      // Highlight current cursor position
      bool isCursor = (col == gOledKeyboardState.cursorX && row == gOledKeyboardState.cursorY);
      
      if (isCursor) {
        // Draw filled rectangle for cursor
        display->fillRect(x - 1, y - 1, charWidth - 2, charHeight - 1, DISPLAY_COLOR_WHITE);
        display->setTextColor(DISPLAY_COLOR_BLACK, DISPLAY_COLOR_WHITE);
      } else {
        display->setTextColor(DISPLAY_COLOR_WHITE);
      }
      
      display->setCursor(x + 2, y);
      
      // Display special characters with labels (must fit in 12px cell)
      if (c == CHAR_SPACE) {
        display->print("_");  // Space (underscore visual)
      } else if (c == CHAR_BACK) {
        display->print("<");  // Backspace arrow
      } else if (c == CHAR_MODE) {
        display->print("*");  // Mode toggle (asterisk)
      } else {
        display->print(c);
      }
      
      // Reset text color
      display->setTextColor(DISPLAY_COLOR_WHITE);
    }
  }
  
  // Footer is drawn by drawOledFooter() in updateOledDisplay() -
  // do NOT draw a second footer here or they will overlap and garble.
}

bool oledKeyboardHandleInput(int deltaX, int deltaY, uint32_t newlyPressed) {
  if (!gOledKeyboardState.active) {
    // Reset state when keyboard becomes inactive
    return false;
  }

  bool inputHandled = false;

  // Wheel input — mode-agnostic single channel. gNavEvents.wheelDelta carries
  // signed detent counts from any rotary input device (currently the ANO
  // encoder). It's deliberately separate from deltaX/Y so wheel input doesn't
  // have to fake joystick deflection — both signals can be non-zero on the
  // same frame and both will be honoured (joystick MoveRight/Left/Up/Down +
  // wheel Advance). oledKeyboardAdvance handles char-grid (row-major scan)
  // and suggestion-list (linear scroll) modes internally, so this one call
  // covers every keyboard sub-mode where wheel scrolling makes sense.
  if (gNavEvents.wheelDelta != 0) {
    oledKeyboardAdvance(gNavEvents.wheelDelta);
    inputHandled = true;
  }

#if ENABLE_GT911_TOUCH
  if (gOledKeyboardState.showingSuggestions) {
    if (gNavEvents.up && gOledKeyboardState.selectedSuggestion > 0) --gOledKeyboardState.selectedSuggestion;
    if (gNavEvents.down && gOledKeyboardState.selectedSuggestion + 1 < gOledKeyboardState.suggestionCount) ++gOledKeyboardState.selectedSuggestion;
  } else {
    if (gNavEvents.up) oledKeyboardMoveUp();
    if (gNavEvents.down) oledKeyboardMoveDown();
    if (gNavEvents.left) oledKeyboardMoveLeft();
    if (gNavEvents.right) oledKeyboardMoveRight();
  }
  inputHandled |= gNavEvents.up || gNavEvents.down || gNavEvents.left || gNavEvents.right;
#endif
  // Handle suggestion mode differently
  if (gOledKeyboardState.showingSuggestions) {
    // Y-axis navigates suggestions
    if (abs(deltaY) > JOYSTICK_DEADZONE) {
      static unsigned long lastSuggMove = 0;
      if (millis() - lastSuggMove > 150) {
        if (deltaY > 0 && gOledKeyboardState.selectedSuggestion < gOledKeyboardState.suggestionCount - 1) {
          gOledKeyboardState.selectedSuggestion++;
          lastSuggMove = millis();
          inputHandled = true;
        } else if (deltaY < 0 && gOledKeyboardState.selectedSuggestion > 0) {
          gOledKeyboardState.selectedSuggestion--;
          lastSuggMove = millis();
          inputHandled = true;
        }
      }
    }
    
    // A button selects suggestion
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
      DEBUG_DISPLAYF("[KEYBOARD] A button - selecting suggestion");
      oledKeyboardSelectSuggestion();
      inputHandled = true;
    }
    
    // B button dismisses suggestions
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      DEBUG_DISPLAYF("[KEYBOARD] B button - dismissing suggestions");
      oledKeyboardDismissSuggestions();
      inputHandled = true;
    }
    
    return inputHandled;
  }
  
  // Mic mode: no grid, so the joystick does nothing and A is the record toggle.
  if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC) {
    // Defense in depth: callers cannot normally enter MIC under a denied
    // policy, but the state is exported for legacy mode overrides. Never let a
    // raw mode write bypass the field's explicit permission.
    if (gOledKeyboardState.dictationPolicy !=
        OledKeyboardDictationPolicy::ALLOW_PLAINTEXT) {
      dictationCancel();
      gOledKeyboardState.mode = KEYBOARD_MODE_LOWERCASE;
      oledMarkDirty();
      return true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
      const DictationSnapshot snap = dictationSnapshotNow();
      const bool ownedElsewhere =
          snap.ownerSource != SOURCE_LOCAL_DISPLAY &&
          (snap.state == DictationState::RECORDING ||
           snap.state == DictationState::WAITING);
      if (ownedElsewhere) {
        // The G2 page owns the singleton; never let the OLED stop or drain it.
      } else if (snap.state == DictationState::RECORDING) {
        // Second press ends the take early; the VAD would have done it on its
        // own after a pause. Non-blocking — the recorder finalizes on its task.
        dictationRequestStop();
      } else if (snap.state == DictationState::WAITING) {
        // Cancel the already-offered host job as well as the local exchange.
        // System_Dictation fences dictate_cancel to the request's UART epoch.
        dictationCancel();
      } else {
        // IDLE or FAILED: a new attempt clears the previous failure.
        String sessionUser;
        bool sessionAuthed = false;
        TransportSessionEpoch epoch =
            localDisplayTransportSessionSnapshot(sessionUser, sessionAuthed);
        secureClearString(sessionUser);
        if (!sessionAuthed) epoch = kNoTransportSessionEpoch;
        if (gOledKeyboardState.textLength < gOledKeyboardState.maxLength)
          dictationBegin(epoch);
      }
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
      oledKeyboardBackspace();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X) ||
        INPUT_CHECK(newlyPressed, INPUT_BUTTON_START)) {
      dictationCancel();
      oledKeyboardComplete();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      dictationCancel();
      oledKeyboardCancel();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_SELECT)) {
      // Cancels any in-flight dictation on the way out (see toggleMode).
      oledKeyboardToggleMode();
      inputHandled = true;
    }
    return inputHandled;
  }

  // Pattern mode: joystick directions add direction characters directly
  if (gOledKeyboardState.mode == KEYBOARD_MODE_PATTERN) {
    static bool patternWasDeflected = false;

    bool deflected = (abs(deltaX) > JOYSTICK_DEADZONE) || (abs(deltaY) > JOYSTICK_DEADZONE);

    if (!deflected) {
      patternWasDeflected = false;
    } else if (!patternWasDeflected) {
      // First deflection from center - register one direction
      patternWasDeflected = true;

      char dirChar = 0;
      if (abs(deltaX) > abs(deltaY)) {
        dirChar = (deltaX > 0) ? PATTERN_RIGHT : PATTERN_LEFT;
      } else {
        dirChar = (deltaY > 0) ? PATTERN_DOWN : PATTERN_UP;
      }

      if (dirChar && gOledKeyboardState.textLength < gOledKeyboardState.maxLength) {
        gOledKeyboardState.text[gOledKeyboardState.textLength] = dirChar;
        gOledKeyboardState.textLength++;
        gOledKeyboardState.text[gOledKeyboardState.textLength] = '\0';
        inputHandled = true;
      }
    }

    // Buttons in pattern mode
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_X) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_START)) {
      oledKeyboardComplete();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
      oledKeyboardBackspace();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      oledKeyboardCancel();
      inputHandled = true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_SELECT)) {
      oledKeyboardToggleMode();
      inputHandled = true;
    }

    return inputHandled;
  }

  // Normal keyboard mode
  // Auto-repeat timing for keyboard navigation (more responsive than menu latching)
  static unsigned long lastMoveTimeX = 0;
  static unsigned long lastMoveTimeY = 0;
  static bool wasDeflectedX = false;
  static bool wasDeflectedY = false;
  
  const unsigned long INITIAL_DELAY_MS = 250;  // Delay before auto-repeat starts
  const unsigned long REPEAT_DELAY_MS = 80;    // Delay between repeated movements
  
  unsigned long now = millis();
  
  // X-axis movement with auto-repeat
  bool deflectedX = abs(deltaX) > JOYSTICK_DEADZONE;
  if (!deflectedX) {
    // Joystick returned to center - reset state
    wasDeflectedX = false;
    lastMoveTimeX = 0;
  } else {
    // Joystick is deflected
    bool shouldMove = false;
    
    if (!wasDeflectedX) {
      // First deflection - move immediately
      shouldMove = true;
      wasDeflectedX = true;
      lastMoveTimeX = now;
    } else {
      // Held deflection - check for auto-repeat
      unsigned long elapsed = now - lastMoveTimeX;
      unsigned long threshold = (lastMoveTimeX == 0) ? INITIAL_DELAY_MS : 
                                (elapsed > INITIAL_DELAY_MS) ? REPEAT_DELAY_MS : INITIAL_DELAY_MS;
      if (elapsed >= threshold) {
        shouldMove = true;
        lastMoveTimeX = now;
      }
    }
    
    if (shouldMove) {
      if (deltaX > 0) {
        oledKeyboardMoveRight();
      } else {
        oledKeyboardMoveLeft();
      }
      inputHandled = true;
    }
  }
  
  // Y-axis movement with auto-repeat
  bool deflectedY = abs(deltaY) > JOYSTICK_DEADZONE;
  if (!deflectedY) {
    // Joystick returned to center - reset state
    wasDeflectedY = false;
    lastMoveTimeY = 0;
  } else {
    // Joystick is deflected
    bool shouldMove = false;
    
    if (!wasDeflectedY) {
      // First deflection - move immediately
      shouldMove = true;
      wasDeflectedY = true;
      lastMoveTimeY = now;
    } else {
      // Held deflection - check for auto-repeat
      unsigned long elapsed = now - lastMoveTimeY;
      unsigned long threshold = (lastMoveTimeY == 0) ? INITIAL_DELAY_MS : 
                                (elapsed > INITIAL_DELAY_MS) ? REPEAT_DELAY_MS : INITIAL_DELAY_MS;
      if (elapsed >= threshold) {
        shouldMove = true;
        lastMoveTimeY = now;
      }
    }
    
    if (shouldMove) {
      if (deltaY > 0) {
        oledKeyboardMoveDown();
      } else {
        oledKeyboardMoveUp();
      }
      inputHandled = true;
    }
  }
  
  // Button actions using input abstraction
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    DEBUG_DISPLAYF("[KEYBOARD] A button pressed - selecting char");
    oledKeyboardSelectChar();
    inputHandled = true;
  }
  
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
    DEBUG_DISPLAYF("[KEYBOARD] Y button pressed - backspace (textLen=%d)\n", gOledKeyboardState.textLength);
    oledKeyboardBackspace();
    DEBUG_DISPLAYF("[KEYBOARD] After backspace: textLen=%d\n", gOledKeyboardState.textLength);
    inputHandled = true;
  }
  
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    DEBUG_DISPLAYF("[KEYBOARD] B button pressed - cancel");
    oledKeyboardCancel();
    inputHandled = true;
  }
  
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X) || INPUT_CHECK(newlyPressed, INPUT_BUTTON_START)) {
    DEBUG_DISPLAYF("[KEYBOARD] X/START button pressed - complete");
    oledKeyboardComplete();
    inputHandled = true;
  }
  
  // SELECT button: autocomplete if provider set, otherwise toggle keyboard mode
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_SELECT)) {
    if (gOledKeyboardState.autocompleteFunc) {
      DEBUG_DISPLAYF("[KEYBOARD] SELECT button pressed - triggering autocomplete");
      oledKeyboardTriggerAutocomplete();
    } else {
      DEBUG_DISPLAYF("[KEYBOARD] SELECT button pressed - toggling mode");
      oledKeyboardToggleMode();
    }
    inputHandled = true;
  }
  
  // Only log when something actually happened (button edge or joystick move
  // that resulted in an action). This avoids spamming logs every frame when
  // the keyboard is idle.
  if (inputHandled) {
    DEBUG_DISPLAYF("[KEYBOARD] HANDLED: dX=%d dY=%d newly=0x%08lX textLen=%d\n", deltaX, deltaY, (unsigned long)newlyPressed, gOledKeyboardState.textLength);
    static bool sLoggedMasks = false;
    if (!sLoggedMasks) {
      DEBUG_DISPLAYF("[KEYBOARD] Button masks: A=0x%08lX B=0x%08lX X=0x%08lX Y=0x%08lX START=0x%08lX SEL=0x%08lX\n", (unsigned long)INPUT_MASK(INPUT_BUTTON_A), (unsigned long)INPUT_MASK(INPUT_BUTTON_B), 
                    (unsigned long)INPUT_MASK(INPUT_BUTTON_X), (unsigned long)INPUT_MASK(INPUT_BUTTON_Y), 
                    (unsigned long)INPUT_MASK(INPUT_BUTTON_START), (unsigned long)INPUT_MASK(INPUT_BUTTON_SELECT));
      sLoggedMasks = true;
    }
  }
  
  return inputHandled;
}

const char* oledKeyboardGetText() {
  return gOledKeyboardState.text;
}

bool oledKeyboardIsActive() {
  return gOledKeyboardState.active;
}

bool oledKeyboardDrawIfActive(Adafruit_SSD1306* display) {
  if (!gOledKeyboardState.active) return false;
  oledKeyboardDisplay(display);
  return true;
}

bool oledKeyboardIsCompleted() {
  return gOledKeyboardState.completed;
}

bool oledKeyboardIsCancelled() {
  return gOledKeyboardState.cancelled;
}

// The cursor steps on the grid as it is drawn: 10 x 3 in landscape, the same
// 30 keys re-wrapped 5 x 6 in portrait (oled_layout::keyboardStep). Both wrap
// around the edges.
static void oledKeyboardStep(int dCol, int dRow) {
  oled_layout::keyboardStep(gOledKeyboardState.cursorX, gOledKeyboardState.cursorY, dCol, dRow,
                            OLED_KEYBOARD_COLS, OLED_KEYBOARD_ROWS, oledPortrait());
}

void oledKeyboardMoveUp() { oledKeyboardStep(0, -1); }
void oledKeyboardMoveDown() { oledKeyboardStep(0, 1); }
void oledKeyboardMoveLeft() { oledKeyboardStep(-1, 0); }
void oledKeyboardMoveRight() { oledKeyboardStep(1, 0); }

// Row-major / linear scan across the keyboard.
//   • Normal char grid: treat the grid as a single linear strip of
//     (ROWS * COLS) keys and move `steps` positions, wrapping at both ends.
//     This is the behaviour the rotary wheel wants — a single dimension that
//     the user can swipe through without ever having to think about rows.
//   • Suggestions visible: scroll the suggestion list by `steps`, clamped at
//     the ends (no wrap, because suggestions are an ordered ranked list and
//     wrapping past the last one would be disorienting).
//   • Pattern mode: ignored (pattern uses gesture deflection, not a cursor).
//
// `steps` can be any signed int; large magnitudes (e.g. accumulated detents
// from a single OLED frame during a fast spin) are handled via positive-
// remainder modulo so the result lands on a valid cell either direction.
void oledKeyboardAdvance(int steps) {
  if (!gOledKeyboardState.active) return;
  if (steps == 0) return;

  if (gOledKeyboardState.showingSuggestions) {
    int last = (int)gOledKeyboardState.suggestionCount - 1;
    if (last < 0) return;  // nothing to scroll
    int next = (int)gOledKeyboardState.selectedSuggestion + steps;
    if (next < 0) next = 0;
    if (next > last) next = last;
    gOledKeyboardState.selectedSuggestion = (uint8_t)next;
    return;
  }

  // Neither of these pages has a character grid to scan.
  if (gOledKeyboardState.mode == KEYBOARD_MODE_PATTERN ||
      gOledKeyboardState.mode == KEYBOARD_MODE_MIC) return;

  const int total = OLED_KEYBOARD_ROWS * OLED_KEYBOARD_COLS;
  int linear = gOledKeyboardState.cursorY * OLED_KEYBOARD_COLS + gOledKeyboardState.cursorX;
  // Signed-safe modulo with positive remainder so `steps` can be negative.
  int next = ((linear + steps) % total + total) % total;
  gOledKeyboardState.cursorY = next / OLED_KEYBOARD_COLS;
  gOledKeyboardState.cursorX = next % OLED_KEYBOARD_COLS;
}

// Debug traces print the typed text; a masked (secret) field prints a placeholder.
static const char* oledKeyboardTraceText() {
  return gOledKeyboardState.masked ? "<masked>" : gOledKeyboardState.text;
}

void oledKeyboardSelectChar() {
  // Get character at current cursor position
  char selectedChar = getCharAt(gOledKeyboardState.cursorY, gOledKeyboardState.cursorX);
  
  if (gOledKeyboardState.masked) {
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] Cursor at [%d,%d] (masked field)\n", gOledKeyboardState.cursorX, gOledKeyboardState.cursorY);
  } else {
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] Cursor at [%d,%d] char='%c' (0x%02X)\n", gOledKeyboardState.cursorX, gOledKeyboardState.cursorY,
                  selectedChar, (unsigned char)selectedChar);
  }
  // Handle special characters
  if (selectedChar == CHAR_MODE) {
    // Toggle keyboard mode
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] Mode toggle selected");
    oledKeyboardToggleMode();
    return;
  } else if (selectedChar == CHAR_BACK) {
    // Backspace
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] DEL button selected");
    oledKeyboardBackspace();
    return;
  }
  
  // Add character if not at max length
  if (gOledKeyboardState.textLength < gOledKeyboardState.maxLength) {
    gOledKeyboardState.text[gOledKeyboardState.textLength] = selectedChar;
    gOledKeyboardState.textLength++;
    gOledKeyboardState.text[gOledKeyboardState.textLength] = '\0';
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] Added char: textLength=%d text='%s'\n", gOledKeyboardState.textLength, oledKeyboardTraceText());
  } else {
    DEBUG_DISPLAYF("[KEYBOARD_SELECT] At max length (%d), cannot add char\n", gOledKeyboardState.maxLength);
  }
}

void oledKeyboardBackspace() {
  DEBUG_DISPLAYF("[KEYBOARD_BACKSPACE] Called: textLength=%d text='%s'\n", gOledKeyboardState.textLength, oledKeyboardTraceText());
  if (gOledKeyboardState.textLength > 0) {
    gOledKeyboardState.textLength--;
    gOledKeyboardState.text[gOledKeyboardState.textLength] = '\0';
    DEBUG_DISPLAYF("[KEYBOARD_BACKSPACE] Deleted char: new textLength=%d text='%s'\n", gOledKeyboardState.textLength, oledKeyboardTraceText());
  } else {
    DEBUG_DISPLAYF("[KEYBOARD_BACKSPACE] No characters to delete (textLength=0)");
  }
}

void oledKeyboardComplete() {
  gOledKeyboardState.completed = true;
  gOledKeyboardState.active = false;
}

void oledKeyboardCancel() {
  gOledKeyboardState.cancelled = true;
  gOledKeyboardState.active = false;
  DEBUG_DISPLAYF("[KEYBOARD] Cancelled");
}

// Can this mode be entered right now? Every mode is unconditional except MIC,
// which needs field permission, a mic source, and an authenticated host link.
static bool oledKeyboardModeUsable(OledKeyboardMode mode) {
#if ENABLE_GPIO_ENCODER || ENABLE_GT911_TOUCH
  // These controls have no analog directions for gamepad-pattern input.
  if (mode == KEYBOARD_MODE_PATTERN) return false;
#endif
  if (mode == KEYBOARD_MODE_MIC) {
    return gOledKeyboardState.dictationPolicy ==
               OledKeyboardDictationPolicy::ALLOW_PLAINTEXT &&
           dictationAvailable(nullptr);
  }
  return true;
}

void oledKeyboardToggleMode() {
  // Cycle through every mode in enum order:
  //   lowercase -> uppercase -> numbers -> symbols -> pattern -> mic -> lowercase
  // PATTERN is intentionally part of the rotation — it is how the login keyboard
  // switches to gamepad-pattern entry, since the login screen accepts a pattern
  // in place of a text password (see OledKeyboardMode in OLED_Utils.h).
  //
  // Unusable modes are skipped rather than shown-and-broken. The loop is bounded
  // by KEYBOARD_MODE_COUNT so that even if every mode were somehow unusable it
  // terminates on the mode we started from instead of spinning.
  OledKeyboardMode next = gOledKeyboardState.mode;
  for (int step = 0; step < KEYBOARD_MODE_COUNT; ++step) {
    next = (OledKeyboardMode)((next + 1) % KEYBOARD_MODE_COUNT);
    if (oledKeyboardModeUsable(next)) break;
  }

  // Leaving MIC abandons anything in flight: the wearer navigated away, so a
  // capture must not keep running (or a transcript land) behind a grid page.
  if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC && next != KEYBOARD_MODE_MIC) {
    dictationCancel();
  }
  gOledKeyboardState.mode = next;

  const char* modeName = "unknown";
  switch (gOledKeyboardState.mode) {
    case KEYBOARD_MODE_UPPERCASE: modeName = "UPPERCASE"; break;
    case KEYBOARD_MODE_LOWERCASE: modeName = "lowercase"; break;
    case KEYBOARD_MODE_NUMBERS: modeName = "123"; break;
    case KEYBOARD_MODE_SYMBOLS: modeName = "symbols"; break;
    case KEYBOARD_MODE_PATTERN: modeName = "PATTERN"; break;
    case KEYBOARD_MODE_MIC: modeName = "MIC"; break;
    case KEYBOARD_MODE_COUNT: break; // Should never happen
  }

  DEBUG_DISPLAYF("[KEYBOARD] Mode changed to: %s\n", modeName);
}

static bool oledKeyboardConsumeDictationText() {
  char text[DICTATION_MAX_TEXT + 1] = {};
  DictationTextReceipt receipt;
  if (!dictationPeekTextFor(SOURCE_LOCAL_DISPLAY, text, sizeof(text), &receipt)) return false;
  const int available = gOledKeyboardState.maxLength - gOledKeyboardState.textLength;
  const size_t prefix = receipt.offset == 0 && gOledKeyboardState.textLength > 0 &&
      gOledKeyboardState.text[gOledKeyboardState.textLength - 1] != ' ' ? 1 : 0;
  if (available <= static_cast<int>(prefix)) {
    memset(text, 0, sizeof(text));
    dictationFieldFullFor(SOURCE_LOCAL_DISPLAY);
    return true;
  }
  const size_t count = std::min(static_cast<size_t>(receipt.length),
                                static_cast<size_t>(available) - prefix);
  if (prefix) gOledKeyboardState.text[gOledKeyboardState.textLength++] = ' ';
  memcpy(gOledKeyboardState.text + gOledKeyboardState.textLength, text, count);
  gOledKeyboardState.textLength += count;
  gOledKeyboardState.text[gOledKeyboardState.textLength] = '\0';
  memset(text, 0, sizeof(text));
  if (!dictationCommitTextFor(SOURCE_LOCAL_DISPLAY, receipt, count))
    dictationCancelFor(SOURCE_LOCAL_DISPLAY);
  else if (gOledKeyboardState.textLength >= gOledKeyboardState.maxLength)
    dictationFieldFullFor(SOURCE_LOCAL_DISPLAY);
  return true;
}

void oledKeyboardDictationTick() {
  if (!gOledKeyboardState.active) return;
  if (gOledKeyboardState.dictationPolicy !=
      OledKeyboardDictationPolicy::ALLOW_PLAINTEXT) {
    // A denied field must neither keep a local capture alive nor drain a staged
    // transcript, even if another module wrote KEYBOARD_MODE_MIC directly.
    if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC) {
      dictationCancel();
      gOledKeyboardState.mode = KEYBOARD_MODE_LOWERCASE;
      oledMarkDirty();
    }
    return;
  }
  if (gOledKeyboardState.mode != KEYBOARD_MODE_MIC) return;

  dictationTick();

  // Both providers use the same non-destructive peek and exact commit.
  if (oledKeyboardConsumeDictationText()) {
    oledMarkDirty();
    return;
  }

  // Keep the frame moving only while something is actually happening — the
  // level meter and elapsed counter animate, an idle "ready" page does not.
  const DictationSnapshot snap = dictationSnapshotNow();
  if (snap.state == DictationState::RECORDING ||
      snap.state == DictationState::WAITING) {
    oledMarkDirty();
  }
}

// ============================================================================
// Autocomplete Support (Select button triggers suggestions)
// ============================================================================

void oledKeyboardSetAutocomplete(OledKeyboardAutocompleteFunc func, void* userData) {
  gOledKeyboardState.autocompleteFunc = func;
  gOledKeyboardState.autocompleteUserData = userData;
  DEBUG_DISPLAYF("[KEYBOARD] Autocomplete provider %s\n", func ? "set" : "cleared");
}

void oledKeyboardTriggerAutocomplete() {
  if (!gOledKeyboardState.autocompleteFunc) {
    DEBUG_DISPLAYF("[KEYBOARD] No autocomplete provider set");
    return;
  }
  
  // Call the autocomplete provider
  gOledKeyboardState.suggestionCount = gOledKeyboardState.autocompleteFunc(
    gOledKeyboardState.text,
    gOledKeyboardState.suggestions,
    OLED_KEYBOARD_MAX_SUGGESTIONS,
    gOledKeyboardState.autocompleteUserData
  );
  
  if (gOledKeyboardState.suggestionCount > 0) {
    gOledKeyboardState.showingSuggestions = true;
    gOledKeyboardState.selectedSuggestion = 0;
    DEBUG_DISPLAYF("[KEYBOARD] Autocomplete found %d suggestions for '%s'\n", gOledKeyboardState.suggestionCount, oledKeyboardTraceText());
  } else {
    DEBUG_DISPLAYF("[KEYBOARD] No suggestions found for '%s'\n", oledKeyboardTraceText());
  }
}

void oledKeyboardSelectSuggestion() {
  if (!gOledKeyboardState.showingSuggestions || gOledKeyboardState.suggestionCount == 0) {
    return;
  }
  
  const char* selected = gOledKeyboardState.suggestions[gOledKeyboardState.selectedSuggestion];
  if (selected) {
    // Copy the selected suggestion to the text field
    strncpy(gOledKeyboardState.text, selected, gOledKeyboardState.maxLength);
    gOledKeyboardState.text[gOledKeyboardState.maxLength] = '\0';
    gOledKeyboardState.textLength = strlen(gOledKeyboardState.text);
    DEBUG_DISPLAYF("[KEYBOARD] Selected suggestion: '%s'\n", selected);
  }
  
  oledKeyboardDismissSuggestions();
}

void oledKeyboardDismissSuggestions() {
  gOledKeyboardState.showingSuggestions = false;
  gOledKeyboardState.suggestionCount = 0;
  gOledKeyboardState.selectedSuggestion = 0;
}

bool oledKeyboardShowingSuggestions() {
  return gOledKeyboardState.showingSuggestions;
}

struct OledConfirmState {
  bool active;
  const char* line1;
  const char* line2;
  bool selectYes;
  OledConfirmCallback onYes;
  void* userData;
  OledConfirmCallback onNo;   // fired on No/cancel (optional; nullptr = no-op)
};

static OledConfirmState sOledConfirmState = {false, nullptr, nullptr, true, nullptr, nullptr, nullptr};

bool oledConfirmRequest(const char* line1, const char* line2, OledConfirmCallback onYes, void* userData, bool defaultYes, OledConfirmCallback onNo) {
  if (sOledConfirmState.active) return false;
  sOledConfirmState.active = true;
  sOledConfirmState.line1 = line1;
  sOledConfirmState.line2 = line2;
  sOledConfirmState.selectYes = defaultYes;
  sOledConfirmState.onYes = onYes;
  sOledConfirmState.userData = userData;
  sOledConfirmState.onNo = onNo;

  DEBUG_DISPLAYF("[OLED_CONFIRM] %s%s%s\n", line1 ? line1 : "",
                (line1 && line2) ? " | " : "",
                line2 ? line2 : "");
  DEBUG_DISPLAYF("[OLED_CONFIRM] Use UP/DOWN to select, A to confirm, B to cancel");
  oledMarkDirty();
  return true;
}

bool oledConfirmIsActive() {
  return sOledConfirmState.active;
}

// Identity replacement is not a user cancellation: callbacks captured by the
// old identity must be dropped, never invoked under its successor.
static void oledConfirmResetForSessionBoundary() {
  sOledConfirmState.active = false;
  sOledConfirmState.line1 = nullptr;
  sOledConfirmState.line2 = nullptr;
  sOledConfirmState.selectYes = true;
  sOledConfirmState.onYes = nullptr;
  sOledConfirmState.userData = nullptr;
  sOledConfirmState.onNo = nullptr;
}

static void oledConfirmClose(bool confirmed) {
  if (!sOledConfirmState.active) return;
  DEBUG_DISPLAYF("[OLED_CONFIRM] %s\n", confirmed ? "CONFIRMED" : "CANCELLED");
  OledConfirmCallback onNo = sOledConfirmState.onNo;
  void* ud = sOledConfirmState.userData;
  sOledConfirmState.active = false;
  sOledConfirmState.line1 = nullptr;
  sOledConfirmState.line2 = nullptr;
  sOledConfirmState.selectYes = true;
  sOledConfirmState.onYes = nullptr;
  sOledConfirmState.userData = nullptr;
  sOledConfirmState.onNo = nullptr;
  // onYes already fired in handleInput before close(true); fire onNo here for the
  // No/cancel path. Called after state is cleared so the callback may re-open.
  if (!confirmed && onNo) onNo(ud);
  oledMarkDirty();
}

static bool oledConfirmHandleInput(uint32_t newlyPressed) {
  if (!sOledConfirmState.active) return false;

  bool handled = false;

  // UP = Yes, DOWN = No. LEFT/RIGHT used to also toggle but that conflicted
  // with ANO LEFT-as-cancel — pressing LEFT would flip the selection then
  // immediately fire B-cancel in the same tick. UP/DOWN is sufficient and
  // unambiguous.
  if (gNavEvents.up) {
    sOledConfirmState.selectYes = true;
    oledMarkDirty();
    handled = true;
  } else if (gNavEvents.down) {
    sOledConfirmState.selectYes = false;
    oledMarkDirty();
    handled = true;
  }

  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    if (sOledConfirmState.selectYes) {
      if (sOledConfirmState.onYes) {
        sOledConfirmState.onYes(sOledConfirmState.userData);
      }
      oledConfirmClose(true);
    } else {
      oledConfirmClose(false);
    }
    handled = true;
  } else if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    oledConfirmClose(false);
    handled = true;
  }

  return handled;
}

// Portrait (64 x 128): the box covers the content zone (y21-105, y106 stays
// blank above the footer rule); the question wraps at 10 cells from x2 at a
// 9 px pitch, the detail after a 4 px break; two full-width 58 x 13 bars,
// Yes at y72 and No at y88, the selected one filled.
static void oledConfirmRenderPortrait() {
  namespace P = oled_layout::portrait;
  const int w = SCREEN_WIDTH;
  const int boxH = P::kContentBottom - P::kContentY + 1;
  oledDisplay->fillRect(0, P::kContentY, w, boxH, DISPLAY_COLOR_BLACK);
  oledDisplay->drawRect(0, P::kContentY, w, boxH, DISPLAY_COLOR_WHITE);
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  const int cols = oled_layout::cellsIn(w - 4);
  int y = P::kContentY + 4;
  auto printLines = [&](const char* text) {
    const auto lines = oled_message::wrap(text, cols, 3);
    for (int i = 0; i < lines.count; ++i) {
      oledDisplay->setCursor(2, y);
      oledDisplay->print(lines.text[i]);
      y += 9;
    }
  };
  if (sOledConfirmState.line1) printLines(sOledConfirmState.line1);
  if (sOledConfirmState.line2) {
    y += 4;
    printLines(sOledConfirmState.line2);
  }
  const int barX = 3, barW = w - 6, barH = 13;
  const int yesY = 72, noY = 88;
  auto bar = [&](int by, const char* label, bool selected) {
    if (selected) {
      oledDisplay->fillRect(barX, by, barW, barH, DISPLAY_COLOR_WHITE);
      oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
    } else {
      oledDisplay->drawRect(barX, by, barW, barH, DISPLAY_COLOR_WHITE);
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    }
    const int n = (int)strlen(label);
    oledDisplay->setCursor(barX + (barW - oled_layout::textWidth(n)) / 2, by + 3);
    oledDisplay->print(label);
  };
  bar(yesY, "Yes", sOledConfirmState.selectYes);
  bar(noY, "No", !sOledConfirmState.selectYes);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
}

static void oledConfirmRender() {
  if (!sOledConfirmState.active || !oledDisplay) return;
  if (oledPortrait()) {
    oledConfirmRenderPortrait();
    return;
  }

  // Fill the content region (between the header and footer bars). Both bars are
  // drawn ON TOP of content afterwards, so keeping the box within
  // [OLED_CONTENT_START_Y, +OLED_CONTENT_HEIGHT) means neither overdraws its
  // border — and the full content height leaves room for two text lines plus the
  // Yes/No rows without clipping past the bottom edge.
  const int boxX = 2;
  const int boxY = OLED_CONTENT_START_Y;         // 1px below the header boundary line (Y=OLED_HEADER_HEIGHT-1)
  const int boxW = SCREEN_WIDTH - 4;
  const int boxH = OLED_CONTENT_HEIGHT - 2;      // 1px above the footer boundary line (Y=OLED_HEADER_HEIGHT+OLED_CONTENT_HEIGHT)

  oledDisplay->fillRect(boxX, boxY, boxW, boxH, DISPLAY_COLOR_BLACK);
  oledDisplay->drawRect(boxX, boxY, boxW, boxH, DISPLAY_COLOR_WHITE);

  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);

  int y = boxY + 4;
  if (sOledConfirmState.line1) {
    oledDisplay->setCursor(boxX + 4, y);
    oledDisplay->print(sOledConfirmState.line1);
    y += 10;
  }
  if (sOledConfirmState.line2) {
    oledDisplay->setCursor(boxX + 4, y);
    oledDisplay->print(sOledConfirmState.line2);
    y += 10;
  }

  // Yes/No rows anchored to the bottom, fully inside the border (No row bottom
  // sits 1px above boxY+boxH-1).
  const int optX = boxX + 6;
  const int optW = boxW - 12;
  const int optH = 9;
  const int noY  = boxY + boxH - 2 - optH;   // bottom option
  const int yesY = noY - (optH + 2);         // option above it

  if (sOledConfirmState.selectYes) {
    oledDisplay->fillRect(optX, yesY, optW, optH, DISPLAY_COLOR_WHITE);
    oledDisplay->setTextColor(DISPLAY_COLOR_BLACK, DISPLAY_COLOR_WHITE);
  } else {
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  }
  oledDisplay->setCursor(optX + 2, yesY + 1);
  oledDisplay->print("Yes");

  if (!sOledConfirmState.selectYes) {
    oledDisplay->fillRect(optX, noY, optW, optH, DISPLAY_COLOR_WHITE);
    oledDisplay->setTextColor(DISPLAY_COLOR_BLACK, DISPLAY_COLOR_WHITE);
  } else {
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  }
  oledDisplay->setCursor(optX + 2, noY + 1);
  oledDisplay->print("No");

  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
}

// ============================================================================
// OLED Footer Drawing (merged from oled_footer.cpp)
// ============================================================================

#include "System_Settings.h"
#include "OLED_ESPNow.h"
#include "OLED_ConsoleBuffer.h"
#include "System_User.h"

#if ENABLE_BLUETOOTH
#include "BLE_Server.h"
#endif

// Draw a small curved back arrow icon (↩) inline at current cursor, 7px wide x 5px tall
void oledDrawBackArrowIcon(Adafruit_SSD1306* d, int footerY) {
  //     XX.       0x0C
  //       X       0x02
  //  X  XX.       0x46
  // XXXXXX.       0xFC
  //  X.....       0x40
  static const uint8_t icon[] PROGMEM = {0x0C, 0x02, 0x46, 0xFC, 0x40};
  int x = d->getCursorX();
  d->drawBitmap(x, footerY + 1, icon, 7, 5, DISPLAY_COLOR_WHITE);
  d->setCursor(x + 8, footerY);  // advance past icon + 1px gap
}
static void drawBackArrowIcon(Adafruit_SSD1306* d, int footerY) {
  oledDrawBackArrowIcon(d, footerY);
}

// Draw the persistent button hint footer for the current mode/state
void drawOledFooter() {
  if (!oledDisplay) return;
  
  // Skip footer for animations and screen off mode
  if (currentOledMode == OLED_ANIMATION || currentOledMode == OLED_OFF) {
    return;
  }
  
  // Footer starts after header + content area
  const int footerStartY = OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT;
  const int footerY = footerStartY + 2;  // Text position (2px below separator)
  const bool portrait = oledPortrait();
  
  // Clear footer area (prevents content from leaking through)
  oledDisplay->fillRect(0, footerStartY, SCREEN_WIDTH, SCREEN_HEIGHT - footerStartY, DISPLAY_COLOR_BLACK);
  
  // Draw separator line above footer
  // For logo mode, draw shorter line with vertical box around "Back" text
  if (currentOledMode == OLED_LOGO && !portrait) {
    // Horizontal line - only 1/3 width from left
    oledDisplay->drawFastHLine(0, footerStartY, SCREEN_WIDTH / 3, DISPLAY_COLOR_WHITE);
    // Vertical line down from end of horizontal line
    oledDisplay->drawFastVLine(SCREEN_WIDTH / 3, footerStartY, OLED_FOOTER_HEIGHT, DISPLAY_COLOR_WHITE);
  } else {
    // Normal full-width separator for other modes
    oledDisplay->drawFastHLine(0, footerStartY, SCREEN_WIDTH, DISPLAY_COLOR_WHITE);
  }
  
  // Set text properties
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  oledDisplay->setCursor(0, footerY);

  const char* hints = nullptr;
  if (oledConfirmIsActive()) {
    // B closes the dialog as No; portrait names that outcome on its chip.
    hints = portrait ? "A:Select B:No" : "A:Select B:Cancel";
  } else if (oledKeyboardIsActive()) {
    // Keyboard hints override the mode's. Landscape spells them as before
    // ("B:Back" draws as B: and the back arrow); portrait gives each button
    // its slot, and X completes the text as START does.
    if (gOledKeyboardState.mode == KEYBOARD_MODE_PATTERN) {
      hints = portrait ? "A:Done B:Cancel Y:Undo" : "A:Done Y:Undo B:Back";
    } else if (gOledKeyboardState.mode == KEYBOARD_MODE_MIC) {
      hints = portrait ? "A:Rec B:Cancel X:OK Y:Del" : "A:Rec Y:Del X:OK B:Back";
    } else if (gOledKeyboardState.showingSuggestions) {
      hints = portrait ? "A:Pick B:Cancel" : "A:Pick B:Back\x1e\x1f:Nav";
    } else if (gOledKeyboardState.autocompleteFunc) {
      hints = portrait ? "A:Select X:OK Y:Delete" : "A:Sel Y:Del S:OK";
    } else {
      hints = portrait ? "A:Select B:Cancel X:OK Y:Delete" : "A:Sel Y:Del B:Back S:OK";
    }
  }

  // Check registered mode hints first (avoids central switch for self-describing modes)
  if (!hints) {
    const OledModeEntry* regMode = findOledMode(currentOledMode);
    if (regMode && regMode->hints) {
      hints = regMode->hints;
    }
  }
  
  // Fall back to central switch for modes without registered hints
  // OLED_MENU hints provided via OledModeEntry registration (static "A:Select B:Back")
  if (!hints) switch (currentOledMode) {
    case OLED_NOTIFICATIONS:
      if (sNcLevel == NC_KINDS) {
        hints = sNcFlowDevice ? "A:Cycle B:Back" : "A:Toggle B:Back";
      } else if (sNcLevel != NC_NONE) {
        hints = "A:Select B:Back";
      } else if (sNotificationsShowingDetail) {
        hints = "\x18\x19:Nav B:Back";  // slim up/down arrows (detail nav is up/down)
      } else {
        hints = "A:Detail X:Clear Y:Cfg B:Back";  // list view
      }
      break;
    case OLED_ESPNOW:
      #if ENABLE_ESPNOW
      {
        switch (gOledEspNowState.currentView) {
          case ESPNOW_VIEW_INIT_PROMPT:
            hints = "Y:Setup B:Back";
            break;
          case ESPNOW_VIEW_NAME_KEYBOARD:
            hints = "A:Type X:Done B:Cancel";
            break;
          case ESPNOW_VIEW_DEVICE_LIST:
            hints = "A:Go X:Flt Y:Sort B:Back";  // X cycles the filter, Y the sort
            break;
          case ESPNOW_VIEW_DEVICE_DETAIL:
            // File mode shows a Send/Receive selector (A=select); Text/Remote send (A=send).
            hints = (gOledEspNowState.interactionMode == ESPNOW_MODE_FILE)
                      ? "A:Select X:Mode B:Back"
                      : "A:Send X:Mode B:Back";
            break;
          case ESPNOW_VIEW_MODE_SELECT:
            hints = "A:Select B:Cancel";
            break;
          case ESPNOW_VIEW_PAIRING:
            hints = "A:Toggle B:Back";
            break;
          case ESPNOW_VIEW_TEXT_KEYBOARD:
            hints = "A:Type X:Done B:Cancel";
            break;
          case ESPNOW_VIEW_REMOTE_FORM:
            // The form itself (its keyboard draws its own footer): A edits the
            // selected field, Y sends, as oledEspNowHandleRemoteFormInput reads them.
            hints = "A:Edit Y:Send B:Back";
            break;
          default:
            hints = "B:Back";
            break;
        }
      }
      #else
      hints = "B:Back";
     #endif
      break;
      
    // OLED_NETWORK_INFO / OLED_NETWORK_STATUS / OLED_WEB_STATS / OLED_WEB_STATUS hints
    // provided via OledModeEntry::hints in OLED_Mode_Network.cpp

    case OLED_FILE_BROWSER: {
      // Per-level hints: 0=LIST, 1=ACTION_MENU, 2=VIEW (see FbLevel in
      // OLED_Mode_FileBrowser.cpp). Files now open an action menu on A.
      const int fbLevel = oledFileBrowserActiveLevel();
      if (fbLevel == 1) {
        hints = "A:Sel B:Back";
      } else if (fbLevel == 2) {
        hints = "\x18\x19:Scroll B:Back";
      } else if (fileBrowserRenderData.valid && fileBrowserRenderData.selectedIsFolder) {
        hints = "A:Open B:Back";
      } else {
        hints = "A:Menu B:Back";
      }
      break;
    }
      
    // OLED_BLUETOOTH / _STATUS / _G2 / _G2_STATUS hints come from OledModeEntry::hints

    // OLED_SYSTEM_STATUS, OLED_SENSOR_DATA, OLED_SENSOR_LIST, OLED_BOOT_SENSORS, OLED_MEMORY_STATS
    // hints provided via OledModeEntry registration (static "B:Back")

    case OLED_RTC_DATA:
#if ENABLE_RTC_SENSOR
      {
        // Y syncs the clock over NTP (rtcInputHandler).
        hints = (gRtcRunning && gRtcConnected) ? "X:Stop Y:NTP B:Back" : "X:Start B:Back";
      }
#else
      hints = "B:Back";
#endif
      break;

    case OLED_TOF_DATA:
      hints = (gTofRunning && gTofConnected) ? "X:Stop B:Back" : "X:Start B:Back";
      break;

    case OLED_PRESENCE_DATA:
#if ENABLE_PRESENCE_SENSOR
      {
        hints = (gPresenceRunning && gPresenceConnected) ? "X:Stop B:Back" : "X:Start B:Back";
      }
#else
      hints = "B:Back";
#endif
      break;
    
    // OLED_REMOTE hints provided via OledModeEntry registration (static "A:Select  B:Back")
    // OLED_CUSTOM_TEXT, OLED_LOGO, OLED_ANIMATION hints provided via OledModeEntry registration (static "B:Back")

    case OLED_CLI_VIEWER:
      // Live, Paused and Reader each publish their own hint while rendering.
      hints = oledCliViewerFooterHint();
      break;

    case OLED_CLI_INPUT:
      hints = "A:Send B:Back";
      break;

    case OLED_LLM:
      {
#if ENABLE_LLM_BACKEND
        // The LLM screen's hint changes with its state (home, chat, pickers)
        // and carries its status lines; it sets it while rendering.
        hints = oledLlmFooterHint();
#else
        hints = "B:Back";
#endif
      }
      break;

    case OLED_LOGIN:
      {
        // Check if user is already authenticated
        bool isAuthed = isTransportAuthenticated(SOURCE_LOCAL_DISPLAY);
        
        if (gSettings.localDisplayRequireAuth && !isAuthed) {
          // Auth required and not logged in - can't go back, only login
          hints = "A:Select";
        } else {
          // Either auth not required, or user is already logged in (session switching)
          hints = "A:Select B:Back";
        }
      }
      break;
      
    case OLED_GPS_MAP:
      {
#if ENABLE_MAPS
        hints = oledMapFooterHint();
#else
        hints = "B:Back";
#endif
      }
      break;
      
    case OLED_OFF:
      hints = nullptr;  // No hints for OFF mode
      break;
      
    case OLED_UNAVAILABLE:
      // A feature that is not built has no X action
      if (unavailableOledAvailability == MenuAvailability::NOT_BUILT) {
        hints = "B:Back";  // Can only go back, no action available
      } else if (unavailableOledTarget == OLED_ESPNOW) {
        hints = "X:Setup B:Back";  // X opens ESP-NOW setup (then Y to name device)
      } else if (unavailableOledTarget == OLED_AUTOMATIONS) {
        hints = "X:Enable B:Back";  // X enables automation system
      } else {
        hints = "X:Start B:Back";  // X attempts to initialize/start sensor, B returns to menu
      }
      break;
      
    default:
      // For registered modes (thermal, GPS, FM radio, etc.)
      hints = "B:Back";
      break;
  }
  
  // Portrait: two rows of four fixed chips (A B / X Y), each an inverted
  // letter and a verb of at most 3 glyphs; a button with no action leaves its
  // slot blank, so the chips never move.
  if (portrait) {
    namespace L = oled_layout;
    L::FooterChips chips;
    L::parseFooterHints(hints, chips);
    // B goes back on every screen that does not take it (an unhandled B pops
    // the screen), so its chip shows even where a landscape hint had no room
    // for it. Not on the login screen (no way back while a login is needed)
    // and not over the keyboard or a confirmation, which name B themselves.
    if (!chips.verb[L::kSlotB][0] && currentOledMode != OLED_LOGIN && !oledConfirmIsActive() &&
        !oledKeyboardIsActive() && currentOledMode != OLED_LOGO) {
      memcpy(chips.verb[L::kSlotB], "Bck", 4);
    }
    static const char kLetters[L::kSlotCount] = {'A', 'B', 'X', 'Y'};
    for (int slot = 0; slot < L::kSlotCount; ++slot) {
      if (!chips.verb[slot][0]) continue;
      const int cx = L::chipX(slot), cy = L::chipY(slot);
      oledDisplay->fillRect(cx, cy, L::portrait::kChipW, L::portrait::kChipH, DISPLAY_COLOR_WHITE);
      oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
      oledDisplay->setCursor(cx + 1, cy + 1);
      oledDisplay->print(kLetters[slot]);
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      oledDisplay->setCursor(cx + L::portrait::kChipW + 1, cy + 1);
      oledDisplay->print(chips.verb[slot]);
    }
    return;
  }

  // Draw the hint text, replacing "B:Back" with B: + curved arrow icon
  if (hints) {
    const char* backStr = strstr(hints, "B:Back");
    if (backStr) {
      // Print everything before "B:Back"
      int prefixLen = backStr - hints;
      if (prefixLen > 0) {
        char prefix[32];
        strncpy(prefix, hints, prefixLen);
        prefix[prefixLen] = '\0';
        oledDisplay->print(prefix);
      }
      // Draw "B:" + curved arrow icon
      oledDisplay->print("B:");
      drawBackArrowIcon(oledDisplay, footerY);
      // Print anything after "B:Back"
      const char* suffix = backStr + 6;  // strlen("B:Back") = 6
      if (*suffix) {
        oledDisplay->print(suffix);
      }
    } else {
      oledDisplay->print(hints);
    }
  }
}

// =============================================================================
// Shared Command Execution
// =============================================================================

#include "System_User.h"
#include "System_Command.h"
#include "System_AuthIdentity.h"  // gIdentityGeneration (session role cache)

// Returns true if the local display should be blocked pending authentication.
// Use this instead of repeating the three-part condition everywhere.
bool shouldBlockForDisplayAuth() {
  return gSettings.localDisplayRequireAuth && !gLocalDisplayAuthed && !oledBootModeActive;
}

// Role of the logged-in display account, kept with the OLED session mirror so
// menu frames and input handlers do not read users.json each time. Main-loop
// owned: oledApplyPendingSessionBoundary() drops it with the identity it
// describes, and any gIdentityGeneration change (role, delete, ban, unban)
// refills it on the next query. These flags shape the UI only; commands keep
// their own live role checks. A users.json edit through generic file
// operations bumps no generation, so the flags follow it at the next boundary.
struct OledSessionRole {
  bool resolved = false;  // false: the lookup failed or has not run
  uint32_t generation = 0;
  bool guest = true;      // fail closed until the account resolves
  bool admin = false;
};
static OledSessionRole sOledSessionRole;

// Live roster lookup for gLocalDisplayUser. This is a security gate, so it
// requires positive account resolution: a deleted/banned/malformed/unreadable
// named identity stays guest and non-admin until the revocation boundary
// catches up. Admin is then isAdminUser(), the same order authorizeCommand
// uses (role first, then the admin check).
static OledSessionRole oledLookupSessionRole(bool resolveAdmin) {
  OledSessionRole looked;
  // Stamped before the read: a bump that lands during it forces a refill.
  looked.generation = gIdentityGeneration.load(std::memory_order_acquire);
  String role;
  if (getUserAuthorizationRole(gLocalDisplayUser, role)) {
    looked.resolved = true;
    looked.guest = role == kRoleGuest;
    looked.admin = resolveAdmin && !looked.guest && isAdminUser(gLocalDisplayUser);
  }
  return looked;
}

// Cached on the OLED owner task; any other task reads live and leaves the
// main-loop cache alone (the owner compare does not bind the owner);
// requestOledMode() runs its gates on the owner. A failed lookup answers
// guest/non-admin and is retried on the next query rather than kept for the
// session.
static OledSessionRole oledSessionRole(bool needAdmin) {
  if (sOledOwnerTask.load(std::memory_order_acquire) != xTaskGetCurrentTaskHandle()) {
    return oledLookupSessionRole(needAdmin);
  }
  if (!sOledSessionRole.resolved ||
      sOledSessionRole.generation != gIdentityGeneration.load(std::memory_order_acquire)) {
    sOledSessionRole = oledLookupSessionRole(true);
  }
  return sOledSessionRole;
}

bool oledIsGuestSession() {
  if (!gLocalDisplayAuthed) return false;
  return oledSessionRole(false).guest;
}

bool oledSessionIsAdmin() {
  return gLocalDisplayAuthed && oledSessionRole(true).admin;
}

bool oledModeAllowedForGuest(OledMode mode) {
  switch (mode) {
    // Shell / auth / cosmetic
    case OLED_OFF:
    case OLED_MENU:
    case OLED_SENSOR_MENU:
    case OLED_LOGIN:
    case OLED_LOGOUT:
    case OLED_LOGO:
    case OLED_ANIMATION:
    case OLED_BOOT_SENSORS:
    case OLED_UNAVAILABLE:
    case OLED_CUSTOM_TEXT:
    // Status / viewers
    case OLED_SYSTEM_STATUS:
    case OLED_MEMORY_STATS:
    case OLED_PERF_STATS:      // read-only profiler — guest-safe viewer
    case OLED_NOTIFICATIONS:
    case OLED_CLI_VIEWER:
    case OLED_WEB_STATS:
    case OLED_WEB_STATUS:
    case OLED_MESH_STATUS:
    case OLED_NETWORK_STATUS:
    case OLED_SPEECH_STATUS:
    case OLED_BLUETOOTH_STATUS:
    case OLED_BLUETOOTH_G2_STATUS:
    case OLED_REMOTE_SENSORS:
    // Sensor views
    case OLED_SENSOR_DATA:
    case OLED_SENSOR_LIST:
    case OLED_THERMAL_VISUAL:
    case OLED_IMU_ACTIONS:
    case OLED_GPS_DATA:
    case OLED_TOF_DATA:
    case OLED_APDS_DATA:
    case OLED_GAMEPAD_VISUAL:
    case OLED_RTC_DATA:
    case OLED_PRESENCE_DATA:
    case OLED_FM_RADIO:
    // Map view + files browse (FS guest = read-only)
    case OLED_GPS_MAP:
    case OLED_FILE_BROWSER:
      return true;
    default:
      return false;
  }
}

bool oledGuestBlocksMutate() {
  if (!oledIsGuestSession()) return false;
  oledToastShow("View-only", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
  return true;
}

// Public AuthContext builder — single source of truth for "what OLED
// identity looks like." Used by buildOledCommand (async-submit path) and
// oledFileBrowserAuthContext (sync direct-FS path). Mirrors
// g2HijackAuthContext on the G2 side; centralizing prevents the drift-bug
// class that Pass 1 caught on G2 (two hand-built AuthContexts in different
// files going out of sync as fields are added/changed). Also explicitly
// initializes `opaque = nullptr` — buildOledCommand previously relied on
// `Command uc;` default-init, leaving opaque uninitialized (benign because
// executeCommand only reads opaque under SOURCE_WEB, but a latent bug).
//
// When displayRequireAuth is off, the "AuthBypass" reserved name is
// stamped so audit logs read `[CMD] AuthBypass@display: ...` (clear
// physical-user origin) instead of `[CMD] @display: ...` (ambiguous —
// could be a username-propagation bug). Reserved name; see adminCreateUser.
AuthContext oledAuthContext(const char* path) {
  AuthContext ctx;
  ctx.transport = SOURCE_LOCAL_DISPLAY;
  // Bind actions to the identity currently visible to the physical operator,
  // not to a newer authority generation that may have arrived midway through
  // input handling. buildOledCommand() pairs this mirror with its exact epoch;
  // if authority changed, the central live-session fence rejects the command.
  ctx.user      = gLocalDisplayAuthed ? gLocalDisplayUser
                                      : String(kAuthBypassUser);
  ctx.ip        = "oled";
  ctx.path      = path ? path : "/oled";
  ctx.sid       = "";
  ctx.opaque    = nullptr;
  return ctx;
}

// Build a Command struct for OLED-originated commands.
// Routed through cmd_exec for unified output routing, audit logging, and
// stack safety.
static Command buildOledCommand(const String& cmdLine) {
  Command uc;
  uc.line = cmdLine;
  uc.ctx.origin = ORIGIN_LOCAL_DISPLAY;
  uc.ctx.auth = oledAuthContext("/oled/command");
  uc.ctx.id = (uint32_t)millis();
  uc.ctx.timestampMs = (uint32_t)millis();
  uc.ctx.transportSessionEpoch = sOledUiSessionEpoch;
  // The local display is a stateful endpoint. Requiring its exact boot-local
  // generation makes an allocation/capture failure fail closed.
  uc.ctx.behaviorFlags |= COMMAND_CONTEXT_REQUIRE_LIVE_SESSION;
  uc.ctx.outputMask = MSG_ROUTE_FILE;  // file log + OLED console (via MSG_ROUTE_OLED), no serial echo
  uc.ctx.validateOnly = false;
  uc.ctx.replyHandle = nullptr;
  uc.ctx.httpReq = nullptr;
  return uc;
}

bool submitOledCommandForSession(const String& line, TransportSessionEpoch epoch,
                                 ExecAsyncCallback callback, void* context) {
  Command command = buildOledCommand(line);
  command.ctx.behaviorFlags |= COMMAND_CONTEXT_MODE_INDEPENDENT;
  if (!epoch || command.ctx.transportSessionEpoch != epoch) return false;
  return submitCommandAsync(command, callback, context);
}

// True when `epoch` is still the live display session, checked under the
// display lifecycle writer (linearized with login, logout and replacement).
// The writer is released before this returns: it covers the check only, never
// a copy or a display push (System_User.h).
static bool oledDisplayEpochLiveUnderWriter(TransportSessionEpoch epoch) {
  if (!localDisplayTransportSessionBeginDelivery(epoch)) return false;
  localDisplayTransportSessionEndDelivery();
  return true;
}

void oledCommandReplyText(bool ok, const char* reply, const char* okText,
                          const char* failText, char* out, size_t outSize) {
  if (!out || outSize == 0) return;
  if (ok) {
    snprintf(out, outSize, "%s", okText ? okText : "");
    return;
  }
  // The toast box shows ~15 columns by a few lines: the executor's privilege
  // refusals (logging's included) become a fixed short text; any other reply
  // loses its error token, and a long one keeps its first sentence ("This
  // recording belongs to alice." for a recording someone else started).
  if (!reply) reply = "";
  if (commandReplyIsAdminRefusal(reply)) {
    snprintf(out, outSize, "%s",
             commandReplyIsSuperAdminRefusal(reply) ? "Needs a super admin" : "Needs an admin");
    return;
  }
  // A reply line that fits the toast is shown whole, so a short error keeps
  // its next step ("ESP-NOW not initialized. Run 'openespnow' first."); a
  // longer one keeps its first sentence.
  constexpr size_t kWholeLineMax = 64;
  const char* reason = oled_message::reason(reply);
  const size_t line = strcspn(reason, "\r\n");
  const size_t sentenceLength =
      line <= kWholeLineMax ? line : oled_message::firstSentenceLength(reason);
  if (sentenceLength == 0) {
    snprintf(out, outSize, "%s", failText ? failText : "");
  } else {
    snprintf(out, outSize, "%.*s", (int)sentenceLength, reason);
  }
}

// The verdict and refusal toast of an OLED command, background or waited for.
static bool oledReportCommandReply(bool executed, const char* reply) {
  if (executed && !oled_message::isError(reply)) {
    return true;
  }
  char text[oled_message::kMessageBytes];
  oledCommandReplyText(false, reply, nullptr, "Command failed. Check logs.", text, sizeof(text));
  oledToastShow(text, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
  return false;
}

// Runs the line on cmd_exec and waits for the reply (up to 2 s + 60 s), then
// toasts a refusal. Only for a caller that is not the display task, which
// cannot share the in-flight slot (oledRunBackgroundAction).
static bool oledRunCommandWaiting(const String& cmd) {
  char out[oled_message::kMessageBytes];
  out[0] = '\0';
  Command uc = buildOledCommand(cmd);
  String outStr;
  bool success = submitAndExecuteSync(uc, outStr);

  // A remote login/logout may replace this display session while cmd_exec is
  // working. Never expose an old identity's result to the replacement user:
  // validate under the writer, copy outside it, then re-check. A closed epoch
  // is never live again, so the lock-free re-check (it opens nothing) sees a
  // replacement that landed during the copy, and the copy is wiped.
  const TransportSessionEpoch epoch = uc.ctx.transportSessionEpoch;
  if (!oledDisplayEpochLiveUnderWriter(epoch)) {
    success = false;
  } else {
    strlcpy(out, outStr.c_str(), sizeof(out));
    if (!transportSessionEpochIsLive(SOURCE_LOCAL_DISPLAY, epoch)) {
      memset(out, 0, sizeof(out));
      success = false;
    } else if (!success && outStr.length() > 0) {
      DEBUG_DISPLAYF("[OLED_CMD] Command failed: %s", out);
    }
  }
  return oledReportCommandReply(success, out);
}

// The one OLED command in flight, for oledRunCommandAsync and the
// fire-and-forget executeOledCommand (OLED background commands, step 1,
// 2026-11-22). The line goes to cmd_exec through a PendingCommand, the serial
// console's and UART link's mechanism (S-11), and the call returns at once:
// the frame loop polls it in oledDeliverCommandReply(), so the screen, sensor
// logging, Bluetooth and glasses upkeep, the scheduler and the OTA probation
// heartbeat keep running while the command waits for queue room (up to 2 s)
// and its reply (up to 60 s). One command at a time: a press while one runs
// is refused with a short "Busy" toast, never queued. Display (owner) task
// only, like everything the input handlers touch.
//
// Across a logout or a replaced display session the command keeps the slot
// until it ends: it is still running on cmd_exec (which runs one command at a
// time anyway), so the hourglass and a "Busy" refusal are true for the new
// session too and name nothing of the old one. What belongs to the old session
// is dropped when it ends (oledDeliverCommandReply): its reply, refusal reason
// (admin gates included) and success toast are not shown, and its done
// callback gets false.
namespace {
struct OledCommandInFlight {
  PendingCommand pending;
  OledCommandDoneFn done = nullptr;
  const void* context = nullptr;
  bool toastSuccess = false;  // executeOledCommand: success shows the reply
  bool quietRefusal = false;  // done words its own refusal
  bool holdInput = false;     // a secret form waits on it: SELECT does not leave
};
OledCommandInFlight sOledCommand;
constexpr uint32_t kOledBusyToastMs = 1500;
constexpr uint32_t kOledResultToastMs = 2500;
}  // namespace

bool oledCommandBusy() { return sOledCommand.pending.busy(); }

// Called by a secret form right after its command started: the form holds
// input until the reply, so the global SELECT must not take the screen away.
void oledCommandHoldInput() {
  if (sOledCommand.pending.busy()) sOledCommand.holdInput = true;
}

static bool oledCommandHoldsInput() {
  return sOledCommand.pending.busy() && sOledCommand.holdInput;
}

// The result toast of a background action that succeeded: the reply without
// the executor's "OK: " stamp or a handler's "SUCCESS:", its whole first line
// when that fits the toast, otherwise its first sentence; "Done" for a bare
// "OK", a structured (JSON) reply or nothing at all.
static void oledCommandSuccessText(const char* reply, char* out, size_t outSize) {
  if (!out || outSize == 0) return;
  const char* body = oled_message::trim(commandReplyBody(reply));
  if (commandReplyConfirms(body)) {
    body += 7;  // "SUCCESS"
    while (*body == ':' || *body == ' ' || *body == '\t') ++body;
  }
  if (commandReplyIsBareOk(body)) body = "";
  constexpr size_t kWholeLineMax = 64;  // as oledCommandReplyText
  const size_t line = *body == '{' || *body == '[' ? 0 : strcspn(body, "\r\n");
  const size_t length = line <= kWholeLineMax ? line : oled_message::firstSentenceLength(body);
  if (length == 0) {
    snprintf(out, outSize, "Done");
  } else {
    snprintf(out, outSize, "%.*s", (int)length, body);
  }
}

// False only for "Busy" or a stale expected session. The line is first tried
// on the next oledDeliverCommandReply, so a line the executor cannot take
// (empty, over the limit, no memory) ends there like any other refusal.
static bool oledStartBackgroundCommand(const String& line, OledCommandDoneFn done,
                                       const void* context, bool toastSuccess,
                                       bool quietRefusal = false,
                                       bool sessionBound = false,
                                       TransportSessionEpoch expectedEpoch = kNoTransportSessionEpoch) {
  if (sessionBound && (expectedEpoch == kNoTransportSessionEpoch ||
                       sOledUiSessionEpoch != expectedEpoch)) {
    return false;
  }
  if (sOledCommand.pending.busy()) {
    oledToastShow("Busy", kOledBusyToastMs);
    return false;
  }
  if (!sOledCommand.pending.start(buildOledCommand(line), (uint32_t)millis())) return false;
  sOledCommand.done = done;
  sOledCommand.context = context;
  sOledCommand.toastSuccess = toastSuccess;
  sOledCommand.quietRefusal = quietRefusal;
  sOledCommand.holdInput = false;
  oledMarkDirty();  // the busy indicator
  return true;
}

// The line may carry a secret (password, passphrase): the copy made here is
// wiped; the slot's own copy is wiped when the command ends.
bool oledRunCommandAsync(const char* cmd, OledCommandDoneFn done, const void* context,
                         bool quietRefusal) {
  String line(cmd ? cmd : "");
  const bool started = oledStartBackgroundCommand(line, done, context, false, quietRefusal);
  secureClearString(line);
  return started;
}

bool oledRunCommandAsyncForSession(const char* cmd, TransportSessionEpoch expectedEpoch,
                                   OledCommandDoneFn done, const void* context,
                                   bool quietRefusal) {
  String line(cmd ? cmd : "");
  const bool started = oledStartBackgroundCommand(line, done, context, false, quietRefusal,
                                                  true, expectedEpoch);
  secureClearString(line);
  return started;
}

// For an action whose caller needs no verdict: the line runs in the
// background, and a refusal's reason is the toast when it ends; a success
// shows nothing, as the screen shows the new state. A caller on another task
// than the display's (none today) cannot share the in-flight slot and waits.
static void oledRunBackgroundAction(const String& argsInput, bool toastSuccess) {
  if (!oledIsOwnerTask()) {
    if (oledRunCommandWaiting(argsInput) && toastSuccess) {
      oledToastShow("Done", kOledResultToastMs, OledUiIcon::SUCCESS);
    }
    return;
  }
  (void)oledStartBackgroundCommand(argsInput, nullptr, nullptr, toastSuccess);
}

void executeOledCommand(const String& argsInput) {
  oledRunBackgroundAction(argsInput, false);
}

// An action whose result the screen does not show: a success also toasts
// what the command did.
void executeOledCommandShowResult(const String& argsInput) {
  oledRunBackgroundAction(argsInput, true);
}

// Display task, every pass of oledUpdate, panel running or not.
static void oledDeliverCommandReply() {
  if (!sOledCommand.pending.busy()) return;
  String reply;
  bool executed = false;
  const PendingCommand::Poll state =
      sOledCommand.pending.poll((uint32_t)millis(), reply, executed);
  if (state == PendingCommand::Poll::Waiting || state == PendingCommand::Poll::Idle) return;
  // Done, Refused (a line the executor cannot take, queue full for 2 s, out of
  // memory) or TimedOut (60 s): the reply carries the executor's text for
  // each, and the slot is free again.
  const OledCommandDoneFn done = sOledCommand.done;
  const void* const context = sOledCommand.context;
  const bool toastSuccess = sOledCommand.toastSuccess;
  const bool quietRefusal = sOledCommand.quietRefusal;
  sOledCommand.done = nullptr;
  sOledCommand.context = nullptr;
  sOledCommand.toastSuccess = false;
  sOledCommand.quietRefusal = false;
  sOledCommand.holdInput = false;
  oledMarkDirty();  // the busy indicator goes
  // A reply that outlived its display session (logout, or someone else logged
  // in) is not shown to whoever holds the display now.
  bool ok = false;
  const bool live =
      oledDisplayEpochLiveUnderWriter(sOledCommand.pending.context().transportSessionEpoch);
  if (live) {
    ok = quietRefusal ? (executed && !oled_message::isError(reply.c_str()))
                      : oledReportCommandReply(executed, reply.c_str());
    if (ok && toastSuccess) {
      char text[oled_message::kMessageBytes];
      oledCommandSuccessText(reply.c_str(), text, sizeof(text));
      oledToastShow(text, kOledResultToastMs, OledUiIcon::SUCCESS);
    }
  }
  if (done) done(ok, live ? reply.c_str() : nullptr, context);
  secureClearString(reply);  // a reply may echo a secret line
}

// The value-scroll rows (OLED background commands, step 2, 2026-11-22): FM
// tune and the LED brightness nudge. A row registers on its first step; the
// frame loop sends each row's newest waiting value once the slot is free
// (oledValueScrollPump, right after oledDeliverCommandReply, so a value that
// waited on the row's own command goes out on the frame that command ended).
namespace {
struct OledValueScrollRow {
  OledValueScroll* row;
  const char* format;  // one %ld
};
constexpr size_t kOledValueScrollRows = 4;
OledValueScrollRow sOledValueScrollRows[kOledValueScrollRows] = {};
}  // namespace

static void oledValueScrollDone(bool ok, const char* reply, const void* context) {
  (void)reply;
  for (OledValueScrollRow& entry : sOledValueScrollRows) {
    if (entry.row && entry.row == context) entry.row->finished(ok, (uint32_t)millis());
  }
  oledMarkDirty();  // the row may follow the device again
}

static void oledValueScrollPump() {
  for (OledValueScrollRow& entry : sOledValueScrollRows) {
    if (!entry.row) continue;
    int32_t value = 0;
    if (!entry.row->takeSend(sOledCommand.pending.busy(), value)) continue;
    char line[48];
    snprintf(line, sizeof(line), entry.format, (long)value);
    // The slot is free here, so this never says "Busy"; a refusal ends the
    // row's send through oledValueScrollDone.
    if (!oledStartBackgroundCommand(String(line), oledValueScrollDone, entry.row, false)) {
      entry.row->finished(false, (uint32_t)millis());
    }
  }
}

void oledValueScrollStep(OledValueScroll& row, const char* format, int32_t value) {
  OledValueScrollRow* slot = nullptr;
  for (OledValueScrollRow& entry : sOledValueScrollRows) {
    if (entry.row == &row) { slot = &entry; break; }
    if (!slot && !entry.row) slot = &entry;
  }
  if (!slot || !format) return;  // more rows than slots: a build-time mistake
  slot->row = &row;
  slot->format = format;
  row.want(value);
  oledMarkDirty();  // the row shows the new value at once
  oledValueScrollPump();
}

int32_t oledValueScrollShown(OledValueScroll& row, int32_t device) {
  if (row.follow(device, (uint32_t)millis())) oledMarkDirty();
  return row.shown(device);
}

// A display session boundary: no row sends a value the old session chose
// (the pump would build it with the new session's identity).
static void oledValueScrollSessionBoundary() {
  for (OledValueScrollRow& entry : sOledValueScrollRows) {
    if (entry.row) entry.row->dropWaiting();
  }
}

const char* oledBluetoothToggleCommand() {
#if ENABLE_BLUETOOTH
  // The quick toggle is the whole radio: `closeble` closes every device and
  // the console server and stops the shared stack. On it follows the saved
  // boot role: `openble` brings the client stack up (the peers with
  // auto-reconnect on come back by themselves); `openconsole` starts the app
  // console server. The Bluetooth menu's rows open and close one device each.
  if (bleSubsystemActive()) return "closeble";
  return gSettings.bleMode == BLE_MODE_SERVER ? "openconsole" : "openble";
#else
  return nullptr;
#endif
}


// =============================================================================
// MERGED FROM OLED_Display.cpp
// =============================================================================

// ============================================================================
// OLED Change Detection - Skip rendering when nothing has changed
// ============================================================================
// Uses existing sequence counters from sensor caches to detect changes.
//
// Everything below is a GENERATION COUNTER, never a "set a bool / clear the
// bool" flag, and that distinction is the whole point. A render frame is long:
// the displayUpdate() at its tail pushes the 1 KB framebuffer over I2C (~20 ms
// at 400 kHz, plus however long it waits for the bus lock). The frame runs on
// the main loop task, but oledMarkDirty() is called from OTHER tasks —
// cmd_exec for every CLI/web/BLE/ESP-NOW command, sensor tasks, ESP-NOW
// callbacks. With a bool, any mark that landed after the oledIsDirty() check
// but before the oledClearDirty() at the tail was wiped by that clear, and the
// change never reached the panel: the screen sat stale (or blank, if whatever
// made the change had also cleared the framebuffer) until some *unrelated*
// event marked it dirty again — usually the user nudging the joystick.
//
// So: mark = bump a counter; the frame snapshots the counters it is about to
// paint (oledSnapshotFrameSeqs) and clearDirty consumes only THOSE values. A
// mark that arrives mid-frame leaves seq != consumed and renders next frame.
static uint32_t sOledLastRenderedGamepadSeq = 0;
static unsigned long sOledLastRenderedSensorSeq = 0;
// Bumped atomically by oledMarkDirty() from any task. Release/acquire also
// makes an auth-boundary request's repaint visible to the main-loop reader.
static std::atomic<uint32_t> sOledDirtySeq{1};
static uint32_t sOledConsumedDirtySeq = 0;    // != sOledDirtySeq → forces the first render
// Keep rendering dirty until this millis() deadline (timed popups); 0 = none.
// It holds the latest mark that is still ahead and goes back to 0 once it has
// passed. As a running maximum of raw millis() values it stayed above millis()
// after the 49.7-day wrap for as long as the device had been up, so every
// frame was repainted and later marks, being smaller, were dropped. Atomic:
// a mark may arrive from another task while the frame loop clears a passed one.
static std::atomic<uint32_t> sOledDirtyUntilMs{0};

// Snapshot of the three counters taken when the in-flight frame committed to
// rendering. oledClearDirty() records these rather than "whatever is current
// now", which is what keeps mid-frame marks alive.
static uint32_t sOledFrameDirtySeq = 0;
static uint32_t sOledFrameGamepadSeq = 0;
static unsigned long sOledFrameSensorSeq = 0;

// Pending display-rotation request (oledrotation). setRotation() and the
// framebuffer belong to the render task; applyOledRotation() can be called from
// any task, so it records the request here and the next frame applies it at a
// safe boundary.
static volatile bool sOledRotationPending = false;
// A stick held across a turn of the screen now points another way: it is
// ignored until it is let go (no press of the new direction).
static bool sNavHeldAcrossTurn = false;

// The GFX rotation the saved setting asks for on this display: a value that is
// not 0/90/180/270, or a portrait turn on a display that only flips, is 0.
static int oledSavedRotation() {
  int rotation = oled_layout::rotationFromDegrees(gSettings.oledRotation);
  if (rotation < 0) rotation = 0;
#if DISPLAY_TYPE != DISPLAY_TYPE_SSD1306
  if (oled_layout::rotationIsPortrait(rotation)) rotation = 0;
#endif
  return rotation;
}

// Render task only: turn the canvas to the saved rotation. Switching between
// landscape and portrait changes every row and column count, so the text
// fields' scroll state restarts.
static void oledApplySavedRotationNow() {
  const bool wasPortrait = oledPortrait();
  const int before = displayRotation();
  displaySetRotation(oledSavedRotation());
  if (displayRotation() != before) sNavHeldAcrossTurn = true;
  if (wasPortrait != oledPortrait()) oledTextFieldReset();
}

// Manual dirty flag for non-sensor changes (menu state, settings, etc.)
void oledMarkDirty() {
  sOledDirtySeq.fetch_add(1, std::memory_order_release);
}

void oledMarkDirtyUntil(unsigned long untilMs) {
  const uint32_t nowMs = (uint32_t)millis();
  const uint32_t requestedMs = (uint32_t)untilMs;
  if (!deadlinePending(requestedMs, nowMs)) return;  // 0 or already reached: nothing to keep alive
  // Take the mark when none is running or when it ends later than the one
  // that is. "Later" is the signed 32-bit distance, right across the wrap.
  uint32_t currentMs = sOledDirtyUntilMs.load();
  while ((!deadlinePending(currentMs, nowMs) || (int32_t)(requestedMs - currentMs) > 0) &&
         !sOledDirtyUntilMs.compare_exchange_weak(currentMs, requestedMs)) {
  }
}

bool oledIsDirty() {
  oledFeedbackSetPaused(oledConfirmIsActive());
  oledTextFieldSetPaused(oledConfirmIsActive());  // a confirmation freezes scrolling labels
  (void)oledToastActive(); // Expiry must invalidate even an otherwise static frame.

  if (sOledDirtySeq.load(std::memory_order_acquire) !=
      sOledConsumedDirtySeq) return true;
  if (oledCliViewerNeedsFrame()) return true;  // new console output, or a retry after a busy ring
  if (oledTextFieldNeedsFrame()) return true;  // a selected label's scroll is due to move
  uint32_t inputSeq = sOledLastRenderedGamepadSeq;
  if (inputActivitySequence(inputSeq, 5) && inputSeq != sOledLastRenderedGamepadSeq) return true;
  if (gSensorStatusSeq != sOledLastRenderedSensorSeq) return true;
  // Timed dirty (popup auto-dismiss, etc.). A deadline that has passed is set
  // back to 0, unless a newer mark replaced it meanwhile, so it cannot read as
  // ahead again when millis() has run on by another 24.9 days.
  uint32_t untilMs = sOledDirtyUntilMs.load();
  if (untilMs != 0) {
    if (deadlinePending(untilMs, (uint32_t)millis())) return true;
    sOledDirtyUntilMs.compare_exchange_strong(untilMs, 0);
  }
  // The header's battery, USB, unread count or busy mark changed since the bar
  // was drawn: repaint even a still screen. Producers never mark dirty for it.
  if (oledHeaderVisible() && oledHeaderSignatureNow() != sHeaderDrawnSig) return true;
  if (sKeyboardLineShown && oledKeyboardIsActive() &&
      oledKeyboardLineSignatureNow() != sKeyboardLineDrawnSig) return true;
  return false;
}

// Called once per frame, at the moment updateOledDisplay() commits to rendering.
// Anything that changes after this point stays pending for the next frame.
static void oledSnapshotFrameSeqs() {
  sOledFrameDirtySeq   = sOledDirtySeq.load(std::memory_order_acquire);
  sOledFrameGamepadSeq = sOledLastRenderedGamepadSeq;
  inputActivitySequence(sOledFrameGamepadSeq, 5);
  sOledFrameSensorSeq  = gSensorStatusSeq;
}

void oledClearDirty() {
  sOledConsumedDirtySeq       = sOledFrameDirtySeq;
  sOledLastRenderedGamepadSeq = sOledFrameGamepadSeq;
  sOledLastRenderedSensorSeq  = sOledFrameSensorSeq;
}

// ============================================================================
// OLED Display Functions
// ============================================================================

// OLED display object and state (owned by this module)
// Note: oledDisplay is now an alias for gDisplay (defined in Display_HAL.h)
// The actual display object is managed by Display_HAL.cpp
bool oledConnected = false;
bool gOledRunning = false;

// Forward declarations for two-phase rendering functions
void prepareFileBrowserData();
void prepareNetworkData();
void prepareMemoryData();
void preparePerfData();
void prepareI2cDiagData();
void prepareWebStatsData();
void prepareSystemStatusData();
void prepareMeshStatusData();
void prepareConnectedSensorsData();
void prepareAutomationData();
// OLED state variables (defined here, used by .ino and this file)
// Initial mode will be set based on displayRequireAuth (System_Settings) during initialization
OledMode currentOledMode = OLED_SYSTEM_STATUS;
static OledMode sLastRenderedMode = OLED_OFF;  // Track mode changes to force immediate refresh

// Single authoritative mode transition entry point.
// Auth gating, back-nav stack push, and standardised "[OLED_MODE]" logging.
// pushStack=false for boot/system/replace-in-place transitions that must not pollute history.
// Runs on the OLED owner task. Any other task (cmd_exec for CLI, web, MQTT, BLE
// and automation commands) posts the request; the owner applies it, gates and
// onEnter hook included, at the start of its next frame.
void requestOledMode(OledMode newMode, const char* reason, bool pushStack, bool isBackNav) {
  if (!oledIsOwnerTask()) {
    oledPostModeRequest(newMode, reason, pushStack, isBackNav, nullptr);
    return;
  }

  // Remember where we came from so the centralized onEnter hook below fires only
  // on a real mode change (and the auth-gate rewrite of newMode is accounted for).
  OledMode prevMode = currentOledMode;

  // Auth gate: redirect to LOGIN if display auth is required and not yet satisfied.
  // Boot sequence bypasses this (oledBootModeActive guards the check).
  if (shouldBlockForDisplayAuth()) {
    if (newMode != OLED_LOGIN) {
      DEBUG_DISPLAYF("[OLED_MODE] AUTH_GATE %s -> LOGIN (wanted:%s) | %s\n", getOledModeName(currentOledMode), getOledModeName(newMode),
                    reason ? reason : "");
      newMode = OLED_LOGIN;
      pushStack = false;  // auth redirects don't pollute back-nav
    }
  }

  // Guest gate: view-only allowlist. Mutate modes rewrite to the launcher.
  if (oledIsGuestSession() && !oledModeAllowedForGuest(newMode)) {
    DEBUG_DISPLAYF("[OLED_MODE] GUEST_GATE %s -> MENU (wanted:%s) | %s\n",
                   getOledModeName(currentOledMode), getOledModeName(newMode),
                   reason ? reason : "");
    if (newMode != OLED_MENU) {
      oledToastShow("View-only", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
    }
    newMode = OLED_MENU;
    pushStack = false;
  }

  // Standardised transition log — always emitted so serial trace shows all
  // mode changes. (A duplicate DEBUG_DISPLAYF call used to live here from
  // the era when the author wasn't sure which flag was right; collapsed to
  // one line after migrating all OLED-internal logs to DEBUG_DISPLAYF.)
  DEBUG_DISPLAYF("[OLED_MODE] %s -> %s | %s\n", getOledModeName(currentOledMode), getOledModeName(newMode),
                reason ? reason : "");

  // Push current mode to back-nav stack before switching (if requested and mode actually changes).
  if (pushStack && newMode != currentOledMode) {
    pushOledMode(currentOledMode);
  }

  // Per-mode entry side-effects (state resets, hardware inits) are no longer
  // hand-coded here, in cmd_oledmode, and in the menu-select path. Each mode now
  // owns its own reset via OledModeEntry::onEnterFunc, invoked centrally just
  // below — see the onEnter dispatch after `currentOledMode = newMode`.

  currentOledMode = newMode;

  // Centralized entry hook — the single owner of "what happens when this mode
  // becomes current". Fires only on a real change; the mode decides (via the
  // isForward flag) whether to reset its view or preserve it on back-nav.
  if (newMode != prevMode) {
    const OledModeEntry* entered = findOledMode(newMode);
    if (entered && entered->onEnterFunc) {
      entered->onEnterFunc(!isBackNav);
    }
    // The render loop's own modeChanged check (currentOledMode vs
    // sLastRenderedMode) covers the common case, but it can't see an A→B→A
    // round trip that completes inside one update interval — B's onEnter ran
    // and reset A's view state, yet modeChanged reads false. Mark dirty so the
    // repaint doesn't wait on unrelated input.
    oledMarkDirty();
  }
}

// Mode navigation stack for back button (minimal fixed-size stack)
#define OLED_MODE_STACK_SIZE 8
static OledMode sModeStack[OLED_MODE_STACK_SIZE];
static int sModeStackDepth = 0;
String customOledText = "";
unsigned long oledLastUpdate = 0;
unsigned long animationFrame = 0;
unsigned long animationLastUpdate = 0;
int animationFps = 10;
// Define current animation state (extern in header)
OledAnimationType currentAnimation = ANIM_BOOT_PROGRESS;

// ============================================================================
// OLED Mode Registration System
// ============================================================================

// Static storage for registered OLED modes
EXT_RAM_BSS_ATTR static const OledModeEntry* oledModeRegistry[MAX_OLED_MODES];
static size_t sOledModeRegistrySize = 0;

// Module tracking for debug
#define MAX_OLED_MODULES 32  // module-NAME tracking for the boot summary only (not a mode cap);
                             // was 16, which truncated the list and hid GC'd modules during debugging
struct OledModuleInfo {
  const char* name;
  size_t count;
};
EXT_RAM_BSS_ATTR static OledModuleInfo registeredOledModules[MAX_OLED_MODULES];
static size_t sRegisteredOledModuleCount = 0;

OledModeRegistrar::OledModeRegistrar(const OledModeEntry* modes, size_t count, const char* moduleName) {
  registerOledModes(modes, count);
  
  if (sRegisteredOledModuleCount < MAX_OLED_MODULES) {
    registeredOledModules[sRegisteredOledModuleCount].name = moduleName;
    registeredOledModules[sRegisteredOledModuleCount].count = count;
    sRegisteredOledModuleCount++;
  }
}

void registerOledMode(const OledModeEntry* mode) {
  DEBUG_SYSTEMF("[OLED] registerOLEDMode called: mode=%p", mode);
  if (!mode) {
    DEBUG_SYSTEMF("[OLED] registerOLEDMode: mode is NULL, returning");
    return;
  }
  
  DEBUG_SYSTEMF("[OLED] registerOLEDMode: registering mode=%d (%s), current size=%zu, max=%d", 
                mode->mode, mode->name ? mode->name : "unnamed", sOledModeRegistrySize, MAX_OLED_MODES);
  
  if (sOledModeRegistrySize >= MAX_OLED_MODES) {
    DEBUG_SYSTEMF("[OLED] registerOLEDMode: registry full, returning");
    return;
  }
  
  // Check for duplicate mode enum values
  for (size_t i = 0; i < sOledModeRegistrySize; i++) {
    if (oledModeRegistry[i]->mode == mode->mode) {
      DEBUG_SYSTEMF("[OLED] registerOLEDMode: duplicate mode %d, returning", mode->mode);
      return;
    }
  }
  
  oledModeRegistry[sOledModeRegistrySize] = mode;
  sOledModeRegistrySize++;
  DEBUG_SYSTEMF("[OLED] registerOLEDMode: successfully registered mode %d, new size=%zu", 
                mode->mode, sOledModeRegistrySize);
}

void registerOledModes(const OledModeEntry* modes, size_t count) {
  for (size_t i = 0; i < count; i++) {
    registerOledMode(&modes[i]);
  }
}

const OledModeEntry* findOledMode(OledMode mode) {
  for (size_t i = 0; i < sOledModeRegistrySize; i++) {
    if (oledModeRegistry[i]->mode == mode) {
      return oledModeRegistry[i];
    }
  }
  return nullptr;
}

size_t getRegisteredOledModeCount() {
  return sOledModeRegistrySize;
}

// Get mode entry by index (for menu building)
const OledModeEntry* getOledModeByIndex(size_t index) {
  if (index < sOledModeRegistrySize) {
    return oledModeRegistry[index];
  }
  return nullptr;
}

static bool quickSettingsAvailability(String* outReason) {
  return true;
}

// Built-in quick settings mode registration (must be in oled_display.cpp to ensure linking)
static const OledModeEntry kBuiltInQuickSettingsMode = {
  OLED_QUICK_SETTINGS,
  "Quick Settings",
  "settings",
  displayQuickSettings,
  quickSettingsAvailability,
  quickSettingsInputHandler,
  false,  // Don't show in main menu (accessed via SELECT button)
  -1,
  "A:Toggle B:Back"
};

// Print summary of all registered OLED modes (call from setup() after static init)
void printRegisteredOledModes() {
  // Force linker to include mode files (static registrars run during global init,
  // but we need external references to prevent linker from dropping these files)
  oledAuthModeInit();
  oledLoggingModeInit();
  oledSetPatternModeInit();
  oledChangePasswordModeInit();
  oledPowerModeInit();
#if ENABLE_NEOPIXEL
  oledLedModeInit();   // keep OLED_Mode_LED.cpp from being GC'd
#endif
  oledCliInputModeInit();
  oledMenuModeInit();   // keep OLED_Mode_Menu.cpp (Menu/Logo/Sensor-menu) from being GC'd
#if ENABLE_BLUETOOTH
  oledBluetoothModeInit();   // keep OLED_Mode_Bluetooth.cpp from being GC'd
#endif
#if ENABLE_R1_HEALTH
  oledR1HealthModeInit();    // keep OLED_Mode_R1_Health.cpp from being GC'd
#endif
#if ENABLE_ESP_SR
  oledSpeechModeInit();      // keep OLED_Mode_Speech.cpp from being GC'd
#endif
#if ENABLE_ESPNOW && ENABLE_BONDED_MODE
  oledRemoteSettingsModeInit();   // keep OLED_Mode_RemoteSettings.cpp from being GC'd
#endif
#if ENABLE_LLM_BACKEND
  oledLlmModeInit();
  oledUserManagerModeInit();   // keep OLED_Mode_UserManager.cpp from being GC'd
#endif
  
  // Register built-in quick settings mode first
  static bool builtInRegistered = false;
  if (!builtInRegistered) {
    registerOledMode(&kBuiltInQuickSettingsMode);
    builtInRegistered = true;
  }
  
  DEBUG_DISPLAYF("[OLED_MODE] %d modes registered from %d modules:\n", sOledModeRegistrySize, sRegisteredOledModuleCount);
  for (size_t i = 0; i < sRegisteredOledModuleCount; i++) {
    DEBUG_DISPLAYF("  - %s (%d modes)\n", registeredOledModules[i].name, 
                  registeredOledModules[i].count);
  }
}

// The unavailable page: the mode it stands for and why that mode cannot be
// entered decide the hints and the X action; title and reason are display text.
OledMode unavailableOledTarget = OLED_UNAVAILABLE;
MenuAvailability unavailableOledAvailability = MenuAvailability::FEATURE_DISABLED;
String unavailableOledTitle = "Unavailable";
String unavailableOledReason = "";
unsigned long unavailableOledStartTime = 0;  // Non-static for extern access from OLED_Mode_System.cpp

// Flag to track if user manually changed mode during boot (prevents boot sequence from overriding)
static bool sUserOverrodeBootMode = false;

static void debugOledModeChange(const char* src, OledMode from, OledMode to, const String& extra) {
  if (from == to) return;
  if (extra.length() > 0) {
    DEBUG_DISPLAYF("[OLED_MODE] %s: %d -> %d | %s\n", src, (int)from, (int)to, extra.c_str());
  } else {
    DEBUG_DISPLAYF("[OLED_MODE] %s: %d -> %d\n", src, (int)from, (int)to);
  }
}

void enterUnavailablePage(OledMode target, MenuAvailability availability,
                          const String& title, const String& reason) {
  unavailableOledTarget = target;
  unavailableOledAvailability = availability;
  unavailableOledTitle = title.length() > 0 ? title : String("Unavailable");
  unavailableOledReason = reason;
  // UNINITIALIZED: the hardware is there and X starts it, so the page stays up
  // until the user acts. Every other class returns after the timeout.
  unavailableOledStartTime =
      availability == MenuAvailability::UNINITIALIZED ? 0 : millis();
  requestOledMode(OLED_UNAVAILABLE, "unavail.enter", false);
}

// Sensor state (managed by I2C system)
// (Sensor enabled/connected flags are provided by the per-sensor i2csensor_*.h
// headers included above; no extern re-declarations needed here.)

// Debug flags from debug_system.h (gDebugFlags, DEBUG_SENSORS_FRAME, etc.)

// Constants (MESH_PEER_MAX now defined in espnow_system.h)

// ============================================================================
// OLED Initialization and Control
// ============================================================================

bool initOledDisplay() {
  const bool wasReady = displayIsReady();

  DEBUG_DISPLAYF("Starting display initialization (%s)...", DISPLAY_NAME);

  // Use Display HAL initialization
  bool success = displayInit();
  
  if (success) {
    bool redrawControls = !wasReady;
#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
    redrawControls = displaySetLandscape(gSettings.oledLandscape) || redrawControls;
#endif
    if (redrawControls) oledTouchDrawControls();
    oledConnected = true;
    gOledRunning = true;
    gOledConsole.init();
    if (wasReady) {
      broadcastOutput("OLED display already initialized");
      return true;
    }

    broadcastOutput("Display initialized successfully");
    INFO_SYSTEMF("Display initialized: %s (%dx%d)", DISPLAY_NAME, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    
    // Show initial splash screen
    gDisplay->clearDisplay();
    oledApplySavedRotationNow();
    displaySetBrightness(gSettings.oledBrightness);
    gDisplay->setTextSize(1);
    gDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    gDisplay->setCursor(0, 0);
    gDisplay->print("HardwareOne v");
    gDisplay->println(esp_app_get_description()->version);
    gDisplay->print("Display: ");
    gDisplay->println(DISPLAY_NAME);
    displayUpdate();
    
    // Initialize input abstraction layer
    inputAbstractionInit();
    
    // Initialize modular OLED interfaces only if their systems are already running
#if ENABLE_ESPNOW
    if (gEspNow && gEspNow->initialized) {
      oledEspNowInit();
    }
#endif
  } else {
    oledConnected = false;
    gOledRunning = false;
    ERROR_SYSTEMF("Display initialization failed");
  }

  return success;
}

void stopOledDisplay() {
  // A full transport teardown is an authentication boundary. Sleeping or
  // power-save blanking intentionally preserves the login; close/disable does
  // not. Close authority even when the panel was already absent so a ghost
  // display session can never be inherited by a later hot start. Always
  // publish the boundary, including epoch zero: the owner may still have a
  // stale UI mirror/callback cache that must be wiped before any later start.
  localDisplayTransportSessionCleared();
  oledConnected = false;
  gOledRunning = false;
  displayStop();

  DEBUG_DISPLAYF("Display stopped");
}

// ============================================================================
// Display Mode Functions
// ============================================================================

// displaySensorData() moved to OLED_Mode_Sensors.cpp
// displayThermalVisual() moved to i2csensor_mlx90640.cpp (modular OLED mode)

// displayGpsData() moved to i2csensor_pa1010d.cpp (modular OLED mode)

// displayFmRadio() moved to fm_radio.cpp (modular OLED mode)

// Power functions moved to OLED_Mode_Power.cpp
#include "OLED_Utils.h"  // For executeOLEDCommand

// Network and system display functions moved to OLED_Mode_Network.cpp and OLED_Mode_System.cpp
// (Network state is now fully encapsulated in OLED_Mode_Network.cpp via OledScrollState
//  + pushed sub-modes; no externs needed.)

// 3D Cube rotation helper functions
void rotateCubePoint(float& x, float& y, float& z, float angleX, float angleY, float angleZ) {
  // Rotate around X axis
  float cosX = cos(angleX);
  float sinX = sin(angleX);
  float y1 = y * cosX - z * sinX;
  float z1 = y * sinX + z * cosX;
  y = y1;
  z = z1;

  // Rotate around Y axis
  float cosY = cos(angleY);
  float sinY = sin(angleY);
  float x1 = x * cosY + z * sinY;
  z1 = -x * sinY + z * cosY;
  x = x1;
  z = z1;

  // Rotate around Z axis
  float cosZ = cos(angleZ);
  float sinZ = sin(angleZ);
  x1 = x * cosZ - y * sinZ;
  y1 = x * sinZ + y * cosZ;
  x = x1;
  y = y1;
}

void projectCubePoint(float x, float y, float z, int& screenX, int& screenY, int centerX, int centerY) {
  // Simple perspective projection
  float perspective = 200.0 / (200.0 + z);
  screenX = centerX + (int)(x * perspective);
  screenY = centerY + (int)(y * perspective);
}

// displayLogo() moved to OLED_Mode_Menu.cpp

// displayImuActions() moved to HAL_Motion.cpp (modular OLED mode)

// displayTofData() moved to i2csensor_vl53l4cx.cpp (modular OLED mode)

// displayApdsData() moved to i2csensor_apds9960.cpp (modular OLED mode)

// Forward declaration for gamepad input processing
bool processOledInput();
void tryAutoStartInputForMenu();

// Frame-commit fence, part 1. Pixels rendered for display session N must never
// be pushed after a replacement has published N+1. Checked under the display
// lifecycle writer, which is released before this returns: the panel push is
// slow bus I/O, and every login, logout and revocation of this display waits
// for that writer.
static bool oledFrameCommitAllowed(TransportSessionEpoch& epochOut) {
  String commitUser;
  bool commitAuthed = false;
  const TransportSessionEpoch commitEpoch =
      localDisplayTransportSessionBeginUiSync(commitUser, commitAuthed);
  const bool commitAllowed =
      !oledSessionBoundaryPending() &&
      commitEpoch == sOledUiSessionEpoch &&
      commitAuthed == sOledUiSessionAuthed &&
      (!commitAuthed || commitUser == gLocalDisplayUser);
  secureClearString(commitUser);
  localDisplayTransportSessionEndUiSync();
  epochOut = commitEpoch;
  return commitAllowed;
}

// Part 2: validate, push outside the writer, re-check. A replacement that
// lands during the push bumps the boundary generation and closes the epoch;
// the frame just pushed is then redrawn at once by the next pass, whose
// boundary step wipes the old identity's UI. The re-check opens nothing
// (BeginUiSync or a snapshot would open a bypass session when the display is
// logged out with display auth off); epoch zero is the logged-out login
// screen, which only a boundary replaces.
// ---- Screen dump (oleddump) ----------------------------------------------------
// The display task copies the frame it has just committed when a dump was
// asked for, as logical pixels (getPixel undoes the rotation, so a flipped or
// portrait panel reads upright, 64 wide in portrait); the command formats that
// copy as text. The copy is made at the first dump and kept. Every rotation
// has the panel's pixel count.
static constexpr size_t kOledDumpBytes = (size_t)DISPLAY_WIDTH * DISPLAY_HEIGHT / 8;
static std::atomic<uint32_t> sOledDumpWanted{0};
static std::atomic<uint32_t> sOledDumpTaken{0};
static uint8_t* sOledDumpBits = nullptr;  // row-major, one bit per pixel
static int16_t sOledDumpW = 0, sOledDumpH = 0;

static void oledDumpCapture() {
  const uint32_t wanted = sOledDumpWanted.load(std::memory_order_acquire);
  if (wanted == sOledDumpTaken.load(std::memory_order_relaxed)) return;
  if (!sOledDumpBits || !oledDisplay) return;
  int w = oledDisplay->width(), h = oledDisplay->height();
  if (w <= 0 || h <= 0) return;
  if ((size_t)w * (size_t)h > kOledDumpBytes * 8) h = (int)(kOledDumpBytes * 8 / (size_t)w);
  memset(sOledDumpBits, 0, kOledDumpBytes);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      if (oledDisplay->getPixel(x, y)) {
        const size_t bit = (size_t)y * (size_t)w + (size_t)x;
        sOledDumpBits[bit >> 3] |= (uint8_t)(1u << (bit & 7));
      }
    }
  }
  sOledDumpW = (int16_t)w;
  sOledDumpH = (int16_t)h;
  sOledDumpTaken.store(wanted, std::memory_order_release);
}

static void oledCommitFrame() {
  TransportSessionEpoch commitEpoch = kNoTransportSessionEpoch;
  if (!oledFrameCommitAllowed(commitEpoch)) {
    oledMarkDirty();
    return;
  }
  displayUpdate();
  oledDumpCapture();  // a no-op unless oleddump asked for this frame
  if (oledSessionBoundaryPending() ||
      (commitEpoch != kNoTransportSessionEpoch &&
       !transportSessionEpochIsLive(SOURCE_LOCAL_DISPLAY, commitEpoch))) {
    oledMarkDirty();
  }
}

void updateOledDisplay() {
  // The framebuffer, navigation tree, keyboards and legacy display-session
  // mirror are single-owner state. Command handlers may request a redraw from
  // cmd_exec, but they must never run the render/input pump themselves.
  if (!oledIsOwnerTask()) {
    oledMarkDirty();
    return;
  }

  // Must be the first OLED state operation in the frame. Remote auth changes
  // only bump an atomic generation; the main loop performs every teardown and
  // navigation mutation here, before input or rendering can touch old state.
  oledApplyPendingSessionBoundary();
  // Then the display commands other tasks posted (mode, text, animation,
  // blanking), in post order, against the session that is now current.
  oledApplyPendingOwnerRequests();
  prepareTranscriptionData();

  if (!gOledRunning || !oledConnected || !displayIsReady() || oledDisplay == nullptr) {
    return;
  }

#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
  static bool layoutControlsPending = false;
  if (displaySetLandscape(gSettings.oledLandscape)) {
    inputTouchDiscard();
    layoutControlsPending = true;
  }
  if (layoutControlsPending) {
    oledMarkDirty();
    if (!oledTouchDrawControls()) return; // Retry a failed surface submission.
    layoutControlsPending = false;
  }
#endif

  // Skip normal rendering during First-Time Setup - FTS screens render directly
  if (gFirstTimeSetupState == SETUP_IN_PROGRESS) {
    return;
  }

  // AUTHENTICATION ENFORCEMENT: Force login screen if auth is required and user is not authenticated
  if (shouldBlockForDisplayAuth()) {
    // User must be on login screen - force mode change if they somehow got to another mode
    if (currentOledMode != OLED_LOGIN) {
      requestOledMode(OLED_LOGIN, "auth.guard.update", false);
    }
  }

  // Process gamepad input for menu navigation (runs every frame, handles its own debouncing)
  bool inputProcessed = processOledInput();
  if (inputProcessed) {
    oledMarkDirty();
  }

  // Native OLED login/logout happens inside the input pump. Apply that
  // transition only after the handler unwinds, so its String buffers are not
  // erased out from under an active stack frame, and before any content from
  // the old UI incarnation is rendered.
  oledApplyPendingSessionBoundary();
  prepareTranscriptionData();

  unsigned long now = millis();
  
  // Force immediate refresh on mode change (don't wait for timer)
  bool modeChanged = (currentOledMode != sLastRenderedMode);

  // Modes that have internal animations and need continuous rendering
  bool isAnimatedMode = (currentOledMode == OLED_ANIMATION || 
                         currentOledMode == OLED_LOGO || 
                         currentOledMode == OLED_BOOT_SENSORS);
  
  if (isAnimatedMode) {
    // Animated modes use animationFps (default 10 FPS, configurable via 'animation fps' command)
    unsigned long animInterval = 1000 / animationFps;
    if (now - animationLastUpdate >= animInterval) {
      animationLastUpdate = now;
      if (currentOledMode == OLED_ANIMATION) animationFrame++;
    } else if (!modeChanged && !(ENABLE_GT911_TOUCH && inputProcessed)) {
      return;
    }
  } else {
    // Timer-based throttle: check at most every updateInterval ms
    unsigned long updateInterval = (gSettings.oledUpdateInterval > 0) ? (unsigned long)gSettings.oledUpdateInterval : 125;
    if (now - oledLastUpdate < updateInterval && !(ENABLE_GT911_TOUCH && inputProcessed)) {
      return;  // Not time to check yet
    }
    
    // Skip render if nothing changed (uses seq + sensorStatusSeq)
    if (!modeChanged && !oledIsDirty()) {
      oledLastUpdate = now;  // Reset timer even if we skip
      return;  // Nothing changed, skip expensive render
    }
  }
  oledLastUpdate = now;
  sLastRenderedMode = currentOledMode;

  // Committed to painting a frame — capture what this frame is about to show.
  // oledClearDirty() at the tail consumes these values, so a mark that lands
  // while we're drawing/pushing survives into the next frame instead of being
  // swallowed. Taken before the degraded-I2C bail below on purpose: that path
  // returns without calling oledClearDirty(), so nothing gets consumed.
  oledSnapshotFrameSeqs();

  // Skip if OLED is degraded (will auto-retry after recovery timeout)
#if DISPLAY_TYPE == DISPLAY_TYPE_SSD1306
  if (i2cDeviceIsDegraded(OLED_I2C_ADDRESS, displayI2cBus())) {
    static unsigned long lastDegradedLog = 0;
    unsigned long nowLog = millis();
    if ((isDebugFlagSet(DEBUG_MEMORY) || isDebugFlagSet(DEBUG_SYSTEM)) && (nowLog - lastDegradedLog > 2000)) {
      lastDegradedLog = nowLog;
      DEBUG_DISPLAYF("[OLED] Skipping render - I2C device marked DEGRADED");
    }
    return;
  }

#endif

  // Apply a pending rotation (oledrotation) here, at a frame boundary, rather than
  // in the task that asked for it — swapping the GFX coordinate transform out
  // from under a render already in progress would tear the frame. No clear is
  // needed first: the full-screen fill below repaints every pixel, so nothing
  // survives in the old orientation.
  if (sOledRotationPending) {
    sOledRotationPending = false;
    oledApplySavedRotationNow();
  }

  // Pre-gather data OUTSIDE I2C transaction to avoid blocking gamepad
  switch (currentOledMode) {
    case OLED_FILE_BROWSER:
      prepareFileBrowserData();
      break;
    case OLED_NETWORK_INFO:
    case OLED_NETWORK_STATUS:
      // Both main menu and Status sub-mode read sNetworkRenderData (RSSI/SSID/IP).
      prepareNetworkData();
      break;
    case OLED_MEMORY_STATS:
      prepareMemoryData();
      break;
    case OLED_PERF_STATS:
      preparePerfData();  // reads the shared task-CPU sampler, 2 Hz behind an everyMs gate
      break;
    case OLED_I2C_DIAG:
#if ENABLE_I2C_SYSTEM
      prepareI2cDiagData();  // advances the scan phase; runs the bus sweep here
#endif
      break;
    case OLED_WEB_STATS:
    case OLED_WEB_STATUS:
      // Both the Web menu and its Status screen read sWebStatsRenderData.
      prepareWebStatsData();
      break;
    case OLED_SYSTEM_STATUS:
      prepareSystemStatusData();
      break;
    case OLED_MESH_STATUS:
      prepareMeshStatusData();
      break;
    case OLED_SENSOR_LIST:
    case OLED_BOOT_SENSORS:
      prepareConnectedSensorsData();  // Update scroll animation every frame
      break;
#if ENABLE_AUTOMATION
    case OLED_AUTOMATIONS:
      prepareAutomationData();
      break;
#endif
    default:
      break;
  }

    // All framebuffer drawing below is CPU-side RAM operations (no I2C needed).
    // The I2C bus is only acquired by displayUpdate() at the end to push the framebuffer.
    // This prevents the OLED from monopolizing the I2C bus during the entire render cycle.
    {
    // Clear display areas separately
    // Animations handle their own full-screen clear since they don't use header/footer
    if (currentOledMode == OLED_ANIMATION) {
      gDisplay->clearDisplay();
    } else {
      // Clear all areas: header (0-9), content (10-53), footer (54-63)
      gDisplay->fillRect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, DISPLAY_COLOR_BLACK);
    }
    gDisplay->setTextSize(1);
    gDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledTextFieldFrameBegin();  // scrolling labels claim their slots while this frame draws
    
    // Determine if header should be shown (drawn after content, like footer)
    const bool showHeader = oledHeaderVisible();
    
    // Set cursor to content area start
    gDisplay->setCursor(0, showHeader ? OLED_CONTENT_START_Y : 0);
    sKeyboardLineShown = false;  // set again if this frame draws the keyboard's top line

    // DEBUG: Track render for black flash investigation
    static unsigned long renderCount = 0;
    renderCount++;
    bool contentDrawn = true;  // Assume true, set false if mode doesn't draw
    
    // Log every 50th render or if mode changes to help track black flash
    static OledMode lastLoggedMode = OLED_OFF;
    if (currentOledMode != lastLoggedMode || (renderCount % 50) == 0) {
      DEBUG_DISPLAYF("[OLED_RENDER] mode=%d render#%lu\n", (int)currentOledMode, renderCount);
      lastLoggedMode = currentOledMode;
    }

    switch (currentOledMode) {
      // OLED_MENU handled by registered mode in OLED_Mode_Menu.cpp
      // OLED_SENSOR_MENU handled by registered mode in OLED_Mode_Menu.cpp
      // OLED_SYSTEM_STATUS handled by registered mode in OLED_Mode_System.cpp
      // OLED_SENSOR_DATA handled by registered mode in OLED_Mode_Sensors.cpp
      // OLED_SENSOR_LIST / OLED_BOOT_SENSORS handled by registered mode in OLED_Mode_Sensors.cpp
      // OLED_THERMAL_VISUAL handled by registered mode in i2csensor_mlx90640.cpp
      // OLED_NETWORK_INFO handled by registered mode in OLED_Mode_Network.cpp
      // OLED_MESH_STATUS handled by registered mode in OLED_Mode_Network.cpp
      // OLED_CUSTOM_TEXT handled by registered mode in OLED_Mode_System.cpp
      // OLED_UNAVAILABLE handled by registered mode in OLED_Mode_System.cpp

      // OLED_LOGO handled by registered mode in OLED_Mode_Menu.cpp
      // OLED_ANIMATION handled by registered mode in OLED_Mode_Animations.cpp
      // OLED_IMU_ACTIONS handled by registered mode in HAL_Motion.cpp
      // OLED_GPS_DATA handled by registered mode in i2csensor_pa1010d.cpp
      // OLED_FM_RADIO handled by registered mode in fm_radio.cpp
      // OLED_FILE_BROWSER handled by registered mode in OLED_Mode_FileBrowser.cpp

#if !ENABLE_AUTOMATION
      case OLED_AUTOMATIONS:
        enterUnavailablePage(OLED_AUTOMATIONS, MenuAvailability::NOT_BUILT, "Automations", "Not compiled");
        break;
#endif
      // When ENABLE_AUTOMATION is set, OLED_AUTOMATIONS is handled by registered mode in OLED_Mode_Automations.cpp

      // OLED_ESPNOW handled by registered mode in OLED_Mode_Network.cpp
      // OLED_TOF_DATA handled by registered mode in i2csensor_vl53l4cx.cpp
      // OLED_APDS_DATA handled by registered mode in i2csensor_apds9960_oled.h
      // OLED_POWER / OLED_POWER_CPU / OLED_POWER_SLEEP handled by registered mode in OLED_Mode_Power.cpp
      // OLED_MEMORY_STATS handled by registered mode in OLED_Mode_System.cpp
      // OLED_WEB_STATS handled by registered mode in OLED_Mode_Network.cpp
      // OLED_REMOTE handled by registered mode in OLED_Mode_Remote.cpp
      // OLED_NOTIFICATIONS handled by registered mode in OLED_Utils.cpp

      case OLED_OFF:
        contentDrawn = false;  // OLED_OFF intentionally draws nothing
        break;

      default:
        // Check registered modes for any mode not handled above
        {
          const OledModeEntry* registeredMode = findOledMode(currentOledMode);
          if (registeredMode && registeredMode->displayFunc) {
            registeredMode->displayFunc();
          } else {
            contentDrawn = false;
            // DEBUG: Log when mode not found - this would cause black screen!
            DEBUG_DISPLAYF("[OLED_RENDER_FAIL] Mode %d not found! render#%lu registeredMode=%p\n", (int)currentOledMode, renderCount, (void*)registeredMode);
          }
        }
        break;
    }

    // Failsafe: if no content was drawn, draw an error message so screen isn't black
    if (!contentDrawn) {
      DEBUG_DISPLAYF("[OLED_BLACK_FLASH] No content drawn! mode=%d render#%lu\n", (int)currentOledMode, renderCount);
      gDisplay->setCursor(0, 20);
      gDisplay->print("Mode ");
      gDisplay->print((int)currentOledMode);
      gDisplay->print(" no render");
    }

    oledConfirmRender();

    // Draw persistent header bar (after content, so it's always on top - same pattern as footer)
    if (showHeader) {
      oledHeaderBandCheck(gDisplay);  // DEBUG_DISPLAY: did the screen draw in y 0-9?
      oledRenderHeader(gDisplay);  // the busy hourglass is part of the bar
    }

    // Draw persistent footer with button hints (always last, in same frame)
    drawOledFooter();
    
    // Draw shared feedback only when the confirmation does not own the screen
    oledUiRender();
    oledTextFieldFrameEnd();  // labels this frame did not draw stop animating

    // Mark mode as clean after successful render
    oledClearDirty();

    // Commit the frame against the authoritative display session. CPU-side
    // drawing above is harmless scratch work; oledCommitFrame() decides
    // whether these pixels may reach the panel.
    oledCommitFrame();
    }
}

// OLED Settings Commands (migrated from .ino)
// ============================================================================

// The mode words oleddefaultmode stores. Returns the stored
// spelling for one whole word in any letter case, nullptr for anything else.
static const char* oledStartModeWord(const String& arg) {
  static const char* const kWords[] = {"logo", "status", "sensors", "thermal",
                                       "network", "mesh", "off"};
  for (const char* word : kWords) {
    if (strcasecmp(arg.c_str(), word) == 0) return word;
  }
  return nullptr;
}

const char* cmd_oled_defaultmode(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String _arg = argsInput; _arg.trim();
  if (_arg.length() == 0) return "Error: invalid arguments — Usage: oleddefaultmode <logo|status|sensors|thermal|network|mesh|off>";
  const char* word = oledStartModeWord(_arg);
  if (!word) return "Error: OLED default mode must be logo|status|sensors|thermal|network|mesh|off";
  setSetting(gSettings.oledDefaultMode, word);
  snprintf(getDebugBuffer(), 1024, "OLED default mode set to %s", gSettings.oledDefaultMode.c_str());
  return getDebugBuffer();
}

const char* cmd_oled_updateinterval(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String _arg = argsInput; _arg.trim();
  if (_arg.length() == 0) return "Error: invalid arguments — Usage: oledupdateinterval <10..1000>";
  int v = 0;
  if (!parseIntArg(_arg, v)) return kCommandReplyNotANumber;
  if (v < 10 || v > 1000) return "Error: OLED update interval must be 10..1000 ms";
  setSetting(gSettings.oledUpdateInterval, v);
  snprintf(getDebugBuffer(), 1024, "OLED update interval set to %dms (applies on next update)", v);
  return getDebugBuffer();
}

const char* cmd_oled_brightness(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String _arg = argsInput; _arg.trim();
  if (_arg.length() == 0) return "Error: invalid arguments — Usage: oledbrightness <0..255>";
  int v = 0;
  if (!parseIntArg(_arg, v)) return kCommandReplyNotANumber;
  if (v < 0 || v > 255) return "Error: OLED brightness must be 0..255";
  setSetting(gSettings.oledBrightness, (int)v);
  applyOledBrightness();   // same live-apply oledrotation does; the setting alone
                           // only reached the panel on the next reboot / wake
  snprintf(getDebugBuffer(), 1024, "OLED brightness set to %d", v);
  return getDebugBuffer();
}

// The display's rotation in degrees (oledRotation), applied live at the next
// frame and kept for the next boot. 0 and 180 are landscape; 90 and 270 turn
// the SSD1306 to portrait (a 64 x 128 layout). Navigation turns with it.
static const char* oledRotationName(int degrees) {
  switch (degrees) {
    case 90: return "portrait";
    case 180: return "landscape, flipped";
    case 270: return "portrait, flipped";
    default: return "landscape";
  }
}

const char* cmd_oled_rotation(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String arg = argsInput; arg.trim();
  if (arg.length() == 0) {
    const int shown = oled_layout::degreesFromRotation(oledSavedRotation());
    snprintf(getDebugBuffer(), 1024, "OLED rotation: %d degrees (%s)", shown, oledRotationName(shown));
    return getDebugBuffer();
  }
  int degrees = 0;
  if (!parseIntArg(arg, degrees)) return kCommandReplyNotANumber;
  const int rotation = oled_layout::rotationFromDegrees(degrees);
  if (rotation < 0) return "Error: OLED rotation must be 0, 90, 180 or 270";
#if DISPLAY_TYPE != DISPLAY_TYPE_SSD1306
  if (oled_layout::rotationIsPortrait(rotation)) return "Error: this display turns 0 or 180 only";
#endif
  setSetting(gSettings.oledRotation, degrees);
  applyOledRotation();
  snprintf(getDebugBuffer(), 1024, "OLED rotation set to %d degrees (%s)", degrees, oledRotationName(degrees));
  return getDebugBuffer();
}

const char* cmd_oled_thermalscale(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  String _arg = argsInput; _arg.trim();
  if (_arg.length() == 0) return "Error: invalid arguments — Usage: oledthermalscale <1.0..10.0>";
  float f = 0.0f;
  if (!parseFloatArg(_arg, f)) return kCommandReplyNotADecimal;
  if (f < 1.0f || f > 10.0f) return "Error: OLED thermal scale must be 1.0..10.0. Example: oledthermalscale 2.5";
  setSetting(gSettings.oledThermalScale, f);
  snprintf(getDebugBuffer(), 1024, "OLED thermal scale set to %.2f", f);
  return getDebugBuffer();
}

// ============================================================================
// OLED Display Command Handlers  
// ============================================================================

const char* cmd_oledstart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (oledConnected) {
    broadcastOutput("OLED display already running");
    return "Error: The OLED display is already running. Stop it first with 'closeoled' to restart it.";
  }

  if (initOledDisplay()) {
    return "OK";
  } else {
    return "Error: Failed to initialize OLED display. Check wiring.";
  }
}

const char* cmd_oledstop(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  const bool wasConnected = oledConnected;
  stopOledDisplay();  // also clears a display session left without a display
  broadcastOutput(wasConnected ? "OLED display stopped"
                               : "OLED display not running; session cleared");
  return wasConnected ? "OK" : "Error: The OLED display is not running. Start it with 'openoled'.";
}

// =============================================================================
// Display requests from other tasks
// =============================================================================
// Mode transitions, the custom text, the animation choice and panel blanking
// belong to the OLED owner task (the main loop). Command handlers on cmd_exec
// post a request; the owner applies the queue in post order at the start of
// its next frame, right after the session boundary. A request posted before a
// session boundary that has since been applied hands over its data (prepare
// step, text, animation) but not its navigation or blanking: the boundary
// already replaced the screen it targeted. On the owner task a request runs at
// once.
struct OledOwnerRequest {
  enum Kind : uint8_t { Mode, CliMode, Text, Animation, Clear };
  Kind kind;
  OledMode mode;
  const char* reason;   // string literal, for the transition log
  bool pushStack;
  bool isBackNav;
  void (*prepare)();    // owner-side state reset, run before the transition
  char* text;           // Text: the new customOledText (ps_alloc copy owned by the request)
  int animation;        // Animation: the OledAnimationType to show
  uint32_t boundary;    // sOledSessionBoundaryRequested when posted
};

#define OLED_OWNER_REQUEST_CAPACITY 8
EXT_RAM_BSS_ATTR static OledOwnerRequest sOledOwnerRequests[OLED_OWNER_REQUEST_CAPACITY];
static uint8_t sOledOwnerRequestHead = 0;
static uint8_t sOledOwnerRequestCount = 0;
// Guards only the POD copies in and out of the queue; nothing allocates or
// frees inside it.
static portMUX_TYPE sOledOwnerRequestMux = portMUX_INITIALIZER_UNLOCKED;

static void oledRunOwnerRequest(OledOwnerRequest& request, bool superseded) {
  if (request.prepare) request.prepare();
  if (request.kind == OledOwnerRequest::Text) {
    customOledText = request.text ? request.text : "";
    ps_free(request.text);
    request.text = nullptr;
  } else if (request.kind == OledOwnerRequest::Animation) {
    currentAnimation = (OledAnimationType)request.animation;
  }
  if (superseded) return;

  if (request.kind == OledOwnerRequest::Clear) {
    OLED_TRANSACTION(
      oledDisplay->clearDisplay();
      oledDisplay->display();
    );
    return;
  }

  // oledmode asks the launcher's question (getMenuAvailability): a mode that
  // cannot be entered shows the unavailable page with its class and reason,
  // which returns to the current screen. The display-auth redirect to the
  // login page comes first.
  if (request.kind == OledOwnerRequest::CliMode && !shouldBlockForDisplayAuth()) {
    String refusal;
    const MenuAvailability avail = getMenuAvailability(request.mode, &refusal);
    if (avail != MenuAvailability::AVAILABLE) {
      const OledModeEntry* entry = findOledMode(request.mode);
      pushOledMode(currentOledMode);
      enterUnavailablePage(request.mode, avail,
                           entry && entry->name ? entry->name : getOledModeName(request.mode),
                           refusal);
      return;
    }
  }

  requestOledMode(request.mode, request.reason, request.pushStack, request.isBackNav);
  switch (request.kind) {
    case OledOwnerRequest::Text:
      // customOledText isn't a registered setting, so nothing else announces the
      // change. Without this, `oledtext` while ALREADY on the custom-text page is a
      // no-op mode request → modeChanged false → the old message stays up.
      oledMarkDirty();
      break;
    case OledOwnerRequest::Animation:
      animationFrame = 0;
      break;
    case OledOwnerRequest::CliMode:
      // oledmode's per-mode side effects, keyed on the requested mode. Entry
      // resets (resetOledMenu, animation, file browser, ESP-NOW) run in each
      // mode's onEnterFunc; the gamepad auto-start stays here, outside
      // requestOledMode(), which the input pump also calls.
      if (request.mode == OLED_MENU) {
        tryAutoStartInputForMenu();
      } else if (request.mode == OLED_OFF) {
        OLED_TRANSACTION(
          oledDisplay->clearDisplay();
          oledDisplay->display();
        );
      }
      break;
    default:
      break;
  }
}

static void oledPostOwnerRequest(OledOwnerRequest& request) {
  if (oledIsOwnerTask()) {
    oledRunOwnerRequest(request, false);
    return;
  }
  request.boundary = sOledSessionBoundaryRequested.load(std::memory_order_acquire);
  bool dropped = false;
  char* droppedText = nullptr;
  portENTER_CRITICAL(&sOledOwnerRequestMux);
  if (sOledOwnerRequestCount == OLED_OWNER_REQUEST_CAPACITY) {
    // Full: the oldest request gives way to the newest display intent.
    dropped = true;
    droppedText = sOledOwnerRequests[sOledOwnerRequestHead].text;
    sOledOwnerRequestHead = (uint8_t)((sOledOwnerRequestHead + 1) % OLED_OWNER_REQUEST_CAPACITY);
    sOledOwnerRequestCount--;
  }
  sOledOwnerRequests[(sOledOwnerRequestHead + sOledOwnerRequestCount) %
                     OLED_OWNER_REQUEST_CAPACITY] = request;
  sOledOwnerRequestCount++;
  portEXIT_CRITICAL(&sOledOwnerRequestMux);
  request.text = nullptr;  // the queue owns the copy now
  ps_free(droppedText);
  if (dropped) DEBUG_DISPLAYF("[OLED_MODE] request queue full; dropped the oldest request");
}

static void oledPostModeRequest(OledMode newMode, const char* reason, bool pushStack,
                                bool isBackNav, void (*prepare)()) {
  OledOwnerRequest request = {};
  request.kind = OledOwnerRequest::Mode;
  request.mode = newMode;
  request.reason = reason;
  request.pushStack = pushStack;
  request.isBackNav = isBackNav;
  request.prepare = prepare;
  oledPostOwnerRequest(request);
}

// requestOledMode() with an owner-side preparation step (a mode's own state
// reset) that runs, on the owner task, right before the transition.
void requestOledModePrepared(OledMode newMode, const char* reason, bool pushStack,
                             void (*prepare)()) {
  oledPostModeRequest(newMode, reason, pushStack, false, prepare);
}

static void oledApplyPendingOwnerRequests() {
  if (!oledIsOwnerTask()) return;
  for (;;) {
    OledOwnerRequest request;
    int32_t age = 0;
    portENTER_CRITICAL(&sOledOwnerRequestMux);
    if (sOledOwnerRequestCount == 0) {
      portEXIT_CRITICAL(&sOledOwnerRequestMux);
      return;
    }
    OledOwnerRequest& head = sOledOwnerRequests[sOledOwnerRequestHead];
    age = (int32_t)(sOledSessionBoundaryApplied - head.boundary);
    if (age < 0) {
      // Posted after a session boundary this frame has not applied yet; it
      // runs on the frame that applies that boundary.
      portEXIT_CRITICAL(&sOledOwnerRequestMux);
      return;
    }
    request = head;
    head.text = nullptr;
    sOledOwnerRequestHead = (uint8_t)((sOledOwnerRequestHead + 1) % OLED_OWNER_REQUEST_CAPACITY);
    sOledOwnerRequestCount--;
    portEXIT_CRITICAL(&sOledOwnerRequestMux);
    oledRunOwnerRequest(request, age > 0);
  }
}

const char* cmd_oledmode(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!oledConnected) {
    return "Error: OLED display not running. Use 'openoled' first.";
  }

  String mode = argsInput;
  mode.trim();
  
  if (mode.length() == 0) {
    return "Usage: oledmode <menu|status|sensordata|sensorlist|thermal|camera|network|mesh|text|logo|anim|imuactions|gps|fmradio|mic|files|logging|automations|espnow|tof|apds|power|led|gamepad|bluetooth|r1health|remote|memory|perf|i2cdiag|users|transcription|web|webstatus|rtc|presence|notifs|map|login|settings|off>";
  }

  mode.toLowerCase();

  // Slug -> enum lookup (validates the slug in one place).
  OledMode target = modeFromSlug(mode);
  if ((int)target == -1) {
    return "Error: Invalid mode. Run 'oledmode' without a mode for the list.";
  }
  // A mode this build has nothing to draw for is refused here, where the
  // caller can still be told; the owner checks the rest when it applies.
  if (!oledModeInBuild(target)) {
    if (!ensureDebugBuffer()) return "Error: That display mode is not in this build.";
    snprintf(getDebugBuffer(), 1024, "Error: %s is not in this build.", getOledModeName(target));
    return getDebugBuffer();
  }

  // If boot sequence is still running, mark that user overrode it
  if (oledBootModeActive) {
    sUserOverrodeBootMode = true;
    DEBUG_DISPLAYF("[OLED_MODE] User overrode boot sequence - will not auto-transition");
  }

  // The owner task applies the transition (auth gating + debug log inside
  // requestOledMode) and the per-mode side effects (oledRunOwnerRequest). CLI
  // transitions do not push to the back-nav stack (explicit user destination).
  OledOwnerRequest request = {};
  request.kind = OledOwnerRequest::CliMode;
  request.mode = target;
  request.reason = "cli.oledmode";
  oledPostOwnerRequest(request);

  // Reports the requested mode; a display-auth or guest gate, or the mode's own
  // entry rule, may redirect it when the owner applies it.
  if (ensureDebugBuffer()) {
    snprintf(getDebugBuffer(), 1024, "OLED mode requested: %s", getOledModeName(target));
    broadcastOutput(getDebugBuffer());
  }
  updateOledDisplay();
  return "OK";
}

const char* cmd_oledtext(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!oledConnected) {
    return "Error: OLED display not running. Use 'openoled' first.";
  }

  String text = argsInput;
  text.trim();
  
  if (text.length() == 0) {
    return "Usage: oledtext \"Your text here\"";
  }

  if (text.startsWith("\"") && text.endsWith("\"")) {
    text = text.substring(1, text.length() - 1);
  }

  // customOledText is printed by the owner's render; the owner assigns it from
  // this copy when it applies the request.
  const size_t textLength = text.length();
  char* textCopy = (char*)ps_alloc(textLength + 1, AllocPolicy::PreferPsram, "oled.text");
  if (!textCopy) {
    return "Error: out of memory for the OLED text";
  }
  memcpy(textCopy, text.c_str(), textLength + 1);
  OledOwnerRequest request = {};
  request.kind = OledOwnerRequest::Text;
  request.mode = OLED_CUSTOM_TEXT;
  request.reason = "cli.customtext";
  request.text = textCopy;
  oledPostOwnerRequest(request);

  if (ensureDebugBuffer()) {
    snprintf(getDebugBuffer(), 1024, "Custom text set: %s", text.c_str());
    broadcastOutput(getDebugBuffer());
  }
  updateOledDisplay();
  return "OK";
}

const char* cmd_oledclear(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!oledConnected) {
    return "Error: OLED display not running. Use 'openoled' first.";
  }

  // The owner blanks and pushes the framebuffer; nothing marks the page dirty,
  // so the blank stays until the screen next changes.
  OledOwnerRequest request = {};
  request.kind = OledOwnerRequest::Clear;
  request.reason = "cli.oledclear";
  oledPostOwnerRequest(request);

  broadcastOutput("OLED display cleared");
  return "OK";
}

const char* cmd_oledstatus(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    doc["connected"] = oledConnected;
    if (oledConnected) {
#if DISPLAY_TYPE == DISPLAY_TYPE_SSD1306
      doc["address"] = OLED_I2C_ADDRESS;
#endif
      doc["interface"] = DISPLAY_INTERFACE;
      doc["driver"] = DISPLAY_NAME;
#if DISPLAY_TYPE == DISPLAY_TYPE_ST7789_P4_EYE || DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
      doc["landscape"] = displayIsLandscape();
#endif
      doc["panelWidth"] = DISPLAY_PANEL_WIDTH;
      doc["panelHeight"] = DISPLAY_PANEL_HEIGHT;
#endif
      doc["width"]   = SCREEN_WIDTH;   // logical: 64 x 128 in portrait
      doc["height"]  = SCREEN_HEIGHT;
      doc["rotation"] = oled_layout::degreesFromRotation(displayRotation());
      doc["enabled"] = gOledRunning;
      const char* modeStr;
      switch (currentOledMode) {
        case OLED_SYSTEM_STATUS:  modeStr = "System Status"; break;
        case OLED_SENSOR_DATA:    modeStr = "Sensor Data"; break;
        case OLED_SENSOR_LIST:    modeStr = "Sensor List"; break;
        case OLED_THERMAL_VISUAL: modeStr = "Thermal Visual"; break;
        case OLED_GAMEPAD_VISUAL: modeStr = "Gamepad Visual"; break;
        case OLED_NETWORK_INFO:   modeStr = "WiFi"; break;
        case OLED_MESH_STATUS:    modeStr = "Mesh Status"; break;
        case OLED_CUSTOM_TEXT:    modeStr = "Custom Text"; break;
        case OLED_LOGO:           modeStr = "Logo"; break;
        case OLED_ANIMATION:      modeStr = "Animation"; break;
        case OLED_FILE_BROWSER:   modeStr = "File Browser"; break;
        case OLED_LED:            modeStr = "LED"; break;
        case OLED_OFF:            modeStr = "Off"; break;
        default:                  modeStr = getOledModeName(currentOledMode); break;
      }
      doc["mode"] = modeStr;
    }
    serializeJson(doc, getDebugBuffer(), 1024);
    return getDebugBuffer();
  }

  if (!oledConnected) {
    broadcastOutput("OLED display: Not connected");
    return "OK";
  }

  broadcastOutput("OLED display: Connected");
  if (ensureDebugBuffer()) {
#if DISPLAY_TYPE == DISPLAY_TYPE_SSD1306
    snprintf(getDebugBuffer(), 1024, "Address: 0x%02X", OLED_I2C_ADDRESS);
#else
    snprintf(getDebugBuffer(), 1024, "Display: %s (%s)", DISPLAY_NAME, DISPLAY_INTERFACE);
#endif
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "Resolution: %dx%d", SCREEN_WIDTH, SCREEN_HEIGHT);
    broadcastOutput(getDebugBuffer());
    snprintf(getDebugBuffer(), 1024, "Enabled: %s", gOledRunning ? "Yes" : "No");
    broadcastOutput(getDebugBuffer());

    String modeStr;
    switch (currentOledMode) {
      case OLED_SYSTEM_STATUS: modeStr = "System Status"; break;
      case OLED_SENSOR_DATA: modeStr = "Sensor Data"; break;
      case OLED_SENSOR_LIST: modeStr = "Sensor List"; break;
      case OLED_THERMAL_VISUAL: modeStr = "Thermal Visual"; break;
      case OLED_GAMEPAD_VISUAL: modeStr = "Gamepad Visual"; break;
      case OLED_NETWORK_INFO: modeStr = "WiFi"; break;
      case OLED_MESH_STATUS: modeStr = "Mesh Status"; break;
      case OLED_CUSTOM_TEXT: modeStr = "Custom Text"; break;
      case OLED_LOGO: modeStr = "Logo"; break;
      case OLED_ANIMATION: modeStr = "Animation"; break;
      case OLED_FILE_BROWSER: modeStr = "File Browser"; break;
      case OLED_LED: modeStr = "LED"; break;
      case OLED_OFF: modeStr = "Off"; break;
      default: modeStr = getOledModeName(currentOledMode); break;
    }
    snprintf(getDebugBuffer(), 1024, "Mode: %s", modeStr.c_str());
    broadcastOutput(getDebugBuffer());

    if (currentOledMode == OLED_ANIMATION) {
      for (int i = 0; i < gAnimationCount; i++) {
        if (gAnimationRegistry[i].type == currentAnimation) {
          snprintf(getDebugBuffer(), 1024, "Current Animation: %s", gAnimationRegistry[i].name);
          broadcastOutput(getDebugBuffer());
          snprintf(getDebugBuffer(), 1024, "Animation FPS: %d", animationFps);
          broadcastOutput(getDebugBuffer());
          break;
        }
      }
    }
  }

  return "OK";
}

const char* cmd_oledanim(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  if (!oledConnected) {
    return "Error: OLED display not running. Use 'openoled' first.";
  }

  String arg = argsInput;
  arg.trim();
  
  if (arg.length() == 0) {
    broadcastOutput("Available animations:");
    for (int i = 0; i < gAnimationCount; i++) {
      if (ensureDebugBuffer()) {
        snprintf(getDebugBuffer(), 1024, "  %s - %s", gAnimationRegistry[i].name, gAnimationRegistry[i].description);
        broadcastOutput(getDebugBuffer());
      }
    }
    broadcastOutput("");
    broadcastOutput("Usage: oledanim <name>");
    broadcastOutput("       oledanim fps <1-60>");
    return "OK";
  }

  arg.toLowerCase();

  if (arg.startsWith("fps ")) {
    int fps = 0;
    if (!parseIntArg(arg.substring(4), fps)) return kCommandReplyNotANumber;
    if (fps < 1 || fps > 60) {
      return "Error: FPS must be between 1 and 60";
    }
    animationFps = fps;
    if (ensureDebugBuffer()) {
      snprintf(getDebugBuffer(), 1024, "Animation FPS set to %d", animationFps);
      broadcastOutput(getDebugBuffer());
    }
    return "OK";
  }

  bool found = false;
  for (int i = 0; i < gAnimationCount; i++) {
    if (arg == gAnimationRegistry[i].name) {
      // The owner selects the animation, enters the page and restarts it.
      OledOwnerRequest request = {};
      request.kind = OledOwnerRequest::Animation;
      request.mode = OLED_ANIMATION;
      request.reason = "cli.animation";
      request.animation = (int)gAnimationRegistry[i].type;
      oledPostOwnerRequest(request);
      if (ensureDebugBuffer()) {
        snprintf(getDebugBuffer(), 1024, "Animation set to: %s", gAnimationRegistry[i].description);
        broadcastOutput(getDebugBuffer());
      }
      updateOledDisplay();
      found = true;
      break;
    }
  }

  if (!found) {
    return "Error: Unknown animation. Use 'oledanim' to list available animations.";
  }

  return "OK";
}

// Mode name lookup - used for header display (human-readable names)
static const char* getOledModeName(OledMode mode) {
  switch (mode) {
    case OLED_OFF: return "Off";
    case OLED_MENU: return "Menu";
    case OLED_SENSOR_MENU: return "Sensors";
    case OLED_SYSTEM_STATUS: return "Status";
    case OLED_SENSOR_DATA: return "Sensors";
    case OLED_SENSOR_LIST: return "Devices";
    case OLED_THERMAL_VISUAL: return "Thermal";
    case OLED_NETWORK_INFO: return "WiFi";
    case OLED_NETWORK_STATUS: return "WiFi Status";
    case OLED_NETWORK_WIFI_LIST: return "Saved";
    case OLED_NETWORK_WIFI_REMOVE: return "Remove";
    case OLED_NETWORK_WIFI_SCAN: return "Scan";
    case OLED_MESH_STATUS: return "Mesh";
    case OLED_CUSTOM_TEXT: return "Text";
    case OLED_UNAVAILABLE: return "Unavail";
    case OLED_LOGO: return "Logo";
    case OLED_ANIMATION: return "Anim";
    case OLED_BOOT_SENSORS: return "Boot";
    case OLED_IMU_ACTIONS: return "IMU";
    case OLED_GPS_DATA: return "GPS";
    case OLED_FM_RADIO: return "FM Radio";
    case OLED_FILE_BROWSER: return "Files";
    case OLED_AUTOMATIONS: return "Automations";
    case OLED_ESPNOW: return "ESP-NOW";
    case OLED_TOF_DATA: return "ToF";
    case OLED_APDS_DATA: return "APDS";
    case OLED_POWER: return "Power";
    case OLED_POWER_CPU: return "CPU (MHz)";  // unit for the rows below (OLED_Mode_Power.cpp)
    case OLED_POWER_SLEEP: return "Sleep";
    case OLED_GAMEPAD_VISUAL: return "Gamepad";
    case OLED_BLUETOOTH: return "Bluetooth";
    case OLED_BLUETOOTH_STATUS: return "BT Status";
    case OLED_BLUETOOTH_G2: return "G2";
    case OLED_BLUETOOTH_G2_STATUS: return "G2 Status";
    case OLED_BLUETOOTH_R1: return "R1 Ring";
    case OLED_BLUETOOTH_PHONE: return "Phone";
    case OLED_BLUETOOTH_PHONE_CODE: return "Pair Code";
    case OLED_R1_HEALTH: return "R1 Health";
    case OLED_USER_MANAGER: return "Users";
    case OLED_TRANSCRIPTION: return "Transcription";
    case OLED_TRANSCRIPTION_LIVE: return "Recent text";
    case OLED_TRANSCRIPTS: return "Transcripts";
    case OLED_TRANSCRIPT_VIEW: return "Transcript";
    case OLED_REMOTE_SENSORS: return "Remote";
    case OLED_MEMORY_STATS: return "Memory";
    case OLED_WEB_STATS: return "Web";
    case OLED_WEB_STATUS: return "Web Status";
    case OLED_CAMERA: return "Camera";
    case OLED_RTC_DATA: return "RTC";
    case OLED_PRESENCE_DATA: return "Presence";
    case OLED_REMOTE: return "Bond";
    case OLED_NOTIFICATIONS: return "Notifs";
    case OLED_SET_PATTERN: return "Pattern";
    case OLED_LOGIN: return "Login";
    case OLED_LOGOUT: return "Logout";
    case OLED_QUICK_SETTINGS: return "Quick Settings";
    case OLED_SPEECH: return "Speech";
    case OLED_SPEECH_STATUS: return "SR Status";
    case OLED_MICROPHONE: return "Mic";
    case OLED_GPS_MAP: return "Map";
    case OLED_SETTINGS: return "Settings";
    case OLED_CLI_VIEWER: return "CLI";
    case OLED_CLI_INPUT:  return "CLI Input";
    case OLED_LOGGING: return "Logging";
    case OLED_REMOTE_SETTINGS: return "Remote Set";
    case OLED_LED: return "LED";
    case OLED_PERF_STATS: return "Perf";
    case OLED_I2C_DIAG: return "I2C Scan";
    default: {
      // A screen missing from this table still has the name it registered
      // (LLM Chat and Change Password showed "Unknown" in the header).
      const OledModeEntry* entry = findOledMode(mode);
      return (entry && entry->name && entry->name[0]) ? entry->name : "Unknown";
    }
  }
}

// The slugs `oledmode` and the saved default mode accept, aliases included. A
// mode's first row is its primary slug; slugFromMode() names more modes than
// this table resolves (the ones only another screen or command opens).
static const struct { const char* slug; OledMode mode; } kOledModeSlugs[] = {
  { "off",            OLED_OFF },
  { "menu",           OLED_MENU },
  { "status",         OLED_SYSTEM_STATUS },
  { "sensordata",     OLED_SENSOR_DATA },
  { "sensors",        OLED_SENSOR_DATA },
  { "sensorlist",     OLED_SENSOR_LIST },
  { "thermal",        OLED_THERMAL_VISUAL },
  { "camera",         OLED_CAMERA },
  { "network",        OLED_NETWORK_INFO },
  { "mesh",           OLED_MESH_STATUS },
  { "text",           OLED_CUSTOM_TEXT },
  { "logo",           OLED_LOGO },
  { "anim",           OLED_ANIMATION },
  { "animation",      OLED_ANIMATION },
  { "imuactions",     OLED_IMU_ACTIONS },
  { "imu",            OLED_IMU_ACTIONS },
  { "actions",        OLED_IMU_ACTIONS },
  { "gps",            OLED_GPS_DATA },
  { "fmradio",        OLED_FM_RADIO },
  { "mic",            OLED_MICROPHONE },
  { "microphone",     OLED_MICROPHONE },
  { "files",          OLED_FILE_BROWSER },
  { "filebrowser",    OLED_FILE_BROWSER },
  { "fb",             OLED_FILE_BROWSER },
  { "logging",        OLED_LOGGING },
  { "automations",    OLED_AUTOMATIONS },
  { "auto",           OLED_AUTOMATIONS },
  { "espnow",         OLED_ESPNOW },
  { "tof",            OLED_TOF_DATA },
  { "apds",           OLED_APDS_DATA },
  { "power",          OLED_POWER },
  { "led",            OLED_LED },
  { "gamepad",        OLED_GAMEPAD_VISUAL },
  { "gpad",           OLED_GAMEPAD_VISUAL },
  { "bluetooth",      OLED_BLUETOOTH },
  { "r1health",       OLED_R1_HEALTH },
  { "remote",         OLED_REMOTE_SENSORS },
  { "memory",         OLED_MEMORY_STATS },
  { "mem",            OLED_MEMORY_STATS },
  { "perf",           OLED_PERF_STATS },
  { "i2cdiag",        OLED_I2C_DIAG },
  { "users",          OLED_USER_MANAGER },
  { "transcription",  OLED_TRANSCRIPTION },
  { "web",            OLED_WEB_STATS },
  { "webstatus",      OLED_WEB_STATUS },
  { "rtc",            OLED_RTC_DATA },
  { "presence",       OLED_PRESENCE_DATA },
  { "notifs",         OLED_NOTIFICATIONS },
  { "notifications",  OLED_NOTIFICATIONS },
  { "map",            OLED_GPS_MAP },
  { "gpsmap",         OLED_GPS_MAP },
  { "login",          OLED_LOGIN },
  { "settings",       OLED_SETTINGS },
};

// modeFromSlug: canonical CLI slug -> OledMode (all recognised aliases included).
// Returns (OledMode)-1 for unknown/invalid slugs.
OledMode modeFromSlug(const String& slug) {
  for (const auto& row : kOledModeSlugs) {
    if (slug == row.slug) return row.mode;
  }
  return (OledMode)-1;
}

OledMode savedDefaultOledMode() {
  String slug = gSettings.oledDefaultMode;
  slug.toLowerCase();
  const OledMode mode = modeFromSlug(slug);
  // A saved setting can name a mode this build lacks (a settings file from a
  // board with that sensor): the status screen, not a blank one.
  if ((int)mode == -1 || !oledModeInBuild(mode)) return OLED_SYSTEM_STATUS;
  return mode;
}

// slugFromMode: OledMode -> primary CLI slug (round-trips with modeFromSlug).
const char* slugFromMode(OledMode mode) {
  switch (mode) {
    case OLED_OFF:             return "off";
    case OLED_MENU:            return "menu";
    case OLED_SYSTEM_STATUS:   return "status";
    case OLED_SENSOR_DATA:     return "sensordata";
    case OLED_SENSOR_LIST:     return "sensorlist";
    case OLED_THERMAL_VISUAL:  return "thermal";
    case OLED_NETWORK_INFO:    return "network";
    case OLED_NETWORK_STATUS:  return "networkstatus";
    case OLED_NETWORK_WIFI_LIST: return "wifilist_oled";
    case OLED_NETWORK_WIFI_REMOVE: return "wifiremove_oled";
    case OLED_NETWORK_WIFI_SCAN: return "wifiscan_oled";
    case OLED_MESH_STATUS:     return "mesh";
    case OLED_CUSTOM_TEXT:     return "text";
    case OLED_LOGO:            return "logo";
    case OLED_ANIMATION:       return "anim";
    case OLED_BOOT_SENSORS:    return "boot";
    case OLED_IMU_ACTIONS:     return "imuactions";
    case OLED_GPS_DATA:        return "gps";
    case OLED_FM_RADIO:        return "fmradio";
    case OLED_FILE_BROWSER:    return "files";
    case OLED_AUTOMATIONS:     return "automations";
    case OLED_ESPNOW:          return "espnow";
    case OLED_TOF_DATA:        return "tof";
    case OLED_APDS_DATA:       return "apds";
    case OLED_POWER:           return "power";
    case OLED_LED:             return "led";
    case OLED_POWER_CPU:       return "powercpu";
    case OLED_POWER_SLEEP:     return "powersleep";
    case OLED_GAMEPAD_VISUAL:  return "gamepad";
    case OLED_BLUETOOTH:       return "bluetooth";
    case OLED_BLUETOOTH_STATUS: return "btstatus";
    case OLED_BLUETOOTH_G2:     return "g2";
    case OLED_BLUETOOTH_G2_STATUS: return "g2status";
    case OLED_BLUETOOTH_R1:     return "r1ring";
    case OLED_BLUETOOTH_PHONE:  return "phone";
    case OLED_BLUETOOTH_PHONE_CODE: return "phonecode";  // never resolved by modeFromSlug: the command opens it
    case OLED_R1_HEALTH:        return "r1health";
    case OLED_USER_MANAGER:     return "users";
    case OLED_TRANSCRIPTION: return "transcription";
    case OLED_TRANSCRIPTION_LIVE: return "transcriptionlive";
    case OLED_TRANSCRIPTS: return "transcripts";
    case OLED_TRANSCRIPT_VIEW: return "transcript";
    case OLED_REMOTE_SENSORS:  return "remote";
    case OLED_MEMORY_STATS:    return "memory";
    case OLED_PERF_STATS:      return "perf";
    case OLED_I2C_DIAG:        return "i2cdiag";
    case OLED_WEB_STATS:       return "web";
    case OLED_WEB_STATUS:      return "webstatus";
    case OLED_CAMERA:          return "camera";
    case OLED_RTC_DATA:        return "rtc";
    case OLED_PRESENCE_DATA:   return "presence";
    case OLED_NOTIFICATIONS:   return "notifs";
    case OLED_GPS_MAP:         return "map";
    case OLED_LOGIN:           return "login";
    case OLED_LOGOUT:          return "logout";
    case OLED_QUICK_SETTINGS:  return "quicksettings";
    case OLED_SETTINGS:        return "settings";
    case OLED_REMOTE_SETTINGS: return "remotesettings";
    case OLED_SET_PATTERN:     return "setpattern";
    case OLED_CHANGE_PASSWORD: return "changepass";
    case OLED_REMOTE:          return "remoteui";
    case OLED_SPEECH:          return "speech";
    case OLED_SPEECH_STATUS:   return "speechstatus";
    case OLED_MICROPHONE:      return "mic";
    case OLED_CLI_VIEWER:      return "cli";
    case OLED_CLI_INPUT:       return "cliinput";
    case OLED_LOGGING:         return "logging";
    case OLED_SENSOR_MENU:     return "sensormenu";
    case OLED_UNAVAILABLE:     return "unavail";
    default:                   return "unknown";
  }
}



// ============================================================================
// Boot State Variables (moved from .ino)
// ============================================================================

bool oledBootModeActive = false;
enum OledBootPhase {
  BOOT_PHASE_ANIMATION,
  BOOT_PHASE_LOGO,
  BOOT_PHASE_COMPLETE
};
OledBootPhase currentBootPhase = BOOT_PHASE_ANIMATION;
unsigned long bootPhaseStartTime = 0;
int bootProgressPercent = 0;
String bootProgressLabel = "";

// Menu navigation state (declared early for boot sequence access)
int oledMenuSelectedIndex = 0;

// Category menu state (non-static for access from OLED_Mode_Menu.cpp)
int oledMenuCategorySelected = -1;  // -1 = showing categories, 0-5 = in category submenu
int oledMenuCategoryItemIndex = 0;  // Selected item within category

// ============================================================================
// OLED Animation System - moved to OLED_Mode_Animations.cpp
// ============================================================================
// gAnimationRegistry, gAnimationCount, and displayAnimation() are now
// defined in OLED_Mode_Animations.cpp


// ============================================================================
// Boot Sequence Helper Functions (for setup() and loop())
// ============================================================================

// Early OLED initialization during setup() - probes and initializes for boot animation
// Returns true if OLED was detected and initialized
bool earlyOledInit() {
#if DISPLAY_TYPE == DISPLAY_TYPE_SSD1306
  // Early exit if I2C bus is disabled
  if (!gI2cBusRunning) {
    DEBUG_DISPLAYF("OLED init skipped - I2C bus disabled");
    oledConnected = false;
    gOledRunning = false;
    return false;
  }

#endif

  bool inFirstTimeSetup = (gFirstTimeSetupState != SETUP_NOT_NEEDED);
  DEBUG_DISPLAYF("[OLED_INIT] fts=%d settings.oledAutoStart=%d\n", inFirstTimeSetup ? 1 : 0,
                gSettings.oledAutoStart ? 1 : 0);
  if (!inFirstTimeSetup) {
    // oledAutoStart decides whether the display comes up on its own.
    // ramFlushResolve lets a reboot-and-resume session carry the live state
    // across instead.
    //
    // A dark screen is indistinguishable from a dead device, and first-time
    // setup does NOT re-trigger on a configured board — so the console line is
    // the only breadcrumb pointing at the cause. Worth one unconditional line.
    if (!ramFlushResolve(RF_OLED, gSettings.oledAutoStart)) {
      oledConnected = false;
      gOledRunning = false;
      broadcastOutput("[OLED] Display not started: oledautostart is off. "
                      "Run 'openoled' for this session, or 'oledautostart 1' and reboot.");
      return false;
    }
  }
  
  // Hardware probing, retries, allocation and readiness have one owner.
  // This function owns only boot policy and the initial screen.
  if (!displayInit()) {
    oledConnected = false;
    gOledRunning = false;
    if (!inFirstTimeSetup || gSettings.oledAutoStart) {
      logSystemEvent("DISPLAY", "%s initialization failed at boot", DISPLAY_NAME);
      systemEventPost(SYSEVT_DISPLAY_INIT_FAILED, DISPLAY_NAME);
    }
    return false;
  }
#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
  displaySetLandscape(gSettings.oledLandscape);
#endif
  oledTouchDrawControls();
  oledConnected = true;
  gOledRunning = true;
  gOledConsole.init();
  oledApplySavedRotationNow();
  displaySetBrightness(gSettings.oledBrightness);
  inputAbstractionInit();
  currentBootPhase = BOOT_PHASE_ANIMATION;
  bootPhaseStartTime = millis();
  oledBootModeActive = true;
  requestOledMode(OLED_ANIMATION, "boot.init", false);
  currentAnimation = ANIM_BOOT_PROGRESS;
  animationFrame = 0;
  animationLastUpdate = millis();
  bootProgressPercent = 0;
  bootProgressLabel = "Initializing...";
  displayClear();
  displayAnimation();
  displayUpdate();
  logSystemEvent("DISPLAY", "%s online (%s)", DISPLAY_NAME, DISPLAY_INTERFACE);
  return true;
}

// Process boot sequence phase transitions in loop()
// Call this from loop() when oledBootModeActive is true
void processOledBootSequence() {
  if (!oledBootModeActive || !oledConnected || !gOledRunning) {
    return;
  }

  unsigned long now = millis();
  unsigned long elapsed = now - bootPhaseStartTime;

  // Phase durations (in milliseconds)
  const unsigned long LOGO_DURATION = 5000;       // 5 seconds

  switch (currentBootPhase) {
    case BOOT_PHASE_ANIMATION:
      // Show boot progress animation until 100% complete, then wait 1 second
      if (bootProgressPercent >= 100 && elapsed >= 1000) {
        OledMode prevMode = currentOledMode;
        currentBootPhase = BOOT_PHASE_LOGO;
        bootPhaseStartTime = now;
        requestOledMode(OLED_LOGO, "boot.animation->logo", false);
        debugOledModeChange("boot.phase.animation->logo", prevMode, currentOledMode, "");
        DEBUG_DISPLAYF("OLED boot sequence: Animation -> Logo");
      }
      break;

    case BOOT_PHASE_LOGO:
      // Show logo, then go directly to complete (sensor list is a normal menu mode now)
      if (elapsed >= LOGO_DURATION) {
        currentBootPhase = BOOT_PHASE_COMPLETE;
        oledBootModeActive = false;

        // Only transition if user hasn't manually changed mode during boot
        if (sUserOverrodeBootMode) {
          DEBUG_DISPLAYF("[OLED_MODE] boot.complete: User overrode boot, keeping mode %d\n", (int)currentOledMode);
          DEBUG_DISPLAYF("OLED boot sequence complete (user overrode, keeping current mode)");
        } else {
          OledMode prevMode = currentOledMode;
          
          // After boot completes, go to login screen if auth is required
          if (gSettings.localDisplayRequireAuth && !gLocalDisplayAuthed) {
            requestOledMode(OLED_LOGIN, "boot.login", false);
            // B-button from login falls back to OLED_MENU via empty-stack default in popOledMode().
            debugOledModeChange("boot.complete.login", prevMode, currentOledMode, "Auth required");
            DEBUG_DISPLAYF("OLED boot sequence: Logo -> Login (auth required)");
          } else {
            // No auth required or already authed - go to default mode
            String defaultMode = gSettings.oledDefaultMode;
            defaultMode.toLowerCase();
            
            // savedDefaultOledMode falls back to status for an unknown slug or a
            // mode this build cannot draw. B-button from any mode falls back to
            // OLED_MENU via empty-stack default.
            OledMode defMode = savedDefaultOledMode();
            requestOledMode(defMode, "boot.default", false);

            { char dbgBuf[48]; snprintf(dbgBuf, sizeof(dbgBuf), "defaultMode=%s", defaultMode.c_str()); debugOledModeChange("boot.complete.defaultMode", prevMode, currentOledMode, dbgBuf); }
            DEBUG_DISPLAYF("OLED boot sequence: Logo -> %s (complete, B returns to menu)", defaultMode.c_str());
          }
          
          // Auto-start gamepad if setting is enabled and I2C bus is enabled
          if (ramFlushResolve(RF_INPUT, gSettings.inputAutoStart) && gSettings.i2cEnabled) {
            tryAutoStartInputForMenu();
          }
        }
      }
      break;

    case BOOT_PHASE_COMPLETE:
      // Should not reach here, but just in case
      oledBootModeActive = false;
      break;
  }
}

// ============================================================================
// OLED Menu System (App Launcher with Icons)
// ============================================================================

// ============================================================================
// Categorized Menu System
// ============================================================================

// Category menu items (top level)
// Columns: name, iconName, targetMode (used as category ID)
const OledMenuItem oledMenuCategories[] = {
  { "System",       "notify_system",     (OledMode)0 },  // Category ID 0
  { "Config",       "settings",          (OledMode)1 },  // Category ID 1
  { "Connect",      "notify_server",     (OledMode)2 },  // Category ID 2
  { "Hardware",     "notify_sensor",     (OledMode)3 },  // Category ID 3
  { "Apps",         "notify_automation", (OledMode)4 },  // Category ID 4
  { "Power",        "power",             (OledMode)5 },  // Category ID 5
};
const int oledMenuCategoryCount = sizeof(oledMenuCategories) / sizeof(oledMenuCategories[0]);

// System & Diagnostics category items
// Columns: name, iconName, targetMode
const OledMenuItem oledMenuCategory0[] = {
  { "Status",     "notify_system",     OLED_SYSTEM_STATUS },
  { "Memory",     "memory",            OLED_MEMORY_STATS },
  { "Perf",       "memory",            OLED_PERF_STATS },
  { "Notifs",     "notify_bell",       OLED_NOTIFICATIONS },
  { "CLI Output", "terminal",          OLED_CLI_VIEWER },
  { "CLI Input",  "terminal",          OLED_CLI_INPUT },
  { "Logging",    "file_text",         OLED_LOGGING },
};
const int oledMenuCategory0Count = sizeof(oledMenuCategory0) / sizeof(oledMenuCategory0[0]);

// Configuration category items
// Columns: name, iconName, targetMode
const OledMenuItem oledMenuCategory1[] = {
  { "Settings",   "settings",          OLED_SETTINGS },
  { "Login",      "user",              OLED_LOGIN },
  { "Logout",     "user",              OLED_LOGOUT },
  { "Change PW",  "lock",              OLED_CHANGE_PASSWORD },
  // Admin user manager — availability (getMenuAvailability) hides it for
  // non-admins; the mode itself also refuses if not a logged-in admin.
  { "Users",      "user",              OLED_USER_MANAGER },
#if ENABLE_GAMEPAD_SENSOR
  { "Gamepad PW", "gamepad",           OLED_SET_PATTERN },
#endif
};
const int oledMenuCategory1Count = sizeof(oledMenuCategory1) / sizeof(oledMenuCategory1[0]);

// Connectivity category items
// Columns: name, iconName, targetMode
const OledMenuItem oledMenuCategory2[] = {
#if ENABLE_WIFI
  { "WiFi",       "notify_server",     OLED_NETWORK_INFO },
#endif
  // ESP-NOW moved to the Apps category (it's a messaging program). Unlike the
  // G2, OLED_ESPNOW bundles the ESP-NOW settings into the same mode, so those
  // settings now live under Apps → ESP-NOW rather than here in Connect.
#if ENABLE_BLUETOOTH
  { "Bluetooth",  "bt_idle",           OLED_BLUETOOTH },
#endif
#if ENABLE_BONDED_MODE
  { "Bond",       "notify_espnow",     OLED_REMOTE },
#endif
#if ENABLE_HTTP_SERVER
  { "Web",        "web",               OLED_WEB_STATS },
#endif
};
const int oledMenuCategory2Count = sizeof(oledMenuCategory2) / sizeof(oledMenuCategory2[0]);

// Hardware & Sensors category items
// Columns: name, iconName, targetMode
const OledMenuItem oledMenuCategory3[] = {
#if ENABLE_I2C_SYSTEM || ENABLE_CAMERA_SENSOR || ENABLE_MICROPHONE
  // Microphone is reached through Sensors, where it is listed with the others.
  { "Sensors",    "notify_sensor",     OLED_SENSOR_MENU },
#endif
#if ENABLE_ESP_SR
  { "Speech",     "notify_sensor",     OLED_SPEECH },
#endif
  // Map moved to the Apps category (the G2 treats it purely as an app). It
  // still needs the GPS+Maps gate, now applied there.
#if ENABLE_I2C_SYSTEM
  // I2C bus scan — hardware diagnostics, directly under Sensors. Only shown
  // when the I2C system is compiled in.
  { "I2C Scan",   "notify_sensor",     OLED_I2C_DIAG },
#endif
};
const int oledMenuCategory3Count = sizeof(oledMenuCategory3) / sizeof(oledMenuCategory3[0]);

// Apps category items — the on-device programs, mirroring the G2 Apps
// launcher order (ESP-NOW / Files / Maps / LLM / Automations / Health).
// Renamed from "Tools"; ESP-NOW pulled in from Connect and Maps from Hardware
// so every program lives in one place, matching the glasses. Pet is G2-only —
// it has no OLED mode, so the lens launcher has one row this menu does not.
const OledMenuItem oledMenuCategory4[] = {
#if ENABLE_DICTATION
  { "Transcription", "mic", OLED_TRANSCRIPTION },
#endif
#if ENABLE_ESPNOW
  { "ESP-NOW",    "notify_espnow",     OLED_ESPNOW },
#endif
  { "Files",      "notify_files",      OLED_FILE_BROWSER },
#if ENABLE_GPS_SENSOR && ENABLE_MAPS
  // Maps needs BOTH: GPS hardware to know your position AND map software to
  // render tiles (the mode is also file-gated in OLED_Mode_Map.cpp).
  { "Maps",       "compass",           OLED_GPS_MAP },
#endif
#if ENABLE_LLM_BACKEND
  // LLM Chat — visible unconditionally when compiled in. The mode itself
  // shows a model-picker when no model is loaded, so the entry is useful
  // even on a fresh boot before any model has been selected.
  { "LLM Chat",   "terminal",          OLED_LLM },
#endif
#if ENABLE_AUTOMATION
  { "Automations","notify_automation", OLED_AUTOMATIONS },
#endif
#if ENABLE_R1_HEALTH
  // R1 vitals + Poll Now + Health Logging. The mode renders its own [BLE]/[--]
  // state when the ring is down, so the row stays visible and useful whether
  // or not a ring is connected — same reasoning as LLM Chat above.
  { "Health",     "bt_idle",           OLED_R1_HEALTH },
#endif
};
const int oledMenuCategory4Count = sizeof(oledMenuCategory4) / sizeof(oledMenuCategory4[0]);

// Power & Display category items
// Columns: name, iconName, targetMode
const OledMenuItem oledMenuCategory5[] = {
  { "Power",      "power",             OLED_POWER },
};
const int oledMenuCategory5Count = sizeof(oledMenuCategory5) / sizeof(oledMenuCategory5[0]);

// Sensor submenu items (extern const for external linkage)
// Columns: name, iconName, targetMode
extern const OledMenuItem oledSensorMenuItems[] = {
  { "Data",       "notify_sensor",     OLED_SENSOR_DATA },
  { "List",       "notify_sensor",     OLED_SENSOR_LIST },
#if ENABLE_THERMAL_SENSOR
  { "Thermal",    "thermal",           OLED_THERMAL_VISUAL },
#endif
#if ENABLE_TOF_SENSOR
  { "ToF",        "tof_radar",         OLED_TOF_DATA },
#endif
#if ENABLE_IMU_SENSOR
  { "IMU",        "imu_axes",          OLED_IMU_ACTIONS },
#endif
#if ENABLE_APDS_SENSOR
  { "APDS",       "gesture",           OLED_APDS_DATA },
#endif
#if ENABLE_GPS_SENSOR
  { "GPS",        "compass",           OLED_GPS_DATA },
#endif
#if ENABLE_GAMEPAD_SENSOR
  { "Gamepad",    "gamepad",           OLED_GAMEPAD_VISUAL },
#endif
#if ENABLE_FM_RADIO
  { "FM Radio",   "radio",             OLED_FM_RADIO },
#endif
#if ENABLE_RTC_SENSOR
  { "RTC",        "rtc",               OLED_RTC_DATA },
#endif
#if ENABLE_PRESENCE_SENSOR
  { "Presence",   "presence",          OLED_PRESENCE_DATA },
#endif
#if ENABLE_CAMERA_SENSOR
  { "Camera",     "notify_sensor",     OLED_CAMERA },
#endif
#if ENABLE_MICROPHONE
  { "Microphone", "notify_sensor",     OLED_MICROPHONE },
#endif
#if ENABLE_ESP_SR
  { "Speech",     "notify_sensor",     OLED_SPEECH },
#endif
// NeoPixel LED control — keyed on the feature flag (ENABLE_NEOPIXEL,
// System_BuildConfig.h; defaults to board-pin presence, user-overridable).
#if ENABLE_NEOPIXEL
  { "LED",        "notify_sensor",     OLED_LED },
#endif
};
extern const int oledSensorMenuItemCount = sizeof(oledSensorMenuItems) / sizeof(oledSensorMenuItems[0]);

// MenuAvailability enum moved to OLED_Display.h

// Build, hardware and feature state of a mode (not built, not detected, turned
// off), with the reason and the class the launcher badges, sorts and drops by.
// getMenuAvailability() combines it with the mode's own entry rule.
static MenuAvailability oledModeFeatureState(OledMode mode, String* outReason) {
  if (outReason) *outReason = "";

  switch (mode) {
    // Admin user manager — only usable when the local display is logged in as
    // an admin (cached session role; the mode itself also refuses, and the
    // commands are the backstop).
    case OLED_USER_MANAGER:
      if (oledSessionIsAdmin()) return MenuAvailability::AVAILABLE;
      if (outReason) *outReason = "Admin only";
      return MenuAvailability::FEATURE_DISABLED;
// NeoPixel LED control: keyed on the feature flag (ENABLE_NEOPIXEL). The
// submenu row is #if'd out already; this is the belt-and-braces gate for the
// oledmode CLI (the boot default checks only oledModeInBuild).
#if ENABLE_NEOPIXEL
    case OLED_LED:
      return MenuAvailability::AVAILABLE;
#else
    case OLED_LED:
      if (outReason) *outReason = "Not built";
      return MenuAvailability::NOT_BUILT;
#endif
#if ENABLE_AUTOMATION
    case OLED_AUTOMATIONS:
      return MenuAvailability::AVAILABLE;
#else
    case OLED_AUTOMATIONS:
      if (outReason) *outReason = "Not built";
      return MenuAvailability::NOT_BUILT;
#endif

    case OLED_ESPNOW:
#if ENABLE_ESPNOW
      if (gEspNow && gEspNow->initialized) {
        return MenuAvailability::AVAILABLE;
      }
      // Not started: X sets it up and opens it.
      if (outReason) *outReason = "Not initialized\nPress X to setup";
      return MenuAvailability::UNINITIALIZED;
#else
      if (outReason) *outReason = "Not built";
      return MenuAvailability::NOT_BUILT;
#endif
    
    case OLED_REMOTE:
#if ENABLE_ESPNOW && ENABLE_BONDED_MODE
      // Show Bond mode whenever ESP-NOW is available — picker handles the not-yet-bonded state
      return MenuAvailability::AVAILABLE;
#endif
      if (outReason) *outReason = "Not compiled";
      return MenuAvailability::NOT_BUILT;

    
      // Sensor modes - always allow navigation, display functions handle "not active" state
      // Block if the sensor is not built at compile time or not currently detected/connected
      case OLED_CAMERA:
#if ENABLE_CAMERA_SENSOR
        return MenuAvailability::AVAILABLE; // The view owns stopped/missing-sensor feedback.
#else
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#endif
      case OLED_THERMAL_VISUAL:
#if !ENABLE_THERMAL_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gThermalConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x33)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_THERMAL && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

    case OLED_FM_RADIO:
#if !ENABLE_FM_RADIO
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gFmRadioConnected && gRadioInitialized) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x11)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_FM_RADIO && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_GPS_DATA:
#if !ENABLE_GPS_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      // Check if GPS is running
      if (gGpsConnected && gGpsRunning) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x10)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_GPS && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_IMU_ACTIONS:
#if !ENABLE_IMU_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gImuConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // The scan found it at its configured bus and address (imuaddress).
      if (isSensorConnected("imu")) {
        if (outReason) *outReason = "Disabled\nPress X to start";
        return MenuAvailability::UNINITIALIZED;
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_TOF_DATA:
#if !ENABLE_TOF_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gTofConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x29)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_TOF && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_APDS_DATA:
#if !ENABLE_APDS_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gApdsConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x39)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_APDS && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_GAMEPAD_VISUAL:
#if !ENABLE_GAMEPAD_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gInputConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x50)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_GAMEPAD && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_RTC_DATA:
#if !ENABLE_RTC_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      if (gRtcConnected) {
        return MenuAvailability::AVAILABLE;
      }
      // Check if hardware was detected during I2C scan (address 0x68)
      for (int i = 0; i < connectedDeviceCount; i++) {
        if (connectedDevices[i].address == I2C_ADDR_DS3231 && connectedDevices[i].isConnected) {
          if (outReason) *outReason = "Disabled\nPress X to start";
          return MenuAvailability::UNINITIALIZED;
        }
      }
      if (outReason) *outReason = "Not detected";
      return MenuAvailability::NOT_DETECTED;
#endif

      case OLED_PRESENCE_DATA:
#if !ENABLE_PRESENCE_SENSOR
        if (outReason) *outReason = "Not built";
        return MenuAvailability::NOT_BUILT;
#else
      {
        if (gPresenceConnected) {
          return MenuAvailability::AVAILABLE;
        }
        // Check if hardware was detected during I2C scan (address 0x5A)
        for (int i = 0; i < connectedDeviceCount; i++) {
          if (connectedDevices[i].address == I2C_ADDR_PRESENCE && connectedDevices[i].isConnected) {
            if (outReason) *outReason = "Disabled\nPress X to start";
            return MenuAvailability::UNINITIALIZED;
          }
        }
        if (outReason) *outReason = "Not detected";
        return MenuAvailability::NOT_DETECTED;
      }
#endif

    case OLED_BLUETOOTH:
#if !ENABLE_BLUETOOTH
      if (outReason) *outReason = "Not built";
      return MenuAvailability::NOT_BUILT;
#else
      // Always enterable: the menu's first row starts or stops Bluetooth, and
      // Auto Start and the boot role are set from it while it is off.
      return MenuAvailability::AVAILABLE;
#endif

    case OLED_WEB_STATS:
#if !ENABLE_WIFI || !ENABLE_HTTP_SERVER
      if (outReason) *outReason = "Not built";
      return MenuAvailability::NOT_BUILT;
#else
      // Always enterable: the Web menu starts and stops the server itself.
      return MenuAvailability::AVAILABLE;
#endif

    default:
      return MenuAvailability::AVAILABLE;
  }
}

bool oledModeRuleAllows(OledMode mode, String* outReason) {
  const OledModeEntry* entry = findOledMode(mode);
  if (!entry || !entry->availFunc) return true;
  // Some rules leave a note while allowing entry; only a refusal reports one.
  String reason;
  if (entry->availFunc(&reason)) return true;
  if (outReason) *outReason = reason;
  return false;
}

MenuAvailability getMenuAvailability(OledMode mode, String* outReason) {
  String refusal;
  const bool ruleAllows = oledModeRuleAllows(mode, &refusal);
  const MenuAvailability state = oledModeFeatureState(mode, outReason);
  // A mode that is not built, not detected or turned off keeps that class and
  // reason; otherwise the mode's own refusal turns it off with its reason.
  MenuAvailability result = state;
  if (!ruleAllows && state == MenuAvailability::AVAILABLE) {
    if (outReason) *outReason = refusal;
    result = MenuAvailability::FEATURE_DISABLED;
  }
  if (outReason && result != MenuAvailability::AVAILABLE && outReason->length() == 0) {
    switch (result) {
      case MenuAvailability::FEATURE_DISABLED: *outReason = "Disabled"; break;
      case MenuAvailability::UNINITIALIZED:    *outReason = "Disabled"; break;
      case MenuAvailability::NOT_DETECTED:     *outReason = "Not detected"; break;
      case MenuAvailability::NOT_BUILT:        *outReason = "Not built"; break;
      default:                                 *outReason = "Unavailable"; break;
    }
  }
  return result;
}

bool oledModeInBuild(OledMode mode) {
  if (mode == OLED_OFF) return true;  // drawn by the render switch itself
  const OledModeEntry* entry = findOledMode(mode);
  return entry && entry->displayFunc;
}

// BatteryIconState struct declared in OLED_Utils.h
BatteryIconState batteryIconState = {0};
extern const unsigned long BATTERY_ICON_UPDATE_INTERVAL = 120000; // 2 minutes

// displayMenuListStyle() moved to OLED_Mode_Menu.cpp
// displaySensorMenu() moved to OLED_Mode_Menu.cpp

// displayAutomations() moved to OLED_Mode_Menu.cpp
// displayEspNow() moved to OLED_Mode_Network.cpp

// Handle B button press - leave a category submenu or pop the mode stack
// Returns true if back was consumed
bool oledMenuBack() {
  // If not in menu mode, pop mode stack to go back to previous mode.
  // Category state is preserved so we return to the category submenu, not root.
  if (currentOledMode != OLED_MENU) {
    requestOledMode(popOledMode(), "menu.back", false, /*isBackNav=*/true);
    return true;
  }

  // We're in OLED_MENU - handle category submenu back
  if (oledMenuCategorySelected >= 0) {
    oledMenuCategorySelected = -1;
    oledMenuCategoryItemIndex = 0;
    return true;
  }
  
  return false;  // At top-level menu, nothing to go back to
}

// pushOledMode and popOledMode are declared in OLED_Display.h

// Push current mode onto stack before navigating to new mode
void pushOledMode(OledMode mode) {
  if (sModeStackDepth < OLED_MODE_STACK_SIZE) {
    sModeStack[sModeStackDepth++] = mode;
  }
}

// Pop previous mode from stack for back navigation
OledMode popOledMode() {
  if (sModeStackDepth > 0) {
    return sModeStack[--sModeStackDepth];
  }
  return OLED_MENU;  // Default fallback
}

void clearOledModeStack() {
  sModeStackDepth = 0;
}


void resetOledMenu() {
  // Fresh entry to the launcher returns to the top-level category list with the
  // cursor at the top. Back-navigation into OLED_MENU skips this (onEnter passes
  // isForward=false), so returning from a launched mode keeps your place.
  oledMenuSelectedIndex = 0;
  oledMenuCategorySelected = -1;
  oledMenuCategoryItemIndex = 0;
}

// ============================================================================
// Gamepad Input for OLED Menu Navigation
// ============================================================================

#if ENABLE_OLED_INPUT

// Gamepad navigation state
static unsigned long sLastGamepadNavTime = 0;
static const unsigned long kGamepadNavDebounce = 100; // ms between nav actions (reduced for responsiveness)
static uint32_t sLastButtonState = 0xFFFFFFFF;  // Start with all buttons unpressed (active-low)
static bool sLastButtonStateInitialized = false;

// Auto-repeat timing for menu navigation (faster scrolling when held)
static unsigned long sLastMoveTimeX = 0;
static unsigned long sLastMoveTimeY = 0;
static bool sWasDeflectedX = false;
static bool sWasDeflectedY = false;
static const unsigned long kMenuInitialDelayMs = 200;  // Delay before auto-repeat starts
static const unsigned long kMenuRepeatDelayMs = 100;   // Delay between repeated movements
#endif // ENABLE_OLED_INPUT

// Display state exists even without a local controller: renderers and serial
// setup prompts share it. Navigation stays neutral until an actual input
// source supplies events.
NavEvents gNavEvents = {false, false, false, false, 0, 0, 0};

#if ENABLE_OLED_INPUT
// Debug throttle for gamepad menu input
static unsigned long sLastGamepadDebugTime = 0;
static const unsigned long kGamepadDebugInterval = 30000; // Log every 30 seconds max (reduce spam)

// Current input state (for input helper functions)
static int sCurrentJoyX = 0;
static int sCurrentJoyY = 0;
static uint32_t sCurrentButtons = 0xFFFFFFFF;
static uint32_t sHelperPressedAccum = 0;
static bool sInputStateValid = false;
#endif

/**
 * Update input state from gamepad cache (thread-safe)
 * Call this at the start of each input polling cycle
 */
void updateInputState() {
#if ENABLE_OLED_INPUT
  oledTouchContext(0x20000u + static_cast<uint32_t>(currentOledMode));
  gNavEvents = {false, false, false, false, 0, 0, 0};
  sInputStateValid = false;
  InputCache input{};
  if (inputNavConsume(input)) {
    sCurrentJoyX = input.joyX;
    sCurrentJoyY = input.joyY;
    sCurrentButtons = inputNavButtons(input);
    sHelperPressedAccum |= input.buttonPressedAccum;
    sInputStateValid = true;
  }
  // Setup prompts use this helper outside the normal processOledInput pump.
  // Release the shared input mutex before asking the driver for detents.
  if (sInputStateValid) {
    int step;
    while ((step = inputConsumeOneDetent()) != 0) {
      gNavEvents.wheelDelta += step;
      if (gNavEvents.wheelDelta >= 64 || gNavEvents.wheelDelta <= -64) break;
    }
    gNavEvents.up = gNavEvents.wheelDelta < 0;
    gNavEvents.down = gNavEvents.wheelDelta > 0;
  }
  const auto touch = oledTouchRead();
  gNavEvents.up |= touch.up; gNavEvents.down |= touch.down;
  gNavEvents.left |= touch.left; gNavEvents.right |= touch.right;
  sHelperPressedAccum |= touch.buttons;
#else
  gNavEvents = {false, false, false, false, 0, 0, 0};
#endif
}

/**
 * Get newly pressed buttons (edge detection)
 * Returns button mask with newly pressed buttons
 */
uint32_t getNewlyPressedButtons() {
#if ENABLE_OLED_INPUT
  if (!sInputStateValid) {
    return 0;
  }
  
  if (!sLastButtonStateInitialized) {
    sLastButtonState = sCurrentButtons;
    sLastButtonStateInitialized = true;
    const uint32_t pressed = sHelperPressedAccum;
    sHelperPressedAccum = 0;
    return pressed;
  }
  
  // Buttons are active-low, so invert for edge detection
  uint32_t currentPressed = ~sCurrentButtons;
  uint32_t lastPressed = ~sLastButtonState;
  uint32_t newlyPressed = (currentPressed & ~lastPressed) | sHelperPressedAccum;
  sHelperPressedAccum = 0;
  
  sLastButtonState = sCurrentButtons;
  return newlyPressed;
#else
  return 0;
#endif
}

/**
 * Get joystick delta from center position
 * deltaX: -512 to +512 (left to right)
 * deltaY: -512 to +512 (physical UP = negative, physical DOWN = positive)
 * Note: Y is inverted to match menu convention where pushing down increases values
 */
void getJoystickDelta(int& deltaX, int& deltaY) {
#if ENABLE_OLED_INPUT
  if (!sInputStateValid) {
    deltaX = 0;
    deltaY = 0;
    return;
  }
  
  deltaX = sCurrentJoyX - JOYSTICK_CENTER;
  // Invert Y so physical DOWN produces positive values (matches menu convention)
  deltaY = JOYSTICK_CENTER - sCurrentJoyY;
#else
  deltaX = 0;
  deltaY = 0;
#endif
}

#if ENABLE_OLED_INPUT
// The unavailable page's start: the screen it stands for, opened once the
// command has succeeded, and only while that page is still up.
struct UnavailableStart {
  OledMode target;
  const char* reason;
};

static bool unavailableStillAsking(OledMode target) {
  return currentOledMode == OLED_UNAVAILABLE && unavailableOledTarget == target;
}

static void unavailableStartDone(bool ok, const char* /*reply*/, const void* context) {
  const auto* start = static_cast<const UnavailableStart*>(context);
  if (!ok || !unavailableStillAsking(start->target)) return;
  requestOledMode(start->target, start->reason, false);
}

#if ENABLE_ESPNOW
static void unavailableEspNowDone(bool ok, const char* /*reply*/, const void* /*context*/) {
  if (!ok || !unavailableStillAsking(OLED_ESPNOW)) return;
  requestOledMode(OLED_ESPNOW, "unavail.start.espnow", false);
  if (gEspNow && gEspNow->initialized) {
    oledEspNowInit();
  } else {
    oledEspNowShowInitPrompt();
  }
}

// After setup the OLED ESP-NOW interface opens only while its start prompt or
// name keyboard is still up; a later visit restarts at the main menu by itself.
// A name keyboard reopened while the chain ran closes with it, or it would keep
// drawing over the main menu that now takes the input.
static void espNowSetupViewInit() {
  if (currentOledMode != OLED_ESPNOW) return;
  const bool wasNameKeyboard = gOledEspNowState.currentView == ESPNOW_VIEW_NAME_KEYBOARD;
  if (gOledEspNowState.currentView == ESPNOW_VIEW_INIT_PROMPT || wasNameKeyboard) {
    oledEspNowInit();
    if (wasNameKeyboard && oledKeyboardIsActive()) oledKeyboardReset();
  }
}

// The first run from the OLED, one command per link: devicename, openespnow,
// espnowautostart 1. Each link checks the state the one before should have
// set; a replaced display session (reply nullptr) ends the chain.
static void espNowFirstRunOpenDone(bool /*ok*/, const char* reply, const void* /*context*/) {
  if (!reply) return;
  if (gEspNow && gEspNow->initialized) {
    broadcastOutput("[OLED] ESP-NOW initialized successfully");
    // Start it at boot from now on, as set up here
    executeOledCommand("espnowautostart 1");
    espNowSetupViewInit();
  } else {
    broadcastOutput("[OLED] ESP-NOW initialization failed");
  }
}

static void espNowFirstRunNameDone(bool /*ok*/, const char* reply, const void* /*context*/) {
  if (!reply) return;
  if (gSettings.espnowDeviceName.length() > 0) {
    broadcastOutput("[OLED] Initializing ESP-NOW...");
    (void)oledRunCommandAsync("openespnow", espNowFirstRunOpenDone, nullptr);
  } else {
    broadcastOutput("[OLED] Failed to set device name");
  }
}

static void espNowInitPromptDone(bool /*ok*/, const char* reply, const void* /*context*/) {
  if (reply && gEspNow && gEspNow->initialized) espNowSetupViewInit();
}
#endif

static void unavailableAutomationsDone(bool ok, const char* /*reply*/, const void* /*context*/) {
  if (!ok) return;
  broadcastOutput("[OLED] Automation system enabled - restart required");
  if (unavailableStillAsking(OLED_AUTOMATIONS)) oledMenuBack();
}

/**
 * Handle X button context-sensitive action based on current OLED mode
 * 
 * NOTE: Most modes now have their own inputFunc handler in their sensor file.
 * This function only handles special cases like OLED_UNAVAILABLE.
 */
void handleOledActionButton() {
  DEBUG_DISPLAYF("[GAMEPAD_ACTION] X button pressed in mode %d\n", (int)currentOledMode);
  // Check if this mode has a registered custom input handler
  const OledModeEntry* registeredMode = findOledMode(currentOledMode);
  if (registeredMode && registeredMode->inputFunc) {
    // Custom handler exists - it should have already handled the input
    // This function is called as fallback, so just log and return
    DEBUG_DISPLAYF("[GAMEPAD_ACTION] Mode has custom inputFunc, skipping centralized handler");
    return;
  }
  
  // enqueueDeviceStart, isInQueue provided by System_I2C.h
  switch (currentOledMode) {
    case OLED_UNAVAILABLE:
      // A feature that is not built has no action: go to the menu
      if (unavailableOledAvailability == MenuAvailability::NOT_BUILT) {
        requestOledMode(OLED_SENSOR_MENU, "unavail.notbuilt", false);
        break;
      }

      // Start the feature the page stands for (unavailableOledTarget).
      // pushStack=false: we are replacing OLED_UNAVAILABLE, not stacking over it.
      // Only a command that succeeded opens the screen: a refused one leaves
      // this page up with the refusal on the toast.
      if (unavailableOledTarget == OLED_THERMAL_VISUAL) {
#if ENABLE_THERMAL_SENSOR
        static const UnavailableStart kThermal = {OLED_THERMAL_VISUAL, "unavail.start.thermal"};
        (void)oledRunCommandAsync("openthermal", unavailableStartDone, &kThermal);
#endif
      } else if (unavailableOledTarget == OLED_TOF_DATA) {
#if ENABLE_TOF_SENSOR
        static const UnavailableStart kTof = {OLED_TOF_DATA, "unavail.start.tof"};
        (void)oledRunCommandAsync("opentof", unavailableStartDone, &kTof);
#endif
      } else if (unavailableOledTarget == OLED_IMU_ACTIONS) {
#if ENABLE_IMU_SENSOR
        static const UnavailableStart kImu = {OLED_IMU_ACTIONS, "unavail.start.imu"};
        (void)oledRunCommandAsync("openimu", unavailableStartDone, &kImu);
#endif
      } else if (unavailableOledTarget == OLED_APDS_DATA) {
#if ENABLE_APDS_SENSOR
        static const UnavailableStart kApds = {OLED_APDS_DATA, "unavail.start.apds"};
        (void)oledRunCommandAsync("openapds", unavailableStartDone, &kApds);
#endif
      } else if (unavailableOledTarget == OLED_GPS_DATA) {
#if ENABLE_GPS_SENSOR
        static const UnavailableStart kGps = {OLED_GPS_DATA, "unavail.start.gps"};
        (void)oledRunCommandAsync("opengps", unavailableStartDone, &kGps);
#endif
      } else if (unavailableOledTarget == OLED_RTC_DATA) {
#if ENABLE_RTC_SENSOR
        // Start RTC with confirmation
        static auto rtcOpenConfirmedUnavail = [](void* userData) {
          (void)userData;
          static const UnavailableStart kRtc = {OLED_RTC_DATA, "unavail.confirm.rtc"};
          (void)oledRunCommandAsync("openrtc", unavailableStartDone, &kRtc);
        };
        oledConfirmRequest("Open RTC?", nullptr, rtcOpenConfirmedUnavail, nullptr);
#endif
      } else if (unavailableOledTarget == OLED_PRESENCE_DATA) {
#if ENABLE_PRESENCE_SENSOR
        // Start Presence with confirmation
        static auto presenceOpenConfirmedUnavail = [](void* userData) {
          (void)userData;
          static const UnavailableStart kPresence = {OLED_PRESENCE_DATA, "unavail.confirm.presence"};
          (void)oledRunCommandAsync("openpresence", unavailableStartDone, &kPresence);
        };
        oledConfirmRequest("Open Presence?", nullptr, presenceOpenConfirmedUnavail, nullptr);
#endif
      } else if (unavailableOledTarget == OLED_FM_RADIO) {
        static const UnavailableStart kFmRadio = {OLED_FM_RADIO, "unavail.start.fmradio"};
        (void)oledRunCommandAsync("openfmradio", unavailableStartDone, &kFmRadio);
      } else if (unavailableOledTarget == OLED_ESPNOW) {
#if ENABLE_ESPNOW
        if (gSettings.espnowDeviceName.length() == 0) {
          requestOledMode(OLED_ESPNOW, "unavail.start.espnow", false);
          oledEspNowShowNameKeyboard();
        } else {
          (void)oledRunCommandAsync("openespnow", unavailableEspNowDone, nullptr);
        }
#endif
      } else if (unavailableOledTarget == OLED_AUTOMATIONS) {
        // Enable automation system
        (void)oledRunCommandAsync("automation system enable", unavailableAutomationsDone, nullptr);
      } else {
        DEBUG_DISPLAYF("[GAMEPAD_ACTION] No action for unavailable: %s\n", unavailableOledTitle.c_str());
      }
      break;
      
    default:
      DEBUG_DISPLAYF("[GAMEPAD_ACTION] No action defined for mode %d\n", (int)currentOledMode);
      break;
  }
}

/**
 * Process gamepad input for menu/app navigation
 * Call this from updateOledDisplay() when in menu mode
 * Returns true if input was processed
 */
bool processOledInput() {
  oledTouchContext(static_cast<uint32_t>(currentOledMode) + (oledKeyboardIsActive() ? 0x30000u : 0u));
  unsigned long now = millis();
  bool shouldDebug = (now - sLastGamepadDebugTime >= kGamepadDebugInterval);
  
  // Check gamepad enabled/connected - silent exit when disabled (no spam)
  if (!gInputRunning) {
    return false;
  }
  
  InputCache input{};
  const bool snapshotAvailable = inputNavSnapshot(input);
  const bool dataValid = snapshotAvailable && input.dataValid;
  int joyX = input.joyX, joyY = input.joyY;
  uint32_t buttons = inputNavButtons(input);
  uint32_t latchedPresses = input.buttonPressedAccum;

  if (!dataValid) {
    if (shouldDebug) {
      DEBUG_DISPLAYF("[GAMEPAD_MENU] Exit: snapshotAvailable=%d dataValid=%d\n", snapshotAvailable, dataValid);
      sLastGamepadDebugTime = now;
    }
    return false;
  }
  
  // Log current state periodically
  if (shouldDebug) {
    int deltaX = joyX - JOYSTICK_CENTER;
    int deltaY = JOYSTICK_CENTER - joyY;
    DEBUG_DISPLAYF("[GAMEPAD_MENU] joyX=%d joyY=%d dX=%d dY=%d buttons=0x%08lX mode=%d sel=%d\n", joyX, joyY, deltaX, deltaY,
                  (unsigned long)buttons, currentOledMode, oledMenuSelectedIndex);
    sLastGamepadDebugTime = now;
  }
  
  bool inputProcessed = false;
  
  // Joystick navigation (horizontal for menu grid)
  int deltaX = joyX - JOYSTICK_CENTER;
  // Compute deltaY so physical DOWN produces positive values and UP negative
  int deltaY = JOYSTICK_CENTER - joyY;

  // Check if there's any meaningful input
  bool deflectedX = abs(deltaX) > JOYSTICK_DEADZONE;
  bool deflectedY = abs(deltaY) > JOYSTICK_DEADZONE;
  if (sNavHeldAcrossTurn) {
    if (deflectedX || deflectedY) deflectedX = deflectedY = false;  // still the old hold
    else sNavHeldAcrossTurn = false;
  }
  bool hasJoystickInput = deflectedX || deflectedY;
  bool hasButtonChange = (buttons != sLastButtonState) || latchedPresses != 0;
  
  // Reset latch when joystick returns to center
  if (!deflectedX && sWasDeflectedX) {
    sWasDeflectedX = false;
    sLastMoveTimeX = 0;
  }
  if (!deflectedY && sWasDeflectedY) {
    sWasDeflectedY = false;
    sLastMoveTimeY = 0;
  }
  
  // EARLY EXIT: No input at all - skip all computation
  // But NOT when keyboard is active: pattern mode needs center-return events to reset deflection state
  //
  // ANO encoder caveat: rotation alone doesn't deflect the joystick (joyX/Y
  // stay at CENTER) and doesn't change `buttons` either. Without peeking at
  // the encoder's pending-detents cache here, a wheel-only spin would early-
  // exit and never reach the consumer below — detents would pile up forever
  // and only get drained the next time the user pressed a button.
  bool hasEncoderInput = inputHasPendingDetents() || inputTouchPending();
  if (!hasJoystickInput && !hasButtonChange && !sWasDeflectedX && !sWasDeflectedY && !hasEncoderInput) {
    if (!oledKeyboardIsActive()) return false;
  }
  
  // Debounce navigation - don't update sLastButtonState here or edge detection breaks!
  // Skip debounce when keyboard is active: keyboard has its own timing (pattern mode needs continuous polling)
  // GT911 already reports contact edges; mechanical-button debounce only adds lag.
  if (!ENABLE_GT911_TOUCH && now - sLastGamepadNavTime < kGamepadNavDebounce) {
    if (!oledKeyboardIsActive()) return false;
  }
  
  // Initialize sLastButtonState on first valid read AFTER debounce
  if (!sLastButtonStateInitialized) {
    sLastButtonState = buttons;
    sLastButtonStateInitialized = true;
    DEBUG_DISPLAYF("[GAMEPAD_INIT] Initialized lastButtonState=0x%08lX\n", (unsigned long)buttons);
    return false;  // Skip this frame to allow button state to change
  }
  
  // Consume only after all early exits. Short click pulses must remain latched
  // across navigation debounce and the first-read initialization frame.
  if (!inputNavConsume(input)) return false;
  // Pair the latch with the same raw sample so a newly arrived press is
  // delivered once, even if it arrived after the peek above.
  buttons = inputNavButtons(input);
  latchedPresses = input.buttonPressedAccum;

  // Reset auto-repeat state when mode changes to prevent stuck joystick
  static OledMode lastProcessedMode = OLED_OFF;
  if (currentOledMode != lastProcessedMode) {
    sWasDeflectedX = false;
    sWasDeflectedY = false;
    sLastMoveTimeX = 0;
    sLastMoveTimeY = 0;
    lastProcessedMode = currentOledMode;
  }
  
  // Debug button state changes
  if (shouldDebug && buttons != sLastButtonState) {
    DEBUG_DISPLAYF("[GAMEPAD_BUTTONS] buttons=0x%08lX last=0x%08lX changed=0x%08lX\n", (unsigned long)buttons, (unsigned long)sLastButtonState,
                  (unsigned long)(buttons ^ sLastButtonState));
  }
  
  // =========================================================================
  // CENTRALIZED NAVIGATION EVENTS - computed once, used by all handlers
  // =========================================================================
  // Reset navigation events
  gNavEvents = {false, false, false, false, deltaX, deltaY, 0};

#if ENABLE_ANO_ENCODER || ENABLE_GPIO_ENCODER
  // Canonical-signal model: every input device emits ONLY the signals that
  // describe what it physically is. The ANO encoder has two physical input
  // primitives — a quadrature wheel and 5 discrete buttons — and nothing
  // about a joystick. So we emit:
  //
  //   • gNavEvents.wheelDelta — sum of detents consumed this frame (signed).
  //     A separate channel from deltaX/Y so the wheel never has to fake
  //     analog deflection. Mode handlers that want fine-grained wheel
  //     response read this directly; modes that only want "one nav per
  //     event" read the booleans below.
  //
  //   • gNavEvents.up/down/left/right — edge-style "nav happened" bools,
  //     emitted from BOTH wheel sign (up/down) AND dpad press edges, so
  //     existing menu code that only checks booleans keeps working without
  //     change.
  //
  //   • newlyPressed (downstream) — button rising edges from IN/UP/DOWN/
  //     LEFT, SELECT and RIGHT at a RIGHT tap's release, and START from the
  //     RIGHT+IN chord, mapped to logical INPUT_BUTTON_* via
  //     kAnoEncoderMapping. Handlers read these via INPUT_CHECK exactly as
  //     on the gamepad.
  //
  //   • deltaX/deltaY — left untouched (stays at 0 for the ANO because
  //     joyX/joyY are always JOYSTICK_CENTER). Joystick-deflection-aware
  //     modes (pattern keyboard, FM radio tuner) get nothing from the ANO,
  //     which is correct: the wheel isn't a joystick.
  //
  // No mode-awareness here. The keyboard, menus, and any future mode read
  // whichever signals make sense for them; this layer just reports what
  // the hardware did.

  // ---- Wheel ----
  // Drain ALL pending detents in one frame. consumeOneDetent returns one
  // at a time and is cheap; a fast spin produces a single proportional
  // wheelDelta that the consumer can apply in one step instead of dribbling
  // events across OLED ticks (where the OLED's 8 Hz update would cap the
  // effective scroll rate).
  {
    int totalDetents = 0;
    int d;
    while ((d = inputConsumeOneDetent()) != 0) {
      totalDetents += d;
      if (totalDetents > 64 || totalDetents < -64) break;  // safety clamp
    }
    gNavEvents.wheelDelta = totalDetents;

    // Boolean nav events from the wheel's sign (the wheel is the vertical
    // axis) so modes that pre-date wheelDelta still respond. One bool max
    // per frame regardless of detent count; modes that want proportional
    // response read wheelDelta.
    if (totalDetents != 0) {
      if (totalDetents > 0) gNavEvents.down = true;
      else                  gNavEvents.up   = true;
      DEBUG_ANO_ENCODER_VALUESF("[ANO_VAL] wheel    delta=%+d", totalDetents);
    }
  }

#if ENABLE_ANO_ENCODER
  // ---- Dpad ----
  // Edge-detected → boolean nav events. NO deltaX/Y emission: the dpad is a
  // digital input device with no analog magnitude. Modes that want sustained
  // / auto-repeat directional input use the wheel; modes that want a single
  // nav step per press read the booleans here. The press also lands in
  // newlyPressed downstream, where INPUT_CHECK maps it to its logical
  // INPUT_BUTTON_* role (LEFT=B, UP=Y, DOWN=X). RIGHT is no direction: its
  // only edge is SELECT at its release (none after a RIGHT+IN chord), so no
  // right step comes from the ANO.
  {
    uint32_t dpadEdge = latchedPresses & (ANO_BTN_UP | ANO_BTN_DOWN | ANO_BTN_LEFT);
    if (dpadEdge) {
      if (dpadEdge & ANO_BTN_UP)    gNavEvents.up    = true;
      if (dpadEdge & ANO_BTN_DOWN)  gNavEvents.down  = true;
      if (dpadEdge & ANO_BTN_LEFT)  gNavEvents.left  = true;
      DEBUG_ANO_ENCODER_VALUESF("[ANO_VAL] dpad     edge=0x%02lX", (unsigned long)dpadEdge);
    }
  }
#endif // ENABLE_ANO_ENCODER
#else
  // Compute X-axis navigation with auto-repeat
  if (deflectedX) {
    bool shouldMoveX = false;
    if (!sWasDeflectedX) {
      shouldMoveX = true;
      sWasDeflectedX = true;
      sLastMoveTimeX = now;
    } else {
      unsigned long elapsed = now - sLastMoveTimeX;
      unsigned long threshold = (elapsed > kMenuInitialDelayMs) ? kMenuRepeatDelayMs : kMenuInitialDelayMs;
      if (elapsed >= threshold) {
        shouldMoveX = true;
        sLastMoveTimeX = now;
      }
    }
    if (shouldMoveX) {
      if (deltaX > 0) {
        gNavEvents.right = true;
      } else {
        gNavEvents.left = true;
      }
    }
  }
  
  // Compute Y-axis navigation with auto-repeat
  if (deflectedY) {
    bool shouldMoveY = false;
    if (!sWasDeflectedY) {
      shouldMoveY = true;
      sWasDeflectedY = true;
      sLastMoveTimeY = now;
    } else {
      unsigned long elapsed = now - sLastMoveTimeY;
      unsigned long threshold = (elapsed > kMenuInitialDelayMs) ? kMenuRepeatDelayMs : kMenuInitialDelayMs;
      if (elapsed >= threshold) {
        shouldMoveY = true;
        sLastMoveTimeY = now;
      }
    }
    if (shouldMoveY) {
      if (deltaY > 0) {
        gNavEvents.down = true;
      } else {
        gNavEvents.up = true;
      }
    }
  }
#endif  // !ENABLE_ANO_ENCODER (joystick → nav events)
  const auto touch = oledTouchRead();
  gNavEvents.up |= touch.up; gNavEvents.down |= touch.down;
  gNavEvents.left |= touch.left; gNavEvents.right |= touch.right;
  latchedPresses |= touch.buttons;
  // =========================================================================

  {
    uint32_t pressedNow = ~buttons;
    uint32_t pressedLast = ~sLastButtonState;
    uint32_t newlyPressed = (pressedNow & ~pressedLast) | latchedPresses;
    if (oledConfirmIsActive()) {
      if (oledConfirmHandleInput(newlyPressed)) {
        inputProcessed = true;
      }
      if (inputProcessed) {
        sLastGamepadNavTime = now;
      }
      sLastButtonState = buttons;
      return inputProcessed;
    }
  }

  if (currentOledMode == OLED_ESPNOW) {
#if ENABLE_ESPNOW
    // ESP-NOW interface navigation
    uint32_t pressedNow = ~buttons;
    uint32_t pressedLast = ~sLastButtonState;
    uint32_t newlyPressed = (pressedNow & ~pressedLast) | latchedPresses;
    
    if (shouldDebug) {
      DEBUG_DISPLAYF("[ESPNOW_BUTTONS] buttons=0x%08lX pressedNow=0x%08lX pressedLast=0x%08lX newlyPressed=0x%08lX\n", (unsigned long)buttons, (unsigned long)pressedNow, 
                    (unsigned long)pressedLast, (unsigned long)newlyPressed);
      DEBUG_DISPLAYF("[GAMEPAD_LOGICAL] MODE=ESP-NOW newly=0x%08lX A=%d B=%d X=%d Y=%d START=%d\n", (unsigned long)newlyPressed,
                    INPUT_CHECK(newlyPressed, INPUT_BUTTON_A),
                    INPUT_CHECK(newlyPressed, INPUT_BUTTON_B),
                    INPUT_CHECK(newlyPressed, INPUT_BUTTON_X),
                    INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y),
                    INPUT_CHECK(newlyPressed, INPUT_BUTTON_START));
    }
    
    // Check if ESP-NOW needs initialization
    if (!gEspNow || !gEspNow->initialized) {
      // Check if keyboard is active (user is entering device name)
      if (oledKeyboardIsActive()) {
        // Let keyboard handle input
        if (oledKeyboardHandleInput(deltaX, deltaY, newlyPressed)) {
          inputProcessed = true;
        }
        
        // Check if user completed keyboard input
        if (oledKeyboardIsCompleted()) {
          const char* deviceName = oledKeyboardGetText();
          if (deviceName && strlen(deviceName) > 0) {
            BROADCAST_PRINTF("[OLED] Setting ESP-NOW name: %s", deviceName);
            // The name first; espNowFirstRunNameDone opens ESP-NOW once it is set.
            char setnameCmd[48];
            snprintf(setnameCmd, sizeof(setnameCmd), "devicename %s", deviceName);
            (void)oledRunCommandAsync(setnameCmd, espNowFirstRunNameDone, nullptr);
          } else {
            broadcastOutput("[OLED] Device name cannot be empty");
          }
          // Reset at once, so the next pass does not send the name again.
          oledKeyboardReset();
        } else if (oledKeyboardIsCancelled()) {
          oledKeyboardReset();
        }
      } else {
        // Show init prompt, Y button opens keyboard
        DEBUG_DISPLAYF("[ESPNOW_INIT] Checking buttons: newlyPressed=0x%08lX Y_mask=0x%08lX B_mask=0x%08lX\n", (unsigned long)newlyPressed, 
                      (unsigned long)INPUT_MASK(INPUT_BUTTON_Y),
                      (unsigned long)INPUT_MASK(INPUT_BUTTON_B));
        if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
          if (gSettings.espnowDeviceName.length() == 0) {
            DEBUG_DISPLAYF("[ESPNOW_INIT] Y button pressed - opening keyboard");
            oledEspNowShowNameKeyboard();
          } else {
            DEBUG_DISPLAYF("[ESPNOW_INIT] Y button pressed - initializing ESP-NOW (name already set)");
            (void)oledRunCommandAsync("openespnow", espNowInitPromptDone, nullptr);
          }
          inputProcessed = true;
        }
        // B button: Back to menu
        if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
          DEBUG_DISPLAYF("[ESPNOW_INIT] B button pressed - going back");
          oledMenuBack();
          inputProcessed = true;
        }
      }
    } else {
      // ESP-NOW is initialized, let the handler process input
      if (oledEspNowHandleInput(deltaX, deltaY, newlyPressed)) {
        inputProcessed = true;
      }
      // If handler didn't process input and B was pressed, go back to menu
      if (!inputProcessed && INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
        oledMenuBack();
        inputProcessed = true;
      }
    }
#endif
  // OLED_NETWORK_INFO now handled by registered inputFunc (see OLED_Mode_Network.cpp)
  } else if (currentOledMode == OLED_REMOTE) {
#if ENABLE_ESPNOW && ENABLE_BONDED_MODE
    uint32_t pressedNow = ~buttons;
    uint32_t pressedLast = ~sLastButtonState;
    uint32_t newlyPressed = (pressedNow & ~pressedLast) | latchedPresses;
    
    if (bondModeInputHandler(deltaX, deltaY, newlyPressed)) {
      inputProcessed = true;
    }
    if (!inputProcessed && INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      oledMenuBack();
      inputProcessed = true;
    }
#endif
  } else {
    // Any other mode - check for registered custom input handler first
    uint32_t pressedNow = ~buttons;
    uint32_t pressedLast = ~sLastButtonState;
    uint32_t newlyPressed = (pressedNow & ~pressedLast) | latchedPresses;
    
    // Global SELECT button handler - access quick settings from anywhere (only if authenticated)
    // NOTE: Skip if keyboard is active since SELECT toggles keyboard mode, and
    // while a secret form holds input for its command's reply.
    if (!oledKeyboardIsActive() && !oledCommandHoldsInput() &&
        INPUT_CHECK(newlyPressed, INPUT_BUTTON_SELECT)) {
      if (!gSettings.localDisplayRequireAuth || isTransportAuthenticated(SOURCE_LOCAL_DISPLAY)) {
        requestOledMode(OLED_QUICK_SETTINGS, "gamepad.any.quicksettings");
        inputProcessed = true;
      }
    }
    
    // CENTRALIZED KEYBOARD HANDLING
    // When keyboard is active, ALL input goes to keyboard first (including zero-deflection
    // joystick events needed by pattern mode to reset between directions).
    // This prevents every mode from needing to handle keyboard input specially.
    if (oledKeyboardIsActive()) {
      bool kbHandled = oledKeyboardHandleInput(deltaX, deltaY, newlyPressed);
      if (kbHandled) {
        inputProcessed = true;
      }
      // Don't pass input to mode handler - keyboard owns input while active
      // The mode's input handler picks up oledKeyboardIsCompleted()/oledKeyboardIsCancelled()
      // on the next input pass
      sLastButtonState = buttons;
      return inputProcessed;
    }
    
    // Check if this mode has a registered custom input handler
    const OledModeEntry* registeredMode = findOledMode(currentOledMode);
    if (registeredMode && registeredMode->inputFunc) {
#if ENABLE_ANO_ENCODER
      // Mode-dispatch log under ANO (VALUES). Shows exactly what arguments the
      // mode's inputFunc receives — the place where wheel/button events finally
      // become menu navigation. Suppressed when nothing meaningful is happening.
      if (deltaX != 0 || deltaY != 0 || newlyPressed != 0) {
        DEBUG_ANO_ENCODER_VALUESF("[ANO_VAL] dispatch mode=%d dX=%d dY=%d newly=0x%08lX",
                                  (int)currentOledMode, deltaX, deltaY,
                                  (unsigned long)newlyPressed);
      }
#endif
      // Use custom input handler - it returns false if it wants to exit the mode
      bool handlerProcessed = registeredMode->inputFunc(deltaX, deltaY, newlyPressed);
      if (handlerProcessed) {
        inputProcessed = true;
      } else if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
        // Handler returned false and B was pressed - exit to previous mode
        oledMenuBack();
        inputProcessed = true;
      }
    } else {
      // Default behavior: B = back, X = context action
      if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
        oledMenuBack();
        inputProcessed = true;
      } else if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
        // X button = context-sensitive action
        handleOledActionButton();
        inputProcessed = true;
      }
    }
  }
  
  if (inputProcessed) {
    sLastGamepadNavTime = now;
    DEBUG_DISPLAYF("[GAMEPAD_MENU] ACTION! sel=%d mode=%d\n", oledMenuSelectedIndex, currentOledMode);
  }
  
  sLastButtonState = buttons;
  return inputProcessed;
}

/**
 * Try to auto-start gamepad when entering menu mode
 */
void tryAutoStartInputForMenu() {
  DEBUG_DISPLAYF("[GAMEPAD_AUTO] tryAutoStartInputForMenu: enabled=%d connected=%d\n", gInputRunning, gInputConnected);
  if (gInputRunning && gInputConnected) {
    DEBUG_DISPLAYF("[GAMEPAD_AUTO] Already running, skipping");
    return;  // Already running
  }

  bool inFirstTimeSetup = (gFirstTimeSetupState != SETUP_NOT_NEEDED);
  if (!inFirstTimeSetup) {
    // Both input drivers (gamepad and ANO encoder) share one auto-start setting.
    // Resolved through ramflush because this runs on every menu entry and login,
    // long after boot — reading the setting directly would resurrect input that a
    // RAM-flush resume deliberately left off.
    bool autoStart = ramFlushResolve(RF_INPUT, gSettings.inputAutoStart);
    if (!autoStart) {
      return;
    }
#if !ENABLE_GPIO_ENCODER
    if (!gSettings.i2cEnabled) return;
#endif
  }

#if ENABLE_INPUT_DIRECT_START
  // The onboard wheel owns GPIOs and a polling task, with no I2C address or
  // queued I2C device; IMU input has no device of its own either (it asks the
  // queue for the IMU when that is closed). Reuse the same driver start and
  // saved autostart policy.
  inputStartInternal();
#else
  // Boot autostart (processAutoStartSensors) may have queued it already: a
  // start that is admitted and not yet settled is left alone, so it is never
  // asked for twice.
  if (i2cSensorStartOutstanding(I2C_DEVICE_INPUT, 1)) {
    DEBUG_DISPLAYF("[INPUT_AUTO] input start already outstanding");
    return;
  }
  // Admission only: this runs on the main loop, and the command wrapper's
  // reply text lives in cmd_exec's debug buffer.
  SensorStartRefusal why = SensorStartRefusal::None;
  if (!requestSensorStart(I2C_DEVICE_INPUT, "input@menu", &why)) {
    DEBUG_DISPLAYF("[INPUT_AUTO] input not started: %s", sensorStartRefusalText(why));
  }
#endif
}

#else // !ENABLE_OLED_INPUT

// Stubs when no input device is built in
bool processOledInput() { return false; }
void tryAutoStartInputForMenu() {}

#endif // ENABLE_OLED_INPUT

// ============================================================================
// OLED File Browser (128x64 optimized)
// ============================================================================
FileManager* gOledFileManager = nullptr;
bool oledFileBrowserNeedsInit = true;

// FileBrowserPendingAction, FileBrowserRenderData moved to OLED_Mode_FileBrowser.cpp
// initFileBrowser(), prepareFileBrowserData() moved to OLED_Mode_FileBrowser.cpp

// NetworkRenderData moved to OLED_Mode_Network.cpp
// prepareNetworkData(), displayNetworkInfoRendered() moved to OLED_Mode_Network.cpp

// MemoryRenderData moved to OLED_Mode_System.cpp
// displayMemoryStatsRendered() moved to OLED_Mode_System.cpp

// prepareWebStatsData() moved to OLED_Mode_Network.cpp
// displayWebStatsRendered() moved to OLED_Mode_Network.cpp

// prepareSystemStatusData() moved to OLED_Mode_System.cpp
// displaySystemStatusRendered() moved to OLED_Mode_System.cpp

// prepareMeshStatusData() moved to OLED_Mode_Network.cpp
// displayMeshStatusRendered() moved to OLED_Mode_Network.cpp

// displayFileBrowserRendered() moved to OLED_Mode_FileBrowser.cpp
// oledFileBrowserUp/Down/Select/Back() moved to OLED_Mode_FileBrowser.cpp

// ============================================================================
// OLED Command Registry
// ============================================================================

#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
static const char* cmd_oled_landscape(const String& args) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const SettingEntry* entry = findSettingByCmdKey("oledlandscape");
  if (!entry) return "Error: display layout setting unavailable";
  return handleSettingCommand(entry, args);
}
#endif

// oleddump [first-row] [rows]: the display canvas as text, '#' lit and '.'
// dark, one line per pixel row, so a screen can be checked over the console or
// HTTP without anyone looking at it. A reply holds at most 31 rows of 128
// (CMD_RESULT_MAX); the first line says which rows and how to ask for the next.
// Every call takes a fresh frame.
static const char* cmd_oleddump(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  static const char kUsage[] = "Usage: oleddump [first-row] [rows]";
  String args = argsInput;
  args.trim();
  int first = 0, count = 0;
  if (args.length() > 0) {
    const int space = args.indexOf(' ');
    String a = space < 0 ? args : args.substring(0, space);
    String b = space < 0 ? String() : args.substring(space + 1);
    b.trim();
    if (!parseIntArg(a, first) || first < 0) return kUsage;
    if (b.length() > 0 && (!parseIntArg(b, count) || count <= 0)) return kUsage;
  }
  if (!gOledRunning || !oledConnected || !oledDisplay) {
    return "Error: The display is not running. Start it with openoled, then retry.";
  }
  if (!ensureDebugBuffer()) return "Error: Not enough memory for the dump. Retry in a moment.";
  if (!sOledDumpBits) {
    sOledDumpBits = (uint8_t*)ps_alloc(kOledDumpBytes, AllocPolicy::PreferPsram, "oled.dump");
    if (!sOledDumpBits) return "Error: Not enough memory for the dump. Retry in a moment.";
  }
  // Ask the display task for its next committed frame (or take the current
  // one when this already is the display task).
  const uint32_t ticket = sOledDumpWanted.load(std::memory_order_relaxed) + 1;
  sOledDumpWanted.store(ticket, std::memory_order_release);
  if (oledIsOwnerTask()) {
    oledDumpCapture();
  } else {
    oledMarkDirty();
    const uint32_t start = millis();
    while (sOledDumpTaken.load(std::memory_order_acquire) != ticket &&
           (uint32_t)(millis() - start) < 1500) {
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }
  if (sOledDumpTaken.load(std::memory_order_acquire) != ticket) {
    return "Error: No frame reached the display within 1.5 s. Retry in a moment.";
  }
  const int w = sOledDumpW, h = sOledDumpH;
  if (first >= h) return "Error: first-row is past the last row of the display.";
  char* out = getDebugBuffer();
  const size_t cap = GLOBAL_DEBUG_BUFFER_SIZE < CMD_RESULT_MAX ? GLOBAL_DEBUG_BUFFER_SIZE : CMD_RESULT_MAX;
  const int fitRows = (int)((cap - 1 - 64) / (size_t)(w + 1));  // 64: room for the first line
  int rows = h - first;
  if (rows > fitRows) rows = fitRows;
  if (count > 0 && count < rows) rows = count;
  const int last = first + rows - 1;
  int n;
  if (last + 1 < h) {
    n = snprintf(out, 64, "oleddump %dx%d rows %d-%d (next: oleddump %d)\n", w, h, first, last, last + 1);
  } else {
    n = snprintf(out, 64, "oleddump %dx%d rows %d-%d\n", w, h, first, last);
  }
  if (n < 0 || n >= 64) n = 0;
  size_t pos = (size_t)n;
  for (int y = first; y <= last; ++y) {
    for (int x = 0; x < w; ++x) {
      const size_t bit = (size_t)y * (size_t)w + (size_t)x;
      out[pos++] = (sOledDumpBits[bit >> 3] & (1u << (bit & 7))) ? '#' : '.';
    }
    out[pos++] = '\n';
  }
  if (pos > 0) --pos;  // no trailing newline
  out[pos] = '\0';
  return out;
}

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
const CommandEntry oledCommands[] = {
  { "oledcameraread", "Read the local camera preview state (JSON)", false, cmd_oledcameraread },
#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
  { "oledlandscape", "Landscape UI with right-side controls: [0|1]", true, cmd_oled_landscape, "Usage: oledlandscape [0|1]" },
#endif
  { "openoled", "Start OLED display.", true, cmd_oledstart },
  { "closeoled", "Stop OLED display.", true, cmd_oledstop },
  { "oledmode", "Set display mode: <mode>", true, cmd_oledmode,
    "Usage: oledmode <menu|status|sensordata|sensorlist|thermal|camera|network|mesh|text|logo|anim|imuactions|gps|fmradio|mic|files|logging|automations|espnow|tof|apds|power|led|gamepad|bluetooth|r1health|remote|memory|perf|i2cdiag|users|transcription|web|webstatus|rtc|presence|notifs|map|login|settings|off>\n"
    "Example: oledmode memory\n"
    "Example: oledmode off" },
  { "oledtext", "Set custom text: <message>", true, cmd_oledtext, "Usage: oledtext <message>" },
  { "oledanim", "Select animation: <name> or fps <1-60>", true, cmd_oledanim,
    "Usage: oledanim <name>\n"
    "       oledanim fps <1-60>" },
  { "oledclear", "Clear OLED display.", true, cmd_oledclear },
  { "oledstatus", "Show OLED status. (add 'json' for JSON output)", false, cmd_oledstatus },
  { "oleddefaultmode", "OLED default mode: <logo|status|sensors|thermal|network|mesh|off>", true, cmd_oled_defaultmode, "Usage: oleddefaultmode <logo|status|sensors|thermal|network|mesh|off>" },
  { "oledupdateinterval", "Display update interval (ms): <10-1000>", true, cmd_oled_updateinterval, "Usage: oledupdateinterval <10..1000>" },
  { "oledbrightness", "Display brightness: <0-255>", true, cmd_oled_brightness, "Usage: oledbrightness <0..255>" },
  { "oledrotation", "Display rotation in degrees: [0|90|180|270] (90/270: portrait, SSD1306 OLED only)", true, cmd_oled_rotation, "Usage: oledrotation [0|90|180|270]" },
  { "oledthermalscale", "Thermal image scale: <1.0-10.0>", true, cmd_oled_thermalscale, "Usage: oledthermalscale <1.0..10.0>" },
  { "oleddump", "Display canvas as text ('#' lit, '.' dark): [first-row] [rows]", true, cmd_oleddump,
    "Usage: oleddump [first-row] [rows]\n"
    "Example: oleddump 0 10   (the header bar)\n"
    "A reply holds up to 31 rows; its first line names the next first-row." },
};

const size_t oledCommandsCount = sizeof(oledCommands) / sizeof(oledCommands[0]);

// Registration handled by kCommandModules[] in System_Utils.cpp

// OLED Settings Module moved to OLED_Settings.cpp

#else  // !ENABLE_OLED_DISPLAY

// The OLED is not in this build. The command registry keeps its row for the
// display commands, with an empty table behind it.
const CommandEntry oledCommands[] = {};
const size_t oledCommandsCount = 0;

#endif // ENABLE_OLED_DISPLAY

// =============================================================================
// OLED WRAPPER FUNCTIONS - Always compiled, safe to call without guards
// =============================================================================

void oledSetBootProgress(int percent, const char* label) {
#if ENABLE_OLED_DISPLAY
  bootProgressPercent = percent;
  bootProgressLabel = label;
  if (gOledRunning && oledConnected) {
    updateOledDisplay();
  }
#endif
}

void oledUpdate() {
#if ENABLE_OLED_DISPLAY
  oledBindOwnerTask();
  if (!oledIsOwnerTask()) {
    oledMarkDirty();
    return;
  }
  // Apply even while the panel is stopped/disconnected so credentials,
  // callbacks, and back-stack state cannot survive until a later wake.
  oledApplyPendingSessionBoundary();
  // Posted display commands drain on every pass, panel running or not.
  oledApplyPendingOwnerRequests();
  // So does the OLED command in flight: a reply, a full queue's retry or the
  // 60 s limit never waits for the panel to come back.
  oledDeliverCommandReply();
  oledValueScrollPump();  // a value-scroll row's newest value, once the slot is free
  prepareCameraPreviewData();
  if (gOledRunning && oledConnected) {
#if ENABLE_ESPNOW
    oledEspNowPollPairRequest();   // pop the accept/reject dialog on an incoming pair request
#endif
#if ENABLE_BLUETOOTH
    oledBluetoothLinkWatch();      // redraw when a glasses/ring/phone link changes
#endif
    oledKeyboardDictationTick();   // service KEYBOARD_MODE_MIC (no-op otherwise)
    updateOledDisplay();
  }
#endif
}

void oledEarlyInit() {
#if ENABLE_OLED_DISPLAY
  // Boot/setup calls this on the Arduino main loop before command transports
  // can drive the OLED. Bind the one task allowed to own mutable UI state.
  oledBindOwnerTask();
  earlyOledInit();
  printRegisteredOledModes();
#endif
}

void applyOledBrightness() {
#if ENABLE_OLED_DISPLAY
  if (oledConnected && gOledRunning) {
    if (gSettings.oledBrightness >= 0 && gSettings.oledBrightness <= 255) {
      displaySetBrightness(gSettings.oledBrightness);
    }
  }
#endif
}

// Apply oledRotation live by re-rotating the active display.
//
// This only REQUESTS the rotation: the render task applies it at the top of the
// next frame (see sOledRotationPending in updateOledDisplay). Callers are on
// other tasks — cmd_exec for `oledrotation` and the on-device settings editor,
// the sleep-resume path — and both setRotation() and the framebuffer belong to
// the render task.
//
// It used to rotate, clearDisplay() and flush right here. That blanked the
// panel from the calling task and then marked nothing dirty, so the render loop
// had no reason to repaint: the screen stayed BLACK until some unrelated event
// (a joystick nudge bumping the input activity sequence, a sensor status change, a live
// page's timed dirty) happened to wake it. On a static page — menu, logo,
// settings list — that meant "flip does nothing but turn the screen off".
void applyOledRotation() {
#if ENABLE_OLED_DISPLAY
  if (!oledConnected || !gOledRunning || !gDisplay) return;
  sOledRotationPending = true;
  oledMarkDirty();   // without this the request would sit unapplied — see above
#endif
}

void oledApplySettings() {
#if ENABLE_OLED_DISPLAY
  if (oledConnected && gOledRunning) {
    applyOledBrightness();
    applyOledRotation();
    DEBUG_SYSTEMF("OLED settings applied");
  }
#endif
}

// Local-display (OLED) session idle-logout. Same per-transport policy as
// web/serial/BLE, keyed on PHYSICAL input only: the input activity sequence is a monotonic
// counter advanced solely by the gamepad/ANO input devices (the same signal
// power-save uses), so CLI/web/ESP-NOW commands never refresh the OLED session
// — a network-busy box still locks its own screen. Deliberately independent of
// display-sleep: this revokes the login, it does not blank pixels, and it keeps
// running while the panel is asleep so an idle session still expires in the dark.
void localDisplaySessionTick() {
#if ENABLE_OLED_DISPLAY

  static uint32_t lastSeenSeq = 0;
  static bool inited = false;
  uint32_t seq = lastSeenSeq;
  inputActivitySequence(seq, 5);
  if (!inited) { inited = true; lastSeenSeq = seq; }

  if (!gLocalDisplayAuthed) {        // no local session → nothing to age
    lastSeenSeq = seq;
    return;
  }

  if (seq != lastSeenSeq) {          // real physical input → refresh idle clock
    lastSeenSeq = seq;
    gLocalDisplayLastInteractionMs.store(sessionStampNow(),
                                          std::memory_order_release);
    return;
  }

  if (sessionIdleExpired(
          SOURCE_LOCAL_DISPLAY,
          gLocalDisplayLastInteractionMs.load(std::memory_order_acquire))) {
    // Clears gLocalDisplayAuthed/User and forces the OLED_LOGIN screen via
    // oledNotifyLocalDisplayAuthChanged() (or the auth guard on next render if
    // the panel is currently asleep).
    logoutTransport(SOURCE_LOCAL_DISPLAY);
    broadcastOutput("[display] Signed out due to inactivity. Please log in again.");
  }
#endif
}

#if ENABLE_OLED_DISPLAY
static void oledResetLocalDisplaySessionTransients() {
  // Drop action callbacks before clearing their backing buffers. These
  // callbacks were admitted by the previous identity and must never execute
  // after a remote/local replacement, even if the new user presses A.
  oledConfirmResetForSessionBoundary();
  oledToastClear();
  oledValueScrollSessionBoundary();  // no waiting scroll value reaches the new identity

  // A dictation armed by the departing identity must not keep recording, and
  // its transcript must never land in the new identity's field. Discards the
  // WAV as well — the words in it belong to whoever spoke them.
  dictationResetForSessionBoundary();

  // Every keyboard-backed mode keeps a small owner-specific state machine in
  // addition to the shared keyboard buffer. Reset both layers so a stale
  // `active` flag cannot resurrect text after the new identity revisits it.
  oledAuthModeResetSessionState();
  oledChangePasswordModeResetSessionState();
  oledCliInputResetSessionState();
  oledSetPatternModeResetSessionState();
  oledNetworkModeResetSessionState();
  oledUserManagerModeResetSessionState();
  oledFileBrowserResetSessionState();
#if ENABLE_AUTOMATION
  oledAutomationsModeResetSessionState();
#endif
#if ENABLE_MAPS
  oledMapResetSessionState();
#endif
#if ENABLE_ESPNOW
  oledEspNowResetSessionState();
#endif
  oledKeyboardReset();

  // Navigation and console history are identity-owned too. Do this even when
  // the panel is asleep/disconnected; otherwise waking it could revive an old
  // back-stack or old command result without another auth callback.
  clearOledModeStack();
  oledCliViewerResetSessionState();  // owned Reader copy and anchors leave with the identity
  oledTextFieldReset();              // no scrolling label carries over either
  gOledConsole.clear();
}

static void oledBindOwnerTask() {
  TaskHandle_t expected = nullptr;
  const TaskHandle_t current = xTaskGetCurrentTaskHandle();
  (void)sOledOwnerTask.compare_exchange_strong(
      expected, current, std::memory_order_release,
      std::memory_order_acquire);
}

static bool oledIsOwnerTask() {
  const TaskHandle_t owner =
      sOledOwnerTask.load(std::memory_order_acquire);
  // During the single-threaded early boot, a few progress paths can reach the
  // renderer before oledEarlyInit() has bound the owner. Claim it once there;
  // after binding, foreign tasks only mark the next main-loop frame dirty.
  if (owner == nullptr) {
    oledBindOwnerTask();
    return sOledOwnerTask.load(std::memory_order_acquire) ==
           xTaskGetCurrentTaskHandle();
  }
  return owner == xTaskGetCurrentTaskHandle();
}

static bool oledSessionBoundaryPending() {
  return !sOledSessionMirrorInitialized ||
         sOledSessionBoundaryRequested.load(std::memory_order_acquire) !=
             sOledSessionBoundaryApplied;
}

static void oledApplyPendingSessionBoundary() {
  if (!oledIsOwnerTask()) return;

  for (;;) {
    const uint32_t requested =
        sOledSessionBoundaryRequested.load(std::memory_order_acquire);
    if (sOledSessionMirrorInitialized &&
        requested == sOledSessionBoundaryApplied) return;

    // The authority publisher takes the display lifecycle writer before it
    // bumps `requested`. Acquire that same writer even for epoch-zero logout:
    // this snapshots one stable authority generation and holds subsequent
    // replacements out while the OLED owner wipes the previous UI identity.
    String sessionUser;
    bool sessionAuthed = false;
    const TransportSessionEpoch sessionEpoch =
        localDisplayTransportSessionBeginUiSync(sessionUser, sessionAuthed);

    const bool hadUiIdentity = sOledSessionMirrorInitialized;
    secureClearString(gLocalDisplayUser);
    gLocalDisplayUser = sessionAuthed ? sessionUser : String();
    gLocalDisplayAuthed = sessionAuthed;
    // The role belongs to the identity just replaced; the next query resolves
    // the new one after the lifecycle writer is released.
    sOledSessionRole = OledSessionRole{};
    sOledUiSessionEpoch = sessionEpoch;
    sOledUiSessionAuthed = sessionAuthed;
    secureClearString(sessionUser);
    sOledSessionBoundaryApplied = requested;
    sOledSessionMirrorInitialized = true;
    localDisplayTransportSessionEndUiSync();

    // The first owner-side snapshot establishes the mirror; it is not a user
    // replacement. Every later notification (including auth-policy rotation)
    // is a hard identity boundary and discards all prior-session UI state.
    if (hadUiIdentity || requested != 0) {
      resetOledTranscription();
      resetOledCameraPreview();
      oledResetLocalDisplaySessionTransients();

      if (shouldBlockForDisplayAuth()) {
        if (currentOledMode != OLED_LOGIN) {
          requestOledMode(OLED_LOGIN, "auth.guard.notify", false);
        }
      } else {
        if (currentOledMode != OLED_MENU) {
          requestOledMode(OLED_MENU, "auth.notify.identity_changed", false);
        }
        resetOledMenu();
        if (gOledRunning && oledConnected) tryAutoStartInputForMenu();
      }
#if ENABLE_OLED_INPUT
      // Prevent the login-confirm A press from being interpreted as a
      // menu-select on the replacement identity's first frame.
      sLastButtonStateInitialized = false;
      sHelperPressedAccum = 0;
      sLastButtonState = 0xFFFFFFFF;
#endif
      oledMarkDirty();
    }

    // If another auth transition arrived during teardown, loop and apply its
    // UI mirror/reset too. The lifecycle writer is deliberately released
    // before requestOledMode()/role checks above: those can take FsLock, while
    // credential publication uses the opposite FS -> display-writer order.
    // The caller performs this whole loop before admitting input or rendering.
  }
}
#endif

void oledNotifyLocalDisplayAuthChanged() {
#if ENABLE_OLED_DISPLAY
  // Session authority has already been cut over synchronously by System_User.
  // Only schedule its UI consequences here: this callback commonly runs on
  // cmd_exec, while all mutable OLED state belongs to the main render loop.
  sOledSessionBoundaryRequested.fetch_add(1, std::memory_order_release);
  oledMarkDirty();
#endif
}

// ============================================================================
// `phone pair new` code screen (phone link v2)
// ============================================================================
// The code is drawn only by OLED_Mode_Bluetooth.cpp's code screen, read there
// from the pipe owner; it never goes through a command result, a toast or the
// OLED console. The command posts the screen from cmd_exec.

bool oledPhonePairCodeSinkReady() {
#if ENABLE_OLED_DISPLAY && ENABLE_BLUETOOTH && ENABLE_BLE_PHONE_PIPE
  const CommandContext* ctx = static_cast<const CommandContext*>(currentCommandContext());
  return oledConnected && gOledRunning && ctx && ctx->origin == ORIGIN_LOCAL_DISPLAY &&
         ctx->auth.transport == SOURCE_LOCAL_DISPLAY && !ctx->validateOnly &&
         transportSessionEpochIsLive(SOURCE_LOCAL_DISPLAY, ctx->transportSessionEpoch);
#else
  return false;
#endif
}

bool oledShowPhonePairCode() {
#if ENABLE_OLED_DISPLAY && ENABLE_BLUETOOTH && ENABLE_BLE_PHONE_PIPE
  if (!oledConnected || !gOledRunning) return false;
  requestOledMode(OLED_BLUETOOTH_PHONE_CODE, "phone.pair.new");
  return true;
#else
  return false;
#endif
}

// ============================================================================
// Display Power Control (abstracted from SSD1306-specific commands)
// ============================================================================

void oledDisplayOff() {
#if ENABLE_OLED_DISPLAY
  if (oledConnected) displaySetPower(false);
#endif
}

void oledPrepareForSleep() {
#if ENABLE_OLED_DISPLAY
  displayPrepareForSleep();
#endif
}

void oledResumeFromSleep() {
  inputTouchDiscard();
#if ENABLE_OLED_DISPLAY
  const bool wasRunning = oledConnected && gOledRunning;
  const bool restored = displayResumeFromSleep();
  if (!wasRunning) return;
  if (!restored) {
    // The UI gives the panel up here, so the HAL drops its pending resume with
    // it: otherwise the next idle cycle would skip the rail cut and a later
    // wake would light a screen nothing renders to. The canvas and the
    // post-power-cycle init flag stay for openoled.
    displayStop();
    oledConnected = false;
    gOledRunning = false;
    ERROR_SYSTEMF("[OLED] Display could not resume; use openoled to retry");
    return;
  }
  applyOledRotation();
  applyOledBrightness();
  oledMarkDirty();
  // The existing owner-task guard schedules rendering when called by cmd_exec.
  updateOledDisplay();
#endif
}

void oledDisplayOn() {
#if ENABLE_OLED_DISPLAY
  if (oledConnected) displaySetPower(true);
#endif
}

void oledShowSleepScreen(int seconds) {
#if ENABLE_OLED_DISPLAY
  if (oledDisplay && oledConnected) {
    OLED_TRANSACTION(
      oledDisplay->clearDisplay();
      oledDisplay->setTextSize(1);
      oledDisplay->setCursor(0, 16);
      oledDisplay->println("  Sleeping...");
      oledDisplay->println();
      oledDisplay->printf("  Waking in %ds", seconds);
      oledDisplay->display();
    );
  }
#endif
}
