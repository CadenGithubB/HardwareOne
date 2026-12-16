# Hardware One v1.1.0 - User Guide

This is the full reference for Hardware One. It covers every subsystem, all CLI commands, configuration options, and how the major features work. For initial setup, see the [Quick Start Guide](QUICKSTART.md).

## Table of Contents

- [Build Configuration](#build-configuration)
- [Board Reference](#board-reference)
- [Web UI](#web-ui)
- [OLED Interface](#oled-interface)
- [G2 Lens Interface](#g2-lens-interface)
- [Users, Roles & Access](#users-roles--access)
- [Notifications](#notifications)
- [Backup & Restore](#backup--restore)
- [ESP-NOW Mesh](#esp-now-mesh)
- [Automations](#automations)
- [MQTT](#mqtt)
- [Raspberry Pi Co-Processor (CM5)](#raspberry-pi-co-processor-cm5)
- [LLM](#llm)
- [Debug Flags](#debug-flags)
- [Command Reference](#command-reference) - common commands; full generated list in [COMMAND_REFERENCE.md](COMMAND_REFERENCE.md)
- [Per-Module Notes](#per-module-notes)
- [License](#license)

---

## Build Configuration

Feature flags are declared, with their defaults, in `components/hardwareone/System_BuildConfig.h`. That header is *your* configuration surface for an ordinary board build - edit it before building to enable or disable any subsystem. Three other layers can override it: a board's own `boards/<board>.features.h` (the XIAO and the P4 boards have one), a deployment's `deployments/<name>/.../features.h`, and a saved configuration in `configurations/*.json` built with `tools/build_config.py build <name>`, which changes flags without editing the header (see [configurations/README.md](../configurations/README.md) and the ownership table in [CONTRIBUTING.md](../CONTRIBUTING.md)).

> **The values committed in that header are incidental, not a contract.** They are
> whatever the last working tree happened to be built with, and they change from
> commit to commit. This guide therefore does not state what any flag "is" - open
> the header to read your own tree's values. The table below describes what each
> flag *does*; you choose the value.

| Flag | What it controls |
| ---- | ---------------- |
| `I2C_FEATURE_LEVEL` | How much of the I2C stack is compiled: `0`=disabled, `1`=OLED only, `2`=OLED+gamepad, `3`=all sensors, `4`=custom selection via the `CUSTOM_ENABLE_*` flags below |
| `NETWORK_FEATURE_LEVEL` | How much of the network stack is compiled: `0`=disabled, `1`=WiFi only, `2`=WiFi+HTTP, `3`=WiFi+HTTP+ESP-NOW, `4`=custom |
| `WEB_FEATURE_LEVEL` | How much of the web UI is compiled: `0`=disabled, `1`=core UI, `2`=standard modules, `3`=all modules, `4`=custom |
| `DISPLAY_TYPE` | Which panel driver is compiled: `0`=none, `1`=SSD1306 OLED, `2`=generic ST7789 TFT, `3`=generic ILI9341 TFT, `4`=ST7789 240×240 LCD of the ESP32-P4X-EYE, `5`=HX8394 720×1280 DSI panel of the Waveshare ESP32-P4 Touch LCD 5. `4` and `5` are set by those boards' feature files. SSD1306 is the tested path for the other boards; `2` and `3` are example branches without board wiring, and a saved configuration that selects them is refused at compile time |
| `INPUT_DEVICE_TYPE` | Which physical input controller is compiled, mutually exclusive: `0`=none, `1`=Seesaw gamepad, `2`=ANO rotary encoder, `3`=GPIO wheel and buttons (ESP32-P4X-EYE), `4`=GT911 touch panel (Waveshare ESP32-P4 Touch LCD 5), `5`=the motion sensor (taps are buttons, tilt is the joystick; needs the IMU, either chip). `3` and `4` are set by those boards' feature files |
| `ENABLE_HTTPS` | Compiles HTTPS (TLS) support into the web server; certs in `/system/certs/`. In the shared defaults; a board or configuration short of flash sets it to `0`. Compiled in is not turned on: the web UI stays plain HTTP until `httpsenabled 1` (see [HTTPS](#https)) |
| `ENABLE_MAPS` | Set to `1` to build offline maps and waypoints |
| `ENABLE_GAMES` | Set to `1` with `ENABLE_WEB_GAME_DARKROOM=1` to build A Dark Room and its browser launcher |
| `ENABLE_ESP_SR` | Set to `1` to build ESP-SR voice: WakeNet wake word + MultiNet command grammar |
| `ENABLE_BLUETOOTH` | Set to `1` to build the BLE server with GATT services. It gates *our* code only - to actually reclaim the Bluedroid stack's flash/RAM you also need `CONFIG_BT_ENABLED=n` in sdkconfig, and on a board whose sdkconfig drops the stack the header's derived rules force this flag back to `0` |
| `ENABLE_G2_GLASSES` | Set to `1` to build the Even Realities G2 BLE client (requires `ENABLE_BLUETOOTH=1`) |
| `ENABLE_R1_HEALTH` | Set to `1` to build the R1 Health vitals UI (G2 Apps->Health, OLED, Web `/r1-health`) + health logging. Requires Bluetooth + G2; forced off if either is off. Ring connect stays under `ENABLE_G2_GLASSES`. |
| `ENABLE_MQTT` | Set to `1` to build the Home Assistant MQTT integration |
| `ENABLE_AUTOMATION` | Set to `1` to build scheduled tasks and conditional commands |
| `ENABLE_CAMERA_SENSOR` | Set to `1` to build the shared camera system and the board's DVP or CSI backend |
| `ENABLE_MICROPHONE_SENSOR` | Set to `1` to build the board's microphone: PDM over I2S on the XIAO ESP32-S3 Sense and the ESP32-P4X-EYE, the ES7210 codec on the Waveshare ESP32-P4 Touch LCD 5 |
| `ENABLE_BATTERY_MONITOR` | Enable the board's ADC or fuel-gauge battery backend |
| `ENABLE_EDGE_IMPULSE` | Set to `1` to build Edge Impulse ML inference |
| `ENABLE_BONDED_MODE` | Set to `1` to build Bonded Microcontrollers - two devices share command registries and the controller shows a Remote tab with the paired device's features |
| `ENABLE_LLM_BACKEND` | Master switch for the LLM feature (web LLM page, OLED LLM mode, `llm*` commands, lens viewer). Set to `1` *and* turn on at least one source below; a build error tells you if you forget. |
| `ENABLE_LLM_SOURCE_ONBOARD` | Set to `1` to build the tiny transformer that runs on this chip (needs PSRAM). Requires a model file on LittleFS or SD card. |
| `ENABLE_LLM_SOURCE_CM5` | Set to `1` to answer from the Raspberry Pi co-processor over the UART link. Requires a board with a `UART_LINK_PORT` (all supported boards). |
| `ENABLE_LLM_SOURCE_HTTP` | Set to `1` to answer from an OpenClaw server at a configured HTTP(S) endpoint. Requires WiFi; no local model. |
| `ENABLE_LOCAL_STT` | On-device speech-to-text on the ESP32-P4 boards (the engine is compiled only for that target). Needs a model file on the microSD card at run time: Citrinet-384 by default (`ENABLE_STT_MODEL_CITRINET`), or the published QuartzNet 15×5 with `ENABLE_STT_MODEL_QUARTZNET=1` and `ENABLE_STT_MODEL_CITRINET=0` (one model per build). Where the file comes from and how to install it: [Local speech-to-text model](README_DETAILS.md#local-speech-to-text-model-esp32-p4) |
| `ENABLE_RASPBERRY_PI_HOST_POWER` | Set to `1` to build `cm5 power` - profile, reboot, halt, suspend, timed sleep of the Pi with confirmed request/ACK |
| `ENABLE_RASPBERRY_PI_HOST_FAN` | Set to `1` to build `cm5 fan` - quiet/auto/max with temperature, PWM, RPM and health readback |

When `I2C_FEATURE_LEVEL = 4`, individual sensors are controlled by `CUSTOM_ENABLE_*` flags:

| Flag | Sensor |
| ---- | ------ |
| `CUSTOM_ENABLE_OLED` | SSD1306 OLED display |
| `CUSTOM_ENABLE_GAMEPAD` | Seesaw gamepad |
| `CUSTOM_ENABLE_IMU` | IMU (motion sensor); `IMU_DEVICE_TYPE` picks the chip: 1 = BNO055 (default), 2 = Adafruit 4517 (LSM6DSOX + LIS3MDL; tilt, flip and tap, yaw relative to the start until the magnetometer calibration lands). Either can be the input device (`INPUT_DEVICE_TYPE 5`: taps and tilt) |
| `CUSTOM_ENABLE_TOF` | VL53L4CX Time-of-Flight |
| `CUSTOM_ENABLE_THERMAL` | MLX90640 thermal camera |
| `CUSTOM_ENABLE_APDS` | APDS9960 gesture/proximity/light |
| `CUSTOM_ENABLE_GPS` | PA1010D GPS |
| `CUSTOM_ENABLE_RTC` | DS3231 RTC |
| `CUSTOM_ENABLE_PRESENCE` | STHS34PF80 IR presence sensor |
| `CUSTOM_ENABLE_FM_RADIO` | RDA5807 FM radio |
| `CUSTOM_ENABLE_SERVO` | PCA9685 servo controller |
| `CUSTOM_ENABLE_ENCODER` | Adafruit seesaw encoder board (5752 Quad Rotary Encoder or 4991 Rotary Encoder with NeoPixel), used for its RGB pixels (off by default on every board) |

> If a module is enabled in the config but not physically connected, its commands will fail gracefully - the rest of the system is unaffected.

---

## Board Reference

See [BOARD_SWITCHING.md](BOARD_SWITCHING.md) for full menuconfig tables.

### Per chip family

Set by `config/sdkconfig.defaults.<target>`; `tools/build_board.sh` picks the
target from the board file's `# HW_TARGET:` line:

| | ESP32 (QT Py, Feather V2) | ESP32-S3 (XIAO, FeatherS3) | ESP32-P4 (P4X-EYE, Waveshare) |
| - | ------------------------- | -------------------------- | ----------------------------- |
| PSRAM | 40 MHz | 80 MHz | hex mode |
| Flash mode | `DIO` | `QIO` | `DIO` |
| Radio / Bluetooth | Classic BT + BLE 4.2 | BLE 5.0 only | none on chip: Wi-Fi, BLE and ESP-NOW through the onboard ESP32-C6 (ESP-Hosted) |
| Camera/Mic | No | XIAO Sense | Yes (board-dependent, see below) |
| USB console | UART bridge (`usbserial`) | Native USB (`usbmodem`) | P4X-EYE native USB; Waveshare UART bridge |
| Target | `esp32` | `esp32s3` | `esp32p4` (needs `tools/p4/prepare_sdk.sh` once) |

### Per board

Set by `boards/<name>.defaults`, layered on top of the family file. PSRAM
**mode**, the Arduino pin variant, flash size, and the partition table are all
board properties, not chip-family properties:

| Board | Board file | Arduino variant | PSRAM mode | Flash |
| ----- | ---------- | --------------- | :--------: | :---: |
| Unexpected Maker FeatherS3 | `feathers3` | `um_feathers3` | **Quad** | 16 MB |
| Seeed XIAO ESP32-S3 | `xiao_s3` | `XIAO_ESP32S3` | **Octal** | 8 MB |
| Adafruit QT Py ESP32 | `qtpy_esp32` | `adafruit_qtpy_esp32` | **Quad** | 8 MB |
| Adafruit Feather ESP32 V2 | `feather_esp32_v2` | `adafruit_feather_esp32_v2` | **Quad** | 8 MB |
| FeatherS3, flash-encrypted (experimental; first boot burns eFuses) | `feathers3_fe` | `um_feathers3` | **Quad** | 16 MB |
| Espressif ESP32-P4X-EYE | `p4x_eye` | `esp32p4` | **Hex** (family file) | 16 MB |
| Waveshare ESP32-P4 Touch LCD 5 (experimental) | `waveshare_p4_touch_lcd_5` | `esp32p4` | **Hex** (family file) | 32 MB |

> **Do not infer PSRAM mode from the chip family.** The ESP32-S3 boards above
> disagree - the XIAO is octal, the FeatherS3 is quad. A wrong mode is a *silent*
> failure: the device boots and reports 0 KB PSRAM, and the first thing you notice
> is the LLM, large web responses, or ESP-NOW buffers OOMing at runtime.

Build every board with `tools/build_board.sh <board>`: each board gets its own
`build-<board>/` directory and sdkconfig, so switching boards or chip families
needs no `fullclean` or `set-target`. A bare `idf.py` in the repository root is
not a supported build path (see the [Quick Start](QUICKSTART.md#3-set-your-target-board-and-flash)).

---

## Web UI

Navigate to the device's IP address in a browser. The web server must be running - start it for this session with `openhttp`, or set `httpautostart 1` to bring it up on every boot.

Which pages exist depends on the per-page compile gates (`CUSTOM_ENABLE_WEB_*` when `WEB_FEATURE_LEVEL = 4`); a page whose gate is off is not in the binary and cannot be enabled at runtime.

| Page | Route | Gate | What it does |
| ---- | ----- | ---- | ------------ |
| **Dashboard** | `/dashboard` | core | Landing page - device status, quick links |
| **Sensors** | `/sensors` | `WEB_SENSORS` | Live sensor data, start/stop individual sensors, camera stream |
| **ESP-NOW** | `/espnow` | `WEB_ESPNOW` | Peer list, pairing, metadata sync, file transfer, mesh status |
| **Bond** | `/bond` | `WEB_BOND` | Remote tab for the bonded peer's features (requires `ENABLE_BONDED_MODE`) |
| **Automations** | `/automations` | `ENABLE_AUTOMATION` | Create, edit, enable, and run automations |
| **Files** | `/files` | core | File manager - browse, view, upload, create, delete on LittleFS and SD |
| **Logging** | `/logging` | core | Browse the capture tree (`/logging_captures`), sensor logs, GPS tracks |
| **Maps** | `/maps` | `WEB_MAPS` | Offline map viewer, waypoints, GPS track logging (requires `ENABLE_MAPS`) |
| **Bluetooth** | `/bluetooth` | `WEB_BLUETOOTH` | BLE status and controls, G2 and R1 ring connect (requires `ENABLE_BLUETOOTH`) |
| **R1 Health** | `/r1-health` | `WEB_R1_HEALTH` | Ring vitals, graphs, health logging (requires `ENABLE_R1_HEALTH`) |
| **Battery** | `/battery` | `WEB_BATTERY` | Voltage, charge level, battery log |
| **MQTT** | `/mqtt` | `WEB_MQTT` | Broker config, topic preview, Home Assistant status (requires `ENABLE_MQTT`) |
| **Speech** | `/speech` | `WEB_SPEECH` | ESP-SR status and tuning (requires `ENABLE_ESP_SR`) |
| **LLM** | `/llm` | `ENABLE_LLM_BACKEND` | Model chat - load/unload, ask, temperature and sampling. Answers come from whichever source the build enables (on-chip model and/or the CM5 co-processor) |
| **Games** | `/games` or `/darkroom` | `WEB_GAMES` | A Dark Room (requires `ENABLE_GAMES` and `ENABLE_WEB_GAME_DARKROOM`) |
| **Settings** | `/settings` | core | All device settings, debug flags, user management |
| **CLI** | `/cli` | core | Full command interface in the browser, with history |

Authentication is required; `/login` and `/register` are the unauthenticated entry points. Credentials are created on first boot via the setup wizard, or later with the `users` CLI commands.

> There is no **Pair** page. Pairing and bonding are run from the ESP-NOW page.

### HTTPS

HTTPS is off until you turn it on. A build with `ENABLE_HTTPS` has the code, but the web UI is
plain HTTP on port 80 until an admin sets `httpsenabled 1` (or picks **HTTPS** under **Web Mode**
in the first-boot setup).

**Turning it on**

1. `certgen` (super admin) makes a self-signed certificate: ECDSA P-256 by default, `certgen rsa`
   for RSA-2048. You can skip this step: if no certificate exists when the server starts, the device
   makes one itself.
2. `httpsenabled 1`.
3. Reboot. From serial or the OLED CLI, `closehttp` then `openhttp` also works; from the web UI
   reboot instead, because `closehttp` there ends the web UI until a reboot.
4. Open `https://<device IP>/`. `certinfo` shows the certificate's dates.

**The browser warning.** The certificate is self-signed, so every browser warns that the
connection is not private the first time. Check that the address is your device's, then accept
the certificate once per browser. Running `certgen` again makes a new certificate, and the browser
asks again.

**Port 80.** While HTTPS runs, port 80 serves nothing but a redirect: every `http://` request is
answered with `308` to the same path on `https://`. The server also sends an HSTS header (one day),
but browsers ignore it for IP addresses and for self-signed certificates, so the port 80 redirect is
what moves them to HTTPS.

**The Migration Tool.** The tool talks to the device from its own page, so the browser cannot show
you the certificate warning there; the request just fails. Open `https://<device IP>/` in the same
browser first and accept the certificate, then give the tool the `https://<device IP>` address.
A plain IP or `http://` address does not work: the tool's requests cannot follow the port 80
redirect.
The first-boot **Import from Backup** server is plain HTTP, because a new device has no
certificate yet.

**If HTTPS cannot start.** With `httpsenabled 1` the device serves HTTPS or nothing: it never falls
back to plain HTTP. If the certificate is missing (and making one failed), the key does not match the
certificate, or the TLS server does not start, the web UI stays **off**. Serial, the OLED (on a
build with a display) and the event log say so, and `openhttp` replies with the reason. Fix it without the web UI, from serial or
the OLED CLI:

- `certgen`, then `openhttp`, to make a new certificate and start again, or
- `httpsenabled 0`, then `openhttp` (or reboot), to go back to plain HTTP.

To turn HTTPS off on purpose, `httpsenabled 0` and reboot (or `closehttp` + `openhttp` from serial or the OLED). Only if you opened the device by a host
name with a certificate the browser trusts can the browser have kept the HSTS header; it then asks
for `https://` for up to a day, so clear the site's data or wait.

---

## OLED Interface

The OLED (or the P4 board's LCD) displays a menu system navigated with the input device that `INPUT_DEVICE_TYPE` selects - Seesaw gamepad or ANO rotary encoder, or the P4X-EYE wheel or Waveshare touch panel. On first boot the setup wizard runs here as well as on serial (see the [Quick Start](QUICKSTART.md#first-time-use)). After that it lands on the main menu.

The main menu is six categories. Rows inside each are compile-gated, so a build without (say) ESP-NOW or an LLM simply shows fewer entries. The G2 lens mirrors this layout - see [G2 Lens Interface](#g2-lens-interface).

| Category | Rows |
| -------- | ---- |
| **System** | Status, Memory, Perf, Notifications, CLI Output, CLI Input, Logging |
| **Config** | Settings, Login, Logout, Change PW, Users (admin), Gamepad PW |
| **Connect** | Network, Bluetooth, Bond, Web |
| **Hardware** | Sensors, Microphone, Speech, I2C Scan, LED |
| **Apps** | ESP-NOW, Files, Maps, LLM Chat, Automations, Health |
| **Power** | Power |

Notes on placement, which changed in the menu reorg:

- **ESP-NOW** lives under **Apps**, not Connect - it is treated as a messaging program, and unlike the G2 the OLED bundles the ESP-NOW *settings* into the same mode.
- **Maps** lives under **Apps** and needs both `ENABLE_GPS_SENSOR` and `ENABLE_MAPS`.
- **Sensors** is a submenu: Data, List, then one row per compiled sensor (Thermal, ToF, IMU, APDS, GPS, Gamepad, FM Radio, RTC, Presence, Camera).
- **Users** is hidden for non-admins, and the mode refuses to open without an admin session.
- **Health** (R1 ring vitals, Poll Now, Health Logging) requires `ENABLE_R1_HEALTH`. Ring *pairing* is under Connect -> Bluetooth.

### Rotation and portrait

`oledrotation 0|90|180|270` turns the SSD1306 OLED (also under **Config > Settings > oled**). 0 and
180 are landscape (180 is the old `oledflip`); 90 and 270 stand the 128 x 64 panel on its side as a
64 x 128 portrait screen. The change applies at the next frame and is kept for the next boot. The
P4 displays take 0 and 180 only.

In portrait every screen follows one layout: a status row of fixed slots (busy, capture dot,
notifications, battery), the title on the row under it (cut to its last part, `Menu>Hardware>Sensors`
shows `Sensors`), the content, and a two-line footer with one chip per button, `[A]` and `[B]` on
the first line and `[X]` and `[Y]` on the second, each with a verb of up to three letters (`Sel`,
`Bck`, `Stp`, `Esc` ...); a button that does nothing on the screen leaves its chip out. The menus
show the selected item's icon above the list; ToF, RTC, FM radio and the microphone show their
reading large (ToF with a vertical 0-2 m gauge); key/value pages put a value that does not fit on
the line under its label; the keyboard shows its 30 keys in 5 columns. Screens without a layout of
their own use the same narrower rows, wrapped where a line is long.

Navigation turns with the screen: up on the joystick, the IMU tilt and the ANO ring is up on the
screen as you see it, at every rotation (the ANO wheel keeps its direction). How the input device
itself sits against the screen is a separate setting, applied first: `imuinputmount` and `anomount`
take `0|90|180|270` and an optional `mirror`. `imuinputlearn` teaches the IMU's: it answers at
once, then tilt the sign toward the top of the screen within 10 s and the lean sets the mount (the
screen confirms it; `imuinputread` shows `lastLearn` and the mount). The shake configuration no
longer offers it afterwards (its face tap would land in the configuration's top-knock stage): run
`imuinputlearn` when the mount needs teaching.

---

## G2 Lens Interface

Requires `ENABLE_BLUETOOTH=1` and `ENABLE_G2_GLASSES=1`. The ESP32 acts as BLE
central and drives the Even Realities G2 temples directly - the firmware
"hijacks" the lens to render its own pages, so this is a full on-glasses UI, not
a notification mirror. Connect with `openg2`; navigate by tapping the temple.
Holding the ring on any of these pages records a private note - see
[Hold (long-press) and QuickNote](#hold-long-press-and-quicknote).

The main menu mirrors the OLED's six categories:

| Category | Rows |
| -------- | ---- |
| **System** | Status, System Events, Logging, Tests (only on an `ENABLE_G2_TESTSUITE` build) |
| **Config** | Settings, Users (admin only) |
| **Connect** | WiFi >>, Bluetooth >>, ESP-NOW >> |
| **Hardware** | Sensor list (one row per compiled sensor; the RTC row and page show local time), LED, FM tuner |
| **Apps** | ESP-NOW, Files, Notes, Maps, LLM, Automations, Health |
| **Power** | CPU presets, restart, power off |

Sub-pages are registered but hidden from the top level - they are reached
through their category, and every page has a `<- Back` row. A few sit one level
deeper still: **Camera settings** is reached from Hardware -> sensor list -> `CAM`
-> `Settings >`, and **Mic detail** from the `MIC` row the same way.

### Apps

| App | Notes |
| --- | ----- |
| **ESP-NOW** | Peer messaging. Distinct from Connect -> ESP-NOW, which owns the settings. `Peers (2/3 up)` counts the paired devices other than this one and how many are online (heard within 30 s, proven two-way and an encrypted session up; see "Peer states" under ESP-NOW Mesh); `Peers (2/3 up +1 conn)` adds the peers still connecting (heard, but one-way or no session yet), and the rest are offline. The status line's `ESPNow: 2/3 up` and the other Peers rows count the same way |
| **Files** | Browse, view, rename, delete. Folders carry an item-count badge |
| **Notes** | Private spoken notes (QuickNote): `● New note`, your newest notes, read and delete (requires `ENABLE_QUICKNOTE`) - see [QUICKNOTE.md](QUICKNOTE.md) |
| **Maps** | Pan/zoom offline map viewer. Row reads `Maps (none)` when no map files are present (requires `ENABLE_MAPS`) |
| **LLM** | Submenu: Open chat / Ask (Mic / Keys) / Ask (guided) / Re-run last / Select Model (requires `ENABLE_LLM_BACKEND`) - see [LLM](#llm) |
| **Automations** | List, view, and run automations (requires `ENABLE_AUTOMATION`) |
| **Health** | R1 ring vitals + sparkline graphs (requires `ENABLE_R1_HEALTH`) - see below |

### Apps -> Health

Left column is a metric list, right side a 288x144 graph: Overview, Activity,
Trends, Heart Rate, HRV, SpO2, Temperature, Battery, Poll Now, Health Logging.

- **Overview** - native-text vitals with wear state and one shared recentness figure on the status line.
- **Trends** - submenu graphing the ring's daily-history payload (HR / HRV / SpO2 today + Refresh), kept separate from the live sparklines.
- **Poll Now** - one composite refresh: a full daily sweep plus a correlated device-status read, under a 75-second ceiling. The status line walks `Refreshing...` -> `Refreshed`, or reports `Refresh incomplete` / `Refresh failed` / `Refresh unsupported`, so "Refreshed" means the sweep finished rather than "the requests were sent". Simply *opening* the page no longer fires a poll burst - it reads the freshness-throttled history lane instead.
- **Health Logging** - toggles local R1 logging (`healthlogging on` / `healthlogging off`). While on, the ring is mined every `healthLoggingPollIntervalSec` seconds (default 900 = 15 min). Opening the page or **Poll Now** also logs a sample when R1 logging is active.

On-demand refresh is a per-firmware capability. HardwareOne recognises four R1
firmware profiles (**2.2.7.0005**, **2.2.9.0003**, **2.3.2.0007** and
**2.3.2.0008**); on-demand refresh is admitted on 2.2.9.0003, 2.3.2.0007 and
2.3.2.0008. On 2.2.7.0005 or an unrecognised firmware the row reads `Poll unsupported` (or
`Passive only` on the metric readouts) and no command is sent, instead of arming
a request whose only outcome is a timeout. The same gate applies on the web page
(**Poll Now** renders disabled as `Poll unavailable` / `Poll unsupported`) and on
the OLED R1 Health page. Live sparklines are right-anchored: the newest sample
sits at the right edge and any slack shows on the left, where it reads as "no
data that far back". Trends keeps its own left-anchored day window.

Pair the ring under Connect -> Bluetooth. The same vitals appear on the OLED
(**Apps -> Health**) and the web (**`/r1-health`**).

### Hold (long-press) and QuickNote

A plain hold of the ring (or a temple) on a HardwareOne page reaches the
firmware as a press when the glasses recognise it and a release when the finger
lifts. On the Notes page a hold records a note; on any other HardwareOne page
the global hold action (`g2holdaction`, default QuickNote where it is built)
switches to Notes and records. Letting go saves the note. Full guide:
[QUICKNOTE.md](QUICKNOTE.md).

- Holds reach the firmware only while a HardwareOne page is on the lens - open
  Blocks first. There is no trigger from the idle lens, the dashboard or a
  native app.
- Tap then hold (the glasses menu), holding both temples (silent mode) and
  double tap (back) stay with the glasses.
- Holds are ignored while the firmware menu or a notification covers the page,
  while the keyboard is open, and on pages that cannot be left (Maps, Health,
  the LLM, image and camera viewers).
- By default only the ring starts a note (`g2holdsource 0`); `g2holdsource 1`
  adds the temples. That needs glasses firmware that reports the source
  (2.3.2.14); on 2.2.9.22 every hold is accepted.
- Holds act only on glasses firmware with a hold profile (both arms 2.3.2.14
  or 2.2.9.22). On anything else they are recorded but do nothing;
  `g2hold status` shows the profile and the last 16 holds.
- Nothing is written to the glasses: the Even app's own Press & hold binding,
  the gesture table and the menu are left as they are.

### Config -> Users

Admin only. The list carries a `+ Add User` row; the add flow is username ->
role -> password -> confirm.

Opening an account always shows two rows first: **`Role: <role>`** and a
**`Status: Active/Banned`** line. The role row is only *editable* - it gains a
`>` and opens the role picker - when the target is none of: the founder, the
identity that currently owns the lens, or an account of higher rank than you.
Otherwise it is a read-only info row.

What comes after those two rows is **one of four mutually exclusive branches**,
not a single menu - you never see the whole set on one account:

| The account is | Rows you get |
| -------------- | ------------ |
| Higher rank than you | `Higher role - protected` and nothing else |
| The founder | `Founder - protected`; plus **Change Password** only if the founder is *you* |
| The lens owner's identity | `Current G2 owner` if it is you, else `G2 owner name collision`; plus **Change Password** only if it is you |
| Anything else | **Reset Password**, **Kick Sessions**, **Ban/Unban User**, **Delete User** |

So a normal account offers the four admin actions and **no Change Password row**;
Change Password appears *only* on the founder-self and lens-owner-self branches,
where it is the single available action. Reset Password (admin) offers a
`Save Password` or `Save + Require Change` choice, and every destructive row
goes through an explicit on-lens confirm row. Kick and ban appear only on builds
with `ENABLE_HTTP_SERVER`, which provides their handlers.

The name-collision case is worth knowing about: if a username differs from the
lens owner's only by letter case it lands in the owner-identity branch as
`G2 owner name collision` and offers nothing at all, because account lookup is
case-sensitive but session revocation is not - the destructive rows would act on
the wrong account.

### Text entry

Pages that need input - WiFi join, file rename, ESP-NOW name and messages, a
settings value, a user password, the Maps search box, the LLM's
`Ask (Mic / Keys)` row - open the shared on-lens keyboard. Since v0.99.92 that
is an **arrow-pad QWERTY grid** as the default surface; the old grouped cycling
keyboard is still in the firmware as the last-resort fallback (see below).

The layout is a 288x144 key grid on the right and a 7-row nav list on the left,
with a live text pane showing the prompt, the buffer and a character count:

| Nav row | Does |
| ------- | ---- |
| **X Cancel** | Abandon the field |
| **Done** | Commit what is in the buffer |
| **Up** / **Down** | Move the cursor one grid row (wraps) |
| **Left** / **Right** | Move the cursor one grid cell (wraps) |
| **Mic / Keys** | Toggle between the key grid and the speech page - see below |

**Selecting the highlighted key is an R1 ring double-tap**, not a list row.
The captured firmware reports that gesture with no row index, so the pad takes
the rowless double-click directly - no Select row is needed, and the nav list
never has to be rebuilt while you type. The gesture only reaches the firmware
when the ring is BLE-paired to the glasses; temple taps drive the nav rows.

The grid is 5 rows x 10 columns across **three pages** - lowercase, uppercase,
and symbols. Shift, the page toggle (`#!` on the letter pages, `ab` on the
symbol page), backspace and the space bar are grid *cells*, so the whole
character set is reachable without any list rebuild. The cursor starts on `q`.
Two things to know: the grid deliberately has **no double-quote key** (text
entry has to stay safe to wrap in a quoted CLI argument), and a pre-filled value
longer than the field's own limit is silently truncated - most fields cap at 32
characters, and the surface's ceiling is 256.

If the lens refuses the four-band grid, the firmware falls back to a single
keyboard image, and then to the legacy grouped character list, without telling
you - the field still works.

**Mic row (dictation).** Tapping **Mic / Keys** from a key page opens a speech
page: a short `GET READY` countdown, then `SPEAK NOW` (`AUTO-STOPS AFTER
SILENCE`), then `TRANSCRIBING` while the Pi works. The transcript is appended to
the field you were typing in. Tapping the same row again stops an in-progress
recording, cancels a transcription, or returns you to the keys. The row reads
**`Mic disabled`** when the field is a secret (passwords and PSKs never
dictate) or when no paired-user session owns the lens. Dictation needs a
microphone build *and* a logged-in Raspberry Pi co-processor that has advertised
its capability - see [Raspberry Pi Co-Processor](#raspberry-pi-co-processor-cm5).
Captures are capped at 30 seconds.

### CLI

Most lens pages have a CLI equivalent - `g2status`, `g2show`, `g2clear`,
`g2nav`, `g2health`, `g2map`, `g2files`, `g2sensors`, `g2settings`,
`g2network`, `g2battery`, and the `g2ai*` / `g2mic*` / `g2notify*` families.
Run `help g2` on the device for the full list. `g2hold status` reports the hold
input, and `note` starts, stops and browses QuickNotes (`note start glasses`
from serial, the BLE app or UART).

> `openg2` and `openring` return OK when the connection is *kicked off*, not
> when it completes. A menu that reads the link state immediately after may
> still show "disconnected".

---

## Users, Roles & Access

One account database (`users.json`) governs every interface. The same command
run over serial, the web CLI, the OLED, BLE, voice, or an ESP-NOW peer goes
through the same permission check.

### Role tiers

Four ranks, lowest to highest. Accounts store the role *name*; the ranks below
are what comparisons use.

| Role | Rank | Can do |
| ---- | :--: | ------ |
| `guest` | 0 | A real, named account with view-only authorization. It may use caller-local `login`, `logout`, and `whoami`, and the read-only status lines the web pages load (`espnowstatus [json]`, `espnowmeshstatus`, `espnowlist`, `espnowdeviceinfo [json]`, `espnowtoporesults`, `bondstatus [json]`, bare `g2nav`/`g2verbose`, `eistatus`, `eimodellist`, `srtuning`); anything else answers "Guest accounts are view-only." On the web a guest opens every page and sees every control; a control that changes the device answers with that refusal, and files, logs, recordings, camera pictures and transcripts say they are not available. The ESP-NOW message history, the ring's health data and the LLM chat are not shown to a guest (the pages say so), and a guest's settings view leaves out the saved Wi-Fi networks and the joined network's name, the MQTT broker host and user name, and the LLM gateway address. Filesystem access is masked to read |
| `user` | 1 | Ordinary commands; not admin-gated ones. The ESP-NOW message history (`espnowmessages`, the web page's conversations) is admin-only: it carries remote command output |
| `admin` | 2 | Admin commands - user management, most settings, device control |
| `superadmin` | 3 | Additionally the identity / crypto / destructive / auth-posture command set |

Rules that hold everywhere:

- **You cannot grant a role above your own.** Granting or removing `superadmin` requires a super-admin caller.
- A command marked super-admin-only is refused for an ordinary admin - `blerequireauth`, `serialrequireauth`, and `displayrequireauth` are examples, since they change whether the device demands a login at all.
- An unrecognised role name collapses to `user`.
- A role is what `users.json` says for that account; an account stored without a role is a `user`,
  the first account included. A device without a `superadmin` entry has no super admin, and the
  super-admin commands (`factoryreset`, `certgen`, pairing secrets, `sdformat`) are unavailable;
  `userlist` and the boot log say so. A device first set up before v0.99.0 may be in that state:
  before updating, check `/system/users/users.json` for `"role": "superadmin"` and, if none is
  there, add one on the old firmware (`useradd <name> <password> 0 superadmin`).
- The stored `guest` role is not a username and is not the internal `AuthBypass` sentinel. `AuthBypass` appears only when a transport's require-auth policy is disabled; it is not an account and never grants cross-transport session control.

Set roles with `useradd ... [role]`, `userpromote`, and `userdemote` - see the
[users command block](#command-reference).

### Per-transport authentication

Each way in has its own switch for whether a login is required, and its own
idle-logout timer. All the `*requireauth` switches are super-admin-only.

`login`, `logout`, and `whoami` are caller-relative by default: a bare command
always acts on the Serial, UART, BLE, or OLED interface that submitted it. A
named, non-Guest account already signed in on Serial, UART, or OLED may manage
one of the other local command interfaces explicitly:

```
login <user> <pass> <serial|uart|display>
logout <serial|uart|display>
```

Explicit same-interface forms are rejected; use the bare form instead. BLE,
G2, web, anonymous, `AuthBypass`, and Guest-role callers cannot administer a
different interface. The old G2 -> OLED Login menu has been removed; sign in
on an eligible command interface before performing any cross-interface login.

Queued commands and replies are fenced by boot-local session counters. These
epochs are sequence numbers, not login timestamps: NTP may be absent at boot or
may become available between commands without changing their meaning.

```
serialrequireauth <0|1>         - Require login on the serial console
displayrequireauth <0|1>        - Require login on the local display, OLED menu included (super admin)
blerequireauth [on|off]         - Require login for BLE access

sessionidleserial <0-1440>      - Serial idle-logout, minutes (0 = never)
sessionidleweb <0-1440>         - Web CLI idle-logout
sessionidledisplay <0-1440>     - OLED idle-logout
sessionidleble <0-1440>         - BLE idle-logout
```

Sessions and bans are managed with `sessionlist`, `sessionrevoke`, `ban` /
`unban` / `banlist` (by IP) and `banuser` / `unbanuser` (by account).

### Account recovery

`factoryreset` deletes every account, the pending account requests and each
user's own settings, then reboots into the setup wizard; device settings and
files stay. It is a super-admin command that must be run from a logged-in
super-admin session, so it is **not** a way back in once the admin credentials are
lost:

- With a second administrator account: that admin signs in and runs
  `userresetpassword <user> <pass>` (the user chooses a new password at the next
  login), or, if that account is a super admin, `factoryreset` to start over.
  `userresetpassword` refuses the owner account (the first account), so a lost
  owner password needs `factoryreset` from a second super admin or the erase below.
- With a single admin account and no other way in: erase the device over the
  cable (`tools/build_board.sh <board> -p PORT erase-flash`, or erase just the LittleFS region) and
  flash again. This removes settings and captured data as well; keep a backup
  (Backup & Restore below) if they matter. On a recovery OTA layout
  erase only the filesystem (`littlefs-flash`, `encrypted-littlefs-flash` on
  `feathers3_fe`); a full erase also removes the recovery updater and is
  refused from a recovery-OTA build unless `HW1_ALLOW_FULL_ERASE=1` is set (see
  Update and recovery below).

**Handing a device over:** what `factoryreset` keeps includes the saved WiFi
networks, the MQTT and LLM endpoint credentials, Bluetooth bonds other than the
phone pipe, and the ESP-NOW identity and keys, so it does not prepare a device
for a new owner. `factoryreset all` does: run it on the serial console as a
super admin. It does the ordinary reset, restarts, erases the whole internal
filesystem and NVS before anything is mounted (up to a few minutes; it resumes
if power is lost) and then runs first-time setup. Firmware and the speech model
stay. It does not wipe the SD card apart from `/sd/stt/u*`, so remove or wipe
the card yourself, and on boards with a radio companion chip (P4) that chip
keeps the WiFi network it last joined. The recovery credential (the two
passwords `otapin` sets) is erased with the rest; set it again on a
recovery-OTA device you keep. The
command is refused over the web, Bluetooth and MQTT and while a new firmware
is in OTA health probation. It has not been run on hardware yet.

The other way is to erase the whole flash over the cable
(`tools/build_board.sh <board> -p PORT erase-flash`) and flash it again. On a
recovery-OTA layout this also removes the recovery updater, so the command is
refused there until `HW1_ALLOW_FULL_ERASE=1` is put in front of it; provision
the device again with [OTA_DEVICE_SETUP.md](OTA_DEVICE_SETUP.md).

First-time setup refuses reserved owner names (`system`, `AuthBypass`, the
bond admin) and passwords shorter than six characters, so a new device cannot
be set up into a lockout. It also does not finish without a device name: Basic
Setup asks for one after the password, and Advanced Setup asks after its wizard
when neither the ESP-NOW page nor the System page set one. The prompt offers the
default (`HardwareOne-` and the last four hex digits of the chip's address);
Enter, or OK on the display, takes it. ESP-NOW does not start at boot without a
name, so this is what lets the Headless Node and Meshed Node presets start it. Compatibility and upgrade promises:
[COMPATIBILITY.md](COMPATIBILITY.md).

### Update and recovery

- **Which versions a board runs**: `versions` lists the firmware version and
  everything it must match - the recovery updater, the ESP-NOW format, the phone
  link, the C6 companion, the STT model and the SDK it was built with
  ([COMPATIBILITY.md](COMPATIBILITY.md)); `versions json` gives the same for tools.
- **Cable update** works on every board: build (or download) the image for your
  board and flash the app over USB. On ESP32-P4 boards the app is written alone
  (`esptool write_flash 0x10000 <app>.bin`); the filesystem and your data stay.
- **Recovery OTA layout** (`HW_OTA_LAYOUT=1`, FeatherS3, Feather ESP32 V2, QT Py
  ESP32; the XIAO ESP32-S3 through the `pocket_assistant` deployment): a signed
  update is staged over Bluetooth or the recovery access point, applied on
  probation and confirmed with `otaack`; `otastatus` shows the state. Setting it
  up is a one-time, destructive migration described in
  [OTA_DEVICE_SETUP.md](OTA_DEVICE_SETUP.md). A layout counts as supported only
  when the [support matrix](README_DETAILS.md#support-matrix) lists a dated PASS for it on a current
  image; until then it is experimental and the cable path is the supported one.
- **Moving from 0.99.x to 1.0** is a full-erase install (`erase-flash`, then
  flash, then the setup wizard). Within 1.x, settings, accounts, networks and
  automations are kept across updates ([COMPATIBILITY.md](COMPATIBILITY.md)).
  On a recovery OTA layout the erase also removes the recovery updater and the
  recovery credential, so it needs `HW1_ALLOW_FULL_ERASE=1` in front, and the
  plain `flash` is refused there: install with
  `migration-flash` (`encrypted-migration-flash` on `feathers3_fe`) and then
  set the recovery credential, steps 3-4 of
  [OTA_DEVICE_SETUP.md](OTA_DEVICE_SETUP.md): on the updater console
  `setpsk <wifi password>` and `setpin <different http password>`, or in the
  main app `otapin <wifi-password> <http-password>`. Each is 12 to 63 printable
  characters with no spaces and the two must differ; the recovery network
  starts only when both are set (updater 1.2.0 or later), and host tools use
  the HTTP password.

---

## Notifications

System events feed a single notification pipeline. Whether a given event
becomes a pop-up depends on three layers that are evaluated in order.

### Sinks

Where a notification can render:

| Sink | Surface |
| ---- | ------- |
| `BANNER` | Transient OLED banner/ribbon |
| `TOAST` | Web toast, pushed over SSE |
| `G2` | Native notification card on the G2 lens |
| `QUEUE` | Persistent notification-center list (silent history) |

`BANNER`, `TOAST`, and `G2` are the **interrupt** surfaces - they grab
attention, and the per-user importance floor gates all three identically.
`QUEUE` is history and is never floor-gated, so the notification center keeps a
record even of events that never popped up.

### Importance tiers

Every event kind carries a tier, orthogonal to which subsystem it came from:

| Tier | Meaning | Examples |
| ---- | ------- | -------- |
| `VERBOSE` | Chatty/info, opt-in | setting changes, sensor start/stop, gestures |
| `STANDARD` | Genuinely useful - **the default floor** | presence, inbound messages, WiFi, battery low |
| `ALERT` | Must-know | security, safety, faults |

### The three layers

1. **Compiled default** - which sinks a kind can render to at all.
2. **Device policy** - per-kind visibility for the whole device, from `/system/notifications.json`. Admin-set. Every kind starts at `all`, except the ring kinds (`ring_connected`, `ring_disconnected`, `ring_worn`, `ring_not_worn`, `ring_reconnect_failed`), which start at `off`: the ring link drops at range. Set one to `all` or `admin` to see it.
3. **Per-user preference** - each viewer's importance floor, plus per-kind force-on and force-off masks.

So a kind must survive its device policy *and* clear the viewer's floor (or be
explicitly forced on) before an interrupt surface fires.

### Commands

```
--- Device-wide (admin) ---
notifydevicebanners <0|1>       - Enable/disable OLED banners
notifydevicetoasts <0|1>        - Enable/disable web toasts
notifydeviceg2 <0|1>            - Enable/disable G2 lens cards
notifydevicequeue <0|1>         - Enable/disable the notification-center queue
notifydevicekind <kind> <all|admin|off>  - Per-event visibility, device-wide

--- Per-user ---
notifylevel <tier>              - Your importance floor
notifyusermute <kinds>          - Kinds you never want, on any sink
notifyusershow <kinds>          - Kinds that punch through your floor

--- Diagnostics ---
notifstats [reset]              - Pipeline counters: loss, suppression, ring lag, SSE drops
```

The event kinds are the same ones listed in the
[Automations event-trigger table](#event-triggers) - `events` in the CLI shows
them live, which is the quickest way to find the exact kind name to tune.

---

## Backup & Restore

The migration tool exports the device's configuration to a `.hwbackup` file and
imports it onto another device. Requires WiFi and the HTTP server
(`ENABLE_MIGRATION_TOOL` follows `ENABLE_HTTP_SERVER`).

- **Export** - `/api/backup` from the migration tool; it needs a super admin login. The settings category carries `settings.json`,
  `debug.json` and, once a notification level was changed, `notifications.json`; the others
  carry the accounts (with `boot_anchors.json` and the per-user settings), the automations, the
  ESP-NOW device list, the TLS certificates and the maps.
  These hold the device's secrets (WiFi and mesh passwords, tokens, password records, TLS keys), so
  the tool asks for a passphrase (at least 12 characters, typed twice) and saves the `.hwbackup`
  encrypted with it (PBKDF2-SHA256, AES-256-GCM). Keep the passphrase: without it the file cannot be
  restored. The tool needs a page that offers WebCrypto: open it as a local file or from
  `http://localhost`, not from a plain `http://` address. A device with HTTPS on needs its
  certificate accepted in the same browser first and its `https://` address in the tool (see
  [HTTPS](#https)).
- **Import** - `/api/restore`, or choose **Import from Backup** at first boot. In the first-boot flow the device brings up WiFi, prints its IP and an 8-digit restore code, and waits for you to send the `.hwbackup` from another device's migration tool; you open the file in the tool and enter its passphrase (the tool decrypts it in the browser and sends the device the backup itself), enter the IP and the code, and then confirm on the OLED or serial. A file from an earlier tool that is not encrypted still opens, marked as not encrypted. Without the right code the device refuses the upload; after 10 wrong codes it stops taking uploads until you type `newcode` on serial (or go back and choose Import from Backup again), which shows a new code. If the device says a backup is already staged when you did not just send one, answer No. A backup without a device name asks for one (the same prompt as Basic Setup) before anything is written.
  Before the Yes/No prompt (default No) the device shows the bundle's claimed hostname and board, the bytes it received, the first 8 hex of their SHA-256, and whether the bundle's fingerprint matched this board ("this device"), did not ("other device", credentials skipped), or was missing ("no fingerprint: accounts and certificates will not be restored"). A bundle without a fingerprint is handled like one from another device: the Migration Tool must force it, the accounts and everything in `/system/certs` (TLS certificates, keys and CA files) are left out, and the next boot asks for new login credentials. Check that the hostname and board shown are the device you exported from. The size and hash are of what the tool sent (the decrypted bundle), not of the encrypted `.hwbackup` file, so they do not match the file on disk.
  A bundle exported by newer firmware (`formatVersion` above 1) is refused before anything is staged; update this device's firmware first. A bundle without `formatVersion` is read as format 1. `versions` shows the format this firmware writes (`Backup bundle format`).
  "This device" is decided by the bundle's fingerprint, which comes from the device's at-rest key: the eFuse MAC and the flash chip's unique ID, or, on a board whose flash ID cannot be read, a random key kept in NVS. `factoryreset all` or a full flash erase (esptool `erase_flash`) erases NVS, so a board without a readable flash UID then counts as another device for its older backups (accounts and certificates are left out).

This is the fastest way to stand up a replacement board with an existing
device's settings, and the reason a factory reset is not a catastrophe if you
have a recent export.

---

## ESP-NOW Mesh

Hardware One's custom ESP-NOW v1 mesh is its inter-device wireless protocol. Devices pair with a shared passphrase and form an encrypted mesh.

### Pairing
Every pairing is encrypted: both devices need the same mesh passphrase first (`espnowsetpassphrase <mesh> <passphrase>`).

- **By discovery:** open the discovery window on both devices (`espnowpairmode`), then on one of them press **Pair** on the discovered device on the **ESP-NOW** page, or run `espnowpairrequest <mac_or_name>`. The other device shows an Accept prompt (or run `espnowaccept` there).
- **By address:** run `espnowpairsecure <mac> <name>` on both devices, each naming the other (the **Pair** button of the page's Add Device form runs it on this device).

Once paired, devices appear in each other's peer list.

After you accept a pair request, the key exchange that follows must present the key the request
carried (its keyId is shown with the prompt); a device presenting another key is answered "not
accepted". A key exchange cannot be replayed: each one carries fresh random numbers, and a recorded
answer or refusal is ignored.

A device stores another device's key only when that device is in its own device list. A key exchange from a device that is not listed (or was unpaired) is answered "not accepted" and nothing is stored; the other side shows `not accepted - pair from both sides`. After `espnowpairsecure`, the other device's first key is accepted for 10 minutes; after that, run `espnowpairsecure` again. When a key is stored, the log shows its keyId (the first 16 hex digits of the key).

### Unpairing and revoking a device
- **Unpair** (`espnowunpair <name_or_mac>`, super admin): this device forgets the other one: its entry in the device list, its key, its session, its cached files and manifest, a master pin that names its key, and the sensor leases it holds here. It does not come back by itself: pairing it again needs a pairing action (`espnowpairsecure`, or discovery and accept). If the other device still lists this one, running `espnowpairsecure` here alone pairs again. `espnowunpair <mac>` also removes what a device that is no longer in the list left behind (a stored key the start-up log names).
- **Revoke** (`espnowrevoke <name_or_mac>`, super admin): unpair, and also drop everything the device sends (also when another device relays it) and refuse it, by its address and by its key, until `espnowunrevoke <name|mac|keyId>` (super admin). Pairing a revoked device says `Error: <name> was revoked on <date>. Run espnowunrevoke <name> first.`; a pairing request from it is refused without a prompt. The list holds up to 32 devices: when it is full, `espnowrevoke` still unpairs and says so, and asks you to lift an old entry first.
- `espnowrevoked` (admin) lists the revoked devices (name, keyId, address, date) and every key stored on this device, with whether the device list still has it. `espnowrevoked json` gives the same as JSON.

If the revoked list file (`/system/espnow/revoked.json`) is there but cannot be read, the device refuses new keys and every pairing (it does not start with an empty list, which would lift every revoke) and says so at start-up; pairing requests are then refused without a prompt. `espnowunrevoke --all` first reads the file again (when it could not be read at all at start-up, for example with no memory), and moves it aside only when it really is unreadable; the list then starts empty, so revoke those devices again afterwards. A revoked device that is still in the device list at start-up (power was lost in the middle of `espnowrevoke`) is removed then. `espnowrevoke` and `espnowunpair <mac>` take only a device address, not a broadcast, group or all-zero one.

**A lost or stolen device.**
1. On each remaining device: `espnowrevoke <device>`. Its frames are dropped and it cannot be paired again by mistake.
2. On each remaining device: `espnowsetpassphrase <mesh> <new passphrase>` for **every mesh the lost device knew**. This step is required: until it is done, the lost device (which holds the old passphrase) can still be heard and relayed by devices that did not revoke it.
3. Devices with the new passphrase reconnect by themselves; nothing needs to be paired again.

**Changing a passphrase closes the mesh's sessions.** Sessions are bound to the mesh key: when
`espnowsetpassphrase` changes a mesh's passphrase, every session on that mesh is closed at once.
Devices that get the same new passphrase open new sessions by themselves (they keep their keys and
are not paired again); a device that does not have it cannot open or renew a session any more, even
with modified firmware. A session frame from a device with another passphrase shows in the log as
`mesh key mismatch` (naming the mesh its stored key is on). A device's stored key stays on the
mesh it was paired on: a key exchange on another shared mesh moves it only during a pairing action on
this device, and when both devices pair from both ends the lower address's mesh is used. A typo in the new passphrase on one device cuts that device off until it is
corrected. Renaming a mesh (`espnowmeshes rename`) closes its sessions too.

### Radio channel
Devices only hear each other on the same radio channel. `espnowchannel` shows the preference, the radio's actual channel, the channel it should be on and a check; `espnowchannel <1-13>` pins a channel for when the device is not joined to Wi-Fi, `espnowchannel auto` (the default) lets the device choose, and `espnowchannel resync` puts the radio back on the right channel now.

In `auto`:
- **Joined to Wi-Fi**, the access point decides the channel (a radio cannot be on two at once).
- **A mesh master** (or a backup acting as master) not joined to Wi-Fi uses its last Wi-Fi channel, or channel 1, or the channel it moved the mesh to for a worker held there by Wi-Fi (below).
- **A mesh worker** (with a master named by `espnowmasterfingerprint`, or by `espnowmeshmaster` when no fingerprint is named, and paired) follows its master's channel. Every heartbeat states its sender's channel; the worker remembers its master's last channel across reboots (setting `masterChannel`, read-only) and starts on it.
- **Hunting:** a worker not joined to Wi-Fi that hears nothing from its master for 30 s looks for it: the saved channel first, then channels 1-11, sending one probe per channel and staying on the channel the master answers on. A failed hunt is repeated after 30 s, 60 s, 120 s, then every 5 minutes; between hunts the worker waits on the saved channel. There is no hunt while the worker is joined to Wi-Fi (or connecting to it), while a file transfer, session handshake, key exchange or pairing runs (at most 60 s), on a pinned channel, or on a master. Channels 12 and 13 are not used without Wi-Fi.
- **Wi-Fi wins:** a worker joined to Wi-Fi on another channel than its master pauses the mesh; `espnowstatus` says so ("master on 6, me on 11 (joined to <ssid>)") and the worker follows its master again by itself when the Wi-Fi link ends. While a worker has a live, encrypted session with its master, the automatic Wi-Fi retry waits; `openwifi` still scans.
- **The master comes to a worker held by its Wi-Fi:** a master not joined to Wi-Fi that has not heard a paired worker for 60 s looks for it on the other channels 1-11 (about 2.5 s away from its own channel, 3 s on a P4). A worker joined to Wi-Fi answers with its channel, and the master then moves the mesh there: it tells its other workers on the old channel first (they follow within a second, or by their own hunt within about 30 s), then switches, and stays on that channel until its own Wi-Fi state or its `espnowchannel` setting changes (not kept across a restart: a restarted master finds the worker again). A worker not found is looked for again after 60 s, 120 s, 240 s, then every 8 minutes, so a board that is switched off does not make the master wander. There is no look while a file transfer, session handshake, key exchange or pairing runs, or while Wi-Fi connects or scans.
- **When the master does not move:** a master joined to Wi-Fi never moves (its workers come to it); a pinned master (`espnowchannel <1-13>`) still looks but stays, so `espnowchannel auto` on it lets the mesh move; channels 12 and 13 are not used; and when another worker held by its own Wi-Fi is already on the mesh channel, the mesh stays with that one and the other is named. One `[EVENT][ESPNOW] channel split: ...` line says when boards are apart and why, and one `channel split healed: ...` line when they meet again; a move adds `channel follow: mesh moved 1 -> 11 for <name>`.
- **The check:** `espnowstatus` and `espnowchannel` (no argument) name the cause. On the master: "Channel split: p4 is held on channel 11 by its Wi-Fi; the mesh is on channel 1: pinned here to 1, so the mesh does not move ('espnowchannel auto' lets it move)" (or "moving the mesh to 11", "this board is joined to Wi-Fi, so the mesh does not move", "the mesh stays with xiao, held on channel 1 by its Wi-Fi"), "Mesh channel: 11, moved here for p4", and "Not heard: <name>, for 3 min (2 looks missed it; next look in 4 min)". On the held worker: "Channel split: held on channel 11 by Wi-Fi; master sign is on channel 1 (it will be asked to move)" (or "it is pinned and will not move", "it is joined to Wi-Fi and will not move"). `espnowstatus json` adds `seek` (`off`, `idle`, `sweeping`, `moving`, `wifi`) and `channelSplits`.

`espnowstatus` shows a worker's follow state on its `Master channel:` line (`espnowstatus json`: `masterChannel`, `follow`, `masterSilentMs`, `sweepFailures`, `nextSweepMs`). A master on older firmware does not state its channel; a worker still finds it (by its acknowledgement and its next heartbeat), only more slowly, and with several candidates it picks the strongest signal. For a fleet that mixes firmware, pinning the same channel on every device stays the simplest choice.

### Multi-hop (reaching devices out of radio range)
Devices relay for each other, so the mesh reaches further than any single radio.
If A can hear B and B can hear C, then A and C can talk even though they cannot
hear each other. Nothing to configure: each device learns the routes
automatically from its neighbours (allow about a minute after boot), and traffic
goes back to the direct link the moment two devices can hear each other again.

```
espnowmeshroutes                - Who this device can reach, and via whom
espnowmeshttl [1-10]            - How many hops a message may travel (default 3) (admin)
espnowmeshrelay [0|1]           - Carry other devices' traffic (default on)
espnowmeshmetrics               - Forwarding counters, if you want to see it working
```

In `espnowmeshroutes`, a peer listed as `(direct)` is in radio range; anything
else is being reached through the device named in the **VIA** column. Turn
`espnowmeshrelay` off on a device you don't want carrying traffic for others
(a battery-tight node, say) — it will still send and receive over multi-hop
itself. Set `espnowmeshttl 1` to opt a device out of multi-hop entirely.

**Discovery and pairing requests** stay deliberately single-hop (the
discover, request and accept exchange in the steps above), so discovery only finds
devices in radio range. Key
exchange and encrypted session setup do travel through relays, so a paired peer
that moves out of range stays reachable, and pairing by MAC
(`espnowpairsecure <mac> <name>`) with a device that shares the mesh passphrase
completes through relays too. The passphrase, not distance, controls who can join. Messages and remote commands relay fine, but a relayed message is
capped at ~146 characters per piece.

`espnowsendfile` can push a file through the same routes. A routed send uses
138-byte data chunks and waits for each chunk's end-to-end ACK before sending
the next; lost chunks and lost ACKs retry the same chunk, and the receiver
skips a duplicate without writing it twice. Direct sends retain the faster
194-byte paced transfer. `espnowfetch` and `espnowbrowse` are still direct-peer
operations in this release.

### What a peer's firmware can do (capabilities)
When two paired devices open an encrypted session, each says what its firmware build can do: bond mode,
remote file access, receiving files, sending sensor readings, collecting, relaying, sending mesh time,
and understanding "I restarted" answers. This describes the build, not your settings (turning the relay
off on a device does not change it). `espnowsessions` shows it per peer, and this device's own on the
first line:

```
espnowsessions
  ESP-NOW Sessions:
    This device: caps=bond,remote_fs,file_receive,sensor_send,relay_forward,time_master,session_unknown
    [0] peer=AA:BB:CC:DD:EE:FF meshSlot=0 sessionId=4711 dir=A state=ACTIVE ... caps=remote_fs,file_receive,...
```

A device uses it to avoid asking for what the other cannot do: it never asks a device built without
bond mode to bond (see Bonding), and `espnowsensorreq` refuses a device built without sensors. A bit
shown as `+0x...` comes from newer firmware. `espnowstats` counts frames dropped because they carry a
header flag this firmware must understand and does not (`RX Must-Understand Drops`; newer firmware on
that device).

### Bonding (Master/Worker)
**Experimental in 1.0.** Bond mode works, but it is not a promised 1.0 feature: its behaviour and wire format may change in a later release.

With `ENABLE_BONDED_MODE=1`, two devices can bond into a master/worker pair. The master gains a **Remote** tab in its web UI showing the worker's features, even if those features aren't compiled into the master.

A bond is a setting on each device, so `bondconnect <mac_or_name>` is run on **both**. The two devices then tell each other how the bond stands, and `bondstatus` shows it on the `Agreement:` line:

| Agreement | Meaning | What the device does |
|-----------|---------|----------------------|
| *is bonded to this device too* | the partner has this device as its partner | the bond runs: heartbeat, sync, Remote tab |
| *no answer yet* | the partner has not answered (out of range, or firmware from before the agreement) | as before the agreement existed: it keeps trying, and a partner that sends bond heartbeats counts as agreed |
| *has bond mode off* / *is bonded to another device* / *ended the bond* | the partner answered that it has no bond with this device | keeps its own bond setting, shows the partner as `NOT BONDED TO THIS DEVICE`, sends no heartbeat and asks again once a minute |
| *... but both are master/worker* | both ends have the same role | the bond runs as it is; run `bondrole` on one device |
| *was built without bond mode, so it cannot be a bond partner* | the partner's firmware has no bond mode (its session says so; the P4X-EYE glasses build, for one) | never asks it to bond and starts no handshake for it; run `bonddisconnect`, or install a build with bond mode on the partner: its next session asks again at once. `bondconnect` to such a device is refused |

What you see when something changes (console and event log, tagged `[EVENT][BOND]`):

- on the device that was asked: `<name> wants to bond with this device; run 'bondconnect <name>' here to accept`. Nothing is bonded until you run it; a request never changes the bond settings of the device that receives it.
- on the device that asked: `<name> accepted the bond`, or `<name> has bond mode off` / `is bonded to another device` with the command to run on the other device.
- when the partner runs `bonddisconnect`, bonds to another device, turns bond mode off or unpairs this device: `<name> ended the bond`. This device still names it as partner and asks it again every minute, so the bond returns by itself if the partner runs `bondconnect` again; `bonddisconnect` here ends it on this side too.

**Which device is master.** `bondrole master` or `bondrole worker` chooses the role, and `bondconnect` keeps a chosen role. A device whose role was not chosen (the default) takes the other role than a partner whose user chose one: at `bondconnect`, when the partner already asked to bond with this device, or as soon as the partner's request or answer arrives (the console says `<partner> chose the master role: this device is worker now`). When neither device chose, the one with the higher address is master. When both chose the same role, `bondstatus` shows *both are master* (or *worker*). `bondrole auto` gives the choice up; the role stays until the partner chooses or the next `bondconnect`. `bondrole` with no argument, `bondconnect` and `bondstatus` say whether the role was chosen or how it was decided (`kept as it was set earlier` when it is neither chosen nor the one the addresses give). A partner on older firmware never takes the other role: with a role chosen here that it has too, `bondstatus` shows the conflict until `bondrole` changes one of them.

Running `bondconnect <mac_or_name>` again for the partner already set does not change anything on this device. While the partner has not agreed it asks the partner again at once (at most every 5 s) instead of at the next minute, and the reply says what the partner last answered; once the partner has agreed the reply is `Error: The bond with this device is already running. Refresh it with 'bondresync'.` (or, while there is no session with it, that its handshake started).

A device never says which other device it is bonded to. The web Remote page and the OLED bond screen show the same state (`Bond Not Confirmed`, `No bond there`).

On the bond master's display, **Connect > Bond** also lists **Remote Settings** while the partner is online and an administrator is signed in at the display. It shows the partner's settings that can be changed over the bond (never its users, bond or Wi-Fi settings): each change is sent to the partner and shown as applied once the partner answers.

**Your bond partner on the mesh master.** A bonded pair is one device that shows as two on the mesh master, for logging. The bond worker never sends its readings, battery state, events or sensor list to a mesh master itself: they go to its bond master only, whatever master is named on it, and it refuses sensor requests from a mesh master. The bond master can pass them on to the master named on the bond master:

```
bondforward on                     - on the bond master (off by default; the partner cannot change it)
bondforward                        - where the partner's data goes now, or why not
bondforward sensors tof,imu,gps    - which sensors (default: all but input; 'all', 'default')
espnowforwardlinks                 - on the mesh master: who forwards for whom
espnowsensorreq porch via glasses tof subscribe 1000 90000
                                   - on the mesh master: ask for porch's ToF through glasses (a 90 s lease)
```

`bondforward on` is the one switch: the mesh master accepts the link from any paired device that names it as master, as it accepts that device's own readings. Only a master paired in the bond master's primary mesh (the default mesh of `espnowmeshes`) gets the partner's data; a bond master in several meshes never sends it to the others, and `bondforward` says so. The bond master announces the link to that master and forwards once it accepted: readings to the master, battery state and events to the master and the backup master. The mesh master lists the partner's sensors (present, streaming) before its first reading.

The mesh master asks for the partner's readings as it asks any sender: `espnowsensorreq <partner> via <bond master> <sensors> <mode> <intervalMs> <leaseMs>`, where the sensors are names (`tof,imu`), `all` or a mask (`0x6`) and the mode is `subscribe` (`sub`, 0), `unsubscribe` (`unsub`, 1) or `oneshot` (`once`, 2), or `espnowsensorreq <partner> ...` when the partner is not paired with the mesh master (the name `espnowforwardlinks` shows). The bond master switches the partner's sensors on over the bond link, switches them off when the lease ends, and the readings come back forwarded. Only the master that gets the readings may ask, only for forwarded sensors the partner has running (its own sensor list decides: a sensor it lacks is refused `partner_lacks_sensor`, or left out of a request for several; a request that comes before the partner sent its list is refused `partner_status_unknown`, so ask again a few seconds later), and a sensor the partner (or the bond master's user, `bondstream`) streams already stays on after the lease. A lease ends early when `bondforward sensors` no longer forwards its sensor or the mesh master leaves the bond master's primary mesh; when the partner is out of range as a lease ends, the bond master switches the sensor off as soon as the partner is back. The bond master's `bondstatus` and `bondforward` say how many requests it applied and refused (and why last), which sensors were asked for that the partner lacks, and which sensors are leased now; `bondstatus json` counts each refusal reason. A device asked directly (not through a bond master) follows the same rule: it leases only the sensors it has running and counts the rest in `espnowsensorstatus`.

On the mesh master the partner shows as its own device, `porch via glasses`, with its own counts: a reading lost between the partner and the bond master, or between the bond master and the mesh master, counts as lost. What the bond master forwards is kept apart from the partner's own record (if the partner is also in the mesh) and from the bond master's; a partner that is paired with the mesh master is shown under the mesh master's own name for it, and an announced name that another paired device already has is refused. `bondstatus` has "Forwarding to the mesh" lines (on a bond worker also the sensor requests from a mesh master it refused). When the bond master is itself the mesh master, it keeps its partner's data and sends nothing over the air. Data is not stored for later: what could not be forwarded (no session, not accepted yet, the send queue full) is counted on the bond master and shows as lost on the mesh master.

### Metadata Sync
Each device has a name, room, zone, and tags set in settings. The **Metadata** tab lets you pull this information from any peer. Set your own device metadata with (note: single words, no space after `espnow`):
```
devicename [name|clear]         - The device name (see "Device name" below); 'clear' while ESP-NOW is stopped
espnowroom [name]               - Room, e.g. Kitchen. 'espnowroom clear' to unset
espnowzone [name]               - Zone, e.g. Counter. 'espnowzone clear' to unset
espnowtags [tag1,tag2,...]      - Tags. 'espnowtags clear' to unset
espnowfriendlyname [name]       - Display name (<=47 chars); 'clear' to unset
espnowstationary [on|off|0|1]   - Mark the device fixed or mobile
espnowdeviceinfo                - Show all local metadata
```
Called with no argument, each of these prints the current value.

### Device name
A device has one name. It is its ESP-NOW name (in every frame that carries a name), its Bluetooth
name and its Wi-Fi hostname, and it is set with `devicename <name>` (also in first-time setup, the
setup wizard, the web ESP-NOW and Bluetooth pages and the display's ESP-NOW menu). The rule, checked in one place:

- 1 to 31 bytes of ASCII letters, digits and `-`; it does not start or end with `-` (a hostname label);
- not one of the command words `clear`, `all`, `json` or `none`;
- not something that reads as a MAC address (twelve hex digits, with or without separators).

Names are kept as typed and compared ignoring case. When another device this one knows (a paired
device's name here, or a name a peer announces) already has the name, `devicename` sets it and warns
(so does the setup wizard when it saves a new name): both are then shown by address, and commands need
the MAC to reach either. The warning knows only the devices loaded while ESP-NOW has run since the
device started. A peer's name given to
`espnowpairsecure` / `espnow pair` follows the same rule, with the same warning.

Bluetooth takes a new name at its next start and Wi-Fi at its next connection (a name chosen in the
setup wizard is already used for the connection the wizard makes). Without a stored name, Bluetooth and
Wi-Fi use `HardwareOne-B2C3` (the last two bytes of the chip's address, so the name does not carry the
whole address; on a P4 board that is the P4's own address, not the radio address of its C6 that ESP-NOW
shows). Screens and text replies show it as `HardwareOne-B2C3 (default)` (the OLED setup wizard's row
shows `(default)` alone, and Edit opens on the name), JSON replies give `deviceNameSet` false beside it,
and the Bluetooth name and the hostname carry it without the mark. Two unnamed devices can share this
name: give each its own. ESP-NOW does not start until a name is set. A Bluetooth advertisement carries
up to 29 bytes of the name (a longer name is advertised shortened); a connected phone reads the whole
name. A received name that breaks the rule is not used or cleaned: the sender is shown by its address
(an unpaired sender in the pairing list as `peer-B2C3`; when two discovered devices show the same name,
`espnowpairrequest` refuses it and asks for the MAC). The free-text display label is separate:
`espnowfriendlyname` (up to 47 bytes).

### Mesh id
Every ESP-NOW frame carries a 16-bit mesh id, which a receiver matches against its own meshes. The id
comes from the mesh key (the label and the passphrase), so a mesh has none until its passphrase is set,
and a mesh without an id sends nothing. `espnowmeshes` shows it. Changing a mesh's passphrase or label
gives it a new id, and its frames and the other devices' are dropped at each other's mesh gate until
they have the same passphrase and label: `espnowstats` counts those frames (`RX Unknown Mesh Id Drops`,
with the last id and sender), and a paired device or a key exchange that sends another id gets one
warning a minute.

### Acknowledgements and plaintext
Every ESP-NOW frame on a mesh is either sealed in a session with the other device or signed with the
mesh's group key; only the six key-exchange and session handshake frames go out without either (they
carry their own signature or tag). Any other frame that arrives with neither is dropped and counted
(`espnowstats` `RX Plaintext Drops`), so a device without the passphrase cannot make a mesh device
show, acknowledge or pass on anything. An acknowledgement is a small frame of its own in the class of
the frame it answers: a sealed frame gets a sealed acknowledgement in the same session (also while that
session is being rekeyed), a signed frame a signed one. A sender takes only the acknowledgement it
can trust: a long message or remote command result sent in fragments counts a fragment as delivered
only on a sealed acknowledgement from that device's session; one from another device, or a signed one
where a sealed one is expected, is refused and counted (`RX ACKs Refused`). An acknowledgement means
**accepted**: the device sends it only after the frame passed every check and was queued, stored or
acted on (for a fragment of a long message: once the fragment is stored). A frame it cannot take is
answered with the reason instead: busy, no free slot, too large, not supported by this build, or
malformed; a paired device that sent a frame over its session that this device does not take from it
(for example a bond frame from a device that is not its bond partner) is told "refused", and any other
sender gets no answer. A long message or command result that meets busy or no slot is sent once more
after a short pause.

Every surface (the web page's chat bubbles, the OLED conversation, the message history and
`espnowmessages json`, the console) uses one word per meaning for what became of a message:

| Word | Meaning |
|---|---|
| Sent | handed to the radio; the answer is still to come |
| Delivered | the other device accepted it into its queue |
| Busy | the other device could not take it now (full inbox, a command already waiting, no room for a long message); send it again later |
| Refused: `<reason>` | the other device will not take it (too large, not supported, not allowed for this sender) |
| No answer | no reply within 10 s (device off, out of range, or a session that never opened) |
| No result | a remote command was accepted, but its result did not come within 30 s |
| Result (late) | a result that arrived after "No result" was shown |

**Remote commands** (`espnowremote`, `espnowbrowse`, `espnowfetch`, `espnowroomcmd`, `espnowtagcmd`, the
bond `remote:` commands and `espnowusersync`) end in exactly one result per device, shown in that
device's conversation: the command's own result, or a line that starts with Busy, Refused, No answer or
No result. A device runs one remote command at a time and keeps one more waiting; a further one is
answered Busy at once and is not run (send it again when the first is done). The 30 s for a result count
from when the device accepted the command; each line of output it streams back gives it 30 s more. A
result that still comes later is shown as "Result (late)"; one that comes more than 5 minutes after "No
result", or for a command this device did not send, is only logged. Up to 16 remote commands can
wait for their results at once (one room command to 16 devices); received results wait in a 24 KB queue
until they are shown, and a device whose queue is full answers Busy, so the other device sends the
result once more a moment later. `espnowholdresult <seconds>` (bench test, RAM only) holds every
received result that long before it is shown, to see "No result" and then "Result (late)".
An answer of any kind shows that the session works: only sends that get no answer at all (two in a row)
make a device re-open the session. A copy of a frame that was already taken (because its
acknowledgement was lost) is acknowledged again and not processed twice. Handshake frames ask for no
acknowledgement: their answer is the next handshake frame. If the device is too busy to queue an acknowledgement, it sends none and
counts it (`TX ACKs Dropped`); the sender retries as for a lost frame. The mesh topology view
(`espnowmeshtopo`) travels sealed in each peer's session: only paired peers in reach are asked. A
remote command's login travels as a
user name and a password of their own (lengths, not separators), so a password may contain `:`; a
user name or password over 31 bytes is refused on the target, never cut. User sync (`usersync`) is
taken only from a paired device, sealed. Clearing a passphrase disables the mesh and drops its id: a mesh without a
passphrase sends and takes nothing (the default mesh is cleared only after another enabled mesh is
made the default). Two
meshes on one device never share an id: `espnowsetpassphrase`, `espnowmeshes rename` and
`espnowmeshes enable` refuse a change that would give one the id of another and change nothing (pick
another passphrase or label). If two meshes have one id anyway (an edited or restored settings file), the
one in the higher slot sends and receives nothing until its passphrase or label changes, with one warning
at each start of the device.

### Peer states: online, connecting, offline
Every surface (the web page, the OLED, the G2 lens, the automation `PEERS` value, metrics, MQTT and
`espnowmeshstatus`) shows a paired device in one of three states:

| State | Meaning |
|---|---|
| online | heard in the last 30 s, **and it proved it hears this device too** (two-way), and an encrypted session is up. Commands and messages work |
| connecting | heard in the last 30 s, but not proven two-way yet, or no session yet (a few seconds after a restart). A device this one can hear but that cannot hear back stays connecting (one-way) |
| offline | not heard for 30 s |

Two-way proof comes only from encrypted frames: an encrypted acknowledgement of a frame this device
sent straight to it, or an encrypted heartbeat that echoes one of this device's heartbeats. A device
becomes two-way after two such proofs within 30 s and stays two-way while one comes every 30 s; with
sessions up both devices send an encrypted heartbeat every 5 s, so a working pair is online within
about 10 s. Group-signed frames (before a session) and frames that came through a relay show only that
the device is heard.

`espnowmeshstatus` gives each peer's `state`, its `link` (`twoWay`, `oneWay` or `none`), how long ago
the last two-way proof came (`lastTwoWayAgeMs`) and `peerHeardRssi` (how strongly the peer hears this
device's heartbeats). The reply always fits one command result: in a large mesh with long names the
rows that do not fit are counted in `peersNotShown` / `unpairedNotShown` (paired peers come first). `espnowdevices` prints the state, `(connecting, one-way` for a peer heard only one
way. The web page's device list shows Online, Connecting or Offline with the link.

- **Messages to a one-way peer** do not go straight to it when a relay can reach it both ways; with no
  such relay they are still tried directly. A relay is used only when this device's link to the relay
  is two-way, which needs a session: the relay must be paired with this device.
- **Heartbeats to a silent peer** slow down after 30 s without hearing it, to one every 10 s (it was up to
  one every 30 s). A device that cannot hear this one therefore still hears from it at least every 10 s,
  so it does not go offline and back between heartbeats, and a mesh worker does not start a channel hunt
  because its master cannot hear it.
- **A restart** is seen in the peer's heartbeat: it carries the device's boot count. A newer count than
  before ends the session this device still held with it (the next message opens a new one) and leaves
  one `Online (boot #N)` line in that device's conversation, written once the device's first encrypted
  heartbeat after the restart shows the new count. A copy of an old heartbeat played back by someone in
  range ends nothing and writes nothing. (The separate boot notice frame of earlier builds is gone.)
- **Events** `peer_online` / `peer_offline` follow the online state: online when the peer becomes online,
  offline when it stops being online (silent, or only connecting). At most one per peer per 30 s; a
  change that is undone within the 30 s posts nothing, otherwise the state at the end of the 30 s is
  posted. The log line says why (`not heard for 30 s`, `connecting: one-way ...`, `connecting: no session`).
- A paired device keeps its place in the peer table while it is offline. A key renewal (rekey) does
  not make a device connecting.
- Limits: someone in radio range who relays this device's and the other device's encrypted frames
  in real time (without any key) can make a one-way link look two-way; they cannot read or change
  anything, the worst case is a message that goes unanswered. Someone who replays a paired device's
  old group-signed frames can keep it shown as connecting after it was switched off (never online).

### Rooms, tags and group commands
`espnowroomcmd <room> <user> <pass> <command>` and `espnowtagcmd <tag> <user> <pass> <command>` run a command on every device of a room or with a tag. The user and password are an account on the target devices and travel with the command, encrypted for each device.

Room and tags are what each device says about itself, so they do not decide alone who gets that password. This device keeps, for every paired peer, the room and tags **accepted** here, next to what the peer **announces**:

- A room or tag a peer newly announces is **pending**. It is shown and not used. The device prints one line when that happens: `[EVENT][ESPNOW] <name> says it is in room 'Kitchen'; not used for room commands until accepted here: espnowgroupaccept <name>`. A peer that keeps changing its room or tags is reported once a minute: the first change at once, then one line with the number of further changes and what is pending at the end of the minute.
- A room or tag a peer stops announcing is dropped as soon as this device hears of it, without a confirm. A peer that moves from Garage to Kitchen no longer gets Garage commands from that moment and gets Kitchen commands once it is accepted. A peer tells the devices it has a session with when it changes its room or tags; a device that could not hear it then (restarting, out of range) asks for the peer's room and tags by itself when the session with it is up again.
- This device's own room and tags need no acceptance.

```
espnowgroups [json] [name_or_mac]         - Per peer: announced, accepted and pending room and tags
espnowgroupaccept [json] <name_or_mac|all> - Accept what the peer announces right now; the reply says what
espnowgroupdrop [json] <name_or_mac|all>   - Take back what was accepted for the peer
```
All three need admin. A peer is named by the name it was paired under on this device, or by its MAC address. When two paired devices have the same name, the lists and notices call them by their MAC address and the three commands refuse the name. Example (replies indented):
```
espnowgroups
    Fridge (AA:BB:CC:DD:EE:02)
      announced: room 'Kitchen', tag 'cold'
      accepted:  nothing
      pending:   room 'Kitchen', tag 'cold'
espnowgroupaccept Fridge
    Fridge (AA:BB:CC:DD:EE:02): accepted room 'Kitchen', tag 'cold'
espnowroomcmd Kitchen admin <pass> status
      -> Fridge (AA:BB:CC:DD:EE:02)
    Sent 'status' to 1 device(s) in Kitchen
```
A group command says how many devices it left out: `Skipped 1 device(s) whose room is pending (announced, not accepted here): Lamp. Accept with 'espnowgroupaccept <name_or_mac|all>'`. `espnowtagcmd` takes one tag; a list such as `light,door` is refused, run the command once per tag. Commands sent over MQTT to `room:<name>` or `tag:<name>` follow the same rules.

**JSON acknowledgement.** `espnowremote`, `espnowbrowse`, `espnowfetch`, `espnowroomcmd` and `espnowtagcmd` take `json` as their first word, for example `espnowremote json Lamp admin <pass> status`. The word selects this device's reply and is never sent. Every word after the password belongs to the peer, a `json` among them included. An unquoted first word `json` is always the flag; a device, room or tag named json is written in double quotes (`espnowremote "json" admin <pass> status`), or by its MAC address for a device.

- One device: `{"schema":1,"ok":true,"reqId":N}`, with `"queued":true` while the session with the peer is still opening. Match `reqId` against `espnowmessages json`.
- Room or tag: `{"schema":1,"ok":true,"matched":M,"sent":S,"queued":Q,"skipped":K,"members":[{"mac":"…","reqId":N}]}`. Each member has its own `reqId`; the ids of members the list had no room for follow in `moreReqIds` (`[N,N]`, absent when empty), so every member sent to has its id in one of the two lists.
- Nothing sent: `{"schema":1,"ok":false,"error":"<reason>"}`.

What was accepted is stored on this device and survives a restart. It is cleared for a peer when the peer is unpaired or revoked, and when a different identity key appears at its address. The lists that show a peer's room (`espnowdevices`, `espnowrooms`, `espnowfind`, the web Metadata tab, the OLED and glasses device lists) show the announced room and mark it (`[pending: ...]`, `(not accepted)` or `?`) while it is not accepted; the web Metadata tab has an **Accept** button.

### File Transfer
Files can be transferred between paired devices via the web UI, the CLI (`espnowsendfile` for any file, `imagesend` for photos) or the OLED file browser's Send. Bond mode uses the same transfer for its settings, manifest and schema.

Both commands have two forms:

| Form | Reaches | Size limit |
|---|---|---|
| `espnowsendfile <name_or_mac> <target-user> <target-pass> "<filepath>"`<br>`imagesend <device> <target-user> <target-pass> "<path>"` | any device in the mesh | 1 MB of pushed files per sender |
| `espnowsendfile <name_or_mac> "<filepath>"`<br>`imagesend <device> "<path>"` (no login) | only your bond partner (and a device that asked for the file) | 4 MB |

The login is an account on the **receiving** device, like `espnowfetch`: any account there except a guest. The receiver checks it with the same lockout as remote commands, and keeps at most 1 MB of pushed files from one sender (a file over 1 MB, or one that would take that sender's inbox over 1 MB, is refused with `too_large`; delete files from `/espnow/received/<sender>/` to make room). It takes one file at a time from each sender. A file sent without a login is taken only when the receiver asked for it (`espnowfetch`, the bond Files page; a device answering an `espnowfetch` sends this form) or comes from its bond partner; `espnowfetch` has no 1 MB limit.

The web device card's **Send File** has username and password fields for the receiver: fill in both for the login form, or leave both empty to send to your bond partner. The OLED file browser's Send now asks for the receiver's login.

A send waits for the receiver's answer and ends in one of three words:

| Word | Meaning |
|---|---|
| Stored | the receiver checked the whole file (CRC32) and renamed it into its inbox, `/espnow/received/<sender>/` |
| Error: ... not stored | the receiver refused it or could not store it; the reason follows: `no_slot` (four transfers already running, or another file from this sender still arriving), `too_large` (over 4 MB, a pushed file over the 1 MB limit, or a name too long), `refused` (no login, or a login the receiver refused), `incomplete` (chunks lost), `crc_mismatch`, `io_error` (no room on flash, or the write failed), `timeout` (no answer to the start) |
| Unknown | every part went out but no answer came within 10 s (the receiver went off, or its answer was lost): look in its inbox before sending again |

The send stops at once when the receiver refuses the start, and within one chunk when it cancels a
transfer in the middle (a lost chunk on a large file). File names go whole or not at all: a name over 96
bytes, or over the 63 bytes a device's own storage takes, is refused (`too_large`), never shortened.
A received file is announced on the receiver with "Received file: <name>" in that device's conversation;
the sender's conversation shows "File stored: <name>" once the receiver said so.

### File catch-up (device)
A build with `ENABLE_ESPNOW_SEND` (the portable) offers its logs to the masters named on it
(`espnowmasterfingerprint`, `espnowbackupfingerprint`), which pull them over ESP-NOW when the device
is back in range: sensor captures, `events.log`, `battery.csv`, health files sealed at rest,
`errors.log` and `crash-history.log`, the system log and saved transcripts, at most 32 files. The
system log, transcripts, `events.log` and any sensor capture that is not a plain sensor CSV (GPS
columns, TEXT or TRACK captures) are sealed on send with the capture key; health files go only when
sealed at rest. Nothing else is offered (no login logs, command audit, QuickNotes, keys). Only a
named master whose firmware collects may read, by its key; no password travels. A byte counts as
delivered once one named master stored it.
```
espnowcatchup [json] [from <n>]   - The files offered, how far a master took each, the last request (admin)
espnowcatchupserve [on|off]       - Serve file catch-up to the named masters (default on) (admin)
```

### Collector
A mesh master or backup master built with `ENABLE_ESPNOW_COLLECT` (the home node) pulls the files of
each device that names it onto its SD card under `/sd/collect/<mac12>/files/` (an `index.json` in
UTC and segment files named from ids), when the device's session comes back, every 15 minutes,
after it starts or a card is put in, and on `collectnow`. It pulls only with a writable card and a
set clock, one device at a time, and keeps live traffic first. What the other master already has
is skipped and shown as "at the other master"; bytes the device dropped before they were fetched are
shown as gaps with their reason.
```
collectstatus [json] [<device>] [from <n>]  - Each device: fetching, up to date, waiting and why; one device: its files (admin)
collectnow <device> [full]        - Pull a device now; full also fetches what the other master has (admin)
collect [on|off]                  - Pull on its own (default on); no argument shows why it is not pulling (admin)
collectrate [<5..100>]            - Frames per second the hub asks for (default 40) (admin)
collectquota [<64..65535>]        - Card space per device in MB (default 2048) (super admin)
```

---

## Automations

Automations are scheduled or conditional command sequences stored on the device. They run locally - no internet required.

### Syntax
```
NAME: <name>
SCHEDULE: <time_or_interval>
IF <condition> THEN <command>; <command>
```

### Schedule formats
- `TIME=HH:MM` - run at a specific time daily
- `INTERVAL=Xs` / `Xm` / `Xh` - repeat every N seconds/minutes/hours
- `BOOT` - run once on startup
- `EVENT` - run when a system event occurs (see Event triggers below)

On the night daylight time starts, a time of day in the skipped hour (02:30 in New York) runs one hour later on the clock, at 03:30.
On the night it ends, a time of day in the repeated hour (01:30) runs once, at its second occurrence, in standard time.

### Event triggers
Automations can fire the moment something happens on the device instead of
polling on a clock. An event trigger names an event kind (`on=`) and an
optional `match=` filter; the automation fires within about one main-loop pass
of the event (milliseconds, not the next interval tick).

```
automation add name=greet type=event on=peer_online match=BACKDOOR commands="espnowsend BACKDOOR hello" enabled=1
automation add name=lowbatt type=event on=battery_low commands="ledcolor red" enabled=1
```

On the web Automations page pick trigger type **On Event**, choose the kind,
and optionally set a match. Event triggers work as any of the up-to-4 triggers
on an automation, alongside time/interval/boot triggers, and the optional
"fire when" condition still gates the run.

`match` is a case-insensitive substring test against the event's subject
(who/what: peer name, sensor name, username, setting key), its detail
(MAC address, text preview, filename, value), OR its by-who identity (the
user/device that caused it). Empty or `*` fires on every event of that kind.
So `on=setting_changed match=hub` fires only when user `hub` changes a
setting, regardless of which setting it was.

| Kind | Fires when | subject / detail |
|---|---|---|
| `peer_online` / `peer_offline` | mesh peer becomes online (heard, two-way, session up) / stops being online (silent for 30 s, or only connecting); at most one per peer per 30 s | peer name / MAC |
| `peer_paired` | a peer is saved as paired (`espnowpairsecure`, or an accepted `espnowpairrequest`); pairing mode only discovers; it does not pair by itself | peer name / MAC |
| `text_rx` | ESP-NOW text message received | sender / text preview |
| `file_rx` | ESP-NOW file received (not the bond's own sync files: the partner's settings, manifest, schema and automation list) | sender / filename |
| `bond_online` / `bond_offline` | bonded peer session up / heartbeat timeout, or the peer answered that it has no bond with this device | peer name / MAC |
| `bond_reject` | unpaired device probed the bond channel (30s cooldown) | MAC / count |
| `espnow_on` / `espnow_off` | ESP-NOW radio started / stopped | - |
| `pair_window_open` / `pair_window_closed` | pairing mode opened / closed | seconds / - |
| `mesh_promoted` / `mesh_demoted` | backup-master failover / master returned | device name / reason |
| `remote_cmd_rx` | an authenticated remote command ran on THIS device (mesh or MQTT) | sender / command |
| `wifi_connected` / `wifi_disconnected` | WiFi got IP / dropped | IP / - |
| `wifi_connect_failed` | all connect attempts to a network failed; shown in the notification centre, and as a toast at most once in 10 minutes | SSID / attempts |
| `wifi_net_added` / `wifi_net_removed` | saved WiFi network added / removed | SSID |
| `mqtt_connected` / `mqtt_disconnected` | broker link up / lost (once per transition) | broker / seconds up |
| `ble_connected` / `ble_disconnected` | companion BLE device connected / dropped | device type / MAC |
| `g2_connected` / `g2_disconnected` | glasses link up / temple dropped (`g2_disconnected` is shown in the notification centre, and as a toast at most once in 30 s) | sides / side |
| `g2_plugin_alive` / `g2_plugin_silent` | the temple's app plugin answering / not answering renderer heartbeats (app idle or set down; not a wear sensor). RIGHT temple only: on stock firmware LEFT is silent by design (it sends only mic audio and acks) | side |
| `ring_connected` / `ring_disconnected` | R1 ring GATT up (after setup) / link lost (notifications off until an admin sets the kind to `all` or `admin` with `notifydevicekind`; then the notification centre, and a toast at most once in 30 s) | name / MAC |
| `ring_worn` / `ring_not_worn` | R1 on / off finger (wearStatus edge) (notifications off by default; when on, the notification centre only) | name |
| `time_synced` | clock first became valid (NTP or RTC) | ntp\|rtc / time |
| `login_ok` / `login_fail` | login on any transport (web, serial, OLED, BLE, MQTT, ESP-NOW) | username / transport |
| `usb_on` / `usb_off` | USB power plugged / unplugged (30s debounce) | - |
| `battery_low` / `battery_critical` | battery crossed threshold (30s debounce) | percent |
| `charging_started` / `charging_stopped` | actually charging vs merely USB-powered | percent |
| `power_save_enter` / `power_save_exit` | display power-save engaged / woke | idle minutes / - |
| `sd_mounted` / `sd_unmounted` | SD card mounted / unmounted | free MB / - |
| `sd_write_failed` | SD went unwritable (once per episode); shown in the notification centre, and as a toast at most once a minute | hint |
| `fs_low_space` | flash below the log reserve (once per low episode); shown in the notification centre and as a toast | free bytes |
| `heap_low` | internal RAM free under 25 KB or its largest block under 16 KB (once per low spell, at most once a minute); shown in the notification centre, and as a toast at most once in 10 minutes | free bytes / `largest <bytes>` |
| `https_start_failed` | HTTPS is on but could not start, so the web UI is off (tried again at each Wi-Fi join); shown in the notification centre, and as a toast at most once in 10 minutes | `https` / reason: `no_filesystem`, `cert_missing`, `cert_mismatch`, `ssl_start_failed` |
| `setting_changed` | a setting was saved (debug settings included) | the setting's command name (e.g. `bleautostart`) / value |
| `settings_save_failed` | settings.json write failed; shown in the notification centre, and as a toast at most once a minute | stage / file |
| `sensor_started` / `sensor_stopped` | sensor came up / stopped (includes Camera) | sensor name |
| `sensor_start_failed` | sensor failed to start | sensor name |
| `sensor_fault` | sensor auto-disabled after repeated I2C errors; shown in the notification centre, and as a toast at most once a minute | sensor name / errors |
| `sensor_unresponsive` / `sensor_recovered` | a sensor that answered since boot stopped responding / answered again (once per outage) | sensor name / address, bus, nack\|timeout |
| `presence_detected` / `presence_cleared` | IR presence trip / cleared (held ~2s) | value |
| `gesture` | APDS swipe detected | UP\|DOWN\|LEFT\|RIGHT |
| `imu_shake` / `imu_tap` / `imu_freefall` | device shaken / knocked / dropped | intensity |
| `imu_orientation` | stable orientation change (held for 3 readings and at least 200 ms) | new / previous |
| `gps_fix` / `gps_lost` | fix acquired / lost (lost held 10s) | sats / lat,lon |
| `button` | gamepad or encoder button PRESS (releases not posted) | button name |
| `fm_rds_station` | RDS station name identified | name / frequency |
| `ei_detected` / `ei_lost` | camera-AI object confirmed (3 frames) / gone (2s) | label / confidence |
| `photo_saved` / `video_saved` / `mic_saved` | media file finished writing | filename |
| `llm_gen_done` / `llm_model_loaded` | generation finished / model ready | reason\|model / stats |
| `file_deleted` | a file was deleted | filename / path |
| `voice_wake` / `voice_command` | wake word / successful voice command | - / command |
| `user_request` / `user_added` / `user_approved` / `user_deleted` | account lifecycle | username |
| `password_changed` | password rotated | username / self\|admin-reset |
| `g2_long_press` / `g2_long_release` | ring/temple hold pressed / released on a HardwareOne lens page | ring\|left\|right\|unknown / press: consumer, `ignored:<reason>` or `refused:<reason>`; release: `<ms>ms` |
| `note_started` / `note_saved` / `note_failed` | a QuickNote began / was saved / was not saved (never the note text) | hold\|lens\|cli\|web (failed: reason) / started: local\|pi; saved: `<words>w <ms>ms` |

Run `events` in the CLI to watch the register live (last 48 events, newest
first, each tagged with who caused it, e.g. `by web:hub`) - handy for finding
the exact subject text to match on. Events are also the notification
pipeline: kinds like WiFi, battery, login, and mesh changes render as OLED
banners, web toasts, and entries in the OLED notification center
automatically.

Security note: mesh peer names come from peer metadata, which is not
authenticated - a device in radio range that knows your mesh setup can
influence names and presence. If that matters for a rule, match on the MAC
address (the event detail) instead of the name, and prefer `bond_*` events
(authenticated + encrypted channel) for anything sensitive.

### Conditions
An automation can carry an optional "fire when" condition that gates whether it runs, and command lists can branch with `IF <expr> THEN <command> [ELSE <command>]`. Each condition is a single `<variable> <operator> <value>` test.
```
IF TEMP>75 THEN ledcolor red
IF BATTERY<20 THEN ledcolor red
IF HEAP<40 THEN PRINT low memory
IF WIFI=CONNECTED THEN PRINT online
IF DAY=SAT THEN ledbrightness 30
IF HOUR>=22 THEN oleddim
IF TAGS CONTAINS outdoor THEN PRINT Outdoor device
IF IMU_POSE=FACE-DOWN THEN ledcolor encoder red
IF IMU_TILT>30 THEN PRINT tilted
IF IMU_TAP_AGE<5 THEN ledcolor encoder green
```

Numeric variables compare with `>`, `<`, `=`, `>=`, `<=`, `!=`. String/enum variables compare with `=`, `!=`, `CONTAINS`. Values are case-insensitive.

| Category | Variables | Type | Notes |
|---|---|---|---|
| Sensors | `TEMP` `DISTANCE` `LIGHT` | numeric | thermal C / ToF cm / ambient light |
| Sensors | `MOTION` | enum | `DETECTED` / `NONE`, from the STHS34PF80 presence sensor's motion flag |
| Sensors | `IMU_PITCH` `IMU_ROLL` `IMU_TILT` | numeric | the motion sensor's tilt, degrees (after the mounting correction); `IMU_TILT` is the larger of the two, without its sign |
| Sensors | `IMU_POSE` | enum | `FACE-UP` `FACE-DOWN` `PORTRAIT` `PORTRAIT-INV` `LANDSCAPE-R` `LANDSCAPE-L`: the pose the last `imu_orientation` event announced (held for 3 readings and at least 200 ms); `IMU_POSE=FACE-DOWN` is "flipped over" |
| Sensors | `IMU_TAP_AGE` | numeric | seconds since the last tap or knock, for an hour after it; false before the first tap after `openimu` and once the tap is more than an hour old |
| Time | `TIME` | enum | `MORNING` `AFTERNOON` `EVENING` `NIGHT`; false until the clock holds a real date |
| Time | `HOUR` | numeric | local hour, 0-23; false until the clock holds a real date |
| Time | `DAY` | enum | `SUN` `MON` `TUE` `WED` `THU` `FRI` `SAT`; false until the clock holds a real date |
| Time | `NTP` | enum | `SYNCED` / `NONE` (clock holds a real date) |
| System | `BATTERY` | numeric | charge estimate; ADC values are approximate, unavailable/stale readings do not satisfy the condition |
| System | `HEAP` `PSRAM` `FSFREE` | numeric | free internal DRAM / PSRAM / storage, in KB |
| System | `UPTIME` | numeric | minutes since boot |
| System | `CHIPTEMP` | numeric | SoC temperature, C; the condition is false when the chip has no reading |
| Network | `WIFI` `BLE` | enum | `CONNECTED` / `NONE` |
| Network | `RSSI` | numeric | WiFi signal, dBm (negative; only while connected) |
| Network | `PEERS` | numeric | paired ESP-NOW peers that are online: heard within 30 s, proven two-way and an encrypted session up (a peer heard one way only, or with no session yet, is connecting and not counted) |
| Location | `GPS` | enum | `FIX` / `NOFIX` |
| Location | `SPEED` `SATS` | numeric | GPS ground speed (knots) / satellites in view |
| Location | `WP_DIST:<name>` | numeric | meters from current GPS fix to a named map waypoint (case-insensitive name; fail-closed if no fix, maps off, or waypoint missing) |
| AI | `LLM` | enum | `READY` / `BUSY` / `NONE` |
| Mesh/Bond | `ESPNOW` | enum | `ACTIVE` / `NONE` (radio stack up) |
| Mesh/Bond | `BOND_MODE` `BOND_PAIRED` `BOND_ONLINE` `BOND_SYNCED` | enum | bond config + link state |
| Mesh/Bond | `BOND_ROLE` | enum | `MASTER` / `WORKER` |
| Mesh/Bond | `PAIRMODE` | enum | `ACTIVE` / `NONE` (WPS pairing window open) |
| Mesh/Bond | `BOND_RSSI` | numeric | bond link RSSI, dBm (only while online) |
| Mesh/Bond | `BOND_PEER_HEAP` `BOND_PEER_UPTIME` | numeric | bonded peer free internal (byte-addressable) RAM (KB) / uptime (min) |
| Mesh/Bond | `PAIRMODE_SECS` `PEERSKNOWN` `STALESTPEERAGE` | numeric | pairing seconds left / known peers / oldest peer heartbeat age (s) |
| ESP-NOW | `ROOM` `ZONE` `TAGS` | string | THIS device's metadata (`gSettings.espnowRoom/Zone/Tags`); `NONE` if unset |

A variable whose subsystem is disabled or absent evaluates to false, so the condition simply never matches.

The `IMU_` variables need the motion sensor open (`openimu`, or `imuautostart on`) and a current
reading; until then they are false, and they turn false again when the sensor stops delivering
readings (older than two `imudevicepollms` periods and a second). They are states, checked when the automation's trigger is due: to act
the moment the device is tapped or turned over, use the `imu_tap` and `imu_orientation` event
triggers (`type=event on=imu_orientation match=face-down`). There is no compass-heading variable
yet.

Example - leave-home radio power save (create a map waypoint named `Home` first; keep GPS on and that map loaded):

```
IF WP_DIST:Home > 200 THEN closewifi
```

Pair with an Interval trigger (e.g. every 60s) as the Fire when gate, and a companion automation (or ELSE IF) with a lower threshold such as `WP_DIST:Home < 150` that runs `openwifi` / `openespnow` so the radios come back near home without chattering at the boundary.

### PRINT command
```
PRINT <message>
```
Sends a message to all output channels (serial, web, OLED).

### CLI commands
```
automation list              - List all automations
automation add <json>        - Add a new automation
automation delete <name>     - Delete automation by name
automation run <name>        - Run automation immediately
automation enable <name>     - Enable automation
automation disable <name>    - Disable automation
events                       - Show recent system events (for event triggers)
```

---

## MQTT

Requires `ENABLE_MQTT=1`. Connects to a broker (e.g., Home Assistant Mosquitto) and publishes sensor data and device state.

Configure via the **MQTT** tab in the web UI, or via CLI (single words; there is
no `mqtt` command with subcommands - the full list is in the
[mqtt command section](#command-reference) below):
```
mqtthost [hostname|ip]       - Set broker host name or IP (no mqtt://, no port; IPv6 in [brackets])
mqttport [port]              - Set broker port (default 1883)
mqttuser [user|clear]        - Set MQTT username
mqttpassword [pass|clear]    - Set MQTT password
mqttbasetopic [topic|auto]   - Set topic prefix
openmqtt                     - Connect to broker
closemqtt                    - Disconnect
mqttstatus                   - Show connection status
```

### What is published

The device publishes one JSON state document to `<base>/state` every `mqttpublishintervalms`, and
Home Assistant discovery configs under the discovery prefix when it connects. The state document has
`timestamp` (uptime in ms), `time` (UTC, `YYYY-MM-DDTHH:MM:SSZ`, only while the clock is set),
`deviceName` (the name in use; the fallback `HardwareOne-B2C3` when none is stored) and
`deviceNameSet`, then one section per reading switched on with its `mqttpublish*` setting: `system`
(`uptime`, `heap_free`, `heap_min`, and `psram_free`/`psram_total` on boards with PSRAM), `wifi`,
and the sensor sections `thermal` (min/avg/max), `tof`, `imu`, `presence`, `gps`, `apds`, `rtc` and
`input`, each written by that sensor's own reading builder. `rtc.datetime` is the RTC's reading in UTC with `Z`.
A section that cannot be read as JSON is left out of that publish (with a warning when that
changes); a document that does not fit is not sent.

Home Assistant shows a sensor as unknown while its section is missing or not valid, and GPS
position, altitude and speed also while there is no fix. Units: GPS speed in knots (`kn`, which
Home Assistant converts for display), gyro in rad/s, acceleration in m/s², ToF distance in mm (the
nearest target). The device names its board as model and its firmware as software version. A mesh
peer bridged by the master has neither, shows Last Seen, and appears as `peer-B2C3` when it has no
name.
A bridged peer is available in Home Assistant (`<base>/devices/hardwareone_<MAC>/availability` is
`online`, retained) only while it is online: heard within 30 s, proven two-way and an encrypted
session up. A peer still connecting (one-way or no session yet) and a silent one are `offline`, so its
entities show unavailable; the master refreshes the availability of every known peer each publish
interval, also when the peer sent no new reading. The peer's state document has `system.online`
(`true` only while online) and `system.state` (`online`, `connecting` or `offline`).
Entities an earlier build declared and this one does not (Presence Object Temp, a peer's Uptime and
thermal entities, and the gamepad entities on encoder and touch builds) are removed from Home
Assistant on connect.

### Commands and external sensors

Publish a command envelope `{"user":"<user>","pass":"<password>","cmd":"<command>"}` to
`<base>/command` **without the retain flag**; the reply arrives on `<base>/response`. A command
delivered as retained is never run (the broker would hand it over again at every reconnect), and
the reply is:
```
Retained command refused. Publish commands without retain, and clear the retained copy with an empty retained message to the command topic.
```
A message on `<base>/command` larger than the client buffer is not run either and answers
`Command too large: the message, topic included, must fit in the 4096-byte client buffer.` The
envelope carries the account password, so use TLS to the broker (`mqtttlsmode 2`) and broker access rules
(see [SECURITY.md](../SECURITY.md)).

With `mqttsubscribeexternal 1` and topics in `mqttsubscribetopics`, the device keeps the last value
of up to 32 received topics. When all 32 are taken, a new topic replaces the one updated longest
ago (only a topic that takes a free row posts `mqtt_ext_sensor_new`). Topics and values are kept up
to 127 bytes. `mqttexternalsensors` shows up to 50 bytes of each value and the MQTT page up to 100,
both ending in `...` when the value is longer; `mqttexternalsensors json` gives up to 64 bytes.

---

## Raspberry Pi Co-Processor (CM5)

A Raspberry Pi (Compute Module 5 or Pi 5) can be wired to the ESP32 over a dedicated UART and act as a co-processor. The ESP32 remains the device - same command system, same users and roles, same mesh - and hands the Pi the jobs a microcontroller does badly: speech-to-text, a real LLM, and its own power and thermal management.

The firmware half is this repository. The Pi half is a single Linux daemon, `hw1-ai-service`, that speaks the link, runs the STT and LLM engines, and bridges power/fan control. It lives in its own repository, with its own install guide, architecture notes and deployment paths:

> **https://github.com/CadenGithubB/HardwareOne_RaspPi_CoProcessor**

### What the pair can do

- **Ask the Pi** - the Pi's models appear as an LLM source with a `cm5:` prefix (`llmmodels`, `llmload cm5:<name>`) on the web LLM page, the OLED LLM mode and the lens; answers stream back to whichever surface asked. See [LLM](#llm).
- **"Hey Even" without a phone** - with G2 glasses paired, the wake word opens a native voice session: the device records, streams the audio to the Pi, the Pi transcribes and answers, and the reply lands on the lens. The firmware only accepts a wake while the Pi is logged in over the link *and* its heartbeat says `ready`; otherwise the glasses are told to fall back to their own timeout instead of showing a listening card nobody will answer. `g2evenai status` shows the current exchange and why a wake was declined.
- **Dictation** - speak into any text field. On the OLED, cycle keyboard modes with SELECT until `MIC` (A records, Y deletes, X accepts). On the G2 lens, tap the keyboard's **Mic / Keys** row (see [Text entry](#text-entry)). Speak, the Pi transcribes, and the text lands in the field you were typing in. Each surface drains only its own transcript, so an OLED login or logout can no longer cancel a glasses-owned dictation. Only offered while the microphone, the link and a logged-in Pi are all present - and the daemon must additionally announce `dictate hostready v1` after each login, so a Pi that cannot transcribe is refused up front (`host not present` / `host stale` / `host not ready`) instead of arming a capture nobody will answer. Captures are capped at 30 seconds; the firmware waits up to 90 seconds for the transcript, which covers a cold model load on the Pi. Dictation is compiled in whenever the build has a microphone *and* at least one keyboard surface - an OLED panel **or** G2 glasses - so a glasses-only build (no panel) still gets it.
- **Power and fan** - `cm5 power` (profile, reboot, halt, suspend, timed sleep) and `cm5 fan` (quiet / auto / max with temperature, PWM, RPM and health readback). Every request is a confirmed request/ACK exchange reconciled against the Pi's boot-id, so a lost ACK is completed, never re-executed; an ambiguous outcome fails closed until `cm5 power recover confirm`. Destructive verbs are super-admin and need `confirm` on the same line.
- **Presence** - the daemon sends `cm5 heartbeat` every 5 s (`starting` / `ready` / `busy` / `degraded`); the firmware holds a 15 s lease (75 s while the Pi is busy). `cm5 status` shows the lease, `cm5 capabilities` the protocol version. A stale lease means voice sessions and remote LLM calls are declined rather than left hanging.
- **Clock** - a Pi that knows the time can set the device clock over the link (source `cm5` in clock status). A dark boot adopts it; an already-synced clock is only corrected when the Pi is NTP-synced, the current source is neither manual nor NTP, and the drift is over two minutes.
- **Bulk audio** - `voicefetch "<path>"` streams a finished recording to the Pi as framed binary with a whole-file CRC; `liveaudio` is an opt-in real-time PCM transport for the S3 boards.
- **Link diagnostics** - `cm5 linkhealth [json]` prints the *Pi daemon's own* UART fault tally (garbage, corrupt and stray frames, timeouts, logins, resets, tx/rx line counts, host uptime). The daemon pushes it over the authenticated link, so the numbers that name a link fault are readable from this device's CLI even when the Pi has no network. Counters are parsed by key, so a counter the daemon adds later reaches an existing build without a reflash; a malformed report is rejected whole, because damage is exactly what these counters measure. Diagnostics only - nothing in the firmware reads the stored values back.

### Wiring

The link is a plain 3.3 V UART, separate from the USB console. Pi side: GPIO4 (TXD2) → ESP32 RX, GPIO5 (RXD2) ← ESP32 TX, common ground. Enable the port with `dtoverlay=uart2-pi5` in `/boot/firmware/config.txt` (that is the Pi 5-family overlay name; plain `uart2` is the Pi 4 overlay and does nothing on a CM5); it appears as `/dev/ttyAMA2` and never carries the Linux console or Bluetooth.

| Board | Port | ESP32 TX | ESP32 RX | Default baud | Max baud |
| ----- | ---- | :------: | :------: | -----------: | -------: |
| Seeed XIAO ESP32-S3 (Sense or plain) | `Serial0` | GPIO43 (D6) | GPIO44 (D7) | 2,000,000 | 3,000,000 |
| Unexpected Maker FeatherS3 | `Serial0` | GPIO43 | GPIO44 | 921,600 | 3,000,000 |
| Adafruit Feather ESP32 V2 | `Serial1` | GPIO8 | GPIO7 | 230,400 | 460,800 |
| Adafruit QT Py ESP32 | `Serial1` | GPIO32 | GPIO7 | 230,400 | 230,400 |
| Generic ESP32 | `Serial2` | GPIO32 | GPIO33 | 230,400 | 230,400 |

The pins and ceilings live in each board's block in `System_BuildConfig.h` (`UART_LINK_PORT`, `UART_LINK_TX_PIN`, `UART_LINK_RX_PIN`, `UART_LINK_BAUD_DEFAULT`, `UART_LINK_BAUD_MAX`). Live PCM streaming needs at least 921,600 baud, so it is an ESP32-S3 feature; everything else (commands, LLM answers, dictation text, power/fan) works at 230,400. On the classic ESP32 the UltraSaver power profile keeps the CPU clock up while the link runs above 250 kbaud so the UART does not lose bytes.

### Setting it up

On the device:

1. Create an account for the daemon - it logs in over the link like any other user. The co-processor README currently documents `useradd cm5svc <password> 0 admin`; use the role its release asks for (it is the account the Pi will hold, so keep the password in the daemon's credentials file only).
2. Turn the link on: `uartlink on` (persisted as `uartLinkEnabled`; it is off by default). Optionally `uartlinkbaud <n>` (0 = the board default above). `uartrequireauth` is on by default - leave it on.
3. Check it: `uartlink` prints the link state, the session epoch, the last session event, the CM5 lease (`cm5=… cm5_fresh=… cm5_age_ms=…`), the link number and this build's capability word (`link=1 caps=<hex>`) and the capabilities in use with the logged-in Pi (`common_caps=<hex>`).

On the Pi: follow the install steps in the co-processor repository (overlay, Python venv, `~/.config/hw1-ai-service/credentials`, `config.yaml`, llama.cpp), then run its `probe` command - it connects, logs in, and prints status. Once the daemon is up, `cm5 status` on the device should show a fresh `ready` lease.

Notes:

- The Pi's session is an ordinary named session with its own login epoch; a re-login, `uartrequireauth` flip, or idle timeout fences any in-flight transfer at the next frame boundary. Sign in with the bare `login <user> <password>` (quote a password that contains spaces - unquoted spaces are refused); the targeted `login … serial|display` forms only work once the link session itself is signed in.
- Heartbeats, time pushes, `liveaudio ready` renewals and the power/fan ACK callbacks are handled on the link's control plane - they never enter the command queue, never appear in command history, and never extend a CLI session.
- The daemon cannot open or answer interactive prompts (help, confirm, the setup wizard); those belong to a human session.
- The link is framed (link 1): the daemon sends each command as `@<id> <command>` and the device answers `@<id> ok <len>` or `@<id> err <code> <len>`, then the reply's `<len>` bytes and a newline, so a late reply is never taken for the next command's and the verdict is the device's own, not a guess from the text. `<code>` is one of `failed`, `bad_request`, `unknown_command`, `denied`, `auth_required`, `auth_failed`, `locked_out`, `link_too_old`, `unavailable`; the body is the human text.
- At login each side announces its link number and capability word: the daemon sends `login <user> <password> link=1 caps=<hex>` and the device answers `OK: logged in as <user> link=1 caps=<hex>` (`versions` shows the number as `UART link protocol`). Each side accepts a peer with an equal or higher number and refuses a lower one with a plain reason, and both use only the capabilities both announce: `1` power, `2` fan, `4` LLM, `8` dictation, `10` EvenAI (hex bits). An event the Pi did not announce is not sent. Typing at the link by hand still works: a line without `@<id> ` gets the plain reply, and a hand-typed `login <user> <password>` may leave the words out.
- Device events (EVT frames) all read `<name> <ver> <id>` followed by the event's own fields, for example `evenai_wake 1 <id>`, `dictate_request 1 <id> <path>`, `mic_autostop 1 - <path>` (`-` when the event belongs to no request). A reader skips event names and fields it does not know.

### Commands

```
uartlink [status|on|off]            - UART host link on/off; status shows session, CM5 lease, link=1 caps
uartlinkbaud <0|9600-max>           - baud (0 = board default); persisted
uartrequireauth <0|1>               - require login on the link (super admin; default 1)
cm5 [status|capabilities]           - presence lease / protocol (cm5-presence-v1)
cm5 linkhealth [json]               - the Pi daemon's UART fault tally (diagnostics only)
cm5 power [show|status|profile <eco|balanced|performance|auto>]
cm5 power reboot|halt|suspend confirm
cm5 power sleep_for <1..1440> confirm
cm5 power recover confirm           - clear a fail-closed uncertain transition
cm5 fan [show|status|quiet|auto|max]
llmmodels / llmload cm5:<name>      - the Pi's models carry a cm5: prefix (see LLM)
dictate status|result|fail          - UART-only; not a CLI command. See below
voicefetch "<path>"                 - stream a recording to the Pi (paths under /recordings)
liveaudio status|capabilities       - live PCM transport (S3 boards, >= 921600 baud)
g2evenai status|capabilities        - native "Hey Even" exchange and host-gate state
```

> `dictate` is **not** in the command registry - it does not appear in `help`,
> and typing it at a serial or web CLI gets you nothing. The verb is claimed
> directly on the authenticated UART control plane, so only a logged-in Pi
> session can use it. Daemons keep sending the same `dictate result` / `dictate
> fail` lines, but must now send `dictate hostready v1` after each login before
> the firmware will arm a capture.

---

## LLM

Requires `ENABLE_LLM_BACKEND=1` plus at least one answer source: `ENABLE_LLM_SOURCE_ONBOARD` (a tiny transformer running on this chip; needs PSRAM) and/or `ENABLE_LLM_SOURCE_CM5` (answers from the [Raspberry Pi co-processor](#raspberry-pi-co-processor-cm5) over the UART link). Every surface - web page, OLED mode, lens viewer, `llm*` commands - talks to whichever source holds the current model; models are addressed by `<source>:<name>` ids such as `onboard:model.bin` or `cm5:Qwen3-1.7B-Q4_0.gguf` (a bare filename still resolves).

### Model files (on-board source)

Place LLM1-format model files (produced by `esp32-llm-converter`) in one of two locations:

- **LittleFS (internal flash):** `/system/llm/model.bin` - default path, loaded automatically
- **SD card:** `/sd/models/llm/<filename>.bin` - useful for swapping models without reflashing

`llmload` with no arguments loads the configured default model (`llmDefaultModel`, initially `/system/llm/model.bin`). Use `llmmodels` to list every available model across LittleFS, SD and the Pi; `llmmodels json` returns them as objects with `id`, `backend`, `storage` and `available`.

### Memory (on-board source)

Models and KV cache are allocated in PSRAM. The firmware automatically reduces the context window to fit available PSRAM (auto-fit). A 400 KB reserve is kept free for the rest of the system. Run `llmstatus` to see current PSRAM usage after loading.

### Web UI

The **LLM** tab provides a chat interface. Select a model from the dropdown (Pi models are tagged `[cm5]`, SD-card models `[SD]`; unavailable ones are listed but disabled), click **Load**, then type a prompt and click **Ask**. A **Do:** button appears only when the loaded model declares command-mode support. Adjustable settings: temperature, sentence limit, and repetition penalty. The page shows a measured load bar while a Pi model loads and reports `[connection lost]` if the device stops answering.

### On the lens

**Apps -> LLM** opens a submenu rather than dropping straight into the viewer:

| Row | Does |
| --- | ---- |
| **Open chat** | The read-only streaming answer viewer |
| **Ask (Mic / Keys)** | New in v0.99.92 - a free-text or spoken turn, typed on the shared [arrow-pad keyboard](#text-entry) or dictated from its Mic row |
| **Ask (guided)** | The drill-down prompt picker. Hidden when the loaded model publishes no menu |
| **Re-run last** | Retry the previous turn |
| **Select Model** | Unload, or pick a model; the row label shows the loaded model's filename |

**Re-run last** follows the surface the question came from: a keyboard or mic
turn is retried through the chat path, and only a guided turn is re-asked as a
plain guided turn.

### Generation modes

The model supports two generation modes triggered by how the prompt ends:

- **Normal mode** - generates a natural-language response, stopping after the configured sentence limit.
- **Do: mode** - when the prompt ends with the `Do:` token, the model outputs a CLI command instead of prose. Used internally by the automation and web UI to translate natural-language requests into executable commands. Only an on-board model whose header declares command-mode capability gets this mode; other models (and the Pi source) refuse `Do:` rather than guess.

### CLI commands

```
llmstatus                 - Show LLM state, active source/model, and (on-board) PSRAM usage
llmload [id|name|path]    - Load a model: onboard:model.bin, cm5:<name>, a bare filename, or a path
llmunload                 - Unload the model (frees PSRAM for the on-board source)
llmmodels [json]          - List models across LittleFS, SD and the Pi
llmgenerate <prompt>      - Generate text (synchronous; on a CM5-only build use the json form)
llmresult json            - Poll a streaming answer; returns a `next` cursor
llmstop                   - Stop in-progress generation
```

---

## Debug Flags

Debug output is controlled by named flags. Each flag can be enabled persistently (saved to flash) or temporarily (runtime only, cleared on reboot).

```
debug<flagname> 1            - Enable (persistent)
debug<flagname> 1 temp       - Enable (runtime only)
debug<flagname> 0            - Disable
```

Available debug modules (type `help debug` on device for full list):

| Command | Controls |
| ------- | -------- |
| `debughttp` | HTTP request/response logging |
| `debugwifi` | WiFi connection events |
| `debugespnowcore` | custom ESP-NOW v1 frame layer |
| `debugespnowmesh` | Mesh peer management |
| `debugespnowrouter` | Message routing |
| `debugespnowstream` | Stream output |
| `debugespnowmetadata` | Metadata REQ/RESP/PUSH pipeline |
| `debugmqtt` | MQTT publish/subscribe |
| `debugautomations` | Automation scheduling and execution |
| `debuggps` | GPS NMEA parsing and fix events |
| `debugrtc` | RTC reads/writes and drift |
| `debugimu` | IMU polling, calibration, motion events |
| `debugthermal` | Thermal sensor frames and events |
| `debugtof` | Time-of-flight ranging |
| `debugapds` | APDS gesture/proximity/colour |
| `debuginput` | Input device events (gamepad, encoder, wheel, touch) |
| `debugpresence` | Presence sensor activity |
| `debugstorage` | Filesystem read/write |
| `debugcli` | Command execution flow |
| `debugauth` | Authentication events |
| `debugperformance` | Timing and performance metrics |
| `debugsystem` | System events |
| `debugusers` | User management |
| `debugllm` | LLM general (parent flag) |
| `debugllmload` | Model load, header validation, weight mapping |
| `debugllmtokenizer` | Tokenizer BPE encode/decode |
| `debugllmforward` | Transformer forward pass (verbose - use sparingly) |
| `debugllmgenerate` | Generation loop, sampling, throughput |
| `debugllmmemory` | PSRAM estimates, context cap, allocations |
| `debugg2events` | G2 list/text/system events and ring/temple holds (`debugg2` includes them) |

### Boot debug file

Every boot runs with all debug output on, from the start of boot (right after
the Arduino core starts, before the P4X-EYE's radio companion comes up) until
boot finishes: every debug flag and sub-flag, every debug check in the code, the
log level at `debug` (the DEBUG, INFO and WARN lines included, whatever
`loglevel` is saved), and every ESP-IDF tag at the build's own level (the
firmware's quieting of tags, `esplog` included, waits until boot finishes).
The saved settings are not changed and apply again once boot has finished
(the defaults on a first boot). Every line of the boot - debug lines, command
and system output, system events and ESP-IDF lines - goes into a buffer; a
line your saved settings would show still appears on the console and in the
normal logs as usual, the rest only in the buffer, so the console looks as it
always does.

When boot finishes the buffer is saved as `boot-debug-1.log`: on the SD card
in `/sd/system/sys_logs/` when a writable card is in (the two boots before it
move to `boot-debug-2.log` and `boot-debug-3.log`; like every log on the card
it is sealed with the device key, see Logs on the SD card), otherwise on flash in
`/system/sys_logs/` (only the newest boot is kept there). The buffer is 256 KB
in PSRAM (4 KB of internal memory on a board without PSRAM, freed after the
save; such a board also leaves the ESP-IDF tags at their saved levels). A
boot that writes more keeps the start of the boot and its newest lines, with
a `[GAP]` line between them saying how many lines and bytes were dropped.

The file starts with `#` lines: the boot number and reset reason, the uptime at
the start and end of the capture, the lines and bytes in all (the dropped ones
included), kept and dropped, and the wall-clock time spent in the capture path
(formatting and copying; the work of building each forced line's values is not
included). Read it as an administrator with `fileview "<path>"`, which pages a
file of any size, or in the web file browser. `bootdebug` shows the setting and
where this boot's file went; `system-events.log` records each save (size and
time taken).

`bootdebug off` turns the capture off (saved; from the next boot): nothing is
forced or captured and no buffer is taken, the fastest boot. `bootdebug on`
turns it back on. The setting is also under Debug settings on the web and
OLED settings screens (Boot debug file).

---

## Command Reference

> **This section is a curated tour of the commands you reach for most - it is
> not the complete list.** For every command your build actually registers, see
> **[COMMAND_REFERENCE.md](COMMAND_REFERENCE.md)** - it is generated directly
> from the `CommandEntry` tables, so it reflects the build flags that were set
> when it was produced. Regenerate it for your own configuration with
> `python3 tools/command_registry.py reference`; the command and module counts
> move with your flags, which is why they are not repeated here.

Type `help` on the device to enter the interactive help system. Type a module
name to see its commands, or use `help <module>` directly. Longer module lists
are paged before they enter any serial, web, or other display buffer:
`help <module> p<N>` opens page *N* (`help espnow p2`, for example). While an
interactive module page is open, type `next`, `prev`, or `p<N>` to move between
its pages. `back` returns from a module page to the main help menu, and `exit`
leaves help. Type `help all` to include disconnected sensors.

Two things about lookup that explain most surprises:

- Matching is **case-insensitive**, so `MQTTHOST` and `mqtthost` are the same command. Every command is registered in lower case without separators (`mqtthost`, `httpautostart`); a family of sub-commands puts a space between its words (`phone pair new`, `ring panel feed`).
- Lookup is **longest-prefix**, so `automation list` resolves to the `automation` dispatcher with `list` as an argument rather than needing its own entry. This is why some features appear as one command with subcommands and others as a family of single words.

A command that cannot do what it was asked answers `Error: <reason>. <next step>.`, and the web
API, automations and the displays count it as failed. That includes stopping something that is
not running and starting something that is already running: `closehttp` with no server answers
`Error: HTTP server is not running. Start it with 'openhttp'.`, and `openhttp` while the server
runs answers `Error: HTTP server is already running. Stop it first with 'closehttp' to restart it.`

<details>
<summary><strong>core - System commands</strong></summary>

```
status                          - Show system status (WiFi, FS, memory)
versions                        - Firmware version and every version a separate part must match
uptime                          - Show device uptime
time                            - Show the device's local time, its source and the uptime
timeset <YYYY-MM-DD HH:MM:SS> [utc|local]
                                - Set the clock by hand: local time unless utc follows
                                  (or a unix timestamp, which is UTC); NTP replaces it later
reboot                          - Restart the device
ramflush                        - Reboot to reclaim RAM, restoring the features running right now
factoryreset [all]              - Wipe user accounts and reboot into the setup wizard (super admin);
                                  all: also erase every stored setting, credential and file (serial only)
deepsleep                       - Power off via deep sleep (no wake source - reset button to wake)
bootcount [reset|json]          - Boot count (NVS), crash count, last reset reason
clear                           - Clear CLI history
broadcast <message>             - Send message to all users (admin)
wait <ms>                       - Delay execution for N milliseconds
lightsleep [seconds]            - Enter ESP32 light sleep (default 20s)
temperature                     - Read ESP32 internal temperature
voltage                         - Read supply voltage
cpufreq                         - Get/set CPU frequency
memsample                       - Memory snapshot with component breakdown
memreport                       - Comprehensive memory report (Task Manager style)
perftop                         - Live perf snapshot: loop laps/s, per-section timing, worst stalls, per-task CPU%
taskstats                       - Detailed FreeRTOS task statistics
events                          - Recent system events (drives automation event triggers)
pendinglist                     - List pending user account requests
```
</details>

<details>
<summary><strong>wifi - Network management</strong></summary>

```
openwifi [ssid]                 - Connect to WiFi (optional SSID override)
closewifi                       - Disconnect from WiFi
wifistatus                      - Show current connection info
wifiscan                        - Scan for nearby access points
wifilist                        - List saved networks
wifiadd <ssid> <pass> [priority] [hidden]  - Add/save a WiFi network
wifirm <ssid>                   - Remove a saved network
wifipromote <ssid>              - Promote network to top priority
ntpsync                         - Sync time from NTP server
openhttp                        - Start the web server (HTTPS + port 80 redirect when httpsenabled is 1)
closehttp                       - Stop web server
httpstatus                      - Show web server status and IP
certinfo                        - Show HTTPS certificate details
certgen [rsa]                   - Generate a new self-signed certificate (default: ECDSA P-256)
```

With auto-reconnect on (`wifiautoreconnect`, the default), a lost connection is
first retried on the same network. If the device is still offline 60 seconds
later and two or more networks are saved, it tries all saved networks, as
`openwifi` does, and repeats that after 60 s, 120 s and then every 5 minutes
until one answers. So a device carried to another saved network comes back online by
itself. `wifidisconnect`, `closewifi` and `wifiautoreconnect 0` stop it. A device that
found no network at boot is not retried: run `openwifi`.
</details>

<details>
<summary><strong>espnow - ESP-NOW mesh</strong></summary>

```
openespnow                      - Initialize ESP-NOW
closeespnow                     - Deinitialize ESP-NOW and free resources
espnowstatus                    - Show ESP-NOW status and configuration
espnowstats                     - Show message/error counters (RX Length Drops: frames shorter than their type allows; RX Plaintext Drops, RX ACKs Refused, TX ACKs Dropped)
espnowlist                      - List all paired peers
espnowpairrequest <mac_or_name> - Ask a discovered device to pair (it accepts)
espnowunpair <name_or_mac>      - Remove a paired peer
espnowrevoke <name_or_mac>      - Unpair and refuse a device (lost or stolen), then change the passphrase
espnowunrevoke <name|mac|keyId> - Lift a revoke ('--all' lifts every one)
espnowrevoked [json]            - List revoked devices and the keys stored here
espnowsend <name_or_mac> <msg>  - Send a text message (relayed if the peer is out of range)
espnowbroadcast <message>       - Broadcast to the whole mesh (flooded, up to the TTL)
espnowsendfile <name_or_mac> [<user> <pass>] "<path>"   - Send a file to a peer; the login is an account on the peer (any mesh device, 1 MB per sender); without one only the bond partner takes it (up to 4 MB) (one answer: Stored, Error: not stored, or Unknown)
espnowbrowse [json] <name_or_mac> <user> <pass> ["path"]  - Browse remote filesystem
espnowfetch [json] <name_or_mac> <user> <pass> "<path>"   - Fetch a file from a peer
espnowremote [json] <name_or_mac> <user> <pass> <cmd>   - Execute command on peer (one result: its output, Busy, Refused, No answer or No result)
espnowholdresult <seconds|off>  - Bench test: hold each received command result that long (RAM only)

--- Mesh ---
espnowmode [direct|mesh]        - Get/set routing mode
espnowmeshstatus                - Show mesh peer health (state, two-way link, heartbeats)
espnowmeshmetrics               - Show routing metrics (forwards, drops, route churn)
espnowmeshroutes                - Show the route table (who's reachable, and via whom)
espnowmeshttl [1-10]            - Hops a message may travel (1 = direct only) (admin)
espnowmeshrelay [0|1]           - Carry other nodes' traffic through this one
espnowmeshtopo                  - Discover mesh topology from the paired peers in reach (sealed)
espnowtimesync                  - Master: send this device's clock to the paired devices now
espnowtimestatus [json]         - Where this device's clock comes from; what was sent or last received
espnowmeshtime [on|off]         - Mesh time on/off (default on)

--- Device identity ---
devicename [name|clear]         - Get/set the device name (ESP-NOW, Bluetooth, hostname; 'clear' while ESP-NOW is stopped)
espnowroom [name]               - Get/set room
espnowzone [name]               - Get/set zone
espnowtags [tag1,tag2,...]      - Get/set tags
espnowfriendlyname [name]       - Get/set friendly display name
espnowstationary [0|1]          - Get/set stationary flag
espnowdeviceinfo                - Show all local device metadata
espnowdevices                   - List all mesh devices with metadata (master)
espnowrooms                     - List rooms and their devices (master)
espnowfind <query>              - Find devices by name, room, or tag
espnowroomcmd [json] <room> <user> <pass> <cmd>  - Run command on the devices accepted into a room
espnowtagcmd [json] <tag> <user> <pass> <cmd>    - Run command on the devices accepted for a tag
espnowgroups [json] [name_or_mac]         - Per peer: announced, accepted and pending room and tags
espnowgroupaccept [json] <name_or_mac|all> - Accept the room and tags a peer announces now
espnowgroupdrop [json] <name_or_mac|all>   - Take back what was accepted for a peer

--- What a master collects: readings, battery, events ---
espnowsensorstream <sensor> <on|off>   - Send one sensor's readings to the master named on this device
espnowsensorstatus [json [<name_or_mac> [via <name_or_mac>]]]  - What this device sends and why not; what it received, lost and refused
espnowbattery [json] [<name_or_mac>] [from <n>]  - Master: the battery state other devices sent
espnowevents [json] [since <rx>]       - Master: the system events other devices sent (admin)
espnowpowerinterval [0|10..3600]       - Seconds between this device's battery reports (0 = none, default 60)
espnoweventpush [off|alert|standard|verbose]  - Which of this device's events go to the master (default alert)
espnowmasterfingerprint [64 hex|clear] - Name the mesh master on this device (its key fingerprint) (super admin)
espnowbackupfingerprint [64 hex|clear] - Name the backup master on this device (super admin)
espnowforwardlinks [json] [from <n>]   - Master: who forwards for which bond partner

--- Security ---
espnowsetpassphrase <mesh> "<passphrase>"  - Set a mesh's encryption passphrase (double quotes when it has spaces);
                                  closes the mesh's sessions; 'clear' disables the mesh
espnowencstatus                 - Show encryption status and key fingerprint
espnowpairsecure <mac> <name>   - Pair by address (run on both devices)

--- Metadata sync ---
espnowrequestmeta <name_or_mac> - Pull metadata from a peer
espnowusersync [on|off]         - Enable/disable credential sync across mesh
```

**Mesh time.** The mesh master sends its clock to each paired device when their encrypted session
starts, every 10 minutes and when its own clock is set. A device takes it only from the master
named on it (`espnowmasterfingerprint`, or the backup master named with `espnowbackupfingerprint`
while it acts as master), and only when it has no better source of its own. One rank table
decides what "better" is, strongest first: the device's own NTP, a time set by hand (`timeset`,
`rtcset`), a mesh master whose own clock comes from NTP, the CM5, the RTC chip, the ring, and
last a mesh master whose clock does not come from NTP. A clock takes a source that ranks equal
or higher than the one that set it; a clock that mesh time set keeps following its master, but
never on a time that ranks below what the device had itself (a device whose RTC chip set the clock
follows an NTP-backed master and stops when that master's time is no longer from NTP). `time`
then shows the source "mesh-ntp" (the master's clock is from NTP) or "mesh". A device that names no master takes no mesh
time; `espnowtimestatus` says so. A master named in place of another (or a fingerprint cleared)
counts at once: the device no longer follows the master it followed and takes the newly named
one's next time. The master only sends a clock that comes from one of those four
sources. A time more than an hour away from
a clock that is already set is applied when the master says it again: within about 15 seconds when
the master's own clock was just set, else at its next 10-minute round. A device with mesh mode off
takes no mesh time. The clock is good to a few seconds. Times are kept in UTC; the time zone only
changes how they are shown.

**What a master collects.** The mesh master (and a backup master) is the receiving end: it keeps the
sensor readings, the battery state and the system events the other devices send it. A device sends
to the master that is named on it, so name the master on each sending device
(`espnowmasterfingerprint <fingerprint>`, the 64-character public key `espnowidentity` shows on the master;
`espnowbackupfingerprint` for a backup master) and pair the two devices. Anything but 64
hexadecimal characters is refused. `espnowmasterfingerprint clear` (and `espnowbackupfingerprint
clear`) names none again, and the reply says what that stops; with neither named the device takes
no mesh time, sends its readings, battery state and events to no device and refuses sensor
requests. On the web settings page and in the OLED settings editor, emptying the field does the
same. Naming the master is the
consent to send; nothing here needs a bond, and all of it works through a relay. The receiving
device must have the master or backup master role (`espnowmeshrole`): a worker keeps nothing that
is sent to it, counts what it refused and says so on its console. `espnowsensorstatus` shows on every device who it sends to, what was
sent and why not, and what it received; the event counts of the sending devices are shown to an
admin only (anyone else sees "Event counts: admin only.").

**Sensor readings.** `espnowsensorstream <sensor> on` sends that sensor's readings to the named
master, and the reply says where they go or why nothing is sent yet. The master lists a device's
sensors (present, streaming or not) as soon as that device's sensor status arrives, before the
first reading. A reading can be up to 536
bytes and travels in up to four frames. The receiving device stamps each reading with its own clock
when it arrives and counts lost readings per device and sensor
(`GET /api/sensors/remote?device=<MAC>&sensor=<type>`). A reading that cannot be sent is counted
with its reason, and the console says so once a minute. A master keeps the readings of up to
sixteen sending devices; a seventeenth is refused and shown as refused. A bond partner that a bond
master forwards for (`bondforward`, see Bonding) counts as one of them and is listed as
`porch via glasses`; `GET /api/sensors/remote?device=<MAC>&via=<MAC>` reads its readings.

**Battery state.** A device with a battery monitor reports its battery to the named master every
60 seconds and when its state changes (`espnowpowerinterval`). On the master, `espnowbattery` lists
the devices with percentage, voltage, status, USB power and how long ago the report arrived.

**Events.** A device sends its system events to the named master: by default only alerts (failed
logins, lockouts, crashes, a factory reset, critical battery); `espnoweventpush standard` adds the
everyday ones, `verbose` all, `off` none. On the master, `espnowevents` (admin only) lists the
newest 24 per mesh, each with the master's own arrival time. Long texts are cut to fit one frame; the full text
is in the sending device's event log. A burst is limited (eight at once, then one every two
seconds), and the next event says how many were left out.
</details>

<details>
<summary><strong>bond - Bonded mode (requires ENABLE_BONDED_MODE)</strong></summary>

```
bondconnect <mac_or_name>       - Connect to bonded peer
bonddisconnect                  - Disconnect bonded peer
bondstatus                      - Show bond mode status
bondforward [on|off|sensors <list>] - Forward the partner's data to the mesh master named here
bondrole [master|worker|auto]   - Show, choose (kept by bondconnect) or give up the bond role
bondshowcap                     - Show local capability summary
bondrequestcap                  - Request capability summary from peer
bondshowmanifest                - Show local manifest (UI apps + CLI commands)
bondrequestmanifest             - Request full manifest from peer
bondshowremotemanifest [fwHash] - Show cached remote manifest
bondstream <sensor> <on|off>    - Stream sensor data to bonded master (worker)
openstream                      - Start streaming all output to ESP-NOW caller (admin, remote only)
closestream                     - Stop streaming to ESP-NOW device (admin)
```
</details>

<details>
<summary><strong>mqtt - MQTT broker</strong></summary>

```
openmqtt                        - Start MQTT client
closemqtt                       - Stop MQTT client
mqttstatus                      - Show connection status
mqttautostart [0|1]             - Auto-connect on boot
mqtthost [hostname|ip]          - Set broker host name or IP only (no mqtt://, no port: use
                                  mqttport; IPv6 in [brackets])
mqttport [port]                 - Set broker port (default 1883)
mqttuser [user|clear]           - Set username
mqttpassword [pass|clear]       - Set password
mqttbasetopic [topic|auto]      - Set base topic prefix
mqtttlsmode [0|2]               - TLS mode (0=off, 2=TLS + certificate check; 'tls' means 2).
                                  Mode 2 needs the broker's CA in mqttcacertpath: with no CA
                                  MQTT does not connect. Mode 1 (no check) was removed
mqttcacertpath [path|clear]     - CA certificate path: the broker's CA (or its few issuing
                                  CAs) only; files over 64 KB are refused
mqttpublishintervalms [ms]      - Sensor publish interval
mqttdiscoveryprefix [prefix]    - Home Assistant discovery prefix
mqttpublishwifi [0|1]           - Publish WiFi state
mqttpublishsystem [0|1]         - Publish system state
mqttpublishthermal [0|1]        - Publish thermal data
mqttpublishtof [0|1]            - Publish ToF distance
mqttpublishimu [0|1]            - Publish IMU orientation
mqttpublishpresence [0|1]       - Publish presence/motion
mqttpublishgps [0|1]            - Publish GPS location
mqttpublishapds [0|1]           - Publish APDS color/proximity
mqttpublishrtc [0|1]            - Publish RTC time
mqttpublishinput [0|1]          - Publish input device state
mqttsubscribetopics [topics]    - Set external subscription topics
mqttexternalsensors             - List external sensor data received via MQTT
```
</details>

<details>
<summary><strong>bluetooth - BLE (requires ENABLE_BLUETOOTH)</strong></summary>

```
openble                         - Bluetooth on: bring the shared client stack up (devices with auto-reconnect come back)
closeble                        - Bluetooth off: close the glasses, ring, phone and the app console, then stop the host
openconsole                     - Start the app console server for a direct app connection (needs blesecret; closes the devices)
closeconsole                    - Stop the app console server
blestatus                       - Show connection status
bleinfo                         - Show BLE configuration and settings
bletxpower [0-7]                - Get/set TX power (admin)
bleadv                          - Start advertising
bledisconnect                   - Disconnect current BLE client
blesend <message>               - Send message to BLE client
bleautostart [on|off]           - Auto-start BLE on boot
blerequireauth [on|off]         - Require authentication for BLE access
```

For your own Bluetooth tools: the app console is the GATT service `b7e10100-6f7d-4b2e-a8c4-3d9f5021c6a0`
(frames are written to `b7e10101-…`, notified on `b7e10102-…`, `b7e10103-…` reads the
connection status). Every id ends in `-6f7d-4b2e-a8c4-3d9f5021c6a0`. Each command and reply
travels inside the Secure Channel as a DATA frame, after a handshake that uses the `blesecret`
passphrase; `tools/ble_secure/secure_channel_v1.py` is the host side. A plaintext write gets the
`secure_channel_required` refusal. Inside the channel, a command written as `@<id> <command>`
(`<id>` 1-8 lowercase hex digits) is answered `@<id> ok <len>` or `@<id> err <code> <len>`, a
newline, then the reply text, the same form as the UART host link; lines the command prints first
come as `@<id> out <len>`. A command without the prefix gets the plain reply text. If the Secure
Channel handshake is refused with "version", the app and the
firmware speak different console channel versions: update the older one (`versions` shows
`ble_console_version`).
</details>

<details>
<summary><strong>filesystem - LittleFS file operations</strong></summary>

```
fsusage                         - Show filesystem usage
files ["path"]                  - List files (default '/')
mkdir "<path>"                  - Create directory
rmdir "<path>"                  - Remove directory
filecreate "<path>"             - Create empty file
fileview "<path>"               - View file contents
filedelete "<path>"             - Delete file
filerename "<oldpath>" "<newname>"  - Rename file

(Paths are always double-quoted, e.g. fileview "/logs/boot.txt".)
```
</details>

<details>
<summary><strong>sd - SD card</strong></summary>

```
sdmount                         - Mount SD card
sdunmount                       - Unmount SD card
sdformat confirm                - Format SD card as FAT32 (erases the card; without confirm it answers an error and formats nothing)
sdinfo                          - Show SD card information
sddiag                          - SD card hardware diagnostics
```

On the P4X-EYE a card is mounted on its own 1 to 2 s after it is put in; `sdunmount` keeps it
unmounted until `sdmount` or until it is taken out. `sdmount` right after putting a card in may
answer that the card is already mounted: the board mounted it.
</details>

<details>
<summary><strong>oled - Display control (requires OLED)</strong></summary>

```
openoled                        - Start OLED display
closeoled                       - Stop OLED display
oledstatus                      - Show OLED status
oledmode <mode>                 - Set display mode
oledtext <message>              - Set custom text overlay
oledanim <name>                 - Select animation, or: oledanim fps <1-60>
oledclear                       - Clear display
oledbrightness <0-255>          - Set brightness
oledrotation [0|90|180|270]     - Turn the screen: 0/180 landscape, 90/270 portrait (SSD1306;
                                  64 x 128 layout, navigation turns with it). Other displays: 0/180
oledupdateinterval <ms>         - Display update interval (10-1000ms)
oleddefaultmode <status|thermal|off>     - Mode after boot animation
oledautostart <0|1>             - Bring the display up at boot
oledthermalscale <1.0-10.0>     - Thermal image scale on OLED (smaller when the image would
                                  not fit between the header bar and the footer)
oleddump [first-row] [rows]     - Screen as text ('#' lit, '.' dark), up to 31 rows per reply (admin)
setgamepadpassword              - Set gamepad joystick unlock pattern
```
</details>

<details>
<summary><strong>led - RGB LEDs (onboard and encoder board) & startup effects</strong></summary>

Every RGB LED takes the same commands. The LED is named by an optional first word, the target:
`onboard` (the board's own NeoPixel), `encoder` (every pixel of the
[encoder board](#encoder-board-adafruit-5752--4991)) or `encoder:<p>` (one of its pixels, from 1).
With more than one encoder board, board 2 is `encoder2` and `encoder2:<p>` (up to `encoder4`);
board 1 is always `encoder` (`encoder1` is refused). Left out, the target is `onboard`, so `ledcolor red` and every saved automation, MQTT command,
voice command and screen keep working as before. On a board without an onboard NeoPixel (the
XIAO ESP32-S3, the P4 boards) the target left out is the encoder board, and `onboard` answers that
the board has none.

```
ledcolor [target] <color>       - Set a named color (red, green, orange, ~80 names, or off)
ledcolor encoder:2 red          - One pixel of the encoder board
ledcolor encoder2 blue          - Every pixel of encoder board 2
ledclear [target]               - Turn it off (and stop its effect)
ledeffect [target] <fade|pulse|blink|rainbow|strobe|off> [color] [color2] [duration 100-60000]
                                - Run an effect; the onboard LED goes dark when it ends,
                                  the encoder's pixels show their color again
ledbrightness [onboard|encoder[<n>]] <0-100>  - Brightness, saved per LED (admin)
ledstatus [json]                - Every LED this build has, connected or not, and what it shows
ledstartupenabled [0|1]         - Enable/disable startup effect
ledstartupeffect <none|rainbow|pulse|fade|blink|strobe>  - Set startup effect
ledstartupcolor <color>         - Set startup primary color (an unknown name is refused)
ledstartupcolor2 <color>        - Set startup secondary color (an unknown name is refused)
ledstartupduration <ms>         - Startup effect duration
```

The startup effect plays on the onboard LED only: it runs before the I2C devices open.
The OLED and G2 LED pages and the web Live Control panel drive the onboard LED (they send the
commands without a target); the encoder board is set with commands, automations or MQTT.
</details>

<details>
<summary><strong>i2c - I2C bus management</strong></summary>

```
i2cscan                         - Scan bus and list detected device addresses
i2creset [0|1]                  - Reset an I2C bus, bus 0 without an argument (pause polling, recover, resume)
i2cpause                        - Pause all I2C sensor polling
i2cresume                       - Resume I2C sensor polling
i2crecover <address>            - Clear degraded state for a specific device
i2cmetrics                      - Show I2C bus performance metrics
i2cstats                        - Show bus error statistics
i2chealth                       - Show per-device health status
i2cbusenabled <0|1>             - Enable/disable I2C bus (reboot required)
i2csdapin <pin>                 - Set SDA pin (0-39)
i2csclpin <pin>                 - Set SCL pin (0-39)
sensors [filter]                - List I2C sensors
sensorinfo <name>               - Show sensor details
sensorautostart [sensor] [n] [on|off]  - Configure auto-start for a sensor (bare: list; encoder boards 2-4 with an address show as encoder2..encoder4)
devices                         - Show discovered I2C device registry
discover                        - Re-scan and register I2C devices
```

A feature has one saved switch, `<x>autostart`: whether it starts at boot. Off means "not
started"; `open<x>` still opens it by hand. A sensor that switches itself off after repeated I2C
errors is started again by itself while its `<x>autostart` is on (after 30 s, 2 min, 10 min, then
every 30 min). `close<x>` ends that. The commands that save an autostart or enabled setting
(`<x>autostart`, `micautostart`, `oledautostart`, `ledstartupenabled`, `sensorlog autostart`) are
admin-only.
</details>

<details>
<summary><strong>automation - Scheduled & conditional commands</strong></summary>

```
automation                      - Show automation system status
automationlist                  - List all automations
automation add <args>           - Add an automation
automation run id=<id>          - Run automation immediately by ID
automation add type=event on=<kind> [match=<text>] - Event-triggered automation
autolog start <file>            - Start automation execution log
autolog stop                    - Stop automation log
autolog status                  - Show log status
validateconditions <expr>       - Validate conditional syntax (e.g. IF temp>75 THEN ledcolor red)
print <message>                 - Broadcast a message to all output channels
```
</details>

<details>
<summary><strong>settings - Device configuration</strong></summary>

```
wifiautoreconnect <0|1>         - WiFi auto-reconnect on disconnect
ntpserver <hostname>            - Set NTP server
timezone [<name>|<rule>|list]   - Show or set the time zone: a name (America/New_York, Europe/Berlin,
                                  Asia/Kolkata; 'timezone list' shows them all) or a POSIX rule
                                  such as EST5EDT,M3.2.0,M11.1.0 or IST-5:30. Daylight time
                                  changes by itself; the rule is what is stored
httpautostart <0|1>             - Auto-start web server on boot
httpsenabled <0|1>              - HTTPS for the web UI (off by default; applies at the next
                                  server start: reboot, or closehttp + openhttp from serial
                                  or the OLED)
webclihistorysize <1-100>       - Web CLI history buffer size
oledclihistorysize <10-100>     - OLED CLI history buffer size
beginwrite                      - Coalesce this source's settings-file writes
savesettings                    - Flush changed files and end write coalescing
features                        - Show system features: built in, running, start at boot, allowed
featuresetup                    - Run interactive feature configuration wizard
```
</details>

<details>
<summary><strong>users - User management (admin)</strong></summary>

Roles form four tiers, lowest to highest: **guest** (authenticated but
view-only) -> **user** -> **admin** -> **superadmin**. A handful of commands are
marked super-admin-only and an ordinary admin cannot run them; granting or
removing `superadmin` requires a super-admin caller.

> **The `[0|1]` argument is not the admin flag.** On `useradd` and
> `userresetpassword` it means *require a new password on the next login*
> (default `0`). Role is a separate, later argument on `useradd`, and is set
> afterwards with `userpromote` / `userdemote`.

You cannot grant a role above your own. On `useradd` the two optional tokens
(`[0|1]` and `[role]`) may be given in either order.

```
userlist                        - List all users
useradd <user> <pass> [0|1] [role]  - Create user
                                  [0|1]: 1 = force password change at next login (default 0)
                                  [role]: guest|user|admin|superadmin (default user)
userdelete <user>               - Delete user (also disables the automations that user created)
userchangepassword <cur> <new> <confirm>  - Change own password
userresetpassword <user> <pass> [0|1]     - Reset another user's password (super admin)
                                            1 = force password change at next login
userpromote <user> [role]       - Raise role: user|admin|superadmin (default admin)
userdemote <user> [role]        - Lower role: admin|user|guest (default user)
userrequest <user> <pass>       - Request a new account (self-registration)
userapprove <user>              - Approve a pending account request (admin)
userdeny <user>                 - Deny a pending account request (admin)
pendinglist                     - List pending account requests
usersync <user> <userPass> <device> <targetAdminUser> <targetAdminPass> <yourAdminPass>
                                - Sync a user to an ESP-NOW peer (admin). Async: OK means
                                  delivered, not created - verify on the target's userlist
sessionlist                     - List active sessions
sessionrevoke <sid|user> [reason]  - Revoke a session
serialrequireauth [on|off]      - Require login on serial interface
ban <ip> [reason]               - Permanently ban an IP address (admin)
unban <ip>                      - Remove an IP ban (admin)
banlist                         - List all banned IPs
banuser <user> [reason]         - Ban a user account (super admin)
unbanuser <user>                - Remove a user account ban (admin)
login <user> <pass>             - Log in
logout                          - Log out
whoami                          - Show the user on the submitting interface
login <user> <pass> <serial|uart|display>
                                - Log another local interface in (named non-Guest
                                  Serial/UART/OLED session required)
logout <serial|uart|display>    - Log another local interface out (same requirement)
```
</details>

<details>
<summary><strong>debug - Debug flags</strong></summary>

```
debug<flagname> 1               - Enable flag (persistent, saved to flash)
debug<flagname> 1 temp          - Enable flag (runtime only, cleared on reboot)
debug<flagname> 0               - Disable flag
```
See [Debug Flags](#debug-flags) section for the full flag list.
</details>

<details>
<summary><strong>sensorlog - Sensor data logging</strong></summary>

One device-wide logger writes a single file at a chosen interval. Sensors are
selected with a bitmask (`sensorlog sensors`), not started one-at-a-time.

```
sensorlog start <filepath> [interval_ms]  - Begin logging (path required; default interval 5000 ms)
sensorlog stop                            - Stop logging
sensorlog status                          - Show path, interval, format, selected sensors
sensorlog status json                     - The same status as one JSON object
sensorlog format <text|csv|track>         - text/csv for multi-sensor; track = GPS-only
sensorlog maxsize <bytes>                 - Max file size before rotation
sensorlog rotations <count>               - Old logs to keep (0-9)
sensorlog sensors <list|all|none>         - Replace mask: thermal,tof,imu,gamepad,apds,gps,presence,r1
sensorlog interval <ms>                   - Poll interval (100-3600000)
sensorlog autostart [on|off]              - Auto-start on boot with last-used path/mask
```

CSV rows always carry every selected column: a selected sensor without a reading leaves its
fields empty, so the later columns stay under their header names.

**Old capture data is removed before a volume fills.** Below a low-water mark (20 % of the volume,
at most 64 MB, at least twice the 100 KB log reserve) the oldest day's sensor-log files go first,
one day an hour, and last health files older than the 14 newest stored days, until 5 % (at most
16 MB) above the mark is free. Today's folder, the open session, the three newest days, transcripts,
system logs, GPS tracks, notes and everything under `/system` are never removed. A volume too full
for a transcript refuses it (`stt status` reports "Transcript storage full or unavailable"); delete old
transcripts yourself to free the space. The internal flash is left alone while a writable SD card takes the log lines.
Each pass that removed something writes one line to the system log. `sensorlog status` shows how
many rows had to wait for the filesystem.

**System logs** (`/system/sys_logs`): most logs are two files, `<name>.log.1` (older) and
`<name>.log`; the web Logging viewer shows them as one. Together they use at most a quarter of the
internal flash data partition. Error, event, I2C and command-audit lines are written in batches
(within 2 s); a power loss or crash can lose up to 2 s of them.

<a name="logs-on-the-sd-card"></a>
**Logs on the SD card.** While a card is in, takes writes, has more than 8 MB free and the device
key is available, log lines go to the card instead of flash, under the same names with `/sd` in
front: the system logs (`/sd/system/sys_logs/`), sensor, track and automation captures and the
system log (`/sd/logging_captures/...`), and the boot debug file. Saved transcripts already went to
the card (`/sd/stt/u<id>/`). Settings, accounts, automations, keys and `/battery.csv` stay on flash.

- **Pulled card:** the next line goes to flash, and the line that failed is written again there. At
  most the last row on the card is torn. On the P4X-EYE the card switch notices the pull within
  about a tenth of a second; other boards find out at the next write.
- **Card back in:** the lines go to the card again, appended to the same files. What was written
  meanwhile stays on flash, so a log can be on both; the viewers show both.
- **Card nearly full** (under 8 MB free): lines go to flash until 16 MB is free again. Old sensor
  captures are removed long before that (see above).
- One line in `system-events.log` records each switch. `logtier` shows where lines go now and why.

**Every log file on the card is sealed with the device key.** Its first line is a plain mark that
names the key, `#HW1ENC v1 k1 id=<16 hex>` (the id `espnowcatchup` shows; it is not the key), and
every line after it is one encrypted row (`ENC1:...`). Sensor CSV and track files keep their column
header line in clear. Transcripts on the card are sealed with their header (the title holds the
first spoken words). On flash nothing changes: files there are plain, except captures that
`capturecrypt` seals; on the card every capture is sealed whatever `capturecrypt` says. Not sealed:
recordings, pictures, videos, raw speech input, the speech model, maps, QuickNotes, and what a
collector pulled from other devices (kept as received).

**Logs on the card can be read only by the device that wrote them; to read a pulled card, put it
back in that device.**

| Where the card is | What can be read |
|---|---|
| In the device that wrote it | Everything: `fileview`, the web file viewer and Logging page, the lens and OLED file pages and `transcripts read` show the text after their usual permission check. A raw download and `fileread` return the sealed bytes. |
| In another HardwareOne | File names, sizes and dates, and the mark with its key id; the viewers say "sealed by device `<id>`" instead of showing rows. Plain files (media) work. |
| In a computer | The same: names, sizes, dates, mark lines and column headers. No row. |

There is no export of the key and no backup of it: if the device's flash is erased, or the board
dies, the logs on its card cannot be read by anything. A card log file that is not this device's
sealed file (it has no mark, or another device's key id: a card from another device, or a file
copied in) is moved aside to `<name>.foreign-<n>` and a new file is started; nothing in it is read
or changed. If the device key cannot be loaded, nothing is written to the card: lines stay on
flash, unsealed, and `logtier` counts them.

Sealed rows are larger than their text (about twice for a 60-character line, 1.5 times for 300),
so each system log may use twice its nominal size on the card, about 5.6 MB for all eight.

Paths on the card have one spelling. A path under `/sd` is refused when any part of it has a
backslash, ends in a dot or a space, is a short 8.3 name (`LOGGIN~1`), has a character outside
plain ASCII (an accented letter, an emoji), or is another letter case of `system`,
`logging_captures`, `stt`, `g2`, `collect`, `espnow` or `g2_icon_animations`: the card would open
the real folder under any of these spellings, past the permission rules. A file on the card whose
name has such a character (copied there on a computer) is listed but cannot be opened, renamed or
removed through the device; rename it on the computer. Names on internal flash are not limited
this way.

A sealed row opens only where its kind of file lives: the system logs under `system/sys_logs`,
captures under `logging_captures`, and a transcript in its owner's folder `stt/u<id>`. A sealed
file copied or moved to another kind of place on a computer shows `[undecryptable row]` for every
row (move it back to read it); a rotated copy (`.1`) or a set-aside file (`.foreign-<n>`) in the
same folder reads as before. A line that is not a sealed row in a sealed file, other than the
header lines directly after the mark of a capture, shows as `[unsealed line]`: the device did not
write it.

**R1 health logging (preferred):** `healthlogging on` (or the **Health Logging** row on
Apps -> Health, the OLED R1 Health page, or the **Health logging** button on Web
R1 Health) enables R1 in the sensorlog mask, starts capture under
`/logging_captures/sensors/`, and persists so boot resumes. The exact path is
shaped per session: a dated per-day file (`YYYY-MM-DD/health-YYYY-MM-DD.csv`)
once the clock is set, or a `boot-NNNNNN/` subfolder while it is still dark -
those are retro-dated automatically when real time arrives.
While health logging is on, the ring is polled/mined on a timer (default **900 s /
15 min**) and **only those mines write rows** (plus Poll Now / opening Health). There
are no 5 s empty timestamp heartbeats in R1-only sessions. Adjust with
`healthlogging interval <sec>` or setting `healthLoggingPollIntervalSec` (60-86400).
`healthlogging off` removes R1; stops logging if nothing else is selected.
Settings: `logging.sensorlog` -> **Health logging** / **Health logging poll interval (sec)**.

**Surfaces** (requires `ENABLE_R1_HEALTH`): G2 Apps -> Health (graphs), OLED **R1 Health**,
Web **`/r1-health`**. Ring connect remains under Bluetooth (OLED / Web). Snapshot CLI
for Web and a future Bluetooth App: `ring health` / `ring health json` / `ring poll`.
Stitch split captures: `healthlogmerge "<out>" "<in1>" "<in2>" ...` (same idea as `gpstrackmerge`).
**Output goes first and is truncated** - passing it last overwrites a real capture. The merge is a
byte concatenation: it does not reorder rows by time, does not drop the header lines of later CSV
inputs, and does not check that the inputs share a format or sensor mask. Per-day append means
same-day sessions already land in one file, so stitching is only for spanning days.

**Keep the ring up:** `bleautoreconnect r1-ring on` reconnects at boot **and** reseeks after
unexpected drops (backoff). While health logging is on, each due mine (default 15 min)
also nudges a ring reseek if the link is down (one non-blocking connect attempt;
not a continuous scan). `closering` / `closeg2` do not reseek.

You can still use raw `sensorlog sensors r1` + `sensorlog start ...` if you want
manual control without the `healthlogging` product switch (that path still uses the
normal sensorlog interval / heartbeats).
</details>

<details>
<summary><strong>llm - LLM inference, on-chip or via the CM5 co-processor (requires ENABLE_LLM_BACKEND)</strong></summary>

```
llmstatus                       - Show LLM state, model config, PSRAM usage, last generation stats
llmload [model.bin]             - Load model from LittleFS or SD (default: /system/llm/model.bin)
llmunload                       - Unload model and free all PSRAM buffers
llmmodels                       - List available model files on LittleFS and SD
llmgenerate <prompt>            - Generate text from prompt (runs synchronously)
llmstop                         - Interrupt in-progress generation
```
</details>

<details>
<summary><strong>maps - Offline maps & waypoints (requires ENABLE_MAPS)</strong></summary>

```
maplist                         - List available map files
mapload "<path>"                - Load a map file into memory
mapunload                       - Unload current map and free PSRAM
map                             - Show current map info and GPS position
whereami                        - Show current location context (map, room, zone)
search <name>                   - Search map for a named feature
waypoint list                   - List all waypoints with their index
waypoint add <lat> <lon> [name] - Add a waypoint at the given coordinates (decimal degrees)
waypoint del <index>            - Delete a waypoint (index from waypoint list)
waypoint goto <index>           - Navigate to a waypoint
waypoint clear                  - Clear the navigation target
waypoint clearall               - Delete all waypoints
waypoint rename <index> <name>  - Rename a waypoint
waypoint notes <index> <notes>  - Set a waypoint's notes
waypointfile "<file>" <wpName>  - Link a file to a waypoint (quoted path; or "<file>" <lat> <lon> [wpName])
waypointfiles <name> [del <idx>] - List or remove waypoint file attachments
gpstrack status                 - Show GPS track log status
gpstrack load                   - Load a saved GPS track
gpstrack clear                  - Clear the current track
gpslog [interval_ms]            - Start GPS track logging (persists across boots)
maporganize                     - Organize map files in /maps into subdirectories
```
</details>

<details>
<summary><strong>power - Power management</strong></summary>

```
power                           - Show the mode, live and target clock, and any busy workload
power json                      - The same as one JSON blob (the schema of /api/power/status)
power mode <mode>               - perf, balanced, adaptive (the default), ultra, locked, or 0-4
power auto / power threshold    - Not available in this firmware
```

A mode sets the clock while the device is in use and after the idle timeout
(`powersave`). Every mode runs transcription, the camera and a recording at the
maximum clock while they are busy and drops back when they finish; Adaptive
stays at the lowest clock otherwise. The idle downclock runs on every board. A
board with a local display also blanks it after the timeout, and only local
input, the display's own commands or on-device voice light it again: a command
from the glasses, phone, web or serial keeps the clock up but leaves the screen
dark. `cpufreq` sets the clock directly and lasts until the policy next changes
its target.
</details>

<details>
<summary><strong>battery - Battery monitoring (requires ENABLE_BATTERY_MONITOR)</strong></summary>

```
batterystatus                   - Show voltage, charge level, and status
batterycalibrate                - Reinitialize ADC calibration or re-probe the fuel gauge
batterylog [status|on|off|interval <s>|tail|clear]  - Battery time-series CSV log
```

Use `batterystatus json` for the measured voltage, validity flags and estimate
source, or open `/battery` for the same readings and history. The P4X-EYE uses
its calibrated GPIO49 divider through the shared ADC backend. A `~` marks an
estimated percentage in the web page and display widgets. Its charger can
raise the measured BAT-node voltage with no cell fitted, so voltage alone
cannot establish cell presence, USB presence, or charging. Those facts remain
unknown unless the board has the corresponding telemetry. Missing or stale
numeric readings are `null` in JSON and `--` in the UI; they are not 0% or 100%.

Monitored boards allow OTA with a fresh confirmed USB signal, a fresh ADC
voltage of at least 3.65 V, or a fresh fuel-gauge reading of at least 30%, as
appropriate for the backend. Low/unknown ADC voltage no longer proves external
power. The existing explicit `force-power` override remains available. Builds
without battery monitoring retain their existing unmonitored OTA policy.
</details>

<details>
<summary><strong>images - Image capture and management</strong></summary>

```
capture [littlefs|lfs|sd|both]  - Capture and save an image
images [littlefs|lfs|sd] [json] - List saved images
imagedelete "<path>"            - Delete an image
imagesend <device> [<user> <pass>] "<path>"  - Send a saved photo (a .jpg in the capture folder) to a peer via ESP-NOW; the login is an account on the peer (any mesh device, photos up to 1 MB); without one only the bond partner takes it (up to 4 MB) (blocks; fails if the receiver cancels); espnowsendfile sends any other file
```
</details>

<details>
<summary><strong>camera - shared DVP/CSI camera (requires ENABLE_CAMERA_SENSOR)</strong></summary>

```
opencamera                      - Start camera sensor
closecamera                     - Stop camera sensor
cameraread                      - Show camera status
cameracapture                   - Capture a single frame
camerasave                      - Save current frame to storage
camerares <res>                 - Set resolution preset
cameraquality <0-63>            - Set JPEG quality (lower = higher quality)
camerabrightness <-2..2>        - Set brightness
cameracontrast <-2..2>          - Set contrast
camerasaturation <-2..2>        - Set saturation
cameraexposure <-2..2>          - Set AE level
cameraaec <on|off>              - Auto exposure
cameraaecvalue <0-1200>         - Manual exposure value
cameraagc <on|off>              - Auto gain
cameraagcgain <0-30>            - Manual gain
camerahmirror <on|off>          - Horizontal mirror
cameravflip <on|off>            - Vertical flip
camerarotate <on|off>           - Rotate 180
camerawb <0-4>                  - White balance mode
cameraeffect <0-6>              - Special effect
camerasharpness <-2..2>         - Sharpness
cameradenoise <0-8>             - Denoise level
cameraautostart <on|off>        - Auto-start on boot
camerastoragelocation <0-2>     - Storage destination (LittleFS/SD/both)
cameracapturefolder <path>      - Folder for captured images
cameramaxstoredimages <0-1000>  - Max images to keep
cameratiny                      - Capture a small frame (for ESP-NOW transfer)
```

The same photo, preview and stream commands are used on S3 and P4. Run
`cameraread` to see this camera's supported resolutions and sensor controls.
The web page disables unavailable controls; the G2 settings page omits them.
A CLI request for an unsupported size or control returns an error. JPEG quality
uses the existing 0..63 scale on both chips, with lower values giving better
quality. Capture fails cleanly if its JPEG exceeds the shared output budget;
reduce resolution or increase the quality number and retry.

Saved resolution IDs 0..10 are unchanged; 11 is HD (1280x720), and 12 is CIF
(400x296). Only sizes reported by the active backend can be selected. P4 CSI
capture may scale a fixed sensor source to produce smaller JPEGs; the status
reports source dimensions separately from output dimensions. SD recording
still requires a card, and G2 viewing still requires connected glasses.
</details>

<details>
<summary><strong>microphone - PDM microphone (ESP32-S3 only, requires ENABLE_MICROPHONE_SENSOR)</strong></summary>

```
openmic                         - Start microphone
closemic                        - Stop microphone
micread                         - Show microphone status
miclevel                        - Get current audio level
micviz                          - Real-time audio level visualizer
micrecord                       - Start/stop recording to WAV file
miclist                         - List saved recordings
micdelete                       - Delete recording(s)
micsamplerate                   - Get/set sample rate
micgain                         - Get/set microphone gain
micbitdepth                     - Get/set bit depth
micautostart [on|off]           - Auto-start on boot
```
</details>

<details>
<summary><strong>speech - ESP-SR voice recognition (requires ENABLE_ESP_SR)</strong></summary>

```
opensr                          - Start ESP-SR pipeline
closesr                         - Stop ESP-SR pipeline
srstatus                        - Show pipeline status
srconfidence                    - Get/set command confidence threshold
srtimeout                       - Get/set command listening timeout
srraw                           - Toggle raw output mode (all MultiNet hypotheses)
srautotune                      - Auto-cycle gain configs to find best settings

--- Voice arming ---
voicearm                        - Arm voice command execution as current user
voicedisarm                     - Disarm voice command execution
voicestatus                     - Show arming status
voicecancel                     - Spoken only: say cancel after the wake word
voicehelp                       - Spoken only: say help after the wake word

--- Command phrases ---
srcmdslist                      - List current MultiNet command phrases
srcmdsadd                       - Add or update a command phrase
srcmdsdel                       - Delete a command phrase (by phrase or ID)
srcmdsclear                     - Clear all command phrases
srcmdsreload                    - Reload phrases from SD file
srcmdssave                      - Save current phrases to SD file
srcmdssync                      - Sync voice commands from CLI registry

--- Audio tuning ---
srtuningswgain <1.0-50.0>       - Set software gain
srtuninggain <0.1-10.0>         - Set AFE linear gain (saved; restart SR to apply)
srtuningagc <0-3>               - Set AGC mode (0=off) (saved; restart SR to apply)
srtuningvad <0-4>               - Set VAD sensitivity (saved; restart SR to apply)
srtuningfilters                 - Toggle high-pass + pre-emphasis filters
srdyngain                       - Configure dynamic gain normalization

--- Snippet capture ---
srsnipon                        - Enable auto-capture on wake word
srsnipoff                       - Disable auto-capture
srsnipstart                     - Start manual snippet capture now
srsnipstop                      - Stop and save manual snippet
srsnipstatus                    - Show snippet capture status
srsnipconfig                    - Configure snippet capture parameters

--- Debug ---
srdebuglevel <0-4>              - Set debug verbosity
srdebugtelem <ms>               - Set periodic telemetry interval (0=off)
srdebugstats                    - Print current SR statistics
srdebugreset                    - Reset SR counters
```
</details>

<details>
<summary><strong>g2 - Even Realities G2 glasses (requires ENABLE_G2_GLASSES)</strong></summary>

```
openg2 [left|right|auto]        - Connect to G2 glasses
closeg2                         - Close the glasses: drop both links and release the glasses runtime (ring, phone and Bluetooth stay up)
g2status                        - Show connection status
g2scan                          - Scan for G2 glasses
g2show <text>                   - Display text on G2 glasses
g2clear                         - Clear G2 display
g2nav [on|off]                  - Map G2 gestures to OLED menu navigation
g2verbose [on|off]              - Toggle verbose packet logging
g2health                        - Open Apps -> Health (R1 vitals + graphs) on the lens (ENABLE_R1_HEALTH)
g2hold [status|clear]           - Hold (long-press) input: firmware profile, settings, last 16 holds
g2hold sim <press|release|abort> - Admin: synthetic hold through the real dispatcher (press: paired wearer only)
g2holdaction [0|1]              - What a hold does on a HW1 page: 0 = Off, 1 = QuickNote
g2holdsource [0|1]              - 0 = ring only, 1 = ring + temples
g2holdunprofiled [0|1]          - Testing: act on holds from unprofiled glasses firmware
g2 stats status                 - Stock widget feed: state, metrics shown now, sends and acks
g2 stats preview                - The stock rows and the first message's bytes, not sent
g2 stats send                   - Admin: send one batch of the saved metrics now
g2 stats feed [on|off]          - Admin: feed the stock widget with system metrics (saved, off by default)
g2 stats metrics [list|default] - Admin: up to 9 metrics, in order (saved)
g2 stats interval [seconds]     - Admin: least time between sends of changed values, 30-3600 (default 60)
g2 stats pad [gap|flat]         - Admin: how the chart's left part is filled before its window is full (saved, default gap)
g2 stats step [10|20|60]        - Admin: seconds between chart points (saved, default 20); a change starts the chart over
g2 list status                  - QuickList rows (wear, silent, auto brightness, head-up, brightness): feed, row text, ticks and writes
g2 list preview                 - Admin: the next rows' bytes, not sent
g2 list push                    - Admin: read the glasses' settings and replace the QuickList with the five rows now
g2 list feed [on|off]           - Admin: replace the QuickList with the five rows after each connect (saved, on by default)
```

**Stock widget as a system-stats display.** The glasses' own stock widget (dashboard tile and
expanded stock page, stock firmware 2.3.2.14 only) can show HardwareOne's system metrics in place of
share prices: each metric is one "stock" with its label as the ticker (row 1), its long name as the
company (row 2), the value as the price, the change over the last refresh interval (60 s on the tile,
10 s with the page open) as the change with an up/down/flat arrow, and its history as the chart (percentages on a fixed 0-100 scale).
`g2 stats feed on` (admin, saved, off by default) sends a full set to the right temple after every
connect, then whenever a shown value changed or a new chart point was taken (so the chart scrolls
even when every value is steady), at most once per `g2 stats interval` (default 60 s)
and every 10 s while the glasses report the expanded stock page open. It pauses while Even AI,
Conversate, the native terminal, a native note or QuickNote use the glasses, and waits for the
glasses' ack to each stock before sending the next (one retry after 3 s). The 10 s cadence ends when
the glasses report the page closed, or 90 s after their last page update (a display that times out
does not report it).

The chart is always the glasses' full 185 points, one point per chart step, taken on the portable's
own clock whatever the send cadence, newest point at the right edge, so the line scrolls left as time
passes; the rightmost point is the value shown. The step is chosen with `g2 stats step` (admin,
saved; also a choice in the settings editors as `g2StockStepSec`), and the window is 185 steps:

| `g2 stats step` | Chart window |
|---|---|
| `10` | about 31 min |
| `20` (default) | about 1 h 2 min |
| `60` | 3 h 5 min |

Any other value is refused with the list of allowed ones. Changing the step drops the chart history
at once and starts it over at the new step (one chart never mixes two spacings), and the feed sends
a full set. The tile's refresh (60 s, 10 s with the page open) and the change over it stay as they
are at every step; with the 60 s step a point and a refresh often fall on the same sample, and
only the refresh moves the change. `g2 stats status` shows the step and the window it covers. While
the feed is on the portable keeps sampling when the glasses are off or out of range, so a reconnect
shows the whole window. `g2 stats feed off` and a reboot of the portable drop the history (it is
not saved). Until the window is full the left part is padded, chosen with `g2 stats pad` (admin,
saved): `gap` (default) leaves it empty (sent as NaN points; how the lens draws them is not yet
confirmed) and `flat` repeats the oldest point. A sample a metric cannot read adds no point, so its
time axis then runs slightly short of the window. A full set is 9 stocks of about 840 bytes each (4 BLE
fragments), sent one at a time, which is why the page-open cadence is 10 s rather than 5 s. A set that was cut short (a lost ack or a failed write) goes again after a
clear, so the tile can be blank for a second or two. `g2 stats feed off` clears the widget. The default metrics, in order, are `CPU,HEAP,PSRM,SD,LFS,CLK,LINK,MESH,RING` (CPU load,
internal RAM used, PSRAM used, SD card used, flash storage used, CPU clock in MHz with a chart up to
the chip's top clock (400 on the P4, 240 on the ESP32 and S3), BLE links in use, ESP-NOW peers online
(heard, two-way and an encrypted session; a peer still connecting is not counted) out of the paired peers,
R1 ring battery); `TEMP` (chip temperature), `CPU0`, `CPU1` (per core) and `HBLK` (largest internal
RAM block, KB) can be chosen too, e.g. `g2 stats metrics cpu,heap,psrm,temp`. A device whose saved
list is still the earlier default (`TEMP` in the place of `CLK`) shows the new default; any other
saved list is kept, and so is the earlier default when it is chosen again with `g2 stats metrics`. A metric this device cannot read is
left out rather than shown as 0; SD and flash use come from the storage readings the firmware already
keeps, so right after boot or a card change they are left out until one exists. The stock tile has to be in the glasses' dashboard layout (set in
the Even app); HardwareOne does not change the layout, and the Even app replaces the rows with real
stocks when it next sends its own. Real share prices are added in the Even app's stock watchlist;
`g2 stats metrics` only chooses system metrics.

**QuickList control rows.** On glasses firmware 2.3.2.14
(both temples), HardwareOne replaces the glasses' QuickList with "Wear Detection: On/Off",
"Silent Mode: On/Off", "Auto Brightness: On/Off", "Head-Up Display: On/Off" and "Brightness: Auto"
(or the level, e.g. "Brightness: 50%") rows after each connect (items added in the Even app are
removed). This is on by default in a build with the glasses; `g2 list feed off` turns it off (saved),
and HardwareOne then sends nothing more, so the last list stays. Tick one and double-tap out of the list: HardwareOne switches that
setting, reads it back half a second later (once more 1.5 s after that if it still shows the old
state) and replaces the row with the new state. The Brightness row steps instead of switching:
with auto brightness on, a tick turns it off and sets 25%; after that each tick goes 25% -> 50%
-> 75% -> 100% -> 25% (a level set elsewhere, e.g. 60%, goes to the next step, 75%). The glasses
keep only even levels, so 25% and 75% read back as 24 and 74; the row still shows 25% or 75% and
the next tick goes on to 50% or 100%. Both
brightness rows then show what the glasses read back, and ticking Auto Brightness also updates the
Brightness row (turning auto brightness off keeps the level it last chose). If the glasses do not
acknowledge turning auto brightness off, no level is written and the rows show the state read
back. Silent mode switched another way
(two-temple long-press, the Even app, `g2glasses silent on|off`) updates its row too. At most one
switch every 5 s; a row ending in "?" means the state could not be read, and ticking it just
refreshes the rows. The rows keep a fixed order (Wear Detection on top, Brightness at the bottom):
any change sends the whole list again, all five rows in that order, and it replaces the glasses'
QuickList as a whole, so items added in the Even app are removed from the lens (if sending keeps
failing, it is tried again on the re-read schedule below). HardwareOne also reads "?" rows again by itself after 2 s, 5 s, 15 s, 30 s,
then every minute, until they show the state (a failed re-read leaves the rows as they are and does
not count toward the 5 s limit); `g2 list status` shows the settings reads (how many
went unanswered or needed a resend, the last one's reply time) and when the next re-read is due. `g2glasses silent on|off`, `g2glasses autobright on|off`,
`g2glasses headup on|off` and `g2glasses brightness <2-100>` also work on 2.3.2.14 and read the
result back (an odd brightness is stored one lower, e.g. 25 as 24, and reported as confirmed with
that note; the head-up angle stays refused there). Auto brightness, head-up or brightness changed
in the Even app or with `g2glasses` shows on its row only after the next read (a tick, `g2 list
push` or the next connect).

**Apps -> Health** (lens, `ENABLE_R1_HEALTH`): left list (Overview / Activity / Trends / Heart Rate /
HRV / SpO2 / Temperature / Battery / Poll Now / Health Logging). **Overview** shows native-text
vitals (wear + one shared recentness on the status line); live metric rows show
title/value/age above a line graph. **Trends** opens a submenu (HR/HRV/SpO2 today +
Refresh) that graphs the ring's daily-history payload separately from the live
sparklines (weekly aggregation later).
**Health Logging** toggles local R1 logging (`healthlogging on`); while on, the ring is
mined every `healthLoggingPollIntervalSec` seconds (default 900 = 15 min). Opening the page or **Poll Now**
also logs a sample when R1 logging is active. Pair the R1 under Bluetooth -> R1 Ring;
vitals also on OLED **R1 Health** and Web **`/r1-health`**.
Ring/Health CLI: `openring`, `closering`, `ring status`, `ring query hr|temp|wear`,
`ring health [json]`, `ring poll`, `healthlogging status|interval`. A Bluetooth App can call the
same commands over GATT (no dedicated phone UI yet).
The glasses' own **Health** tile (stock firmware) can show the same R1 data without the Even app:
`ring panel feed on` (admin, saved, on by default) pushes steps, active kcal, sleep score and
duration, heart rate and SpO2 to the right temple on connect and when values change (at most once a
minute), and keeps the ring data fresh while it runs (`ring panel history <min>`, default 30).
`ring panel status` shows what was sent. The panel's second page (insights) gets up to three lines
from ring history over the most recent days with data: heart rate and HRV ranges, steps per day,
and sleep (SpO2 when there is no sleep), e.g. "HR 48-142 bpm, avg 69"; a note ("Averages of the past 3 days")
ends the last line. It is sent after
each connect and when the lines change, while `ring panel feed` is on; `ring insights feed off`
(admin, saved) stops it, `ring insights days <1-7>` (admin, default 3) sets the window, and
`ring insights status`, `ring insights preview` and `ring insights send` (admin) show or send it.
3-pane list+text+image experiments: Tests -> Image -> Com2 (LZ4 multi) -> Q30*.
</details>

<details>
<summary><strong>note - QuickNote private spoken notes (requires ENABLE_QUICKNOTE)</strong></summary>

```
note start [hold|toggle] [mic=auto|g2|pdm]   - Start a note (lens, web CLI or local display)
note start glasses [hold|toggle]             - Start on the paired wearer's glasses (serial, BLE app, UART)
note stop|cancel <id>                        - Save / discard the live note
note status [id]                             - Live note or how it ended (never the text)
note list [internal|sd] [offset] [u<id>]     - Your notes, eight per page, newest first
note read "<path>" [offset]                  - 512-byte window of a note
note delete "<path>"                         - Delete a note
notemaxsec <10-120>                          - Longest note (CM5 builds cap it at 30)
notemic <0|1|2>                              - Mic for web/display notes: auto, glasses, board
```

Notes are saved under `/sd/stt/u<id>/notes/` (or `/stt/...`), open to their
owner and superadmins only. See [QUICKNOTE.md](QUICKNOTE.md).
</details>

<details>
<summary><strong>edgeimpulse - Edge Impulse ML inference (requires ENABLE_EDGE_IMPULSE)</strong></summary>

```
eidetect                        - Run single object detection inference
eifile                          - Run inference on a stored JPEG image
eicontinuous                    - Start/stop continuous inference mode
eiconfidence                    - Set minimum detection confidence threshold
eistatus                        - Show Edge Impulse status

--- Model management ---
eimodellist                     - List available .tflite models on LittleFS
eimodelload                     - Load a TFLite model
eimodelinfo                     - Show loaded model information
eimodelunload                   - Unload the current model

--- State tracking ---
eitrackstatus                   - Show currently tracked objects
eitrackenable                   - Enable/disable state tracking
eitrackclear                    - Clear all tracked objects
```
</details>

<details>
<summary><strong>thermal - MLX90640 thermal camera</strong></summary>

```
openthermal                     - Start thermal sensor
closethermal                    - Stop thermal sensor
thermalread                     - Read min/max/avg temperature
thermalautostart [on|off]       - Auto-start on boot
thermaldiag                     - Run sensor diagnostics
thermalpollingms <50-5000>      - UI polling interval
thermalpalettedefault <name>    - Color palette (grayscale|iron|rainbow|hot|coolwarm)
thermalrotation <0-3>           - Rotate thermal image (0=0, 1=90, 2=180, 3=270)
thermalupscalefactor <1-4>              - Display upscale factor
thermaltargetfps <1-8>                  - Target frame rate
thermaldevicepollms <100-2000>          - Sensor hardware poll interval
thermaltemporalalpha <0.0-1.0>          - Temporal smoothing factor
thermalewmafactor <0.0-1.0>             - EWMA smoothing factor
thermalrollingminmaxenabled <0|1>       - Rolling min/max normalization
thermalrollingminmaxalpha <0.0-1.0>     - Rolling normalization alpha
thermalrollingminmaxguardc <0.0-10.0>   - Rolling normalization guard band
```
</details>

<details>
<summary><strong>tof - VL53L4CX Time-of-Flight sensor</strong></summary>

```
opentof                         - Start ToF sensor
closetof                        - Stop ToF sensor
tofread                         - Read distance measurement(s)
tofautostart [on|off]           - Auto-start on boot
tofpollingms <50-5000>          - UI polling interval
tofdevicepollms <100-2000>      - Sensor hardware poll interval
tofmaxdistancemm <100-10000>    - Maximum valid distance
tofstabilitythreshold <0-50>    - Stability threshold for readings
toftransitionms <0-5000>        - Reading transition time
```
</details>

<details>
<summary><strong>imu - IMU (motion sensor)</strong></summary>

```
openimu                         - Start IMU sensor
closeimu                        - Stop IMU sensor (refused, with who, while something that
                                  needs the IMU open is using it; 'imustatus' names it)
imuread                         - Read orientation data
imuautostart [on|off]           - Auto-start on boot
imuactions                      - Show action detection state (tap, shake, etc.)
imustatus [json]                - The chip, its bus and addresses, tap on the chip, heading
                                  or relative yaw, and how the gyroscope offset was taken
imudevicepollms <50-1000>       - Sensor hardware poll interval
imuorientationmode <0-8>        - Orientation mode
imuorientationcorrection <0|1>  - Apply orientation correction
imupitchoffset <-180..180>      - Pitch offset correction
imurolloffset <-180..180>       - Roll offset correction
imuyawoffset <-180..180>        - Yaw offset correction
imuaddress [addr]               - IMU address; next openimu (BNO055: 0x28, 0x29 with ADR
                                  high; Adafruit 4517 LSM6DSOX: 0x6A, 0x6B with SA0 high)
imumagaddress [0x1C|0x1E]       - Adafruit 4517 builds: the LIS3MDL magnetometer's address
imubus <0|1>                    - The bus the IMU is on (both 4517 chips are checked)
imutapthreshold [50-4000]       - Tap threshold in mg (default 1300 on the 4517, 300 on the
                                  BNO055; a 4517 with an LSM6DSOX uses 500 on its chip's tap
                                  engine while the setting is at its default); lower catches
                                  softer taps
imutapmaxms [5-500]             - Longest a tap may last (default 120 ms; longer is handling)
imutapringms [0-500]            - A knock this soon after a tap is its ringing (default 80 ms)
imutapsideaxis [x|y|z]          - The axis a side tap hits along (default y)
imutapsideratio [10-1000]       - Side tap: that axis is at least this % of the largest other
imutapteach [side|face|clear|status] - Teach side and face with 5 knocks each (used once both
                                  are taught, in place of the two above); clear forgets them.
                                  A shake (imuinputshake) teaches both in its configuration
imutaptrace [json|clear]        - Every recent knock: how hard, how long, why it did or did
                                  not count, with a tuning hint per kind of miss
imutapshock [0-3]               - Adafruit 4517 with an LSM6DSOX: its chip's tap engine
imutapquiet [0-3]                 (shock and quiet windows)
```

With the Adafruit 4517 (`IMU_DEVICE_TYPE 2`: LSM6DSOX accelerometer and gyroscope, LIS3MDL
magnetometer) the firmware fuses the readings itself at 50 Hz; `imudevicepollms` sets how often the
reading readers see is refreshed, and the motion events see every sample. Keep the board still for
about a second after `openimu`: the gyroscope's offset is measured then, and the first reading comes
after it (a board that moved is measured again, for up to 5 s; after that the offset is left at zero
and yaw drifts faster). Taps and drops are detected by the LSM6DSOX itself. `closeimu` powers both
chips down. The magnetometer is read (`mag` in
`imuread json`) but not calibrated yet, so yaw counts from the start and drifts slowly (`imuread`
says "Yaw (relative)"); pitch and roll are absolute. Pitch is positive when the board's +X end
rises, roll when its +Y edge rises, and yaw grows clockwise seen from above.

Taps found by the firmware: the 4517's LSM6DS3TR-C streams its accelerometer at 416 Hz to a
software knock detector, and in a build with the IMU as the input device (`INPUT_DEVICE_TYPE 5`)
the BNO055 is read every 10 ms (its fusion rate) for the same detector: each read is the
accelerometer and the fusion's gravity (12 bytes), with the rest of the reading (orientation,
heading, gyroscope, magnetometer, calibration) every 100 ms. A BNO055 build without IMU input is
read every `imudevicepollms` as before, with no tap detection of its own. The BNO055 filters its
accelerometer at 62.5 Hz, so a knock reads about a third as strong as on the 4517: its default
threshold is 300 mg against the 4517's 1300 mg. To tune it, tap the device the way it will be used
and run `imutaptrace`: each knock is listed with its peak, length and verdict (`tap`, `soft` under
the threshold, `long` over `imutapmaxms`, `ring` inside `imutapringms`), and a hint names the
setting that would have counted the missed ones. `imustatus` says where taps come from ("taps
found by the firmware in the 416 Hz readings", or 100 Hz on the BNO055).

Every surface marks such a yaw: the OLED IMU page shows `Yrel:` and no heading line, the web card
"Yaw (relative)", the G2 lens leaves yaw out of its row and writes `rel` in its readout, and
`imuread json` carries `"hdg":false`. `imustatus` says which chip the build reads, where it is, and
whether the gyroscope offset of this start was measured on a still board (`Gyro offset: measured
while the board was still`) or not taken because it moved; in that case hold the board still and
run `closeimu`, then `openimu`.
</details>

<details>
<summary><strong>apds - APDS9960 gesture/proximity/color sensor</strong></summary>

```
openapds                        - Start APDS9960 sensor
closeapds                       - Stop APDS9960 sensor
apdsread                        - Read sensor status and data
apdsmode <color|proximity|gesture> [on|off]  - Enable/disable a mode
apdscolor                       - Read color/RGB values
apdsproximity                   - Read proximity value
apdsgesture                     - Read gesture (up/down/left/right)
apdsautostart [on|off]          - Auto-start on boot
```
</details>

<details>
<summary><strong>gps - PA1010D GPS module</strong></summary>

```
opengps                         - Start GPS module
closegps                        - Stop GPS module
gpsread                         - Read current location, speed, and heading
gpsautostart [on|off]           - Auto-start on boot
gpslog [interval_ms]            - Start GPS track logging (persists across boots)
```
</details>

<details>
<summary><strong>rtc - DS3231 precision RTC</strong></summary>

```
openrtc                         - Start RTC
closertc                        - Stop RTC
rtcread [status|temp]           - Read time or temperature compensation
rtcset <YYYY-MM-DD HH:MM:SS> [utc|local]
                                - Set the RTC chip and the system clock: local time unless utc
                                  follows (or a unix timestamp, which is UTC); years 2020-2099
rtcsync [to|from]               - Copy time RTC -> system (to, the default) or system -> RTC (from)
rtcautostart [on|off]           - Auto-start on boot
```
</details>

<details>
<summary><strong>presence - STHS34PF80 IR presence/motion sensor</strong></summary>

```
openpresence                    - Start presence sensor
closepresence                   - Stop presence sensor
presenceread                    - Read presence, motion, and temperature data
presencestatus                  - Show sensor status
presenceautostart [on|off]      - Auto-start on boot
```
</details>

<details>
<summary><strong>fmradio - RDA5807 FM radio</strong></summary>

```
openfmradio                     - Start FM radio
closefmradio                    - Stop FM radio
fmradioread                     - Read tuner status
fmradiotune <MHz>               - Tune to frequency (e.g. fmradiotune 101.5)
fmradioseek [up|down]           - Seek next station
fmradiovolume <0-15>            - Set volume
fmradiomute [on|off]            - Mute (bare or on) or unmute (off) audio
fmradioautostart [on|off]       - Auto-start on boot
```
</details>

<details>
<summary><strong>servo - PCA9685 servo controller</strong></summary>

```
servo <channel> <angle>         - Move servo to angle (degrees)
pwm <channel> <value> [freq]    - Set raw PWM output
servoprofile <ch> <minPulse> <maxPulse> <centerPulse> <name>  - Configure servo profile
servolist                       - List configured servo profiles
servocalibrate <channel>        - Enter calibration mode for a channel
```
</details>

<details>
<summary><strong>encoder - Adafruit seesaw encoder board (5752 / 4991)</strong></summary>

```
openencoder [n]                 - Open the board (admin)
closeencoder [n]                - Close it; the pixels go dark (admin)
encoderstatus [n] [json]        - Connection, product, pixel count, address, bus, brightness
encoderautostart [n] [on|off]   - Open after boot (admin)
encoderaddress [n] <address>    - I2C address 0x49-0x50 (5752) or 0x36-0x3D (4991), at the next open (admin)
encoderbus [n] <0|1>            - I2C bus, after a reboot (admin)
```
Its pixels take the LED commands with the `encoder` target (`ledcolor encoder red`); board n is
`encoder<n>` (`ledcolor encoder2 red`). `n` is the board, 1-4 (left out: board 1).
</details>

<details>
<summary><strong>input - Gamepad / ANO encoder</strong></summary>

The physical input controller is chosen at build time with `INPUT_DEVICE_TYPE`
(`0`=none, `1`=Seesaw gamepad, `2`=ANO rotary encoder; the P4 boards set `3`,
the P4X-EYE wheel and buttons, and `4`, the Waveshare GT911 touch panel, in
their own feature files). The gamepad and the encoder are mutually exclusive -
both hang off STEMMA QT and would collide. Start/stop and
auto-start are device-agnostic; only the read and tuning commands are
driver-specific.

```
openinput                       - Start the input device (gamepad or ANO encoder)
closeinput                      - Stop the input device
inputautostart [on|off]         - Auto-start on boot
inputdevicepollms <10-1000>     - Poll interval

--- Seesaw gamepad (INPUT_DEVICE_TYPE=1) ---
gamepadread                     - Read joystick axes and button states

--- ANO rotary encoder (INPUT_DEVICE_TYPE=2) ---
anoencoderstatus [json]         - Bus, address, settings and whether it is open
anoencoderread [json]           - Read the wheel position and the buttons held
anoencoderi2caddr <0x49..0x50>  - Set the I2C address (applies at the next openinput)
anomount [0|90|180|270] [mirror] - How the ring sits against the screen (default 180, the
                                  breakout as usually assembled); mirror swaps LEFT/RIGHT and
                                  reverses the wheel
inputbus <0|1>                  - The bus the input device is on (applies at the next openinput)
```

ANO buttons on the OLED: the wheel scrolls up and down, IN is A (select), LEFT is B (back),
DOWN is X and UP is Y. A RIGHT tap is SELECT (Quick Settings outside the menu, autocomplete in
the keyboard), sent when RIGHT is released; holding RIGHT and pressing IN is START, with no
SELECT first. A tap shorter than one poll (`inputdevicepollms`, 90 ms by default) still counts.
The address is the A0-A2 jumpers' (0x49..0x50, hex or decimal); an address or a bus that another
device of this build uses there is refused (`anoencoderi2caddr`, `inputbus` and the open), and
`anoencoderread` answers an error until the encoder is open (`openinput`, or `inputautostart on`
for every boot, with or without the OLED).

The motion sensor as the input device (`INPUT_DEVICE_TYPE 5`, with either IMU chip): side taps
are A (1), B (2), Y (3) and X (4); face taps are START (2) and SELECT (3); tilting from the centre
pose is the joystick, and a sustained shake starts the configuration (below). `imuinputread [json]`
shows what it makes of the motion, `imuinputtapms`,
`imuinputtilt`, `imuinputmount` and `imuinputlearn` tune it, and `imutaptrace` (under imu) shows
every knock. On the BNO055 the input reads the chip every 10 ms; the tap and tilt rules see a
sample every 20 ms on both chips, and every tap reaches them.

**Configuring by shaking.** Shake the device for about a second, then follow the screen; one
message is updated in place as you go:

1. "Set the sign down and hold still": set it down the way you will use it and keep it still for
   3 s ("Hold still: 3, 2, 1"). That pose becomes the tilt's centre. Never still within 20 s:
   "Configuration cancelled: it never held still".
2. "Knock the side 5 times": knock the side 5 times, a second or so apart, the way you will use it
   ("Side: 2 of 5").
3. "Knock the top 5 times": knock the top (the face) 5 times ("Top: 3 of 5").
4. "Configured: side and top 64 deg apart", or a warning: the side and top are under 25 degrees
   apart (they can't be told apart), the top knocks pointed opposite ways, or some knocks would sort
   as the other surface. The values are saved even with a warning: shake to configure again.

Nothing changes until the last top knock: only then do the new centre and both taught surfaces
(as `imutapteach` would teach them) take effect. A knock stage without its 5 knocks within 30 s
cancels the whole configuration ("No 5 knocks on the side in 30 s: configuration cancelled"), and
the previous centre and surfaces stay. The knocks in the configuration press no button. Shaking
the device while it runs cancels it ("Configuration cancelled", nothing changes); that shake does
not start a new one: let the device rest 2 s, then shake again. `imuinputshake off` turns the
whole thing off (a shake then does nothing); `imuinputread json` shows the stage (`configStage`,
`configKnocks`) and how the last one ended (`lastConfig`). With an IMU whose own chip finds the
taps (the LSM6DSOX on a 4517) the knocks carry no direction, and the configuration is the tilt
centre only. `imutapteach` waits while a configuration runs.

**Teaching side and face by command.** Out of the box a knock is a side tap when it hits mostly along one
axis (`imutapsideaxis`, `imutapsideratio`), which suits the meeting sign. Where that does not
work (on the pod side knocks come either way round), teach the device its two surfaces, by the
shake configuration above or by command (both teach and judge the surfaces the same way):

1. Open the IMU (`openinput` or `openimu`).
2. `imutapteach side`, then within 30 s knock the side 5 times, the way you will use it, a second
   or so apart. The screen counts them ("Knock the side: 2 of 5"); `imutapteach status` shows the
   same. These knocks press no button.
3. `imutapteach face`, then knock the face 5 times.
4. `imutapteach status`: the side's axis, the face's direction and how many degrees apart they
   are. Under 25 degrees the two can't be told apart (a warning says so: teach both again,
   knocking the middle of each surface). The message at the end of a step also warns when the face
   knocks pointed opposite ways or some of the step's knocks would sort as the other surface.
5. Test: knock and run `imutaptrace`. Each tap shows `side` or `face` and `cos s/f`: how well it
   lines up with the side's axis (either way round, 0 to 1) and with the face's direction (-1 to
   1, negative when it points away from the face). The face wins when its value is the larger; a
   close call (say 0.81/0.78) is a knock between the two.

The face keeps its sign and the side does not: on the pod a face knock always hits the same way,
while side knocks come either way round, some pointing straight against the face. Teaching one
surface again replaces only that surface; a step that does not get its 5 knocks within 30 s
changes nothing. `imutapteach clear` forgets both and goes back to the ratio rule. The taught
surfaces are saved settings (`imuTapSideTaught`, `imuTapFaceTaught`, shown in the settings but set
only by `imutapteach`), so they survive a restart.

> `opengamepad`, `closegamepad`, and `gamepadautostart` no longer exist - they
> were replaced by the device-agnostic `openinput` / `closeinput` /
> `inputautostart` when the ANO encoder was added.
</details>

---

## Per-Module Notes

### VL53L4CX (ToF)
Supports up to 4 simultaneous distance measurements. Range up to 6m. Polling rate configurable via settings (`tofPollingMs`, default 220ms).

### MLX90640 (Thermal)
32x24 IR thermal camera. Web UI displays interpolated heatmap with HSL color mapping. Configurable palette, upscale factor, and frame rate. High memory footprint - uses PSRAM.

### IMU (motion sensor)
One chip per build (`IMU_DEVICE_TYPE`). The BNO055 fuses accel, gyro and magnetometer on the chip (NDOF mode) and is read at 0x28, or at 0x29 (`imuaddress 0x29`) when its ADR pin is high. `imuread` shows orientation (yaw/pitch/roll in degrees), acceleration (m/s²), gyro (rad/s), magnetometer (µT) and temperature; `imuread json` adds `mag` and the chip's calibration byte `cal`. The readings are the chip's own: the mounting correction (`imuorientationcorrection`, `imuorientationmode`, `imuPitchOffset`, etc.) is off by default, and nothing clamps the stored pitch (the web page's 3D view clamps only its drawing). Starting the BNO055 takes about a second and never holds the I2C bus while it waits, so the OLED and the other devices on the same bus keep working; a start that fails says why (no answer at the address, another chip there, no answer after its reset).

### APDS9960
Three independent modes: color/RGB (`apdscolor`), proximity (`apdsproximity`), gesture up/down/left/right (`apdsgesture`). Each can be run independently.

### GPS (PA1010D)
NMEA output parsed for lat/lon/speed/heading. Track logging to LittleFS. Offline map viewer in web UI.

### FM Radio (RDA5807)
Tune, seek up/down, set volume, mute. `fmradiotune <frequency>` - e.g., `fmradiotune 101.5`.

### Encoder board (Adafruit 5752 / 4991)
An Adafruit seesaw encoder board on I2C, used for its RGB pixels, for example as a meeting-room
status sign. Two boards are supported, told apart by the product id the board reports:

| Board | Pixels | Default address | A0/A1/A2 jumpers |
|---|---|---|---|
| 5752 I2C Quad Rotary Encoder | 4 (one under each knob) | 0x49 | 0x49 to 0x50 |
| 4991 Rotary Encoder with NeoPixel | 1 | 0x36 | 0x36 to 0x3D |

The knobs, push switches and INT pin are not used. Build it in with `CUSTOM_ENABLE_ENCODER=1` at
`I2C_FEATURE_LEVEL 4` (`tools/build_config.py` offers it as "Encoder board" on the FeatherS3,
FeatherS3 FE, Feather ESP32 V2, QT Py ESP32 and XIAO ESP32-S3; the P4 boards' `features json` has no
room for its row; it is off by default everywhere).

Wiring: a STEMMA QT cable from the board's I2C port. Power it from 3V3 (VIN takes 3-5 V); both
breakouts have their own 10K pull-ups. On the XIAO ESP32-S3 the external I2C bus is D4/D5, and the
camera keeps the other I2C controller, so a XIAO build with the camera needs the camera's SCCB on
controller 0 (or the camera off). The A0, A1 and A2 jumpers add 1, 2 and 4 to the default address.
The device opens the address `encoderaddress` saves (0x49 unless changed), so a 4991 needs
`encoderaddress 0x36` (or its jumpered address) before `openencoder`.

0x36 is also the MAX17048 fuel gauge on the FeatherS3 and FeatherS3[D]'s I2C1. A 4991 on those
boards goes on I2C2 (`encoderbus 1`, then a reboot) or gets its A0 jumper closed (0x37,
`encoderaddress 0x37`); `encoderaddress 0x36` on the fuel gauge's bus is refused, and the device
never opens that address there. The same holds for every other device built into the firmware on
that bus: the OLED (0x3C/0x3D), the APDS9960 (0x39), the gamepad (0x50) or the ANO encoder (its
address setting). `encoderaddress`, `encoderbus` and the open refuse the address with one line that
names the device using it, for example `Error: 0x36 on bus 0 is in use by MAX17048 (LiPo Fuel
Gauge).` Every other bus command (`oledbus`, `fuelgaugebus`, `inputbus`, `imubus`, `tofbus`, ...)
checks the same way: a bus where any address the device uses (both of the OLED's, each chip of a
two-chip board) is taken by another device is refused, and the setting keeps its value. Before it claims a board the device reads the product id (one
register read, no reset), so a fuel gauge, an ANO encoder or a gamepad at the same address is left
alone. `i2cscan` reads the product id only where two devices of different products can share the
address (the encoder's configured address, 0x49 with an ANO or gamepad build), and names the
board "Encoder (Adafruit 5752 ...)" or "Encoder (Adafruit 4991 ...)".

Up to four boards can be used at once. Board 1 is the one every command above reaches without a
number; boards 2-4 take their number right after the command word, and a setter takes it before
the value:
```
encoderaddress 0x36          # board 1 (one word: board 1's value, as before)
encoderaddress 2 0x37        # board 2
openencoder
openencoder 2
encoderstatus 2 json
closeencoder 2               # board 1 stays lit
encoderautostart 2 on        # board 2 opens after boot too
```
Boards 2-4 have no address until one is set, and are not opened before (`openencoder 2` says to
set one first; `encoderaddress 2 0` unsets it again). Two boards cannot share an address on one
bus: the second is refused with `Error: 0x36 on bus 0 is in use by Encoder (instance 1).` Each
board has its own connection, colours, brightness and start at boot, and its events are named
`Encoder 2`. An event trigger on `Encoder` also fires for `Encoder 2` (triggers match by
substring). The web settings page lists every board's settings in the encoder module. The LED
commands reach board 1 through `encoder` and board n through `encoder<n>`: `ledcolor encoder2 red`,
`ledcolor encoder2:1 green`, `ledeffect encoder3 pulse red`, `ledclear encoder2`,
`ledbrightness encoder2 30`. `ledstatus` lists board 1 and every board 2-4 that has an address.

`openencoder` (or `encoderautostart on` and a reboot) opens it. Then the LED commands reach it:
`ledcolor encoder green`, `ledcolor encoder:3 red`, `ledclear encoder`, `ledeffect encoder pulse
red`, `ledbrightness encoder 30` (saved). A pixel number past the board's count is refused with a
reply naming the count. An effect shows the pixel's color again when it ends. The device writes to
the board only when the colors change, at most about 30 times a second, and skips a frame instead of
waiting when the bus is busy. A board that is missing at boot logs one line and boot goes on; a
board that stops answering closes itself and is started again on the sensor retry schedule. While
it is not connected, LED commands to it answer that it is not connected and, for a board that is
meant to be open, start a reconnect (at most every 2 s). `ledstatus` shows every pixel.

As a status sign from automations (here a presence sensor in the room):
```
automation add name=roombusy type=event on=presence_detected commands="ledcolor encoder red" enabled=1
automation add name=roomfree type=event on=presence_cleared commands="ledcolor encoder green" enabled=1
```
From MQTT, publish the command envelope
`{"user":"<user>","pass":"<password>","cmd":"ledcolor encoder green"}` to `<base>/command` (with an
account allowed to run the command); the reply arrives on `<base>/response`. Add `"id"` (text of
at most 32 bytes or a whole number) and the reply carries the same `id`, so several clients can
share the response topic.

### Even Realities G2 Glasses
BLE client for Even G2 temples (`openg2` / hijack menus / Apps -> Health). Requires
`ENABLE_G2_GLASSES`. See the `g2` / `g2health` / `ring*` command sections above.
R1 ring connect and vitals share the same Bluetooth central stack. A ring or
temple hold on a HardwareOne page is an input of its own; QuickNote uses it
([QUICKNOTE.md](QUICKNOTE.md)).

---

## License

HardwareOne is licensed under the PolyForm Noncommercial License 1.0.0: you may use,
change and share it for any noncommercial purpose. See [LICENSE.md](../LICENSE.md).
Bundled third-party code keeps its own licence; see [NOTICE.md](../NOTICE.md).

---

> ## Quick start: [QUICKSTART.md](QUICKSTART.md)
> ## Overview: [README](../README.md)
