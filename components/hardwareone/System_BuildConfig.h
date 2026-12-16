#ifndef SYSTEM_BUILDCONFIG_H
#define SYSTEM_BUILDCONFIG_H

// The resolved sdkconfig is ground truth for which ESP-IDF stacks exist —
// the DERIVED section at the bottom reads it (see the CONFIG_BT_ENABLED rule).
// Guarded so host-side tooling that preprocesses this header without the IDF
// include paths still parses; such a run keeps the literals un-derived.
#if defined(__has_include)
#  if __has_include("sdkconfig.h")
#    include "sdkconfig.h"
#  endif
#endif

// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║                     USER CONFIGURATION - EDIT HERE                        ║
// ╠═══════════════════════════════════════════════════════════════════════════╣
// ║  Flags are grouped into five domains:                                     ║
// ║    1. Connectivity         — WiFi / HTTP / ESP-NOW / web pages / MQTT     ║
// ║    2. I/O Hardware         — I2C sensors / display / camera / mic / batt  ║
// ║    3. Wireless Peripherals — BLE radio / G2 Glasses                       ║
// ║    4. On-device Subsystems — Speech / Edge Impulse / LLM / Automation     ║
// ║    5. User-facing Apps     — Games / Maps                                 ║
// ║    6. Diagnostics          — Debug-output defaults for test images        ║
// ║                                                                           ║
// ║  Flag conventions:                                                        ║
// ║    *_FEATURE_LEVEL — coarse preset (0–4); 4 means "use CUSTOM_* below"    ║
// ║    CUSTOM_ENABLE_* — per-item toggle, only read when level == 4           ║
// ║    ENABLE_*        — top-level boolean, always read directly              ║
// ║                                                                           ║
// ║  All cross-feature dependency overrides (e.g. "WEB_SPEECH off when        ║
// ║  ESP_SR off") live in the DERIVED section near the bottom of this file.   ║
// ║  Edit that section only when adding new derivation rules.                 ║
// ╚═══════════════════════════════════════════════════════════════════════════╝

// ─────────────────────────────────────────────────────────────────────────────
// ⚠️  CMakeLists.txt PARSES THE FOLLOWING FLAGS BY REGEX
// ─────────────────────────────────────────────────────────────────────────────
// Some flags are read as plain text by CMake to decide which .cpp files get
// compiled (a coarse first-pass filter — the per-file `#if` guards remain the
// fine-grained control inside each .cpp) and which partition table is used.
// The authoritative lists are HW_CFG_TEXT_FLAGS in
// components/hardwareone/CMakeLists.txt and the partition check in the root
// CMakeLists.txt (ENABLE_ESP_SR, HW1_SR_MODELS_IN_FILESYSTEM).
//
// Keep those values as integer literals on a single line (a trailing comment
// is fine):
//     #define NAME <integer>
//
// Parentheses and expressions would read differently in CMake than in the
// C++ preprocessor, so the configure step stops with an error on them:
//     #define NAME (4)
//     #define NAME 0 + 4
//
// Other flags in this file are only read by the C++ preprocessor and can use
// any valid macro form.
// Core HTTP/web and migration sources and their HTTP(S) SDK dependencies stay
// available to the compiler. Their #if guards use the derived rules below.
// Application source filters (MQTT, Maps, LLM, etc.) remain, but CMake does
// not interpret NETWORK_FEATURE_LEVEL, WEB_FEATURE_LEVEL, ENABLE_HTTP_SERVER,
// ENABLE_MIGRATION_TOOL or ENABLE_HTTPS.
// ─────────────────────────────────────────────────────────────────────────────


// =============================================================================
// 1. CONNECTIVITY  —  WiFi / HTTP / ESP-NOW / web pages
// =============================================================================
// The network stack and any service that runs on top of it. WiFi must be on
// for HTTP / ESP-NOW; the per-page web flags only matter when HTTP_SERVER is
// also on. Disabling a web page removes its .cpp from the binary entirely;
// runtime toggles can't bring it back.

// Network level: WiFi / HTTP / ESP-NOW combinations.
//   0 = DISABLED    - No networking
//   1 = WIFI_ONLY   - WiFi without HTTP server
//   2 = WIFI_HTTP   - WiFi + HTTP server
//   3 = WIFI_ESPNOW - WiFi + HTTP + ESP-NOW mesh
//   4 = CUSTOM      - Use individual CUSTOM_ENABLE_NET_* flags below
#define NETWORK_FEATURE_LEVEL   4

#if NETWORK_FEATURE_LEVEL == 4
  #define CUSTOM_ENABLE_NET_WIFI     1   // WiFi connectivity
  #define CUSTOM_ENABLE_NET_HTTP     1   // HTTP server (web UI)
  #define CUSTOM_ENABLE_NET_ESPNOW   1   // ESP-NOW mesh networking
#endif

// Web level: which feature pages compile in.
//   0 = DISABLED  - No HTTP server, no web UI
//   1 = CORE      - Core UI only (no extra modules)
//   2 = STANDARD  - Core UI + common modules
//   3 = FULL      - Core UI + all modules
//   4 = CUSTOM    - Use individual CUSTOM_ENABLE_WEB_* flags below
#define WEB_FEATURE_LEVEL       4

#if WEB_FEATURE_LEVEL == 4
  // Per-page compile-time gates. Each maps to one WebPage_*.cpp file. A page
  // also auto-disables when its dependency is missing (e.g. WEB_SPEECH needs
  // ENABLE_ESP_SR, WEB_ESPNOW needs ENABLE_ESPNOW) — see DERIVED rules below.
  #define CUSTOM_ENABLE_WEB_SENSORS    1
  #define CUSTOM_ENABLE_WEB_BLUETOOTH  1
  #define CUSTOM_ENABLE_WEB_SPEECH     0
  #define CUSTOM_ENABLE_WEB_ESPNOW     1
  #define CUSTOM_ENABLE_WEB_BOND       0
  #define CUSTOM_ENABLE_WEB_MQTT       0
  #define CUSTOM_ENABLE_WEB_GAMES      0
  #define CUSTOM_ENABLE_WEB_MAPS       1
  #define CUSTOM_ENABLE_WEB_BATTERY    1
  #define CUSTOM_ENABLE_WEB_R1_HEALTH  1
  #define CUSTOM_ENABLE_WEB_POWER      1
#endif

// HTTPS: TLS-encrypted HTTP. Self-signed or uploaded certs in /system/certs/.
// Compiled in by default (ARTEX #16, owner: opt-in only) but used only when an
// admin sets gSettings.httpsEnabled, which defaults to off; until then the web
// UI is plain HTTP. With it on, port 80 only redirects to 443, and a failed
// HTTPS start leaves the web UI off (fix over serial/OLED), never plain HTTP.
// Auto-disabled if the HTTP server (and so WiFi) is off. A board profile or
// saved configuration short of flash sets it to 0.
#define ENABLE_HTTPS            1

// MQTT: Home Assistant integration via MQTT broker.
// Auto-disabled if WiFi is off.
#define ENABLE_MQTT             1


// =============================================================================
// 2. I/O HARDWARE  —  Sensors, display, camera, mic, battery
// =============================================================================
// On-board peripherals. The I2C system covers the sensor breakouts and the
// OLED; camera, microphone, and battery monitor are independent.

// I2C level: bus + sensor selection.
//   0 = DISABLED   - No I2C (max memory savings)
//   1 = OLED_ONLY  - OLED display only
//   2 = STANDALONE - OLED + Gamepad
//   3 = FULL       - OLED + all sensors
//   4 = CUSTOM     - Use individual CUSTOM_ENABLE_* flags below
// Board profiles select assembly defaults. XIAO defaults to 0 because its
// base/Sense assembly has no external I2C peripherals. A saved configuration
// can enable the bus for an attached display or input controller.
#define I2C_FEATURE_LEVEL       4

#if I2C_FEATURE_LEVEL == 4
  // Memory hints (rough — full breakdown in "MEMORY SAVINGS REFERENCE" below).
  #define CUSTOM_ENABLE_OLED        1   // SSD1306 OLED display
  #define CUSTOM_ENABLE_GAMEPAD     1   // Adafruit Seesaw gamepad
  #define CUSTOM_ENABLE_GPS         0   // PA1010D GPS module - re-enabled 2026-07-03
  #define CUSTOM_ENABLE_IMU         0   // IMU (chip: IMU_DEVICE_TYPE) — not installed
  #define CUSTOM_ENABLE_TOF         0   // VL53L4CX ToF — not installed
  #define CUSTOM_ENABLE_THERMAL     0   // MLX90640 thermal camera
  #define CUSTOM_ENABLE_APDS        0   // APDS9960 gesture/proximity — not installed
  #define CUSTOM_ENABLE_FM_RADIO    0   // RDA5807 FM radio — disabled 2026-06-07 (not used)
  #define CUSTOM_ENABLE_RTC         0   // DS3231 precision RTC - re-enabled 2026-07-03
  #define CUSTOM_ENABLE_PRESENCE    0   // STHS34PF80 IR presence/motion — disabled 2026-06-07 (not used)
  #define CUSTOM_ENABLE_SERVO       0   // PCA9685 servo controller — not installed
  #define CUSTOM_ENABLE_LED_MATRIX  1   // HT16K33 monochrome 16x8 backpack
  #define CUSTOM_ENABLE_ENCODER     0   // Adafruit seesaw encoder board (5752 or 4991): its RGB pixels
#endif

// Display: hardware display selection. 0 forces all OLED_*.cpp out of the
// build via the CMakeLists DISPLAY_TYPE gate.
//   0 = NONE, 1 = SSD1306 (OLED), 2 = ST7789 (TFT), 3 = ILI9341 (TFT)
//   4 = P4X-EYE ST7789 (SPI panel, compatible monochrome UI framebuffer)
//
// Board profiles default to SSD1306 on FeatherS3 and NONE on XIAO. A saved
// configuration may select fitted hardware. SSD1306 also needs the I2C/OLED
// selection; a display-free configuration selects NONE explicitly.
#define DISPLAY_TYPE            1

// Input device: which optional physical input controller is fitted.
// Exactly one driver compiles in. CMakeLists gates the .cpp file just like
// DISPLAY_TYPE does.
//   0 = NONE             (no input device)
//   1 = SEESAW_GAMEPAD   (Adafruit Mini I2C Gamepad, 0x50)
//   2 = ANO_ENCODER      (Adafruit ANO Rotary Encoder breakout, 0x49)
//   3 = GPIO_ENCODER     (quadrature wheel + click and optional board buttons)
//   4 = GT911_TOUCH      (Waveshare LCD-5 single-contact touchscreen over I2C)
//   5 = IMU              (the motion sensor: taps are buttons, tilt is the joystick)
//
// Board profiles default to SEESAW_GAMEPAD on FeatherS3 and NONE on XIAO.
// The two Seesaw options require I2C; GPIO input needs explicit assembly pins.
// IMU input needs the IMU in the build (IMU_DEVICE_TYPE 1 BNO055 or 2
// Adafruit 4517); the firmware finds the taps in its readings.
#define INPUT_DEVICE_TYPE       1

// Motion sensor (IMU): which chip the IMU (CUSTOM_ENABLE_IMU, or I2C level 3)
// is. Exactly one backend compiles in (HAL_Motion_*.cpp, guarded in the file).
//   1 = BNO055          (9-axis with on-chip fusion, 0x28 or 0x29)
//   2 = ADAFRUIT_4517   (LSM6DSOX 0x6A/0x6B + LIS3MDL 0x1C/0x1E, fused in the firmware)
// A build without the IMU keeps 1.
#define IMU_DEVICE_TYPE         1

// The bus the motion sensor is looked for on before anything is saved:
// 0 = I2C1, 1 = I2C2. `imubus` changes it later. A configuration sets it for
// its wiring, so an erased board finds its sensor without a command.
#define IMU_BUS_DEFAULT         0

// Optional native SDMMC card backend; an explicit board profile supplies pins.
// Existing SD_CS_PIN boards continue to use their SPI card backend.
#ifndef ENABLE_SDMMC_CARD
#define ENABLE_SDMMC_CARD 0
#endif

// XIAO ESP32S3 Sense expansion: camera + PDM mic + microSD. The base XIAO and the
// Sense share one Arduino variant (CONFIG_ARDUINO_VARIANT="XIAO_ESP32S3"), so this
// define is the only thing that tells the board chain below which of the two is
// actually wired up — see docs/BOARD_SWITCHING.md. This header and its override
// headers are the only place it is defined; the build passes no -D for it.
//
// A base XIAO (no expansion board) sets it to 0 together with
// ENABLE_CAMERA_SENSOR 0 and ENABLE_MICROPHONE_SENSOR 0, as
// configurations/xiao-base.json does. The check after the override headers
// rejects a build that clears it and keeps the microphone.
//
// Harmless to leave set on other boards: every site that reads it is already
// nested inside `defined(ARDUINO_XIAO_ESP32S3_DEV)`, so it goes inert on the
// FeatherS3 rather than needing to be flipped back.
//
// 2026-08-23: the gates below test the VALUE, not defined(). They used to test
// `defined(XIAO_ESP32S3_SENSE_ENABLED)`, which meant setting this to 0 left the
// camera + PDM mic fully compiled in (~114 KB: System_Camera_DVP 37,924 +
// System_Microphone 34,932 + libespressif__esp32-camera 30,916 + System_LiveAudio
// 10,566). An undefined macro evaluates to 0 in #if, so reading the value is
// safe whether or not the define exists.
#define XIAO_ESP32S3_SENSE_ENABLED 1

// Speaker playback through a board-provided codec backend.
#define ENABLE_SPEAKER 0

// Camera: ESP32-S3 DVP camera (OV2640/OV3660/OV5640). PICO board has none.
// Auto-enabled on the XIAO ESP32S3 Sense, which ships with an OV2640 on its
// expansion board (camera GPIOs are hardcoded for that board in
// System_Camera_DVP.cpp). Still overridable by a pre-define; all other boards
// default off.
#ifndef ENABLE_CAMERA_SENSOR
  #if defined(ARDUINO_XIAO_ESP32S3_SENSE_DEV) || (defined(ARDUINO_XIAO_ESP32S3_DEV) && XIAO_ESP32S3_SENSE_ENABLED)
    #define ENABLE_CAMERA_SENSOR  1
  #else
    #define ENABLE_CAMERA_SENSOR  0
  #endif
#endif

// Onboard microphone via the shared audio HAL. Board wiring below selects
// PDM on XIAO/P4X-EYE or the ES7210 I2S ADC on Waveshare.
// Overridable by a pre-define; other boards default off.
#ifndef ENABLE_MICROPHONE_SENSOR
  #if (defined(HW_BOARD_P4X_EYE) && HW_BOARD_P4X_EYE) || defined(ARDUINO_XIAO_ESP32S3_SENSE_DEV) || (defined(ARDUINO_XIAO_ESP32S3_DEV) && XIAO_ESP32S3_SENSE_ENABLED)
    #define ENABLE_MICROPHONE_SENSOR  1
  #else
    #define ENABLE_MICROPHONE_SENSOR  0
  #endif
#endif

// Battery monitor: enables the System_Battery subsystem. The actual backend
// (ADC voltage divider vs. MAX17048G I2C fuel gauge vs. USB-only stub) is
// auto-selected per board further down — see BATTERY_BACKEND_* in the board
// hardware section. Leave commented to auto-default to BATTERY_MONITOR_AVAILABLE
// for the active board; set explicitly to 0 to force-disable on a board that
// HAS the hardware (slim USB-only build), or 1 to force-enable on a board that
// claims it doesn't (e.g., to develop against a wired-up dev rig).
// #define ENABLE_BATTERY_MONITOR 0


// =============================================================================
// 3. WIRELESS PERIPHERALS  —  BLE radio + G2 Glasses
// =============================================================================
// BLE radio and the devices it talks to over GATT.

// Bluetooth: BLE server with GATT services. Required for G2 Glasses below.
//
// This gates application code. To omit the SDK stack too, select
// "CONFIG_BT_ENABLED": false in the saved configuration's sdkconfig choices.
// If the SDK stack is absent (every QT Py configuration: tools/build_config.py
// fixes CONFIG_BT_ENABLED off for that board),
// the derived dependency rules disable this application flag and its consumers.
#define ENABLE_BLUETOOTH        1

// Android peripheral TCP pipe. Independent of G2; requires authenticated BLE.
#define ENABLE_BLE_PHONE_PIPE   0

// Per-scan and per-connect records for G2, ring and phone, each tagged with
// the Wi-Fi state (`blerecords`; docs/WIFI_BLE_COEXISTENCE_STUDY.md lever 1).
// Measurement only: about 8 KB flash, 8 KB PSRAM and 0.2 KB internal RAM.
// Off keeps the command, which then reports that the records are absent.
#define ENABLE_BLE_COEX_RECORDS 1

// Even G2 Smart Glasses: BLE client to connect to Even Realities G2 glasses.
// ESP32 acts as BLE central; can share that role with the Android pipe.
// Auto-disabled if ENABLE_BLUETOOTH=0.
#define ENABLE_G2_GLASSES       1

// R1 Health: vitals UI (G2 Apps→Health, OLED R1 Health, Web /r1-health) +
// Health Logging. Requires Bluetooth + G2 (R1 rides the G2 BLE-client
// stack). Plain 0/1 for CMake grep; auto-forced off in DERIVED rules when
// BT or G2 is off. Ring connect stays under ENABLE_G2_GLASSES.
#define ENABLE_R1_HEALTH        1

// G2 on-glasses transport test bench (System -> Tests) and the g2probe /
// g2imgprobe wire probes. Sends payloads of known sizes through the CREATE-list
// path to observe single-fragment, near-ceiling and multi-fragment behaviour
// without recompiling. ON by default — it is used on hardware. Turn it off for
// a tight build: it also drops the Q-series image probes, whose only caller is
// this page's dispatch table, so --gc-sections takes them too. Measured on the
// XIAO carrier build: 25,566 B for the page + ~42 KB of probes = ~68 KB.
// Requires Bluetooth + G2; auto-forced off in DERIVED rules below.
#define ENABLE_G2_TESTSUITE     0

// G2 QuickList control rows (G2_QuickList): "Wear Detection: On/Off",
// "Silent Mode: On/Off", "Auto Brightness: On/Off", "Head-Up Display: On/Off"
// and "Brightness: Auto/<level>%" rows in the glasses' own QuickList (sid
// 0x0C) that switch (Brightness: step) that setting when ticked.
// Firmware 2.3.2.14 pair only; on by default at runtime, `g2 list feed off`
// turns it off (saved). Requires Bluetooth + G2; auto-forced off in DERIVED
// rules below.
#define ENABLE_G2_QUICKLIST     1

// VFS root for G2 animated icon packs (BMP frames): SD card (`/sd/...`).
// Keeps pack data off LittleFS; requires SD mounted (web + lens picker use VFS).
#define G2_ICON_ANIMATIONS_VFS_PATH "/sd/g2_icon_animations"

// Microphone SUBSYSTEM present — the mic feature exists if EITHER the onboard
// PDM silicon is present (ENABLE_MICROPHONE_SENSOR) OR a G2 that can supply
// audio over BLE could be connected. ENABLE_MICROPHONE_SENSOR stays strictly
// "onboard PDM silicon present" (I2S pins, PDM driver); ENABLE_MICROPHONE gates
// the source-agnostic layer (HAL_Audio, System_Microphone, the mic feature/UI/
// status), which must survive on PDM-less boards like the FeatherS3 so the G2
// glasses mic is usable there.
//
// NB: we still AND-in ENABLE_BLUETOOTH here even though the DERIVED rules below
// now force ENABLE_G2_GLASSES to 0 when Bluetooth is off. This macro is an
// UNEXPANDED expression evaluated at each use site, and the literal above is what
// CMake greps — so spelling the dependency out keeps this line true on its own
// terms and independent of rule ordering. Keep it a plain literal expression:
// CMakeLists greps `#define NAME <int>` and cannot evaluate `(A || B)`.
//
// (Historical note: ENABLE_G2_GLASSES used to be a never-#undef'd literal, which
// made a BARE `#if ENABLE_G2_GLASSES` silently true on BT-off boards. The derived
// rule below fixed that class — see docs/G2_GATE_AUDIT.md.)
#define ENABLE_MICROPHONE       (ENABLE_MICROPHONE_SENSOR || (ENABLE_BLUETOOTH && ENABLE_G2_GLASSES))

// ---------------------------------------------------------------------------
// Capture tree — user-facing log/capture output
// ---------------------------------------------------------------------------
// ONE place naming the capture tree. These paths were hand-typed at ~18 sites
// and had drifted into TWO parallel trees: the web wrote to /logging_captures
// while the CLI defaults and sensor-log autostart wrote to /logs. Same features,
// different destinations — and the Logging page only browses /logging_captures,
// so anything captured from the CLI side was written correctly and then was
// invisible in the UI.
//
// The whole tree is created at boot (System_Filesystem.cpp) so writers never
// depend on a parent existing by luck — mkdir is non-recursive.
//
// NOT to be confused with /system/sys_logs: that is the protected system EVENT
// log, not user captures, and is deliberately a separate tree.
//
// The web page's JS builds these paths as literals inside raw string blocks
// (WebPage_Logging.h) and cannot see these macros — keep the two in step.
#define CAPTURE_DIR          "/logging_captures"
#define CAPTURE_DIR_SENSORS  CAPTURE_DIR "/sensors"
#define CAPTURE_DIR_SYSTEM   CAPTURE_DIR "/system"
#define CAPTURE_DIR_TRACKS   CAPTURE_DIR "/tracks"
// Default target for `sensorlog` when no path is given. Single definition — the
// settings-struct default and the schema default both derive from it; they used
// to be two hand-typed copies that had to agree.
#define CAPTURE_SENSORLOG_DEFAULT CAPTURE_DIR_SENSORS "/sensors.txt"


// =============================================================================
// 4. ON-DEVICE SUBSYSTEMS  —  Inference, voice, scheduling
// =============================================================================
// Independent subsystems. Some compose with other domains: bonded mode rides
// on ESP-NOW (Connectivity); the speech web page surfaces ESP-SR.

// Speech recognition (ESP-SR): WakeNet wake word + MultiNet command grammar.
// Runtime: opensr / closesr. Web page: CUSTOM_ENABLE_WEB_SPEECH (Connectivity).
#define ENABLE_ESP_SR           0

// Fully local buffered dictation backend; independent of displays and UART.
// The deployment profile must provide its model/runtime before enabling it.
#ifndef ENABLE_LOCAL_STT
#define ENABLE_LOCAL_STT        0
#endif

// Local STT acoustic model: exactly one per build (stt/stt_model_selection.h).
// Citrinet-384 (2000 h, WordPiece output with its own word-piece LM decoder,
// stt/citrinet_runtime.cpp, "/sd/models/stt/citrinet384-2000h-c90.p4.stt") is the
// default. QuartzNet (stt/quartznet_runtime.cpp, the 15x5 gen2 with
// ENABLE_STT_MODEL_15X5_GEN2) is built instead with ENABLE_STT_MODEL_QUARTZNET 1
// and ENABLE_STT_MODEL_CITRINET 0. CMake reads both switches as text: the other
// model's runtime, front end and ESP-DL kernels are not compiled at all.
#ifndef ENABLE_STT_MODEL_CITRINET
#define ENABLE_STT_MODEL_CITRINET 1
#endif
#ifndef ENABLE_STT_MODEL_QUARTZNET
#define ENABLE_STT_MODEL_QUARTZNET 0
#endif

// QuartzNet only: the pinned 15x5 gen2 acoustic model on SD instead of the 5x5
// model in LittleFS. The model path and generated identity change together. On
// ESP32-P4 a QuartzNet build requires it (and so the microSD card): the 5x5 file
// is not published.
#ifndef ENABLE_STT_MODEL_15X5_GEN2
#define ENABLE_STT_MODEL_15X5_GEN2 0
#endif

// The continuous-STT level-robust onset (stt/stt_segmenter.h decision_pre_emphasis,
// settings sttdecisionpre / sttg2decisionpre, default 97). 0 = every session runs the
// raw level only, the detector before 12 Nov 2026, whatever those settings hold: the
// speech repository's sdkconfig.prev_onset. Saved settings are left as they are, so
// the default build runs the onset again after a reflash.
#ifndef ENABLE_STT_LEVEL_ROBUST_ONSET
#define ENABLE_STT_LEVEL_ROBUST_ONSET 1
#endif

// Local STT language-model influence: scale its probability weight, word
// insertion score and custom-word bonus together. Preserve the checked file's
// original weights by default. Range 0.0f..1.0f for trials; no file rewrite.
#ifndef HW1_STT_LM_STRENGTH
#define HW1_STT_LM_STRENGTH     1.0f
#endif

// Edge Impulse: ML inference engine.
#define ENABLE_EDGE_IMPULSE     0

// LLM moved to §5 USER-FACING APPS — it is a composed feature (registry +
// conversation layer + web/OLED/G2 surfaces), not a bare subsystem, and the
// on-device engine is now only one of its answer SOURCES. See ENABLE_LLM_BACKEND.

// Automation: scheduled tasks + conditional commands.
#define ENABLE_AUTOMATION       1

// Authenticated UART host link (System_UartLink.cpp): the machine-command
// channel for a Linux host on this board's UART_LINK_* pins. Carries
// voicefetch, dictation, live PCM and the CM5 presence heartbeat. Setting this
// to 0 undefines UART_LINK_PORT in the DERIVED section, which drives every
// guard the codebase already has — no separate stub campaign needed.
// Compile-time only: the runtime switch is gSettings.uartLinkEnabled, which
// still defaults off, so 1 changes nothing on any board.
// Deliberately NOT in the CMake-parsed list at the top of this file — the #if
// does the work, and a second copy of the condition in a second language is
// exactly the silent-regex-failure mode that list warns about.
#define ENABLE_UART_HOST_LINK   1

// Raspberry Pi 5 / CM5 host-power control over the authenticated UART host
// link. This compiles the `cm5 power` command family and its finite EVT/ACK
// protocol; it does not enable the UART link at runtime by itself.
#define ENABLE_RASPBERRY_PI_HOST_POWER 1

// CM5 fan mode/readback control over the authenticated UART host link. This
// compiles the independent `cm5 fan` EVT/ACK/report state machine; it does not
// enable the UART link at runtime or implement the Linux fan curve itself.
#define ENABLE_RASPBERRY_PI_HOST_FAN 1

// Bonded mode: two-device bonded pair via ESP-NOW (master/worker).
// Master shows remote UI for worker features, manifest cached in LittleFS.
// Auto-disabled if ESP-NOW is off.
// Off unless chosen (since 2026-11-20): the guided setup ("Bonded pair") or a
// saved configuration turns it on.
#define ENABLE_BONDED_MODE      0

// Back-capture over ESP-NOW (docs/BACKCAPTURE_FILES.md, design 2026-11-19).
// SEND: this device serves its whitelisted logs to the masters named on it
// (file catch-up, CATCHUP_* 82-85; sets the session caps bit files_serve).
// COLLECT: this device pulls them onto its SD card (sets the caps bit
// collect). Each has a runtime setting (espnowcatchupserve, collect). Both
// need ESP-NOW; COLLECT needs an SD card.
#define ENABLE_ESPNOW_SEND      0
#define ENABLE_ESPNOW_COLLECT   0


// =============================================================================
// 5. USER-FACING APPS  —  Composed features shipped as products
// =============================================================================
// Higher-level features built on top of the subsystems above. Each gates
// its own web page and (where applicable) OLED mode.

// A Dark Room: browser game launcher at /games and game at /darkroom.
//   Set ENABLE_GAMES and ENABLE_WEB_GAME_DARKROOM to 1. At web feature level 4,
//   also set CUSTOM_ENABLE_WEB_GAMES to 1.
#define ENABLE_GAMES            0
#define ENABLE_WEB_GAME_DARKROOM    0   // A Dark Room (en/es/fr/zh_cn)

// LLM assistant: model registry, conversation layer, CLI commands, web page
// (/llm), OLED chat mode, and the G2 lens page.
//
//   ENABLE_LLM_BACKEND is the master switch for the feature. Then enable one or
//   more SOURCES — a source is a place answers can come from. They are
//   symmetric: the on-device engine has no special status beyond being local.
//
//     ENABLE_LLM_SOURCE_ONBOARD  tiny transformer inference on this chip
//                                (Llama + GPT-2, FP32/INT8). Requires PSRAM
//                                (any chip); 1-4 MB PSRAM at runtime, and it is by
//                                far the largest part of the feature's flash.
//     ENABLE_LLM_SOURCE_CM5      the CM5 / Pi 5 co-processor, reached over the
//                                authenticated UART host link. Costs almost no
//                                flash — the model runs on the other end.
//     ENABLE_LLM_SOURCE_HTTP     OpenClaw over a configured HTTP(S) endpoint.
//                                Optional Wi-Fi client; no local model required.
//
//   Turning a source off removes it from every model picker; the feature and
//   its remaining sources are unaffected. Master off requires all sources off.
//
//   Keep these PLAIN LITERALS. CMakeLists regex-greps these exact lines to
//   decide which files reach the compiler and does not evaluate the
//   preprocessor, so nesting a source inside `#if ENABLE_LLM_BACKEND` would
//   still be read as its literal and compile the engine with the feature off.
//   The dependency between them is enforced by #error in §8 instead.
//
//   All off unless chosen (since 2026-11-20): a build from these defaults has
//   no assistant. The guided setup (tools/build_config.py new, group
//   "Assistant") or a saved configuration turns on a source, and the master
//   switch with it.
#define ENABLE_LLM_BACKEND          0
#define ENABLE_LLM_SOURCE_ONBOARD   0
#define ENABLE_LLM_SOURCE_CM5       0
#define ENABLE_LLM_SOURCE_HTTP      0

// On-board source only: max KV / attention context in tokens (0 = use
// checkpoint's seq_len only). Lower uses less PSRAM; must cover prompt + max
// generation. Typical tiny models: 256–1024. Not behind
// `#if ENABLE_LLM_SOURCE_ONBOARD`: that test is false here now, before a
// board profile or a saved configuration switches the source on further down,
// so the value would silently come from the #ifndef fallback in System_LLM.h
// (the same 1024) and an edit of this line would do nothing.
#define LLM_MAX_CONTEXT_LEN     1024

// Maps: offline maps and waypoints web page.
#define ENABLE_MAPS             1   // CARRIER BUILD: dropped for BT flash headroom; was 1


// =============================================================================
// 6. DIAGNOSTICS  —  Debug-output defaults
// =============================================================================
// Debug flags are runtime settings (/system/debug.json; `debug*` commands and
// the /logging page). A freshly erased device boots with every flag OFF.
//
// Set this to 1 for a test image that should boot with EVERY debug flag and
// sub-flag ON — the registry defaults, the early-boot mask used before
// settings load, and the page console.log switch — so the very first boot
// already logs everything. The flags stay runtime-editable; only their
// default changes. Expect a much busier console and a heavier debug queue:
// not for release images.
#define ENABLE_DEBUG_ALL_BY_DEFAULT 0


// =============================================================================
// CHECKED-IN DEPLOYMENT PROFILE OVERRIDE
// =============================================================================
// Ordinary developer builds keep using the editable values above. A deployment
// build defines HW1_DEPLOYMENT_CONFIG_HEADER to an absolute, quoted header path;
// that header may #undef/redefine user-facing values before the derived rules
// below run. The root build, component source-list filter, and compiler all
// resolve the same profile file, so a lean build never depends on temporarily
// rewriting this shared header and restoring it afterward.
// A board feature profile (boards/<board>.features.h, selected by HW_BOARD)
// applies first; a deployment profile may then refine it further. An ordinary
// build may instead supply an isolated feature configuration. CMake rejects
// combining that configuration with a named deployment's release contract.
#ifdef HW1_BOARD_CONFIG_HEADER
#include HW1_BOARD_CONFIG_HEADER
#endif
#ifdef HW1_DEPLOYMENT_CONFIG_HEADER
#include HW1_DEPLOYMENT_CONFIG_HEADER
#endif
#ifdef HW1_FEATURE_CONFIG_HEADER
#include HW1_FEATURE_CONFIG_HEADER
#endif

// A base XIAO ESP32S3 has no PDM microphone or camera: both sit on the Sense
// expansion board. The two defaults above are resolved before the override
// headers, so an override that clears the Sense flag must clear the sensors
// too. The microphone pins exist only in the Sense board block, so that
// combination is rejected here. The camera pins are fixed in
// System_Camera_DVP.cpp and a Sense board built without its SD card and
// microphone may keep the camera (bench-checked on such a board), so the camera
// is left to the profile: a base XIAO sets ENABLE_CAMERA_SENSOR 0.
#if defined(ARDUINO_XIAO_ESP32S3_DEV) && !defined(ARDUINO_XIAO_ESP32S3_SENSE_DEV) && !XIAO_ESP32S3_SENSE_ENABLED && ENABLE_MICROPHONE_SENSOR
  #error "XIAO_ESP32S3_SENSE_ENABLED 0 needs ENABLE_MICROPHONE_SENSOR 0 (and ENABLE_CAMERA_SENSOR 0 on a base XIAO); see configurations/xiao-base.json"
#endif

// ╔═══════════════════════════════════════════════════════════════════════════╗
// ║                    END OF USER CONFIGURATION                              ║
// ╚═══════════════════════════════════════════════════════════════════════════╝


// =============================================================================
// FEATURE LEVEL CONSTANTS (do not modify)
// =============================================================================

#define I2C_LEVEL_DISABLED   0
#define I2C_LEVEL_OLED_ONLY  1
#define I2C_LEVEL_STANDALONE 2
#define I2C_LEVEL_FULL       3
#define I2C_LEVEL_CUSTOM     4

#define NET_LEVEL_DISABLED   0
#define NET_LEVEL_WIFI_ONLY  1
#define NET_LEVEL_WIFI_HTTP  2
#define NET_LEVEL_WIFI_ESPNOW 3
#define NET_LEVEL_CUSTOM     4

#define WEB_LEVEL_DISABLED   0
#define WEB_LEVEL_CORE       1
#define WEB_LEVEL_STANDARD   2
#define WEB_LEVEL_FULL       3
#define WEB_LEVEL_CUSTOM     4

#define DISPLAY_TYPE_NONE      0
#define DISPLAY_TYPE_SSD1306   1
#define DISPLAY_TYPE_ST7789    2
#define DISPLAY_TYPE_ILI9341   3
#define DISPLAY_TYPE_ST7789_P4_EYE 4
#define DISPLAY_TYPE_HX8394_WAVESHARE 5

#define INPUT_DEVICE_TYPE_NONE           0
#define INPUT_DEVICE_TYPE_SEESAW_GAMEPAD 1
#define INPUT_DEVICE_TYPE_ANO_ENCODER    2
#define INPUT_DEVICE_TYPE_GPIO_ENCODER   3
#define INPUT_DEVICE_TYPE_GT911_TOUCH    4
#define INPUT_DEVICE_TYPE_IMU            5

#define IMU_DEVICE_TYPE_BNO055           1
#define IMU_DEVICE_TYPE_ADAFRUIT_4517    2

// The generic color TFT branches still use example wiring and do not supply
// the SSD1306-compatible framebuffer/commands expected by the shared UI.
// A saved selection must not advertise them as working display backends.
#if defined(HW1_FEATURE_CONFIG_HEADER) && \
    (DISPLAY_TYPE == DISPLAY_TYPE_ST7789 || DISPLAY_TYPE == DISPLAY_TYPE_ILI9341)
  #error "Generic color TFT displays need an integrated UI backend and board wiring; use SSD1306 or the P4X-EYE display profile"
#endif

// =============================================================================
// DERIVED FLAGS (automatically set based on I2C_FEATURE_LEVEL)
// =============================================================================

#if I2C_FEATURE_LEVEL == I2C_LEVEL_DISABLED
  // Level 0: Everything disabled
  #define ENABLE_I2C_SYSTEM       0
  #define ENABLE_OLED_DISPLAY     0
  #define ENABLE_THERMAL_SENSOR   0
  #define ENABLE_TOF_SENSOR       0
  #define ENABLE_IMU_SENSOR       0
  #define ENABLE_GAMEPAD_SENSOR   0
  #define ENABLE_APDS_SENSOR      0
  #define ENABLE_GPS_SENSOR       0
  #define ENABLE_FM_RADIO         0
  #define ENABLE_RTC_SENSOR       0
  #define ENABLE_PRESENCE_SENSOR  0
  #define ENABLE_SERVO            0

#elif I2C_FEATURE_LEVEL == I2C_LEVEL_OLED_ONLY
  // Level 1: OLED only, no sensors
  #define ENABLE_I2C_SYSTEM       1
  #define ENABLE_OLED_DISPLAY     1
  #define ENABLE_THERMAL_SENSOR   0
  #define ENABLE_TOF_SENSOR       0
  #define ENABLE_IMU_SENSOR       0
  #define ENABLE_GAMEPAD_SENSOR   0
  #define ENABLE_APDS_SENSOR      0
  #define ENABLE_GPS_SENSOR       0
  #define ENABLE_FM_RADIO         0
  #define ENABLE_RTC_SENSOR       0
  #define ENABLE_PRESENCE_SENSOR  0
  #define ENABLE_SERVO            0

#elif I2C_FEATURE_LEVEL == I2C_LEVEL_STANDALONE
  // Level 2: OLED + Gamepad for standalone device control
  #define ENABLE_I2C_SYSTEM       1
  #define ENABLE_OLED_DISPLAY     1
  #define ENABLE_THERMAL_SENSOR   0
  #define ENABLE_TOF_SENSOR       0
  #define ENABLE_IMU_SENSOR       0
  #define ENABLE_GAMEPAD_SENSOR   1
  #define ENABLE_APDS_SENSOR      0
  #define ENABLE_GPS_SENSOR       0
  #define ENABLE_FM_RADIO         0
  #define ENABLE_RTC_SENSOR       0
  #define ENABLE_PRESENCE_SENSOR  0
  #define ENABLE_SERVO            0

#elif I2C_FEATURE_LEVEL == I2C_LEVEL_FULL
  // Level 3: Everything enabled
  #define ENABLE_I2C_SYSTEM       1
  #define ENABLE_OLED_DISPLAY     1
  #define ENABLE_THERMAL_SENSOR   1
  #define ENABLE_TOF_SENSOR       1
  #define ENABLE_IMU_SENSOR       1
  #define ENABLE_GAMEPAD_SENSOR   1
  #define ENABLE_APDS_SENSOR      1
  #define ENABLE_GPS_SENSOR       1
  #define ENABLE_FM_RADIO         1
  #define ENABLE_RTC_SENSOR       1
  #define ENABLE_PRESENCE_SENSOR  1
  #define ENABLE_SERVO            1

#else  // I2C_LEVEL_CUSTOM
  // Level 4: Custom sensor selection from user config section
  #define ENABLE_I2C_SYSTEM       1
  #define ENABLE_OLED_DISPLAY     CUSTOM_ENABLE_OLED
  #define ENABLE_THERMAL_SENSOR   CUSTOM_ENABLE_THERMAL
  #define ENABLE_TOF_SENSOR       CUSTOM_ENABLE_TOF
  #define ENABLE_IMU_SENSOR       CUSTOM_ENABLE_IMU
  #define ENABLE_GAMEPAD_SENSOR   CUSTOM_ENABLE_GAMEPAD
  #define ENABLE_APDS_SENSOR      CUSTOM_ENABLE_APDS
  #define ENABLE_GPS_SENSOR       CUSTOM_ENABLE_GPS
  #define ENABLE_FM_RADIO         CUSTOM_ENABLE_FM_RADIO
  #define ENABLE_RTC_SENSOR       CUSTOM_ENABLE_RTC
  #define ENABLE_PRESENCE_SENSOR  CUSTOM_ENABLE_PRESENCE
  #define ENABLE_SERVO            CUSTOM_ENABLE_SERVO

#endif

// Matrix is an independent output peripheral; it does not replace the OLED.
#if I2C_FEATURE_LEVEL == I2C_LEVEL_FULL
  #define ENABLE_LED_MATRIX 1
#elif I2C_FEATURE_LEVEL == I2C_LEVEL_CUSTOM
  #ifndef CUSTOM_ENABLE_LED_MATRIX
    #define CUSTOM_ENABLE_LED_MATRIX 0
  #endif
  #define ENABLE_LED_MATRIX CUSTOM_ENABLE_LED_MATRIX
#else
  #define ENABLE_LED_MATRIX 0
#endif

// The IMU's backend (IMU_DEVICE_TYPE). Only the selected one compiles.
#define ENABLE_IMU_BNO055   (ENABLE_IMU_SENSOR && IMU_DEVICE_TYPE == IMU_DEVICE_TYPE_BNO055)
#define ENABLE_IMU_LSM6DSOX (ENABLE_IMU_SENSOR && IMU_DEVICE_TYPE == IMU_DEVICE_TYPE_ADAFRUIT_4517)
#if ENABLE_IMU_SENSOR && !ENABLE_IMU_BNO055 && !ENABLE_IMU_LSM6DSOX
  #error "IMU_DEVICE_TYPE must be 1 (BNO055) or 2 (Adafruit 4517) when the IMU is in the build"
#endif
// A saved chip choice without the IMU has no effect: reject it.
#if defined(HW1_FEATURE_CONFIG_HEADER) && !ENABLE_IMU_SENSOR && IMU_DEVICE_TYPE != IMU_DEVICE_TYPE_BNO055
  #error "IMU_DEVICE_TYPE picks the IMU chip; it needs the IMU (CUSTOM_ENABLE_IMU 1 at I2C_FEATURE_LEVEL 4), or keep it at 1"
#endif

// The encoder device: an Adafruit seesaw encoder board (5752 Quad Rotary
// Encoder, four RGB pixels, or 4991 Rotary Encoder with NeoPixel, one), used
// for its pixels through the LED commands' `encoder` target; the knobs and
// switches are not used. An independent optional I2C device like the matrix,
// but off at every level unless a configuration selects it (level 4): its
// addresses are shared with the ANO encoder, the gamepad and the MAX17048.
#if I2C_FEATURE_LEVEL == I2C_LEVEL_CUSTOM
  #ifndef CUSTOM_ENABLE_ENCODER
    #define CUSTOM_ENABLE_ENCODER 0
  #endif
  #define ENABLE_ENCODER CUSTOM_ENABLE_ENCODER
#else
  #define ENABLE_ENCODER 0
#endif

// The legacy OLED UI can also render to the SPI EYE backend without I2C.
#if DISPLAY_TYPE == DISPLAY_TYPE_ST7789_P4_EYE
  #undef ENABLE_OLED_DISPLAY
  #define ENABLE_OLED_DISPLAY 1
  #if !HW_BOARD_P4X_EYE
    #error "P4X-EYE display requires its explicit board profile"
  #endif
#endif

#if DISPLAY_TYPE == DISPLAY_TYPE_HX8394_WAVESHARE
  #undef ENABLE_OLED_DISPLAY
  #define ENABLE_OLED_DISPLAY 1
  #if !HW_BOARD_WAVESHARE_P4_TOUCH
    #error "HX8394 display requires the Waveshare LCD-5 board profile"
  #endif
#endif
#if ENABLE_SPEAKER && (!HW_BOARD_WAVESHARE_P4_TOUCH || !ENABLE_I2C_SYSTEM)
  #error "Speaker requires the Waveshare ES8311 backend and I2C"
#endif

// Override ENABLE_OLED_DISPLAY if DISPLAY_TYPE is NONE
#if DISPLAY_TYPE == DISPLAY_TYPE_NONE
  #undef ENABLE_OLED_DISPLAY
  #define ENABLE_OLED_DISPLAY 0
#endif

#if defined(HW1_FEATURE_CONFIG_HEADER) && DISPLAY_TYPE == DISPLAY_TYPE_SSD1306 && !ENABLE_OLED_DISPLAY
  #error "SSD1306 requires I2C and the OLED selection; enable I2C_FEATURE_LEVEL 1 or CUSTOM_ENABLE_OLED at level 4"
#endif

// =============================================================================
// DERIVED INPUT DEVICE FLAGS (based on INPUT_DEVICE_TYPE)
// =============================================================================
// Mutually exclusive: selecting ANO_ENCODER forces ENABLE_GAMEPAD_SENSOR off,
// because both occupy the same role (the OLED input source) and the seesaw
// driver would race the ANO driver for the STEMMA QT bus if both compiled in.
// The CMakeLists gate also skips the disabled driver's .cpp.
#define ENABLE_GT911_TOUCH (INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_GT911_TOUCH)
#if ENABLE_GT911_TOUCH && (!HW_BOARD_WAVESHARE_P4_TOUCH || !ENABLE_I2C_SYSTEM)
  #error "GT911 touch requires the Waveshare LCD-5 board and I2C"
#endif
#define ENABLE_GPIO_ENCODER (INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_GPIO_ENCODER)
// The EYE's three user keys belong to the same optional input controller.
// Profiles can disable them while retaining wheel gestures. Other boards do
// not acquire these GPIOs merely by selecting a native encoder.
#ifndef ENABLE_GPIO_ENCODER_BUTTONS
  #if HW_BOARD_P4X_EYE && ENABLE_GPIO_ENCODER
    #define ENABLE_GPIO_ENCODER_BUTTONS 1
  #else
    #define ENABLE_GPIO_ENCODER_BUTTONS 0
  #endif
#endif
#if ENABLE_GPIO_ENCODER_BUTTONS && (!HW_BOARD_P4X_EYE || !ENABLE_GPIO_ENCODER)
  #error "GPIO encoder auxiliary buttons require the P4X-EYE encoder profile"
#endif
// The IMU as the input device (Input_IMU.cpp): no chip of its own, it reads
// the motion layer's samples. Taps come from the software knock detector
// (HAL_Motion_KnockCore.h) and tilt from the direction of gravity. Both
// backends give them: the Adafruit 4517 streams its accelerometer at 416 Hz;
// the BNO055 is read at 100 Hz in a build with IMU input (and only then).
#define ENABLE_IMU_INPUT (INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_IMU)
// With the IMU as the input device, taps and tilt are the only way to use the
// board on its own (log in, navigate): the motion sensor and the input start
// at boot unless they were switched off and saved.
#define IMU_AUTOSTART_DEFAULT   (ENABLE_IMU_INPUT ? 1 : 0)
#define INPUT_AUTOSTART_DEFAULT (ENABLE_IMU_INPUT ? 1 : 0)
#if ENABLE_IMU_INPUT && !ENABLE_IMU_SENSOR
  #error "IMU input (INPUT_DEVICE_TYPE 5) needs the IMU in the build (CUSTOM_ENABLE_IMU 1 at I2C_FEATURE_LEVEL 4, IMU_DEVICE_TYPE 1 or 2)"
#endif
// The software knock detector and its settings, commands and trace: the 4517
// (its LSM6DS3TR-C feeds it; an LSM6DSOX keeps the chip's own tap engine),
// and the BNO055 when it is sampled fast enough for it (IMU input builds).
#define ENABLE_IMU_KNOCK_DETECTOR (ENABLE_IMU_LSM6DSOX || (ENABLE_IMU_BNO055 && ENABLE_IMU_INPUT))
// The tap threshold's default (imuTapThresholdMg): the 4517's from the sign;
// the BNO055 sees knocks about a third as strong (62.5 Hz filter, 100 Hz
// reads; soft pod taps peak from about 255 mg): HAL_Motion_KnockCore.h's
// kKnockThresholdMg*.
#define IMU_TAP_THRESHOLD_DEFAULT_MG (ENABLE_IMU_BNO055 ? 300 : 1300)
// An input device that is not an I2C device of its own: it starts by a direct
// call (inputStartInternal), not through the I2C sensor start queue.
#define ENABLE_INPUT_DIRECT_START (ENABLE_GPIO_ENCODER || ENABLE_IMU_INPUT)
#if INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_ANO_ENCODER && ENABLE_I2C_SYSTEM
  #undef  ENABLE_GAMEPAD_SENSOR
  #define ENABLE_GAMEPAD_SENSOR 0
  #define ENABLE_ANO_ENCODER    1
#elif INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_SEESAW_GAMEPAD
  #define ENABLE_ANO_ENCODER    0
#else  // INPUT_DEVICE_TYPE_NONE
  #undef  ENABLE_GAMEPAD_SENSOR
  #define ENABLE_GAMEPAD_SENSOR 0
  #define ENABLE_ANO_ENCODER    0
#endif

// Convenience: "is there ANY input device that drives the OLED UI?" Used to
// gate the OLED's input-handling code so it compiles for either driver.
// The two source-specific paths inside each block stay gated on their own
// ENABLE_* flag.
#define ENABLE_OLED_INPUT  (ENABLE_GAMEPAD_SENSOR || ENABLE_ANO_ENCODER || ENABLE_GPIO_ENCODER || ENABLE_GT911_TOUCH || ENABLE_IMU_INPUT)

// Keep legacy auto-disable behavior, but reject an ineffective saved choice.
#if defined(HW1_FEATURE_CONFIG_HEADER)
  #if INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_SEESAW_GAMEPAD && !ENABLE_GAMEPAD_SENSOR
    #error "Seesaw gamepad input requires I2C and its gamepad selection; use I2C_FEATURE_LEVEL 2 or CUSTOM_ENABLE_GAMEPAD at level 4"
  #elif INPUT_DEVICE_TYPE == INPUT_DEVICE_TYPE_ANO_ENCODER && !ENABLE_I2C_SYSTEM
    #error "ANO encoder input requires I2C_FEATURE_LEVEL greater than 0"
  #endif
#endif

// The device-start queue is only used by optional sensors that initialize in
// their own tasks. Infrastructure-only I2C builds (for example FeatherS3[D]'s
// MAX17048 battery gauge) transact directly through I2cDeviceManager and must
// not pay for an idle 4 KB task that wakes every 100 ms.
#define ENABLE_I2C_SENSOR_QUEUE \
  (ENABLE_THERMAL_SENSOR || ENABLE_TOF_SENSOR || ENABLE_IMU_SENSOR || \
   ENABLE_GAMEPAD_SENSOR || ENABLE_ANO_ENCODER || ENABLE_GT911_TOUCH || ENABLE_APDS_SENSOR || ENABLE_GPS_SENSOR || \
   ENABLE_FM_RADIO || ENABLE_RTC_SENSOR || ENABLE_PRESENCE_SENSOR || ENABLE_ENCODER)

// =============================================================================
// DERIVED NETWORK FLAGS (based on NETWORK_FEATURE_LEVEL)
// =============================================================================

#if NETWORK_FEATURE_LEVEL == NET_LEVEL_DISABLED
  #define ENABLE_WIFI         0
  #define ENABLE_ESPNOW       0
#elif NETWORK_FEATURE_LEVEL == NET_LEVEL_WIFI_ONLY
  #define ENABLE_WIFI         1
  #define ENABLE_ESPNOW       0
#elif NETWORK_FEATURE_LEVEL == NET_LEVEL_WIFI_HTTP
  #define ENABLE_WIFI         1
  #define ENABLE_ESPNOW       0
#elif NETWORK_FEATURE_LEVEL == NET_LEVEL_WIFI_ESPNOW
  #define ENABLE_WIFI         1
  #define ENABLE_ESPNOW       1
#else // NET_LEVEL_CUSTOM
  #define ENABLE_WIFI         CUSTOM_ENABLE_NET_WIFI
  #define ENABLE_ESPNOW       CUSTOM_ENABLE_NET_ESPNOW
#endif

// =============================================================================
// DERIVED WEB FLAGS (based on WEB_FEATURE_LEVEL)
// =============================================================================

#undef ENABLE_HTTP_SERVER
#if !ENABLE_WIFI
  #define ENABLE_HTTP_SERVER 0
#elif NETWORK_FEATURE_LEVEL == NET_LEVEL_CUSTOM
  // Custom level: use explicit flag (but still gated by WEB_FEATURE_LEVEL)
  #if !CUSTOM_ENABLE_NET_HTTP || WEB_FEATURE_LEVEL == WEB_LEVEL_DISABLED
    #define ENABLE_HTTP_SERVER 0
  #else
    #define ENABLE_HTTP_SERVER 1
  #endif
#elif NETWORK_FEATURE_LEVEL < NET_LEVEL_WIFI_HTTP
  #define ENABLE_HTTP_SERVER 0
#elif WEB_FEATURE_LEVEL == WEB_LEVEL_DISABLED
  #define ENABLE_HTTP_SERVER 0
#else
  #define ENABLE_HTTP_SERVER 1
#endif

// Migration tool: backup/restore endpoints for the HardwareOne Migration Tool.
// Defaults to whatever ENABLE_HTTP_SERVER is. It needs ENABLE_HTTP_SERVER=1:
// the authenticated /api/backup endpoint uses the auth helpers from
// WebServer_Server, and the FTS restore-only server uses the web server's
// reply helpers and server handle. Set it to 0 to leave it out of a web build.
#ifndef ENABLE_MIGRATION_TOOL
#define ENABLE_MIGRATION_TOOL ENABLE_HTTP_SERVER
#endif
#if ENABLE_MIGRATION_TOOL && !ENABLE_HTTP_SERVER
#error "ENABLE_MIGRATION_TOOL needs ENABLE_HTTP_SERVER"
#endif

// httpd type stubs — provided whenever the real <esp_http_server.h> isn't
// pulled in by this TU. The typedef alias is compatible with the real
// header (same struct tag), so it's safe even when both are visible.
#if !ENABLE_HTTP_SERVER
  #ifndef HW_HTTPD_TYPES_DEFINED
    #define HW_HTTPD_TYPES_DEFINED 1
    typedef struct httpd_req httpd_req_t;
    typedef void* httpd_handle_t;
  #endif
#endif

#if WEB_FEATURE_LEVEL == WEB_LEVEL_DISABLED
  #define ENABLE_WEB_SENSORS    0
  #define ENABLE_WEB_BLUETOOTH  0
  #define ENABLE_WEB_SPEECH     0
  #define ENABLE_WEB_ESPNOW     0
  #define ENABLE_WEB_BOND       0
  #define ENABLE_WEB_MQTT       0
  #define ENABLE_WEB_GAMES      0
  #define ENABLE_WEB_MAPS       0
  #define ENABLE_WEB_BATTERY    0
  #define ENABLE_WEB_R1_HEALTH  0
  #define ENABLE_WEB_POWER      0
#elif WEB_FEATURE_LEVEL == WEB_LEVEL_CORE
  #define ENABLE_WEB_SENSORS    0
  #define ENABLE_WEB_BLUETOOTH  0
  #define ENABLE_WEB_SPEECH     0
  #define ENABLE_WEB_ESPNOW     0
  #define ENABLE_WEB_BOND       0
  #define ENABLE_WEB_MQTT       0
  #define ENABLE_WEB_GAMES      0
  #define ENABLE_WEB_MAPS       0
  #define ENABLE_WEB_BATTERY    0
  #define ENABLE_WEB_R1_HEALTH  0
  #define ENABLE_WEB_POWER      0
#elif WEB_FEATURE_LEVEL == WEB_LEVEL_STANDARD
  #define ENABLE_WEB_SENSORS    1
  #define ENABLE_WEB_BLUETOOTH  0
  #define ENABLE_WEB_SPEECH     0
  #define ENABLE_WEB_ESPNOW     1
  #define ENABLE_WEB_BOND       1
  #define ENABLE_WEB_MQTT       1
  #define ENABLE_WEB_GAMES      0
  #define ENABLE_WEB_MAPS       0
  #define ENABLE_WEB_BATTERY    1
  #define ENABLE_WEB_R1_HEALTH  0
  #define ENABLE_WEB_POWER      1
#elif WEB_FEATURE_LEVEL == WEB_LEVEL_FULL
  #define ENABLE_WEB_SENSORS    1
  #define ENABLE_WEB_BLUETOOTH  1
  #define ENABLE_WEB_SPEECH     1
  #define ENABLE_WEB_ESPNOW     1
  #define ENABLE_WEB_BOND       1
  #define ENABLE_WEB_MQTT       1
  #define ENABLE_WEB_GAMES      1
  #define ENABLE_WEB_MAPS       1
  #define ENABLE_WEB_BATTERY    1
  #define ENABLE_WEB_R1_HEALTH  1
  #define ENABLE_WEB_POWER      1
#else // WEB_LEVEL_CUSTOM
  #define ENABLE_WEB_SENSORS    CUSTOM_ENABLE_WEB_SENSORS
  #define ENABLE_WEB_BLUETOOTH  CUSTOM_ENABLE_WEB_BLUETOOTH
  #define ENABLE_WEB_SPEECH     CUSTOM_ENABLE_WEB_SPEECH
  #define ENABLE_WEB_ESPNOW     CUSTOM_ENABLE_WEB_ESPNOW
  #define ENABLE_WEB_BOND       CUSTOM_ENABLE_WEB_BOND
  #define ENABLE_WEB_MQTT       CUSTOM_ENABLE_WEB_MQTT
  #define ENABLE_WEB_GAMES      CUSTOM_ENABLE_WEB_GAMES
  #define ENABLE_WEB_MAPS       CUSTOM_ENABLE_WEB_MAPS
  #define ENABLE_WEB_BATTERY    CUSTOM_ENABLE_WEB_BATTERY
  #define ENABLE_WEB_R1_HEALTH  CUSTOM_ENABLE_WEB_R1_HEALTH
  #define ENABLE_WEB_POWER      CUSTOM_ENABLE_WEB_POWER
#endif

// =============================================================================
// CROSS-FEATURE DEPENDENCY OVERRIDES
// =============================================================================
// Force-disable consequents when their prerequisites are missing. These rules
// run AFTER the per-domain derivations above so a CUSTOM-level user choice
// (e.g. CUSTOM_ENABLE_WEB_SPEECH=1) gets transparently zeroed when the
// dependency it needs (ENABLE_ESP_SR) is itself off.
//
// Each block is a single "if prerequisite missing → drop dependents" rule.
// Adding a new rule: pick the right prerequisite, undef + redefine each
// dependent. Don't try to predict combinations — let the rules compose.

// BLE app code requires the Bluedroid stack in the resolved sdkconfig.
// ENABLE_BLUETOOTH=1 requires that SDK stack. tools/build_config.py fixes
// CONFIG_BT_ENABLED=n for every QT Py configuration; without
// this guard its BT translation units would fail on missing SDK headers.
// Downgrading here
// keeps the ONE shared header correct for every per-board build lane, and the
// dependent rules below (WEB_BLUETOOTH, G2_GLASSES → R1_HEALTH/TESTSUITE)
// cascade off the derived value. components/hardwareone/CMakeLists.txt applies
// the same downgrade to its grepped copy (HW_CFG_ENABLE_BLUETOOTH), so the
// coarse source-list filter and these compile-time gates cannot disagree.
// CONFIG_IDF_TARGET doubles as the "sdkconfig.h was actually loaded" sentinel
// (see the guarded include at the top of this file).
#if defined(CONFIG_IDF_TARGET) && \
    (!defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BT_BLUEDROID_ENABLED))
  #undef ENABLE_BLUETOOTH
  #define ENABLE_BLUETOOTH 0
#endif

// HTTP server gates the entire web surface.
#if !ENABLE_HTTP_SERVER
  #undef ENABLE_WEB_SENSORS
  #undef ENABLE_WEB_BLUETOOTH
  #undef ENABLE_WEB_SPEECH
  #undef ENABLE_WEB_ESPNOW
  #undef ENABLE_WEB_BOND
  #undef ENABLE_WEB_MQTT
  #undef ENABLE_WEB_GAMES
  #undef ENABLE_WEB_MAPS
  #undef ENABLE_WEB_BATTERY
  #undef ENABLE_WEB_R1_HEALTH
  #undef ENABLE_WEB_POWER
  #define ENABLE_WEB_SENSORS    0
  #define ENABLE_WEB_BLUETOOTH  0
  #define ENABLE_WEB_SPEECH     0
  #define ENABLE_WEB_ESPNOW     0
  #define ENABLE_WEB_BOND       0
  #define ENABLE_WEB_MQTT       0
  #define ENABLE_WEB_GAMES      0
  #define ENABLE_WEB_MAPS       0
  #define ENABLE_WEB_BATTERY    0
  #define ENABLE_WEB_R1_HEALTH  0
  #define ENABLE_WEB_POWER      0
#endif

// HTTPS rides on top of HTTP server.
#if !ENABLE_HTTP_SERVER && ENABLE_HTTPS
  #undef ENABLE_HTTPS
  #define ENABLE_HTTPS 0
#endif

// The pipe is an optional central capability, independent of the G2 renderer.
#if !ENABLE_BLUETOOTH
  #undef ENABLE_BLE_PHONE_PIPE
  #define ENABLE_BLE_PHONE_PIPE 0
#endif
#if !ENABLE_BLUETOOTH
  #undef ENABLE_BLE_COEX_RECORDS
  #define ENABLE_BLE_COEX_RECORDS 0
#endif
#if ENABLE_BLE_PHONE_PIPE && defined(CONFIG_IDF_TARGET)
  #if !defined(CONFIG_BT_BLUEDROID_ENABLED)
    #error "The Android phone pipe requires Bluedroid"
  #endif
  #if ENABLE_G2_GLASSES && CONFIG_BT_ACL_CONNECTIONS < 4
    #error "G2 plus phone requires four BLE ACL slots (two arms, phone, optional ring)"
  #endif
  // The pipe Session (about 29 KB of stream windows) is EXT_RAM_BSS_ATTR; without
  // PSRAM .bss BLE_PhonePipe.cpp would silently place it in internal RAM.
  #if defined(CONFIG_IDF_TARGET_ESP32P4) && !(defined(CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY) && CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY)
    #error "The phone pipe on ESP32-P4 needs CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY=y (its Session lives in PSRAM)"
  #endif
#endif

// Bluetooth web page needs the BLE radio.
#if !ENABLE_BLUETOOTH
  #undef ENABLE_WEB_BLUETOOTH
  #define ENABLE_WEB_BLUETOOTH 0
#endif

// Speech web page needs the SR engine.
#if !ENABLE_ESP_SR
  #undef ENABLE_WEB_SPEECH
  #define ENABLE_WEB_SPEECH 0
#endif

// ESP-NOW pages (mesh + bonded-mode UI) need the ESP-NOW transport.
#if !ENABLE_ESPNOW
  #undef ENABLE_WEB_ESPNOW
  #undef ENABLE_WEB_BOND
  #define ENABLE_WEB_ESPNOW 0
  #define ENABLE_WEB_BOND 0
#endif

// MQTT web page needs the MQTT subsystem.
#if !ENABLE_MQTT
  #undef ENABLE_WEB_MQTT
  #define ENABLE_WEB_MQTT 0
#endif

// Apps web pages mirror their app flag.
#if !ENABLE_GAMES
  #undef ENABLE_WEB_GAMES
  #define ENABLE_WEB_GAMES 0
#endif

// A Dark Room sits beneath the games web subsystem. If web games are off
// (master off, or the web feature level disables them), force it off.
#if !ENABLE_WEB_GAMES
  #undef ENABLE_WEB_GAME_DARKROOM
  #define ENABLE_WEB_GAME_DARKROOM 0
#endif
#if !ENABLE_MAPS
  #undef ENABLE_WEB_MAPS
  #define ENABLE_WEB_MAPS 0
#endif

// G2 glasses need the BLE radio — the ESP32 is a BLE central for them. Force
// the feature off when Bluetooth is compiled out, so a BARE `#if ENABLE_G2_GLASSES`
// is correct everywhere instead of silently evaluating 1 on a BT-off board.
// Same shape as the ENABLE_R1_HEALTH rule below; ENABLE_G2_GLASSES stays a plain
// literal above so CMake can grep it (CMake takes the FIRST regex match, i.e. the
// literal — and HW_CFG_BUILD_G2 already ANDs in HW_CFG_ENABLE_BLUETOOTH itself).
#if !ENABLE_BLUETOOTH
  #undef ENABLE_G2_GLASSES
  #define ENABLE_G2_GLASSES 0
#endif

// R1 Health needs BT + G2 (ring transport). Force feature + web page off
// when either prerequisite is missing. ENABLE_R1_HEALTH is a plain literal
// above so CMake can grep it; this is the runtime/compile truth for TUs.
#if !(ENABLE_BLUETOOTH && ENABLE_G2_GLASSES)
  #undef ENABLE_R1_HEALTH
  #define ENABLE_R1_HEALTH 0
#endif
#if !ENABLE_R1_HEALTH
  #undef ENABLE_WEB_R1_HEALTH
  #define ENABLE_WEB_R1_HEALTH 0
#endif

// The Tests page is a G2 lens page: it needs BT + G2 for the same reason R1
// Health does. Plain literal above for CMake; this is the compile truth.
#if !(ENABLE_BLUETOOTH && ENABLE_G2_GLASSES)
  #undef ENABLE_G2_TESTSUITE
  #define ENABLE_G2_TESTSUITE 0
#endif

// The QuickList row is a G2 feature: same rule as the Tests page.
#if !(ENABLE_BLUETOOTH && ENABLE_G2_GLASSES)
  #undef ENABLE_G2_QUICKLIST
  #define ENABLE_G2_QUICKLIST 0
#endif

// MQTT subsystem itself requires WiFi (broker is over TCP).
#if !ENABLE_WIFI
  #if defined(HW1_FEATURE_CONFIG_HEADER) && ENABLE_MQTT
    #error "ENABLE_MQTT requires WiFi; enable networking/WiFi or disable MQTT in saved configuration"
  #endif
  #undef ENABLE_MQTT
  #define ENABLE_MQTT 0
#endif

// Bonded mode rides on ESP-NOW.
#if !ENABLE_ESPNOW
  #undef ENABLE_BONDED_MODE
  #define ENABLE_BONDED_MODE 0
#endif

// File catch-up (both sides) rides on ESP-NOW.
#if !ENABLE_ESPNOW
  #undef ENABLE_ESPNOW_SEND
  #define ENABLE_ESPNOW_SEND 0
  #undef ENABLE_ESPNOW_COLLECT
  #define ENABLE_ESPNOW_COLLECT 0
#endif

// Note: ENABLE_LLM_SOURCE_ONBOARD needs PSRAM. CMake gates its source files on
// this flag alone (no target or PSRAM check); a build without PSRAM must set it
// to 0 in its feature header or saved configuration.

// =============================================================================
// MEMORY SAVINGS REFERENCE
// =============================================================================
// Level DISABLED (0): Maximum savings
//   - All I2C code excluded (~100KB+ flash, ~50KB+ RAM saved)
//
// Level OLED_ONLY (1): Moderate savings  
//   - OLED display works for boot progress, menus, status
//   - Sensors disabled (~80KB flash, ~45KB RAM saved vs FULL)
//
// Level STANDALONE (2): OLED + Gamepad + Bluetooth
//   - Standalone device control via gamepad
//   - BLE communication with smart glasses
//   - GAMEPAD: +8-12KB flash, +6KB RAM (Seesaw)
//
// Level FULL (3): All features enabled
//   - THERMAL: +20-25KB flash, +15KB RAM (MLX90640)
//   - TOF:     +25-30KB flash, +10KB RAM (VL53L4CX)
//   - IMU:     +12-18KB flash, +8KB RAM  (BNO055 backend)
//   - GAMEPAD: +8-12KB flash,  +6KB RAM  (Seesaw)
//   - APDS:    +6-10KB flash,  +4KB RAM  (APDS9960)
//   - GPS:     +5-8KB flash,   +4KB RAM  (PA1010D)
//   - FM:      +5-8KB flash,   +3KB RAM  (SI4713)
//   - PRESENCE:+4-6KB flash,   +2KB RAM  (STHS34PF80)

// =============================================================================
// BOARD HARDWARE CONFIGURATION
// =============================================================================
// Supported boards are auto-detected via Arduino board defines from menuconfig.
// Each board has specific I2C pins, NeoPixel pins, and battery monitoring.
//
// To add a new board:
//   1. Set CONFIG_ARDUINO_VARIANT in menuconfig (Component config -> Arduino)
//   2. The define is: ARDUINO_<UPPERCASE_VARIANT>_DEV (e.g., adafruit_qtpy_esp32 -> ARDUINO_ADAFRUIT_QTPY_ESP32_DEV)
//   3. Add a new #elif block below with the appropriate pin definitions
//   4. Update the BOARD_NAME string for identification
// =============================================================================

// --- Espressif ESP32-P4X-EYE: explicit board identity, not every P4 chip. ---
#if HW_BOARD_P4X_EYE
  #include "System_Board_P4X_EYE.h"
  #define BOARD_SUPPORTED 1
  #define BOARD_NAME "Espressif ESP32-P4X-EYE"
  #define I2C_SDA_PIN_DEFAULT -1
  #define I2C_SCL_PIN_DEFAULT -1
  #define NEOPIXEL_PIN_DEFAULT -1
  #define NEOPIXEL_POWER_PIN -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  #define USER_LED_PIN -1
  #define BATTERY_ADC_PIN -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC 0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

// --- Waveshare ESP32-P4-WIFI6-Touch-LCD-5 (initial headless support). ---
#elif HW_BOARD_WAVESHARE_P4_TOUCH
  #if !defined(CONFIG_IDF_TARGET_ESP32P4)
    #error "Waveshare P4 Touch requires ESP32-P4"
  #endif
  #define BOARD_SUPPORTED 1
  #define BOARD_NAME "Waveshare ESP32-P4-WIFI6-Touch-LCD-5"
  #include "System_Board_WaveshareP4.h"
  #define I2C_SDA_PIN_DEFAULT 7
  #define I2C_SCL_PIN_DEFAULT 8
  #define NEOPIXEL_PIN_DEFAULT -1
  #define NEOPIXEL_POWER_PIN -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  #define USER_LED_PIN -1

// --- Adafruit QT Py ESP32 (ESP32-PICO) ---
#elif defined(ARDUINO_ADAFRUIT_QTPY_ESP32_DEV)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Adafruit QT Py ESP32"
  
  // I2C Bus Configuration (using Wire1 for sensor breakouts)
  #define I2C_SDA_PIN_DEFAULT   22
  #define I2C_SCL_PIN_DEFAULT   19
  
  // NeoPixel Configuration
  #define NEOPIXEL_PIN_DEFAULT  5
  #define NEOPIXEL_POWER_PIN    8
  #define NEOPIXEL_COUNT_DEFAULT 1
  
  // Battery Monitoring (no built-in battery monitor on QT Py)
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

  // UART host link (CM5/Linux command channel — System_UartLink.cpp).
  // Classic ESP32: UART0 is the console (through the USB-bridge chip), so the
  // link binds UART1 on this board's TX/RX header pins (GPIO32/7). Baud is
  // capped at 230400: above that the classic chip's UART clocks off APB,
  // which drifts under the power-save CPU scaling this firmware uses;
  // <=250k selects the scaling-immune REF_TICK source automatically.
  #define UART_LINK_PORT        Serial1
  #define UART_LINK_UART_NUM    1
  #define UART_LINK_TX_PIN      32
  #define UART_LINK_RX_PIN      7
  #define UART_LINK_BAUD_DEFAULT 230400
  #define UART_LINK_BAUD_MAX    230400

// --- Adafruit Feather ESP32 V2 ---
#elif defined(ARDUINO_ADAFRUIT_FEATHER_ESP32_V2_DEV)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Adafruit Feather ESP32 V2"
  
  // I2C Bus Configuration (primary Wire bus)
  #define I2C_SDA_PIN_DEFAULT   22
  #define I2C_SCL_PIN_DEFAULT   20
  
  // NeoPixel Configuration
  #define NEOPIXEL_PIN_DEFAULT  0
  #define NEOPIXEL_POWER_PIN    2
  #define NEOPIXEL_COUNT_DEFAULT 1
  
  // Battery Monitoring — Feather V2 has the VBAT/2 ADC divider on GPIO35.
  #define BATTERY_ADC_PIN       35
  #define BATTERY_MONITOR_AVAILABLE 1
  #define BATTERY_BACKEND_ADC        1
  #define BATTERY_BACKEND_FUEL_GAUGE 0

  // UART host link — UART1 on the Feather V2's TX/RX header pins (GPIO8/7).
  // Console stays on UART0 through the bridge chip.
  //
  // The 230400 DEFAULT is not a hardware limit — classic ESP32 UART handles far
  // more. It is the largest baud the Arduino HAL still clocks from REF_TICK
  // (REF_TICK_BAUDRATE_LIMIT = 250000 in esp32-hal-uart.c). REF_TICK is a fixed
  // 1 MHz source, immune to CPU/APB frequency changes; above it the HAL falls
  // back to UART_SCLK_APB, whose rate follows the CPU clock whenever the CPU
  // drops BELOW 80 MHz (240/160/80 are all PLL-derived and pin APB at 80 MHz;
  // only the XTAL-derived 40 MHz moves it).
  //
  // MAX is therefore 460800, not 230400: the one state that would corrupt an
  // APB-clocked link is UltraSaver's 40 MHz idle floor, and the clock policy
  // clamps that floor to 80 MHz while a >REF_TICK link is running (see
  // powerDecide in System_Power.cpp). 460800 is worth reaching for — captured
  // audio is 32000 B/s, so 230400 (23040 B/s) transfers a recording SLOWER than
  // real time while 460800 (46080 B/s) outruns it.
  //
  // Opt in at runtime with `uartlinkbaud 460800`; the CM5's config.yaml
  // link.baud must match exactly. Still below live-pcm-v1's 921600 floor, so
  // live streaming remains unavailable on this board either way.
  #define UART_LINK_PORT        Serial1
  #define UART_LINK_UART_NUM    1
  #define UART_LINK_TX_PIN      8
  #define UART_LINK_RX_PIN      7
  #define UART_LINK_BAUD_DEFAULT 230400
  #define UART_LINK_BAUD_MAX    460800

// --- Seeed Studio XIAO ESP32S3 Sense (with camera/mic expansion) ---
// Note: Sense uses same variant as base XIAO ESP32S3, expansion board is add-on hardware
// XIAO_ESP32S3_SENSE_ENABLED (default 1, top of this file) selects this block.
// IMPORTANT: This block MUST come before the base XIAO block so it matches first
#elif defined(ARDUINO_XIAO_ESP32S3_SENSE_DEV) || (defined(ARDUINO_XIAO_ESP32S3_DEV) && XIAO_ESP32S3_SENSE_ENABLED)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Seeed XIAO ESP32S3 Sense"
  
  // I2C Bus Configuration (same as base XIAO ESP32S3)
  #define I2C_SDA_PIN_DEFAULT   5   // GPIO5 (D4)
  #define I2C_SCL_PIN_DEFAULT   6   // GPIO6 (D5)
  
  // NeoPixel Configuration (no built-in NeoPixel)
  #define NEOPIXEL_PIN_DEFAULT  -1
  #define NEOPIXEL_POWER_PIN    -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  
  // User LED - DISABLED on Sense board (GPIO21 is used for SD_CS)
  // The expansion board SD card takes priority over the base board LED
  #define USER_LED_PIN          -1
  #define USER_LED_ACTIVE_LOW   1
  
  // Battery Monitoring (XIAO Sense has no battery monitoring hardware)
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

  // Sense-specific: SD Card (directly on expansion board)
  // Verified working via sddiag: CS=21, SCK=7, MISO=8, MOSI=9
  #define SD_CS_PIN             21  // GPIO21 (directly on expansion board)
  #define SD_SCK_PIN            7   // GPIO7
  #define SD_MISO_PIN           8   // GPIO8
  #define SD_MOSI_PIN           9   // GPIO9
  
  // Sense-specific: Camera (directly on expansion board, I2C on GPIO39/40)
  #define CAMERA_AVAILABLE      1
  
  // Sense-specific: Digital Microphone PDM
  #define MIC_CLK_PIN           42  // GPIO42 (PDM clock)
  #define MIC_DATA_PIN          41  // GPIO41 (PDM data)
  // MSM261D3526H1CPM clock bands; the HAL avoids the mode-transition gap.
  #define MIC_PDM_LOW_POWER_MAX_HZ 900000
  #define MIC_PDM_STANDARD_MIN_HZ 1100000

  // UART host link — UART0 on D6/D7 (GPIO43/44, the XIAO's TX/RX pads; this
  // is what the CM5 carrier wires to the Pi's uart2). Requires the IDF
  // console to live on USB-Serial-JTAG, enforced by an #error in
  // System_UartLink.cpp. NOTE: the XIAO variant maps SPI SS=GPIO44 — inert
  // today (nothing calls setHwCs; SD uses explicit pins), but default-pin
  // hardware-CS SPI on this board would fight the link. Keep SPI explicit.
  #define UART_LINK_PORT        Serial0
  #define UART_LINK_UART_NUM    0
  #define UART_LINK_TX_PIN      43
  #define UART_LINK_RX_PIN      44
  // 2,000,000: divider-exact on BOTH ends, which is why it is the safe step up.
  // S3 = XTAL 40MHz / 2M = 20 (integer). Pi RP1 PL011 = 1 + 36/64 at a 50MHz
  // clk_uart, or 1 + 32/64 at 48MHz — exact either way, so the unresolved
  // 48-vs-50MHz question does not affect it (3M is only exact under one of
  // them). Measured gain is ~29% off voicefetch transfer, not ~50%: only 54%
  // of transfer time is on the wire, the rest is per-frame processing.
  #define UART_LINK_BAUD_DEFAULT 2000000
  #define UART_LINK_BAUD_MAX    3000000

// --- Seeed Studio XIAO ESP32S3 (base board without expansion) ---
// Selected by XIAO_ESP32S3_SENSE_ENABLED 0 on the xiao_s3 board
// (configurations/xiao-base.json). No camera, microphone or SD card.
#elif defined(ARDUINO_XIAO_ESP32S3_DEV)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Seeed XIAO ESP32S3"
  
  // I2C Bus Configuration (D4=SDA, D5=SCL per Seeed pinout)
  #define I2C_SDA_PIN_DEFAULT   5   // GPIO5 (D4)
  #define I2C_SCL_PIN_DEFAULT   6   // GPIO6 (D5)
  
  // NeoPixel Configuration (no built-in NeoPixel)
  #define NEOPIXEL_PIN_DEFAULT  -1
  #define NEOPIXEL_POWER_PIN    -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  
  // User LED (active low on GPIO21)
  #define USER_LED_PIN          21
  #define USER_LED_ACTIVE_LOW   1
  
  // Battery Monitoring (no dedicated ADC pin - requires external wiring)
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

  // UART host link — same wiring as the Sense block (UART0 on D6/D7).
  #define UART_LINK_PORT        Serial0
  #define UART_LINK_UART_NUM    0
  #define UART_LINK_TX_PIN      43
  #define UART_LINK_RX_PIN      44
  #define UART_LINK_BAUD_DEFAULT 2000000
  #define UART_LINK_BAUD_MAX    3000000

// --- Unexpected Maker FeatherS3 / FeatherS3[D] ---
// Set CONFIG_ARDUINO_VARIANT="um_feathers3" in menuconfig.
// Same variant macro covers the original FeatherS3 and the newer Series[D]
// variant (FeatherS3[D]); the pin map below targets the [D] specifically —
// see notes on VBAT/fuel-gauge below.
//
// IMPORTANT — PSRAM mode differs from the XIAO ESP32-S3:
//   FeatherS3 uses QUAD PSRAM, not Octal. Flip
//     CONFIG_SPIRAM_MODE_OCT=y  →  CONFIG_SPIRAM_MODE_QUAD=y
//   in sdkconfig.defaults.esp32s3, then `idf.py fullclean && idf.py build`.
//   Building with the wrong PSRAM mode produces a board that boots fine but
//   has no PSRAM (LLM, large web buffers will OOM).
#elif defined(ARDUINO_UM_FEATHERS3_DEV)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Unexpected Maker FeatherS3[D]"

  // I2C Bus Configuration — I2C1 (horizontal STEMMA QT, always-on LDO).
  // This is the same bus as the on-board MAX17048G fuel gauge at 0x36.
  // The board also has a second I2C bus (I2C2 on GPIO15/16, vertical
  // STEMMA QT, powered by LDO2) that the current codebase does not use.
  #define I2C_SDA_PIN_DEFAULT   8
  #define I2C_SCL_PIN_DEFAULT   9

  // NeoPixel Configuration — single on-board RGB LED on GPIO40.
  // GPIO39 enables LDO2, which powers the RGB LED (and I2C2). Driving
  // it HIGH (matching System_NeoPixel.cpp behavior) turns the LED on.
  #define NEOPIXEL_PIN_DEFAULT  40
  #define NEOPIXEL_POWER_PIN    39
  #define NEOPIXEL_COUNT_DEFAULT 1

  // Battery Monitoring — the FeatherS3[D] REMOVED the VBAT/2 ADC divider
  // present on the original FeatherS3 and replaced it with the MAX17048G
  // fuel gauge on I2C1 @ 0x36 (same horizontal STEMMA QT bus as the RTC
  // and other always-on sensors). The driver lives in i2csensor_max17048.cpp
  // and is selected via BATTERY_BACKEND_FUEL_GAUGE below; System_Battery
  // dispatches to it instead of the ADC path. Bus assignment defaults to
  // bus 0 (gSettings.fuelGaugeBus) because that's where the chip is wired.
  // (For the original FeatherS3 with VBAT_SENSE on GPIO2, set
  //  BATTERY_ADC_PIN=2, BATTERY_BACKEND_ADC=1, BATTERY_BACKEND_FUEL_GAUGE=0
  //  instead — and BATTERY_MONITOR_AVAILABLE=1.)
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 1
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 1

  // VBUS sense — the FeatherS3/[D] routes USB VBUS to GPIO 34 through a
  // voltage divider. Reads HIGH when USB is plugged in, LOW when not.
  // This is the only deterministic "is USB connected?" signal on the board:
  // the MAX17048's CRATE register lags by 30-60s after USB plug/unplug, so
  // relying on it alone makes the OLED stick on "USB" for almost a minute
  // after the user unplugs the cable. With this pin wired, System_Battery
  // overrides the CRATE-based heuristic with a direct GPIO read.
  // (Pin source: components/arduino/variants/um_feathers3/pins_arduino.h.)
  #define BATTERY_VBUS_SENSE_PIN 34

  // Second I2C bus — the FeatherS3[D] exposes the vertical STEMMA QT
  // connector on its own GPIO pair, powered via LDO2. Used by the dual-bus
  // I2C system (see System_I2C_Manager.h) when gSettings.i2c2Enabled
  // is set. LDO2 enable pin is GPIO39 (same as NEOPIXEL_POWER_PIN above —
  // driving GPIO39 HIGH powers both the RGB LED and I2C2).
  //
  // PIN MAPPING IS COUNTER-INTUITIVE: SDA = GPIO16, SCL = GPIO15. The
  // pinout image lists IO15/IO16 next to the I2C2 connector but doesn't
  // label which is which; empirical testing on the FeatherS3[D] shows the
  // connector wires SDA → IO16 and SCL → IO15 (opposite of how I2C1 maps
  // numerically). Verified by detecting an Adafruit OLED at 0x3D on the
  // vertical STEMMA QT only after swapping from the obvious 15/16 default.
  #define I2C2_SDA_PIN_DEFAULT  16
  #define I2C2_SCL_PIN_DEFAULT  15

  // I2C2 power gating — the vertical STEMMA QT (I2C2) rides on LDO2, which
  // is enabled by GPIO39. Physically the SAME pin as NEOPIXEL_POWER_PIN
  // above; the duplicate name documents the I2C2 role separately so that
  // (a) bus-1 init can drive the pin itself instead of relying on the
  // NeoPixel driver having run, and (b) future deep-sleep code can find
  // the right pin to drop via I2C2_POWER_PIN regardless of NeoPixel state.
  // Boards without a software-switchable I2C2 rail leave this at -1.
  #define I2C2_POWER_PIN        39

  // Antenna switch — the [D] routes the radio through an Infineon BGS12WN6
  // SPDT switch (S1) whose CTRL is net RF_CTL_ONBOARD on GPIO41 (MTDI), with
  // a 100k pull-down (R24). CTRL low = RF1 = the on-board 3D antenna (the
  // power-on state); CTRL high = RF2 = the u.FL connector. Source: the
  // FeatherS3[D] P4 schematic (UnexpectedMaker/esp32s3, series_d) and
  // CircuitPython's ANT_SWITCH = GPIO41. Selected by the wifiExternalAntenna
  // setting at boot (System_WiFi.cpp). The original FeatherS3 has no switch
  // and GPIO41 is free there, but the shared variant cannot tell them apart:
  // the setting is off by default, so an original board never drives it.
  #define WIFI_ANTENNA_SWITCH_PIN 41

  // UART host link — UART0 on the FeatherS3's TX/RX header pins (GPIO43/44).
  // Same electrical link as the XIAO's D6/D7, so the CM5 protocol is
  // bench-testable on this board with a 3.3V USB-UART dongle. Requires the
  // IDF console on USB-Serial-JTAG (enforced in System_UartLink.cpp).
  #define UART_LINK_PORT        Serial0
  #define UART_LINK_UART_NUM    0
  #define UART_LINK_TX_PIN      43
  #define UART_LINK_RX_PIN      44
  #define UART_LINK_BAUD_DEFAULT 921600
  #define UART_LINK_BAUD_MAX    3000000

// --- Generic ESP32 (fallback with warning) ---
#elif defined(ARDUINO_ESP32_DEV)
  #define BOARD_SUPPORTED       1
  #define BOARD_NAME            "Generic ESP32"
  #warning "Using generic ESP32 pin configuration. Verify I2C pins match your hardware."
  
  // I2C Bus Configuration (common defaults)
  #define I2C_SDA_PIN_DEFAULT   21
  #define I2C_SCL_PIN_DEFAULT   22
  
  // NeoPixel Configuration
  #define NEOPIXEL_PIN_DEFAULT  -1
  #define NEOPIXEL_POWER_PIN    -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  
  // Battery Monitoring (generic ESP32 — no known battery monitoring)
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

  // UART host link — this board's TX/RX header pins (GPIO1/3) ARE the UART0
  // console, so the link binds UART2 instead.
  // NOT the classic UART2 defaults (GPIO17/16): sdkconfig.defaults.esp32 sets
  // CONFIG_SPIRAM=y, so a generic-target build only runs on WROVER-class
  // modules, where GPIO16/17 are the in-module PSRAM /CE and CLK lines —
  // re-routing them through the GPIO matrix would fault the cache. GPIO32/33
  // are free on WROVER and matrix-routable for any UART.
  #define UART_LINK_PORT        Serial2
  #define UART_LINK_UART_NUM    2
  #define UART_LINK_TX_PIN      32
  #define UART_LINK_RX_PIN      33
  #define UART_LINK_BAUD_DEFAULT 230400
  #define UART_LINK_BAUD_MAX    230400

// --- Unsupported Board ---
#else
  #define BOARD_SUPPORTED       0
  #define BOARD_NAME            "Unknown/Unsupported"
  #warning "Board not explicitly supported. Using safe defaults. Check pin configuration!"
  
  // Safe fallback defaults (may not work - user should verify)
  #define I2C_SDA_PIN_DEFAULT   21
  #define I2C_SCL_PIN_DEFAULT   22
  #define NEOPIXEL_PIN_DEFAULT  -1
  #define NEOPIXEL_POWER_PIN    -1
  #define NEOPIXEL_COUNT_DEFAULT 0
  #define BATTERY_ADC_PIN       -1
  #define BATTERY_MONITOR_AVAILABLE 0
  #define BATTERY_BACKEND_ADC        0
  #define BATTERY_BACKEND_FUEL_GAUGE 0

#endif

// P4X-EYE V2.4 U9 (MSM261D): left-slot PDM microphone. These are board
// connections, not generic P4 defaults. GPIO12 also powers camera/LCD/IMU;
// the audio HAL asserts it on start and leaves it on during teardown.
#if defined(HW_BOARD_P4X_EYE) && HW_BOARD_P4X_EYE
  #define MIC_CLK_PIN 22
  #define MIC_DATA_PIN 21
  #define MIC_POWER_PIN 12
  // MSM261DHP006 clock bands (same decimation policy as the XIAO mic).
  #define MIC_PDM_LOW_POWER_MAX_HZ 900000
  #define MIC_PDM_STANDARD_MIN_HZ 1100000
#endif

// Physical microphone interface; boards opt into codec capture explicitly.
#ifndef MIC_BACKEND_ES7210
#define MIC_BACKEND_ES7210 0
#endif

// Optional storage capability: the card never gates the internal filesystem.
#ifndef ENABLE_SD_CARD
  #if ENABLE_SDMMC_CARD || defined(SD_CS_PIN)
    #define ENABLE_SD_CARD 1
  #else
    #define ENABLE_SD_CARD 0
  #endif
#endif
// The collector stores what it pulls on the SD card.
#if ENABLE_ESPNOW_COLLECT && !ENABLE_SD_CARD
  #if defined(HW1_FEATURE_CONFIG_HEADER)
    #error "ENABLE_ESPNOW_COLLECT needs an SD card (ENABLE_SDMMC_CARD or the board's SD) in the saved configuration"
  #endif
  #undef ENABLE_ESPNOW_COLLECT
  #define ENABLE_ESPNOW_COLLECT 0
#endif
#if ENABLE_SD_CARD && ENABLE_SDMMC_CARD && (!(HW_BOARD_P4X_EYE || HW_BOARD_WAVESHARE_P4_TOUCH) || !defined(CONFIG_IDF_TARGET_ESP32P4))
  #error "SDMMC card requires a supported ESP32-P4 board profile"
#endif
// One acoustic model per local-STT build (ENABLE_STT_MODEL_CITRINET, the default,
// or ENABLE_STT_MODEL_QUARTZNET); both run from the microSD card on an ESP32-P4.
#if ENABLE_LOCAL_STT && defined(CONFIG_IDF_TARGET_ESP32P4)
  #if ENABLE_STT_MODEL_CITRINET && ENABLE_STT_MODEL_QUARTZNET
    #error "Local STT builds one acoustic model: set ENABLE_STT_MODEL_CITRINET 1 (default) or ENABLE_STT_MODEL_QUARTZNET 1, not both."
  #elif !ENABLE_STT_MODEL_CITRINET && !ENABLE_STT_MODEL_QUARTZNET
    #error "Local STT needs an acoustic model: set ENABLE_STT_MODEL_CITRINET 1 (default) or ENABLE_STT_MODEL_QUARTZNET 1."
  #endif
  #if !ENABLE_SD_CARD
    #error "Local STT on ESP32-P4 runs its model from the microSD card: set ENABLE_SDMMC_CARD 1, or ENABLE_LOCAL_STT 0."
  #endif
#endif
#if ENABLE_STT_MODEL_15X5_GEN2 && !ENABLE_STT_MODEL_QUARTZNET
  #error "ENABLE_STT_MODEL_15X5_GEN2 selects QuartzNet's 15x5 model: set ENABLE_STT_MODEL_QUARTZNET 1 and ENABLE_STT_MODEL_CITRINET 0, or remove it (Citrinet is the default model)."
#endif
#if ENABLE_STT_MODEL_15X5_GEN2 && (!ENABLE_LOCAL_STT || !defined(CONFIG_IDF_TARGET_ESP32P4) || !ENABLE_SD_CARD)
  #error "ENABLE_STT_MODEL_15X5_GEN2 requires ENABLE_LOCAL_STT, ESP32-P4 and ENABLE_SD_CARD."
#endif
// A QuartzNet build on an ESP32-P4 runs the published 15x5 gen2 model from the
// microSD card; the 5x5 LittleFS model has no published file.
#if ENABLE_LOCAL_STT && defined(CONFIG_IDF_TARGET_ESP32P4) && ENABLE_STT_MODEL_QUARTZNET && !ENABLE_STT_MODEL_15X5_GEN2
  #error "A QuartzNet local-STT build on ESP32-P4 runs the 15x5 gen2 model from the microSD card: set ENABLE_STT_MODEL_15X5_GEN2 1."
#endif

// =============================================================================
// BATTERY MONITOR — derived enable + backend sanity
// =============================================================================
// EYE V2.4 BAT_ADC: GPIO49, R15=1M and R16=332k. This is board wiring,
// not a generic ESP32-P4 capability; another P4 board must declare its own.
#if defined(HW_BOARD_P4X_EYE) && HW_BOARD_P4X_EYE
  #undef BATTERY_ADC_PIN
  #undef BATTERY_MONITOR_AVAILABLE
  #undef BATTERY_BACKEND_ADC
  #undef BATTERY_BACKEND_FUEL_GAUGE
  #define BATTERY_ADC_PIN 49
  #define BATTERY_MONITOR_AVAILABLE 1
  #define BATTERY_BACKEND_ADC 1
  #define BATTERY_BACKEND_FUEL_GAUGE 0
  #ifndef BATTERY_ADC_DIVIDER
    #define BATTERY_ADC_DIVIDER (1332.0f / 332.0f)
  #endif
  #ifndef BATTERY_ADC_ATTEN
    #define BATTERY_ADC_ATTEN ADC_ATTEN_DB_6
  #endif
#endif
// Existing Feather dividers retain their 2:1 wiring and attenuation. ADC
// unit/channel are resolved by the IDF driver from the board's configured pin.
#ifndef BATTERY_ADC_DIVIDER
  #define BATTERY_ADC_DIVIDER 2.0f
#endif
#ifndef BATTERY_ADC_ATTEN
  #define BATTERY_ADC_ATTEN ADC_ATTEN_DB_12
#endif
// Classic ESP32 without eFuse calibration may use the historical nominal
// 1100mV reference. Set to 0 to require eFuse data; JSON identifies this fallback.
#ifndef BATTERY_ADC_DEFAULT_VREF_MV
  #define BATTERY_ADC_DEFAULT_VREF_MV 1100
#endif

// ENABLE_BATTERY_MONITOR defaults to the active board's BATTERY_MONITOR_AVAILABLE
// flag so adding a new supported board "just works" without touching the user
// config above. A user-set `#define ENABLE_BATTERY_MONITOR <0|1>` at the top of
// this file takes precedence (force-disable on a slim build, or force-enable
// during board bring-up).
#ifndef ENABLE_BATTERY_MONITOR
  #define ENABLE_BATTERY_MONITOR BATTERY_MONITOR_AVAILABLE
#endif

// The battery web page is a consequent of battery-monitor hardware: force it
// off on USB-only / no-battery boards even if the web feature level enabled it.
// (Defined here, after ENABLE_BATTERY_MONITOR, since that's its prerequisite.)
#if !ENABLE_BATTERY_MONITOR
  #ifdef ENABLE_WEB_BATTERY
    #undef ENABLE_WEB_BATTERY
  #endif
  #define ENABLE_WEB_BATTERY 0
#endif

// =============================================================================
// NEOPIXEL — derived enable (same pattern as ENABLE_BATTERY_MONITOR)
// =============================================================================
// Defaults to "the active board has the hardware" (pin + count from the board
// block above). A user-set `#define ENABLE_NEOPIXEL 0` at the top of this file
// force-disables on a board that HAS the LED (slim build; the STEMMA-QT power
// rail on boards where the NeoPixel power pin doubles as peripheral power is
// driven independently by boardPowerRailInit(), so I2C survives the override).
// Force-ENABLING on a board without a pin is refused below — there is no
// legitimate pixel-on-pin -1 configuration.
#ifndef NEOPIXEL_PIN_DEFAULT
  #define NEOPIXEL_PIN_DEFAULT -1     // future board block that forgets the pin ⇒ feature off, not silently on
#endif
#ifndef NEOPIXEL_COUNT_DEFAULT
  #define NEOPIXEL_COUNT_DEFAULT 0
#endif
#ifndef ENABLE_NEOPIXEL
  #define ENABLE_NEOPIXEL (NEOPIXEL_PIN_DEFAULT >= 0 && NEOPIXEL_COUNT_DEFAULT > 0)
#endif
#if ENABLE_NEOPIXEL && (NEOPIXEL_PIN_DEFAULT < 0)
  #error "ENABLE_NEOPIXEL=1 requires a board with NEOPIXEL_PIN_DEFAULT >= 0."
#endif

// Some RGB light the LED commands can drive: the board's own NeoPixel, or the
// pixels of an attached encoder board (ENABLE_ENCODER). The commands take the
// light as an optional target (System_LedTarget.h); an omitted target is the
// onboard pixel, or the encoder on a board that has none.
#define ENABLE_LED_LIGHTS (ENABLE_NEOPIXEL || ENABLE_ENCODER)

// Sanity: at most one backend selected. If the board didn't define either
// flag (out-of-tree board file), fall back to 0/0 so System_Battery seeds the
// unavailable backend instead of failing to compile.
#ifndef BATTERY_BACKEND_ADC
  #define BATTERY_BACKEND_ADC 0
#endif
#ifndef BATTERY_BACKEND_FUEL_GAUGE
  #define BATTERY_BACKEND_FUEL_GAUGE 0
#endif

// VBUS sense fallback. Boards without a routed VBUS divider leave this at -1
// and System_Battery reports external power as unknown. Boards with
// the pin wired (FeatherS3[D] → GPIO 34) override above and get instant,
// deterministic USB-present detection.
#ifndef BATTERY_VBUS_SENSE_PIN
  #define BATTERY_VBUS_SENSE_PIN -1
#endif
#if BATTERY_BACKEND_ADC && BATTERY_BACKEND_FUEL_GAUGE
  #error "Pick one battery backend per board — BATTERY_BACKEND_ADC and BATTERY_BACKEND_FUEL_GAUGE are mutually exclusive."
#endif
#if ENABLE_BATTERY_MONITOR && BATTERY_BACKEND_FUEL_GAUGE && !ENABLE_I2C_SYSTEM
  #error "An enabled BATTERY_BACKEND_FUEL_GAUGE requires the I2C subsystem (I2C_FEATURE_LEVEL > 0). Raise the level, disable the battery monitor, or pick a different backend."
#endif
// If the user force-enabled the monitor on a board with no backend hardware
// claimed, runtime reports measurement unavailable — no compile error.

#ifndef CAMERA_SCCB_SHARED
#define CAMERA_SCCB_SHARED 0
#endif
// A board whose camera module faces sideways states the counter-clockwise
// quarter turn (0, 90, 180 or 270 degrees) that makes delivered frames
// upright. The CSI backend turns each frame in its software resize beneath
// the user's mirror/flip controls, swapping the delivered width and height
// for a quarter turn. The DVP backend delivers sensor JPEGs and cannot turn
// them, so a DVP board leaves this at 0.
#ifndef CAMERA_MOUNT_ROTATION
#define CAMERA_MOUNT_ROTATION 0
#endif
#if CAMERA_MOUNT_ROTATION != 0 && CAMERA_MOUNT_ROTATION != 90 && \
    CAMERA_MOUNT_ROTATION != 180 && CAMERA_MOUNT_ROTATION != 270
  #error "CAMERA_MOUNT_ROTATION must be 0, 90, 180 or 270 degrees counter-clockwise"
#endif
#if ENABLE_CAMERA_SENSOR && CAMERA_MOUNT_ROTATION && !defined(CONFIG_IDF_TARGET_ESP32P4)
  #error "CAMERA_MOUNT_ROTATION is applied by the CSI backend; the DVP backend delivers sensor JPEG frames as the sensor sees them"
#endif
#if ENABLE_CAMERA_SENSOR && CAMERA_SCCB_SHARED && !ENABLE_I2C_SYSTEM
  #error "Shared camera SCCB requires the I2C subsystem; enable I2C_FEATURE_LEVEL or disable ENABLE_CAMERA_SENSOR"
#endif
// Dedicated camera buses remain reserved across start/stop. Shared SCCB uses
// the manager's transaction locks and an active lifetime lease instead. EYE
// owns I2C0; Waveshare shares Wire1/I2C1. DVP follows its SDK port selection.
#if !ENABLE_CAMERA_SENSOR
  #define CAMERA_SCCB_I2C_PORT -1
#elif CAMERA_SCCB_SHARED
  #define CAMERA_SCCB_I2C_PORT 1
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
  #define CAMERA_SCCB_I2C_PORT 0
#elif defined(CONFIG_SCCB_HARDWARE_I2C_PORT1) && CONFIG_SCCB_HARDWARE_I2C_PORT1
  #define CAMERA_SCCB_I2C_PORT 1
#else
  #define CAMERA_SCCB_I2C_PORT 0
#endif

// The shared primary sensor bus is Wire1/I2C1. The camera reservation is
// enforced at runtime too, but an image selecting both owners cannot provide
// its requested external peripherals. Select SCCB I2C0 in the SDK or omit the
// camera; changing GPIO numbers alone cannot resolve a controller collision.
#if ENABLE_I2C_SYSTEM && CAMERA_SCCB_I2C_PORT == 1 && !CAMERA_SCCB_SHARED
  #error "External I2C uses controller 1, reserved by camera SCCB; select SCCB I2C0 in sdkconfig or disable ENABLE_CAMERA_SENSOR"
#endif

// A native encoder driver exists, but each board/assembly must supply wiring.
// I2C input controllers do not require these pins and remain independent.
#if ENABLE_GPIO_ENCODER && (!defined(GPIO_ENCODER_PIN_A) || \
    !defined(GPIO_ENCODER_PIN_B) || !defined(GPIO_ENCODER_PIN_BUTTON))
  #error "GPIO encoder requires GPIO_ENCODER_PIN_A, GPIO_ENCODER_PIN_B and GPIO_ENCODER_PIN_BUTTON in a board/assembly profile"
#endif

// =============================================================================
// I2C2 (second I2C bus) — board-agnostic fallback
// =============================================================================
// Boards that have a second I2C bus (e.g., FeatherS3[D]'s vertical STEMMA QT)
// define I2C2_SDA_PIN_DEFAULT / I2C2_SCL_PIN_DEFAULT in their block above.
// For everyone else, default to -1 so the dual-bus system treats it as
// "unavailable" and skips bus 1 initialization.
#ifndef I2C2_SDA_PIN_DEFAULT
  #define I2C2_SDA_PIN_DEFAULT  -1
#endif
#ifndef I2C2_SCL_PIN_DEFAULT
  #define I2C2_SCL_PIN_DEFAULT  -1
#endif

// Default state for i2c2Enabled. Derived from pin availability so the
// secondary bus auto-enables on boards that physically have it (FeatherS3[D]
// and equivalents) while staying off on boards without a second I2C port —
// no risk of a stray init on -1 pins, no misleading "enabled" toggle in the
// settings UI on incompatible boards. A board block above CAN override by
// `#define`ing I2C2_BUS_ENABLED_DEFAULT to 0 to opt out (e.g., for a power-
// sensitive build that doesn't want LDO2 driven at boot).
#ifndef I2C2_BUS_ENABLED_DEFAULT
  #if (I2C2_SDA_PIN_DEFAULT >= 0) && (I2C2_SCL_PIN_DEFAULT >= 0)
    #define I2C2_BUS_ENABLED_DEFAULT 1
  #else
    #define I2C2_BUS_ENABLED_DEFAULT 0
  #endif
#endif

// Fallback for I2C2_POWER_PIN — boards without a software-switchable I2C2
// rail leave this at -1. When valid (>= 0), bus-1 init drives the pin HIGH
// independently of NeoPixel state, and future sleep code can drop it to cut
// power to anything connected to the vertical STEMMA QT.
#ifndef I2C2_POWER_PIN
  #define I2C2_POWER_PIN -1
#endif

// GPIO that selects the external antenna on a board with a software RF
// switch (high = external), or -1 when the board has none.
#ifndef WIFI_ANTENNA_SWITCH_PIN
  #define WIFI_ANTENNA_SWITCH_PIN -1
#endif

// Default bus for the OLED. On boards where I2C2 has its own software-
// controllable power rail (I2C2_POWER_PIN >= 0), the OLED is the prime
// candidate for that bus — putting it there means the display can be
// truly powered off (not just SSD1306-DISPLAYOFF, which leaves the chip
// drawing tens of µA and the panel ready to glow on the next command).
// Everywhere else, default to bus 0 so existing single-bus boards behave
// unchanged. A board block CAN override by `#define`ing OLED_BUS_DEFAULT.
#ifndef OLED_BUS_DEFAULT
  #if (I2C2_POWER_PIN >= 0) && (I2C2_SDA_PIN_DEFAULT >= 0) && (I2C2_SCL_PIN_DEFAULT >= 0)
    #define OLED_BUS_DEFAULT 1
  #else
    #define OLED_BUS_DEFAULT 0
  #endif
#endif

// Dictation = speech as a text INPUT METHOD (the OLED keyboard's mic page).
// Needs a mic to capture with and a display to type into. Defined down here,
// after the board blocks, because ENABLE_OLED_DISPLAY is not resolved until
// then.
//
// ENABLE_LOCAL_STT selects local buffered transcription without a UART host.
// Otherwise the authenticated CM5 adapter remains the runtime requirement.
// Provider choice is latched per exchange; local failures never silently send
// audio to a remote host. The capture source stays shared (PDM or G2).
// Dictation supplies keyboards and the standalone display/web transcription
// interfaces. The existing provider boundary is independent of those surfaces.
#define ENABLE_DICTATION        (ENABLE_MICROPHONE && \
                                 (ENABLE_OLED_DISPLAY || ENABLE_G2_GLASSES || ENABLE_WEB_SENSORS))

// QuickNote = a private spoken note (hold on a HW1 lens page, the Notes page or
// the `note` CLI) recorded through dictation and saved under the speaker's
// /stt/u<id>/notes/ (QuickNote_Policy.h, QuickNote_Store.cpp). Defaults on
// wherever dictation and the G2 glasses are both built; a board or deployment
// may define 0 to save flash (the hold input itself stays).
#ifndef ENABLE_QUICKNOTE
  #define ENABLE_QUICKNOTE (ENABLE_DICTATION && ENABLE_G2_GLASSES && ENABLE_BLUETOOTH)
#endif
#if ENABLE_QUICKNOTE && !(ENABLE_DICTATION && ENABLE_G2_GLASSES && ENABLE_BLUETOOTH)
  #error "ENABLE_QUICKNOTE records through dictation and the G2 glasses. Enable both (and Bluetooth) or set ENABLE_QUICKNOTE 0."
#endif

// Default of the g2holdaction setting: what a ring/temple hold on a HW1 lens
// page does when the page has no hold handler of its own (0 = Off,
// 1 = QuickNote: the hold records a note on the Notes page, G2_Page_Notes.cpp).
// On a build without QuickNote, 1 refuses every press ("quicknote-not-built")
// exactly like Off. A deployment may override the default directly.
#ifndef HW1_G2_HOLD_ACTION_DEFAULT
  #define HW1_G2_HOLD_ACTION_DEFAULT (ENABLE_QUICKNOTE ? 1 : 0)
#endif

// Default of the notemaxsec setting (10-120 s): the longest QuickNote. The CM5
// recorder caps every capture at 30 s (MIC_STT_MAX_CAPTURE_MS), so a Pi build
// defaults there and clamps any longer setting to it at runtime.
#ifndef HW1_NOTE_MAX_SEC_DEFAULT
  #define HW1_NOTE_MAX_SEC_DEFAULT (ENABLE_LOCAL_STT ? 60 : 30)
#endif

// Word n-gram language-model beam search for the local STT backend
// (stt/stt_lm.h; format: the speech-to-text repository's tools/stt_train/lm/FORMAT.md). Defaults to the
// backend's own switch, after the deployment profile has set it; a profile may
// define 0 to keep greedy CTC only. At runtime /STT Models/meeting.lm is read
// into PSRAM once per session; a missing or invalid file or a memory shortfall
// logs once and decodes greedily. The hotword list is the user vocabulary
// (System_STTVocabulary.h, "STT Models/user_vocab.tsv"), re-read between
// phrases when it is edited.
#ifndef ENABLE_STT_LM
  #define ENABLE_STT_LM ENABLE_LOCAL_STT
#endif
#if ENABLE_STT_LM && !ENABLE_LOCAL_STT
  #error "ENABLE_STT_LM decodes the local STT backend's output. Set ENABLE_LOCAL_STT 1 or ENABLE_STT_LM 0."
#endif

// Session speaker labels for the local STT backend (stt/speaker_model.h): a
// speaker-embedding model from "/sd/models/stt/speaker.spk" labels each phrase
// in a background task; saved transcript lines get "[Person N]". Off unless a
// profile enables it; the build then compiles neither the speaker code nor its
// ESP-DL kernels (CMake reads the same switch).
#ifndef ENABLE_STT_SPEAKER_LABELS
  #define ENABLE_STT_SPEAKER_LABELS 0
#endif
// Labels only apply to local STT: a profile that enables them (P4X-EYE) has
// them off whenever its local STT is off. CMake compiles the speaker code only
// inside its local-STT block, so source selection agrees.
#if ENABLE_STT_SPEAKER_LABELS && !ENABLE_LOCAL_STT
  #undef ENABLE_STT_SPEAKER_LABELS
  #define ENABLE_STT_SPEAKER_LABELS 0
#endif

// =============================================================================
// LLM FEATURE / SOURCE CONSISTENCY  (see §5 ENABLE_LLM_BACKEND)
// =============================================================================
// The three LLM flags are declared as plain literals so CMake can grep them, so
// their dependency cannot be expressed by nesting them in #if. It is enforced
// here instead. Placed after the board blocks because the CM5 source needs
// UART_LINK_PORT, which is not resolved until then.
#if ENABLE_LLM_BACKEND && !ENABLE_LLM_SOURCE_ONBOARD && !ENABLE_LLM_SOURCE_CM5 && !ENABLE_LLM_SOURCE_HTTP
  #error "ENABLE_LLM_BACKEND needs at least one answer source (ONBOARD, CM5, or HTTP)."
#endif
#if !ENABLE_LLM_BACKEND && (ENABLE_LLM_SOURCE_ONBOARD || ENABLE_LLM_SOURCE_CM5 || ENABLE_LLM_SOURCE_HTTP)
  #error "An LLM source is enabled but ENABLE_LLM_BACKEND is 0. A source has nothing to plug into on its own — set ENABLE_LLM_BACKEND 1, or turn the source off."
#endif
#if ENABLE_LLM_SOURCE_HTTP && !ENABLE_WIFI
  #error "ENABLE_LLM_SOURCE_HTTP requires Wi-Fi."
#endif
#if ENABLE_LLM_SOURCE_CM5 && !defined(UART_LINK_PORT)
  #error "ENABLE_LLM_SOURCE_CM5 requires the authenticated UART host link, and this board defines no UART_LINK_PORT."
#endif

// A board with no UART_LINK_* pins cannot host the link. Force the flag off so
// a bare `#if ENABLE_UART_HOST_LINK` is correct everywhere — same shape as the
// ENABLE_G2_GLASSES rule earlier in this file.
#if ENABLE_UART_HOST_LINK && !defined(UART_LINK_PORT)
  #undef ENABLE_UART_HOST_LINK
  #define ENABLE_UART_HOST_LINK 0
#endif

// cm5 power, cm5 fan and the CM5 LLM source all ride the link. Fail loudly
// rather than shipping three gutted features.
#if (ENABLE_LLM_SOURCE_CM5 || ENABLE_RASPBERRY_PI_HOST_POWER || ENABLE_RASPBERRY_PI_HOST_FAN) && !ENABLE_UART_HOST_LINK
  #error "cm5 power/fan and ENABLE_LLM_SOURCE_CM5 all require the authenticated UART host link. Set ENABLE_UART_HOST_LINK 1 (on a board that defines UART_LINK_PORT), or turn those features off."
#endif

// THE GATE. Undefining the port macro activates every guard that already
// exists: the inert stubs in System_UartLink.h, the cmd_voicefetch fallback in
// System_UartLink.cpp, and all seven guarded regions in System_Settings.cpp.
// ~72% of System_UartLink.cpp falls out; the session/auth prologue at its top
// is unconditional BY DESIGN (see that file's header comment) so revocation
// sweeps and tgRequireAuth keep linking on every board.
#if !ENABLE_UART_HOST_LINK && defined(UART_LINK_PORT)
  #undef UART_LINK_PORT
#endif

// =============================================================================
// BOARD VALIDATION (compile-time check)
// =============================================================================
// Uncomment to enforce strict board checking (build will fail on unsupported boards)
// #define REQUIRE_SUPPORTED_BOARD 1

#if defined(REQUIRE_SUPPORTED_BOARD) && !BOARD_SUPPORTED
  #error "Unsupported board detected! Please add your board configuration to System_BuildConfig.h or disable REQUIRE_SUPPORTED_BOARD."
#endif

#endif // SYSTEM_BUILDCONFIG_H
