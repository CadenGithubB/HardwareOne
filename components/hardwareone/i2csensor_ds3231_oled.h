// i2csensor_ds3231_oled.h - DS3231 RTC OLED display functions
// Include this at the end of i2csensor_ds3231.cpp
#ifndef I2CSENSOR_DS3231_OLED_H
#define I2CSENSOR_DS3231_OLED_H

#include "OLED_Display.h"
#include "OLED_Utils.h"
#include "i2csensor_ds3231.h"
#include "OLED_UI.h"
#include "HAL_Input.h"
#include <Adafruit_SSD1306.h>
#include "System_Net.h"
#include "System_Debug.h"
#include "System_I2C.h"  // ConnectedDevice and RTC address for mode availability

// RTC OLED display function - shows date, time, and temperature
// Respects OLED_CONTENT_HEIGHT to not overlap footer/navigation bar
static void displayRtcData() {
  // Header is rendered by the system - content starts at OLED_CONTENT_START_Y
  int y = OLED_CONTENT_START_Y;
  oledDisplay->setTextSize(1);
  
  if (!gRtcConnected || !gRtcRunning) {
    oledDisplay->setCursor(0, y);
    oledDisplay->println("RTC not active");
    oledDisplay->println();
    oledDisplay->println(oledPortrait() ? "X: start" : "Press X to start");
    return;
  }
  
  // Get cached RTC data (thread-safe)
  RtcDateTime dt;
  float temp = 0.0f;
  bool valid = false;
  
  RtcCache reading{};
  if (rtcCacheSnapshot(reading)) {
    dt = rtcLocalTime(&reading.dateTime);  // Apply timezone offset for display
    temp = reading.temperature;
    valid = reading.dataValid;
  }
  
  if (!valid) {
    oledDisplay->setCursor(0, y);
    oledDisplay->println("Reading RTC...");
    return;
  }
  
  const char* days[] = {"", "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  if (oledPortrait()) {
    // Portrait hero: TIME, hh:mm at size 2, the seconds under it; then the
    // date and the day centred and the DS3231's temperature as a row.
    char hm[6], sec[4], date[12], tempText[10];
    snprintf(hm, sizeof(hm), "%02d:%02d", dt.hour, dt.minute);
    snprintf(sec, sizeof(sec), ":%02d", dt.second);
    oledHeroCard(oledDisplay, "TIME", hm, sec);
    snprintf(date, sizeof(date), "%04d-%02d-%02d", dt.year, dt.month, dt.day);
    oledDisplay->setCursor(oled_layout::centerX((int)strlen(date), SCREEN_WIDTH), 66);
    oledDisplay->print(date);
    if (dt.dayOfWeek >= 1 && dt.dayOfWeek <= 7) {
      oledDisplay->setCursor(oled_layout::centerX(3, SCREEN_WIDTH), 76);
      oledDisplay->print(days[dt.dayOfWeek]);
    }
    snprintf(tempText, sizeof(tempText), "%.1fC", temp);
    oledKvRow(oledDisplay, 90, "Temp", tempText);
    return;
  }

  // Display date
  oledDisplay->setCursor(0, y);
  oledDisplay->print(dt.year);
  oledDisplay->print("-");
  if (dt.month < 10) oledDisplay->print("0");
  oledDisplay->print(dt.month);
  oledDisplay->print("-");
  if (dt.day < 10) oledDisplay->print("0");
  oledDisplay->print(dt.day);
  
  // Day of week on same line
  if (dt.dayOfWeek >= 1 && dt.dayOfWeek <= 7) {
    oledDisplay->print("  ");
    oledDisplay->println(days[dt.dayOfWeek]);
  } else {
    oledDisplay->println();
  }
  y += 10;
  
  // Display time (larger) - this takes 16 pixels height
  oledDisplay->setCursor(0, y);
  oledDisplay->setTextSize(2);
  if (dt.hour < 10) oledDisplay->print("0");
  oledDisplay->print(dt.hour);
  oledDisplay->print(":");
  if (dt.minute < 10) oledDisplay->print("0");
  oledDisplay->print(dt.minute);
  oledDisplay->print(":");
  if (dt.second < 10) oledDisplay->print("0");
  oledDisplay->println(dt.second);
  y += 18;  // textSize 2 = 16px + 2px spacing
  
  // Display temperature - check we're still within content area
  oledDisplay->setTextSize(1);
  if (y + 8 <= OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT) {
    oledDisplay->setCursor(0, y);
    oledDisplay->print("Temp: ");
    oledDisplay->print(temp, 1);
    oledDisplay->println("C");
  }
}

// Availability check for RTC OLED mode
static bool rtcOledModeAvailable(String* outReason) {
  // Check if RTC is running
  if (gRtcConnected && gRtcRunning) {
    return true;
  }
  // Check if hardware was detected during I2C scan (address 0x68)
  for (int i = 0; i < connectedDeviceCount; i++) {
    if (connectedDevices[i].address == I2C_ADDR_DS3231 && connectedDevices[i].isConnected) {
      if (outReason) *outReason = "Disabled\nPress X to start";
      return true;  // Allow navigation so user can press X to start
    }
  }
  if (outReason) *outReason = "Not detected";
  return false;
}

static void rtcToggleConfirmed(void* userData) {
  (void)userData;

  if (gRtcRunning && gRtcConnected) {
    DEBUG_RTCF("[RTC] Confirmed: Stopping RTC...");
    executeOledCommand("closertc");
  } else {
    DEBUG_RTCF("[RTC] Confirmed: Starting RTC...");
    executeOledCommand("openrtc");
  }
}

static void rtcNtpSyncDone(bool ok, const char* reply, const void* context) {
  (void)reply;
  (void)context;
  if (ok) oledNotificationBannerShow("NTP sync requested", OledUiIcon::SUCCESS, 2000);
}

static void rtcNtpSyncConfirmed(void* userData) {
  (void)userData;
  // ntpsync handles RTC sync internally when RTC is connected. A refusal is on
  // the toast; the banner only follows an accepted request.
  (void)oledRunCommandAsync("ntpsync", rtcNtpSyncDone, nullptr);
}

// Input handler for RTC OLED mode - X toggles sensor, Y syncs time via NTP
static bool rtcInputHandler(int deltaX, int deltaY, uint32_t newlyPressed) {
  (void)deltaX;
  (void)deltaY;
  
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    if (gRtcRunning && gRtcConnected) {
      oledConfirmRequest("Close RTC?", nullptr, rtcToggleConfirmed, nullptr, false);
    } else {
      oledConfirmRequest("Open RTC?", nullptr, rtcToggleConfirmed, nullptr);
    }
    return true;
  }
  
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
#if ENABLE_WIFI
    if (netUp()) {
      oledConfirmRequest("Sync NTP?", nullptr, rtcNtpSyncConfirmed, nullptr);
    } else {
      oledNotificationBannerShow("WiFi not connected", OledUiIcon::ERROR, 2000);
    }
#else
    oledNotificationBannerShow("WiFi disabled", OledUiIcon::ERROR, 2000);
#endif
    return true;
  }
  
  return false;
}

// RTC OLED mode entry
static const OledModeEntry rtcOledModes[] = {
  {
    OLED_RTC_DATA,           // mode enum
    "RTC",                   // menu name
    "clock",                 // icon name
    displayRtcData,          // displayFunc
    rtcOledModeAvailable,    // availFunc
    rtcInputHandler,         // inputFunc - X toggles sensor
    true,                    // showInMenu
    55,                      // menuOrder
    nullptr                  // hints
  }
};

// Auto-register RTC OLED mode
REGISTER_OLED_MODE_MODULE(rtcOledModes, sizeof(rtcOledModes) / sizeof(rtcOledModes[0]), "RTC");

#endif // I2CSENSOR_DS3231_OLED_H
