// System_Microphone_OLED.h - PDM Microphone OLED display functions
#ifndef SYSTEM_MICROPHONE_OLED_H
#define SYSTEM_MICROPHONE_OLED_H

#include "System_BuildConfig.h"

#if ENABLE_MICROPHONE && ENABLE_OLED_DISPLAY

#include "OLED_Display.h"
#include "OLED_UI.h"
#include "OLED_Utils.h"
#include "System_Microphone.h"
#include "System_Debug.h"
#include <Adafruit_SSD1306.h>

// Microphone OLED display function - shows VU meter and recording status
static void displayMicrophone() {
  // Header is rendered by the system - content starts at OLED_CONTENT_START_Y
  int y = OLED_CONTENT_START_Y;
  oledDisplay->setTextSize(1);
  
  if (!gMicRunning) {
    // Show muted volume icon when mic is off
    oledDrawIcon((SCREEN_WIDTH - 32) / 2, y + 2, "vol_mute", 16);
    oledDisplay->setCursor(oledPortrait() ? 0 : 20, y + 22);
    oledDisplay->println(oledPortrait() ? "Mic is off" : "Mic not active");
    return;
  }
  
  // A live meter: the display loop repaints only dirty frames, so keep the
  // next frame due while capture runs (the level itself refreshes every 150 ms).
  oledMarkDirtyUntil(millis() + 200);

  // Get current audio level (0-100)
  int level = getAudioLevel();
  
  if (oledPortrait()) {
    // Portrait hero: LEVEL, the percentage at size 2, the state under it,
    // then a full-width meter and the sample rate. (The capture dot in the
    // status row already says a recording runs.)
    namespace P = oled_layout::portrait;
    char value[6];
    snprintf(value, sizeof(value), "%d", level);
    oledHeroCard(oledDisplay, "LEVEL", value, micRecordingBusy() ? "REC" : "%");
    oledMeter(oledDisplay, P::kHeroBandY + 2, 10, level, 100);
    char rate[12];
    snprintf(rate, sizeof(rate), "%dHz", micSampleRate);
    oledKvRow(oledDisplay, P::kHeroBandY + 16, "Rate", rate);
    return;
  }

  // Recording indicator (blinking if recording)
  if (micRecordingBusy()) {
    static bool blinkState = false;
    static unsigned long lastBlink = 0;
    if (millis() - lastBlink > 500) {
      blinkState = !blinkState;
      lastBlink = millis();
    }
    if (blinkState) {
      oledDisplay->fillCircle(SCREEN_WIDTH - 8, y + 3, 3, SSD1306_WHITE);
    }
  }
  
  // Status line
  oledDisplay->setCursor(0, y);
  oledDisplay->printf("%s %dHz", micRecordingBusy() ? "REC" : "Active", micSampleRate);
  y += 10;
  
  // VU Meter visualization (horizontal bar)
  int barWidth = SCREEN_WIDTH - 28;
  int barX = 0;
  int barHeight = 10;
  int fillWidth = (level * (barWidth - 2)) / 100;
  
  // Draw outline
  oledDisplay->drawRect(barX, y, barWidth, barHeight, SSD1306_WHITE);
  
  // Fill based on level
  if (fillWidth > 0) {
    oledDisplay->fillRect(barX + 1, y + 1, fillWidth, barHeight - 2, SSD1306_WHITE);
  }
  
  // Level percentage
  oledDisplay->setCursor(barX + barWidth + 4, y + 1);
  oledDisplay->printf("%d%%", level);
}

// Availability check for Microphone OLED mode
static bool microphoneOledModeAvailable(String* outReason) {
  return true;  // Always allow navigation, display function handles "not active" state
}

// Opening and closing the microphone can wait on the audio backend and on a
// recording being finalized, so both run as background commands and never on
// the display task. A refusal's reason is the toast.
static void microphoneToggleConfirmed(void* userData) {
  (void)userData;
  executeOledCommand(gMicRunning ? "closemic" : "openmic");
}

// Y on a closed microphone: the recording starts once the open has finished.
static void microphoneOpenedForRecording(bool ok, const char* reply, const void* context) {
  (void)reply;
  (void)context;
  if (ok && gMicRunning && !micRecordingBusy()) executeOledCommand("micrecord start");
}

// Input handler for Microphone OLED mode
static bool microphoneInputHandler(int deltaX, int deltaY, uint32_t newlyPressed) {
  // X button: Start/Stop microphone
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    if (gMicRunning) {
      oledConfirmRequest("Close mic?", nullptr, microphoneToggleConfirmed, nullptr, false);
    } else {
      oledConfirmRequest("Open mic?", nullptr, microphoneToggleConfirmed, nullptr);
    }
    return true;
  }
  
  // Y button: Toggle recording. Both go through micrecord as background
  // commands, so the stop keeps the command's rule (the account that started
  // the recording, or an admin) and the start records who started it.
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
    if (micRecordingBusy()) {
      executeOledCommand("micrecord stop");
      DEBUG_MICF("[MICROPHONE] Y button: Recording stop requested");
    } else if (!gMicRunning) {
      DEBUG_MICF("[MICROPHONE] Y button: Starting mic first...");
      oledRunCommandAsync("openmic", microphoneOpenedForRecording, nullptr);
    } else {
      executeOledCommand("micrecord start");
      DEBUG_MICF("[MICROPHONE] Y button: Recording start requested");
    }
    return true;
  }
  
  return false;
}

// Microphone OLED mode entry - use a new enum value
// Note: OLED_MICROPHONE needs to be added to OledMode enum in OLED_Display.h
static const OledModeEntry microphoneOledModes[] = {
  {
    OLED_MICROPHONE,             // mode enum
    "Microphone",                // menu name
    "mic",                      // icon name (closest available)
    displayMicrophone,           // displayFunc
    microphoneOledModeAvailable, // availFunc
    microphoneInputHandler,      // inputFunc
    true,                        // showInMenu
    65,                          // menuOrder (after FM Radio at 60)
    "X:Power Y:Rec B:Back"       // hints: X opens/closes the mic, Y records
  }
};

// Auto-register Microphone OLED mode
REGISTER_OLED_MODE_MODULE(microphoneOledModes, sizeof(microphoneOledModes) / sizeof(microphoneOledModes[0]), "Microphone");

#endif // ENABLE_MICROPHONE && ENABLE_OLED_DISPLAY

#endif // SYSTEM_MICROPHONE_OLED_H
