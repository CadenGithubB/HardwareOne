// =============================================================================
// G2 glasses — "Sensors" page implementation
// =============================================================================
// See G2_Page_Sensors.h for the contract. This file owns:
//   1. The sensor registry table — one row per known sensor with the matching
//      build flag, runtime-state extern names, and a short display label.
//   2. The formatter that walks that table and produces the rendered text.
//   3. The interactive Sensors page: landing list, per-sensor detail and
//      live views, and their tap dispatcher.
//
// Adding a new sensor: add an entry to kSensorRows[] below, plus its
// extern declaration if the build flag is on. No changes needed in
// G2_Glasses.cpp.

#include "G2_Page_Sensors.h"

#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES

#include "HAL_Input.h"
#include "G2_Glasses.h"            // g2ShowText, g2ShowListPage, etc.
#include "System_Debug.h"
#include "System_FeatureRegistry.h"     // getFeatureById, FeatureEntry
#include "System_Settings.h"            // setSetting, gSettings
#include "G2_HijackCmd.h"               // g2SubmitHijackCommand — Group A migration
#include "G2_Page_Common.h"             // g2ShowListPageAndPublish
#include "G2_ReplyNotice.h"             // kG2NoticeMax (lens notice text)
#include <freertos/FreeRTOS.h>
#include <stdio.h>

// -----------------------------------------------------------------------------
// Per-sensor extern declarations + cache headers
// -----------------------------------------------------------------------------
// Each sensor owns its readings and synchronization. Formatters request
// snapshots and render locally; lifecycle flags still describe runtime state.

#include "HAL_Motion.h"     // readings + gImuRunning / gImuConnected
#include "i2csensor_vl53l4cx.h"   // readings + gTofRunning / gTofConnected
#include "i2csensor_mlx90640.h"   // readings + gThermalRunning / gThermalConnected
#include "i2csensor_seesaw.h"     // readings + gInputRunning / gInputConnected
#if ENABLE_ANO_ENCODER
#include "i2csensor_ano_encoder.h" // readings + ANO_BTN_*
#endif
#include "i2csensor_apds9960.h"   // readings + gApdsRunning / gApdsConnected
#include "i2csensor_ds3231.h"     // readings + gRtcRunning / gRtcConnected
#include "i2csensor_rda5807.h"    // readings + gFmRadioRunning / gFmRadioConnected
#include "i2csensor_pa1010d.h"    // gpsCacheSnapshot + gGpsRunning / gGpsConnected
#include "i2csensor_sths34pf80.h" // presenceCacheSnapshot + gPresenceRunning / gPresenceConnected
#if ENABLE_CAMERA_SENSOR
#include "System_Camera_DVP.h"     // gCameraRunning, cameraPowerSetPostHook
#include "G2_Page_CameraSettings.h" // g2ShowCameraSettingsMenu
#endif
#include "System_Microphone.h"     // gMicRunning (status rows)
#include "HAL_Audio.h"             // audio source availability + selector (PDM/G2)
#include "System_Settings.h"       // gSettings.micSource (source selector)
#include "G2_Page_LED.h"           // g2ShowLedMenu — Sensors → LED drill-in
#include "OLED_Display.h"

// -----------------------------------------------------------------------------
// Per-sensor "current value" formatters
// -----------------------------------------------------------------------------
// One formatter per compiled-in sensor. Each requests a reading with a
// short timeout (5 ms), then formats outside the owner's lock. Output is
// limited to ~10 chars to keep total list pb body under the
// single-fragment CREATE ceiling (~253 B).
//
// Returns the buffer populated with either:
//   - the live value (e.g. "243mm", "Y91 P-3"),
//   - "..." while the polling task hasn't published its first sample,
//   - "busy" if the mutex is held elsewhere right now.
// Only called when the sensor reports state="on" (compiledIn && connected).

#if ENABLE_IMU_SENSOR
static void imuG2FormatValue(char* out, size_t cap) {
  ImuCache imu{};
  if (imuCacheSnapshot(imu, 5)) {
    if (imu.imuDataValid) {
      // Yaw only when it is a heading: a yaw that counts from the IMU's
      // start (no calibrated magnetometer) says nothing in a list row.
      if (imu.hasHeading) {
        snprintf(out, cap, "Y%d P%d R%d",
                 (int)imu.oriYaw, (int)imu.oriPitch, (int)imu.oriRoll);
      } else {
        snprintf(out, cap, "P%d R%d", (int)imu.oriPitch, (int)imu.oriRoll);
      }
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_TOF_SENSOR
static void tofG2FormatValue(char* out, size_t cap) {
  TofCache tof{};
  if (tofCacheSnapshot(tof, 5)) {
    if (tof.tofDataValid && tof.tofTotalObjects > 0) {
      snprintf(out, cap, "%dmm", tof.tofObjects[0].distance_mm);
    } else if (tof.tofDataValid) {
      snprintf(out, cap, "no obj");
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_THERMAL_SENSOR
static void thermalG2FormatValue(char* out, size_t cap) {
  ThermalCache thermal{};
  if (thermalCacheSnapshot(thermal, 5)) {
    if (thermal.thermalDataValid) {
      snprintf(out, cap, "%d/%dC",
               (int)thermal.thermalMinTemp, (int)thermal.thermalMaxTemp);
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_APDS_SENSOR
static void apdsG2FormatValue(char* out, size_t cap) {
  ApdsCache apds{};
  if (apdsCacheSnapshot(apds, 5)) {
    if (apds.apdsDataValid) {
      snprintf(out, cap, "px:%u", (unsigned)apds.apdsProximity);
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_GAMEPAD_SENSOR
static void gamepadG2FormatValue(char* out, size_t cap) {
  // Landing-list overview value — kept generic ("ready"). Raw button hex was
  // unreadable here; the specific Joy X / Joy Y / Btns readout lives in the
  // sensor's live page (g2BuildSensorReadout).
  InputCache input{};
  snprintf(out, cap, (inputCacheSnapshot(input, 5) && input.dataValid) ? "ready" : "...");
}
#endif

#if ENABLE_ANO_ENCODER
static void anoG2FormatValue(char* out, size_t cap) {
  // Landing-list overview value — kept generic ("ready"). The live wheel /
  // D-pad readout lives in the sensor's live page (g2BuildAnoArt).
  AnoEncoderCache ano{};
  snprintf(out, cap, (anoEncoderCacheSnapshot(ano, 5) && ano.dataValid) ? "ready" : "...");
}
#endif

#if ENABLE_RTC_SENSOR
static void rtcG2FormatValue(char* out, size_t cap) {
  RtcCache rtc{};
  if (rtcCacheSnapshot(rtc, 5)) {
    if (rtc.dataValid) {
      // Show clock time HH:MM — the temperature reading is a
      // secondary feature on this part and the date eats too much
      // of the value column. The chip keeps UTC; screens show local time
      // (rtcLocalTime applies the timezone setting, as the OLED RTC page does).
      const RtcDateTime t = rtcLocalTime(&rtc.dateTime);
      snprintf(out, cap, "%02u:%02u",
               (unsigned)t.hour,
               (unsigned)t.minute);
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_GPS_SENSOR
static void gpsG2FormatValue(char* out, size_t cap) {
  GpsCache gps{};
  if (gpsCacheSnapshot(gps, 5)) {
    if (gps.dataValid) {
      if (gps.hasFix) {
        snprintf(out, cap, "fix %u", (unsigned)gps.satellites);
      } else {
        snprintf(out, cap, "no fix %u", (unsigned)gps.satellites);
      }
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_PRESENCE_SENSOR
static void presenceG2FormatValue(char* out, size_t cap) {
  PresenceCache presence{};
  if (presenceCacheSnapshot(presence, 5)) {
    if (presence.dataValid) {
      const char* tag = presence.presenceDetected ? "yes" :
                        presence.motionDetected   ? "mot" : "no";
      snprintf(out, cap, "%s", tag);
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

#if ENABLE_FM_RADIO
static void fmG2FormatValue(char* out, size_t cap) {
  FmRadioCache fmRadio{};
  if (fmRadioCacheSnapshot(fmRadio, 5)) {
    if (fmRadio.dataValid) {
      // Frequency stored in 10 kHz units (10390 = 103.9 MHz).
      snprintf(out, cap, "%u.%uMHz",
               (unsigned)(fmRadio.frequency / 100u),
               (unsigned)(fmRadio.frequency % 100u) / 10u);
    } else {
      snprintf(out, cap, "...");
    }
  } else {
    snprintf(out, cap, "busy");
  }
}
#endif

// -----------------------------------------------------------------------------
// Sensor registry table
// -----------------------------------------------------------------------------
// Each row carries: short display label, hardware part name, and a getter
// pair returning the current enabled/connected state. When the sensor is
// compiled OUT, both getters return false and the row renders as "stub".
//
// `enabled` (gXEnabled) means "the user toggled this on at runtime via
// settings/UI" — set by the sensor module's own init code after a
// successful probe. `connected` means the I2C probe found it, regardless
// of user toggle. Display priority: connected > !connected & enabled >
// stub.

// Live-value formatter signature. Called with a small buffer (<= 12 chars
// recommended) to write a one-shot snapshot of the sensor's primary
// reading. Always called *only* when the row reports compiledIn &&
// connected — the formatter doesn't need to defend against the
// gXCache symbols not existing (it's compile-gated by the same flag).
typedef void (*G2SensorFormatter)(char* out, size_t cap);

// LED "value": brightness percent. The NeoPixel driver is write-only (no
// readable current-color state — see the LED-as-device audit), so brightness
// is the one live number the row can honestly show. Plain int read from
// gSettings — no cache mutex involved.
#if ENABLE_NEOPIXEL
static void ledG2FormatValue(char* out, size_t cap) {
  snprintf(out, cap, "%d%%", gSettings.ledBrightness);
}
#endif

// What a row is. The page branches on this; featureId is only the word its
// commands and the feature registry use.
enum class G2SensorKind : uint8_t {
  Imu, Tof, Thermal, Apds, Input, Rtc, Gps, Presence, FmRadio, Camera, Microphone, Oled, Led
};

struct G2SensorRow {
  G2SensorKind kind;
  const char* label;            // 5-char short identifier (e.g. "IMU", "THERM")
  const char* hardware;         // canonical part name (e.g. "VL53L4CX"; the IMU: its build's chip)
  const char* featureId;        // feature-registry ID (lowercase, e.g. "imu",
                                // "thermal") — used to look up the auto-start
                                // setting pointer for the toggle row.
  bool        compiledIn;       // true if ENABLE_<X> at build time
  bool        enabled;          // gXEnabled at this moment (false if not compiled)
  bool        connected;        // gXConnected at this moment (false if not compiled)
  G2SensorFormatter format;     // live-value formatter, or nullptr if no live data
};

// `includeStubs` controls whether non-compiled sensors get listed too.
// The legacy text-dump path keeps them (the user wanted "build: off"
// rows visible). The new interactive list path filters them out
// entirely so the user can't tap into a stub.
static void buildRows(G2SensorRow* rows, size_t maxRows, size_t* outCount,
                      bool includeStubs = true) {
  size_t i = 0;
  auto add = [&](G2SensorKind kind, const char* lbl, const char* hw, const char* fid,
                 bool compiled, bool en, bool conn, G2SensorFormatter fmt) {
    if (i >= maxRows) return;
    if (!compiled && !includeStubs) return;
    rows[i++] = { kind, lbl, hw, fid, compiled, en, conn, fmt };
  };

#if ENABLE_IMU_SENSOR
  // The build's chip, as the motion layer names it.
  add(G2SensorKind::Imu, "IMU",   imuBackendName(), "imu", true,  gImuRunning,      gImuConnected,     imuG2FormatValue);
#else
  // Not in the build: no chip to name.
  add(G2SensorKind::Imu, "IMU",   "-",        "imu",      false, false, false,                         nullptr);
#endif

#if ENABLE_TOF_SENSOR
  add(G2SensorKind::Tof, "TOF",   "VL53L4CX", "tof",      true,  gTofRunning,      gTofConnected,     tofG2FormatValue);
#else
  add(G2SensorKind::Tof, "TOF",   "VL53L4CX", "tof",      false, false, false,                         nullptr);
#endif

#if ENABLE_THERMAL_SENSOR
  add(G2SensorKind::Thermal, "THERM", "MLX90640", "thermal",  true,  gThermalRunning,  gThermalConnected, thermalG2FormatValue);
#else
  add(G2SensorKind::Thermal, "THERM", "MLX90640", "thermal",  false, false, false,                         nullptr);
#endif

#if ENABLE_APDS_SENSOR
  add(G2SensorKind::Apds, "APDS",  "APDS9960", "apds",     true,  gApdsRunning,     gApdsConnected,    apdsG2FormatValue);
#else
  add(G2SensorKind::Apds, "APDS",  "APDS9960", "apds",     false, false, false,                         nullptr);
#endif

#if ENABLE_GAMEPAD_SENSOR
  add(G2SensorKind::Input, "GAMEP", "Seesaw",   "gamepad",  true,  gInputRunning,  gInputConnected, gamepadG2FormatValue);
#elif ENABLE_ANO_ENCODER
  // Same row id ("gamepad") so the unified input commands (openinput /
  // inputautostart) and the registry remap to "input" keep working; only the
  // label, hardware name, formatter and live readout differ for the ANO.
  add(G2SensorKind::Input, "ANO",   "Encoder",  "gamepad",  true,  gInputRunning,  gInputConnected, anoG2FormatValue);
#else
  add(G2SensorKind::Input, "GAMEP", "Seesaw",   "gamepad",  false, false, false,                         nullptr);
#endif

#if ENABLE_RTC_SENSOR
  add(G2SensorKind::Rtc, "RTC",   "DS3231",   "rtc",      true,  gRtcRunning,      gRtcConnected,     rtcG2FormatValue);
#else
  add(G2SensorKind::Rtc, "RTC",   "DS3231",   "rtc",      false, false, false,                         nullptr);
#endif

#if ENABLE_GPS_SENSOR
  add(G2SensorKind::Gps, "GPS",   "PA1010D",  "gps",      true,  gGpsRunning,      gGpsConnected,     gpsG2FormatValue);
#else
  add(G2SensorKind::Gps, "GPS",   "PA1010D",  "gps",      false, false, false,                         nullptr);
#endif

#if ENABLE_PRESENCE_SENSOR
  add(G2SensorKind::Presence, "PRES",  "STHS34",   "presence", true,  gPresenceRunning, gPresenceConnected, presenceG2FormatValue);
#else
  add(G2SensorKind::Presence, "PRES",  "STHS34",   "presence", false, false, false,                         nullptr);
#endif

#if ENABLE_FM_RADIO
  add(G2SensorKind::FmRadio, "FM",    "RDA5807",  "fmradio",  true,  gFmRadioRunning,  gFmRadioConnected, fmG2FormatValue);
#else
  add(G2SensorKind::FmRadio, "FM",    "RDA5807",  "fmradio",  false, false, false,                         nullptr);
#endif

#if ENABLE_CAMERA_SENSOR
  add(G2SensorKind::Camera, "CAM",   "DVP",      "camera",     true,  gCameraRunning,   gCameraRunning,    nullptr);
#else
  add(G2SensorKind::Camera, "CAM",   "DVP",      "camera",     false, false, false,                         nullptr);
#endif

#if ENABLE_MICROPHONE
  {
    // Available at runtime iff a source is actually reachable (onboard PDM OR G2
    // glasses connected) — so on a PDM-less board the row appears only while the
    // glasses are up, and disappears when they drop. Sub-label tracks the source.
    const bool micAvail = audioAnySourceAvailable();
    const char* micSub = (audioGetSource() == AUDIO_SRC_G2_LEFT)   ? "G2"
                       : (audioGetSource() == AUDIO_SRC_LOCAL_PDM)  ? "PDM"
                       : audioSourceAvailable(AUDIO_SRC_LOCAL_PDM)  ? "PDM"
                       : audioSourceAvailable(AUDIO_SRC_G2_LEFT)    ? "G2"
                                                                    : "—";
    add(G2SensorKind::Microphone, "MIC", micSub, "microphone", micAvail, gMicRunning, micAvail, nullptr);
  }
#else
  add(G2SensorKind::Microphone, "MIC",   "PDM",      "microphone", false, false, false,                         nullptr);
#endif

#if ENABLE_OLED_DISPLAY
  add(G2SensorKind::Oled, "OLED",  "SSD1306",  "oled",     true,  gOledRunning,     gOledRunning,      nullptr);
#else
  add(G2SensorKind::Oled, "OLED",  "SSD1306",  "oled",     false, false, false,                         nullptr);
#endif

  // LED-as-device row (same decision that put it on the OLED's Sensors
  // submenu). Presence = the board pin — there is no ENABLE_NEOPIXEL macro,
  // and a soldered LED has no probeable "connected" signal, so compiled-in
  // means present. The value column shows brightness (the driver is
  // write-only — no readable color state); tapping drills into the LED
  // control sub-page (G2_Page_LED.cpp) instead of the generic sensor detail.
#if ENABLE_NEOPIXEL
  add(G2SensorKind::Led, "LED",   "NeoPixel", "led",      true,  true,             true,              ledG2FormatValue);
#else
  add(G2SensorKind::Led, "LED",   "NeoPixel", "led",      false, false, false,                         nullptr);
#endif

  if (outCount) *outCount = i;
}

// -----------------------------------------------------------------------------
// Public API
// -----------------------------------------------------------------------------

void g2BuildSensorList(char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';

  G2SensorRow rows[16];
  size_t count = 0;
  buildRows(rows, sizeof(rows) / sizeof(rows[0]), &count);

  // Count how many are "live" (probed successfully) for the header summary.
  size_t live = 0;
  size_t compiled = 0;
  for (size_t i = 0; i < count; i++) {
    if (rows[i].compiledIn) compiled++;
    if (rows[i].connected)  live++;
  }

  String s;
  s.reserve(256);
  {
    char hdr[32];
    snprintf(hdr, sizeof(hdr), "Sensors %u/%u of %u\n",
             (unsigned)live, (unsigned)compiled, (unsigned)count);
    s += hdr;
  }

  // One line per sensor, columns: LABEL  VALUE_OR_STATE
  // When the sensor is "on" and has a registered formatter, the second
  // column holds the live reading (e.g. "243mm", "Y91 P-3 R5", "fix 9").
  // Otherwise it falls back to the at-a-glance state word that matches
  // what the OLED sensor mode shows so the user can switch between
  // displays without mental retranslation.
  // Hardware part name dropped from on-lens rendering — keeping it
  // pushed the encoded pb body over the 253-byte single-fragment
  // ceiling (firmware doesn't reassemble multi-fragment CREATE; see
  // docs/G2_PROTOCOL.md). Hardware mapping stays in the CLI
  // (`g2sensors`) and web UI for users who need it.
  for (size_t i = 0; i < count; i++) {
    const G2SensorRow& r = rows[i];
    char value[14];
    if (r.compiledIn && r.connected && r.format) {
      r.format(value, sizeof(value));
    } else {
      // Status words chosen for clarity within the 12-char column.
      // "build: off" pairs symmetrically with the runtime "off" so a
      // user reading the column sees at a glance which is fixable from
      // the lens (toggle on) vs which requires a re-flash (rebuild
      // with ENABLE_<X>=1):
      //   build: off → ENABLE_<X> off at compile time (no driver in image)
      //   missing    → driver compiled in, user toggled on, probe failed
      //   off        → driver compiled in, user toggled off
      //   connected  → fallback if compiledIn && connected but no formatter
      const char* state =
          !r.compiledIn ? "build: off" :
          r.connected   ? "connected"  :
          r.enabled     ? "missing"    :
                          "off";
      snprintf(value, sizeof(value), "%s", state);
    }
    char line[24];
    // 6-char label column for alignment. G2 ASCII font is roughly
    // monospace; tabs render unpredictably so spaces it is.
    snprintf(line, sizeof(line), "%-6s %s\n", r.label, value);
    s += line;
  }

  // Truncate cleanly into caller's buffer. snprintf-style guarantee.
  strlcpy(out, s.c_str(), cap);
}

// -----------------------------------------------------------------------------
// Interactive Sensors page — landing list + per-sensor detail
// -----------------------------------------------------------------------------
// Two-level navigation:
//   LIST   — one row per compiled sensor, tap drills in.
//   DETAIL — back / Auto Start: ON|OFF / live value (single sample). Tap
//            "Auto Start" toggles the auto-start setting via the feature
//            registry, persists, and re-renders.
//
// Non-compiled sensors are filtered out by buildRows(includeStubs=false)
// so the operator can't tap into a row that wraps a no-op.

enum SensorsLevel : uint8_t {
  SENSORS_LEVEL_LIST   = 0,
  SENSORS_LEVEL_DETAIL = 1,   // camera (static multi-action list)
  SENSORS_LEVEL_LIVE   = 2,   // generic non-camera sensor: live readout compound
};
static SensorsLevel sSensorsLevel    = SENSORS_LEVEL_LIST;
// The sensor whose detail is open. A kind, not a row index: the row list is
// rebuilt on every use and the MIC row comes and goes with its audio source,
// which moves the rows after it.
static G2SensorKind sSensorsDetailKind = G2SensorKind::Imu;

#if ENABLE_CAMERA_SENSOR
// Set when CAM ON was submitted (`opencamera async`); cleared by the cam_power
// post-hook (g2SensorsOnCameraPowerDone) or by a refused start
// (onCameraRuntimeDone). Avoids "not connected" on Capture/Stream while
// initCamera() is still running.
static bool sG2SensorsCamAsyncStartPending = false;
#endif

// Ignore repeat taps on the detail "Auto Start" row (idx 1) for this long.
// Lens list events can fire twice (L/R) or in quick bursts; camera/mic
// start/stop is expensive and should not thrash.
static constexpr uint32_t kSensorsDetailToggleDebounceMs = 600;
static uint32_t           sSensorsDetailToggleLastMs     = 0;

// Row buffers for both levels — large enough for any of the layouts.
// 16 sensors × 32 chars + headroom is ample; sized by the existing
// buildRows() max output.
#define SENSORS_MAX_ROWS  16
#define SENSORS_ROW_LEN   40
EXT_RAM_BSS_ATTR static char        gSensorsRows[SENSORS_MAX_ROWS][SENSORS_ROW_LEN];
static const char* sSensorsRowPtrs[SENSORS_MAX_ROWS];

// The sensor each row of the LIST level was drawn for (the row after the back
// row is entry 0), recorded once the lens accepted the list: a tap opens the
// sensor its row named, also when the row list changed since the draw.
EXT_RAM_BSS_ATTR static G2SensorKind sSensorsListKinds[SENSORS_MAX_ROWS];
static size_t sSensorsListKindCount = 0;

// Position of `kind` in a row list, or `count` when it is not listed.
static size_t sensorRowPos(const G2SensorRow* rows, size_t count, G2SensorKind kind) {
  for (size_t i = 0; i < count; i++) {
    if (rows[i].kind == kind) return i;
  }
  return count;
}

// Format a list-level row: "IMU   on" / "TOF   missing" / etc. The
// state column matches the legacy text-dump's vocabulary so a user
// switching between displays sees the same words.
static void formatListRow(char* dst, size_t cap, const G2SensorRow& r) {
  char value[14];
  if (r.connected && r.format) {
    r.format(value, sizeof(value));
  } else {
    const char* state =
        r.connected ? "connected" :
        r.enabled   ? "missing"   :
                      "off";
    snprintf(value, sizeof(value), "%s", state);
  }
  snprintf(dst, cap, "%-6s %s", r.label, value);
}

void g2ShowSensorsMenu() {
  // Filter mode: only compiled-in sensors get a row. The wizard / web
  // UI / legacy text dump can still surface "build: off" entries; the
  // interactive lens page only shows what the user can actually open.
  G2SensorRow rows[SENSORS_MAX_ROWS];
  size_t count = 0;
  buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);

  size_t out = 0;
  strlcpy(gSensorsRows[out], "<- Main Menu", SENSORS_ROW_LEN);
  sSensorsRowPtrs[out] = gSensorsRows[out];
  out++;

  G2SensorKind kinds[SENSORS_MAX_ROWS] = {};
  size_t kindCount = 0;
  if (count == 0) {
    snprintf(gSensorsRows[out], SENSORS_ROW_LEN,
             "(no sensors compiled in)");
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;
  } else {
    for (size_t i = 0; i < count && out < SENSORS_MAX_ROWS; i++) {
      formatListRow(gSensorsRows[out], SENSORS_ROW_LEN, rows[i]);
      sSensorsRowPtrs[out] = gSensorsRows[out];
      kinds[kindCount++] = rows[i].kind;
      out++;
    }
  }

  // The LIST level, its row -> sensor map and the SENSORS page become live
  // only once the lens accepted these rows; a refused render leaves the
  // visible page in charge.
  if (!g2ShowListPageAndPublish(sSensorsRowPtrs, out, [&] {
        sSensorsLevel = SENSORS_LEVEL_LIST;
        for (size_t i = 0; i < kindCount; i++) sSensorsListKinds[i] = kinds[i];
        sSensorsListKindCount = kindCount;
        g2SetHijackPage(G2_HIJACK_PAGE_SENSORS);
      })) {
    DEBUG_G2F("[G2] Sensors menu not shown");
    return;
  }
  DEBUG_G2F("[G2] Sensors menu shown (%u compiled rows)", (unsigned)count);
}

static const FeatureEntry* sensorFeature(const G2SensorRow& r);

// Detail page — kicks in when the user taps a sensor row from the
// landing list. Layout (toggle at top so the actionable row is the
// first thing under the back button):
//   0: <- Sensors
//   1: Auto Start: ON|OFF (toggle)
//   2: <hardware name> (e.g. BNO055 — info-only)
//   3: <label>: <live value> | <state word>
// Returns true when the detail (live or static) is on the lens and its level
// is live; false leaves the previous level and page routing the visible rows.
static bool showSensorDetail(const G2SensorRow& r) {
#if ENABLE_CAMERA_SENSOR
  const bool isCameraLive = (r.kind == G2SensorKind::Camera);
#else
  const bool isCameraLive = false;
#endif
  // Non-camera sensors render as a LIVE compound (selectable list + a per-tick
  // live readout) instead of the static list built below. Camera keeps its
  // multi-action static detail (Capture/Stream/Settings). The LIVE level
  // becomes live only once the live page started (g2ShowSensorLive claims the
  // SENSORS page itself); until then taps keep the visible page's routing. On
  // spawn failure nothing is committed and we fall through to the static
  // render so the page never goes blank; it publishes DETAIL only if shown.
  if (!isCameraLive) {
    if (g2ShowSensorLive()) {
      sSensorsLevel = SENSORS_LEVEL_LIVE;
      return true;
    }
    DEBUG_G2F("[G2] sensor-live start failed for '%s' — static detail fallback",
              r.label);
  }
  size_t out = 0;
  // A refused toggle (or camera recording, see the stream's Rec row) shows
  // its reason in the back row of the redraw that follows it.
  g2LensNoticeBackRow(G2_HIJACK_PAGE_SENSORS, "<- Hardware",
                      gSensorsRows[out], SENSORS_ROW_LEN);
  sSensorsRowPtrs[out] = gSensorsRows[out];
  out++;

  // Toggle row — look up the feature's persisted bool. Some sensors
  // don't have an auto-start setting wired in the registry (legacy /
  // always-on); render "n/a" for those so the row still shows up
  // consistently but doesn't pretend to be tappable.
  const FeatureEntry* feat = sensorFeature(r);
  bool* autoStartPtr = (feat && feat->enabledSetting) ? feat->enabledSetting
                                                      : nullptr;

#if ENABLE_CAMERA_SENSOR
  const bool isCamera = (r.kind == G2SensorKind::Camera);
#else
  const bool isCamera = false;
#endif

  // For sensors with a runtime start/stop wired (camera, microphone),
  // the toggle row reflects live state directly: "<LABEL>: ON|OFF".
  // For everything else the user is really setting a boot preference,
  // so keep the explicit "Auto Start: ..." wording so they don't
  // expect the toggle to take effect immediately on those.
  bool labelAsLiveState = isCamera;
  bool isMic            = false;
#if ENABLE_MICROPHONE
  isMic = (r.kind == G2SensorKind::Microphone);
  if (isMic) labelAsLiveState = true;
#endif

  if (autoStartPtr) {
    if (isMic) {
      // MIC toggle row — live I2S state only. PDM has no probeable
      // "connected" signal (no chip ID, no I2C address — just a
      // clock+data slave), so we don't try to express hardware
      // presence here. The legacy "Connected | Disconnected" half
      // of this row was driven by the warmup-data heuristic, which
      // was misleading whenever the mic was off (warmup had never
      // run → row claimed "Disconnected" even when the mic chip
      // was physically present and would work fine on toggle).
      // Plain "MIC: On" / "MIC: Off" matches what tap actually
      // controls and stops over-promising what we know.
      snprintf(gSensorsRows[out], SENSORS_ROW_LEN,
               "MIC: %s",
               r.enabled ? "On" : "Off");
    } else if (labelAsLiveState) {
      // Show live state (r.enabled = gCameraRunning / gMicRunning),
      // not the auto-start preference. The toggle action flips both
      // the live state AND the boot preference, so the visible row
      // also reflects starts/stops triggered from the web UI, the
      // CLI, ESP-NOW peers, or anything else that calls
      // initCamera() / stopCamera() directly.
      snprintf(gSensorsRows[out], SENSORS_ROW_LEN,
               "%s: %s", r.label, r.enabled ? "ON" : "OFF");
    } else {
      snprintf(gSensorsRows[out], SENSORS_ROW_LEN,
               "Auto Start: %s", *autoStartPtr ? "ON" : "OFF");
    }
  } else {
    snprintf(gSensorsRows[out], SENSORS_ROW_LEN, "Auto Start: n/a");
  }
  sSensorsRowPtrs[out] = gSensorsRows[out];
  out++;

  if (isCamera) {
    // CAM-specific layout. Capture pushes a single frame; Stream
    // loops capture+push until the user double-taps to stop. The
    // hardware row stays informational.
    //
    //   1: CAM: ON|OFF      (toggle)
    //   2: Capture          (one-shot frame)
    //   3: Stream           (continuous, ~0.4 fps)
    //   4: HW: <chip>
    //   5: Settings >
    strlcpy(gSensorsRows[out], "Capture", SENSORS_ROW_LEN);
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;

    strlcpy(gSensorsRows[out], "Stream", SENSORS_ROW_LEN);
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;

    snprintf(gSensorsRows[out], SENSORS_ROW_LEN, "HW: %s", r.hardware);
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;

    strlcpy(gSensorsRows[out], "Settings >", SENSORS_ROW_LEN);
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;
  } else {
    // Generic layout for non-camera sensors: HW row then the live
    // value row. Tap on the value row is info-only for now. MIC
    // skips the value row — its info is already folded into the
    // merged toggle row above (see the isMic branch).
    //
    //   1: Auto Start: ON|OFF (or "<LABEL>: ON|OFF" for live-toggle features)
    //   2: HW: <chip>
    //   3: <LABEL>: <live value>           — skipped for MIC
    snprintf(gSensorsRows[out], SENSORS_ROW_LEN, "HW: %s", r.hardware);
    sSensorsRowPtrs[out] = gSensorsRows[out];
    out++;

    if (!isMic) {
      char value[24];
      if (r.connected && r.format) {
        r.format(value, sizeof(value));
      } else {
        snprintf(value, sizeof(value), "%s",
                 r.connected ? "connected" :
                 r.enabled   ? "missing"   :
                               "off");
      }
      snprintf(gSensorsRows[out], SENSORS_ROW_LEN, "%s: %s", r.label, value);
      sSensorsRowPtrs[out] = gSensorsRows[out];
      out++;
    }
  }

  if (!g2ShowListPageAndPublish(sSensorsRowPtrs, out, [] {
        sSensorsLevel = SENSORS_LEVEL_DETAIL;
        g2SetHijackPage(G2_HIJACK_PAGE_SENSORS);
      })) {
    DEBUG_G2F("[G2] Sensors detail for '%s' not shown", r.label);
    return false;
  }
  DEBUG_G2F("[G2] Sensors detail shown for '%s' (autoStart=%s, layout=%s)",
            r.label,
            autoStartPtr ? (*autoStartPtr ? "on" : "off") : "n/a",
            isCamera ? "camera" : "generic");
  return true;
}

// Map a G2 sensor-row featureId to its feature-registry entry. The input
// device's row id is "gamepad", but the registry entry is the unified "input"
// (gamepad/ANO) entry that owns gSettings.inputAutoStart — so remap it.
// Everything else matches the registry id 1:1.
static const FeatureEntry* sensorFeature(const G2SensorRow& r) {
  if (r.kind == G2SensorKind::Input) return getFeatureById("input");
  return getFeatureById(r.featureId);
}

// Build a sensor's runtime start/stop CLI command. Most i2c sensors use
// open<id>/close<id>; the input device is the exception (openinput/closeinput).
// NOTE: FM used to be special-cased to open/closefm — commands that do NOT
// exist (the registered names are openfmradio/closefmradio, which the generic
// form below produces). Never hit on hardware because ENABLE_FM_RADIO builds
// hadn't shipped; the FM row now drills into the tuner page anyway.
static void sensorRuntimeCmd(const G2SensorRow& r, bool open, char* out, size_t cap) {
  const char* verb = open ? "open" : "close";
  if (r.kind == G2SensorKind::Input) snprintf(out, cap, "%sinput", verb);
  else                               snprintf(out, cap, "%s%s", verb, r.featureId);
}

// Build a sensor's PERSISTED auto-start command. The command + value format
// vary by device: the input device uses inputautostart, camera/mic/OLED their
// own autostart commands, and the i2c data sensors use
// "sensorautostart <id> <on|off>". Using the generic form for OLED is what
// produced "Unknown sensor".
static void sensorAutostartCmd(const G2SensorRow& r, bool on, char* out, size_t cap) {
  const char* v = on ? "on" : "off";
  switch (r.kind) {
    case G2SensorKind::Input:      snprintf(out, cap, "inputautostart %s", v); return;
    case G2SensorKind::Camera:     snprintf(out, cap, "cameraautostart %s", v); return;
    case G2SensorKind::Microphone: snprintf(out, cap, "micautostart %s", v); return;
    case G2SensorKind::Oled:       snprintf(out, cap, "oledautostart %d", on ? 1 : 0); return;
    default:                       snprintf(out, cap, "sensorautostart %s %s", r.featureId, v); return;
  }
}

#if ENABLE_GAMEPAD_SENSOR
// Render one diamond button into a fixed 3-char field: "[X]" pressed,
// " X " released — equal width keeps the ASCII layout aligned.
static void gpCell(bool pressed, char letter, char* dst4) {
  dst4[0] = pressed ? '[' : ' ';
  dst4[1] = letter;
  dst4[2] = pressed ? ']' : ' ';
  dst4[3] = '\0';
}

// ASCII-art gamepad for the live readout — a 3x3 joystick grid (the 'o' moves
// with the stick), an X/Y/A/B diamond, and Sel/Start, echoing the web card.
// Buttons are active-low (bit clear == pressed). Joystick is raw 0..1023,
// centre ~512; the trailing "x.. y.." line is for tuning the deadzone /
// up-down-left-right mapping (tell me if a direction is flipped).
static void g2BuildGamepadArt(char* out, size_t cap) {
  InputCache input{};
  if (!(inputCacheSnapshot(input, 5) && input.dataValid)) {
    snprintf(out, cap, "Gamepad\n(reading...)");
    return;
  }
  const uint32_t b = input.buttons;
  char X[4], Y[4], A[4], B[4];
  gpCell((b & GAMEPAD_BUTTON_X) == 0, 'X', X);
  gpCell((b & GAMEPAD_BUTTON_Y) == 0, 'Y', Y);
  gpCell((b & GAMEPAD_BUTTON_A) == 0, 'A', A);
  gpCell((b & GAMEPAD_BUTTON_B) == 0, 'B', B);
  const char* sel = ((b & GAMEPAD_BUTTON_SELECT) == 0) ? "[Sel]" : " Sel ";
  const char* sta = ((b & GAMEPAD_BUTTON_START)  == 0) ? "[Start]" : " Start ";

  // Joystick zone grid. GRID×GRID zones via an even linear split of the raw
  // 0..1023 range — finer = more accurate. Columns are spaced (". . ." not
  // "...") so the dot pattern is ~square on the lens: the font's line-height
  // is ~1.7x the char width, so without horizontal spacing GRID columns render
  // much narrower than GRID rows are tall. Bump GRID to taste.
  constexpr int GRID = 5;
  constexpr int DOT_GAP = 3;                        // spaces between dots — squares the grid
  constexpr int GW = GRID + (GRID - 1) * DOT_GAP;   // grid-line width in chars
  auto zone = [](int v) {
    int z = (v * GRID) / 1024;
    return z < 0 ? 0 : (z >= GRID ? GRID - 1 : z);
  };
  const int col = zone(input.joyX);
  const int row = (GRID - 1) - zone(input.joyY);   // invert Y: up = top

  // Sel/Start get their own header line (off the diamond) so X/Y/A/B can be a
  // roomy, evenly-spaced diamond beside the centre rows of the zone grid:
  //    [Sel]   [Start]
  //   . . . . .
  //   . . . . .     X
  //   . . o . .   Y     A
  //   . . . . .     B
  //   . . . . .
  size_t off = 0;
  if (off < cap) off += snprintf(out + off, cap - off, " %s   %s\n", sel, sta);
  for (int r = 0; r < GRID; r++) {
    // Dots spaced DOT_GAP apart so the grid reads ~square (the lens font's
    // line-height spans several char-widths, so unspaced columns look skinny).
    char gline[GW + 1];
    for (int k = 0; k < GW; k++) gline[k] = ' ';
    for (int c = 0; c < GRID; c++) gline[c * (1 + DOT_GAP)] = (r == row && c == col) ? 'o' : '.';
    gline[GW] = '\0';

    // X/Y/A/B as a roomy diamond beside the grid's centre rows (X top, Y/A
    // spread, B bottom — spread wide so it doesn't collapse to a vertical line).
    char seg[24] = "";
    if      (r == 1) snprintf(seg, sizeof seg, "    %s", X);         //       X    (top)
    else if (r == 2) snprintf(seg, sizeof seg, "%s    %s", Y, A);    //   Y     A  (mid)
    else if (r == 3) snprintf(seg, sizeof seg, "    %s", B);         //       B    (bottom)

    if (off < cap) off += snprintf(out + off, cap - off, "%s  %s\n", gline, seg);
  }
  if (off < cap) snprintf(out + off, cap - off, "x%d y%d", input.joyX, input.joyY);
}
#endif  // ENABLE_GAMEPAD_SENSOR

#if ENABLE_ANO_ENCODER
// Render one button into a fixed 3-char field: "[U]" pressed, " U " released —
// equal width keeps the cross aligned (mirror of the gamepad's gpCell).
static void anoCell(bool pressed, char letter, char* dst4) {
  dst4[0] = pressed ? '[' : ' ';
  dst4[1] = letter;
  dst4[2] = pressed ? ']' : ' ';
  dst4[3] = '\0';
}

// ASCII-art ANO rotary encoder for the live readout — the rotary wheel (live
// position and spin direction) over a 5-way D-pad cross (Up/Down/Left/Right +
// centre IN press) plus the virtual START chord, echoing the gamepad card's
// structure. Buttons are active-high in the ANO_BTN_* layout. The trailing
// "d.. b.." line is raw tuning info.
//   Wheel:42 +
//        [U]
//    [L] [O] [R]
//        [D]
//       [Start]
//   d+1 b0x02
static void g2BuildAnoArt(char* out, size_t cap) {
  AnoEncoderCache ano{};
  if (!(anoEncoderCacheSnapshot(ano, 5) && ano.dataValid)) {
    snprintf(out, cap, "Encoder\n(reading...)");
    return;
  }
  const long     pos  = (long)ano.encoderPosition;
  const uint32_t b    = ano.buttons;

  // Spin direction since the last render. Unlike a joystick the wheel has no
  // absolute "rest" position — movement is the signal — so we diff against the
  // previous render. The static cache survives across the 1 Hz live ticks;
  // the first render after open shows no direction.
  static long sLastPos = 0;
  static bool sHavePos = false;
  char dir = ' ';
  if (sHavePos) dir = (pos > sLastPos) ? '+' : (pos < sLastPos) ? '-' : ' ';
  sLastPos = pos;
  sHavePos = true;

  char U[4], D[4], L[4], R[4], C[4];
  anoCell(b & ANO_BTN_UP,    'U', U);
  anoCell(b & ANO_BTN_DOWN,  'D', D);
  anoCell(b & ANO_BTN_LEFT,  'L', L);
  anoCell(b & ANO_BTN_RIGHT, 'R', R);
  anoCell(b & ANO_BTN_IN,    'O', C);   // centre / select press
  const char* start = (b & ANO_VIRT_START) ? "[Start]" : " Start ";

  snprintf(out, cap,
           "Wheel:%ld %c\n"
           "    %s\n"
           "%s %s %s\n"
           "    %s\n"
           "   %s\n"
           "d%+ld b0x%02lX",
           pos, dir,
           U,
           L, C, R,
           D,
           start,
           (long)ano.encoderDelta, (unsigned long)(b & 0xFFu));
}
#endif  // ENABLE_ANO_ENCODER

#if ENABLE_RTC_SENSOR
// Dedicated multi-line RTC readout — weekday + full date, HH:MM:SS (the live
// page ticks at 1 Hz, so the seconds advance), and the chip temperature.
// Richer than rtcG2FormatValue's HH:MM landing-list value, which has to fit a
// narrow column. No "°" glyph — the lens font drops uncommon symbols.
// Local time, as the landing row: rtcLocalTime carries the date and the
// weekday across midnight with the timezone setting.
//   Sun 2026-06-07
//      14:30:52
//   Temp: 24.5 C
static const char* kRtcDow[8] = { "?", "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static void g2BuildRtcReadout(char* out, size_t cap) {
  RtcCache rtc{};
  if (!(rtcCacheSnapshot(rtc, 5) && rtc.dataValid)) {
    snprintf(out, cap, "RTC\n(reading...)");
    return;
  }
  const RtcDateTime t = rtcLocalTime(&rtc.dateTime);
  const uint8_t dow = (t.dayOfWeek >= 1 && t.dayOfWeek <= 7) ? t.dayOfWeek : 0;
  snprintf(out, cap,
           "%s %04u-%02u-%02u\n"
           "   %02u:%02u:%02u\n"
           "Temp: %.1f C",
           kRtcDow[dow], (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
           (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second,
           (double)rtc.temperature);
}
#endif  // ENABLE_RTC_SENSOR

#if ENABLE_IMU_SENSOR
// Orientation (Euler yaw/pitch/roll), accel & gyro vectors, chip temp.
static void g2BuildImuReadout(char* out, size_t cap) {
  ImuCache imu{};
  if (!(imuCacheSnapshot(imu, 5) && imu.imuDataValid)) { snprintf(out, cap, "IMU\n(reading...)"); return; }
  // Without a heading, yaw counts from the IMU's start: marked relative.
  snprintf(out, cap,
           "Yaw  : %d%s\n"
           "Pitch: %d\n"
           "Roll : %d\n"
           "Acc %.1f %.1f %.1f\n"
           "Gyr %.1f %.1f %.1f\n"
           "Temp: %.0f C",
           (int)imu.oriYaw, imu.hasHeading ? "" : " rel", (int)imu.oriPitch, (int)imu.oriRoll,
           (double)imu.accelX, (double)imu.accelY, (double)imu.accelZ,
           (double)imu.gyroX, (double)imu.gyroY, (double)imu.gyroZ,
           (double)imu.imuTemp);
}
#endif  // ENABLE_IMU_SENSOR

#if ENABLE_TOF_SENSOR
// Per-object distance (mm) + range status, first 3 detected objects.
static void g2BuildTofReadout(char* out, size_t cap) {
  TofCache tof{};
  if (!(tofCacheSnapshot(tof, 5) && tof.tofDataValid)) { snprintf(out, cap, "TOF\n(reading...)"); return; }
  if (tof.tofTotalObjects <= 0) { snprintf(out, cap, "Objects: 0\n(nothing in range)"); return; }
  size_t off = 0;
  off += snprintf(out + off, cap - off, "Objects: %d", tof.tofTotalObjects);
  int shown = tof.tofTotalObjects > 3 ? 3 : tof.tofTotalObjects;
  for (int i = 0; i < shown && off < cap; i++) {
    off += snprintf(out + off, cap - off, "\n#%d %dmm st%d",
                    i + 1, tof.tofObjects[i].distance_mm, tof.tofObjects[i].status);
  }
}
#endif  // ENABLE_TOF_SENSOR

#if ENABLE_APDS_SENSOR
// Proximity, RGBC colour channels, and last gesture code.
static void g2BuildApdsReadout(char* out, size_t cap) {
  ApdsCache apds{};
  if (!(apdsCacheSnapshot(apds, 5) && apds.apdsDataValid)) { snprintf(out, cap, "APDS\n(reading...)"); return; }
  snprintf(out, cap,
           "Prox: %u\n"
           "R:%u G:%u B:%u\n"
           "Clear: %u\n"
           "Gesture: %u",
           (unsigned)apds.apdsProximity,
           (unsigned)apds.apdsRed, (unsigned)apds.apdsGreen,
           (unsigned)apds.apdsBlue, (unsigned)apds.apdsClear,
           (unsigned)apds.apdsGesture);
}
#endif  // ENABLE_APDS_SENSOR

#if ENABLE_GPS_SENSOR
// Fix status + satellites, and (when fixed) lat/lon/altitude/speed.
static void g2BuildGpsReadout(char* out, size_t cap) {
  GpsCache gps{};
  if (!(gpsCacheSnapshot(gps, 5) && gps.dataValid)) { snprintf(out, cap, "GPS\n(reading...)"); return; }
  if (!gps.hasFix) {
    snprintf(out, cap, "Fix: no\nSats: %u\n(acquiring...)", (unsigned)gps.satellites);
    return;
  }
  snprintf(out, cap,
           "Fix: yes (%u)\n"
           "Sats: %u\n"
           "%.4f\n"
           "%.4f\n"
           "Alt:%.0fm Sp:%.1f",
           (unsigned)gps.fixQuality, (unsigned)gps.satellites,
           (double)gps.latitude, (double)gps.longitude,
           (double)gps.altitude, (double)gps.speed);
}
#endif  // ENABLE_GPS_SENSOR

#if ENABLE_PRESENCE_SENSOR
// Presence / motion flags + raw values, plus ambient & object temps.
static void g2BuildPresenceReadout(char* out, size_t cap) {
  PresenceCache presence{};
  if (!(presenceCacheSnapshot(presence, 5) && presence.dataValid)) { snprintf(out, cap, "Presence\n(reading...)"); return; }
  snprintf(out, cap,
           "Presence: %s\n"
           "Motion: %s\n"
           "Pval:%d Mval:%d\n"
           "Amb: %.1f C\n"
           "Obj: %.1f C",
           presence.presenceDetected ? "yes" : "no",
           presence.motionDetected ? "yes" : "no",
           (int)presence.presenceValue, (int)presence.motionValue,
           (double)presence.ambientTemp, (double)presence.compObjectTemp);
}
#endif  // ENABLE_PRESENCE_SENSOR

#if ENABLE_FM_RADIO
// Tuned frequency, volume, stereo/mute, signal (RSSI/SNR), RDS station name.
static void g2BuildFmReadout(char* out, size_t cap) {
  FmRadioCache fmRadio{};
  if (!(fmRadioCacheSnapshot(fmRadio, 5) && fmRadio.dataValid)) { snprintf(out, cap, "FM\n(reading...)"); return; }
  const char* mode = fmRadio.muted ? "Muted"
                   : fmRadio.stereo ? "Stereo" : "Mono";
  snprintf(out, cap,
           "%u.%u MHz\n"
           "Vol:%u %s\n"
           "RSSI:%u SNR:%u\n"
           "Name:%.8s",
           (unsigned)(fmRadio.frequency / 100u),
           (unsigned)((fmRadio.frequency % 100u) / 10u),
           (unsigned)fmRadio.volume, mode,
           (unsigned)fmRadio.rssi, (unsigned)fmRadio.snr,
           fmRadio.stationName[0] ? fmRadio.stationName : "--");
}
#endif  // ENABLE_FM_RADIO

// Multi-line LIVE readout for the sensor the user drilled into
// (sSensorsDetailKind). Consumed by renderSensorDetailLive() in
// G2_Glasses.cpp and refreshed every live tick (UPDATE_TEXT on the readout
// child only — the list child / selection is untouched). This is the
// content layer; the compound/transport lives in G2_Glasses.cpp next to
// the MIC-detail equivalent (renderMicDetailLive).
//
// Gamepad gets a full multi-value readout; the other sensors currently
// fall back to "<label>: <single value>" via their existing one-line
// formatters until each gets a fleshed-out multi-line readout.
static void buildSensorReadoutState(char* out, size_t cap);

// The live readout child. The Run / Auto Start / Sync clock / Source rows keep
// their labels until the page is drawn again, so a refused tap's reason
// ("Needs an admin") shows on top of the readout for a few seconds.
void g2BuildSensorReadout(char* out, size_t cap) {
  if (!out || cap == 0) return;
  char notice[kG2NoticeMax];
  if (!g2LensNoticePeek(G2_HIJACK_PAGE_SENSORS, notice, sizeof(notice))) {
    buildSensorReadoutState(out, cap);
    return;
  }
  const int used = snprintf(out, cap, "%s\n", notice);
  if (used > 0 && (size_t)used < cap) buildSensorReadoutState(out + used, cap - (size_t)used);
}

static void buildSensorReadoutState(char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';

  G2SensorRow rows[SENSORS_MAX_ROWS];
  size_t count = 0;
  buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
  const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
  if (pos >= count) { snprintf(out, cap, "(no sensor)"); return; }
  const G2SensorRow& r = rows[pos];

  // Not running → there is no live data, and the per-sensor cache mutex may
  // not even be created yet (it's made when the task starts). Don't read it;
  // tell the user to start the sensor via the Run row.
  if (!r.enabled) {
    snprintf(out, cap, "%s\nstopped\ntap Run to start", r.label);
    return;
  }

#if ENABLE_GAMEPAD_SENSOR
  if (r.kind == G2SensorKind::Input) {
    g2BuildGamepadArt(out, cap);
    return;
  }
#elif ENABLE_ANO_ENCODER
  if (r.kind == G2SensorKind::Input) {   // same row id; ANO is the active input driver
    g2BuildAnoArt(out, cap);
    return;
  }
#endif

#if ENABLE_RTC_SENSOR
  if (r.kind == G2SensorKind::Rtc) {
    g2BuildRtcReadout(out, cap);
    return;
  }
#endif
#if ENABLE_IMU_SENSOR
  if (r.kind == G2SensorKind::Imu)      { g2BuildImuReadout(out, cap);      return; }
#endif
#if ENABLE_TOF_SENSOR
  if (r.kind == G2SensorKind::Tof)      { g2BuildTofReadout(out, cap);      return; }
#endif
#if ENABLE_APDS_SENSOR
  if (r.kind == G2SensorKind::Apds)     { g2BuildApdsReadout(out, cap);     return; }
#endif
#if ENABLE_GPS_SENSOR
  if (r.kind == G2SensorKind::Gps)      { g2BuildGpsReadout(out, cap);      return; }
#endif
#if ENABLE_PRESENCE_SENSOR
  if (r.kind == G2SensorKind::Presence) { g2BuildPresenceReadout(out, cap); return; }
#endif
#if ENABLE_FM_RADIO
  if (r.kind == G2SensorKind::FmRadio)  { g2BuildFmReadout(out, cap);       return; }
#endif

  // Generic fallback — single most-useful value via the existing formatter.
  char value[24];
  if (r.connected && r.format) {
    r.format(value, sizeof(value));
  } else {
    snprintf(value, sizeof(value), "%s",
             r.connected ? "connected" : r.enabled ? "missing" : "off");
  }
  snprintf(out, cap, "%s: %s", r.label, value);
}

// List rows for the LIVE sensor-detail compound. Index order MUST match the
// SENSORS_LEVEL_LIVE tap handler:
//   idx 0 = <- Sensors (back)
//   idx 1 = Run: ON/OFF        (runtime start/stop — reflects live state)
//   idx 2 = Auto Start: ON/OFF (persisted boot preference)
//   idx 3 = Sync clock         (RTC ONLY — pull RTC time into the system clock)
// The RTC row makes the count VARIABLE (3 for most sensors, 4 for RTC); the
// featureId=="rtc" guard here MUST match the one in the tap handler, or a
// non-RTC sensor grows a bogus row / the index map shifts.
// Pointers reference the shared gSensorsRows buffers — valid until the next
// call. Returns the row count. Consumed by renderSensorDetailLive().
size_t g2BuildSensorLiveList(const char** outRows, size_t maxRows) {
  if (!outRows || maxRows == 0) return 0;
  size_t n = 0;

  G2SensorRow rows[SENSORS_MAX_ROWS];
  size_t count = 0;
  buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
  const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
  const G2SensorRow* r = (pos < count) ? &rows[pos] : nullptr;

  strlcpy(gSensorsRows[0], "<- Hardware", SENSORS_ROW_LEN);
  outRows[n++] = gSensorsRows[0];

  if (n < maxRows) {  // idx 1 — runtime Start/Stop (live enabled state)
    snprintf(gSensorsRows[1], SENSORS_ROW_LEN, "Run: %s",
             (r && r->enabled) ? "ON" : "OFF");
    outRows[n++] = gSensorsRows[1];
  }

  if (n < maxRows) {  // idx 2 — auto-start (persisted boot preference)
    const FeatureEntry* feat = r ? sensorFeature(*r) : nullptr;
    bool* autoPtr = (feat && feat->enabledSetting) ? feat->enabledSetting : nullptr;
    if (autoPtr) snprintf(gSensorsRows[2], SENSORS_ROW_LEN, "Auto Start: %s",
                          *autoPtr ? "ON" : "OFF");
    else         snprintf(gSensorsRows[2], SENSORS_ROW_LEN, "Auto Start: n/a");
    outRows[n++] = gSensorsRows[2];
  }

  if (n < maxRows && r && r->kind == G2SensorKind::Rtc) {  // idx 3 — RTC only
    snprintf(gSensorsRows[3], SENSORS_ROW_LEN, "Sync clock");
    outRows[n++] = gSensorsRows[3];
  }
#if ENABLE_MICROPHONE
  // idx 3 — microphone only: source selector. Tap cycles the preference among
  // auto + currently-available sources (see the SENSORS_LEVEL_LIVE tap handler).
  if (n < maxRows && r && r->kind == G2SensorKind::Microphone) {
    snprintf(gSensorsRows[3], SENSORS_ROW_LEN, "Source: %s", gSettings.micSource.c_str());
    outRows[n++] = gSensorsRows[3];
  }
#endif
  return n;
}

void g2ReshowSensorsDetail() {
  // Rebuild the filtered roster and find the open sensor in it again, then
  // re-enter showSensorDetail with its row.
  G2SensorRow rows[SENSORS_MAX_ROWS];
  size_t count = 0;
  buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
  const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
  if (pos >= count) {
    // The sensor is no longer listed — fall back to the landing list.
    g2ShowSensorsMenu();
    return;
  }
  showSensorDetail(rows[pos]);
}

// Render of the redraws queued by the camera power hook, the mic runtime
// completion and the Auto Start saves; runs on the lens applier. The applier
// has already dropped the job if a page change moved the menu generation past
// its cookie. Moves inside the Sensors page keep the generation, so the level
// is checked here.
// A tap that races this render either has its swap in flight (this render is
// refused and publishes nothing) or has already published its page/level.
static void redrawSensorsDetailIfCurrent() {
  if (sSensorsLevel != SENSORS_LEVEL_DETAIL) return;
  if (g2GetHijackPage() != G2_HIJACK_PAGE_SENSORS) return;
  g2ReshowSensorsDetail();
}

// Completion of a detail-level Auto Start save: redraw from the committed
// setting, so the row shows the new value, or the old one with the refusal's
// reason in the back row (g2LensNoticeBackRow).
static void onSensorsDetailSaveDone(bool /*ok*/, const char* /*result*/,
                                    const G2CmdCookie& cookie, void* /*userData*/) {
  (void)g2EnqueueRedraw(cookie, redrawSensorsDetailIfCurrent, "Sensors auto-start save");
}

#if ENABLE_CAMERA_SENSOR || ENABLE_MICROPHONE
// The save chained after an accepted camera/mic runtime change. Its success
// needs no redraw of its own (the runtime completion or the camera post-hook
// draws the new state); a refusal redraws so the back row shows its reason.
static void onSensorsChainedSaveDone(bool ok, const char* result,
                                     const G2CmdCookie& cookie, void* /*userData*/) {
  if (!g2ReplyRefused(ok, result)) return;
  (void)g2EnqueueRedraw(cookie, redrawSensorsDetailIfCurrent, "Sensors auto-start refused");
}
#endif

#if ENABLE_MICROPHONE
// After openmic/closemic: persist micautostart only if runtime succeeded,
// then queue a redraw so Auto Start / Run rows match gMicRunning.
// userData = (uintptr_t)1 if we wanted ON, else 0.
static void onMicAutostartRuntimeDone(bool ok, const char* result,
                                      const G2CmdCookie& cookie,
                                      void* userData) {
  const bool wantOn = ((uintptr_t)userData) != 0;
  if (ok) {
    char line[32];
    snprintf(line, sizeof(line), "micautostart %s", wantOn ? "on" : "off");
    if (!g2SubmitHijackCommand(line, cookie, onSensorsChainedSaveDone, nullptr)) {
      DEBUG_G2F("[G2] Sensors: %s submit FAILED after runtime ok", line);
    }
  } else {
    DEBUG_G2F("[G2] Sensors: mic runtime failed — skip micautostart "
              "(wantOn=%d result='%s')",
              wantOn ? 1 : 0, result ? result : "");
  }

  // cmd_exec never renders: the lens applier redraws with the submit-time
  // cookie, so the redraw is dropped if the user left the page since.
  (void)g2EnqueueRedraw(cookie, redrawSensorsDetailIfCurrent, "Sensors mic runtime");
}
#endif

#if ENABLE_CAMERA_SENSOR
// After `opencamera async` / `closecamera async` on cmd_exec. The camera owner
// either admitted the power change to cam_power (its post-hook redraws once the
// change completes) or refused it: camera disabled, not authorized, or the
// power worker unavailable. cameraautostart is persisted only after admission,
// so the saved preference never records a change the owner refused.
// userData = (uintptr_t)1 if we wanted ON, else 0.
static void onCameraRuntimeDone(bool ok, const char* result,
                                const G2CmdCookie& cookie, void* userData) {
  const bool wantOn = ((uintptr_t)userData) != 0;
  if (ok) {
    char line[32];
    snprintf(line, sizeof(line), "cameraautostart %s", wantOn ? "on" : "off");
    if (!g2SubmitHijackCommand(line, cookie, onSensorsChainedSaveDone, nullptr)) {
      DEBUG_G2F("[G2] Sensors: %s submit FAILED after camera admission", line);
    }
    return;
  }
  // Refused: no power change and no post-hook follow, so a start is no longer
  // pending and the rows are refreshed here, through the lens applier; the
  // back row of that redraw carries the reason (lens notice).
  if (wantOn) sG2SensorsCamAsyncStartPending = false;
  DEBUG_G2F("[G2] Sensors: camera %s refused — skip cameraautostart (result='%s')",
            wantOn ? "start" : "stop", result ? result : "");
  (void)g2EnqueueRedraw(cookie, redrawSensorsDetailIfCurrent, "Sensors camera refused");
}
#endif

void g2SensorsHandleTap(uint32_t idx) {
  if (sSensorsLevel == SENSORS_LEVEL_LIST) {
    if (idx == 0) {
      // <- Main Menu
      g2RedrawHijackMainMenu();
      return;
    }
    if (idx - 1 >= sSensorsListKindCount) {
      // The level and page are published only with an accepted render, and
      // taps from a superseded presentation are dropped before dispatch, so
      // an out-of-range index is not a tap on another Sensors view.
      DEBUG_G2F("[G2] Sensors: tap idx=%u out of range (count=%u)",
                (unsigned)idx, (unsigned)sSensorsListKindCount);
      return;
    }
    // The tapped row's sensor, found again in a fresh row list for its
    // current state.
    const G2SensorKind kind = sSensorsListKinds[idx - 1];
    G2SensorRow rows[SENSORS_MAX_ROWS];
    size_t count = 0;
    buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
    const size_t pos = sensorRowPos(rows, count, kind);
    if (pos >= count) {
      // The sensor left the list since the draw: show the current list.
      g2ShowSensorsMenu();
      return;
    }
    sSensorsDetailKind = kind;
#if ENABLE_MICROPHONE
    // MIC drills into a dedicated compound page (list + live-readout
    // text widget) instead of the generic list-only detail. Provides
    // a per-tick UPDATE_TEXT readout (level, sample rate, recording)
    // that doesn't disturb the list row selection — see g2ShowMicDetail
    // and renderMicDetailLive in G2_Page_Microphone.cpp. All other sensors
    // still use the legacy showSensorDetail() path.
    if (rows[pos].kind == G2SensorKind::Microphone) {
      if (g2ShowMicDetail()) return;
      DEBUG_G2F("[G2] Sensors: MIC detail compound start failed — "
                "falling back to generic showSensorDetail");
    }
#endif
    // LED drills into its dedicated control sub-page (color / effect /
    // brightness — G2_Page_LED.cpp) instead of the generic detail, whose
    // Run/Auto-Start rows map to open/close commands the LED doesn't have.
    if (rows[pos].kind == G2SensorKind::Led) {
      g2ShowLedMenu();
      return;
    }
#if ENABLE_FM_RADIO
    // FM drills into the tuner compound page (seek / volume / mute / power
    // action rows + live readout — G2_Page_FMRadio.cpp) instead of the
    // generic sensor-live detail.
    if (rows[pos].kind == G2SensorKind::FmRadio) {
      if (g2ShowFmTunerPage()) return;
      DEBUG_G2F("[G2] Sensors: FM tuner start failed — falling back to generic detail");
    }
#endif
    showSensorDetail(rows[pos]);
    return;
  }

  if (sSensorsLevel == SENSORS_LEVEL_LIVE) {
    // Generic non-camera sensor live page. Rows (see g2BuildSensorLiveList):
    //   0 = back, 1 = Run (runtime start/stop), 2 = Auto Start (persisted).
    if (idx == 0) { g2ShowSensorsMenu(); return; }

    G2SensorRow rows[SENSORS_MAX_ROWS];
    size_t count = 0;
    buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
    const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
    if (pos >= count) { g2ShowSensorsMenu(); return; }
    const G2SensorRow& r = rows[pos];

    const uint32_t now = millis();
    if ((uint32_t)(now - sSensorsDetailToggleLastMs) <
        kSensorsDetailToggleDebounceMs) {
      return;  // shared debounce
    }
    sSensorsDetailToggleLastMs = now;

    G2CmdCookie cookie{};
    cookie.targetPage   = g2GetHijackPage();
    cookie.targetNetSub = 0;

    if (idx == 1) {
      // Runtime Start/Stop — the same open/close path the web/CLI uses.
      char cmd[24];
      sensorRuntimeCmd(r, /*open=*/ !r.enabled, cmd, sizeof(cmd));
      BROADCAST_PRINTF("[G2] Sensors: %s runtime %s (from glasses)",
                       r.label, r.enabled ? "STOP" : "START");
      (void)g2SubmitHijackCommand(cmd, cookie, nullptr, nullptr);
      // Re-CREATE so the Run row + readout refresh. Start/stop is async, so
      // the row label can lag one redraw; the live readout self-corrects per
      // tick once the sensor task comes up.
      showSensorDetail(r);
      return;
    }
    if (idx == 2) {
      // Auto-Start toggle (persisted boot preference). sensorautostart
      // accepts the row's featureId, incl. "gamepad" (-> inputAutoStart).
      const FeatureEntry* feat = sensorFeature(r);
      const bool cur = (feat && feat->enabledSetting) ? *feat->enabledSetting
                                                      : false;
      char cmd[48];
      sensorAutostartCmd(r, /*on=*/ !cur, cmd, sizeof(cmd));
      BROADCAST_PRINTF("[G2] Sensors: %s Auto Start %s -> %s (from glasses)",
                       r.label, cur ? "ON" : "OFF", cur ? "OFF" : "ON");
      (void)g2SubmitHijackCommand(cmd, cookie, nullptr, nullptr);
      showSensorDetail(r);
      return;
    }
    if (idx == 3 && r.kind == G2SensorKind::Rtc) {
      // RTC → system clock. Bare `rtcsync` is the SAFE direction: it writes
      // only the volatile system clock, never the battery-backed DS3231 (the
      // `from` direction, which we deliberately don't expose on a tap). Admin-
      // gated: like the Run/AutoStart rows above, a refusal shows its reason
      // at the top of the live readout (lens notice).
      BROADCAST_PRINTF("[G2] Sensors: rtcsync (RTC->system) from glasses");
      (void)g2SubmitHijackCommand("rtcsync", cookie, nullptr, nullptr);
      showSensorDetail(r);
      return;
    }
#if ENABLE_MICROPHONE
    if (idx == 3 && r.kind == G2SensorKind::Microphone) {
      // Cycle the mic source PREFERENCE among "auto" + currently-available
      // sources. If the mic is running, `micsource` applies it live
      // (stop → set → start). Only offers sources that are actually reachable.
      const char* opts[3];
      int nOpt = 0;
      opts[nOpt++] = "auto";
      if (audioSourceAvailable(AUDIO_SRC_LOCAL_PDM)) opts[nOpt++] = "pdm";
      if (audioSourceAvailable(AUDIO_SRC_G2_LEFT))   opts[nOpt++] = "g2";
      int cur = 0;
      for (int i = 0; i < nOpt; i++) {
        if (gSettings.micSource == opts[i]) { cur = i; break; }
      }
      const char* next = opts[(cur + 1) % nOpt];
      char cmd[24];
      snprintf(cmd, sizeof(cmd), "micsource %s", next);
      BROADCAST_PRINTF("[G2] Sensors: mic source -> %s (from glasses)", next);
      (void)g2SubmitHijackCommand(cmd, cookie, nullptr, nullptr);
      showSensorDetail(r);
      return;
    }
#endif
    return;
  }

  // SENSORS_LEVEL_DETAIL
  if (idx == 0) {
    g2ShowSensorsMenu();
    return;
  }
  if (idx == 1) {
    const uint32_t now = millis();
    if ((uint32_t)(now - sSensorsDetailToggleLastMs) <
        kSensorsDetailToggleDebounceMs) {
      DEBUG_G2F("[G2] Sensors: detail toggle debounced (%ums)",
                (unsigned)kSensorsDetailToggleDebounceMs);
      return;
    }
    sSensorsDetailToggleLastMs = now;

    // Auto Start toggle — look up the cached row and flip the setting
    // through setSetting so it persists to NVS and triggers any
    // registered apply hooks. For features that have a runtime
    // start/stop path (camera, microphone), also call init/stop now so
    // the user gets immediate feedback instead of waiting for a reboot.
    G2SensorRow rows[SENSORS_MAX_ROWS];
    size_t count = 0;
    buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
    const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
    if (pos >= count) {
      DEBUG_G2F("[G2] Sensors detail toggle: sensor no longer listed (count=%u)",
                (unsigned)count);
      return;
    }
    const G2SensorRow& r = rows[pos];
    const FeatureEntry* feat = sensorFeature(r);
    if (!feat || !feat->enabledSetting) {
      DEBUG_G2F("[G2] Sensors detail toggle: '%s' has no auto-start "
                "setting wired", r.label);
      return;
    }

    const bool prev = *feat->enabledSetting;
    const bool next = !prev;
    BROADCAST_PRINTF("[G2] Sensors: %s Auto Start %s -> %s (from glasses)",
                     r.label, prev ? "ON" : "OFF",
                     next ? "ON" : "OFF");

    // Camera and microphone runtime changes run as commands on cmd_exec
    // (authorization, live-owner fence, audit), never inline on tap_disp; the
    // auto-start preference is persisted in their completion, only after the
    // owner accepted the change. The camera uses the owner's asynchronous
    // form (`opencamera async`), which queues to cam_power and returns at once:
    // the synchronous `opencamera` would hold cmd_exec for up to 60 s.
#if ENABLE_CAMERA_SENSOR
    // Only a change of the live state needs the owner; otherwise the toggle
    // just saves the preference below. Camera power then runs on cam_power and
    // its post-hook redraws when done.
    const bool cameraRuntime = r.kind == G2SensorKind::Camera &&
                               next != gCameraRunning;
#endif
#if ENABLE_MICROPHONE
    // Like the camera: only a change of the live state runs openmic/closemic
    // (async on cmd_exec, redraw after it completes, see
    // onMicAutostartRuntimeDone). A microphone already in the wanted state
    // would make them answer the not-running / already-running Error, and
    // the preference would never be saved; it just saves the preference below.
    // The live test is the one closemic and openmic make.
    const bool micLive = gMicRunning || micRecordingBusy() || audioCaptureOwnedBy("mic");
    const bool micRuntime = r.kind == G2SensorKind::Microphone &&
                            (next ? !gMicRunning : micLive);
#endif

    // Nothing is redrawn before the reply: a preference-only toggle redraws
    // from its save's completion (onSensorsDetailSaveDone), a runtime change
    // from its own completion or the cam_power post-hook. A refused change
    // therefore never shows as applied; its reason lands in the back row.

    // Persist the auto-start flag via the per-feature CLI command
    // (route through cmd_exec). Each *autostart command is a thin
    // setSetting wrapper, so this is one queue submit + one NVS write —
    // no separate `savesettings` needed (the previous code's batched
    // writeSettingsJson is no longer required because we're not making
    // multiple setSetting calls inline).
    G2CmdCookie cookie{};
    cookie.targetPage   = g2GetHijackPage();
    cookie.targetNetSub = 0;

#if ENABLE_MICROPHONE
    // Mic: open/close first; micautostart only on success (callback).
    // executeCommand returns ok=true even for "Error: …" handler strings,
    // so the callback also inspects the result text.
    if (micRuntime) {
      const char* runtime = next ? "openmic" : "closemic";
      if (!g2SubmitHijackCommand(runtime, cookie, onMicAutostartRuntimeDone,
                                 (void*)(uintptr_t)(next ? 1 : 0))) {
        DEBUG_G2F("[G2] Sensors: %s submit FAILED — no inline mutate", runtime);
        g2ReshowSensorsDetail();
      }
      return;
    }
#endif
#if ENABLE_CAMERA_SENSOR
    // Camera: the owner's gated asynchronous start/stop first;
    // cameraautostart only after it was admitted (onCameraRuntimeDone).
    if (cameraRuntime) {
      const char* runtime = next ? "opencamera async" : "closecamera async";
      BROADCAST_PRINTF("[G2] Sensors: %s camera (queued)...",
                       next ? "starting" : "stopping");
      // Set before the submit: the post-hook of this very start clears it.
      if (next) sG2SensorsCamAsyncStartPending = true;
      if (!g2SubmitHijackCommand(runtime, cookie, onCameraRuntimeDone,
                                 (void*)(uintptr_t)(next ? 1 : 0))) {
        if (next) sG2SensorsCamAsyncStartPending = false;
        DEBUG_G2F("[G2] Sensors: %s submit FAILED — no inline mutate", runtime);
        g2ReshowSensorsDetail();
      }
      return;
    }
#endif

    // The device's own auto-start command (see sensorAutostartCmd).
    char line[80];
    sensorAutostartCmd(r, next, line, sizeof(line));

    // Persistence runs via cmd_exec only — never setSetting on the
    // tap/BLE task (wrong stack + skips auth). The completion redraws the
    // row from the committed value (or shows why it was refused).
    if (!g2SubmitHijackCommand(line, cookie, onSensorsDetailSaveDone, nullptr)) {
      DEBUG_G2F("[G2] Sensors: %s submit FAILED — no inline mutate", line);
      g2ReshowSensorsDetail();
    }
    return;
  }
  // idx 2..4 — layout differs by sensor (camera has View / HW / Settings,
  // others have HW / live-value). Resolve which row was actually tapped
  // by re-reading the cached sensor row.
  G2SensorRow rows[SENSORS_MAX_ROWS];
  size_t count = 0;
  buildRows(rows, SENSORS_MAX_ROWS, &count, /*includeStubs=*/ false);
  const size_t pos = sensorRowPos(rows, count, sSensorsDetailKind);
  if (pos >= count) {
    DEBUG_G2F("[G2] Sensors detail tap: sensor no longer listed (count=%u)",
              (unsigned)count);
    return;
  }
  const G2SensorRow& r = rows[pos];

#if ENABLE_CAMERA_SENSOR
  if (r.kind == G2SensorKind::Camera) {
    // CAM detail layout:
    //   idx 2 = Capture      (one-shot frame — push, hold, double-tap to dismiss)
    //   idx 3 = Stream       (continuous frames until double-tap)
    //   idx 4 = HW: <chip>   (info-only)
    //   idx 5 = Settings >   (open camera settings sub-page)
    if (idx == 2) {
      if (r.connected) {
        DEBUG_G2F("[G2] Sensors detail: CAM Capture tapped — opening viewer");
        // Dismiss returns to the CAM detail page (NOT the sensors landing
        // list) so the user lands back where they started. Same pattern
        // Camera Settings uses for its back row — see G2_Page_CameraSettings
        // handleListTap idx==0.
        g2ShowCameraViewer([]() { g2ReshowSensorsDetail(); });
      } else if (sG2SensorsCamAsyncStartPending) {
        DEBUG_G2F("[G2] Sensors detail: CAM Capture ignored — camera still "
                  "initializing (wait for CAM row to show ON)");
      } else {
        DEBUG_G2F("[G2] Sensors detail: CAM Capture tapped but camera not "
                  "connected — turn it ON first");
      }
      return;
    }
    if (idx == 3) {
      if (r.connected) {
        DEBUG_G2F("[G2] Sensors detail: CAM Stream tapped — opening stream");
        // Same dismiss target as Capture — return to CAM detail.
        g2ShowCameraStream([]() { g2ReshowSensorsDetail(); });
      } else if (sG2SensorsCamAsyncStartPending) {
        DEBUG_G2F("[G2] Sensors detail: CAM Stream ignored — camera still "
                  "initializing (wait for CAM row to show ON)");
      } else {
        DEBUG_G2F("[G2] Sensors detail: CAM Stream tapped but camera not "
                  "connected — turn it ON first");
      }
      return;
    }
    if (idx == 4) {
      DEBUG_G2F("[G2] Sensors detail: CAM hardware row tapped (info-only)");
      return;
    }
    if (idx == 5) {
      DEBUG_G2F("[G2] Sensors detail: CAM Settings tapped — opening sub-page");
      g2ShowCameraSettingsMenu();
      return;
    }
    return;
  }
#endif

  // Generic non-camera layout:
  //   idx 2 = HW: <chip>            (info-only)
  //   idx 3 = <LABEL>: <live value> (info-only for now)
  if (idx == 2) {
    DEBUG_G2F("[G2] Sensors detail: hardware row tapped (info-only)");
    return;
  }
  DEBUG_G2F("[G2] Sensors detail: value row %u tapped (info-only)",
            (unsigned)idx);
}

#if ENABLE_CAMERA_SENSOR
// cam_power post-hook: runs after every camera power operation, whichever
// source asked for it. It never renders or writes page state here; the CAM
// detail refresh goes to the lens applier with the navigation generation
// taken before the page check, so a navigation after the check drops it.
static void g2SensorsOnCameraPowerDone() {
  sG2SensorsCamAsyncStartPending = false;
  G2CmdCookie cookie{};
  cookie.menuGen      = g2CurrentMenuGen();
  cookie.targetPage   = G2_HIJACK_PAGE_SENSORS;
  cookie.targetNetSub = 0;
  if (sSensorsLevel != SENSORS_LEVEL_DETAIL) {
    return;
  }
  if (g2GetHijackPage() != G2_HIJACK_PAGE_SENSORS) {
    return;
  }
  (void)g2EnqueueRedraw(cookie, redrawSensorsDetailIfCurrent, "Sensors camera power");
}

void g2RegisterSensorsCameraPowerHook() {
  // Hook only — cam_power is created lazily on the first power request
  // (cameraPowerRequestStart*/Stop* → cameraPwrSend → ensureStarted).
  cameraPowerSetPostHook(g2SensorsOnCameraPowerDone);
}
#endif

#endif  // ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
