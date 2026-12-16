# Security policy

Hardware One is maintained by one person in spare time. This page says how to report a
vulnerability privately, what to expect afterwards, and which security limits are already known and
documented, so you can decide where to deploy it.

## Supported versions

Only the most recent release on `main` gets security fixes. Fixes are not backported to older
releases. If you are on an older release, update first and check that the problem still happens.

| Version | Security fixes |
|---|---|
| Latest release on `main` | Yes |
| Older releases | No; update to the latest release |

## Reporting a vulnerability

**Do not open a public issue for a security problem.**

Report it privately through GitHub: on the repository's **Security** tab, choose **Report a
vulnerability**. Only the maintainer sees the report.

Please include:

- the firmware version (first line of `status`) and the board or deployment profile;
- which interface is involved (web UI/HTTP, BLE console, phone pipe, ESP-NOW mesh, MQTT, OTA,
  serial console, the recovery updater);
- the steps to reproduce, and what an attacker needs (same network, BLE range, physical access);
- any proof of concept, with passwords, Wi-Fi passphrases, tokens and keys removed.

### What to expect

This is a best-effort, single-maintainer project, so the following are aims, not guarantees:

- an acknowledgement within about two weeks;
- an assessment, and a fix or an agreed next step, after that, depending on severity and on
  whether the problem can be reproduced on hardware the maintainer has;
- credit in the release notes if you want it.

Please give a reasonable time for a fix before you publish details.

## Scope

In scope:

- the firmware in this repository (`main/`, `components/hardwareone/` and the other first-party
  components), including the web UI, the command system and its permission checks, BLE, ESP-NOW,
  MQTT and OTA;
- the recovery updater (`tools/updater/`) and the OTA tooling (`tools/ota/`);
- the build and configuration tools under `tools/`.

Out of scope:

- the limits listed under [Security posture](#security-posture) below, unless you find a way past
  them that is not described there;
- vulnerabilities in upstream ESP-IDF, arduino-esp32 or other third-party components, unless they
  are caused by HardwareOne's local patches or configuration (report upstream problems to the
  upstream project);
- attacks that need a modified firmware image to be flashed onto the device.

## Security posture

Hardware One is built for a **trusted local network**: your own Wi-Fi, your own phone and your own
paired devices. The limits below are known, and are part of the current design. They are listed
here so you can choose a deployment with them in mind.

### Network and web UI

- The web UI is served over plain **HTTP by default**. Over HTTP, logins and session cookies can be
  read by anyone who can see the traffic on your network.
- HTTPS is compiled into the board profiles but is a setting, **off by default**: `httpsenabled 1`
  turns it on at the next web server start, and a self-signed certificate is made if none exists.
  With HTTPS on, port 80 only redirects to `https://`, and if HTTPS cannot start the web UI stays
  off (serial and the OLED say why) instead of falling back to plain HTTP. HTTPS is **compiled out**
  of `feather_esp32_v2` (no IRAM room) and of every deployment (`headless`, `pocket_assistant`,
  `handheld`), which serve HTTP only.
- The certificate is self-signed, so browsers warn once and do not keep the HSTS header for an IP
  address; the port-80 redirect is what moves them to HTTPS.
- The first-boot **Import from Backup** upload is plain HTTP unless HTTPS was already set up. Anyone
  on the network path can read it (account password hashes, settings, the device fingerprint) or
  change it on the way. Do the import on a trusted network.
- The Migration Tool saves backups encrypted with a passphrase you choose (PBKDF2-SHA256, AES-256-GCM),
  so a copied `.hwbackup` file is useless without it. The bundle still crosses the network as the
  device sends it. A backup holds the accounts and keys as they were when it was made, and restoring
  it brings them back. After changing passwords because of a suspected leak, delete older backups and take a new one.
- Outbound TLS (the LLM gateway, the phone pipe and MQTT) offers only forward-secret AES-GCM suites
  and checks certificate dates once the clock is confirmed. Until a time source sets the clock the
  dates are skipped (the chain and host name are still checked), so a dark-booted device can still
  connect.
- Host names ending in `.local` (an NTP server or agent URL) are resolved by multicast DNS, which any
  device on the network can answer. Use an IP address, or HTTPS with a CA, for hosts that matter.
- ESP-NOW pairing beacons, pair requests, route adverts and heartbeats sent before a session is up are
  signed with the mesh key but not encrypted: anyone nearby can read the device name, role, uptime
  and free heap in them. Traffic between two devices with an active session is encrypted.

### Credentials at rest and physical access

- **Flash encryption is off by default.** It is on in the `feathers3_fe` profile, and an ordinary
  ESP32-S3 or classic ESP32 board build can opt in with `tools/build_board.sh <board> --encrypted`
  (docs/BOARD_SWITCHING.md); both use the same limited form described below. Every other build
  has flash and NVS encryption off and prints a configure warning saying so. The P4 boards,
  recovery-OTA layouts other than `feathers3_fe`, and the deployments have no encrypted option.
- `feathers3_fe` and `--encrypted` builds are **experimental**, and their first boot on a chip
  **burns eFuses and encrypts the flash in place, irreversibly**. They use Development-mode flash
  encryption without secure boot.
  That stops a plain read-out of the flash, but the USB download mode stays open, so someone holding
  the board can flash their own code and use it to read the decrypted credentials. It does not
  protect a lost or stolen device.
- On the other boards, **anyone holding the device can read its stored credentials** by reading the
  flash over USB. `settings.json` is encrypted with a key derived from the chip's eFuse MAC and the
  flash chip's unique ID (or, on a board whose flash ID cannot be read, a random key kept in NVS;
  never from the MAC alone), and both can be read from the board itself. That ties the file to one
  device; it does not protect it against someone holding the board.
- The Wi-Fi driver keeps its configuration in RAM only (`CONFIG_ESP_WIFI_NVS_ENABLED=n`), so it
  does not write the network passphrase to the `nvs` partition. A board that ran older firmware
  keeps any old driver entries until `factoryreset all` or a flash erase. On the ESP32-P4 boards
  Wi-Fi runs on the ESP32-C6 through ESP-Hosted; the C6 side has not yet been checked with a flash
  dump.
- On every profile, `feathers3_fe` included, treat a lost or stolen device as a disclosed Wi-Fi
  passphrase and disclosed account passwords: change them.
- **Logs on the SD card are sealed** with a device key (ChaCha20-Poly1305, one random nonce per
  row; the key is a random 256-bit value in NVS). The system logs, sensor, track and automation
  captures, the system log, the boot debug file and saved transcripts on the card cannot be read
  without that key, and no row can be made or changed without it, so a card that leaves the device
  alone does not give up its logs.
  - Each row is bound to the kind of file it was written into: the system logs, the boot debug
    files, the capture folder, one account's transcript folder, or (anywhere else) the exact
    path. The device opens a row only when it is read at a path of that kind. Someone who takes
    the card out, copies another account's transcript or the command audit to a place their own
    account may read, and puts the card back, gets `[undecryptable row]` from every viewer.
  - A line in a sealed file that is not a sealed row (apart from the mark and the column or `#`
    header lines directly after it in a capture) was not written by the device. The viewers show
    it as `[unsealed line]`, and the track loader ignores it.
  - Paths on the card have one spelling for the permission rules and for the card alike: another
    letter case of a protected folder, a backslash, a trailing dot or space, a short 8.3 name and
    any character outside ASCII are refused before anything is opened.
  - What this does not give: the key is on the device, and with flash and NVS encryption off
    someone holding the **device** can read it. File names, sizes, dates, the mark line and the
    header lines of a capture are in clear, and someone with the card can put header-style lines
    there. Whole rows can be deleted, reordered, or copied between files of the same kind (two
    system logs, two files of one account) without detection, and a whole file can be replaced by
    a plain one, which the viewers show as plain text; a sealed log is not a tamper-proof record.
    QuickNotes, recordings, pictures, videos and raw speech input on the card are **not** sealed.
    Log files on internal flash are plain unless capture encryption seals them. There is no key
    backup: after a flash erase the card's logs cannot be read by anything.

### MQTT

- **A command envelope carries the account password.** Commands sent to `<base>/command` are
  `{"user":…,"pass":…,"cmd":…}`, so anyone who can read that topic on the broker, or the traffic to
  it, has the password and can run whatever that account may run. Protect it with TLS to the broker
  (`mqtttlsmode 2` with the broker's CA in `mqttcacertpath`; without a CA, MQTT does not connect) and broker access rules that let only trusted clients publish to
  `<base>/command` or read it.
- **A captured envelope can be sent again**, and the device does not check for that (no nonce or
  time window): whoever holds the envelope already holds the password, so a replay check would
  protect nothing. TLS and the broker's access rules are the safeguard.
- **Retained commands are refused.** A broker hands a retained message over again every time the
  device subscribes, which would run the command again at each reconnect. A command delivered as
  retained is never run; the device answers on `<base>/response` with an error. (A broker passes
  a retained publish to an already-connected device as an ordinary message, so that one delivery
  runs once.)
- Every MQTT client of the configured broker shares one login lockout: a client that keeps sending
  wrong passwords also locks out MQTT commands with the right one until the lockout ends.

### Bluetooth

- **There is no BLE link-layer security.** The firmware sets up no BLE pairing, bonding or link
  encryption, and the phone pipe declines link-layer pairing requests. Protection comes from the
  application layer instead:
  - The BLE console requires a login by default (`bluetoothRequireAuth`).
  - The BLE console accepts only the app-layer Secure Channel; plaintext commands are refused. The
    app console server does not start until a passphrase is set with `blesecret` (`openconsole`,
    `blemode server` and the boot autostart refuse without one), and clearing the passphrase
    disconnects the console's clients and refuses every new one.
  - The BLE server does not start at boot unless you turn it on (`bluetoothAutoStart`, off by
    default).
- **Even Realities G2 glasses and the R1 ring are trusted by Bluetooth address, or by advert name
  when no address is saved.** After pairing, reconnection accepts only the saved address of each
  temple. When a side has no saved address, it is found by its advertised name pattern. A nearby
  device that copies a saved address, or that advertises a matching name before the address is
  saved, could be accepted as the glasses or ring. The glasses session handshake carries no secret,
  so such a device, in range while the real glasses are off or away, would be treated as the
  glasses: it could drive the glasses menu as the account that paired them (the Users, Settings and
  Files pages, terminal permission answers, QuickNotes). This is an accepted limit for now; it has
  not been demonstrated on hardware.

If you need more than this (an untrusted network, untrusted people within Bluetooth range), use a
build that includes HTTPS and turn it on (where HTTPS is compiled out, the web UI stays plain HTTP),
and keep the device on a network you control. No
profile protects the stored credentials of a device that is lost: change the passwords.
