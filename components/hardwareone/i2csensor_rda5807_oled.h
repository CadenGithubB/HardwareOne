// i2csensor_rda5807_oled.h - RDA5807 FM Radio OLED display functions
// Include this at the end of i2csensor_rda5807.cpp
#ifndef I2CSENSOR_RDA5807_OLED_H
#define I2CSENSOR_RDA5807_OLED_H

#include "OLED_Display.h"
#include "OLED_UI.h"
#include "OLED_Utils.h"
#include <Adafruit_SSD1306.h>
#include <esp_attr.h>  // EXT_RAM_BSS_ATTR

// The L/R tune row's own wanted frequency (10 kHz units; OLED background
// commands, step 2): a step moves it at once, only the newest goes out.
EXT_RAM_BSS_ATTR static OledValueScroll sFmTuneScroll;

// FM Radio OLED display function - shows radio data
static void displayFmRadio() {
  // Header is rendered by the system - content starts at OLED_CONTENT_START_Y
  int y = OLED_CONTENT_START_Y;
  oledDisplay->setTextSize(1);
  
  // On only while the radio task runs: tune and seek refuse a chip that
  // discover initialized without one, and X then opens it.
  if (!gFmRadioRunning || !gFmRadioConnected || !gRadioInitialized) {
    oledDrawIcon((SCREEN_WIDTH - 32) / 2, y + 2, "vol_mute", 16);
    oledDisplay->setCursor(oledPortrait() ? 0 : 16, y + 22);
    oledDisplay->println(oledPortrait() ? "FM is off" : "FM Radio not active");
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT - 8);
    oledDisplay->print("X: Start");
    return;
  }
  
  FmRadioCache snap;
  if (!fmRadioCacheSnapshot(snap, 10)) {
    oledDisplay->setCursor(0, y);
    oledDisplay->print("FM reading unavailable");
    oledMarkDirty();
    return;
  }

  if (oledPortrait()) {
    // Portrait hero: FREQ (the stereo flag right-aligned on its row), the
    // frequency at size 2 and MHz under it ("Seek" and up/dn while seeking);
    // then RSSI as a row and a meter, the volume ladder, and the RDS name.
    namespace P = oled_layout::portrait;
    char value[8];
    if (snap.seekInProgress) {
      oledHeroCard(oledDisplay, "FREQ", "Seek", snap.seekDirUp ? "up" : "dn");
    } else {
      snprintf(value, sizeof(value), "%.1f",
               oledValueScrollShown(sFmTuneScroll, (int32_t)snap.frequency) / 100.0);
      oledHeroCard(oledDisplay, "FREQ", value, "MHz");
    }
    oledDisplay->setCursor(oled_layout::rightAlignX(2, P::kTextLastX), P::kHeroLabelY);
    oledDisplay->print(snap.stereo ? "ST" : "MO");
    char rssi[8];
    snprintf(rssi, sizeof(rssi), "%d", snap.rssi);
    int ry = oledKvRow(oledDisplay, P::kHeroBandY + 1, "RSSI", rssi);
    oledMeter(oledDisplay, ry + 1, 7, snap.rssi, 64);
    ry += 10;
    oledDisplay->setCursor(P::kTextX, ry);
    if (snap.muted) {
      oledDisplay->print("MUTED");
    } else {
      oledDisplay->print("Vol");
      oledDrawLevelBars(22, ry, (snap.volume + 1) / 2, 8, 8);
    }
    ry += 10;
    oledDisplay->setCursor(P::kTextX, ry);
    if (strlen(snap.stationName) > 0) oledDisplay->printf("%.10s", snap.stationName);
    else oledDisplay->print("No RDS");
    if (snap.seekInProgress) oledMarkDirty();
    return;
  }

  // Frequency (large) — replaced by a seek indicator while a seek is pending
  // (the async seek core: cmd_fmradio_seek starts it, fmRadioTask finalizes).
  oledDisplay->setCursor(0, y);
  oledDisplay->setTextSize(2);
  if (snap.seekInProgress) {
    oledDisplay->printf("Seek %s...", snap.seekDirUp ? "up" : "dn");
  } else {
    // The tune steps' wanted frequency while they lead, else the tuner's.
    oledDisplay->printf("%.1f MHz", oledValueScrollShown(sFmTuneScroll, (int32_t)snap.frequency) / 100.0);
  }
  oledDisplay->setTextSize(1);
  y += 18;

  // Station name (if available)
  oledDisplay->setCursor(0, y);
  if (strlen(snap.stationName) > 0) {
    oledDisplay->printf("Station: %s", snap.stationName);
  } else {
    oledDisplay->print("No RDS Station");
  }
  y += 10;

  // RDS Radio Text
  oledDisplay->setCursor(0, y);
  if (strlen(snap.stationText) > 0) {
    oledDisplay->print(snap.stationText);
  }
  y += 10;

  // Status bar: volume as a level bar (MUTED overrides), RSSI, stereo.
  // Volume 0-15 scales to 8 bars (4px each) so the bar ends before the
  // RSSI text at x=64.
  oledDisplay->setCursor(0, y);
  if (snap.muted) {
    oledDisplay->print("MUTED");
  } else {
    oledDisplay->print("Vol");
    oledDrawLevelBars(22, y, (snap.volume + 1) / 2, 8, 8);
  }
  oledDisplay->setCursor(64, y);
  oledDisplay->print(" RSSI:");
  oledDisplay->print(snap.rssi);
  oledDisplay->print(snap.stereo ? " ST" : " MO");

  // While seeking, keep re-rendering so the indicator clears the moment the
  // fmRadio task finalizes (same self-perpetuating dirty idiom as Speech).
  if (snap.seekInProgress) oledMarkDirty();
}

// Availability check for FM Radio OLED mode
static bool fmRadioOledModeAvailable(String* outReason) {
  return true;  // Always allow navigation, display function handles "not active" state
}

static void fmRadioToggleConfirmed(void* userData) {
  (void)userData;
  if (gFmRadioRunning && gRadioInitialized && gFmRadioConnected) {
    executeOledCommand("closefmradio");
  } else {
    executeOledCommand("openfmradio");
  }
}

// Input handler for FM Radio OLED mode. Full tuner controls (all dispatched
// through the OLED command helpers so they carry the [CMD] audit line and the
// OLED auth identity — same stance as the LED screen; presses run in the
// background; a tune step never waits: the screen moves at once and only the
// newest frequency is sent, OLED background commands step 2):
//   L/R      tune -/+ 0.1 MHz        Up/Down  seek down/up (async core)
//   A        mute/unmute             Y        volume ladder 0>3>6>9>12>15>0
//   X        open/close (confirm)    B        back (falls through)
// Seek returns in milliseconds now (start-and-return core); the display's
// "Seek..." indicator tracks cache.seekInProgress until fmRadioTask finalizes.
static bool fmRadioInputHandler(int /*deltaX*/, int /*deltaY*/, uint32_t newlyPressed) {
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
    if (oledGuestBlocksMutate()) return true;
    if (gFmRadioRunning && gRadioInitialized && gFmRadioConnected) {
      oledConfirmRequest("Close FM?", nullptr, fmRadioToggleConfirmed, nullptr, false);
    } else {
      oledConfirmRequest("Open FM?", nullptr, fmRadioToggleConfirmed, nullptr);
    }
    return true;
  }

  // Everything below drives a running tuner.
  if (!gFmRadioRunning || !gRadioInitialized || !gFmRadioConnected) return false;

  FmRadioCache snap;
  if (!fmRadioCacheSnapshot(snap, 10)) return false;

  // L/R: step tune ±0.1 MHz (10 kHz-unit command form), clamped to the band,
  // from the frequency the screen shows. Steps coalesce: while one tune runs
  // the newest waits and replaces any older one; nothing is refused "Busy".
  if (gNavEvents.left || gNavEvents.right) {
    if (oledGuestBlocksMutate()) return true;
    const int32_t shown = oledValueScrollShown(sFmTuneScroll, (int32_t)snap.frequency);
    int32_t f = shown + (gNavEvents.right ? 10 : -10);
    if (f < 7600)  f = 7600;
    if (f > 10800) f = 10800;
    if (f != shown) oledValueScrollStep(sFmTuneScroll, "fmradiotune %ld", f);
    return true;
  }

  // Up/Down: station seek. Ignored while one is already pending.
  if (gNavEvents.up || gNavEvents.down) {
    if (oledGuestBlocksMutate()) return true;
    if (!snap.seekInProgress) {
      executeOledCommand(gNavEvents.up ? "fmradioseek up" : "fmradioseek down");
      oledMarkDirty();  // show the Seek... indicator immediately
    }
    return true;
  }

  // A: mute toggle.
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    if (oledGuestBlocksMutate()) return true;
    executeOledCommand(snap.muted ? "fmradiomute off" : "fmradiomute on");
    return true;
  }

  // Y: volume preset ladder (wraps 15 -> 0). The command banners "Vol: N/15".
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_Y)) {
    if (oledGuestBlocksMutate()) return true;
    static const uint8_t kVolLadder[] = {0, 3, 6, 9, 12, 15};
    uint8_t next = kVolLadder[0];
    for (size_t i = 0; i < sizeof(kVolLadder); i++) {
      if (kVolLadder[i] > snap.volume) { next = kVolLadder[i]; break; }
    }
    char cmd[24];
    snprintf(cmd, sizeof(cmd), "fmradiovolume %u", (unsigned)next);
    executeOledCommand(cmd);
    return true;
  }

  return false;
}

// FM Radio OLED mode entry
static const OledModeEntry fmRadioOledModes[] = {
  {
    OLED_FM_RADIO,           // mode enum
    "FM Radio",              // menu name
    "radio",                 // icon name
    displayFmRadio,          // displayFunc
    fmRadioOledModeAvailable,// availFunc
    fmRadioInputHandler,     // inputFunc - full tuner controls (see handler)
    true,                    // showInMenu
    60,                      // menuOrder
    "A:Mute Y:Vol X:Pwr"     // hints (L/R tune + Up/Dn seek shown by use)
  }
};

// Auto-register FM Radio OLED mode
REGISTER_OLED_MODE_MODULE(fmRadioOledModes, sizeof(fmRadioOledModes) / sizeof(fmRadioOledModes[0]), "FMRadio");

#endif // I2CSENSOR_RDA5807_OLED_H
