/**
 * @file oled_first_time_setup.cpp
 * @brief OLED-based UI for first-time device setup
 * 
 * Provides interactive setup screens using OLED display and gamepad/joystick input.
 * Falls back to serial console if OLED is not available.
 */

#include "OLED_FirstTimeSetup.h"

#if ENABLE_OLED_DISPLAY

#include <Adafruit_SSD1306.h>

#include "OLED_Display.h"
#include "OLED_Footer.h"
#include "OLED_Utils.h"
#include "OLED_TextField.h"
#include "System_BuildConfig.h"
#include "System_Debug.h"
#include "System_I2C.h"
#include "System_SetupWizard.h"
#include "System_Utils.h"

// OLED_I2C_ADDRESS and OLED_TRANSACTION defined in OLED_Display.h

#include "i2csensor_seesaw.h"  // For JOYSTICK_DEADZONE

#if ENABLE_WIFI
#include <esp_attr.h>
#include "System_WiFi.h"
#endif

// Draw FTS footer at the standard position (matching drawOledFooter in the normal program)
static void drawFtsFooter(const char* text) {
  const int footerY = OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT;
  oledDisplay->drawFastHLine(0, footerY, SCREEN_WIDTH, SSD1306_WHITE);
  oledDisplay->setCursor(0, footerY + 2);
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(SSD1306_WHITE);
  oledDisplay->print(text);
}

// ============================================================================
// Helper Functions
// ============================================================================

/**
 * Check if OLED is available for interactive input
 */
static bool isOledAvailable() {
  return oledDisplay && oledConnected && gOledRunning;
}

/**
 * Wait for any button press and return which button was pressed
 */
static uint32_t waitForButtonPress() {
  uint32_t pressed = 0;
  while (pressed == 0) {
    if (gWizardOwnsSerial) {
      if (isWizardCancelRequested()) return 0;
      if (Serial.available() && wizardHandleCancelInput(Serial.readStringUntil('\n'))) return 0;
    }
    updateInputState();
    pressed = getNewlyPressedButtons();
    if (gWizardOwnsSerial && pressed) noteWizardInputActivity();
    delay(10);
  }
  return pressed;
}

/**
 * Wait for the Wi-Fi picker's retry-or-skip decision. The serial prompt beside
 * the picker advertises 'rescan' and 'skip', so those words map onto the same
 * buttons the display shows: A retries, B skips. Returns 0 when the wizard was
 * cancelled (timeout or 'cancel'), which callers treat as skip.
 */
static uint32_t waitForRetryOrSkip() {
  for (;;) {
    if (gWizardOwnsSerial) {
      if (isWizardCancelRequested()) return 0;
      if (Serial.available()) {
        String line = Serial.readStringUntil('\n');
        if (wizardHandleCancelInput(line)) return 0;
        line.trim();
        if (line.equalsIgnoreCase("skip")) return INPUT_MASK(INPUT_BUTTON_B);
        if (line.length() > 0) return INPUT_MASK(INPUT_BUTTON_A);  // 'rescan', 'retry' or anything else
      }
    }
    updateInputState();
    const uint32_t pressed = getNewlyPressedButtons();
    if (pressed) {
      if (gWizardOwnsSerial) noteWizardInputActivity();
      return pressed;
    }
    delay(10);
  }
}

// ============================================================================
// OLED Text Input (with Virtual Keyboard)
// ============================================================================

String getOledTextInput(const char* prompt, bool isPassword,
                        const char* initialText, int maxLength,
                        bool* wasCancelled, bool canSkip) {
  // Initialize output parameter
  if (wasCancelled) *wasCancelled = false;
  
  // Fallback to serial if OLED not available
  if (!isOledAvailable()) {
    // This line is the only prompt a no-panel board prints, so it names the
    // Back word wherever the caller can take one.
    Serial.print(prompt);
    Serial.print(wasCancelled ? " ('b' to go back) " : ": ");
    String input = waitForSerialInputBlocking();
    if (gWizardOwnsSerial && !isPassword && wizardHandleCancelInput(input)) {
      if (wasCancelled) *wasCancelled = true;
      return "";
    }
    if (wasCancelled && (input.equalsIgnoreCase("b") || input.equalsIgnoreCase("back"))) {
      *wasCancelled = true;
      return "";
    }
    return input;
  }

  // Initialize keyboard
  oledKeyboardInit(
      prompt, initialText, maxLength,
      isPassword ? OledKeyboardDictationPolicy::DENY
                 : OledKeyboardDictationPolicy::ALLOW_PLAINTEXT,
      isPassword);

  // Also echo prompt to serial so users monitoring via terminal know to type here
  // A masked prompt never reads 'n' as skip: there it is the password.
  const bool skipWord = canSkip && !isPassword;
  Serial.print(prompt);
  if (skipWord) {
    Serial.println(" (type here, 'n' to skip, or use OLED keyboard):");
  } else {
    Serial.println(" (type here or use OLED keyboard):");
  }
  
  // Distinguish whole-wizard cancellation from Back within this field.
  bool wizardCancelled = false;

  while (oledKeyboardIsActive()) {
    if (gWizardOwnsSerial && isWizardCancelRequested()) {
      wizardCancelled = true;
      oledKeyboardComplete();
      break;
    }
    // Check for serial input first (non-blocking)
    if (Serial.available()) {
      String serialInput = Serial.readStringUntil('\n');
      // Masked prompts take the text literally (see wizardHandleCancelInput);
      // it still counts as activity for the idle timeout.
      if (gWizardOwnsSerial && isPassword) noteWizardInputActivity();
      else if (gWizardOwnsSerial && wizardHandleCancelInput(serialInput)) {
        wizardCancelled = true;
        oledKeyboardComplete();
        break;
      }
      serialInput.trim();
      // 'n' = skip this field (leave blank) — only if skipping is allowed
      if (skipWord && serialInput.equalsIgnoreCase("n")) serialInput = "";
      // 'b' = cancel (if caller supports wasCancelled)
      if (serialInput.equalsIgnoreCase("b") || serialInput.equalsIgnoreCase("back")) {
        gOledKeyboardState.textLength = 0;
        gOledKeyboardState.text[0] = '\0';
        oledKeyboardComplete();
        if (wasCancelled) *wasCancelled = true;
        break;
      }
      strncpy(gOledKeyboardState.text, serialInput.c_str(), OLED_KEYBOARD_MAX_LENGTH);
      gOledKeyboardState.textLength = min((int)serialInput.length(), OLED_KEYBOARD_MAX_LENGTH);
      gOledKeyboardState.text[gOledKeyboardState.textLength] = '\0';
      oledKeyboardComplete();
      if (serialInput.length() > 0 && !isPassword) broadcastOutput(serialInput);
      break;
    }
    
    // Only update display and handle input if keyboard is still active
    if (!oledKeyboardIsActive()) {
      break;
    }
    
    // Clear display and render (wrapped in I2C transaction)
    OLED_TRANSACTION(
      oledDisplay->clearDisplay();
      
      // A password prompt opened the keyboard masked; it draws the '*'.
      oledKeyboardDisplay(oledDisplay);
      
      // Draw keyboard footer matching main keyboard style
      {
        const int ftrY = OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT;
        oledDisplay->drawFastHLine(0, ftrY, SCREEN_WIDTH, SSD1306_WHITE);
        oledDisplay->setTextSize(1);
        oledDisplay->setTextColor(SSD1306_WHITE);
        oledDisplay->setCursor(0, ftrY + 2);
        oledDisplay->print("A:Sel Y:Del B:");
        oledDrawBackArrowIcon(oledDisplay, ftrY + 2);
#if ENABLE_GPIO_ENCODER || ENABLE_IMU_INPUT
        oledDisplay->print(" X:OK");
#else
        oledDisplay->print(" S:OK");
#endif
      }
      
      oledDisplay->display();
    );
    
    // Handle input
    updateInputState();
    int deltaX, deltaY;
    getJoystickDelta(deltaX, deltaY);
    uint32_t newlyPressed = getNewlyPressedButtons();
    if (gWizardOwnsSerial && (newlyPressed || gNavEvents.wheelDelta ||
        gNavEvents.up || gNavEvents.down || gNavEvents.left || gNavEvents.right ||
        abs(deltaX) > JOYSTICK_DEADZONE || abs(deltaY) > JOYSTICK_DEADZONE)) {
      noteWizardInputActivity();
    }

    oledKeyboardHandleInput(deltaX, deltaY, newlyPressed);
    
    delay(50);
  }
  
  // Clear the display after keyboard exits
  OLED_TRANSACTION(
    oledDisplay->clearDisplay();
    oledDisplay->display();
  );
  
  // Check if cancelled
  if (wizardCancelled || oledKeyboardIsCancelled()) {
    if (wasCancelled) *wasCancelled = true;
    oledKeyboardReset();
    return "";
  }
  
  // Get result
  String result = String(oledKeyboardGetText());
  oledKeyboardReset();
  
  return result;
}

// ============================================================================
// OLED Yes/No Prompt
// ============================================================================

bool getOledYesNoPrompt(const char* prompt, bool defaultYes) {
  // Fallback to serial if OLED not available
  if (!isOledAvailable()) {
    Serial.print(prompt);
    Serial.print(" (y/n) [default: ");
    Serial.print(defaultYes ? "y" : "n");
    Serial.print("]: ");
    
    String response = waitForSerialInputBlocking();
    response.trim();
    response.toLowerCase();
    
    if (response.length() == 0) {
      return defaultYes;
    }
    return (response == "y" || response == "yes");
  }

  // OLED UI
  int selection = defaultYes ? 0 : 1;  // 0 = Yes, 1 = No
  bool confirmed = false;
  
  while (!confirmed) {
    // Render Yes/No dialog (wrapped in I2C transaction)
    OLED_TRANSACTION(
      oledDisplay->clearDisplay();
      oledDisplay->setTextSize(1);
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      
      // Portrait wraps at its own row width and puts the options above its
      // footer, which leaves more prompt lines.
      const int wrapCols = oledCols();
      const int optionY = oledPortrait() ? OLED_HEADER_HEIGHT + OLED_CONTENT_HEIGHT - 18 : 35;
      const int promptEndY = optionY - 5;

      // Draw prompt - handle explicit \n newlines first, then word wrap each line
      oledDisplay->setCursor(0, 0);
      String promptStr = String(prompt);
      int lineY = 0;
      int lineStart = 0;
      
      while (lineStart < (int)promptStr.length() && lineY < promptEndY) {
        // Find next newline or end of string
        int nlIdx = promptStr.indexOf('\n', lineStart);
        int lineEnd = (nlIdx >= 0) ? nlIdx : promptStr.length();
        String segment = promptStr.substring(lineStart, lineEnd);
        
        // Word-wrap this segment if needed (size-1 cells per row)
        int segStart = 0;
        while (segStart < (int)segment.length() && lineY < promptEndY) {
          int segEnd = segStart + wrapCols;
          if (segEnd > (int)segment.length()) segEnd = segment.length();
          
          // Try to break at space if not at end
          if (segEnd < (int)segment.length()) {
            int spaceIdx = segment.lastIndexOf(' ', segEnd);
            if (spaceIdx > segStart) segEnd = spaceIdx;
          }
          
          oledDisplay->setCursor(0, lineY);
          oledDisplay->print(segment.substring(segStart, segEnd));
          lineY += 10;
          segStart = segEnd;
          if (segStart < (int)segment.length() && segment.charAt(segStart) == ' ') segStart++;
        }
        
        lineStart = lineEnd + 1;  // Skip past the newline
      }
      
      // Draw options (two 40 px boxes on the 128 px row; narrower on the 64 px portrait row)
      const bool tall = oledPortrait();
      const int optW = tall ? 28 : 40;  // (separate statements: inside OLED_TRANSACTION)
      const int yesX = tall ? 2 : 10;
      const int noX = tall ? 34 : 70;
      
      // Yes option
      if (selection == 0) {
        oledDisplay->fillRect(yesX, optionY - 2, optW, 12, DISPLAY_COLOR_WHITE);
        oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
      } else {
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      }
      oledDisplay->setCursor(yesX + (tall ? 6 : 10), optionY);
      oledDisplay->print("Yes");
      
      // No option
      if (selection == 1) {
        oledDisplay->fillRect(noX, optionY - 2, optW, 12, DISPLAY_COLOR_WHITE);
        oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
      } else {
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      }
      oledDisplay->setCursor(noX + (tall ? 8 : 12), optionY);
      oledDisplay->print("No");
      
      // Footer at standard position
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
#if ENABLE_GPIO_ENCODER
      drawFtsFooter("Wheel:Move A:OK");
#else
      drawFtsFooter("L/R:Move A:OK");
#endif
      
      oledDisplay->display();
    );
    
    // Check for serial input first (non-blocking)
    if (Serial.available()) {
      String serialInput = Serial.readStringUntil('\n');
      serialInput.trim();
      serialInput.toLowerCase();
      if (serialInput.startsWith("y")) {
        broadcastOutput("yes");
        return true;
      } else if (serialInput.startsWith("n")) {
        broadcastOutput("no");
        return false;
      }
    }
    
    // Handle input
    updateInputState();
    int deltaX, deltaY;
    getJoystickDelta(deltaX, deltaY);
    uint32_t newlyPressed = getNewlyPressedButtons();
    
    // Left/Right to change selection
    if (deltaX < -JOYSTICK_DEADZONE || gNavEvents.wheelDelta < 0 || gNavEvents.left) {
      selection = 0;  // Yes
      delay(200);
    } else if (deltaX > JOYSTICK_DEADZONE || gNavEvents.wheelDelta > 0 || gNavEvents.right) {
      selection = 1;  // No
      delay(200);
    }
    
    // A button to confirm
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
      confirmed = true;
    }
    
    delay(50);
  }
  
  return (selection == 0);
}

// ============================================================================
// OLED WiFi Selection
// ============================================================================

#if ENABLE_WIFI
// The setup picker can wait indefinitely for a person. Keep only copied SSID
// metadata in PSRAM during that wait; Arduino/IDF scan-result storage is owned
// and released by wifiScanForEach before any input loop starts.
static constexpr int kFtsWifiMenuMax = 20;
static constexpr int kFtsWifiMenuNamedMax = kFtsWifiMenuMax - 3;
// Retain exactly the named entries the OLED can display. Additional APs are
// counted and can still be joined by typing the exact SSID; they do not consume
// a hidden, non-discoverable numeric slot.
static constexpr uint16_t kFtsWifiScanCacheMax =
    kFtsWifiMenuNamedMax;

struct FtsWifiScanEntry {
  char ssid[33];
  int8_t rssi;
};

EXT_RAM_BSS_ATTR static FtsWifiScanEntry
    sFtsWifiScanEntries[kFtsWifiScanCacheMax];
EXT_RAM_BSS_ATTR static char
    sFtsWifiMenuLabels[kFtsWifiMenuMax][40];
static uint16_t sFtsWifiStoredCount = 0;

static void clearFtsWifiScanCache() {
  memset(sFtsWifiScanEntries, 0, sizeof(sFtsWifiScanEntries));
  memset(sFtsWifiMenuLabels, 0, sizeof(sFtsWifiMenuLabels));
  sFtsWifiStoredCount = 0;
}

struct FtsWifiScanContext {
  uint16_t named = 0;
  uint16_t hidden = 0;
};

static bool cacheFtsWifiScanRecord(const WifiScanRecord& record,
                                   uint16_t /*index*/, uint16_t /*total*/,
                                   void* opaque) {
  FtsWifiScanContext* context =
      static_cast<FtsWifiScanContext*>(opaque);
  if (record.ssid[0] == '\0') {
    ++context->hidden;
    return true;
  }

  ++context->named;
  if (sFtsWifiStoredCount < kFtsWifiScanCacheMax) {
    FtsWifiScanEntry& entry = sFtsWifiScanEntries[sFtsWifiStoredCount++];
    memcpy(entry.ssid, record.ssid, sizeof(entry.ssid));
    entry.ssid[32] = '\0';
    entry.rssi = record.rssi;
  }
  return true;  // keep counting named/hidden APs even after the copy cap
}

struct FtsWifiScanCacheGuard {
  ~FtsWifiScanCacheGuard() { clearFtsWifiScanCache(); }
};
#endif

bool getOledWifiSelection(String& outSsid) {
  // Fallback to serial if OLED not available
  if (!isOledAvailable()) {
    Serial.println("Enter WiFi SSID (or press Enter to skip): ");
    outSsid = waitForSerialInputBlocking();
    if (gWizardOwnsSerial && wizardHandleCancelInput(outSsid)) { outSsid = ""; return false; }
    outSsid.trim();
    return (outSsid.length() > 0);
  }

#if ENABLE_WIFI
  FtsWifiScanCacheGuard cacheGuard;
  for (;;) {  // rescan/manual-back return here without recursive stack growth
    if (gWizardOwnsSerial && isWizardCancelRequested()) { outSsid = ""; return false; }
    clearFtsWifiScanCache();

    OLED_TRANSACTION(
      oledDisplay->clearDisplay();
      oledDisplay->setTextSize(1);
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      oledDisplay->setCursor(0, 0);
      oledDisplay->print("Scanning WiFi...");
      oledDisplay->display();
    );

    FtsWifiScanContext scanContext;
    const WifiScanResult scanResult = wifiScanForEach(
        /*includeHidden=*/true, cacheFtsWifiScanRecord, &scanContext,
        /*acquireTimeoutMs=*/1000);

    if (!scanResult.ok()) {
      const char* status = wifiScanStatusText(scanResult.status);
      Serial.printf("WiFi scan %s (driver=%ld). Press A or type 'rescan' to retry, B or 'skip' to skip.\n",
                    status, (long)scanResult.driverError);
      OLED_TRANSACTION(
        oledDisplay->clearDisplay();
        oledDisplay->setTextSize(1);
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
        oledDisplay->setCursor(0, 0);
        oledDisplay->print("WiFi scan ");
        oledDisplay->println(status);
        oledDisplay->setCursor(0, 20);
        oledDisplay->print("Press A to retry");
        oledDisplay->setCursor(0, 30);
        oledDisplay->print("Press B to skip");
        oledDisplay->display();
      );
      const uint32_t pressed = waitForRetryOrSkip();
      if (INPUT_CHECK(pressed, INPUT_BUTTON_A)) continue;
      return false;
    }

    // Number named networks only. Hidden entries never consume a displayed or
    // serial selection number, so a numeric pick maps to the copied SSID that
    // was printed even after the native scan storage has been released.
    Serial.printf("Found %u networks:\n", (unsigned)scanResult.found);
    const uint16_t serialShown = sFtsWifiStoredCount;
    for (uint16_t i = 0; i < serialShown; ++i) {
      Serial.printf("  %u. %-24s  %lddBm\n", (unsigned)(i + 1),
                    sFtsWifiScanEntries[i].ssid,
                    (long)sFtsWifiScanEntries[i].rssi);
    }
    if (scanContext.named > serialShown) {
      Serial.printf("  ... and %u more named\n",
                    (unsigned)(scanContext.named - serialShown));
    }
    if (scanContext.hidden > 0) {
      Serial.printf("  (+%u hidden network%s — type the exact SSID to join)\n",
                    (unsigned)scanContext.hidden,
                    scanContext.hidden == 1 ? "" : "s");
    }
    Serial.println("Enter a number to select, type an SSID directly, 'rescan' to refresh, or 'skip':");
    Serial.print("> ");

    if (scanResult.found == 0) {
      OLED_TRANSACTION(
        oledDisplay->clearDisplay();
        oledDisplay->setCursor(0, 0);
        oledDisplay->print("No networks found");
        oledDisplay->setCursor(0, 20);
        oledDisplay->print("Press A to retry");
        oledDisplay->setCursor(0, 30);
        oledDisplay->print("Press B to skip");
        oledDisplay->display();
      );
      const uint32_t pressed = waitForRetryOrSkip();
      if (INPUT_CHECK(pressed, INPUT_BUTTON_A)) continue;
      return false;
    }

    const int namedMenuCount =
        sFtsWifiStoredCount < kFtsWifiMenuNamedMax
            ? sFtsWifiStoredCount : kFtsWifiMenuNamedMax;
    int displayCount = namedMenuCount;
    for (int i = 0; i < namedMenuCount; ++i) {
      const int rssi = sFtsWifiScanEntries[i].rssi;
      const char* bars = (rssi > -50) ? " +++"
                         : (rssi > -70) ? " ++" : " +";
      snprintf(sFtsWifiMenuLabels[i], sizeof(sFtsWifiMenuLabels[i]),
               "%.32s%s", sFtsWifiScanEntries[i].ssid, bars);
    }

    int hiddenLabelIdx = -1;
    if (scanContext.hidden > 0 && displayCount < kFtsWifiMenuMax) {
      hiddenLabelIdx = displayCount;
      snprintf(sFtsWifiMenuLabels[displayCount],
               sizeof(sFtsWifiMenuLabels[displayCount]),
               "  %u Hidden Network%s", (unsigned)scanContext.hidden,
               scanContext.hidden == 1 ? "" : "s");
      ++displayCount;
    }

    const int rescanIdx = displayCount;
    snprintf(sFtsWifiMenuLabels[displayCount++],
             sizeof(sFtsWifiMenuLabels[0]), "< Rescan WiFi >");
    const int manualIdx = displayCount;
    snprintf(sFtsWifiMenuLabels[displayCount++],
             sizeof(sFtsWifiMenuLabels[0]), "< Manual Entry >");

    int selection = 0;
    int scrollOffset = 0;
    bool confirmed = false;
    bool rescanRequested = false;

    while (!confirmed) {
      if (gWizardOwnsSerial && isWizardCancelRequested()) { outSsid = ""; return false; }
      const int maxVisible = oledVisibleRows(10, 1, 5);
      if (selection < scrollOffset) {
        scrollOffset = selection;
      } else if (selection >= scrollOffset + maxVisible) {
        scrollOffset = selection - maxVisible + 1;
      }

      OLED_TRANSACTION(
        oledDisplay->clearDisplay();
        oledDisplay->setTextSize(1);
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
        oledDisplay->setCursor(0, 0);
        oledDisplay->print("Select WiFi:");

        const int itemHeight = 10;
        const int startY = 12;
        for (int i = 0;
             i < maxVisible && (scrollOffset + i) < displayCount; ++i) {
          const int idx = scrollOffset + i;
          const int y = startY + i * itemHeight;
          if (idx == selection) {
            oledDisplay->fillRect(0, y - 1, SCREEN_WIDTH, itemHeight,
                                  DISPLAY_COLOR_WHITE);
            oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
          } else {
            oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
          }

          // The whole label in a field ending before the arrow column; setup
          // pages redraw on input, so a long one ends in an ellipsis
          // (OLED_TextField.h).
          const uint16_t ink = idx == selection ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
          oledTextFieldDraw(oledDisplay, 2, y, 120 - 2 - 2, sFtsWifiMenuLabels[idx], ink, ink, false,
                            sFtsWifiMenuLabels);
        }

        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
        if (scrollOffset > 0) {
          oledDisplay->setCursor(SCREEN_WIDTH - 8, 12);
          oledDisplay->print("^");
        }
        if (scrollOffset + maxVisible < displayCount) {
          oledDisplay->setCursor(SCREEN_WIDTH - 8, 12 + (maxVisible - 1) * 10);
          oledDisplay->print("v");
        }
        oledDisplay->display();
      );

      if (Serial.available()) {
        String serialInput = Serial.readStringUntil('\n');
        if (gWizardOwnsSerial && wizardHandleCancelInput(serialInput)) { outSsid = ""; return false; }
        serialInput.trim();
        if (serialInput.length() > 0) {
          if (serialInput.equalsIgnoreCase("skip")) {
            broadcastOutput("Skipping WiFi setup");
            return false;
          }
          if (serialInput.equalsIgnoreCase("rescan")) {
            broadcastOutput("Rescanning WiFi...");
            rescanRequested = true;
            break;
          }

          const int idx = serialInput.toInt();
          const bool isPureNumber =
              idx >= 1 && String(idx) == serialInput;
          if (isPureNumber) {
            if (idx > sFtsWifiStoredCount) {
              // A bare unmatched number is a typo, not a literal numeric SSID.
              // Digit-leading non-numbers (for example "4G-home") remain valid
              // exact SSIDs through the branch below.
              Serial.printf("'%s' isn't in the list (1-%u). Pick again, type an exact SSID, or 'skip'.\n> ",
                            serialInput.c_str(),
                            (unsigned)sFtsWifiStoredCount);
              continue;
            }
            outSsid = sFtsWifiScanEntries[idx - 1].ssid;
          } else {
            outSsid = serialInput;
          }
          broadcastOutput(outSsid);
          return true;
        }
      }

      updateInputState();
      int deltaX, deltaY;
      getJoystickDelta(deltaX, deltaY);
      const uint32_t newlyPressed = getNewlyPressedButtons();
      if (gWizardOwnsSerial && (newlyPressed || gNavEvents.wheelDelta ||
        gNavEvents.up || gNavEvents.down || gNavEvents.left || gNavEvents.right ||
          abs(deltaX) > JOYSTICK_DEADZONE || abs(deltaY) > JOYSTICK_DEADZONE)) {
        noteWizardInputActivity();
      }

      if (deltaY < -JOYSTICK_DEADZONE || gNavEvents.wheelDelta < 0 || gNavEvents.up) {
        if (selection > 0) --selection;
        delay(150);
      } else if (deltaY > JOYSTICK_DEADZONE || gNavEvents.wheelDelta > 0 || gNavEvents.down) {
        if (selection < displayCount - 1) ++selection;
        delay(150);
      }

      if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
        if (selection == hiddenLabelIdx) {
          if (selection < displayCount - 1) ++selection;
        } else {
          confirmed = true;
        }
      }
      if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) return false;
      delay(50);
    }

    if (rescanRequested || selection == rescanIdx) continue;
    if (selection == manualIdx) {
      bool cancelled = false;
      outSsid = getOledTextInput("WiFi SSID:", false, "", 32,
                                 &cancelled);
      if (cancelled || outSsid.length() == 0) continue;
      return true;
    }

    if (selection >= 0 && selection < namedMenuCount) {
      outSsid = sFtsWifiScanEntries[selection].ssid;
      outSsid.trim();
      return outSsid.length() > 0;
    }
  }

#else
  // WiFi disabled at compile time
  OLED_TRANSACTION(
    oledDisplay->clearDisplay();
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, 0);
    oledDisplay->print("WiFi disabled");
    oledDisplay->setCursor(0, 10);
    oledDisplay->print("at compile time");
    oledDisplay->setCursor(0, 30);
    oledDisplay->print("Press A to continue");
    oledDisplay->display();
  );
  waitForButtonPress();
  return false;
#endif
}

// ============================================================================
// OLED Message Display
// ============================================================================

void showOledMessage(const char* message, bool waitForButton) {
  if (!isOledAvailable()) {
    Serial.println(message);
    if (waitForButton) {
      Serial.println("Press Enter to continue...");
      waitForSerialInputBlocking();
    }
    return;
  }

  OLED_TRANSACTION(
    oledDisplay->clearDisplay();
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    
    // Word wrap message
    String msg = String(message);
    int lineY = 10;
    int startIdx = 0;
    
    while (startIdx < (int)msg.length() && lineY < SCREEN_HEIGHT - 10) {
      int endIdx = startIdx + oledCols();  // size-1 cells per row
      if (endIdx > (int)msg.length()) endIdx = msg.length();
      
      // Try to break at space or newline
      int newlineIdx = msg.indexOf('\n', startIdx);
      if (newlineIdx >= 0 && newlineIdx < endIdx) {
        endIdx = newlineIdx;
      } else if (endIdx < (int)msg.length()) {
        int spaceIdx = msg.lastIndexOf(' ', endIdx);
        if (spaceIdx > startIdx) endIdx = spaceIdx;
      }
      
      oledDisplay->setCursor(0, lineY);
      oledDisplay->print(msg.substring(startIdx, endIdx));
      lineY += 10;
      // Step over the space or newline the line broke at; a word cut at the
      // row width keeps its next character.
      startIdx = endIdx;
      if (startIdx < (int)msg.length() && (msg.charAt(startIdx) == ' ' || msg.charAt(startIdx) == '\n')) startIdx++;
    }
    
    if (waitForButton) {
      drawFtsFooter("A:Continue");
    }
    
    oledDisplay->display();
  );
  
  if (waitForButton) {
    // Setup takes its answers on Serial too, so a line there also continues.
    Serial.println("Press Enter or A to continue...");
    while (true) {
      if (Serial.available()) {
        Serial.readStringUntil('\n');
        break;
      }
      updateInputState();
      uint32_t pressed = getNewlyPressedButtons();
      if (INPUT_CHECK(pressed, INPUT_BUTTON_A)) {
        break;
      }
      delay(50);
    }
  }
}

#endif // ENABLE_OLED_DISPLAY
