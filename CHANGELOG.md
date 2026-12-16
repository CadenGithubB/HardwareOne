# Changelog

All notable changes to this project are documented here. The format follows
Keep a Changelog (https://keepachangelog.com) and this project uses
Semantic Versioning (https://semver.org).

Entries for 0.96.1 and earlier were backfilled from git history (this repo had
no tags or releases before 0.96.2); they are terse, commit-grounded summaries,
dated from each version's commit. Dates are YYYY-MM-DD.

## [1.1.0] - 2026-12-15

A security update. It closes the gaps a penetration test of 1.0.0 found: tighter account rights,
safer automations, a restore code for importing a backup, HTTPS built in (off until you turn it on)
and stricter TLS to outside servers. After updating: set both recovery passwords again
(`otapin <wifi-password> <http-password>`), add the receiver's login to mesh file pushes that go to
a device other than the bond partner, change a saved `mqtttlsmode 1` to `2` with a CA file, and use
the current Migration Tool. Every device in a mesh needs this version for file pushes.

**Added**
+ HTTPS is compiled into the board builds (not the Feather ESP32 V2, which has no room, and not the
  deployments). It stays off until `httpsenabled 1`, then applies at the next web server start.
+ With HTTPS on, port 80 only redirects to `https://`, and HTTPS replies send
  `Strict-Transport-Security` (one day).
+ The `https_start_failed` event, with a notice on serial and the OLED, when HTTPS cannot start.
+ An 8-digit restore code for Import from Backup, shown on serial and the OLED. The upload needs
  it; 10 wrong codes close the upload until `newcode` on serial or choosing Import again.
+ `tools/build_board.sh <board> --encrypted` builds an ESP32-S3 or classic ESP32 image with flash
  and NVS encryption (no secure boot). Its first boot burns eFuses for good.
+ A build without encryption prints a warning that stored credentials can be read from the flash.
+ Web pages send `X-Frame-Options: DENY`, `X-Content-Type-Options: nosniff` and
  `Referrer-Policy: same-origin`; JSON replies send `nosniff`.
+ A limit of 64 automations. A 65th is refused, and so is a restore that holds more.

**Changed**
+- Editing an automation: any admin could -> only its owner or a super admin can. Admins can still
   enable, disable, run and delete any automation.
+- Automations could store a command with a password (`useradd`, `wifiadd`, `login`,
   `espnowremote` and the like) -> such a step is refused when saved or restored.
+- An automation that runs automations looped without end -> it stops 4 levels deep.
+- Yearly dates that do not exist and intervals of 0 or under 1 s were stored -> they are refused.
+- The event cooldown covered the last 16 automations to fire -> it covers all of them.
+- After a wrong future clock was corrected, next runs stayed in the future -> they are pulled back.
+- `GET /api/cli/logs` (every account's commands and replies) was open to any user -> admin only.
+- `clear` from a non-admin wiped the shared CLI history -> it clears only that user's screen.
+- Per-user settings files and the pending account list (they hold password hashes) could be read
   by any admin -> super admin only.
+- Key and certificate files in `/system/certs` could be read by any admin -> super admin only.
+- Users and guests could create files with key-like names (`.pem`, `.key`, `.crt`) -> only admins.
+- `/api/files/stats` skipped the admin-only path check -> it applies it.
+- A `#fragment` or a full `http://host/...` request line could slip past the admin and guest
   checks -> the checks read the path the way the web server routes it.
+- `POST /login` and `POST /register/submit` accepted forms from other sites -> a foreign or `null`
   Origin gets 403. Requests with no Origin (scripts, `curl`) work as before.
+- A password change kept other web sessions signed in -> it signs out every web session of the
   account; sign in again with the new password.
+- `/api/cli/batch` and `/api/bond/cli/batch` took any number of commands and ran without a time
   limit -> at most 256 commands, 60 s, and no `wait`.
+- With HTTPS on, a start that failed fell back to plain HTTP -> the web UI stays off, and
   `certgen` + `openhttp` or `httpsenabled 0` + `openhttp` fix it. A missing certificate is made at
   start; a certificate and key that do not match are refused.
+- `certgen` dated the certificate from any clock -> from the clock only when the RTC, the CM5 or
   `timeset` set it, otherwise a fixed 2024-2034 window.
+- The LLM client, the phone pipe and MQTT offered older cipher suites and never checked
   certificate dates -> only forward-secret AES-GCM suites, and dates are checked once the clock is
   confirmed. A server that offers only CBC or static-RSA suites no longer connects.
+- `mqtttlsmode 2` without a CA quietly dropped the certificate check -> it refuses to connect.
   A CA file over 64 KB, or with no certificate in it, is refused.
+- `mqtthost` took any text -> a host name or IP only (no scheme, port, `/` or `@`).
+- A topic from the broker could fire a new-sensor event on every new name -> at most 4 a minute.
+- The SNTP client took any reply -> only one from the server it asked, for its last request. An
   NTP time reaches the RTC chip only when it agrees with the clock already running.
+- One recovery password for both the access point and its HTTP page -> two that must differ:
   `otapin <wifi-password> <http-password>`, or `setpsk` and `setpin` in the updater (1.2.0). The
   recovery network starts only when both are set.
+- `espnowsendfile` and `imagesend` to a device that is not the bond partner needed no login ->
   they take the receiver's login: `espnowsendfile <device> <user> <pass> "<path>"`. Such pushes
   are limited to one file at a time and 1 MB waiting per sender; the web Send File panel and the
   OLED file browser ask for the login.
+- A relayed ESP-NOW frame longer than one radio frame overflowed a buffer -> it is refused.
+- ESP-NOW's hidden channel-parking access point was open -> it gets a random WPA2 key at start.
+- ESP-NOW capture to SD kept frames from any device without limit -> paired devices only, 64 MB
   per boot.
+- `blesecret <new>` left app clients connected with the old passphrase -> it disconnects them.
+- The Wi-Fi driver kept a second, plaintext copy of the network password in NVS -> it does not.
+- A restore accepted any account list, certificate and automation owner -> it refuses account
   names outside the username rule, a certificate this device did not seal, and automations owned
   by `system`.
+- `factoryreset all` reported success without checking -> it checks that NVS reads back blank.
+- `setpin` on a running recovery network kept the old credential -> the updater restarts with it.
+- Names from requests, radios and other devices reached the console, logs and OLED as sent ->
   control characters are replaced first. The command log keeps OK/FAIL for long commands.
+- Passwords stayed in freed memory -> command buffers, web form fields, the Wi-Fi config and the
   HTTPS private key are zeroed after use.
+- `/api/user/settings` took any theme -> `light`, `dark` or `system`.
+- STT Raw captures were in a folder any user could read -> `/sd/stt_raw`, admins only.
+- Repairing a recording that a power cut interrupted held up the boot (97 s for a 36 s
   recording) -> the boot is not held; the file is repaired in the background after the boot.
+- The first boot after a flash erase took about 160 s on a 24 MB storage partition -> about 27 s.
+- The Waveshare ESP32-P4 Touch LCD 5 default build did not compile -> it does; its profile turns
   off the Raspberry Pi link, power and fan features the board cannot use.

**Removed**
- `mqtttlsmode 1` (TLS without checking the broker), which never connected. Use `2` with
  `mqttcacertpath`, or `0`; `tls` now means `2`.
- The gamepad pattern as a login for the web, MQTT, Bluetooth, serial and UART. It works only on
  the OLED, and a password change or reset removes it.
- The MAC address from `/api/ping`.
- `espnowremote`, `espnowroomcmd`, `espnowtagcmd`, `espnowbrowse` and `espnowfetch` as automation
  steps. They still work as commands.
- The device key derived from the MAC alone. A board whose flash ID cannot be read uses a random
  key kept in NVS.

## [1.0.0] - 2026-11-27

The firmware version is 1.0.0. The recovery updater, phone link and mesh format keep their
version numbers; the UART link number restarts at 1.

### Security (1.0 review hardening)

- **Web request bodies.** The shared receive policy keeps its 15-second grace period and
  1 KiB/s minimum average rate, and adds a 120-second total cap. The normal request-body reader,
  file uploads and migration restores all use it. The cap is checked after a socket receive
  returns, so an individual receive can still run until its configured socket timeout.
- **Login and command refusal floods.** Untrusted control characters are made safe at the shared
  log boundary, including MQTT user names, G2 device names, ESP-NOW text and console output.
  Blank web and MQTT credentials count toward credential lockout. Repeated MQTT and serial
  lockout refusals use the same first-refusal logging gate instead of emitting a line per attempt.
- **MQTT command replay.** Broker-retained command deliveries are refused before parsing or
  command handling, so reconnecting cannot execute an old retained command. TLS and broker access
  controls remain the security boundary for captured envelopes containing reusable credentials.
- **Account-request throttling.** Web registration and CLI `userrequest` use the same submission
  path. Readiness, capacity and duplicate checks happen before PBKDF2; hashing does not hold the
  filesystem lock, and all storage checks are repeated under the write lock. Every admitted hash,
  including a successful one, consumes both per-caller and device-wide limits: 5 attempts leads to
  30 seconds, 10 to 5 minutes and 20 to 30 minutes, with a 10-minute inactivity window. Web callers
  are keyed by IP; CLI callers by transport and signed-in identity, or peer when authentication is
  off.
- **Bluetooth console deadlines.** Direct app consoles allow 15 seconds for the secure-channel
  handshake, a fixed 120 seconds to log in, and five failed handshakes before disconnect.
  Auth-disabled sessions use the configured idle policy. Ring and glasses peer links are excluded;
  phone console expiry and direct phone disconnects do not clear pairing or enrollment.

### Added (routed ESP-NOW file transfer)

- `espnowsendfile` can send over an existing multi-hop route. FILE_START, FILE_DATA, FILE_END,
  FILE_RESULT and FILE_CANCEL are relay-eligible together; the generic `espnowfetch` and
  `espnowbrowse` filesystem protocol remains direct-only.
- Routed transfers use 138-byte chunks, stop-and-wait acknowledgement for every data chunk, three
  same-chunk attempts with the same message id, and a 750 ms end-to-end acknowledgement timeout.
  Direct transfers retain their existing 194-byte paced chunks and acknowledgement behavior.
  Duplicate suppression, retry exhaustion, cancellation and route changes are handled explicitly.
  No wire layout or opcode changed.

Host validation passed 30 transfer cases and 3,589 checks under ASan/UBSan, including direct
parity, streamed and RAM receives, packet loss, retries, duplicates, CRC rejection and both
route-change directions. Physical multi-node radio testing remains separate.

### Changed (OLED commands and MQTT external sensors)

- OLED screen actions now use the shared background-command slot, including commands that return
  a verdict or reply, belong to a session, or chain a follow-up. A replaced display session drops
  its stale UI result while releasing its waiters; secret command and reply buffers are cleared.
  FM tuning and LED brightness coalesce rapid value-scroll steps instead of blocking or reporting
  `Busy`, and unsent values are discarded at a session boundary.
- MQTT external-sensor rows keep bounded fixed-size topic, name and value text in their PSRAM
  table rather than allocating Arduino `String` data from the internal heap. Truncation is
  explicit and UTF-8-aware. When all 32 rows are occupied, the least-recently-updated row is
  replaced; CLI and web readers use locked snapshots of the bounded rows.

### Fixed (review follow-ups)

- Vague command failures now name the failed operation and give a useful next action. Account,
  automation, event, notification, speech and MQTT buffer failures use the shared out-of-memory
  reply where appropriate; storage failures identify the affected settings or file instead of
  returning only `denied` or `failed`.
- The follow-up text review covered all 348 notes in the review inventory. Confirmed inaccuracies
  in command help, errors, web pages, OLED screens, sensor labels and diagnostic output were
  corrected, including stale command names, wrong defaults and paths, misleading hardware states,
  and incorrect units. Comments, intentional terminology, debug-only suggestions and entries that
  were already correct were left alone. `docs/COMMAND_REFERENCE.md` is regenerated from the
  corrected command tables.
- Map loading validates coordinate ranges and requires each map span to cover its tile grid before
  unloading the current map. Invalid dimensions can no longer cause zero/negative tile sizes or
  division by zero, and a rejected map leaves the current map loaded.
- A notification starts its per-kind cooldown only after at least one OLED, web, G2 or companion
  app sink accepts it. An event hidden by viewer policy or mutes, or one with no eligible web
  session, can no longer suppress a later visible event of the same kind. This does not change
  OLED power-save or login-idle timers.
- ESP-NOW identity key-epoch recovery also runs at boot when `settings.json` is absent or
  unreadable. The identity-only fallback can select the MAC-only key epoch after a transient
  flash-UID failure using authenticated decryption; it neither regenerates nor rewrites the
  identity, and avoids repeating selection after a successful settings load.

### Changed (formats that can grow after 1.0)

Each of these needs the matching other side: the Android app (planned 3.0.0) for the Bluetooth
items, the Pi service for the UART link. App 2.7.1 does not work with this firmware.

- **Update files.** The manifest envelope ignores keys it does not know and names its signing key
  (`signature.keyId`). The firmware and the recovery updater carry a list of trusted keys: the key
  they are built with, plus any `tools/ota/trusted_keys/*.pubkey` files on the build computer
  (local, ignored by git; the project ships no key). The signed payload gains `minReaderVersion`
  ("this update needs a newer updater") and a stored-data range (`minDataSchema`..`maxDataSchema`)
  that is compared with the schema number the device records; other reserved bytes are ignored.
- **Phone link.** The outer channel's HELLO and HELLO_ACK carry a version byte; another version
  is refused with its own REJECT (`05 04 <version>`) before any key or pairing check, and the phone
  status shows `version`, not a failed pairing. The inner HELLO and HELLO_ACK carry a 32-bit
  capability word; lengths are minimums; an
  unknown message is answered with UNSUPPORTED and skipped; unknown flag bits and error codes no
  longer end the session, except a reserved must-understand range (error 19).
- **Bluetooth console.** The console service uses the private `b7e1` id base. The data service,
  its sensor, system and event stream characteristics and the `blestream` and `bleevent` commands
  are removed (the app never used them). The secure
  channel's HELLO carries a version byte, and a mismatch is reported as such (REJECT 0x04), not as
  a wrong passphrase. A request sent as `@<id> <command>` gets exactly one reply,
  `@<id> ok <len>` or `@<id> err <code> <len>`, on the console and on the phone link's console
  stream. `versions` shows the form as `console_reply_format`. `busy` always means the command
  did not run; `reply_lost` means it ran and its reply could not be delivered. Plaintext replies
  are split to fit the negotiated packet size and are never cut.
- **Time zone.** The setting is a POSIX rule with daylight saving (`timeZone`, default `UTC0`).
  `timezone <name>`, `timezone <rule>` and `timezone list` (51 names) replace `tzoffsetminutes`.
  `time json` carries `timeZone`, `utcOffsetMinutes` and `daylightTime`. Local times are shown
  with the offset that applied at that instant.
- **UART link (Pi service).** The link number restarts at 1. Both sides announce
  `link=<n> caps=<hex>` at login, accept an equal or higher number and use the common
  capabilities. Errors are `err <code> <len>` from a fixed code table, and every event has the
  form `<name> <ver> <id>`.

Builds only: p4-portable and xiao-base pass; xiao-default and xiao-mqtt compile and link but are
over their app partition (xiao-mqtt already was); the FeatherS3 recovery pair compiles and its key
audit passes, with the main image over the 4 MB release gate. Nothing here has run on a board.

### Changed (glasses list rows are on by default)

- In a build with the glasses' QuickList rows, the rows are sent after each connect without anyone
  switching them on first (`g2 list feed off` turns that off, saved). Before, the switch was off by
  default, so after an erase the rows from an earlier setup stayed on the glasses but ticking them
  did nothing. On first connect this replaces the glasses' own list, removing items added in the
  Even app.

Builds only (p4-portable, xiao-base).

### Changed (readers that would have misread a newer release)

Found by a sweep of every wire and stored format against the 1.0 rule: data from a newer release
is refused or left alone, never called corrupt, cut or replaced.

- **Update journal** (the updater's record of an update in progress). A record may grow: 384 bytes
  or more is accepted, reserved bytes are ignored, and the checksum is the record's last four
  bytes. A record with a higher version, or one that uses a flag or state this release does not
  know, is "written by a newer updater or firmware; left as it is": nothing is committed over it
  and `otaresetjournal` refuses. The `hw1up` storage area carries the same schema number as the
  other four.
- **ESP-NOW.** The acknowledgement frame is accepted at 8 bytes or more, like every other frame.
  A credential kind or a sensor-request mode this release does not know is answered
  `unsupported`; before, the first was called a bad request and the second was acknowledged and
  ignored. The pairing reply shows the mesh slot and mesh id, no longer four bytes of a key.
- **Ring health history.** A day file from a newer release is left alone and reported once; a line
  or metric this release does not know is skipped and kept when the day is rewritten.
- **Collector segments.** A segment or record from a newer release is left exactly as it is and
  closed; only a torn tail of this release's own records is repaired.
- **Stored key names** follow the naming rule: `publicKey` and `secretKey` in the ESP-NOW identity
  file, `publicKey` in a peer's identity file, `gamepadPassword`, and `g2Glasses` / `r1Ring` for
  the saved glasses and ring. A board set up on an earlier 1.0 image and not erased loses its mesh
  identity (ESP-NOW stays off until `espnowregenidentity`, then every peer pairs again), its
  pattern passwords and its saved glasses and ring.
- A settings reply drops any value in password-record form, whatever its key.

MAC and IP addresses stay stored encrypted, as before (owner decision).

Builds only: p4-portable, xiao-base and feathers3-status-sign pass; the FeatherS3 recovery pair
compiles (main image over the 4 MB release gate, as before). The record reader, the segment scan
and the day-file reader were run on the Mac against newer, longer, torn and damaged inputs.
Nothing here has run on a board.

### Added (the mesh master finds a worker held on another channel by its Wi-Fi)

- A worker that joins Wi-Fi is held on its access point's channel. Before, if the master was on
  another channel and not on Wi-Fi itself, the two stayed apart until someone set the master's
  channel by hand. Now a master that is not joined to Wi-Fi looks for a worker it has not heard
  for 60 s: it visits the other channels for about 2.5 s in all, the held worker answers with its
  channel, and the master announces the move and takes the mesh there. Its other workers follow.
- The master does not move when it is joined to Wi-Fi, when its channel is pinned with
  `espnowchannel <1-13>`, or when another held worker already keeps the mesh. A worker that stays
  silent is looked for after 60, 120 and 240 s, then every 8 minutes.
- `espnowchannel` and `espnowstatus` name the cause on both boards, for example "p4 is held on
  channel 11 by its Wi-Fi; the mesh is on channel 1: pinned here to 1, so the mesh does not move".
  Events `channel split`, `mesh moved` and `channel split healed` record it. `espnowstatus json`
  gains `seek` and `channelSplits`.
- On the wire this uses two spare bits of the heartbeat's channel byte (held, pinned) and the
  existing probe and answer; no new message type and no version change.

Checked on three boards, a FeatherS3[D] status sign (master, no Wi-Fi), a XIAO ESP32-S3 and a
P4X-EYE (Wi-Fi on channel 11): the pinned master named the split and stayed; set to auto it moved
the mesh from 1 to 11 in about a second, the split healed in 6 s and the XIAO followed. The back-off for a switched-off worker and two held workers
were only run in the host test.

### Fixed (time, after a review of the time-zone change)

- The OLED and glasses settings pages open the time-zone row on the name of the stored rule.
  Before, the row always opened on UTC, and pressing select without scrolling saved UTC.
- A time-zone change recomputes the next run of every time-of-day, monthly and yearly automation.
  Before, the next run kept the old zone's instant once.
- Stored log lines carry the UTC offset: `[2026-11-28 08:53:52.030 -05:00] | ...`. The web log
  viewer reads the new form.
- `time json` and `ntpstatus` say `carried` for a clock that survived a restart and has not been
  set by any source since (the word `espnowtimestatus` already used); `none` means not set.
- The zone rule refuses abbreviations longer than 10 characters and a sign on a change time: the
  C library reads those differently from the firmware. The 51 built-in zones are unaffected.
- A stored rule that does not parse is logged once at boot, and `timezone` says UTC is in use.
- NTP setup no longer sets the C library's zone to UTC for a moment; the zone setting is read and
  written under one lock; `/api/system` `system_time` carries the offset.

Checked on a FeatherS3[D] status sign and a XIAO ESP32-S3: the sign takes its clock chip's time at
boot and sends it as mesh master, the XIAO takes it and shows `carried` after a restart, the parser refusals, the
automation next run across two zone changes, and the log line form. The settings editors, the web
log viewer and NTP were only built (p4-portable, xiao-base, feathers3-status-sign).

### Fixed (an erased sign can be used with taps again)

- A build with the IMU as its input device (`INPUT_DEVICE_TYPE` 5) starts the motion sensor and the
  input at boot by default. Before, both defaulted to off, so an erased board had no way to be used
  on its own: no login and no navigation until `imuautostart on` and `openinput` were typed.
- New build choice `IMU_BUS_DEFAULT` (0 = I2C1, 1 = I2C2): the bus the motion sensor is looked for
  on before `imubus` saves one. `feathers3-status-sign` sets 1, where the sign's Adafruit 4517 sits.

Builds only (feathers3-status-sign, p4-portable); the test sign was fixed by hand, not re-erased to test.

### Added (LED pages pick the light)

- The OLED LED page and the G2 glasses' LED page gain a first row, `Light: <name>`, when the device
  has more than one light: the board's own LED, encoder board 1, and each further encoder board
  with an address set. Tapping it picks the next light, and the colour, effect, brightness and off
  rows then act on that light (`ledcolor encoder2 red`, and so on). Before, both pages always drove
  the board's own LED, so an encoder board's pixels could only be set from the command line. A
  device with one light shows the pages as before.

Checked on a FeatherS3[D] status sign's OLED (on-board LED and encoder 1). The G2 page was only compiled, in
a throwaway configuration.

### Changed (model folders on the SD card)

- Model files on the card are read from `/sd/models/<kind>/`: `/sd/models/stt/` (was
  `/sd/STT Models/`: the acoustic model, `meeting.lm`, `custom_words.txt`, `speaker.spk`,
  `speaker_fixture.bin`, `user_vocab.tsv`), `/sd/models/llm/` (was `/sd/llm/`) and
  `/sd/models/espsr/srmodels.bin` (was `/sd/ESP-SR Models/srmodels.bin`; the web Speech page
  lists and uploads there). The old folders are not read: move the files on the card. An SD
  model file's name for the LLM is now at most 48 characters (the path field is 64 bytes).
- The ESP-SR pack from a file (`srmodelsource` 1 or 2) is opened under a scope that holds it;
  before, the scope named `/sd/ESPSR` and `/ESPSR`, which do not contain the model paths.

Builds only; not run on a device.

### Changed (settings key names)

- Settings keys follow the key rule (acronyms as words, no module prefix inside a section):
  `network.espnow.mesh.masterMac`, `backupMac` (were `masterMAC`, `backupMAC`), `masterKey`,
  `backupMasterKey` (were `masterFingerprint`, `backupMasterFingerprint`) and
  `network.espnow.bond.peerMac` (was `bondPeerMac`), in `settings.json`, `/api/settings`, the
  settings schema and setting-change events. The commands that set them keep their names
  (`espnowmeshmaster`, `espnowmeshbackup`, `espnowmasterfingerprint`, `espnowbackupfingerprint`,
  `espnowbondpeermac`); their replies name the new keys (`masterKey cleared`). No reader for the
  old keys.

Builds only; not run on a device.

### Changed (stored times in epoch milliseconds)

- Stored instants are UTC epoch milliseconds under keys ending `EpochMs`, `null` when there is
  none or the clock was not set. `users.json`: `createdAtEpochMs` and `lastSeenEpochMs` (were
  ISO text `createdAt` and `lastSeen`); a creation that could only be tied to a power cycle is
  `createdAtPowerCycle` (the cycle number) instead of the text "3rd Power Cycle".
  `boot_anchors.json`: `syncEpochMs` (was `epochAtSync`, seconds). Setting
  `network.companion.c6LastFaultEpochMs` (was `c6LastFaultEpochSec`, seconds; read-only; the
  settings page shows the milliseconds). Catch-up ledger: `updatedEpochMs` (was `updatedUtc`).
  Collector `index.json`: `updatedEpochMs`, `lastCaughtUpEpochMs`, `firstSeenEpochMs` (were
  `...Utc` text). No reader for the old keys: 1.0 starts from erased storage.
- `userlist json` rows carry `createdAtEpochMs` or `createdAtPowerCycle` instead of `createdAt`.
  The web Users panel shows the same text as before (device-local time, or "3rd Power Cycle").
- Unchanged on purpose: `automations.json` `nextAt` and `anchor` (epoch seconds; the phone app
  reads the document through `automationlist json`), the `collectstatus json` keys
  `lastCaughtUpUtc` and `firstSeenUtc`, and the `c6status json` key `last_fault_epoch_ms`.

Builds only; not run on a device.

### Changed (NVS schema key)

- Each HardwareOne NVS namespace (`bootstate`, `hw1cap`, `hw1bootdbg`, `hw1wipe`) gets a `schema`
  key (1) on its first write. A namespace with a higher value is a newer firmware's: it is read
  but not written (named once on the console and in the system log, counted in `versions`
  `state_newer_files`). `hw1up` (OTA, shared with the recovery updater) is not covered yet.

Builds only; not run on a device.

### Changed (sealed-file mark)

- The `#HW1ENC v1 k1 id=...` mark is read field by field: a mark with another row format (`v`) or
  key slot (`k`) is a newer firmware's. Its rows are not opened and not shown or counted as
  `[undecryptable row]`; viewers show one line saying a newer firmware sealed it, `capturecrypt
  export` refuses it, and a health day reports `newer_format` and is not replaced. No writer
  appends to such a file or mends its tail: a capture on flash starts under the next name, and a
  card log file is moved aside unchanged, as another device's is (the system log line says it is
  a newer firmware's). Fields a later release adds after the id are skipped.

Builds only; not run on a device.

### Changed (stored files that can grow)

- Every JSON state file starts with `"schema": 1`: settings, debug flags, the account roster,
  account requests, each account's settings file, boot anchors, the notification policy, the IP
  ban list, the ESP-NOW device list and identity, and map waypoints. Later releases add keys
  under that number; a reader skips keys it does not know.
- A state file with a higher schema is from a newer firmware and is left as it is: never moved
  aside, replaced or written back. The console and the system log say so once, and `versions`
  gains `state_schema` and, when there is such a file, `state_newer_files`. Settings, accounts,
  the ban list and the device list are then read-only until a restart (the notification policy
  runs on its defaults);
  plain `factoryreset` refuses (`factoryreset all` still erases). Before, the catch-up ledger
  started a new ledger over a newer file, and a collector moved a newer `index.json` aside.
- `pending_users.json` is an object, `{"schema":1,"pending":[...]}`; a file in the earlier
  bare-array form is moved aside as damaged. This device's `espnow/identity.json` names its
  format `schema` (was `version`). A newer one no longer keeps ESP-NOW down when its key reads
  and checks out, and the message says it is a newer firmware's file when it does not.

Builds only; not run on a device.

### Added (formats that can grow)

- ESP-NOW: a heartbeat states the sender's mesh format release (1 for 1.0) in a byte that was
  reserved; `espnowmeshstatus json` shows it per peer as `formatRelease` (`null` until a heartbeat
  from that peer states it). Nothing is refused because of it. `espnowstats` counts frames of a
  message type this firmware does not know (`rxUnknownTypeDrops`) and frames with another version
  byte or header length (`rxVersionDrops`), and the log names the sender at most once a minute.
- ESP-NOW file lists: an entry whose name is longer than the 63 bytes the field holds is flagged
  (`FS_ENTRY_FLAG_NAME_CUT`, a byte that was reserved), and the web peer file list gives it as
  `"nameCut": true`. The name was cut without a mark before.
- MQTT: the state document and every command answer start with `"schema": 1`. A command may carry
  `"id"` (text of at most 32 bytes or a whole number) and its answer echoes it.
- `docs/COMPATIBILITY.md`: the mesh row states the rules for mixing 1.x releases first.

Builds only; not run on a device.

### Changed (json flag of the peer commands)

- `espnowremote`, `espnowbrowse`, `espnowfetch`, `espnowroomcmd` and `espnowtagcmd` take `json` as
  their first word: `espnowremote json <target> <user> <pass> <command>`. It selects this device's
  acknowledgement and is never sent to the peer. Before, a `json` anywhere in the line switched the
  reply, and `espnowremote` also forwarded it, where the peer refused it as an extra word or took it
  as a value. Every word after the password is now the peer's, as typed. A script that put `json`
  at the end has to move it to the front. An unquoted first word `json` is always the flag; a
  device, room or tag named json is written in double quotes (`"json"`), or by its MAC address for
  a device. Over MQTT a `device:`, `room:` or `tag:` target named json is routed like any other
  name.
- `espnowroomcmd` and `espnowtagcmd` gain a JSON acknowledgement with one request id per member
  (`members`, `matched`, `sent`, `queued`, `skipped`); the ids of members that do not fit `members`
  are listed in `moreReqIds`.
- `espnowbrowse` and `espnowfetch` refuse words after the path.
- The audit log's password masking follows the flag.

### Changed (stored passwords and secrets)

- A stored password or pattern is now `pbkdf2-sha256$<rounds>$<salt>$<hash>` with a random salt
  per record (it was `PBKDF2:10000:<hash>` salted with the device key, and the stored round
  count was not read). The rounds and salt are read from the record at every check, so the count
  can be raised later without breaking stored logins. A pattern set after the password shares its
  salt, so a login still costs one derivation in the usual case. Records are compared without an
  early exit.
- A stored secret is now `enc1:<key id>:<nonce>:<ciphertext and tag>`, AES-256-GCM (it was
  AES-128-CBC with no integrity check, no version and no key id). A wrong key or a changed value
  fails and says which; it can no longer open as garbage. The boot check that picks the device
  key derivation is exact now.
- Neither earlier form is read: a board that keeps storage from a build before this change loses
  its logins and stored secrets (Wi-Fi passwords, the ESP-NOW identity). Erase and set up again.
- A backup restored on another board now carries working logins: a password record no longer
  depends on the device key. Sealed secrets are still blanked on a cross-device restore.

Builds only; not run on a device.

### Changed (file-scope names)

- 1,640 file-private names in 131 source files follow the naming rule now: a `static` variable
  is `sFoo` (about 1,100 were `gFoo`), a `static` constant is `kFoo` (most were capitals).
  Names only: no command, setting, key, log text or wire value changes. The compiled objects of
  five configurations were compared before and after: the ESP32-P4 builds are identical apart
  from one assert's message text (it quotes the variable), and on ESP32-S3 a few functions
  load the same addresses in another order. 49 more that could not be
  renamed mechanically were renamed by hand, so none is left.
  `tools/checks/check_file_scope_names.py` fails on a new one, and
  `tools/checks/check_code_names.py` is the acronym-spelling check that used to be a host test.

### Removed

- The host test suite (`components/hardwareone/test/`, about 1,300 files and 17 MB) and the
  OTA protocol's host test are no longer in the repository; they are archived outside it,
  last as of commit 9063b89d. `tools/webui`'s ESP-NOW remote page test, which imported the
  suite's helpers, went with them. Firmware builds and the tool tests in `tools/README.md`
  remain. The raw-speech replay CLI moved to `tools/stt_raw/stt_raw_replay.cpp`.

### Added

- `tools/check_setup.py` checks that a computer is ready to build: Python, git and a host C++
  compiler, ESP-IDF 5.5.5 and its environment, the vendored Arduino copy and its patches, disk
  space and connected serial ports (listed, never opened). `--p4` adds the P4 SDK staging and
  the PIE fix, `--build <board>` one real build. QUICKSTART step 1 runs it.

### Changed (tools folder layout)

- `tools/README.md` lists every host tool. Coverage, size and allocation checks moved to
  `tools/checks/`; the P4 patches and their tests to `tools/p4/patches/` and `tools/p4/tests/`
  (patch bytes unchanged, so staged `.sdk-overrides` stay valid; `tools/p4/idf-patches/` is now
  `tools/p4/patches/`); the BLE event-catalog client to `tools/ble_secure/event_catalog_client.py`;
  the Dark Room generator to `tools/webui/`; `tools/ble-phone-pipe/` is `tools/ble_phone_pipe/`.
  The line counter and two unused map scripts were removed, and the Bluetooth capture and
  firmware-image tools (`tools/btsnoop/`) left the repository. The G2 capture and image helpers (`tools/g2/`) and the demo
  live view (`tools/showcase/`) moved to the private tools archive as well.
- The recovery updater project moved from `updater/` to `tools/updater/`. Its source is
  unchanged; build it with `idf.py -C tools/updater` (`tools/build_deployment.sh` already does).
- `integrations/openclaw/` (the OpenClaw skill, chat relay and terminal bridge) left the
  repository; it is maintained outside it. The `openclaw_terminal` host test went with it.
- The P4X-EYE printed enclosure (`physical_enclosures/`) left the repository; it is kept in
  the private archive.
- The optional SDK feature layer moved from `presets/sdkconfig.defaults` to
  `config/sdkconfig.features.defaults`; its contents and its place in the layering are unchanged.
- `config/sdkconfig` is no longer tracked: no supported build reads it (each board writes its own
  `build-<board>/sdkconfig`), and a direct `idf.py` is still refused.
- `KNOWN_ISSUES.md` moved into `docs/`, and the Arduino core patches from `docs/arduino-local-patches/`
  to `tools/arduino-local-patches/`: they are a build input, not a document. The maintainer's release checklist (`RELEASING.md`) left the
  repository; it is kept in the private archive.
- The 16 vendored libraries in `components/hardwareone_libs/` no longer carry their examples, demo
  assets or test suites; their sources, licences and READMEs are unchanged.

### Changed (wire versions)

- The ESP-NOW frame version byte is 1. The layouts are unchanged: a later field is added at the
  end of a frame or as a new message type, and the byte stays 1. `versions json` reports
  `espnow_wire` 1.
- The phone link inner version byte is 1 (it was 2). A phone that cannot speak it still answers
  HELLO with the same stream-0 reset, and that reset is recognized under any header version.
  The Android app has to send byte 1; this repo's Mac test phone does.

### Changed (speech model)

- Local speech-to-text uses the published Citrinet-384 c90 model
  (`/sd/STT Models/citrinet384-2000h-c90.p4.stt`, SHA-256 `0b0fd358…`): the same file the
  speech-to-text repository ships in `Pretrained Models/` and its v3.2 release, so one
  file serves both projects. The identity header and compile requirements follow it.
  Not yet run on a P4 with this file.

The version stays 0.99.99.1 until the 1.0 gate in `RELEASING.md` is met; this section collects
everything user-visible since the v0.99.99.1 tag.

### Added (OLED rotation and portrait)
Built and host-tested; not yet run on a device.
- **`oledrotation 0|90|180|270`** turns the SSD1306 OLED at run time, applied at the next frame and
  kept for the next boot (also in Settings > oled). 90 and 270 show a 64 x 128 portrait layout:
  fixed status slots, the title on its own row, stacked rows, the selected item's icon above the
  menu lists, large readings for ToF (with a vertical gauge), RTC, FM radio and the microphone,
  key/value pages that stack a long value under its label, a 5 x 6 keyboard, and a two-line footer
  with one A/B/X/Y chip each. The P4 displays take 0 and 180. **Breaking:** `oledflip` is removed;
  `oledrotation 180` is the flipped screen (no saved value is carried over).
- Navigation turns with the screen: the joystick, the IMU tilt and the ANO ring's buttons mean up
  on the screen as it is seen at every rotation, including 180 (the ANO wheel keeps its
  direction). `oledstatus json` reports the logical `width` and `height` and the `rotation`.
- The Map draws its raster at every rotation (it used to be copied unturned, upside down on a
  flipped screen), and `oleddump` dumps the screen as it is seen (64 columns in portrait).

### Fixed (IMU taps after a pause, and the shake configuration's timers)
Host-tested; not yet run on a device.
- A tap the firmware just found (the BNO055 at 100 Hz, and the meeting sign's FIFO detector) is kept when the previous sample was more than 100 ms earlier. A chip latch (the LSM6DSOX's own tap engine) is still dropped after that gap: it may be as old as the pause. A pause of 105–130 ms on the bus shared with the OLED used to throw the pod's tap away after the detector had already taken it off its queue, so a button or a configuration knock never arrived.
- A sample gap during a shake that cancelled a configuration starts the 2 s rearm from that sample, so the rest of the same motion cannot start a new configuration.
- A sample gap while waiting to hold still does not count as time held still.
- An open knock ends after 1 s even when the readings are all zero, and those zeros are not the new baseline.
- The `imuinput` command summary matches the shake configuration (the face-tap teach offer after the 3 s hold is gone).
- Starting the side-knock stage cancels an `imutapteach` step only while it is still recording, so a step that just finished can still be saved.

### Changed (IMU input: a shake configures tilt, side and top)
Host-tested and built (`feathers3-pod`, `feathers3-status-sign`, `xiao-default`); not yet run on a
device.
- **A shake starts one configuration in stages**, each prompted on the OLED in one message updated
  in place: "Set the sign down and hold still" (3 s still: the tilt centre; never still within
  20 s cancels), "Knock the side 5 times" ("Side: 2 of 5"), "Knock the top 5 times" ("Top: 3 of
  5"), then "Configured: side and top N deg apart" or the teach warnings (under 25 degrees apart,
  top knocks pointing opposite ways, knocks that would sort as the other surface). Nothing changes
  until the last top knock: then the new centre is used and both surfaces are saved (the main
  loop saves them; the IMU task only collects). A knock stage without its 5 knocks within 30 s
  cancels the whole configuration and keeps the previous centre and surfaces. The knocks press no
  button, including the last one. With an IMU whose chip finds the taps itself (no knock
  direction) the configuration is the tilt centre only.
- **A shake during the configuration cancels it** ("Configuration cancelled"; nothing changes),
  and does not start a new one: the next configuration starts only from a shake that begins 2 s
  after the last shake ended. (Before, a shake during a calibration started it over.)
- The mount teach step is **no longer offered after the shake** ("Tap the face to teach which way
  is up" is gone: its face tap would be a top knock); `imuinputlearn` still runs it.
  `imuinputshake on|off` still turns the shake off.
- `imutapteach` and the configuration share one save and one judgement (the same warnings);
  `imutapteach side|face` is refused while a configuration runs, and `imutapteach status` reports
  a configuration as the last teach. Each tap now carries its peak jump from the knock detector to
  the input (backend sample, hook sample, decimator).
- `imuinputread json`: added `configStage` (`"none"`, `"settle"`, `"centre"`, `"side"`, `"face"`),
  `configKnocks`, `lastConfig` (`"none"`, `"configured"`, `"cancelled"`, `"timeout"`,
  `"never-still"`) and `lastConfigStage`; removed `learnOffered`. `state` stays `"calibrating"`
  for the whole configuration. The text reply adds the stage while one runs.

### Added (IMU knocks: taught side and face)
Host-tested and built (`feathers3-pod`, `feathers3-status-sign`, `xiao-default`); not yet run on a
device.
- **`imutapteach side|face|clear|status`** teaches the knock detector the device's two surfaces:
  `side` (or `face`) takes the next 5 taps within 30 s as examples of that surface (they press no
  button meanwhile; the OLED counts them, "Knock the side: 2 of 5"), `status` shows the taught
  side axis and face direction and the angle between them (a warning under 25 degrees: the
  surfaces can't be told apart), and `clear` forgets both. The face is kept as the signed mean
  direction of its knocks, the side as the axis of its knocks with the sign folded away; once both
  are taught a knock is the face when its signed cos to the face direction beats its |cos| to the
  side axis, else the side. Until then the ratio rule (`imutapsideaxis`, `imutapsideratio`) stays.
  For the pod (bench 2026-11-23, BNO055 glued down): face knocks always hit +Z, side knocks are
  Y-dominant with Y and Z of either sign, some pointing straight against the face, so a rule that
  ignored the sign read them as face knocks. The teach step's outcome (screen and log) warns when
  the face knocks point opposite ways or some taught knocks would sort as the other surface.
- The taught surfaces are saved settings, `imuTapSideTaught` and `imuTapFaceTaught` (display-only
  rows, "x,y,z" unit vectors in thousandths; `imutapteach` writes them). The main loop hands them
  to the detector and saves a finished step; the IMU task only collects the knocks.
- `imutaptrace` says which rule sorts the knocks and shows `cos s/f` per knock (|cos| to the side
  axis, signed cos to the face direction); `imutaptrace json` adds `rule` (`"taught"` or
  `"ratio"`), `taught` (`{"side","face"}` booleans) and per knock `cosSide` (0..1) / `cosFace`
  (-1..1) when the taught surfaces sorted it.

### Added (IMU input with the BNO055)
Host-tested and built (`feathers3-pod`); not yet run on the pod.
- **The BNO055 can be the input device** (`INPUT_DEVICE_TYPE 5`, taps and tilt), which the build
  used to refuse. In a build with IMU input the BNO055 is read every 10 ms (its fusion rate), each
  read the accelerometer (`ACC_DATA`) and the fusion's gravity (`GRV_DATA`), 12 bytes in one short
  transaction, with the rest of the reading every 100 ms; the firmware's knock detector finds the
  taps in that stream, as it does in the Adafruit 4517's 416 Hz stream, side and face included.
  Without IMU input a BNO055 build reads the chip every `imudevicepollms` as before.
- `imutapthreshold`, `imutapmaxms`, `imutapringms`, `imutapsideaxis`, `imutapsideratio` and
  `imutaptrace` exist in those BNO055 builds too (`imutapshock` and `imutapquiet` stay with the
  4517's LSM6DSOX). The BNO055's default threshold is 300 mg (the 4517's stays 1300 mg): its
  accelerometer is filtered at 62.5 Hz, so a knock reads about a third as strong (pod bench
  2026-11-23: soft side taps peaked 255-472 mg; their 230-300 mg echoes 70-100 ms later fall in
  the ring window). `imustatus`
  says "taps found by the firmware in the 100 Hz readings".
- `imutaptrace json` adds `sampleHz` (416 or 100); on the BNO055 `feed` counts one read per
  sample (`unread` and `pattern` stay 0, they are the 4517's FIFO status).
- The knock detector ends a knock after at least two quiet samples, so a 100 Hz knock that dips
  under the start level for one sample while it rings is not split in two (unchanged at 416 Hz).
- The IMU input's tap and tilt rules count some windows in samples (the shake, the dwell, the
  centre); a 10 ms feed reaches them every second sample, each tap carried to the next one.
- `feathers3-pod` builds the BNO055 as its input device.

### Changed (input device mounts)
- **`imuinputmount 0|90|180|270 [mirror]`** and **`anomount 0|90|180|270 [mirror]`** say how the
  input device sits against the screen; they are applied before the screen's rotation, so turning
  the screen keeps a mount fix. **Breaking:** they replace `imuinputswapxy`, `imuinputinvertx`,
  `imuinputinverty`, `anoencoderinvert`, `anoencoderswapud` and `anoencoderswaplr` (both ANO swaps
  are `anomount 180`, the default; one swap is a mirror, which also turns the wheel the other way).
  `imuinputread json` and `anoencoderstatus json` show `mount` and `mirror` in place of the flags.
- **`imuinputlearn`**: answers at once; tilt the sign toward the top of the screen within 10 s and
  the lean sets `imuinputmount` (keeping its mirror), confirmed on the screen and shown by
  `imuinputread` (`lastLearn`, `mount`). A shake or a configuration cancels a running step. (It
  was briefly offered after a shake calibration; that offer is gone again, see above.)

### Removed (ESP-NOW 1.0 clean-out)
Host-tested and built; not run on a device.
- **`espnowpair` is gone: every pairing is encrypted.** Pair by discovery (`espnowpairmode` on
  both devices, then `espnowpairrequest` and `espnowaccept`) or run `espnowpairsecure <mac> <name>`
  on both devices. On the ESP-NOW page, **Pair** on a discovered device sends a pair request (the
  other device accepts it), and the Add Device form has one **Pair** button, which runs
  `espnowpairsecure` and says to do the same on the other device.
- `espnowhbmode`, `espnowheartbeatbroadcast` and the setting `heartbeatBroadcast` are gone; the
  setting changed nothing.
- The test commands `teststreams`, `testconcurrent`, `testcleanup`, `testfilelock` and
  `bondtestsensor` are gone.
- `espnowmeshes setpassphrase` and `espnowmeshes disable` are gone: set or clear a passphrase with
  `espnowsetpassphrase <mesh> <passphrase|clear>`, and disable a mesh with `espnowmeshes remove`.
- Replies no longer say "via v3" (`espnowsendfile`, `bondrequestmanifest`).
- **The event subscription is gone (wire change).** `espnowsubs`, `espnowrequestevents` and the
  SUBSCRIBE_UPDATE frame (130, now retired) are removed, with the per-peer event mask in the peer
  files: heartbeats and metadata pushes go to every peer as they did for one that never narrowed
  them. The unused opcode earmarks 2, 16/17, 37/38, 131 and 133-135 are released; the bond
  heartbeat's sequence number (never read) is a reserved field; a device's message numbers start at
  a random nonzero value each time ESP-NOW starts and skip 0 when they wrap, so a restarted device
  no longer has its first frames dropped as duplicates of its numbers from before the restart.
  Devices with this change and devices without it should be reflashed together.

### Added (ESP-NOW 1.0 revocation)
Host-tested and built; not run on a device.
- **An unpaired device stays out.** A device stores another device's key only while that device is
  in its device list; a key exchange from any other device is answered "not accepted" and leaves
  nothing behind (no stored key, no radio peer). After `espnowpairsecure` the other device's first
  key is accepted for 10 minutes. `espnowunpair` saves the device list before it deletes the key,
  and also clears a master or backup pin that names the device's key, `espnowmeshmaster` when it
  names the device, the channel-follow master, the sensor leases it holds and a pending pair
  request. At start-up a stored key whose device is not in the device list is removed (not when the
  device list was damaged or not read). `espnowunpair <mac>` also removes what a device no longer in
  the list left behind.
- **`espnowrevoke <name|mac>` (super admin)** unpairs a device and refuses it by its address and its
  key until `espnowunrevoke <name|mac|keyId>` (super admin; `--all` lifts every revoke): its frames
  are dropped before anything else (also when another device relays them), it gets no heartbeat,
  health slot, route or answer, and pairing it is refused (`Error: <name> was revoked on <date>. Run
  espnowunrevoke <name> first.`). `espnowrevoked [json]` (admin) lists the revoked devices and the
  keys stored on this device. The list (32 devices) is kept in `/system/espnow/revoked.json`; a file
  that cannot be read refuses new keys and pairing instead of starting empty. For a lost or stolen
  device, revoke it on every remaining device, then change the passphrase of every mesh it knew
  (USERGUIDE, "Unpairing and revoking a device").
  A revoke interrupted by a power loss is finished at the next start. An unpair whose device list
  could not be saved keeps the device's key until it is run again.
- `espnowstats` counts the dropped frames (`RX Revoked Drops`, JSON `rxRevokedDrops`).
- **Wire change:** PAIR_REQUEST carries the requester's key (40 -> 72 bytes), so a request from a
  revoked key is refused whatever address it comes from, and the accept prompt shows its keyId.
  KEY_EX_CONFIRM status 3 means "not accepted". Reflash devices together.

### Changed (ESP-NOW 1.0: remaining wire and names)
Host-tested and built; not run on a device.
- **A password with `:` in it works for remote commands.** `espnowremote`, `espnowbrowse`,
  `espnowfetch`, `espnowroomcmd`, `espnowtagcmd` and `usersync` send the login as a credential block
  with lengths instead of `user:pass:command`, which split a password at its first `:` (the command
  then failed as a wrong login or ran as something else). The bond `remote:` commands send the bond
  token the same way. A login that does not fit is refused, never cut.
- **The topology view is encrypted** (`espnowmeshtopo`, `espnowtoporesults`, the web topology): its
  frames travel sealed in each peer's session instead of group-signed, so only paired peers are asked
  and answer.
- **User sync** (`usersync`, `espnowusersync`) is accepted only from a paired device, sealed.
- Bond forwarding status (`bondforward json`): a master's answer `withdrawn` is gone (a withdrawal
  that was done answers like an accepted one).
- `espnowidentity` shows `createdEpochMs` (milliseconds; was `createdAtSec`). The stored ESP-NOW files
  change format with no conversion (boards are erased at 1.0): `devices.json` no longer stores
  `encrypted` or a per-device `key`, the per-peer `identity.json` has `"schema":1`, `pairedEpochMs`
  and `lastSeenEpochMs`, and this device's `identity.json` has `createdEpochMs`.
- `espnowbrowse` / the remote file list refuse a path over 127 bytes instead of cutting it.
- **Wire change:** CMD and USER_SYNC carry the credential block; TOPO_REQ/START/PEER are sealed;
  BOND_REQUEST/BOND_NOTICE carry a 32-bit request number first and the notice a status (0 = accepted);
  FORWARD_LINK's result is 0 for ok. Reflash devices together.

### Changed (ESP-NOW 1.0: "online" means both devices hear each other)
Host-tested and built; not run on a device.
- **Online needs two-way proof.** A paired device is online only when it was heard in the last
  30 s, proved it hears this device too (an encrypted acknowledgement of a frame sent straight to it,
  or an encrypted heartbeat echoing this device's heartbeat; two within 30 s to become online, one
  every 30 s to stay) and a session is up. A device this one hears but that cannot hear back shows as
  **connecting** (one-way), no longer online. Same on every surface: the web page, OLED, lens,
  `PEERS`, metrics, MQTT availability, `espnowdevices` / `espnowrooms` (`online`, and `state` in
  their JSON).
- `espnowmeshstatus` JSON: each peer gains `state`, `link` (`twoWay` / `oneWay` / `none`),
  `lastTwoWayAgeMs` and `peerHeardRssi`; `lastAck`, `ackCount`, `activityAlive`, `lastHeartbeat` and
  `lastRxActivity` are gone. The reply always fits one command result (it could answer "response too
  large" with about 12 peers); rows that do not fit are counted in `peersNotShown` /
  `unpairedNotShown`.
- Messages go straight to a peer only on a two-way link; a one-way peer is reached through a relay
  that hears it both ways when there is one (a relay must be paired with this device). Route adverts
  from a neighbour that is not two-way are ignored.
- Heartbeats to a silent peer slow to one every 10 s at most (was up to every 30 s), so a peer that
  cannot hear this device no longer flaps between offline and back, and a mesh worker no longer
  hunts for a master that only cannot hear it. Heartbeats ask no acknowledgement any more (about two
  frames fewer per peer per 5 s) and go encrypted once a session is up.
- `peer_online` / `peer_offline` follow the online state, at most one per peer per 30 s; a key
  renewal (rekey) no longer counts as a state change.
- A peer's restart is seen in its heartbeat (its boot count): the stale session ends and one
  `Online (boot #N)` line is filed, now only for a real restart, once the peer's first encrypted
  heartbeat shows the new count (forged group-signed counts write nothing).
- Heartbeats to many peers are spread over about 200 ms and leave room in the send queue.
- **Removed:** the boot notice frame (opcode 31, retired) and `espnowbroadcaststats` with the broadcast
  acknowledgement tracking (use `espnowmeshstatus`).
- **Wire change:** HEARTBEAT is 56 bytes (+ boot count, echo, link RSSI). Reflash devices together.

### Changed (ESP-NOW 1.0: files, Stored / not stored / Unknown)
Host-tested and built; not run on a device.
- **A file send ends in the receiver's answer** (`espnowsendfile`, `imagesend`, the OLED file
  browser's Send, the bond settings / manifest / schema and automation list, an `espnowfetch` served
  by the peer): **Stored** once the receiver checked the whole file (CRC32) and renamed it into its
  inbox, **Error: ... not stored: `<reason>`** (`no_slot`, `too_large`, `refused`, `incomplete`,
  `crc_mismatch`, `io_error`, `timeout`), or **Unknown** when no answer came within 10 s of the last
  chunk. "File sent successfully" (every chunk handed to the radio) is gone; the sender's conversation
  says "File stored: <name>" only once the receiver said so.
- A refused start ends the send at once, before any chunk: four transfers already running (no slot),
  over 4 MB, no room on flash, or a name over 96 bytes (63 for a device's own storage), which is
  refused, never shortened. A transfer the receiver cancels in the middle stops within one chunk.
- **Wire change (files):** every file frame has its own message number and names its transfer by a
  random transfer number; FILE_START carries the name's length and the kind (file or bond answer);
  FILE_DATA carries 194 bytes (138 to a peer behind a relay); FILE_END carries the chunk count; the
  new FILE_RESULT (opcode 113) is the receiver's verdict, and a FILE_END sent again after the
  transfer finished is answered with the same verdict. FILE_CANCEL works both ways. Reflash devices
  together.

### Changed (ESP-NOW 1.0: one word per meaning, and one result per remote command)
Host-tested and built; not run on a device.
- **One word per meaning** on the web page, the OLED conversation, the message history and the
  console: Sent, Delivered, **Busy** (the other device could not take it now: send it again later),
  **Refused: `<reason>`**, **No answer** (no reply in 10 s; also a session that never opened, which
  showed "Failed (handshake)"), **No result** and **Result (late)**. "No ACK" and "Failed" are gone. A
  chat message to a device whose inbox is full shows Busy, not Delivered or Failed.
- **Every remote command ends in exactly one result** (`espnowremote`, `espnowbrowse`, `espnowfetch`,
  `espnowroomcmd`/`espnowtagcmd` per device, bond `remote:` commands, `espnowusersync`): its output, or
  a conversation line that starts with Busy (the device already holds a command: shown at once, the
  command is not run), Refused, No answer, or **No result** (accepted, but no result within 30 s; each
  streamed output line gives 30 s more). A result after "No result" is shown as **Result (late)**; one
  for a command this device is not waiting on is only logged. The device no longer sends a "busy"
  command result: its acknowledgement says busy.
- **More room behind the acknowledgement:** 4 long messages can be reassembled at once (was 2; a
  fifth is answered "no slot"); up to 16 remote commands can wait for their results at once (one
  room command to 16 devices), and received results wait in a 24 KB queue instead of one slot that
  a second result overwrote; a device whose queue is full answers busy and the other device sends
  the result once more. A command result now waits for its acknowledgement like a long one.
- `espnowmessages json` and `/api/espnow/messages`: a received result row may carry `result`
  (`busy`, `refused`, `noAnswer`, `noResult`, `late`); `sendState` 4 is busy and 5 refused, and is 0
  on received rows; a refused sent row keeps its `reason` (also after a reload); the web delivery
  snapshot names `busy` and `refused` (with a `reason`). A remote command whose send was not confirmed
  within 2 s stays tracked (it may still go out) and ends in its result or No answer.
- New bench command `espnowholdresult <seconds|off>` (admin, RAM only) holds every received command
  result that long before it is shown, to see "No result" and then "Result (late)".
  Reflash devices together.

### Changed (ESP-NOW 1.0: an acknowledgement means accepted)
Host-tested and built; not run on a device.
- **"Delivered" now means the other device took the message.** A device acknowledges a frame only
  after it passed every check and was queued, stored or acted on; a fragment of a long message once
  it is stored. A frame it cannot take is answered at once with the reason instead of a plain
  acknowledgement: busy, no free slot, too large, not supported by its build, malformed, or (to a
  paired device over its session only) refused. A chat message to a device whose inbox is full, or a
  remote command to a device still holding one, is answered busy. A long message or command result
  that meets busy or no slot is sent once more after a short pause (a long chat message is not:
  its parts are shown as they arrive); a chat message shows Failed instead of Delivered.
- **A busy answer keeps the session.** Only a send that gets no answer at all counts toward
  re-opening the encrypted session (two in a row), so a busy device no longer has its sessions torn
  down. A copy of a frame the device already took (its acknowledgement was lost) is acknowledged
  again and not processed twice, also a fragment of a message that already arrived.
- A received small file is written right after its end frame is acknowledged; a user sync refused
  because it was not encrypted or `espnowusersync` is off is refused in its acknowledgement.
  A long message (not a chat message) cut by a key refresh this device started is sent again on
  the new keys. A small file received just before ESP-NOW closes is reported as failed.
  Reflash devices together.

### Changed (ESP-NOW 1.0 acknowledgement frame)
Host-tested and built; not run on a device.
- **Acknowledgements are authenticated (wire change).** An ESP-NOW acknowledgement is now a frame of
  its own: its own message number, an 8-byte body naming the frame and fragment it answers and a
  status, sealed in the same session as a sealed frame (also while the session is being rekeyed) or
  signed with the group key for a signed frame. There is no plaintext acknowledgement any more, and a
  sender takes an acknowledgement only from the device it sent to and in the class it expects, so a
  forged or misplaced one no longer completes a long message, a remote command result or a file
  frame.
- **Plaintext frames are dropped.** Apart from the six handshake frames (which no longer ask for an
  acknowledgement), a frame that is neither sealed nor signed is dropped on arrival and never
  acknowledged; the topology request and its answers are signed with the group key. A frame that
  cannot be signed yet (no group key early in a start) is not sent instead of going out plaintext.
- `espnowstats` adds `RX Plaintext Drops`, `RX ACKs Refused` and `TX ACKs Dropped` (JSON
  `rxPlaintextDrops`, `rxAckRefused`, `txAckDropped`). Reflash devices together.

### Changed (ESP-NOW 1.0 handshake crypto and passphrase change)
Host-tested and built; not run on a device.
- **Changing a mesh passphrase now cuts off devices that do not get the new one.** Every session
  on the mesh is closed at once; devices that have the new passphrase reconnect by themselves
  (nothing is paired again), and a device without it cannot open or rekey a session any more,
  even with modified firmware: sessions are now bound to the mesh key (a 16-byte mesh tag on
  SESSION_OPEN, SESSION_CONFIRM and SESSION_REKEY, and the session keys mix the mesh key in). A
  session frame with a wrong mesh tag is logged as `mesh key mismatch`. Renaming a mesh closes its
  sessions too. The `espnowsetpassphrase` reply says so.
- **Clearing a mesh's passphrase disables that mesh** on every slot (it was slot 0 only) and drops
  its mesh id: a mesh without a passphrase sends and takes nothing. The default mesh is cleared only
  when no other enabled mesh could take over (`espnowmeshes setdefault <other>` first).
- **The key exchange cannot be replayed.** KEY_EX_HELLO and KEY_EX_REPLY carry fresh nonces and
  16-byte tags with a label per frame type; a REPLY counts only for a HELLO of this device's own
  exchange, and a HELLO already answered is dropped as a copy. KEY_EX_CONFIRM is authenticated (a
  16-byte tag over both addresses, nonces and keys): an authenticated "not accepted" ends this
  device's key exchange in flight (the automatic tries keep backing off), and a forged one is
  ignored.
- A stored key stays on the mesh it was paired on: a key exchange on another mesh both devices share
  moves it only while a pairing action is open on this device, and when two devices pair from both
  ends with different default meshes both end on the lower address's mesh (both sides key the
  session under that mesh).
- After `espnowaccept`, the key exchange that follows must present the key the pair request carried
  (the keyId shown with the prompt); another key is answered "not accepted".
- SESSION_OPEN carries the sender's clock (`openEpochMs`, signed; 0 when the clock is not set).
- New labels: the mesh salt (`hw1-espnow-1-mesh-salt:`), the session transcripts
  (`hw1-espnow-1-sopen`/`-sconf`/`-rekey`) and the group tag (`hw1-espnow-1-group`). **Every mesh
  id and mesh key changes**, so devices with this change and devices without it do not hear each
  other. The settings file stores a `kdf` record next to the cached mesh key; a key cached without it
  is stretched again from the passphrase at the next start (one slow start).
- **Wire change:** KEY_EX_CONFIRM 18 -> 34 bytes, SESSION_OPEN 130 -> 154, SESSION_CONFIRM 146 -> 162
  (the whole relay budget), SESSION_REKEY 130 -> 146; KEY_EX_HELLO and KEY_EX_REPLY stay 72.
  Reflash devices together.

### Removed (ESP-NOW 1.0 revocation)
- `espnowforget` is gone: `espnowunpair` (and the start-up check) cover it. The warnings that named it
  now say "run espnowunpair, then pair again on both sides".

### Changed (logs on the SD card are sealed)
Host-tested and built; not run on a device or with a card.
- **Logs go to the SD card first.** While a card takes writes, has more than 8 MB free and the
  device key is available, log lines go to the card under the same names (`/sd/system/sys_logs/...`,
  `/sd/logging_captures/...`); without such a card they go to flash as before, down to the 100 KB
  floor. This covers the eight capped system logs, sensor, track and automation captures, the
  system log (`log start`) and the boot debug file. Settings, accounts, automations, keys and
  `/battery.csv` stay on flash. A card that is pulled sends the next line to flash (the line that
  failed is written again there; at most the last row on the card is torn); a card that comes back
  takes the lines again. One `[EVENT]` line records each switch. A log can therefore be on both
  tiers; the viewers show both. `logtier` says where lines go now and why.
- **A line counts as written to the card only once the card holds it.** After each write the file
  is flushed and its size compared with what was written; a card pulled while a file was open
  used to accept every line and lose it without an error. Lines the card did not take are written
  to flash; lines of a batch the card did take are not written twice. The system log, which keeps
  its file open, keeps the text of up to 20 lines (5 seconds) until the card has confirmed them.
  The next write to a card file whose last row was torn ends that row first, so only the torn row
  is unreadable.
- **One bad file does not take the card away.** When a log's file on the card cannot be written
  while the card itself works (a damaged file, a folder in its place), only that log goes to
  flash, for 1 minute, then 4, 16 and 60 while it keeps failing; the other logs stay on the card
  and no card failure is reported. A card that fails its write test is reported as before.
- **Every log file on the card is sealed with the device key.** The file starts with a plain mark
  line that names the key, `#HW1ENC v1 k1 id=<16 hex>` (the id `espnowcatchup` shows; it is not the
  key), and every line after it is one sealed row. Sensor CSV and track files keep their column
  header in clear. Saved transcripts on the card are sealed too, header included (its title holds
  the first spoken words). Files on flash are as before; on flash `capturecrypt` still decides for
  captures, on the card every capture is sealed whatever it says. Media (recordings, pictures,
  videos, raw speech input), the speech model, maps and what a collector pulled are not sealed.
- **A pulled card can be read only in the device that wrote it.** `fileview`, the web viewer, the
  lens and OLED file pages, the web Logging page and `transcripts read` show the text after their
  usual permission check; a raw download and `fileread` return the sealed bytes. Another device or
  a computer sees file names, sizes, dates, the mark line and column headers, and for a file sealed
  by another device the viewers say so in one line. There is no key export and no key backup: after
  a flash erase the card's logs cannot be read anywhere.
- **A sealed row opens only where its kind of file lives.** Each row is bound to the system logs,
  the boot debug files, the capture folder, one account's transcript folder, or (anywhere else)
  its exact path. A sealed file copied on a computer to a place another account may read (a
  transcript into another account's folder, the command audit into the card's root) shows
  `[undecryptable row]` in every viewer and does not export. Rotated copies and set-aside files
  in the same folder read as before.
- **A plain line in a sealed file is shown as `[unsealed line]`**, not as a row: the device did not
  write it. The column or `#` header lines directly after the mark of a capture are the
  exception. The track loader and the track pickers ignore such lines.
- A card log file that is not this device's sealed file (no mark, or another device's key id) is
  moved aside to `<name>.foreign-<n>` and a new sealed file is started. Nothing in it is read or
  converted, and such a file is not offered to a collector. This happens only in the log folders
  (`system/sys_logs`, `logging_captures`, `stt/u<id>`): an automation log started on another card
  path (`autolog start`) never renames a file that is already there; its entries go to flash.
  When all twenty set-aside names of a log are taken, the oldest is replaced.
- Without the device key (an NVS failure) nothing is written to the card and no file on it is
  judged or moved: lines stay on flash, unsealed, are counted (`logtier`) and one `[EVENT]` line
  says so.
- `autolog start` answers with the file the entries really go to: the card file while a card
  takes them, with the flash name beside it.
- Capped logs on the card get twice their nominal size in stored bytes (about 5.6 MB for all
  eight), since a sealed row stores 1.5 to 2 times its text; the quarter-of-flash share applies
  to flash only.
- **Card paths have one spelling.** A path under `/sd` with a backslash, a name that ends in a
  dot or a space, an 8.3 short name (`LOGGIN~1`), a character outside ASCII, or another case of a
  protected folder (`/sd/System`) is refused like `..` ("path rejected"). FAT resolves all of
  these to the real folder while the permission rules compare bytes (an accented letter is folded
  to its plain one for the short name: `syst` + `é` + `m` opened `system`), so such a spelling let
  a signed-in user read the card's system logs and captures or put a file among them. A card file
  whose name has a character outside ASCII is listed but not opened through the device.
- The Maps track pickers list tracks on the card as well, under their `/sd` path, and loading a
  track reads sealed rows (a sealed track on flash did not load before). A track under
  `/logging_captures/tracks` or `/logging_captures/sensors` is listed once (it was listed twice,
  which used up the OLED picker's eight places).
- Boot-named capture files (`boot-<N>/`, written before the clock was set) get their date on the
  card as well: the sweep that moves them into their day folder runs on both tiers.
- The web Transcription panel previews and downloads a saved transcript through the viewer
  endpoint, so a transcript on the card comes back as text for its owner.
- `logtier json` is schema 2: `tier` is `sd` or `littlefs` (where lines go now), with `sealed`,
  `cardFull`, `keyUnavailable`, `noKeyLines`, `movedAside` and `reserveDrops`; `overflow` is the
  flash latch as before.
- QuickNotes on the card are not sealed yet.

### Changed (time rules, stage 1)
Host-tested and built; not run on a device.
- One rank table decides which source may set the clock (`Clock::step`), strongest first: the
  device's own NTP, a time set by hand (`timeset`, `rtcset`), a mesh master whose own clock comes
  from NTP, the CM5, the DS3231 chip, the ring, a mesh master without NTP. A clock that is not set
  takes any source; a clock that is set takes a source that ranks equal or higher than the one
  that set it. A command of the operator always sets the clock (NTP replaces that time at its next
  reply), and a clock that mesh time set keeps following its named master, down to what the
  device had itself: on a device whose RTC, CM5 or ring set the clock first, a master's time that
  is no longer from NTP does not replace an NTP-backed one. Every source goes through this one
  check (the RTC, `timeset`, `rtcset`, the ring, the CM5, mesh time), one at a time. lwIP's SNTP
  client still sets the clock itself and is reported afterwards; from the moment it has, the
  other sources are ranked against NTP (the CM5 in the same loop lap could overwrite a fresh NTP
  time and be labelled "ntp").
- Mesh time follows the same table: a device whose clock came from the CM5, the RTC chip or the
  ring now takes the time of a named master whose clock is from NTP (it was ignored as "better
  source"), and a ring-set clock no longer takes a master's time that is not from NTP. `time` and
  `espnowtimestatus` name the source `mesh-ntp` when the master's clock is from NTP, `mesh`
  otherwise. No change to the TIME_SYNC frame.
- `timeset` and `rtcset` read their argument the same way: `YYYY-MM-DD HH:MM:SS` is device-local
  time unless the word `utc` follows it (`local` may be written out), and a Unix timestamp is UTC.
  `rtcset` used to read the same text as UTC. `rtcset` now also sets the system clock, and both
  reply with the local time, its UTC offset and the UTC time. `rtcsync to` is refused, with the
  reason, while the clock is set from a source that outranks the chip.
- The DS3231 is adopted at boot, by the RTC task and as the NTP fallback only when it is trusted:
  this device has set it and its oscillator-stopped flag is not up. The boot line says what
  happened ("System time set from the RTC" / "RTC time not adopted: <reason>"). A chip that lost
  power is no longer taken as good from the second boot on (the flag used to be cleared when the
  chip was opened); it is trusted again once a time is written. `rtcsync to` takes a chip that this
  device has not set, by hand, and marks it set.
- One timezone list for the setup wizard and the settings: 44 entries from UTC-12:00 to UTC+14:00,
  including +12:45, +13:00 and +14:00; the settings list is built from it, one line per offset.
  The offset is fixed and labelled "no automatic daylight saving". A stored offset that two zones
  share re-opens on its standard-time entry (a saved EST came back as CDT).
- `time` and `time json` show the system clock. On a board with a DS3231 they showed a live read
  of the chip, also a chip that was not adopted, while `synced` was false; the chip's reading is
  `rtcread`, and `time` names it on its own line while the clock is not set.
- `time json` adds `timeEpochMs` (UTC epoch ms, `null` while the clock is not set) and
  `tzOffsetMinutes`; `rtcread json` (and the `rtc` object of `sensors json`, ESP-NOW and MQTT) adds
  `"utc":true`: its date and time fields are UTC.
- `sessionlist json` and `/api/sessions`: each web session carries `createdAtEpochMs`,
  `lastSeenEpochMs`, `expiresAtEpochMs` (UTC epoch ms, `null` while the clock is not set) and
  `createdAtUptimeMs`, `lastSeenUptimeMs`, `expiresAtUptimeMs`. They replace `createdAt`,
  `lastSeen`, `expiresAt`, which held epoch ms or uptime ms depending on the clock.
- `pendinglist json` and `/api/admin/pending`: `requestedAtEpochMs` (UTC epoch ms or `null`)
  replaces `timestamp` (an uptime). The same key is stored in `pending_users.json`.
- Stored files: an IP ban carries `bannedAtEpochMs` (was `bannedAt`, an uptime); a backup carries
  `createdAtEpochMs` and `createdAtUtc` (was `timestamp`, an uptime as text); a saved Wi-Fi network
  no longer carries `lastConnected` (an uptime nothing read), and joining Wi-Fi no longer rewrites
  settings.json. Files written by earlier firmware are not converted.
- GPS track files (`sensorlog` format `track`) stamp each row like the CSV format: `timestamp_ms`,
  UTC epoch ms when the clock is set, uptime ms when it is not. A row used to carry a time of day
  without a date.
- The web Users panel shows creation, request and session times in the device's local time with
  its UTC offset (it showed the stored UTC time as if it were local, and the browser's own zone
  for sessions), and shows the address and start time of web sessions again.

### Fixed (time)
Host-tested and built; not run on a device.
- "Is the clock set" is asked of `System_Clock` everywhere: a clock that was never set counts up
  from 1970 and passed the old `> 0` tests, so a mesh identity's creation time, a bond time, a boot
  anchor and an automation's first run could be stored as dates in 1970. They are stored as 0 /
  not at all while the clock is not set. An automation added while the clock is not set gets its
  first run from the scheduler once the clock is set (a time, monthly, yearly or interval trigger
  without a next run is given one, without firing).
- A DS3231 that does not answer a register read in full is a failed read (a short read passed as
  success, so an unreadable oscillator-stopped flag read as "not set").
- A dark NTP timeout on a board whose RTC is not trusted prints `[INFO] RTC time not used:
  <reason>` instead of an `Error: [RTC] ...` reply outside any command.
- HTTPS certificate expiry (`certinfo`, the warning at start) is computed in UTC; it was off by
  the timezone offset.
- The glasses' short waits (microphone read, scan and connect waits, image probe pacing) and the
  lens overlay no longer end at once or stick when `millis()` wraps after 49.7 days; a web session
  expiry can no longer be stored as "none".
- Removed the display logout screen's "Session ended" message, whose timer was never started.

### Changed (events, notifications and retention)
- A commanded Wi-Fi disconnect (`wifidisconnect`, `closewifi`, `radiopower off`) posts
  `wifi_disconnected` once, from the radio's own event with the network name and reason; it used to
  be posted twice (EVT-4). A stopped connect attempt with no link still posts it once.
- `sd_write_failed`, `settings_save_failed`, `sensor_fault`, `wifi_connect_failed` and
  `g2_disconnected` now reach the notification centre and show a toast, rate-limited (one a minute;
  `wifi_connect_failed` one in 10 minutes, `g2_disconnected` one in 30 s) (EVT-2).
- The low-storage notice (`fs_low_space`) comes once per low episode instead of once per boot: once
  space is back it warns again the next time it runs low (B10).
- `setting_changed` names the setting by its command name (for example `bleautostart`), not by its
  label, which nine settings shared; renaming the device posts it once (it was posted twice), and
  debug settings post it too (SET-6).
- Transcripts are never removed by the storage clean-up any more (B12): only old sensor logs and
  then old health files go. A volume too full for a transcript refuses it with "Transcript storage
  full or unavailable".
- A refused `openg2` (for example "already connected") no longer switches the saved Bluetooth mode
  to client; it is saved only once a connect starts (RAD-6).
- Bond mode is marked experimental for 1.0 in `bondconnect`, `bondstatus` and
  `espnowbondmodeenabled` help, the Bonded Device web page and the docs (D3). No behaviour change.

### Fixed (ANO rotary encoder)
- A RIGHT tap is SELECT, sent when RIGHT is released; holding RIGHT and pressing IN is START only.
  RIGHT used to fire SELECT the moment it was pressed, so outside the menu every RIGHT press
  jumped to Quick Settings and the START chord always opened Quick Settings first (and the chord's
  IN also counted as A). RIGHT is SELECT only: it no longer also moves right in the modes that read
  a right step (one tap did two things there). Owner decision 2026-11-22.
- Taps shorter than one poll (90 ms) are no longer lost: the poll reads the seesaw's change flags
  and counts a button that was released at both reads with its flag set as one press. A press
  that lands between the buttons read and the flags read is still counted once, not twice.
- An unplugged or failing board is now seen: every read is checked (buttons, change flags, the
  wheel's delta), so the I2C health records and the auto-disable after repeated failures work,
  and a failed read no longer turns into phantom buttons or a burst of scroll steps.
- `inputautostart on` now starts the ANO at boot without the OLED (it used to start only through
  the OLED's boot and menu path); the menu path no longer asks again while that start is queued.
- Reopening the ANO after `inputbus` moved it now talks to the new bus (the seesaw object stayed on
  the first bus's wires). The bus and the address are taken at `openinput` and kept until the next.
- The board is begun once (it was reset three times while holding the bus for up to 3 s).

### Changed (ANO rotary encoder)
- New `anoencoderstatus [json]`: connected, product, bus, address, poll interval, rotation,
  button swaps and start at boot (schema 1, `docs/APP_JSON_CONTRACT.md`).
- `anoencoderi2caddr` takes 0x49..0x50 in hex or decimal (the A0-A2 jumpers), refuses an address
  another device of this build uses on the input bus, and applies at the next `openinput` (it said
  "reboot required"); the setting has a list of the eight addresses on the Settings page.
- `anoencoderread` no longer opens the board by itself: while the encoder is closed it answers
  "Error: The ANO encoder is not open. Start it with 'openinput' ...". Its text reply names the
  buttons held; the rotary "axis" (always vertical since the RIGHT-tap toggle was removed) is gone
  from the web card, the G2 page and the OLED's remote view. The reading's wire format is
  unchanged: `axis` stays in the JSON as 0 and `buttons` keeps the device-native bits.
- `/api/sensors?sensor=anoencoder` answers the shared reading envelope in every case (it answered
  `{"val":0,"error":...}` when closed or not built). On/off arguments of `anoencoderinvert`,
  `anoencoderswapud`, `anoencoderswaplr` and `inputautostart` use the shared parser and reply.

### Fixed (IMU, BNO055)
- A BNO055 strapped to 0x29 (ADR high) can be used: the new `imuaddress [0x28|0x29]` setting
  (applies at the next `openimu`; a running IMU keeps reading the address it was opened at until
  then; refused, by the command and again at `openimu`, when another device of the build holds
  the address on the IMU bus) is the address the start check, the driver, every reading, the I2C
  health record, the auto-disable, autostart and the RAM-flush resume all use. Before, the start
  check and every poll looked only at 0x28, while `detect` also counted any answer at 0x29 (a
  VL53L4CX ToF, say) as the IMU; it now looks only at the configured address.
- Starting the BNO055 no longer holds the I2C bus for up to about 10 s: the driver talks to the
  chip's registers itself (the Adafruit library is no longer used), each register access is one
  short transaction and every wait (power-up, the 650 ms reset) sleeps with the bus released, so
  the OLED, the fuel gauge and the encoders on the same bus keep running. A step another device's
  long transfer delays is tried again. The start takes about a second, ends within 4 s even with
  every bus access at its worst case, and a failure says why (`Error: No BNO055 answers at 0x29 on
  bus 1. ...`, another chip at the address, no answer after its reset, the bus staying busy),
  instead of "timeout after 3s" whatever happened.
- Rotation detection works: it compared the gyro (rad/s) with 100 as if it were deg/s, so it never
  fired; `imuactions` now shows the rate in deg/s, and the web card labels the gyro rad/s.
- The web page's 3D view turns the right way: it was passed yaw, pitch, roll where it takes pitch,
  roll, yaw.
- The readings are the chip's own by default: the mounting correction (`imuorientationcorrection`)
  is off and `imuorientationmode` is 0 (they were on and 8, tuned to one mounting, which swapped
  pitch and roll), and the stored pitch is never clamped to ±75° any more (only the web 3D view
  clamps its drawing). The logs, ESP-NOW, MQTT, the G2 page and the events get the unclamped pitch.
- The motion events no longer count renders as samples: the OLED IMU page and `imuactions` read the
  detector's state instead of running it again on the same reading, and a start no longer reads as
  a shake (the detector's history starts from the first reading).

### Added (IMU, Adafruit 4517)
- The Adafruit 4517 (LSM6DSOX accelerometer and gyroscope + LIS3MDL magnetometer) is the IMU's second
  chip: `IMU_DEVICE_TYPE 2`, and "Adafruit 4517 (LSM6DSOX + LIS3MDL) on I2C" in the guided setup's
  "Motion sensor" choice. Register level, no library: each chip is one short bus transaction per
  sample, a failed read counts towards auto-disable, and the start (identity, reset, configuration,
  read-back) never holds the bus while it waits.
- The firmware fuses the 4517 itself at 50 Hz (a Mahony filter written from the published
  equations) after measuring the gyroscope's offset for about a second at `openimu`; the reading
  readers see is refreshed every `imudevicepollms`, and the motion events see every sample. The
  LSM6DSOX detects taps and free falls on the chip (latched, read with each sample), so a short
  knock is not missed between samples, and a sample whose magnetometer read fails (an OLED frame
  holding the shared bus) keeps its tap. The accelerometer's output is low-pass filtered at about
  21 Hz so vibration does not alias into the 50 Hz samples. A board moved during the gyroscope
  measurement is measured again (up to 5 s) before the offset is given up. `closeimu` powers both
  chips down.
- First version: tilt, flip and tap. The magnetometer is read (`mag` in `imuread json`) but not
  calibrated yet, so the yaw counts from the start (`imuread` says "Yaw (relative)") and there is no
  magnetic heading (`docs/APP_JSON_CONTRACT.md`).
- `imumagaddress [0x1C|0x1E]` (4517 builds) sets the magnetometer's address; `imuaddress` takes 0x6A
  or 0x6B there. Both chips' addresses are checked against the other devices of the build by
  `imuaddress`, `imumagaddress`, `imubus` and `openimu`.

### Changed (IMU)
- The IMU is a motion layer with one backend per build (`HAL_Motion`): `IMU_DEVICE_TYPE` picks the
  chip (1 = BNO055, the default; 2 = Adafruit 4517 LSM6DSOX + LIS3MDL). The guided setup shows a
  "Motion sensor" choice (None / BNO055 / Adafruit 4517). The commands and settings keep their names.
- The `imu_orientation` and `imu_walking` events wait for the new state to hold for 3 readings and
  at least 200 ms (the same as before at the BNO055's 200 ms poll; at the 4517's 50 Hz three
  readings alone would be 60 ms).
- `imu_shake` compares the variance of the readings of the last 2 s, whatever the reading rate (at
  the BNO055's 200 ms poll the last 10 readings, as before; at 50 Hz a single knock no longer reads
  as a shake). `imu_walking started` needs two steps in a row (at most 2 s apart) instead of one.
  On the 4517 the knock's own readings (150 ms after a chip-detected tap) count neither toward a
  shake nor as a step.
- `imuread json` (and the `imu` entry of `sensors json` and the ESP-NOW reading) adds `"mag":{x,y,z}`
  (µT) and `"cal"` (the chip's calibration byte) when the chip has them; the BNO055 has both
  (`docs/APP_JSON_CONTRACT.md`). `imuread` shows the magnetometer too.
- `imuautostart` and the angle offsets use the shared on/off and number replies.

### Changed (IMU on the pages, the OLED, the lens and the logs)
Host-tested and built; not run on a device.
- The web Sensors page and the dashboard find the IMU whichever chip the build has: they read the
  names of the device table's IMU rows instead of looking for a device called "BNO055", so a build
  with the Adafruit 4517 shows its IMU card (it showed none). The card names the build's chip, and
  the "detected but not compiled" notice names the chip the table has.
- A yaw that is not a compass heading is not shown as one. The Adafruit 4517 has no heading until
  its magnetometer calibration lands, so its yaw counts from the IMU's start:
  - the OLED IMU page shows the chip's name and its temperature, then `P: R: Yrel:` (with a heading:
    `Y: P: R:`; yaw is shown in 0..359 and the mark shortens to `Yr:` when the row would pass the
    panel's 21 characters), the acceleration, and a heading line (`Hdg:` with the compass point, the BNO055's
    magnetometer calibration `c0`..`c3` and the field strength) only with a heading. Open without a
    reading yet, it shows the chip's name and "Waiting for data..." instead of zeros;
  - the web IMU card writes "Yaw (relative)";
  - the G2 lens row leaves yaw out (`P-24 R3`) and its readout writes `Yaw  : 123 rel`; the lens
    names the build's chip (it said BNO055);
  - the BLE sensor stream keeps its `imu.heading` key and sends `null` there
    (`docs/APP_JSON_CONTRACT.md`). The BNO055's values are unchanged everywhere.
- `imuread json`, the `imu` entry of `sensors json` and the web page's own reading add `"hdg"`
  (true: yaw is a heading from magnetic north) and `"backend"` (the chip). The reading sent over
  ESP-NOW and MQTT is unchanged. The `imu` entry of `sensors json` is named after the build's chip
  ("LSM6DSOX orientation" on a 4517 build).
- The sensor log keeps its ten IMU columns for every chip; an IMU that is open without a reading
  yet (the 4517's first second) writes empty fields instead of zeros, and the text log leaves it
  out.

### Added (IMU)
Host-tested and built; not run on a device.
- Automation conditions on the motion sensor: `IMU_PITCH`, `IMU_ROLL` and `IMU_TILT` (degrees; tilt
  is the larger of the two), `IMU_POSE` (`FACE-UP`, `FACE-DOWN`, `PORTRAIT`, `PORTRAIT-INV`,
  `LANDSCAPE-R`, `LANDSCAPE-L`: the pose the last `imu_orientation` event announced, so
  `IF IMU_POSE=FACE-DOWN` is "flipped over") and `IMU_TAP_AGE` (seconds since the last tap, for an
  hour after it). A closed IMU, no reading yet, a reading the IMU stopped refreshing (older than
  two `imudevicepollms` periods and a second) or no tap in the last hour makes the condition false.
  The web Automations page lists them. There is no heading condition yet.
- `imustatus [json]`: the build's chip, its bus and address(es), whether the chip detects taps
  itself, whether yaw is a compass heading, and how the start's gyroscope offset went (the 4517
  measures it at each `openimu`: `still`, or `moving` when the board never held still, which makes
  yaw drift faster until the IMU is opened again).
- Adafruit 4517: the start also reads back the accelerometer's filter setting and the I3C-off
  setting (CTRL8_XL, CTRL9_XL), so a lost write is reported instead of leaving the samples
  unfiltered.
- Adafruit 4517: a read that returns only zeros fails. That is what the LSM6DSOX answers after its
  supply was cut and came back (it is in power-down with its settings gone); the zeros were taken
  as a reading, and so as a free fall. The failed reads now count as device errors, and the IMU
  is auto-disabled with a `sensor_fault` event after the usual number in a row; `openimu` starts
  it again.

### Added (IMU as the input device: taps and tilt)
Host-tested and built; not run on a device, so the thresholds below are first values.
- A new input device, `INPUT_DEVICE_TYPE 5` ("Motion sensor: taps and tilt" in the guided setup):
  the motion sensor drives the OLED menus and the on-screen keyboard, with no gamepad or wheel.
  It needs the Adafruit 4517 (`IMU_DEVICE_TYPE 2`), whose chip detects taps; a build that
  selects it with the BNO055 or without the IMU stops with an error.
- Taps are the buttons: one tap is A, two are B, three are Y, four are X. A button arrives once
  no further tap has followed for the tap window (`imuinputtapms`, 200..800 ms, default 350), so
  every press is that much later than its last tap. Six or more taps do nothing.
- Tilt is the joystick: leaning the device more than the tilt angle (`imuinputtilt`, 8..40
  degrees, default 15) from its centre pose moves left, right, up or down, one direction at a
  time, with the menus' usual repeat while it is held. The centre pose is the one the device is
  in when the input starts; five taps or `imuinputzero` take the present pose instead, so a
  device stood or hung another way does not scroll on its own. A lean of more than 60 degrees
  centres the joystick until the next re-centre. `imuinputswapxy`, `imuinputinvertx` and
  `imuinputinverty` fit the directions to how the sensor is mounted.
- A sustained shake is START (`imuinputshake off` turns that off). SELECT has no gesture, so
  what only SELECT does (Quick Settings from outside the menu, the keyboard's mode key) is not
  reachable from this input.
- `openinput` opens the IMU itself and keeps it open: `closeimu` refuses while the input runs.
  `closeinput` stops the input and leaves the IMU open. `imuinputread [json]` shows the state,
  the lean, the joystick and the taps being counted.
- To other devices and to MQTT the input reads as a gamepad (`x`, `y`, `buttons` in the
  gamepad's layout); its `inputDeviceType` is 5.
- `feathers3-status-sign` uses it as its only input device in place of the ANO wheel; the
  one-time setup block in `configurations/README.md` changed with it (no `inputbus` line).

### Added (IMU: per-sample hook and holders, for the IMU input device)
Host-tested and built; not run on a device. The IMU input device (above) is its first user.
- A consumer can take every IMU sample instead of the reading published every `imudevicepollms`:
  one hook (`imuSampleHookRegister` / `imuSampleHookUnregister`, `HAL_Motion.h`), called by the IMU
  once per sample (50 Hz on the Adafruit 4517, every `imudevicepollms` on the BNO055) after the
  motion events have seen it. A sample carries its time, pitch and roll before the mounting
  correction, the acceleration, which way is up as a unit vector (4517), whether a tap happened
  since the previous sample (no 200 ms lockout, unlike the `imu_tap` event; on the 4517 the chip
  latches it, so a knock between two samples is not lost; the first sample after a pause of more
  than 100 ms carries none, since the latch may be stale) and whether the device is being shaken.
  When the IMU closes, for whatever reason, the hook gets one last call marked `stopped`.
  Unregistering returns only when no call is in progress.
- A consumer that needs the IMU open holds it (`imuHold` / `imuRelease`). While one does,
  `closeimu` answers `Error: The IMU is in use by <who> and stays open for it. Stop it first, then
  run 'closeimu'.` and closes nothing. A `closeimu` that was accepted just before the hold is
  dropped when its turn comes (`[IMU] Close dropped: ...`). A held IMU that stopped by itself
  (repeated bus failures) is not refused: `closeimu` then answers as for any stopped sensor and
  cancels its automatic restart. `imustatus` shows who holds the IMU (`"heldBy"` and
  `"sampleHook"` in `imustatus json`).

### Changed (I2C buses and addresses)
- Every `<device>bus` command (`oledbus`, `fuelgaugebus`, `inputbus`, `imubus`, `tofbus`,
  `thermalbus`, `apdsbus`, `gpsbus`, `fmradiobus`, `rtcbus`, `presencebus`, `matrixbus`,
  `servobus`, `encoderbus`) refuses a bus where an address the device uses is already taken by
  another device of this build, with the same one-line reply as the address setters (for example
  `Error: 0x36 on bus 1 is in use by Encoder (instance 1). fuelGaugeBus stays 0; ...`). Both of the
  OLED's addresses and each chip of a two-chip device are checked.
- `open<sensor>` / `close<sensor>` of a device with one instance refuse an instance number:
  `openimu 2` answers "Error: imu has one instance." (they ignored arguments).
- A device counts as connected (command help, `sensors`, the ESP-NOW capability report) when the
  last bus scan found something at the bus and address this build uses for it, not when any
  scanned device's name matched. The ESP-NOW manifest's `sensorStatus` flags follow it: true only
  for a sensor this build has, found at its configured bus and address (before, a device at the
  address counted whatever the build). Its `presence` flag looked at 0x61 and now looks at the
  presence sensor's real address.

### Added (build configuration)
- `xiao-status-sign`: a saved XIAO configuration for the meeting-room status sign. Two Adafruit
  4991 encoder boards on STEMMA QT are lit green or red with the LED commands (`ledcolor encoder`,
  `ledcolor encoder2`); Wi-Fi, the web interface and automations stay as in `xiao-default`;
  camera, microphone, assistant, ESP-NOW, maps and the Raspberry Pi link are off. The boards'
  addresses (0x36, 0x37) are device settings, set once after setup (`configurations/README.md`).
- `feathers3-status-sign`: the same sign on a FeatherS3[D] (no flash encryption) with the OLED,
  a DS3231 clock (0x68, bus 0), the battery gauge and an external antenna, an Adafruit ANO wheel
  for the OLED menus (`INPUT_DEVICE_TYPE 2`, until the motion sensor becomes the sign's input), an
  Adafruit 4517 motion sensor (`IMU_DEVICE_TYPE 2`) and the web Sensors page. The first encoder
  board, the OLED, the wheel and the motion sensor are on bus 1; the second encoder board (0x37)
  is on bus 0 with the fuel gauge (0x36) and the clock. `configurations/README.md` has the wiring
  and the one-time setup commands in the order the address checks accept.
- `wifiexternalantenna` (FeatherS3[D]): selects the u.FL antenna through the board's RF switch
  (GPIO41 high at boot, reboot required). Off by default, and the pin is then never driven, so an
  original FeatherS3 on the same build is untouched.

### Changed (display header bar)
- The header bar on the OLED and the P4 screens is laid out by one set of rules
  (`OLED_HeaderCore.h`): nothing overlaps any more; a long title ends in a small `…` mark
  instead of running under the battery, and a deep folder keeps `Files>` and the folder you
  are in. The busy hourglass of an OLED command moved into the bar, left of the bell and
  battery: it no longer covers the scroll arrow or the first row, and nothing else in the bar
  moves when it comes or goes. The bell is a real bell icon and the `|` before the battery is
  gone. Boards with no battery measurement no longer show `--%`. The Automations page counter
  (`3/12`) shows in the bar (it was erased every frame). The bar now updates by itself when the
  battery, USB or unread count changes, also on a still screen.
- A capture dot shows in the bar on every screen while the microphone or the camera is in use
  (recording, dictation, transcription, the wake word, a camera stream or video recording).
- No screen draws in the header rows any more: Presence, APDS, Thermal, Change Password, the
  "System Error" fallback and the Map popups start under the bar, which shows their name (Map
  popups: `Map Menu`, `Goto WP`, `Load Track`, a layer name...). The thermal image shrinks to fit
  between the bar and the footer on the 64 px OLED. The Map track status no longer overprints
  its first rows; its `B:OK` and the map info's are in the footer.
- The on-screen keyboard's top line uses the same rules: a long prompt ends in the `…` mark
  instead of running into the page label (`abc`, `ABC`, `123`, `sym`, `PAT`, the live mic), which
  stays at the right edge; the busy hourglass and the capture dot show there too.
- New admin command `oleddump [first-row] [rows]` prints the screen as text (`#` lit, `.` dark)
  over the console or HTTP, up to 31 rows per reply.

### Changed (guest web view)
- A guest (owner decision B6: guests view interfaces only) now sees every web page and every
  control. A control that changes the device answers with the refusal popup ("Guest accounts are
  view-only") instead of being hidden; the Command Line link is listed and its page says it is not
  available to a guest. The pages that load their data with read-only status commands work for a
  guest: ESP-NOW status, mesh health, the device list, device info, topology results and bond
  status, the Bluetooth page's G2 toggles, the Edge Impulse card and the Speech tuning values.
  Files, logs, recordings, camera pictures, transcripts and battery history are still refused and
  now say so on the page (they used to stay empty, show `guest_forbidden`, or pop up raw JSON). A
  signed-in guest gets its name and Logout in the menu bar instead of a Login button. The
  command reply for a guest is now "Error: Guest accounts are view-only. This command is not
  available to a guest." A refused form post (`hw.postFormText`) now rejects with the reply's
  reason instead of its raw JSON, so a page that also shows the error (R1 Health) still gives one
  popup. Host-tested (`web_guest_gate`, `web_guest_view_browser`,
  `remote_command_authority`); not checked on a device.
- Guest privacy (owner decision, 2026-11-22): the ESP-NOW message history is admin-only, on
  the web (`/api/espnow/messages`) and as the `espnowmessages` command, since it carries the
  output of remote commands; a user's ESP-NOW page says "Message history is for administrators
  only." A guest no longer sees the message history, the ring's health data (`/api/health/status`)
  or the LLM chat (`/api/llm/chat/turns`, `/api/llm/result`); the ESP-NOW and R1 Health pages say
  the data is not available to guests and stop polling. A guest's settings view (`/api/settings`)
  leaves out the saved Wi-Fi networks and the joined network's name and shows "(not shown to
  guests)" for the MQTT broker host and user name and the LLM gateway address, as the MQTT page
  does; users and administrators see them as before. Host-tested (`web_guest_gate`, `web_guest_settings_view`,
  `web_guest_private_pages`); not checked on a device.

### Fixed (storage, files and the web worker)
- One free-space reserve on flash (FILE-3, UP-16): web uploads to flash may now use what is free
  above the shared 100 KB reserve (not 90 % of free space), and the refusal shows that figure;
  an upload to the card may use all of its free space. Photos, transcripts and QuickNotes check
  the same reserve instead of their own copies. The battery log skips a row while flash is below
  the reserve and `batterylog status` counts the skipped rows.
- ESP-NOW SD capture (UP-13): the capture no longer waits for the filesystem on the Wi-Fi path,
  later parts are named `capture-<stamp>-part<k>.log` (no more growing names), and one boot's
  capture stops at 256 MB with a warning.
- The SD write probe (UP-15) removes its file when the read-back open fails, and removes leftover
  `HWPRnnnn.TMP` files when all 16 names are taken, so the card no longer reads as unwritable.
- Backups (G-31) include `/system/notifications.json` (the device notification levels) in the
  settings category when it exists, and a restore accepts it.
- The Log Viewer (FILE-5) has a View SD Card button when a card is in, so logs that moved to the
  card when flash ran low can be opened.
- `perftop` (S-14) shows who holds the filesystem lock now and the longest hold since boot.
- The live-events request (S-7) leaves as soon as its event queue is empty instead of holding the
  only web worker for 600 ms. Host-tested; not checked on a device.

### Fixed (web pages, tests and docs)
- The CLI page (S-13) no longer downloads the whole log mirror twice a second: each poll sends
  the change counter of the text it shows and an unchanged mirror answers 204 with no body.
- The Sensors page RTC card (SEN-4) uses the same local-time conversion as the display, and the
  weekday always follows the local date.
- A Dark Room's restart removes only its own save, not every page's saved browser state.
- `otastatus` and the OTA commands on a build without recovery OTA name every board that has it
  (qtpy_esp32 and the xiao_s3 deployment were missing). `espnowpairmode` help and reply say
  pairing never happens by itself instead of "no longer auto-pairs".
- The OTA tools, web UI page harnesses and model tools now run in the host ctest suite
  (P0-1c); two stale web UI checks and a JSON fixture read as script were fixed on the way. Five
  page harnesses now fail on a console warning or error instead of hiding it (G-18). New host
  checks: every Markdown link resolves (G-22) and NOTICE.md names every locked component.
- Docs: `docs/TROUBLESHOOTING.md` (diagnostic commands, a serial console without a reset);
  battery runtime and current draw are stated as unmeasured (G-47); NOTICE.md lists
  esp32-camera, esp_h264 and esp-libhelix-mp3; current OTA partition sizes (G-29); release builds
  use `tools/build_board.sh` (G-03); dead links and temporary paths removed (G-22);
  `tools/vendor_arduino.sh --compare` (G-25).

### Changed (no pre-1.0 data; automations, mesh role, setup, status)
- 1.0 boards start erased, so the readers for data saved by older firmware are gone: the old
  ESP-NOW and Bluetooth name keys in `settings.json` are no longer moved into the device name, the
  `g2_worn` event name no longer resolves (use `g2_plugin_alive`), ESP-NOW peer files of version 1
  and plaintext MACs or keys in the device registry are not read, the one-time
  `devices.pre-psram.json` registry backup is gone (a registry entry that does not come through
  whole now keeps a copy of the file before the next save, as other damaged entries did), the
  device key no longer tries the byte-swapped flash id of older IDF releases, and `users.json` is
  not cleaned of `lastSeenSec`.
- Automation conditions: `MOTION` reads the presence sensor's (STHS34PF80) motion flag, not the
  APDS9960's proximity; `HUMIDITY` (no sensor ever fed it) is gone; `TIME`, `HOUR` and `DAY` are
  false until the clock holds a real date. An `automations.json` that does not parse is now
  reported once (console, system log and a `config_file_corrupt` event) instead of silently
  running nothing.
- A backup master promoted by failover is no longer saved as master: an unrelated settings save
  keeps the backup role, `espnowmeshrole` says when the master role is a promotion, and setting a
  role with it ends the promotion.
- The setup wizards refuse a display label, room or zone that `espnowfriendlyname`,
  `espnowroom` or `espnowzone` would refuse, say why, stage nothing from the refused page and ask
  for its fields again.
- The ESP-NOW capability summary and bond status report HTTP and Bluetooth as running only while
  they run (they followed the boot autostart settings). A start or stop of either is pushed to the
  bond partner with the next status; the capability summary is as of the last bond sync.
- USER_SYNC frames not sealed in a session are now dropped by the receive table as well as by
  the handler.
- `FATAL: Filesystem initialization failed` now says why (no `littlefs` partition, a partition
  that does not mount, or a blank one that could not be formatted) and how to fix it.
- The recovery updater's `status` and `/status` show the last finished update (`resultCode`,
  `resultSequence`, `resultDetail`).

### Added
- Boot debug file (owner decision B13): every boot runs with all debug output on until boot
  finishes - every debug flag and sub-flag, every debug check, the log level at `debug` and every
  ESP-IDF tag at the build's level (an esp_log hook catches its lines) - into a 256 KB PSRAM buffer
  (4 KB of internal memory on a board without PSRAM) instead of the console or the normal logs;
  lines the saved settings would show still appear as usual. The saved settings (the defaults on a
  first boot) apply again after boot. A full buffer keeps the start of the boot and its newest
  lines with a `[GAP]` line between them. The buffer is saved as `boot-debug-1.log` on a writable
  SD card (`/sd/system/sys_logs/`, last three boots kept as `-2`, `-3`), otherwise on flash
  (`/system/sys_logs/`, newest boot only), with a header that records the capture's start and end
  uptime, the lines and bytes in all (dropped ones included), kept and dropped, and the
  wall-clock time spent capturing. `bootdebug [on|off]` (also in the debug settings on the web and
  OLED) turns it off for the fastest boot (on by default; from the next boot) and shows where this
  boot's file went. Admin-only to read (`fileview`, web file browser). P4X-EYE: the capture starts
  before the C6 companion's bring-up, so ESP-Hosted's lines of the whole boot are in the file; the C6 console
  mirror now runs during every boot, with the C6's boot messages shown at INFO, and stops when boot
  finishes unless `c6console on` or a companion fault keeps it.
- `fileview` pages a file of any size: past 60000 B it reads one page at a time straight from the
  file (JSON shown as stored there) instead of stopping at its read limit.
- The LED commands take the light as an optional first word: `ledcolor [target] <colour>`,
  `ledeffect [target] <effect> ...`, `ledbrightness [target] <0..100>` (admin, saved per light),
  `ledclear [target]`, with the targets `onboard` (the board's NeoPixel), `encoder` (every pixel of
  the encoder board) and `encoder:<n>` (one pixel). Left out, the target is `onboard` (the encoder
  on a board without an onboard LED), so automations, MQTT, voice, the web, the app, the OLED and G2
  pages and the startup effect keep driving the light they drove. New `ledstatus [json]` (anyone)
  lists every light of the build, connected or not, and what it shows. The onboard LED's colours,
  effects and timing are unchanged; a malformed `encoder:<n>`, a pixel past the board's count and a
  light the build or board does not have are refused, and `ledclear` with extra words is refused.
- The encoder board as an ordinary optional I2C device named `encoder`: an Adafruit 5752 I2C Quad
  Rotary Encoder (four RGB pixels, address 0x49-0x50) or 4991 Rotary Encoder with NeoPixel (one,
  0x36-0x3D), told apart by the product id the board reports and used for its pixels (the knobs and
  switches are not used). `openencoder` / `closeencoder` and `encoderautostart` (admin) through the
  sensor queue, start at boot and automatic restart; `encoderstatus [json]`, `encoderaddress` and
  `encoderbus` (admin, saved). Frames are written only when the colours change, at most about 30 a
  second, and a busy bus skips the frame. A board missing at boot logs one line; an LED command to
  it reconnects a board meant to be open (at most every 2 s). On the FeatherS3[D] the device never
  opens 0x36 on the fuel gauge's bus. Build option `CUSTOM_ENABLE_ENCODER` (off on every board,
  offered by `tools/build_config.py` on the FeatherS3, FeatherS3 FE, Feather ESP32 V2, QT Py ESP32
  and XIAO ESP32-S3). Built, not yet run on either board.
- Up to four encoder boards at once. Instance 1 is `encoder` as before (same commands, settings
  keys and replies); instances 2-4 take their number after the command word: `openencoder 2`,
  `closeencoder 2`, `encoderstatus 2 [json]`, and the setters take the instance before the value,
  `encoderaddress 2 0x37`, `encoderautostart 2 on`, `encoderbus 2 1` (one word is still instance
  1's value, so `encoderautostart 1` still means on). Instances 2-4 start with no address and are
  not opened, scanned as themselves or pre-registered until one is set (`encoderaddress 2 0`
  unsets it again); `openencoder 2` without one says so. Each board has its own connection,
  colours, brightness, start at boot, automatic restart and failure count, and its events and log
  lines are named `Encoder 2`. `sensorautostart encoder 2 on` works too; `sensorautostart <sensor>
  1 <on|off>` is accepted for every sensor. New settings keys `hardware.encoder.encoder2Address`,
  `encoder2Bus`, `encoder2Brightness`, `encoder2AutoStart` (and 3, 4), all admin-only through their
  commands; `encoderstatus 2 json` adds `"instance":2`. The LED commands reach board n through the target
  `encoder<n>` (every pixel) and `encoder<n>:<p>` (one pixel): `ledcolor encoder2 red`,
  `ledeffect encoder3 pulse red`, `ledclear encoder2:1`, `ledbrightness encoder2 30`; `encoder1`
  is refused with a hint that board 1 is `encoder`, and a board past 4 with the range. `ledstatus
  [json]` lists each board 2-4 that has an address (JSON: `"target":"encoder2","instance":2`);
  board 1's lines and object are unchanged. Every instance's settings live in PSRAM. Built, not
  yet run with two boards.
- Seesaw boards are known by their product id: a driver reads it before it begins or resets a
  board (the gamepad's reconnect path too), so the gamepad and ANO drivers no longer take, or reset,
  a seesaw board of another product. `i2cscan`, discovery and `detect` read it only where two
  compiled devices of different products can share the address (the encoder's configured address,
  0x49 with an ANO or gamepad build), and name the board by it.
- The G2 glasses' Health panel insights page (its second page, glasses firmware 2.3.2.14) shows
  up to three lines from R1 ring history over the most recent days with data (`ring insights days`,
  1-7, default 3): heart rate range and average with HRV under the same icon, steps per complete day
  (today left out), and sleep per night, or SpO2 when there is no sleep; a note ("Averages of the past 3 days")
  ends the last line under two blank rows. With no history it shows the
  glasses' own "gathering insights". Sent to the right temple after the Health panel snapshot on
  each connect and when the lines change (at most once a minute), one retry without an echo, paused
  during voice sessions and QuickNote; it runs while `ring panel feed` is on. New commands
  `ring insights status`, `ring insights preview` and (admin) `ring insights send`,
  `ring insights feed [on|off]`, `ring insights days [1-7]`; settings `g2HealthInsightsFeed` (on by
  default) and `g2HealthInsightsDays` (default 3). The message is the phone's captured layout (cmd 4,
  at most three items); host-tested against the capture, not yet run from the firmware on the glasses.
- A sensor that switched itself off after repeated I2C errors is started again by itself when its
  `<x>enabled` and `<x>autostart` are both on: after 30 s, 2 min, 10 min, then every 30 min. Five
  minutes of clean running reset the waits. `close<x>`, `<x>enabled 0` or `<x>autostart 0` end it;
  `open<x>` starts it at once. A missing sensor costs one address probe and one log line per try and
  shows no toast. Boards without I2C sensors are not affected. Host-tested, not yet run on a board.
- Low internal memory (`heap_low`) and low flash space (`fs_low_space`) now appear in the
  notification centre and, at most once in 10 minutes per kind, as a web toast, a G2 card and a
  phone-app notification. They were recorded as events only.
- `c6status` counts companion faults across restarts: the number of outages, the number of restarts
  of the device made to recover the companion, and the time of the last one. A fault that happens
  while the clock is not set is counted and shown as "time not recorded" (`null` in json).
  `c6status json` carries them as `recovery.lifetime_outages`, `recovery.lifetime_reboots` and
  `recovery.last_fault_epoch_ms`, with this boot's `recovery.outages`. The counts begin at the
  update and are zeroed by a factory reset. Host-tested; not yet run on hardware.
- The G2 glasses' own stock widget can show system metrics instead of share prices (stock glasses
  firmware 2.3.2.14). Each metric is one stock: label as the ticker, long name as the company, value
  as the price, change over the last refresh interval with its arrow, the last hour as the chart.
  New commands `g2 stats status`, `g2 stats preview`, and (admin) `g2 stats send`,
  `g2 stats feed [on|off]`, `g2 stats metrics <labels|default>`, `g2 stats interval <seconds>`;
  settings `g2StockFeed` (off by default in every build), `g2StockMetrics` (default
  `CPU,HEAP,PSRM,SD,LFS,CLK,LINK,MESH,RING`) and `g2StockIntervalSec` (default 60, 30-3600). The
  feed writes the right temple only: a full set after every connect, then on change at most once
  per interval, every 10 s while the glasses report the expanded stock page open (until they report
  it closed or 90 s pass without a page update), paused during voice sessions and QuickNote, each
  stock acked by its magic before the next, one retry; feed off clears the widget. Encoder byte-exact against the Even app's messages (test fixtures); host-tested, not
  yet run on the glasses.
- A CPU clock metric, `CLK` (MHz, read from the clock registers each sample; chart 0 to the chip's
  top clock: 400 on the P4, 240 on the ESP32/S3, 160 on the C6), shows a power-mode change on the
  glasses' stock widget. It takes `TEMP`'s place in the stock widget's default list; `TEMP` can
  still be chosen with `g2 stats metrics`. A saved list equal to the earlier default reads as the new
  default (choosing that list again keeps it); any other saved list is kept. Host-tested; not yet
  run on the glasses.
- A "Wear Detection: On/Off" row in the G2 glasses' own QuickList (glasses firmware 2.3.2.14, both
  temples): tick it and leave the list, and HardwareOne switches wear detection, reads it back and
  replaces the row with the new state (at most one switch every 5 s). New commands
  `g2 list status` and (admin) `g2 list preview`, `g2 list push`, `g2 list feed [on|off]`; setting
  `g2QuickListFeed` (off by default); build switch `ENABLE_G2_QUICKLIST` (on in builds with the
  glasses). HardwareOne sends nothing on `g2 list feed off`, so the last list stays on the
  glasses. Host-tested; protocol captured on 2.3.2.14.
- A second QuickList row, "Silent Mode: On/Off" (same feed and `g2 list push`): read from the same
  fresh settings read (2.3.2.14 reports silent mode as BASIC f14), switched by a tick, and updated
  when silent mode changes on the glasses or in the Even app. `g2glasses silent on|off` is now
  allowed on the 2.3.2.14 pair and confirmed by that read-back; `g2glasses` shows silent on/off
  there. New `g2glasses help` lists each setting; `y`/`x` give the captured ranges (height 0-12,
  distance 0-2). Host-tested; the silent row (list index 1) is not yet checked on the lens.
- A third QuickList row, "Auto Brightness: On/Off" (list index 2, same feed, read and tick handling;
  read back as BASIC f18). `g2glasses autobright on|off` is now allowed on the 2.3.2.14 pair and
  confirmed by that read-back. Host-tested; the row and
  the "off" read-back (f18 left out of a full reply) are not yet checked on the glasses.
- Two more QuickList rows (same feed, `g2 list push` and tick handling; glasses firmware 2.3.2.14).
  "Head-Up Display: On/Off" (list index 3, uid 0x48310004) switches the head-up display with the
  captured write `f3{f4{f1}}` (its ACK keeps an explicit zero) and reads it back as BASIC f7.
  "Brightness: Auto", "Brightness: 25%" ... "100%" or the level the glasses hold, e.g. "60%"
  (list index 4, uid 0x48310005): a tick with auto brightness on turns it off, waits for the ACK
  and writes level 25 in the same job (no level write when that ACK does not come; the read-back then still checks auto brightness); with it off it
  writes the next of 25, 50, 75, 100 (100 goes back to 25). The read-back confirms the level (BASIC
  f2; the glasses keep only even levels, so 25 reads back 24 and 75 reads back 74, which counts as
  confirmed, shows as "25%"/"75%" and steps on to 50/100) and, when it was turned off, auto brightness, and both brightness rows are re-sent with the
  read values; an Auto Brightness tick now refreshes the Brightness row too (off shows the level
  auto brightness last chose). HardwareOne writes only the levels 25, 50, 75 and 100 from the
  QuickList. `g2glasses headup on|off` and `g2glasses brightness <2-100>` are now allowed on the
  2.3.2.14 pair and confirmed by the read-back (an odd level read back one lower reports "stored as
  <level-1> (the glasses keep even levels)"; the head-up angle stays refused there). A full
  settings read on 2.3.2.14 that leaves f7 out now reads as head-up off, as for f18 (to confirm on
  the glasses). The QuickList job backstop is 30 s (was 25 s) for the two-write Brightness job,
  and `g2 list status` (now up to about 2.5 KB) has a 4 KB reply buffer in PSRAM. Host-tested; the
  two rows are not yet checked on the lens.
- QuickList settings reads wait up to 1 s for the glasses' reply and resend the same captured read
  up to twice, so one slow reply no longer turns the rows into "?" (a write still sends nothing when
  its first read gets no answer). Rows left at "?" are read again after 2 s, 5 s, 15 s, 30 s, then
  every 60 s while the feed is on (or after `g2 list push`) and no voice or QuickNote session runs;
  a re-read that fails changes nothing on the lens, one that succeeds re-sends only the rows whose
  state changed, and it does not count toward the 5 s switch limit. `g2 list status` shows the settings reads (unanswered, answered only after a resend, the last
  one's attempts, reply time and other settings frames during its wait) and the next re-read. Bare
  `g2glasses` and `g2glasses refresh` use the same read; the `g2glasses` writes wait 1 s for their
  reads without resending. A QuickList switch now reads its setting back 0.5 s after the write and,
  only if that still shows the old state, once more 1.5 s later (`g2 list status`: "readback on after
  recheck"); the glasses answered a read-back 0.14 s after a silent write with the old state.
  Host-tested; not yet run on the glasses.
- QuickList rows keep a fixed order on the lens, top to bottom: Wear Detection, Silent Mode, Auto
  Brightness, Head-Up Display, Brightness. The 2.3.2.14 lens moved a row whose text changed to the
  top when it was sent on its own, so every update now sends the whole list in one message (the Even
  app's own list update, cmd 2 FULL_UPDATE): all five rows with their current text, in that order.
  It replaces the glasses' list as a whole, so items added in the Even app are removed from the lens.
  The glasses acknowledge the list once; ticks keep working on it (both checked on a G2 pair
  with the same bytes). A failed send or an acknowledgement missing for 1 s (counted from
  when the send went out) sends the list again after 1 s, unless the late acknowledgement still
  comes first; after three failures in a row the settings are read again after 2 s, 5 s, 15 s,
  30 s, then every minute (same holds as the "?" re-reads), and each answered read sends the list
  again until one is acknowledged. A re-read that changes nothing otherwise still sends nothing.
  `g2 list status` shows the list updates (sent, acknowledged, retries, given up; the last one's
  reason, size and acknowledgement time, and "the lens may be stale" while a resend waits), and
  `g2 list preview` shows the next update's bytes. Sending stops when the glasses reject a switch
  write as another firmware. Host-tested; this firmware's own sends not yet run on the glasses.
- Mesh workers follow their master's radio channel. Every heartbeat now states its sender's channel
  (byte 3, which older firmware sends as 0 and ignores). A worker on `espnowchannel auto` uses the
  channel its master last announced, remembered across reboots (setting `masterChannel`, read-only).
  A worker not joined to Wi-Fi that hears nothing from its master for 30 s hunts for it: the saved
  channel first, then 1-11, one probe per channel, locking on the master's answer; failed hunts
  repeat after 30 s, 60 s, 120 s, then every 5 minutes. No hunt while joined to Wi-Fi (or associated
  and waiting for an address), while a file transfer, handshake or pairing runs (at most 60 s), on a
  pinned channel or on a master. Host-tested; not yet run on hardware.
- File catch-up over ESP-NOW (back-capture packages 4 and 5; docs/BACKCAPTURE_FILES.md). A device
  built with `ENABLE_ESPNOW_SEND` (on in `configurations/p4-portable.json`) offers its logs to the
  masters named on it, by key: sensor captures, `events.log`, `battery.csv`, health files sealed at
  rest, `errors.log`, `crash-history.log`, the system log and saved transcripts (at most 32 files).
  The system log, transcripts, `events.log` and any sensor capture that is not a plain sensor CSV
  are sealed on send with the capture key; unsealed health is withheld; login logs, the command
  audit, QuickNotes and keys are never offered. A file keeps its id across rotation, trims and a
  card taken out (`/system/catchup/ledger.json`). A hub built with `ENABLE_ESPNOW_COLLECT` (on in
  `configurations/p4-home-node.json`) pulls them onto its card under `/sd/collect/<mac12>/files/`
  (index.json in UTC, segments named from ids) when the device's session comes back, every 15
  minutes and on `collectnow`, only with a writable card and a set clock; a backup master pulls as
  the master does, and a byte counts as delivered once one named master stored it (the other skips
  it and shows it as at the other master). New commands: `espnowcatchup`, `espnowcatchupserve`
  (device); `collectstatus`, `collectnow`, `collect`, `collectrate`, `collectquota` (hub); all
  admin. New ESP-NOW frames CATCHUP_LIST_REQ/RESP and CATCHUP_READ_REQ/RESP (opcodes 82-85,
  docs/COMPATIBILITY.md); a SEND build sets the session capability `files_serve`, a COLLECT build
  `collect`. Host-tested; not yet run on hardware.
- ESP-NOW session capabilities (1.0 wire format): each side of a session handshake states what its
  firmware build can do in a 32-bit word inside the signed SESSION_OPEN and SESSION_CONFIRM, which grow
  to 130 and 146 bytes: bond mode, remote file access, file receive, sensor sending, collector,
  relay forwarding, time master, SESSION_UNKNOWN; bits 8-31 are reserved (sent 0, shown as `+0x...`).
  The word describes the build only, never a setting, so it is fixed for the boot and a rekey keeps it.
  `espnowsessions` shows each peer's word (`caps=bond,remote_fs,...`) and this device's on its first
  line; `espnowsessions json` adds `caps`, `capsWord` per session and `selfCaps`. The text column
  `meshId=` is now `meshSlot=` (it always was the mesh slot index, not the mesh id in the frame header).
  Builds before this change cannot open sessions with builds after it (the handshake frames are taken
  only at their exact length), so the fleet is reflashed together, as the 1.0 full erase requires.
  Host-tested; not yet run on hardware.
- `espnowstats` shows `RX Must-Understand Drops` (JSON `rxMustUnderstandDrops`): frames dropped because
  their header carries a must-understand flag this firmware does not know, with one warning a minute
  naming the sender.
- `espnowhistorykb [<0..32>]` (admin, settings group "mesh"): the ESP-NOW message history per peer and per
  direction, in KB. 0 (the default) means 16 KB on boards with PSRAM and 2 KB without; the board maximum is
  32 KB (4 KB without PSRAM), and a cap over all peer slots (1 MB and at most a quarter of the PSRAM found;
  64 KB without PSRAM) can lower it. The size is set when ESP-NOW starts, so a change applies after a
  restart; with no argument the command shows the saved and the active value.
- A bond master can forward its bond partner's readings, battery state, events and sensor list to the mesh
  master named on it. A bonded pair is one device that shows as two on the mesh master, for logging.
  `bondforward on` (off by default; settings group "bond", so the partner cannot change it; the one
  deliberate switch) makes the bond master announce to the master named on it, in a new 96-byte session
  frame FORWARD_LINK (opcode 155, also through a relay), that it forwards for its partner, and forward
  once that master accepted: readings to the primary master, battery state and events to the primary and
  the backup master. Only a master paired in the bond master's primary mesh (the default mesh of
  `espnowmeshes`) gets anything: a bond master in several meshes never sends its partner's data to the
  others, and `bondforward` says so. `bondforward sensors <all|default|name,...>` (or
  `bondforwardsensors <mask>`) picks the sensors; input is left out by default. The mesh master accepts
  the link from any paired device that names it as master, by the same rule as that device's own
  readings (no list, no setting; a refused announcement is said once a minute at most). There the
  partner is its own sender "porch via glasses", with its own counters (the partner's numbers end to end,
  so a frame lost on either hop counts as lost), kept apart from the partner's own record and from the
  bond master's, and never merged with a direct record; `espnowforwardlinks [json] [from <n>]` lists the
  links; `espnowsensorstatus json <name_or_mac> [via <name_or_mac>]` shows one forwarded sender. The bond
  worker sends its sensor list to its bond master only (new bond opcode 185 BOND_SENSOR_STATUS, the
  151 payload, once per bond session and on every change), and the bond master forwards it in a 151
  frame with a reserved byte as link byte, so the mesh master lists the partner's sensors before its
  first reading. The mesh master can ask for the partner's readings as from any sender:
  `espnowsensorreq <partner> via <bond master> <sensors> <mode> <intervalMs> <leaseMs>` (or the
  partner's name alone when it is not paired there) sends SENSOR_REQ (subscribe with a lease, one-shot,
  unsubscribe) to the bond master with its link number in a reserved byte; the bond master, with
  forwarding on and the link up, switches the partner's sensors over the bond link (the stream control
  `bondstream` uses), ends them with the lease, and the readings come back forwarded. Only the master it
  forwards readings to may ask, and only for the sensors it forwards and the partner's own sensor list
  names (present and running there): a sensor the partner lacks is never leased (refused
  `partner_lacks_sensor`, or left out of a request for several, said once a minute); before the partner
  sent its list the request is refused `partner_status_unknown` (the list comes within seconds of the
  bond session; ask again). The partner still never takes a sensor request from a mesh master. A lease also ends when its sensor is no longer forwarded or its
  master leaves the primary mesh; an "off" that could not be sent (the partner out of range) is sent
  again until it goes out. A stream the bond master's user started at the partner (`bondstream`, by hand
  or saved) is never started or stopped by a lease; the bond master's own streams are not taken for the
  partner's. Every JSON row of `espnowsensorstatus json`, `espnowbattery json`,
  `espnowevents json` and `GET /api/sensors/remote` has `link` (`mesh`, `bond`, `forwarded`) and `via`;
  `GET /api/sensors/remote` takes `&via=<MAC>`; `bondstatus`, `bondstatus json` and `GET
  /api/bond/status` say whether and where the partner's data goes and why not, and what the mesh
  master's sensor requests did: counts per refusal reason (`refusedBy`), the sensors asked for that the
  partner lacks (`partnerLacks`), and the sensors leased now (`bondstatus` in up to five console lines,
  each one whole message; `bondforward` without an argument shows the same request lines). A
  rekey keeps forwarding; a new session, a partner change, a decline, a restart or a new named master
  are handled by the bond master's tick; a frame of an old partner still on its way is refused by its
  link number. No frame grew. Forwarded MQTT state is not published (MQTT is parked). Host-tested
  (rules, both sides as production code, the receive gates, the reading and battery/event stores);
  not built or run on hardware.
- `bondrole master|worker` is now a choice that `bondconnect` keeps; before, `bondconnect` set the role
  from the two addresses and silently overrode it. The choice travels in a flag bit of the bond request
  (183) and of the bond notice (184, a byte that was reserved): a device whose role was not chosen takes
  the other role than a partner whose user chose one, at `bondconnect` (from the partner's earlier
  request) or as soon as the partner's request or answer says so. When neither chose, the higher address
  is master, as before; when both chose the same role, the role conflict is reported, as before.
  `bondrole auto` gives the choice up (the role stays until the partner chooses or the next
  `bondconnect`). `bondrole`, `bondconnect` and `bondstatus` say whether the role was chosen or how it
  was decided; `bondstatus json` has `roleChosen` and `roleSource` (`chosen`, `partner`, `address`,
  `kept`). Every bond request also says that its sender yields (a third flag bit): only such a partner
  is expected to take the other role, so a partner on older firmware with the same role is reported as
  a role conflict at once, as before.
- A bond worker applies every sensor stream switch its bond master sends; before, several switches that
  arrived within one loop (a bond master switching two sensors back to back) left only the last one
  applied.
- ESP-NOW mesh time works. The mesh master sends its clock (UTC) to each paired device over that
  device's encrypted session: when the session has come up, every 10 minutes, when the master's own
  clock was set, and on `espnowtimesync`. A device that names that master and whose clock has no
  better source of its own (the RTC chip, NTP, `timeset`, the CM5) sets its clock from it, and
  `time`, `status` and `espnowtimestatus` then show the source `mesh`; a device that has a better source ignores it. The
  master sends only when its own clock comes from one of those four sources, so a clock taken from
  the mesh or the ring is never passed on. A time more than an hour away from a clock that is
  already set is held and applied when the same sender says it again 10 s or more later (the master
  repeats a changed clock after 15 s by itself). Mesh time is taken only from the master named on
  the device: the one named with `espnowmasterfingerprint`, or the backup master named with
  `espnowbackupfingerprint` while it acts as master. A device that names no master takes no mesh
  time at all, and `espnowtimestatus` says so and names `espnowmasterfingerprint` (the json form has
  `masterNamed`, and a frame it did not use has the result `ignored_no_master`). When either
  fingerprint is set, changed or cleared (console, web page or settings file), the device stops
  following the master it followed and drops a time change it held back, so a newly named master's
  next frame is taken at once instead of after up to 25 minutes. A device with mesh
  mode off takes no mesh time. Mesh time is not written into the RTC chip, also not later by the RTC task
  from a clock carried over a restart. New setting `espnowmeshtime <on|off>` (default on), and
  `espnowtimestatus [json]` says where this device's clock comes from, when it was last set, and
  what was sent or what happened to the last time frame. Before, `espnowtimesync` sent a frame the
  receiver stored and never used, no clock was set, and `espnowtimestatus` said "Synced: Yes". The
  clock is good to a few seconds; a device that is in the mesh but not paired with the master gets
  no time. Host-tested (rules, the device side against a settable clock, the receive gates and a
  relay hop); builds for the XIAO S3 and the P4; not yet run on hardware.
- ESP-NOW sensor readings of up to 536 bytes arrive, and the receiver counts what was lost. A
  reading over 200 bytes was refused in the sender with a debug line, so ToF and FM radio readings
  never arrived. A reading now travels in 1 to 4 frames (also through a relay) and is put together
  by the receiver; one over 536 bytes is not sent. Each reading carries the sender's count for that
  sensor, so the receiver counts lost, late and repeated readings and notices a restarted sender.
  The receiver stamps each reading with its own clock at arrival (UTC, in milliseconds; absent
  while its clock is not set) and its uptime; a time carried by the sender is not trusted. An older
  reading never replaces a newer one, also when it arrives late through a relay.
  `GET /api/sensors/remote?device=<MAC>&sensor=<type>` gains `arrivalEpochMs`, `arrivalUptimeMs`,
  `agoMs`, `clock`, `bootTag`, `counter`, `received`, `lost`, `late`, `repeated`, `restarts`,
  `resumes` and `incomplete`. A reading that is not sent is counted with its reason and said on the console once
  a minute per sensor (too long, no receiver, no session yet, send queue full, bond partner not
  connected, sending switched off, mesh off, this device is the master, sensor not in this
  firmware); `espnowsensorstatus` shows the counts, and lists all eleven sensor types.
  `espnowsensorstream <sensor> on` refuses a sensor this firmware cannot read. Host-tested (rules,
  the production sender and receiver end to end, the receive gates and a relay hop); builds for
  the XIAO S3 and the P4; not yet run on hardware.
- The mesh master sees the battery of the other devices. A device with a battery monitor that is
  not the mesh master sends its battery state to the master named on it
  (`espnowmasterfingerprint`, and to the backup master named with `espnowbackupfingerprint`) over
  the encrypted session: every 60 s, and at once when the status, charging, USB power or battery
  presence changes (never more often than every 5 s). `espnowpowerinterval <0|10..3600>` sets the
  seconds, 0 switches it off. Nothing is sent while no master is named: naming the master is the
  consent. The master and the backup master keep the latest state of up to sixteen paired devices
  with their own clock at arrival (UTC) and count lost frames; `espnowbattery [json] [<device>]`
  shows them, and what the sending device did not know is `null` in the json form. It needs no
  bond and works through a relay. The frame asks for an acknowledgement: after two that nobody
  acknowledged the device starts a new session, which is what brings a device back whose master
  restarted out of direct radio reach. A device that is sent battery state without being a master
  or backup master refuses it, counts it and says so once a minute. Host-tested (rules, the
  production sender and receiver, the receive gates and a relay hop); not yet run on hardware.
- The mesh master sees the system events of the other devices. A device that is not the mesh
  master sends its own events (the ones `events` shows) to the masters named on it:
  `espnoweventpush <off|alert|standard|verbose>` chooses which, default `alert` (security, safety
  and faults: failed logins, lockouts, a crash, a factory reset, critical battery and the like);
  the events below that level do not hold an alert back. At most eight at once and then one every 2 s; what is left out is counted and the count travels
  with the next event. One event is one encrypted frame, also through a relay, with the kind as
  its name and subject, detail and user cut to 32, 32 and 12 bytes (the full text stays in the
  sending device's `events.log`, and the frame carries that event's number). The master and the
  backup master keep the newest 24 events per mesh with their own clock at arrival, limit each
  sending device to sixteen at once and one a second, and never let one busy device push out
  another's events; a received event is not put into the master's own event list and triggers no
  automation there. `espnowevents [json] [since <rx>]` (admin only) shows them; the json form says
  how many older ones are no longer held and pages with `more`. `espnowbattery` is open to every
  user; the local `events` command is unchanged. Nothing in a received frame is trusted to
  be text. Host-tested (rules, the production sender and receiver with frames of arbitrary bytes,
  the receive gates and a relay hop); not yet run on hardware.
- `espnowsensorstatus` shows the whole picture on one page: the role, the masters this device
  sends to and whether their session is up, per sensor what was sent and why not, whether battery
  state and events are sent, and on a master one line per sending device with its sensors, counts,
  battery and events. `espnowsensorstatus json <name_or_mac>` gives everything kept of one device.
  The event counts of the sending devices are shown to an admin only, as `espnowevents` is: anyone
  else gets the lines without them and one line "Event counts: admin only." (the json form for one
  device leaves out `events` and has `"eventCounts":"admin only"`). The master lists a device's sensors (present, streaming or not) from the device's sensor status
  frame, before any reading arrives (a sensor that streams but has sent no reading yet shows
  "streaming, no reading yet"); a status frame never makes a reading fresh or counts one, and
  a seventeenth sending device is refused, counted and said as for a reading.
- `factoryreset all` prepares a device for a new owner. On the serial console, as a super admin, it
  does the ordinary factory reset and then, at the next start and before anything is mounted, erases
  the whole internal filesystem and NVS: saved WiFi networks, MQTT and LLM credentials, ESP-NOW
  identity and keys, Bluetooth bonds, the `otapin` recovery credential, logs and every other stored
  file. First-time setup runs afterwards. The erase takes up to a few minutes, resumes after a power
  loss and gives up after three failed attempts with a SETUP event. Kept: firmware, the speech
  model, the SD card apart from `/sd/stt/u*`, and on boards with a radio companion chip (P4) the
  WiFi network that chip last joined. Refused over the web, Bluetooth and MQTT and while a new
  firmware is in OTA health probation. Plain `factoryreset` is unchanged. Host-tested and compiled
  for every board; not yet run on hardware (readiness G-80).
- Bond mode: the two devices now tell each other how the bond stands. A bond is a setting on each
  device, and nothing said so to the other one: a device bonded to a peer that was not bonded back
  opened the session, showed the partner online, asked for its capabilities, timed out after 15 s,
  cleared the session and started over about every 20 s, and when one side ran `bonddisconnect` or
  unpaired the other, the other only saw silence. Two new session-encrypted messages fix that
  (ESP-NOW types 183 `BOND_REQUEST` and 184 `BOND_NOTICE`). A bonded device asks its partner to
  confirm: when the bond is set up, when their session comes up, once a minute while the partner has
  not agreed, and when `bondconnect` is run again for the partner already set (at most every 5 s).
  The partner answers that it is bonded too, that bond mode is off there, that it is bonded to
  another device (it does not say which), or that both have the same role. A device that ends or
  moves its bond (`bonddisconnect`, `bondconnect` to another device, bond mode off, `espnowunpair`)
  tells the partner it drops that the bond ended. That message names the last request the device
  made, so a request still on its way when the bond was ended is not taken for a new one. A peer
  whose bond messages are being ignored is told why at most once a minute. A peer that is not the
  partner is answered at most once every 5 s however often it asks, and learns nothing about this
  device's role. No received message creates, changes or ends a bond: that still takes the command
  on each device. A device whose partner declined keeps its own setting, shows the partner as not
  bonded instead of cycling online/offline, stops the heartbeat and the capability requests and
  leaves the session alone; it asks again once a minute, so the bond comes back by itself when
  `bondconnect` is run on the other device. This also holds when the partner's answer arrives while
  the session is still coming up. A session with such a partner still gets its `Bond session active`
  record in the auth log, marked `partner says it is not bonded`. Each change prints one line:
  `[EVENT][BOND] <name> wants to bond with this device; run 'bondconnect <name>' here to accept`,
  `<name> accepted the bond`, `<name> has bond mode off`, `<name> is bonded to another device`,
  `<name> ended the bond`, `<name> and this device are both bond master`. `bondstatus` has an
  `Agreement:` line and no longer prints `Last heartbeat: 0s ago` when there was none. `bondconnect`
  for the partner already set says, while that partner has not agreed, what the partner answered and
  that it is asked again; once it has agreed, the reply is the command replies' Error for a bond
  that already runs (or, with no session, that the handshake started). `bondstatus json` and
  `/api/bond/status` carry `agreement` (`unknown`, `agreed` or `declined`) and `agreementReason`
  (`not_bonded`, `bonded_elsewhere`, `ended`, `role_conflict` or empty); `bondstatus json` also has
  `heartbeatSeen`, and the system status has the same `agreement` text under `connectivity.bond`.
  The web Remote page and the OLED bond screen say when the partner has no bond with this device. A
  partner running firmware from before this ignores the new messages, and the bond with it behaves
  as it did (its bond heartbeat counts as its agreement). Host-tested; not yet run on hardware.
- `esplog` (admin): ESP-IDF log levels by tag, saved across reboots (`loglevel` covers only HardwareOne's own
  log and the Wi-Fi/PHY tags). `esplog` lists the saved levels; `esplog <tag> <none|error|warn|info|debug|verbose>`
  sets and saves one (for example `esplog BT_BTM error`); `esplog <tag> default` removes it (the firmware's
  level returns at the next reboot; a radio stack tag, or the radio stack tags after removing `*`, follows its
  debug flag again at once); `esplog * <level>` sets every tag, the firmware's quieted ones too, with
  the saved tag levels on top; `esplog clear` removes all. Up to 16 tags in one debug setting `espLogLevels`
  (`tag:L,tag:L`, at most 240 characters; the web Debug settings show it as a text field). The boot applies
  them after the firmware's own levels and before the radios; `loglevel` and `debughttps` keep them on
  top. `HTTP_CLIENT` stays at warn or below, as its debug lines print request headers. Debug and verbose
  lines exist only in builds that compile them (the shipped configurations stop at info). Host-tested; not
  yet run on hardware.
- `c6console on|off` is saved (companion setting `c6ConsoleMirror`). Since 2026-11-20 the mirror is off by
  default and starts only after a companion fault or with `c6console on` (see Changed). Host-tested; not yet
  run on hardware.

### Fixed

- A command whose JSON reply states a failure now counts as failed everywhere the executor's verdict
  is used (the web CLI answers 400, the UART link `err`, automations, remote and MQTT command
  replies): a top-level `"success":false` or `"ok":false`, or an error object such as
  `{"error":"oom"}`. An `"error"` field later in a status object (a service's last error) and
  nested or quoted values do not count. Host-tested.
- 17 usage lines and hints named commands that do not exist (`espnow pair`, `user delete`,
  `use 'changepassword'`, the OLED gamepad screen's `opengamepad`, ...); they name the real commands
  (`espnowpair`, `userdelete`, `userchangepassword`, `openinput`). The unregistered `fmradio`
  dispatcher, which nothing called, is removed. `tools/command_registry.py audit` (and the
  `command_registry_gate` host test) now fails on a usage line or `run/use/type '<command>'` hint that
  names no registered command.
- `i2cscan` labels an address by its bus too: 0x36 is "MAX17048 (LiPo Fuel Gauge)" only on the bus
  the fuel gauge is wired to; on another bus it lists every device that uses the address ("MAX17048
  (LiPo Fuel Gauge) or Encoder (Adafruit 4991 Rotary Encoder, 1 RGB pixel)"), and the discovered-
  device registry calls such a device unknown instead of the fuel gauge. A device's own address
  wins over another device's alternate on the same bus, so the ToF at 0x29 is still "VL53L4CX", not
  the IMU (BNO055, alternate 0x29). Host-tested; not run on a board.
- `openencoder 2` (boards 2-4) points to the LED target, `ledcolor encoder2 <colour>`, like board 1
  does. The bare `sensorautostart` listing also shows encoder boards 2-4 that have an address
  (`encoder2` rows) and its usage line shows the board number (`sensorautostart <sensor> [n]
  <on|off>`).
- `sensorautostart` (no arguments) marks a sensor that is not in the build as `not built` instead of
  on/off, and its "Enabled total" counts only sensors that can start at boot (built rows that are on,
  plus encoder boards 2-4 that are on and have an address). A start-at-boot flag left on by another
  build had been listed as on and counted in the total.
- A sensor whose start at boot could not be queued is now reported like one that was not found (one
  log line, a start-failed event, and it is not recorded as switched off by a `ramflush`); before, it
  was counted as queued and nothing said why it did not start. The boot auto-start flags line in the
  I2C debug output now includes the encoder. (Groundwork for several boards of one I2C device type:
  every lifecycle request, stop, start mark and automatic-restart ladder is now kept per instance,
  with instance 1 unchanged; no type has a second instance yet.)
- `srtuninggain`, `srtuningagc`, `srtuningvad` and `g2streamres` are saved: their values were back at
  the defaults after every reboot. New settings keys `apps.espsr.srAfeGain`, `srAgcMode`, `srVadMode`
  and `network.bluetooth.g2.streamWidth`, `streamHeight`; defaults unchanged (1.0, 2, 3, 96x96).
- ESP-SR auto-tune no longer leaves its last trial gain in effect: when it completes or is stopped,
  the AFE gain is the saved `srtuninggain` value again.
- `memreport` and the OLED Memory page no longer divide by a memory total that reads 0.
- A streaming ESP-NOW file receive whose staging file could not be opened or written left the command
  task in an endless loop.
- A system log kept on the SD card (`log start` with an `/sd` path) kept its file handle across
  `sdunmount`, `sdmount` and `sdformat`.
- Photos never overwrite each other: a taken name gets `_1` .. `_99`, the saved-photo event carries
  the final name, and the no-clock counter continues past the highest `img_NNNNNN` in the folder.
- Web uploads no longer hold the filesystem lock for the whole transfer: only around the staged
  open, each write and the commit or discard. Each staged write owns its temporary name, and an SD
  upload marks the card in use, so `sdunmount`, a remount or a format refuses until it ends.
- Transcript phrases after the first, and QuickNote saves on internal flash, check free space
  against the cached LittleFS figure instead of a full volume walk (about 1.3 s on the P4X-EYE).
- The web CLI no longer keeps typed secrets (login, useradd, wifiadd, passphrases, tokens) in the
  browser: the device returns a redacted command line and the page stores only that. The sign-in
  page clears the CLI history, and the CLI page drops a history saved by older firmware once.
- Web: camera and microphone recording lists show names only as text, encode file URLs, and send
  the exact name on Delete (a name with a quote is refused on the page) (WEB-4).
- Web: the bond page escapes the bonded peer's name, remote-sensor rows escape nested keys, and
  load errors on the Automations and Settings pages are escaped (D-29).
- Web: `hw.fetchJSON`/`hw.fetchText` show the device's reason instead of "HTTP 400";
  `/api/bond/cli/batch` returns `failed[]` (WEB-1, CMD-1).
- WiFi: a failed boot connect (and the radio companion's restore, and `radiopower on`) is retried
  with `wifiautoreconnect` on: first hunt 60 s later, then 60 s, 120 s and every 300 s.
- WiFi: a join after boot starts NTP when it is not running, and the web server when `httpenabled`
  and `httpautostart` are on; `closehttp` keeps it off across later joins until `openhttp`.
- WiFi: during a console-owned connect, arrow and function keys no longer cancel; a lone Esc or
  Ctrl-C still does.
- Boot no longer waits for Bluetooth peers (about 13 s before): the boot reconnect only arms the
  saved phone, ring and glasses, and the reconnect loop opens them 2 s after the stack, 2 s apart.
- Quoted command values read `\\` as one backslash as well as `\"` as a quote, and the
  automation page escapes backslashes, so a backslash typed there is no longer stored doubled.
- Host test: the phone-link handshake disconnect vector sends the phone's address again, so the
  X2 negative fixture matches production (`phone_secure_channel` passes).
- Local speech (Citrinet): transcription stopped working after one or two sessions with "No contiguous PSRAM
  block for speech model". The in-place trim of the 22.7 MB model image left a ~1.3 MB hole that other
  allocations filled, so a freed model left a block too small to reload. The model block is now reserved once
  at boot (before PSRAM fragments) and lent to each session, never freed; the card is read and verified once
  per boot; memory pressure sheds the LM, speaker model and feature pool, never the weights; calls over 10 s
  are split at quiet points for the resident model. Host-tested; not yet run on hardware.
- `transcription start` from a connection that cannot hold a session (serial, MQTT, ESP-NOW, UART) says it runs
  from the glasses, the device screen or the web page instead of "Transcription is busy"; `transcription status`
  there reports `"consumer":"unsupported"` with service-wide fields only.
- `openwifi` and the boot Wi-Fi connect cancel only on Ctrl-C or Esc; other keys typed meanwhile reach the
  console afterwards instead of cancelling, and a cancel says so instead of "Check signal and password".
- Phone link survives being out and about (field log 2026-11-19, P4X-EYE portable): `openphone` no
  longer cancels a connect in progress (it brings the next try forward; "connect pending (busy, the
  scheduler retries)" and the "phone intent changed" end it caused are gone), and nothing that asks for
  the phone while it is connected drops the link. Reconnects retry at 2/4/8/16/30 s, 30 s up to about
  10 min of outage, then every 60 s, timed from the end of each attempt and reset on success; every
  failed attempt (not found, no link capacity, a setup turn that ended unused) schedules the next one.
  When the phone's advertisement is heard in the ring's or glasses' scan, the next try comes at once
  (at most every 5 s, and not while the phone was already heard but its link kept failing). A manual
  `openphone` keeps trying for 60 s and a radio restore (recycle, role switch) for 120 s, also with
  auto-reconnect off. A missed MTU answer is asked once more instead of failing the attempt; a silent
  HELLO no longer counts toward the old-app hold, and a hold is re-checked every 10 min; a host
  recovery holds the phone's setup at most 30 s; the phone's setup turn now comes before the ring's.
- LLM HTTP source (OpenClaw over the phone relay): selectable while the phone is down, and ready while
  the link is reconnecting; autostart retries every 5-60 s and at once when a path comes back, instead
  of one try per boot; a chat waits up to 30 s for the phone link and retries the phone once when
  nothing was sent; a closed link, no paired phone or the app's relay off fail at once with that
  reason. A failed request no longer marks the source ERROR (it shows as "last request: ..." while
  READY).
- Phone link: `phone pair new`, `phone pair`, `phone forget`, `phone stats`, `relay status` and
  `phone scan` no longer fail with "phone pipe busy" on a boot where the phone link never opened (a
  P4X-EYE, v0.99.99.1, never paired: `phone pair new` was refused every time). The phone pipe's owner
  lock was only made by the first link open; the first phone command makes it now. Busy replies say what
  the pipe is busy with (another phone task, a phone connected, a pairing window or attempt, a connect, a
  forget, a closing link, a failed cleanup) and are short enough for the screen's error toast. `phone
  pair` with a phone connected says so again. With no phone secret, `openphone`, `phone status` and
  `closephone` point to `phone pair new` (serial) or "New code and pair" (screen); setting a secret
  clears that status, and a stored secret whose key derivation fails is retried instead of reported as
  missing.
- `espnowchannel` printed "Expected right now: 0 (following the joined AP)" and "Checker: MISMATCH"
  whenever ESP-NOW was stopped, even with the radio on the joined AP's channel (bench 2026-11-18, P4
  joined on channel 11). The expected channel is now the AP's channel while joined (else the setting,
  else the last-known channel, else 1) whether or not ESP-NOW runs; offline with ESP-NOW stopped the
  checker says "not checked" (nothing pins the radio then) instead of MISMATCH. Host-tested
  (`espnow_channel_core_tests`).
- `espnowmeshes add fjqo` gave the mesh id 0 (CRC16 of "fjqo"), which every receiver took as "no mesh"; a
  mesh id now comes from the mesh key and is never 0.
- A device name of 20-31 bytes, or one with characters outside the old rule, could be set through the
  setup wizard (it copied the free-text label unchecked) and was cut to 19 bytes on the air.
- G2 glasses: a `g2micwav` capture (the glasses microphone decoded to a WAV) cut by a power loss or
  reset was lost: nothing was synced and the WAV header kept its zero sizes until `g2micwav stop`. The
  writer now checkpoints every 64000 bytes of audio (2 s): it syncs the audio, then on the SD card
  sets the header's RIFF and data sizes to what is on disk and syncs again, so a cut capture plays as
  it is and loses at most its last 2 s. The checkpoint runs where the packet is written, under locks
  already held, so it adds no lock wait to the BLE receive path. The 16 MB cap now closes the file
  there too, instead of after the write released the FS lock, where the close could wait for that
  lock in the BLE host task. On internal flash (a path outside `/sd/`) it only syncs and the header
  is completed at stop, because rewriting it there copies the whole file. Host test
  `g2_mic_wav_checkpoint` cuts captures at random points; not yet run on hardware.
- ESP-NOW: messages sent to a device that has just restarted are no longer sent into the session it no
  longer has. Sessions live in RAM, so a restarted device has none, while its peers kept the old one and
  sealed messages into it; the restarted device could not open them and dropped them without a word
  (bench 2026-11-18: three `espnowsend` to a restarted P4 answered "sent via SESSION_FRAME" and were
  lost; the sender noticed only after two send timeouts, about 10 s, then lost 6 s more to both sides
  opening a session at once). Now:
  - The boot notice a device sends to its paired devices at every start goes out group-signed instead of
    in a session, so it arrives at once. A device that still holds a session with the sender ends it when
    the notice's boot counter is newer than the last one it saw from that device, and says so once:
    "[ESP-NOW] <device> restarted (boot #N): its session ended; the next message to it opens a new one".
    Messages sent after that answer "queued until the session with <device> opens" and go out on the new
    session. A notice with a counter already seen, an older one or none ends nothing, and a copy is not
    filed again, so a notice captured off the air and played again ends no session and adds no "started"
    entry. A device whose count was erased is recognised again once its count is seen in a session (a bond
    partner's heartbeat) or after this device restarts; until then the hint below ends each stale session.
    After `closeespnow`/`openespnow` the sessions are kept, so the notice goes sealed to a device the session
    with which is still open, and ends nothing there. Only the group key of the sender's own mesh counts: a
    member of another mesh this device is in cannot end its sessions this way.
  - Independently of the notice: a device that receives a sealed message for a session it does not have
    answers once with a new group-signed frame SESSION_UNKNOWN (opcode 18) naming that session. The sender
    ends that session if it is its live one and the message one it sealed in it, marks that message failed
    at once, says "[ESP-NOW] <device> no longer had the session with this device (it restarted?): the
    session ended and a new one is opening; messages sent in the old one did not arrive", and opens a new
    session. Older firmware ignores the frame and recovers as before.
  - Both signals are only group-signed, so they are limited: a session is ended this way at most once per
    device every 10 s, a notice ends no session opened in the last 2 s, a hint is answered at most once
    per device a second and only to a paired device, and nothing is accepted or sent on their strength
    (the new session is the normal signed handshake).
  - When both devices open a session at once, the one with the lower address keeps its own and now sends
    it once more, unchanged, when the other's arrives: if the first was sent while the other device could
    not hear it (it was restarting), the other now takes it at once instead of both waiting out the 6 s
    timeout.
- ESP-NOW: messages sent to a device before the encrypted session with it is open are no longer lost.
  The waiting queue kept one message per device, so a second `espnowsend` right after a restart replaced
  the first, which never arrived although both commands had answered "sent" (bench 2026-11-18). Up to 4
  messages per device (16 in all) now wait and go out in the order they were sent when the session opens,
  also when the other device opened it (they go out 1 s later, once that device can read them; before,
  such messages waited until they failed).
  A further message is refused with the reason ("4 messages to <device> already wait for the session to
  open. Retry in a few seconds."), never one already waiting; a message that waits more than 5 s, or is
  dropped by `closeespnow` or an unpair, is shown as failed in the message history at once. Each of these
  is logged once a minute with a count. Replies now say "queued" for a message that has not left yet:
  `espnowsend` ("Encrypted message queued until the session with <device> opens (ID: ...)", json
  `"queued":true`), `espnowremote` ("Queued '<cmd>' until the session with <device> opens. ..."),
  `espnowbrowse`, `espnowfetch`, `espnowrequestmeta`, `espnowsensorreq`, `remote:` on a bonded device,
  room and tag commands (per device), and `bondrequestcap`/`manifest`/`settings`/`schema`/`bondresync`
  (these now wait for the send's result, so a request refused because 4 already wait is reported as an error,
  not as queued).
- ESP-NOW message history: `espnowmessages json` and the web Messages page page through all peers in
  message-number order, so a busy peer no longer hides lower-numbered messages of other peers. A long
  `espnowsend` (or one acknowledged very quickly) that was delivered before its history record was
  written no longer stays "pending" on the OLED. A damaged history is cleared (and said once a minute)
  instead of hiding newer messages. The message number stops at its maximum instead of wrapping (the
  history then refuses new records until a restart, with a line once a minute). On the OLED and glasses
  conversation views, a remote command's chunked result that follows its streamed output (same request
  id) is its own row showing the result; it used to be folded into the first output line's row, and the
  glasses never showed it.
- Bond sync no longer posts a `file_rx` event for its own files. The partner's settings, manifest, schema
  and automation list (`_settings_out.json`, `_manifest_out.json`, `_schema_out.json`, `automations.json`),
  received from the bond partner with bond mode on, raise no `file_rx` / `file_rx_failed` event, no
  message-history line and no OLED toast, only a debug line. Each change of the partner's settings
  makes the bond master fetch them again (by design: one fetch per change, seen at the next 5 s
  heartbeat), and with `espnoweventpush verbose` or `standard` every fetch put two `file_rx` events in
  the mesh master's event list. A file a person sends, also one of these names from any other device,
  still raises its event.
- A bond master sent every settings fetch's SETTINGS_REQ twice ("Requesting SETTINGS" and "Retry
  SETTINGS_REQ (2/3)" in the same millisecond): the request was stamped with a later uptime than the
  sync tick's own, the unsigned difference wrapped, and the retry fired at once. The request now
  carries the tick's time; a retry comes 3 s later as intended.
- Starting or stopping the RTC or the presence sensor now sends this device's sensor status at once, as
  every other remote sensor type does (the I2C start/stop said nothing for them since they became remote
  types). A bond master leases only what its partner's list names, so an RTC or presence sensor started
  after the bond session began was refused `partner_lacks_sensor` until some other change resent the
  list; the mesh master's listing of them was late the same way.
- A bond master keeps its partner's sensor list for forwarding (and for the partner-list check of a
  forwarded sensor request) even when its own reading table refuses the partner's record (full, or out
  of memory); before, such a request was refused `partner_status_unknown` for as long as that lasted.
- ESP-NOW sensor readings: a sensor type outside the known range in a received frame is refused
  and counted (the mesh path used it unchecked); a reading whose text is not one valid JSON object
  is refused, so a sender cannot add keys of its choosing to the receiver's `/api/sensors/remote`
  reply or make it invalid JSON; the pages that list received readings (web, OLED, glasses, MQTT bridge) read copies and no
  longer free table slots, so a radio outage of over a minute is counted as loss instead of being
  forgotten; every sending device has its own place for each of its sensors, so the table is full
  when sixteen paired devices send and not when a few devices have many sensors (64 places for all
  were shared before, and a new sensor silently took the place of an old one): the seventeenth
  device is refused, counted, shown by `espnowsensorstatus` and said on the console once a minute;
  in a build without bonded mode a sensor request from the master was accepted and never applied.
- ESP-NOW: a mesh master with nine or more paired devices that are away no longer starts a
  handshake with one of them every half second, for good: the back-off table now has room for all
  sixteen paired devices (it had eight, and a full table gave up an entry at every try).
- P4 boards: `c6update` now keeps the new radio-chip (C6) firmware. Before, the P4 reset the C6 to
  rebuild the link before the new image was confirmed, so the C6 always rolled back to its old
  image while the P4 still reported "companion updated". The new C6 image confirms itself after
  running four seconds; the P4 waits for that, then checks which slot the C6 runs and reports a
  rollback as a failed update. Wi-Fi and the web server are now powered down before the transfer
  and come back afterwards; before, the device often stayed off the network until a reboot after an
  update or a failed transfer. An image that crashes on its first boot still rolls back; one that
  boots but misbehaves stays (replace it with `c6update` or the programmer). The image being
  installed must carry the self-confirm, so updating from an older C6 image works, but installing
  an older image this way still rolls back. Ran on the P4X-EYE bench four times in both slot
  directions. Bluetooth can stay off after an update until a restart when the
  ring or glasses do not close cleanly; that is unchanged.
- Waveshare ESP32-P4 board: speaker test tones were close to inaudible at ordinary volume values,
  because the volume was applied twice (codec register and sample level). The codec now stays at
  0 dB and the volume scales the samples; volume 0 is silence. The camera module on this board faces
  sideways, so the board states a quarter turn (`CAMERA_MOUNT_ROTATION 90`) and the P4 camera
  backend delivers upright frames with width and height swapped. The ES8311 codec at 0x18 is a
  known I2C device on this board. Tones were heard on the board on 2026-11-02; not re-tested on
  hardware since the merge (`docs/WAVESHARE_P4_SUPPORT.md`).
- Build: `ARDUINO_NETWORK_EVENT_TASK_STACK_SIZE=4096` is now defined before `project()`, next to
  `NETWORK_EVENTS_MUTEX`. Placed after it, the line never reached the vendored Arduino sources; the
  build only behaved because the vendored default is the same 4096 bytes.
- R1 ring: an NTP reply that moves an already set device clock by more than a day is no longer
  passed to the ring, whose stored health days are keyed off that clock. The ring keeps the earlier
  clock until `timeset`, a local time source (RTC, CM5), an NTP reply that agrees with the earlier
  clock, or a restart; a TIME event is logged and `time` shows the hold. The device clock itself
  still follows NTP, and the first sync after a start without a clock is taken as it arrives.
  Host-tested; not yet tested on hardware (readiness G-79).
- Debug logging: a category turned off for good with `debug<x> 0` came back after a reboot when a
  system-log mask was saved (`log start flags=`, the Settings grid), because log autostart applied
  that saved mask as a whole. A persistent `debug<x> 0|1`, and the sub-flag commands, now update the
  saved mask too; `temp` changes stay runtime-only. Host-tested; not yet tested on hardware
  (readiness Section 8).
- Recovery OTA: `idf.py erase-flash` (and `erase_flash`) is refused from a recovery-OTA build
  directory, like the stock flash and erase targets. idf.py runs esptool for it without a CMake
  target, so the whole chip, recovery updater and recovery credential included, used to be erased.
  The project's `idf_ext.py` now stops it; `HW1_ALLOW_FULL_ERASE=1` allows a deliberate full erase
  (the 0.99.x to 1.0 install, a device handover). A direct `esptool.py erase_flash` and the
  `updater/` project are not covered (readiness G-65).
- Seeed XIAO ESP32S3 without the Sense expansion can be built: `python3 tools/build_config.py build
  xiao-base`. Every ESP32-S3 build used to define `XIAO_ESP32S3_SENSE_ENABLED`, so the base board
  always got the Sense image. The flag is now set only in `System_BuildConfig.h` and its override
  headers; the base image has no camera, microphone or SD card and drives the user LED on GPIO 21.
  Setting the flag to 0 with the microphone still enabled stops the build with a message. The Sense
  build is unchanged. Host-tested and built; not yet run on a base board (readiness G-63).
- Wi-Fi: a device carried from one saved network to another stayed offline until `openwifi` or a
  reboot, because a lost connection was retried only on the network that dropped. When a connection
  is lost without a command asking for it and the device is still offline 60 s later, it now hunts
  across all saved networks (two or more saved), and again after 60 s, 120 s and then every 300 s.
  `wifidisconnect`, `closewifi` and `wifiautoreconnect 0` stop it; a boot that never connected is not
  retried. Once a hunt has failed, a router that returns is rejoined at the next hunt rather than
  within seconds. Host-tested; not yet tested on hardware (readiness G-66).
- Recording: a recording cut by a power loss or reset was lost, since its WAV header was completed
  only at stop and nothing was flushed meanwhile. A manual recording is now committed to storage
  every 5 s and the next boot completes the header of an interrupted one, so at most about the last
  5 s are lost. Host-tested; not yet tested on hardware (readiness G-69).
- Automations: every fire of an interval trigger rewrote `/system/automations.json`. An interval
  shorter than 15 minutes now keeps its next run in memory (up to 16 triggers) and fires without a
  file write; after a restart it first fires one interval after the automations start. Host-tested;
  not yet tested on hardware (readiness G-70).
- P4X-EYE: after a `reboot` (or OTA, ramflush, setup or factory-reset restart) the C6 link could stay
  down, with no Wi-Fi or web page and no SD card, until a USB reset. The P4's software restart resets
  the SDMMC host without idling its DMA and was taken with the C6 link streaming. An intentional
  restart now holds the C6 in reset, drops the Wi-Fi stop RPC, takes the filesystem lock and waits for
  a cut-off transfer to time out first; the C6 enable line is latched low (pad hold) so a companion
  start that was already running cannot release it before the restart. Before the hold it closes
  ESP-Hosted's TX at a one-way fence added to the Hosted patch and gives the write task 100 ms to send
  what was already queued, so packets the radio users keep producing during the drain are refused
  instead of timing out against the held C6 (bench 2026-11-08: `sdmmc_send_cmd returned 0x107` and
  `Unrecoverable host sdio state` in 7 of 15 reboots). Hosted's transport state stays up, so a Wi-Fi
  or BLE init in that window does not reset the C6 or rerun SDIO card init. A packet refused at the
  fence is dropped without a log and counted in the `SDMMC quiesced` line (`N TX dropped at the
  fence`): the log ran on the sending task, and with G2 or R1 connected Bluedroid's `hciT` task
  overflowed its 2.5 KB stack printing Hosted's `tx fail` line (bench 2026-11-08, stack protection
  fault in 3 of 15 reboots). For the same reason a BLE HCI packet is now also dropped without a log
  whenever the Hosted link is down for another reason with the BLE host still up (a C6 crash or
  recovery, a companion reset or hold); `c6status` counts those drops. The serial RPC callers above
  the fence still log a refused request on their 5 KB `rpc_tx` stack. A restart takes 100 ms longer.
  The Hosted override must be re-staged (`tools/p4/prepare_sdk.sh` after removing `.sdk-overrides/esp32p4/espressif__esp_hosted`).
  Separately, a companion retry
  now waits for the C6 instead of failing in the same millisecond once ESP-Hosted's retry counter is
  spent; that helps a healthy link after earlier failed starts, does not recover a wedged SDMMC host,
  and makes a retry on a dead companion last up to 20 s. The boot's second C6 attempt reused the
  failed Hosted session and gave up in the same millisecond; it now closes the session, resets the C6
  and waits again, so a boot with a dead companion (or a wedged SDMMC host) takes up to about 20 s
  longer. Not yet tested on hardware.
- P4X-EYE: after `c6restart`, `c6hold off`, an automatic companion recovery or a companion update
  with Wi-Fi up, the web page stayed unreachable (connection refused) until a reboot, though Wi-Fi
  and BLE came back. The companion stops Wi-Fi with `radiopower off`, which also stops the HTTP
  server, and `radiopower on` restores only ESP-NOW and Wi-Fi (present since 2026-10-02, bench
  2026-11-08). The companion now restarts a server that was running once Wi-Fi is back: at once, or,
  when the link or a stop deferred past an open web request comes later, from the main loop within
  60 s. A plain `radiopower off`/`on` still leaves the web server off. Not yet tested on hardware.
- ESP32-P4: every task, including ESP-IDF's fixed-size ones, lost 576 bytes of stack to two camera
  `thread_local` buffers (added 2026-11-02): the P4's FreeRTOS port reserves thread-local storage on
  each task's stack, which left Bluedroid's 2.5 KB `hciT` about 1.95 KB, and it overflowed by 4 bytes
  printing a log line (bench 2026-11-08). The camera error text now uses a static buffer like the
  other camera commands, and the resolution list is built once per sensor into its own buffer. A host
  test rejects `thread_local` in HardwareOne code. Not yet tested on hardware.
- ESP32-P4: a CPU clock change could hang both cores until the interrupt watchdog reset the chip
  (`rst:0x7 (HP_SYS_HP_WDT_RESET)`, `reset=other_wdt`, no panic output). Bench 2026-11-08: 2 of 3
  `stt start` attempts at the 100 MHz idle clock that failed at once (raise to 400 MHz, then straight
  back). The clock switch added on 2026-11-07 freezes the external-memory cache with the other core
  stalled, but the compiler had inlined it into flash code, so the frozen window itself was fetched
  from flash; on the P4 a cache miss there never completes. The switch is now a separate internal-RAM
  function, reads its configuration from internal RAM, and refuses (the power policy retries) on a
  task whose stack is not in internal RAM. Any clock change was exposed (power mode, `cpufreq`, the
  STT and display boosts). Not yet tested on hardware.

- ESP32-P4 Bluetooth: tearing the host stack down while a link was still open (the G2 watchdog's
  "host stack recycle" after a stuck connect) could panic in `BTC_TASK` at
  `gap_find_clcb_by_bd_addr()` (bench 2026-11-13). ESP-IDF 5.5.5 frees GAP before L2CAP, and the
  link clean-up then calls GAP's freed callbacks; not fixed upstream. `tools/p4/idf-bt-gap-deinit.patch`
  makes those callbacks return when GAP is gone, applied by `prepare_idf_bt.py` and pinned by hash.
  P4 builds only; the ESP32 and ESP32-S3 builds keep the stock component. Existing checkouts re-stage
  with `tools/p4/prepare_sdk.sh` after moving `.sdk-overrides/esp32p4/bt` aside. On a P4X-EYE
  since 2026-11-13 without the fault recurring, though nothing has provoked it on purpose.
- ESP32-P4 Bluetooth: a failed LE connection no longer drops a live link. When a direct connect timed
  out (Bluedroid's 30 s limit, e.g. the R1 ring) or was cancelled, the C6 answered the cancel with
  status 0x02 on handle 0, and Bluedroid released whichever link held handle 0 (often the G2 LEFT arm)
  without telling the controller: the arm stayed connected but forgotten, never advertised again, and
  flooded "rcvd ACL for unknown handle". `tools/p4/idf-bt-failed-conn-handle.patch` ignores the handle
  of a failed connection complete when it names a live link (one `BT_BTM` warning). Safety net
  `tools/p4/idf-bt-unknown-handle-acl.patch`: a forgotten handle that keeps sending (3 packets in 1 s,
  or seen again 2 s or more after its first packet, as the bench ghost's one parameter request every
  ~39 s) and that BTM does not know gets HCI_Disconnect at most every 5 s, and the unknown-handle
  error is logged for the first and every 100th packet. The ring's 25 s connect and the G2
  saved-address repair dial below rely on the first patch: every connect they give up on cancels a
  pending connect. Both are applied by `prepare_idf_bt.py` and pinned by hash. Existing checkouts
  re-stage: move `.sdk-overrides/esp32p4/bt` aside and rerun `tools/p4/prepare_sdk.sh` (an existing
  copy is only verified); a P4 configure now stops with that instruction when a patched file in the
  copy does not match its pin. Host-tested against the real Bluedroid code; not yet run on hardware.
- G2: a quiet LEFT arm is no longer treated as a fault. On stock firmware RIGHT is the master temple
  and LEFT sends only mic audio and acks, so LEFT heartbeat silence never counts toward "plugin
  silent", on any firmware. LEFT health is its link plus the TX-wedge rule. "plugin silent" and
  `g2_plugin_silent` now come from RIGHT only, and the line says what it measures (no heartbeat reply,
  rendering paused on that arm, link still up). Not yet run on hardware.
- G2: the half-connected repair's fallback scan (100 ms interval, 30 ms window) no longer leaves the
  shared scanner at that window: a full glasses connect sets its own 100/99 ms scan each time.
- Saved files: no file is replaced unless the boot read it. `settings.json`, `debug.json`, the
  notification policy, map waypoints, the IP ban list, the ESP-NOW device registry, automations,
  `pending_users.json` and `boot_anchors.json` keep a load result. A damaged file (empty, cut short,
  unparseable) is moved to `<file>.corrupt-1..3` and that file starts from defaults; `debug.json` and
  the notification policy used to refuse saves until someone deleted them by hand. A file that is
  intact but could not be read (no memory, open failed, no filesystem) is left in place and saves
  are refused until a boot reads it; the notification policy and the automations store used to be
  replaced by an empty one. A file the device loaded only partly is copied to `<file>.partial-1`
  (newest three kept) before the first save. `users.json.bad` and `<file>.corrupt` are now
  `<file>.corrupt-N`, and factory reset removes the kept copies of the user files. Host-tested; not
  yet tested on hardware.
- OLED: clearing the notification center (X on the Notifs page) left every banner already queued
  coming down for the notifications just cleared. The queued banners of cleared events are dropped,
  the one on screen ends, and an event at or below the cleared point puts up no banner.
  Web toasts, G2 cards and app cards are unchanged. Host-tested; not yet tested on hardware.
- OLED: `oledmode` with a mode the build cannot draw (`oledmode thermal` on the P4) answered OK and
  left the display blank, and a saved default mode could boot into the same blank screen. The
  command now answers "Error: Thermal is not in this build.", a mode that is built but cannot be
  entered opens the unavailable page as the menu does, and the saved default falls back to the
  status screen. With ESP-NOW or automations not built, the unavailable page no longer offers an X
  action that does nothing. Host-tested; not yet tested on hardware.
- Web: a request body that stops arriving is refused instead of being parsed as a truncated request
  (register, CLI batch, bond batch), and file create, bond streaming and exec, the Maps form and the
  backup category body read the whole body and refuse one that does not fit, instead of taking a
  single receive.
- Command replies are read by one set of rules: the super-admin refusal is recognised wherever the
  admin refusal is (the web CLI and the ring health page answer 403; the OLED and G2 pages show
  "Admin required"); the G2 LLM page shows "Admin required" only for that refusal, not for any reply
  containing "admin"; the OLED password page takes the executor's verdict.
- Auth log: a login on a transport without its own path is now written when it fails, not only when
  it succeeds; password changes are always written.
- Smaller fixes: exporting a single automation whose name has an escaped quote no longer cuts the file
  name short; `whoami` names every command source, not five of them; JSON text escapes every control
  character; a user-sync MAC address with non-hex digits is refused instead of read as zeros; an
  admin reject without a body answers "Username required"; builds with networking or the web
  server switched off (`NETWORK_FEATURE_LEVEL` 0, `WEB_FEATURE_LEVEL` 0) compile again.
- Automations: a trigger that names a time of day ran on a clock that was not set. The scheduler
  took the clock as set one second after boot, so "07:30" fired seven and a half hours after a boot
  without a time source. Time-of-day triggers now wait until the clock is set (2020 or later);
  interval triggers run as before. `espnowtimesync`, `certgen`, `certinfo` and the HTTPS
  certificate expiry check used a test that turned false after 28 hours without a time source, and
  then sent or dated 1970; they ask the same question now. Host-tested; not yet tested on hardware.
- Long uptime: the millisecond counter wraps after 49.7 days, and a signed test of it misbehaves from
  day 24.9. Host-tested; not yet tested on hardware.
  - With eight saved logout reasons and the counter past its wrap, the next logout wrote one row
    before the table in memory. The oldest row is now found by age.
  - After the wrap the OLED repainted every frame for as many days as the device had been up, and
    dropped later repaint requests.
  - Automations created after 24.9 days of uptime could not be addressed by id, were not
    rescheduled after they fired, and a second one was skipped as a duplicate. New ids stay within
    1 to 2147483647; a stored id above that is given a new one.
  - Deadlines that use 0 for "none" read as pending from day 24.9 to 49.7: the glasses LLM page
    showed "Reply in progress" in place of the reply, the OLED camera preview did not start, the
    R1 Health header showed [DENIED], and the OLED transcription page skipped its first status
    poll. Error boxes on the login, change-password and settings screens, the quick-settings status
    line and the web event stream's retry timer had the same fault the other way round. A deadline
    that has passed is now cleared.
  - Twelve elapsed-time tests stopped working for a stamp 24.9 to 49.7 days old: a sensor log
    restarted after such a pause took no sample, wrote no heartbeat and did not rotate; the health
    logging read, the Health page sync and the ring's vital polling stalled.
  - Uptime counts on past 49.7 days, where it used to start again at 0: the mesh and bond
    heartbeats, the Bluetooth status, the OLED and glasses status pages, command audit stamps,
    `i2cmetrics` and automation conditions on `UPTIME`.
  - Values stored as unsigned numbers are read back as unsigned: a time-sync anchor taken after 24.9
    days of uptime read as 0 (and from 2038 no anchor would have loaded), and an automation interval
    longer than 24.8 days read as "no interval". A user's creation time is resolved correctly when
    the account and the time sync lie on either side of 2^31 ms or of the wrap.
  - `mqttstatus` printed about 4294967000 ms as "Next Publish" for a publish that was already due;
    it prints 0 ms.
- Settings changed from two tasks at once could lose one of the changes: the output lanes (web,
  file, Bluetooth, glasses, serial) could keep a lane on or off until it was switched again; a list
  row tapped on the glasses camera stream or Health page while the page was updating did nothing;
  the glasses menu generation, command sequence, Health page generation and notification
  preference generation could count two steps as one. Each is one atomic operation now.
  Host-tested; not yet tested on hardware.
- Speech recognition (ESP-SR builds): the OLED speech page, the web speech status and `srdebugstats`
  read the detected category and last command while the recognizer replaced them, which could read
  freed memory. Other tasks now read copies made under a lock. Host-tested; built for the P4X-EYE
  default only; not yet tested on hardware.
- `espnowtimestatus` showed the uptime as "Last sync"; it counts from the last applied time sync.
  The memory monitor's periodic stack sample did not report the `espnow_tx` task; both reports now
  read one table of tasks. Host-tested; not yet tested on hardware.
- `/api/videos` and the LLM model list wrote file and model names without JSON escaping: a name with
  a quote or a backslash broke the reply, and a video name with a colon was cut there. Host-tested;
  not yet tested on hardware.
- Automations: an `IF` command of three or four characters, which only a hand-edited or synced
  `automations.json` can hold, made the THEN and ELSE search read past the end of the text.
  Host-tested; not yet tested on hardware.
- Status polls: every `/api/system` request, `status json` and the dashboard's live status read
  the internal filesystem's size afresh once the last reading was 5 s old, a whole-volume LittleFS
  walk that takes about 1.3 s on the P4X-EYE. A poll every 10 s held the main loop up for about
  1.2 s each time (7497 loop-stall warnings in a 24 h bench soak). The internal storage figure now
  shows the newest reading, and a status request reads the volume only when there is none yet. The
  log writer's own free-space check renews it with log lines (every 2 to 15 s; every 30 s while
  logs are moved to SD), and so does any capacity check, such as an upload's or `files stats`'s.
  A web upload, or a `filedelete`, `micdelete` or `imagedelete` on the internal filesystem, marks
  the figure stale, so the next reader (the Files page's own storage request, the log writer or a
  status request) reads the volume once. Other changes, such as an editor save or a capture, show
  at the log writer's next reading; while nothing is logged the figure keeps its last value (it
  used to be at most 5 s old). Uploads, captures, `files stats` and `logtier` still read the volume fresh,
  and the SD figure is unchanged.
  Host-tested; on a P4X-EYE `/api/system` answers in 97 to 205 ms instead of 1.24 to
  1.34 s, with no loop stalls in 8 polls 10 s apart (one per poll before), and its figure matched
  a fresh `files stats` before and after a 64 KB upload and its `filedelete`.
- Automations without a set clock (no NTP, RTC or phone time): interval and armed-delay triggers
  count uptime instead of half working. An interval is first due one interval after automations
  start, then every interval, with no `automations.json` write per fire; `automation trigger` arms
  a delay in RAM (32 timers; with all in use it refuses with "Error: cannot arm while the clock is
  not set: all 32 uptime timers are in use"). Time-of-day triggers still wait for a set clock. When
  the clock is set later, an armed delay or an interval that already ran on uptime keeps the time
  it had left; an interval still in its first countdown keeps the saved next run, so a clock that
  arrives seconds after boot changes nothing. Adding, editing or deleting an automation drops its
  uptime timers, as with a clock. Without a clock the web page shows no next run for these
  triggers. Before, an interval saved while the clock was set never fired on a later boot without
  one. Host-tested; not yet tested on hardware.
- `automation add id=<n>` refuses an id that is not a whole number from 1 to 2147483647 ("Error: id
  must be a whole number from 1 to 2147483647"); it used to be accepted and renumbered on the next
  pass. `automation sanitize` now says what it fixed ("fixed 2 duplicate IDs", "fixed 1 out-of-range
  ID", or both). Host-tested; not yet tested on hardware.
- Local STT (P4): building an ESP-DL model took up to 220 KB of internal RAM in some 3,500 small
  blocks (the memory planner's records and the name tables of the prebuilt model loader): with
  Bluetooth on, free internal RAM fell to 19 KB while Citrinet loaded, and a QuartzNet 15x5 build
  took about half as much. They are PSRAM requests now, like the rest of a model's metadata; the
  low point of a session with Bluetooth on is 177 KB. Checked on a P4X-EYE.
- Files page: every new folder, new file, upload and Refresh asked for the storage figures twice,
  and on the P4X-EYE each fresh reading is a LittleFS walk of about 1.3 s on the one web server
  task. They now ask once. Source-tested; the page was not run in a browser here.
- ESP-NOW and the web UI: every page load, web console command and batch of commands paused the
  ESP-NOW loop while it ran: no heartbeats, no timeouts swept, no command results, texts or streamed
  output handled. A web command longer than 15 s (Send File can take a minute) made a bond partner
  drop its session. Web requests no longer pause anything. Host-tested; not yet tested on hardware.
- ESP-NOW file send: a file sent to a peer before the encrypted session with it was up reported
  success while the peer received nothing. `espnowsendfile`, `imagesend`, the OLED send and a served
  fetch now answer "Error: no secure session with <peer> yet; one is being opened, try again in a few
  seconds" and send nothing; when no session can be opened at all the send fails and the log says
  why. A long `espnowsend` text no longer waits 3 s for a session that could not come up meanwhile.
  Host-tested; on two boards (a P4X-EYE and a XIAO S3) a send with no session was refused with
  that reply and the retry 7 s later delivered the file.
- ESP-NOW file receive: a receiver whose transfer table was busy for 50 ms answered a file chunk with
  a cancel, which aborted a healthy transfer. A busy table now drops that one frame without a
  cancel, and closing or removing a file no longer happens while the table is locked.
  Host-tested; not yet tested on hardware.
- `espnowenabled on` stored "off" and stopped ESP-NOW: five commands read anything but `1` or `true`
  as off (`espnowenabled`, `httpautostart`, `httpsenabled`, `thermalrollingminmaxenabled`,
  `thermalinterpolationenabled`). They accept the same on/off words as every other setting command
  and refuse anything else. Host-tested; `espnowenabled on` and `off` checked on two boards.
- ESP32-P4: the ESP-NOW message history kept 16 messages per peer instead of 250, so a long remote
  command result lost its beginning. The P4 now gets the PSRAM history (since the change under Changed:
  16 KB per peer and direction by default, in PSRAM, allocated with the peer's first message); other
  boards are unchanged. Host-tested; the P4X-EYE showed the PSRAM depth before the history moved to
  packed per-peer rings, which are not yet tested on hardware.
- ESP-NOW pairing and sessions: a long send while a handshake or a key rotation with the same peer
  was in flight restarted it and wiped the session being set up; a handshake in flight is now left
  alone. `espnowsessionopen` says so instead of sending a second request. Host-tested; not yet
  tested on hardware.
- ESP-NOW peers: a peer's metadata slot was never released, so after eight different devices had
  been heard in one uptime, a newly paired peer's name, room and tags were refused until reboot.
  Unpairing frees the slot, and a full table takes one back from a device that is not paired.
  Host-tested; not yet tested on hardware.
- Web ESP-NOW page: the remote file browser stopped at the acknowledgement of its request (it waited
  for a phrase only bond commands print) and showed that acknowledgement as the result. It now
  follows the request id and ends with a message when no listing arrives. Tested against the
  firmware's replies on the host; not run in a browser.
- OLED ESP-NOW "Device Config": six actions sent a command that does not exist and showed "Sent".
  They now open the remote command form with the command filled in, which asks for the target
  account and shows the peer's verdict. The unfinished remote file view is removed. Host-tested; not
  yet tested on hardware.
- ESP-NOW meshes and device name: a device could not be taken back to "no mesh, no name" by
  command. Its only mesh could not be disabled ("Cannot remove the default mesh", with a hint to
  pick another default that did not exist), a disabled mesh kept its slot for good (four labels
  used up the four slots), and the device name could be changed but not cleared. Now the default
  mesh can be disabled when no other enabled mesh could take over; `espnowmeshes delete <label>`
  empties a slot for `add` to use again; and `espnowsetname clear` removes the name while ESP-NOW
  is stopped. Delete is refused while a paired device still belongs to the mesh (one with stored
  keys or one that is only in the device list) and when either list cannot be read. Deleting the
  last mesh leaves none, as on a new device: the next ESP-NOW start sets up `primary` again, and
  only then (a device that has a mesh in another slot keeps slot 0 empty). The settings file now
  stores each mesh's slot number, so the other meshes, their paired devices and their bond settings
  stay together across a restart after a delete; older files are read as before. A settings file
  with an emptied slot below a used one must not be taken to a build from before this change: that
  build reads the meshes by position and would move them. Pairing with no mesh argument now uses
  the default mesh (it used slot 0 whatever was there), and a slot number that holds no mesh is
  refused, so a device cannot be attached to an empty slot that `add` would later give to another
  mesh. An empty label (`""`) no longer matches an empty slot. Re-enabling a mesh no longer leaves
  two default meshes. The web ESP-NOW page has a Delete button on disabled meshes. Host-tested,
  and checked on two boards (P4X-EYE and XIAO S3, 185508b3) over their consoles: the leftover mesh
  and name of an earlier test were removed, a mesh was deleted while paired devices blocked it and
  after they were unpaired, slot 0 stayed empty across an ESP-NOW restart beside another mesh,
  meshes in slots 0 and 2 kept their slots across a reboot, a pairing with no mesh argument went to
  the default mesh in slot 1, and a mesh added into the freed slot 0 did not take the paired device
  over. Not run on hardware: the web page's buttons and the refusals for unreadable lists.
- ESP-NOW messages: the start-up warning for a device without a passphrase and the reply to
  clearing one called the mesh "primary" whatever its label was. The warning now names the default
  mesh (the one whose passphrase a start loads) or says that no enabled mesh is the default, and
  the reply to clearing the passphrase of the mesh in slot 0 says that this also disables the mesh
  and how to turn it back on. A start with no passphrase in the settings no longer keeps one that
  was set and removed again while ESP-NOW was stopped. Host-tested; on the two boards the warning
  named `primary` while that was the default and `bench` once that was. The slot 0 reply was not
  run on hardware.
- ESP-NOW start: an `openespnow` refused because no device name was set had already created the
  default mesh `primary` and allocated the ESP-NOW state, so a mesh added afterwards went to slot 1 and
  was not the default. The name is now checked before anything is allocated or changed, `primary` is
  created only once the radio is up, and a start that fails after that leaves slot 0 as it was, unless
  its cleanup is left pending (the TX dispatcher or heartbeat task failed and could not be stopped): then
  `primary` stays, as after a successful start, and `closeespnow` finishes the cleanup. A
  restart after `espnowmeshpeermax` was raised no longer counts more peer slots than were allocated, and
  the refusal no longer says "Error:" twice. Host-tested; not yet tested on hardware.
- ESP-NOW boot notice: the notice a device sends when ESP-NOW starts carried an empty name, and the
  receiving device printed and stored it as raw JSON, shown as a chat bubble on the web ESP-NOW page and
  as a message on the G2 and OLED. The notice now carries the device name, and the receiver prints
  "[ESP-NOW] benchxiao is online (boot #42)" and stores "Online (boot #42)" under the name it resolves
  for the sender (not the name in the notice); anything else that arrives as a system notice gets a short
  neutral line. Host-tested; not yet tested on hardware.
- Bond mode: after `bondconnect` on both devices the worker could stay "SYNCING (cap=0 ...)" until the
  master ran `bondresync --all`. The master's capability exchange arrived while the worker's own
  `bondconnect` was still running, and the sync reset at its end wiped it; the master, already synced,
  asked for nothing more. A change of bond partner, role or bond mode (`bondconnect`, `bonddisconnect`,
  `bondrole`, `bondresync --all`, `espnowbondmodeenabled`, `espnowbondpeermac` and the pages that run them)
  now holds bond frames off and resets the sync state before frames are accepted again;
  `espnowbondmodeenabled` and `espnowbondpeermac` used to keep the old partner's state. A worker that lost
  its sync record while the master stayed synced (its own `bondresync`, a heartbeat timeout only it saw) now
  asks for the master's capability and takes the master's status request as proof that its own data
  arrived, so it reaches SYNCED by itself. Host-tested; not yet tested on hardware.
- Bond mode: a bond partner that is not there (switched off, or an address no device has) started a key
  exchange with every heartbeat, every 5 s, and logged two warnings each time, for as long as it ran.
  Automatic handshake starts to a peer that does not answer now wait 5 s, 10 s, 20 s and so on up to
  5 minutes, and heartbeats and bond sensor data are no longer queued without a session. The "giving
  up", "ESTABLISHING timeout" and bond state lines of automatic tries come at most once per 15 minutes
  while the partner is away, and the "pending: timeout" and "pending: evicting" lines once a minute, each
  with the count held back. A partner that comes back is bonded again within about 15 s of being heard.
  `espnowkeyex`, `espnowprobe`, `espnowpairsecure` and `espnowsessionopen` start at once, end the back-off,
  and their own failure ("giving up" or "ESTABLISHING timeout") is always printed. `bondconnect` and
  `bondresync` end the back-off and, on the device that starts bond handshakes (the higher address), start
  one at once. Host-tested; not yet tested on hardware.
- ESP-NOW unpair: `espnowunpair` left the files this device kept about the peer: the bond caches in
  `/system/espnow/peers/<mac>/` (the partner's settings, 7 kB on the bench, and its schema) and the partner's
  cached command manifest in `/system/manifests/` (62 kB). Unpairing now removes that folder with everything in
  it, and the cached manifest unless another paired device on the same firmware still uses it; a device that
  moves to new firmware no longer leaves the old manifest behind. Files received from the device stay in
  `/espnow/received/<mac>/`. The reply says in one line what was removed and where received files are.
  `espnowforget` keeps the cached files, as the device stays paired. A manifest cached before this change is
  tracked from the partner's first bond sync after the update; one from a former partner that never syncs
  again stays until removed by hand. Host-tested; not yet tested on hardware.
- ESP-NOW stored identities: a peer identity file naming a mesh slot this firmware does not have (for example
  `"meshId":200`, or 300, which was read as slot 0) loaded as it was. Such a file is now left out at start-up
  like an unreadable one: the log names the address and `espnowforget`, and `espnowmeshes delete` stays refused
  until it is removed and the device restarts. A peer folder whose name is not upper case (`aabbccddee01` beside `AABBCCDDEE01`) loaded
  the same identity twice, and one copy stayed after `espnowforget`; only folders named the way the firmware
  writes them are read now, once each, and one that holds an identity of its own is named in a warning.
  Hand-made files only. Host-tested; not yet tested on hardware.
- ESP-NOW mesh passphrase: setting the passphrase of a mesh in slots 1 to 3 answered "(Not used for current
  encryption.) Existing paired peers will need to re-pair", although that mesh's pairing and broadcast keys
  change at once and no paired device has to re-pair. The device's own passphrase (the fingerprint in
  `espnowencstatus`, and what sending and pairing require) now follows the mesh a start would load as soon as
  it changes: a new passphrase on the default mesh, `setdefault`, `enable`, `disable` and `delete` apply at
  once instead of at the next start, and setting slot 0's passphrase no longer replaces the default mesh's in
  another slot. Setting a passphrase says whether it applies now or at the next start (or, on a disabled
  mesh, that the mesh stays off until 'espnowmeshes enable'), that the other devices on the mesh need the same
  passphrase and that paired devices need not re-pair. Clearing one says what stops: on slot 0 the mesh is
  disabled and its paired devices cannot exchange frames until it is enabled again; on the other slots new
  pairings need a passphrase and heartbeats and time sync with devices that still have one stop getting
  through, while paired devices keep their keys and open sessions. The passphrase and default-mesh commands
  name the passphrase in use (or say there is none) when it changes. Slot 0's passphrase set before the first
  ESP-NOW start of a boot is now stored (it was dropped while the reply said it was updated). `espnowmeshes
  listjson` reports the slot in use; the web page marks it in the mesh table, shows the answer after Save or
  Clear passphrase, and its clear dialog says the same as the reply for that slot instead of one text for all
  meshes. Host-tested; not yet tested on hardware.

- ESP-NOW start: a start that failed after the radio came up put the new default mesh `primary` back
  only in memory, so a settings file written by another task during the start could bring it back at the
  next boot, and the undo also blanked a slot 0 that a web command had renamed or given a passphrase in
  that time (the boot autostart runs while the web server is up). The undo now happens only while the
  meshes are exactly as the start left them, and it writes the settings again. Host-tested; not yet tested
  on hardware.
- ESP-NOW mesh passphrase: a disabled mesh in slot 0 still supplied the device passphrase, so after
  `espnowmeshes remove primary` and `espnowmeshes add lab` the device counted as keyed: `espnowpairsecure`
  passed its check into a mesh with no keys, and plaintext heartbeats of the new default mesh were dropped.
  Slot 0's passphrase is now used only while its mesh is enabled, and the start-up warning, the mesh
  replies, `espnowmeshes listjson` and the web page say the same. The start-up warning no longer claims
  that encrypted frames from peers fail to decrypt; it says sending and pairing are refused. Clearing slot
  0's passphrase (`espnowsetpassphrase <mesh> clear`, or Clear passphrase on the web page) now follows
  `espnowmeshes remove`: it is refused while that mesh is the default and another mesh is enabled, and
  otherwise the mesh is disabled and is no longer the default; the web page greys the button out in the
  refused case. An ESP-NOW whose stop was left pending no longer keeps the passphrase of a mesh deleted
  or changed afterwards. The web mesh actions no longer act on another mesh when a mesh label contains
  text the browser reads as an HTML character reference (for example `&amp;` or `&lt;`); a label with a
  plain `&`, such as `a&b`, already worked. Host-tested; not yet tested on hardware.
- ESP-NOW: unpairing the bond partner (`espnowunpair`, and the OLED and G2 peer pages, which run it without
  `bonddisconnect`) left bond mode naming it, so within seconds the bond heartbeat key-exchanged it again:
  the identity and peer folder the reply had just reported removed came back and a session opened with the
  unpaired device. `espnowunpair` now ends the bond first, as `bonddisconnect` does, with the same offline
  event and a line in the reply; a partner set while bond mode is off is cleared too. A key exchange this
  device had started with the peer is called off (its HELLO is not re-sent and an answer to it is ignored)
  and frames waiting for its session are dropped, as is a bond file answer (manifest, settings, schema)
  still queued for it, so nothing already under way brings it back. A device
  that still has this one paired can still key-exchange with it; unpair on both. Host-tested; not yet
  tested on hardware.
- Bond mode: while `bondconnect` or another partner change was switching partner, the bond sync tick could
  still run with the new partner's address and the old partner's sync state. It could record the old
  partner's command manifest as used by the new one (so that manifest stayed after unpairing the old
  partner), send capability, manifest or status requests to the new partner from the old flags, send a
  heartbeat with the old role, or time the partner out and clear the new partner's session. Heartbeats, the
  heartbeat timeout, the sync requests, the answers to the partner's requests and the status answer, push
  and poll now wait while a partner change holds bond frames off, also when the change runs while the
  tick is waiting (between stream commands, or for the file system in the manifest lookup); a status
  request the old partner made just before the change is no longer answered after it. Host-tested; not
  yet tested on hardware.
- P4X-EYE console noise with Wi-Fi not joined (field log, v0.99.99.1, hours of repeats): the ESP-NOW
  heartbeats (every 5 s, mesh and bond) asked the station's AP for its RSSI even when it was not joined.
  On the P4X-EYE each ask is an RPC to the C6, which failed and was logged on both sides
  (`rpc_rsp ... resp code [12303]`, `RPC_WRAP: rpc_wifi_sta_get_ap_info: failed`, `C6>: ... slave_wifi_std:
  req_wifi_sta_get_ap_info ... failed`). They now ask only while joined and send the "no AP" RSSI (-127)
  otherwise, as before; the settings file's runtime SSID field is read only while joined too. Joined
  behaviour is unchanged.
- The ESP-Hosted line `rpc_utils: Event: SSID <ssid>` every 15 s is gone: it is printed at WARN for
  every station-config answer (the ESP-NOW channel check reads the config every 15 s), not for an
  event. `rpc_utils` is now lowered with the other Hosted RPC tags (to error; the file logs nothing
  else); `esplog rpc_utils warn` brings it back.
- Bluetooth: a G2 repair or connect scan that found nothing ended on its own timer and was then
  stopped again, which Bluedroid reported as `BT_BTM: BTM_BleScan scan not active` and
  `BT_APPL: bta_dm_ble_scan stop scan failed, status=0x6` on every missed scan of a half-connected pair.
  The G2 scans now note their own end (as the ring scan does) and skip that stop. The `BLE_COEX` line
  pairs print only with `debugbluetoothcore` on (see the radio stack logs under Changed); the records and
  counters (`blerecords`) are kept as before. Host-tested; not yet run on hardware.
- Dashboard, `status json`, `/api/system` and the live status stream: `uptime_hms` no longer returns
  to 0 after 49.7 days of uptime.
- Chip temperature has one reader. `temperature`, the glasses status line and the `CHIPTEMP`
  automation condition no longer show the classic ESP32's fake 53 C or a failed read: `temperature`
  says "unavailable", `temperature json` sends `tempC` and `tempF` as `null` (a failed read sent
  `nan`, which is not JSON), the lens line shows the uptime alone, and a `CHIPTEMP` condition is false.
- Dashboard shows "unavailable" for flash storage when the reading fails, instead of "0 / 0 KB";
  `status json` and `/api/system` leave `storage.total_kb`, `used_kb` and `free_kb` out in that case.
- DEBUG_MEMORY task report: "Heap Fragmentation" was printed the wrong way round (the largest block
  as a share of free memory) and compared two different pools. It is now the share of internal free
  memory outside the largest block, the figure `memreport` and `memsample` print, and its low-heap
  line is the shared 25 KB line instead of 40 KB.
- `[HEAP_PRESSURE]` lines have one format (bytes as "B"), and `min_ever` is the allocator's
  low-water mark in both places that print it.
- Sensor CSV rows keep their columns when thermal, ToF, gamepad or APDS is selected but has no
  reading (empty fields), so later columns stay under their header names. A day file that spans the
  update holds the earlier short rows.
- Sensor log rows keep the GPS satellite count and fix quality while there is no fix.
- Web upload: the size limit was wrong with more than about 477 MB free, and an upload stopped early
  with more than 4 GB free (the free-space figure is now kept in 64 bits).
- `espnowstatus json` answers with an error object instead of a cut document when the reply does not
  fit. The ESP-NOW page's tags input accepts 53 characters, the command's limit.
- ESP-NOW web page: a status reply that cannot be applied shows an error in the status box instead
  of leaving "Loading...".
- OLED ESP-NOW editors accept exactly what the commands accept: device name 31, room 31, zone 31,
  friendly name 47 and tags 53 characters. The local editors stopped at 16/30/30/46 and let 62
  characters of tags be typed, which the command then refused; a peer's Device Config editors
  stopped at 16 (room, zone) and 24 (friendly name). Host-tested; not yet run on hardware.
- G2 lens ESP-NOW app: the Peers list had a row for this device, whose detail page offered Ping,
  Send and Forget on itself. A tap now selects the peer its row showed, also when a device was
  paired or unpaired while the list was open. Host-tested; not yet run on hardware.
- OLED ESP-NOW device list, mesh status and the bond picker no longer ask the radio for this
  device's address on each repaint (a round trip to the C6 on the P4X-EYE); they use the address
  ESP-NOW cached at start. Not measured on hardware.

- MQTT / Home Assistant: the state document and the discovery configs are built as JSON documents, so
  an SSID, friendly name, room, peer name or base topic with a quote, backslash or control byte no
  longer makes them invalid (invalid UTF-8 becomes `?`), and a document that does not fit is skipped,
  never cut. Entities that never got a value now read the keys the sensors send: Thermal Min/Max/Avg
  (`thermal.min/max/avg`; the thermal section was never published), ToF Distance (the nearest of
  `tof.objects[].distance_mm`), IMU Accel X/Y/Z and Gyro X/Y/Z (`imu.accel.*`, `imu.gyro.*`), GPS
  Satellites (`gps.sats`), RTC Temperature (`rtc.temp`), and on mesh peers ToF and IMU Accel. Presence
  Detected and Motion Detected send `ON`/`OFF` and turn on (they sent `True`/`False`). A sensor
  reading that is not valid JSON drops only its own section, with a warning. The publish no longer
  holds about 4 KB of stack arrays, and the device id no longer asks the radio for its address per
  entity (a round trip to the C6 on the P4X-EYE). Host-tested; not run on a board or with Home
  Assistant.

### Changed
- `ramflush` brings the I2C sensors back per device: it records a list of the I2C devices that were
  running (type, board number, bus and address; up to 24), and the boot after it reopens exactly
  those, each only while its bus and address settings are unchanged (otherwise it stays closed and
  the system log says why). An I2C device that was not running stays closed for that boot even when
  its start-at-boot is on. After boot a later change to a device's start-at-boot applies again (to
  the automatic restart, the OLED menu's input start and the encoder's reconnect), where the list
  had agreed with it; an encoder board the flush left closed is not reconnected by an LED command.
  Encoder boards 2-4 now come back on their own instead of all together.
  A sensor that failed to start (not plugged in) is still tried again after the flush when its
  start-at-boot is on. Wi-Fi, Bluetooth, the web server, logging, ESP-NOW, the OLED, the camera,
  speech and the other single-copy features work as before. `ramflush status` lists the devices.
  The RTC record changed, so an overlay saved by older firmware is ignored once. Host-tested
  (`ramflush_device_list_tests`); not checked on a device.
- OLED actions: a background action now toasts only when it fails (its reason) or, on screens
  that do not show the result themselves, what it did (bond connect, remote sensor on/off, the
  role swap, Advertising, G2/ring Reconnect, an ESP-NOW pair request, the mesh passphrase, the CPU
  mode, Map's Toggle GPS, Force History). Rows that show their own state no longer add a second
  "done" message. FM tune (left/right) and the LED brightness nudge and preset no longer hold the
  screen per step or answer "Busy": the value moves at once and only the newest one is sent.
  Power > Sleep 20s now asks first, defaulting to No. Host-tested; not checked on a device.
- The UART host link (the CM5 / Raspberry Pi co-processor) speaks link protocol 3, a framed command
  channel. A line `@<id> <command>` (the id 1-8 lowercase hex digits the host picks) is answered
  `@<id> ok <len>` or `@<id> err <len>`, then exactly `<len>` bytes of reply (newlines included)
  and a newline, written under one hold of the link's transmit lock. `ok`/`err` is the executor's
  own verdict, not a reading of the text, so a refusal such as `Error: Unknown command: <verb>` is
  told apart from a reply that only mentions one. login, logout, whoami, the CM5 heartbeat, clock,
  link-health, power, fan, LLM and dictation callbacks, `liveaudio ready`, the authentication and
  lockout refusals, the idle sign-out, an over-long line and an empty framed command answer the
  same way with the id echoed; a framed line that is not signed in is always answered (the
  2-second limit stays for unframed noise). The login reply ends ` link=3`, `uartlink status`
  reports `link=3` and `versions` (and `versions json`, key `uart_link`) lists `UART link protocol 3`
  on builds with the link. A line without the prefix (a person at a terminal) gets the unframed reply as
  before; events and voicefetch / live audio frames carry no id. The Pi service must be the
  matching release (HardwareOne_RaspPi_CoProcessor d7aff05 or later): it refuses firmware
  whose login reply does not carry `link=3`, and this firmware's replies are not what an older service
  expects. No Pi + XIAO bench run yet.
- The encoder's address is checked against every device of the build on that bus, not only the
  FeatherS3 fuel gauge: `encoderaddress`, `encoderbus` and the open refuse an address the OLED
  (0x3C/0x3D), the APDS9960 (0x39), the gamepad (0x50), the ANO encoder (its address setting) or
  another compiled device uses there, with one line naming it (`Error: 0x36 on bus 0 is in use by
  MAX17048 (LiPo Fuel Gauge). ...`). `encoderbus` now refuses a bus where the saved address is taken.
  `detect` and the boot scan know each configured instance of a device type, and the I2C health
  registry holds 24 devices (was 16; it lives in PSRAM). (Groundwork for several boards of one I2C
  device type: the device table names every instance's bus and address; no type has a second
  instance yet.)
- `features` only lists; it no longer switches anything. The list shows, for each feature, whether it
  is built in, running now, set to start at boot and allowed, with `-` where a feature has no such
  switch or state. `features <id>` names the commands that switch it: `open<x>`/`close<x>` (now),
  `<x>autostart` (at boot) and `<x>enabled` (allowed); a few use other names (`mqttclientenabled`,
  `eienable`, `i2cbusenabled`, `automation system enable|disable`, `ledstartupenabled`).
  `features <id> on|off` is refused with that row's commands and writes nothing. Before, it set the
  start-at-boot flag on some features and the allowed flag on others, and its "(+N KB freed)" reply
  was printed even when nothing stopped. `features json` is unchanged (schema 1, same keys and
  values). The `feature_toggled` event is no longer posted; the switching commands post
  `setting_changed`. Host-tested; not yet run on a board.
- Accounts: a user is admin or super admin only by an explicit role in users.json. The first account
  is no longer treated as admin when its entry has no role, or as super admin when no account is one.
  A device first set up before v0.99.0 and never set up again has an `admin` owner and no super admin
  after this update: check `/system/users/users.json` for `"role": "superadmin"` before updating, and
  add a super admin (`useradd <name> <password> 0 superadmin`) on the old firmware if there is none.
  `userlist` and one line in the system log at boot say when a device has no super admin.
- `userdelete` disables every automation the deleted user created and reports how many. They stay in
  the file and are not re-enabled when the name is added again.
- `automation add`, `enable`, `disable`, `delete`, `recompute`, `sanitize` and the scheduler's own
  next-run updates change automations.json in one locked step by numeric id. A change can no longer
  be lost to a second writer, a quote or brace in a name or command no longer moves the edit, and a
  document that does not parse is never written. `automation run` no longer stops at a `}` inside a
  command.
- Commands that save an autostart or enabled setting are admin-only: `inputautostart`,
  `micautostart`, `oledenabled`, `ledstartupenabled`, `apdsautostart`, `imuautostart`,
  `rtcautostart`, `thermalautostart`, `gpsautostart`, `fmradioautostart`, `presenceautostart`,
  `tofautostart`, `eienable` and `sensorlog autostart` (the rest of `sensorlog` stays open). A
  non-admin gets "Error: Admin access required for command '<name>'. Contact an administrator.";
  the G2 Sensors and Microphone pages then change only the running state. Saved values are kept. A
  `sensorlog autostart` line typed with two spaces, a tab or quotes reaches `sensorlog`, which now
  answers with an error naming `sensorlog autostart` instead of saving.
  `tools/command_registry.py audit` fails on a non-admin command that saves such a setting,
  including through its handler's own code.
- `<x>enabled 0` now blocks a manual open of every I2C sensor and of the input device, not only the
  thermal camera: `open<x>` (typed, from a menu, a voice phrase, an automation or a peer) answers
  `Error: <name> is disabled - run '<x>enabled 1' first`. First-time setup still starts the input
  device so the on-device keyboard works.
- The main loop's file writers (sensor log, periodic battery sample, time anchors, the ring's health
  history, the start of an automation pass) no longer wait for the filesystem lock: when another task
  holds it the write is done on a later lap. `sensorlog status` and `batterylog status` show how many
  rows and samples had to wait.
- Old capture data is removed before a volume fills. Below a low-water mark (20 % of the volume, at
  most 64 MB, at least twice the 100 KB log reserve) the oldest day's sensor-log files go first, one
  day an hour, then old transcripts, and last health files older than the 14 newest stored days, until
  5 % (at most 16 MB) above the mark is free. Today's folder, the open session, the three newest days,
  the eight newest transcripts, system logs, GPS tracks, notes and everything under /system are never
  removed. The internal flash is left alone while a writable SD card takes the overflow; the card's
  free space is read once an hour. Each pass that removed something writes one line to the system log.
- The system logs under `/system/sys_logs` together use at most a quarter of the LittleFS partition.
  Their sizes were fixed and added up to 2.7 MB, more than the whole data partition of the 8 MB
  layouts. Each log now gets its share of the quarter: on the P4X-EYE 82 % of the old size, on the
  8 MB layouts about a sixth. A log above its new size is cut at its first write once the device has
  finished booting; nothing more is cut during boot than older firmware rotated.
- Most system logs are kept as two files, `<log>.1` (older) and `<log>`. When the current file
  reaches half the log's size it becomes `<log>.1` in one rename; before, 85 % of the log was copied
  under the filesystem lock at every rotation. The web Logging viewer shows both files as one log. On
  a device that offers its logs to a collector (`ENABLE_ESPNOW_SEND`), `events.log`, `errors.log` and
  `crash-history.log` stay one file as before.
- Error, event, I2C and command-audit lines are written in batches (within 2 s, or when 2 KB is
  pending) instead of one flash write per line. They are written at once before a restart, before
  deep and light sleep, and when a log is opened for reading. Login and crash-history lines are still
  written immediately. Up to 2 s of the batched lines are lost if the device loses power or crashes.
- The ESP-NOW and Logging web pages' own status polls no longer write `command-audit.log` lines or
  `[CMD]` console lines (11 commands per poll that nobody ran). Commands a user, an automation or
  another device runs are audited as before.
- A file received over ESP-NOW is refused when flash has less than the file plus the 100 KB reserve
  free (the sender sees "rejected by receiver"). A microphone recording to flash needs room for 5 s
  above the reserve and ends early when the room runs out. Recordings to the SD card are unchanged.
- P4X-EYE: an SD card put in after boot, or taken out and put back, is mounted on its own after 1 to
  2 s. `sdunmount` keeps it unmounted until `sdmount` or until the card is taken out. `sddiag` shows
  the state. Taking the card out posts the SD-unmounted event; a brief contact bounce does not. No
  mount starts while a recording, a video, an upload or a transcription uses the card.
- LittleFS lookahead raised from 128 to 320 bytes, so the allocator's window covers the whole volume
  on the 16 MB layouts (192 bytes more internal RAM). Applies to images built from a fresh build
  folder.
- The web server task runs on core 0 at priority 3 in both the HTTP and the HTTPS server (it used the
  IDF defaults: priority 5, any core), so a web request no longer competes with ESP-NOW, microphone
  capture and speech recognition at their priority. Handler CPU time still runs before the main
  loop, which is priority 1 on the same core. Not yet measured on a device.
- Browsing the bonded device's files in the web UI no longer blocks the web server while the peer
  answers. `/api/bond/fs/list`, `/stat` and `/get` start the request and return
  `{"success":true,"pending":true,"id":N}`; the page asks the same route with `?id=N` until the
  answer is there (every 250 ms, up to about 7 s). Before, each of these requests could hold every
  other web request for up to 6 s. The page also retries for up to 7 s when the peer answers `busy`,
  and a folder the user has already left is no longer requested. A reply that arrived before the
  request had finished sending is no longer dropped. ESP-NOW frames are unchanged. Host-tested, not
  yet run on a bonded pair.
- `memreport` and `memreport json` print the same numbers from one reading of the heaps. The JSON
  form gains `dram.allocatorMeta`, `heapCaps.internalFragPct`, `heapCaps.spiramFree`,
  `heapCaps.spiramLargest` and a `sections` object; existing keys keep their meaning. The text
  report's heading says "MEMORY REPORT" when run as a command and "BOOT MEMORY REPORT" only at boot,
  and its summary lines are laid out one number per row. The OLED Memory page no longer walks the
  heap for two numbers it never showed.
- The C6 companion's console mirror is off by default and no longer started at boot, which returns
  about 6 KB of the P4's internal memory. It starts by itself when a companion fault is seen (an
  outage, a failed start or recovery, a boot attempt that failed, a restart made for the companion)
  and stops once the companion has been healthy for 10 minutes. `c6console on` keeps it on all the
  time, as before; `c6console off` returns to the automatic behaviour. The C6's messages from the
  moment it fails, before the P4 has noticed, are not captured unless the mirror was already on. A
  device whose saved settings hold `c6ConsoleMirror: true` (builds from 2026-11-19 stored the old
  default) keeps the mirror on until `c6console off` is run once. `c6status` shows why the mirror is
  on or off (`console_mirror_reason` in `c6status json`). Host-tested; not yet run on hardware.
- The phrase leveler for speech-to-text is off by default (it raised word errors in steady hiss on
  the Citrinet bench). It has a saved setting and an admin command now: `sttphraselevel [0|1]`.
  Devices run with it off after the update, because nothing was saved before.
- `versions` shows the mesh format as `custom ESP-NOW v1` (was `ESPNOW V1 (1.0)`); the `espnow` value
  in `versions json` and `status json` changes with it. The frame version byte is unchanged.
- HTTPS for the web interface, the bonded pair and the assistant (LLM) are off in the shared build
  defaults. A build from a board's defaults has none of them; the guided setup
  (`python3 tools/build_config.py new`) offers each, starting at off. The saved configurations keep
  what they had: the QT Py and XIAO ones now write those switches themselves, and all thirteen
  resolve to the same features as before. A device built from bare board defaults and rebuilt after
  this change serves plain HTTP and has no bond commands and no assistant. A saved configuration of
  your own from before 2026-11-20 that does not name these switches loses the three features in the
  same way, without a message: add them to its `features` (for example
  `python3 tools/build_config.py edit <name> --set ENABLE_HTTPS=1`) or switch them on in the guided
  setup.
- The handheld deployment for the ESP32-P4X-EYE contains the microSD card and local speech-to-text
  (Citrinet-384, speaker labels). Its image has not been built or run on hardware with this
  selection yet.
- Memory on the P4X-EYE builds (portable and home node): 128 bytes more internal static RAM and about
  2.2 KB more PSRAM for this set of changes; the LittleFS lookahead above adds 192 bytes of internal
  heap. With the C6 console mirror off, about 6 KB of internal RAM comes back.
- G2 stock widget chart: always the glasses' full 185-point window, newest point at the right edge
  so the line scrolls left (the glasses place points at a fixed step, so 60 points filled only the
  left third). The history takes one point per chart step on its own clock, whatever the send
  cadence, instead of one per sample: new setting `g2StockStepSec` and command
  `g2 stats step 10|20|60` (admin, saved; default 20 s; the window is 185 steps: about 31 min,
  1 h 2 min or 3 h 5 min; other values are refused; a change drops the history, restarts its grid
  and sends a full set; `g2 stats status` shows the step and window). A new point counts as a
  change, so the chart scrolls even when every shown value is steady (still at most one set per
  interval). The change and arrow are the change over the refresh interval, not over the last
  chart point. While `g2 stats feed` is on, sampling continues with
  the glasses disconnected, so a reconnect sends the whole window; only feed off or a reboot
  drops it. Until the window is full the left part is padded: new setting `g2StockPad` and command
  `g2 stats pad gap|flat` (admin, saved; default gap = NaN points, which the whitelist accepts only
  as that prefix; flat = the oldest point repeated; it also takes 0/1, which the settings editors'
  Gap/Flat choice sends). The page-open cadence is 10 s instead of 5 s
  (a set is 9 stocks of about 840 B, 4 fragments each). PSRAM for the sampler and feed grows from
  about 7.7 KB to about 15 KB; internal RAM unchanged. Host-tested; not yet seen on the lens.
- Wi-Fi wins over the mesh on a worker: joined to Wi-Fi on another channel than its master, the
  worker pauses the mesh and `espnowstatus` says so (for example "master on 6, me on 11 (joined to
  <ssid>)"); it resumes by itself when the Wi-Fi link ends. While a worker has a live, sealed session
  with its master, the automatic Wi-Fi retry waits; `openwifi` still scans.
- `espnowchannel auto` on a worker now means "the master's channel"; `espnowstatus` adds
  `masterChannel`, `follow`, `masterSilentMs`, `sweepFailures` and `nextSweepMs`.
- `phone status` shows the next try, the attempt count and what the last scan heard (` next=<s>s
  try=<k> heard=<n> phone=<n> path='<text>'`), and its JSON adds the optional `pathState`, `pathText`,
  `retryInS` and `attempt`; `blepeers` rows add `want= next= try= last=`. `llmgenerate json`,
  `llmretry`, `llmload` and `llmask json` add an optional `reason` when not ready or refused;
  `llmstatus` shows the HTTP request path; `relay status` shows path waits and same-path retries;
  `llmunload` keeps the HTTP default from being reselected automatically for the rest of the boot.
- R1 ring: a direct ring connect gives up at 25 s, before Bluedroid's own 30 s link timer
  (`RING_DIRECT_CONNECT_TIMEOUT_MS`, after faceclaw). Automatic ring reconnects back off as
  faceclaw's do: 2 s after a drop, then 2 s doubling up to 60 s after each failed attempt, counted
  from the failure, starting over after a successful connect (the reconnect scheduler's ring steps
  now match that hold; glasses keep 5/15/45/90/180 s; the phone's steps are under Fixed). Manual `openring` is never
  held, and the ring link still asks for no connection priority. The ring is also held by the glasses'
  own ring link; our direct link for Health forwarding is kept. Not yet run on hardware.
- G2: the half-connected repair reconnects a missing arm by its saved address with a 25 s direct
  connect, under Bluedroid's 30 s timer, instead of scanning (a connected arm does not advertise). It
  scans only when that side has no saved address, at about 30% duty (100/30 ms, 5 s), and then gives
  way to a ring or phone setup that is ready to run. A temple drop with HCI 0x02 is logged as a
  host/controller desync; the repair does not scan for that arm, it dials the saved address and backs
  off if the address is refused at once (busy). A connect our own 25 s bound ends is an ordinary miss:
  it does not retire the client or arm a stack recycle, and a 25 s dial to an absent temple does not
  count toward the repair's recycle streak. Not yet run on hardware.
- Radio stack logs are quiet unless their debug flag is on, for every user. ESP-Hosted's tags (`transport`,
  `H_SDIO_DRV`, `sdio_wrapper`, `H_API`, `RPC_WRAP`, `rpc_core`, `rpc_rsp`, `rpc_evt`, `rpc_utils`, `vhci_drv`,
  `os_wrapper_esp`, `esp_cli`, `esp_wifi_remote`), the C6 console mirror (`C6>`), Bluedroid's (`BT_APPL`,
  `BT_BTM`, `BT_HCI`, `BT_L2CAP`, `BT_GATT`, `BT_SMP`, `BT_BTC`), the on-chip controller's init (`BLE_INIT`,
  `BTDM_INIT`) and `BLE_COEX` print only errors by default; on the P4X-EYE they repeated every Hosted session
  start, station state change, connect, disconnect and companion RPC. `debugwifidriver 1` brings ESP-Hosted's
  tags and `C6>` back to their stock level, `debugbluetoothcore 1` Bluedroid's, the controller's, `BLE_COEX`
  and `C6>`, at once (`temp` too) and at boot; `debugverbose 1` both. A mask set whole (`log start flags=`,
  `systemlogflags`, the saved mask at `log start` and `log autostart`) takes effect on them at once too. A saved `esplog <tag> <level>` wins
  over the flags, a saved `esplog * <level>` takes the error default's place, and each companion
  reconnect sets the levels again (ESP-Hosted resets its RPC tags to warn for every session). The C6
  console now relays each line at the level the C6 printed it with and a crash report as errors (a panic,
  abort, assert, stack overflow, brownout, failed `ESP_ERROR_CHECK` with its file and expression, heap
  corruption, or a task watchdog's register dump), so the companion's errors and backtraces still show. The first Hosted session at boot starts before the
  settings load and stays quiet; `c6restart` shows a session's start lines. Host-tested; not yet run on
  hardware.
- ESP-NOW 1.0 forward compatibility (back-capture design, 2026-11-19). A device that only passes a routed
  frame on now refuses just the 1.0 neighbour-only message types (relay envelopes, heartbeats, route
  lists, topology, pairing and the bond numbers) and passes every other one, including types this firmware
  does not know, so frames added after 1.0 still cross a 1.0 relay; the device the frame is for still
  takes only what it accepts routed and counts the rest (`espnowmeshmetrics`, routed `policy=`). A bond master
  forwards its partner's battery and event frames byte for byte at their received length and keeps flag
  bits it does not know in readings, changing only the link byte and the forwarded bit, so what a later
  firmware adds to those frames reaches the mesh master (a frame too long for the path, or longer than
  one sealed frame, goes on as its whole 1.0 part, never cut inside a later field). In the forward-link
  frame (155) byte 7 is now the bond master's announcement number, which the master echoes: the bond
  master takes an answer only to its latest announcement (an older acceptance or refusal no longer
  overrides the newer answer, which could leave forwarding off for up to 10 minutes), and accepts also
  when the master takes fewer streams or sensors than were announced (a master on older firmware leaves
  out sensors it does not know). Numbers are reserved for
  back-capture, built after 1.0: message types 82-85 (file catch-up) and 156-158 (device outbox), 86 and
  159 kept free; session capability bits 8 `backlog_serve` and 9 `files_serve` are named (no 1.0 build
  sets them; `espnowsessions` shows them by name when a peer does); the outbox's fixed stream numbers
  (0-127 a sensor type, 0xF0 battery, 0xF1 events). Host-tested; not yet run on hardware.
- ESP-NOW answers (1.0 wire format, rule F3): every answer frame now starts with the number of the
  request it answers (32 bits) and one status byte from a shared table: 0 ok; 1-15 the same reason in
  every answer (busy, refused, unsupported, too_large, no_slot, bad_request, not_ready, io_error,
  not_found, timeout, cancelled); 16 and up a reason of that frame alone (`failed` for a command reply,
  `not_a_dir` for the file answers, `incomplete` and `crc_mismatch` for a file cancel). This covers the
  command reply (CMD_RESP, now 5 bytes before its text), each line of a remote command's output (STREAM),
  the file cancel (FILE_CANCEL, 5 bytes), the remote file answers (their status numbers change: busy 1,
  denied 2, not ready 7, I/O error 8, not found 9, not a directory 16) and the topology answers
  (TOPO_START, and TOPO_PEER, which grows to 47 bytes; one that is not ok records nothing, so a busy
  device is not shown as having no peers). Every frame, answers included, now goes under
  the sender's own fresh message number: an answer no longer reuses the request's, which had let a
  reply's acknowledgement mark an unrelated send of the answering device as delivered and could drop a
  file cancel as a duplicate. Command output and command replies are now checked for duplicates like
  every other frame (a resent frame is shown once). The sensor request (SENSOR_REQ) carries a 32-bit
  request number and grows to 20 bytes; the end-of-file frame's status byte is 0 for a complete file
  (it was 1); the capability summary's first byte is reserved (it was an unread version). A failed
  command reply now says why on the console (`Command FAILED (busy) from ...`). The web bond page's
  remote-file errors use the same words: `busy` and `refused` (they were `too_busy` and `perm_denied`). Devices on builds from
  before this change and after it do not exchange command replies, command output, file cancels, sensor
  requests or remote file answers, so the fleet is reflashed together, as the 1.0 full erase requires.
  Host-tested; not yet run on hardware.
- ESP-NOW 1.0 frame rules (a full-erase install: devices on builds from before this change do not talk
  to devices after it). Every frame layout is fixed, little-endian and checked byte by byte at build
  time; each message type has a minimum length, a shorter frame is dropped and counted (`espnowstats`:
  "RX Length Drops", `rxLengthDrops` in JSON, with `rxMustUnderstandDrops` and `rxUnknownMeshIdDrops`
  beside it), and a longer one is read up to the fields the receiver knows, so later releases can add
  fields at the end. Frames whose payload ends in text, data or a list (sensor reading parts, command
  replies, file data, peer and file lists, relayed frames, and text, stream, boot, command and user-sync
  frames) are fixed-header frames that never grow. Reserved bytes are sent as 0 and ignored. The group-signed (mesh broadcast) tag is
  16 bytes instead of 32: a signed broadcast (`espnowbroadcast`) carries up to 202 bytes (was 186), a
  frame through a relay 146 bytes of sealed payload (was 130), so a sensor reading can be up to 536
  bytes (was 472). A device's details (room, zone, tags) now reach a device that is only reachable
  through a relay: they travel as sealed pieces there, where before the relay refused them. A blank line
  of a remote command's output is no longer sent, so it no longer counts as a short frame on the
  receiver. Sensor masks are 32 bits everywhere (the forward-link frame and the bond status grew to hold them; `bondforwardsensors`
  takes a 32-bit value). Name fields in frames are 32 bytes. The ping of the glasses' ESP-NOW page now
  carries a full heartbeat, so the receiving device counts it as a heartbeat from the sender and
  records it as alive. A command's reply text no longer ends with a NUL byte on the wire. Host-tested
  (layouts, the receive table, the 16-byte tag, the routed budgets); not yet run on hardware.
- One device name (1.0 wire format, part B: names and mesh id). A device has one name, 1-31 bytes of
  letters, digits and `-` (not starting or ending with `-`, not `clear`/`all`/`json`/`none`, not an
  address), checked in one place (`System_DeviceName.h`). It is the ESP-NOW name, the Bluetooth name and
  the Wi-Fi hostname (the hostname was never set before), and `devicename [<name>|clear]` sets it in
  every build; `espnowsetname`, `blename` and the Bluetooth-only `bluetoothDeviceName` setting are gone,
  and the settings row moved from `espnow.deviceName` to `system.device.deviceName` (the old keys are not read: a
  1.0 board starts erased and gets its name from the setup wizard or `devicename`). Without a stored
  name Bluetooth and Wi-Fi use `HardwareOne-B2C3`, the last two bytes of the address (on a P4 board from
  the P4's own address, not the radio address of its C6); screens and text replies show it as
  `HardwareOne-B2C3 (default)`, and `bleinfo json`, `status json` (`/api/system`, with new top-level
  `deviceName`), its `connectivity.espnow` and `espnowdeviceinfo json` gain `deviceNameSet`, false for
  the fallback. `devicename` and the setup wizard warn when another device this one knows has
  the name (both are then shown by address); a name chosen in the setup wizard is the Wi-Fi hostname of
  the connection the wizard makes and reaches ESP-NOW at once, as one set with `devicename` does. The
  Bluetooth client roles (glasses, ring, phone central) use the name as their GAP name too, not the fixed
  "HardwareOne". Every frame that carries the name has a 32-byte field
  with the NUL always present (HEARTBEAT 32 -> 44 bytes, PAIR_BEACON 24 -> 36, PAIR_REQUEST/ACCEPT/REJECT
  28 -> 40, BOND_CAP_RESP's name 20 -> 32 bytes); a received name that breaks the rule is shown by address
  (`peer-B2C3` in the pairing list; `espnowpairrequest <name>` refuses a name two discovered devices
  share and asks for the MAC) instead of being cut or cleaned, and TOPO_PEER no longer sends the
  word "Unknown" for a peer without a name. Peer names given to the pair commands follow the same rule.
  The setup wizard asks the display label and the device name separately (the name is offered from the
  label). The Bluetooth scan response carries up to 29 bytes of the name.
- The mesh id in every ESP-NOW frame comes from the mesh key (KDF subkey 3, context `esp-mid1`) instead
  of CRC16 of the label: a mesh has none until its passphrase is set and then sends nothing, the id is
  never 0 (a receiver drops 0 and counts it, and no send path sends it), it is stored and kept when the
  passphrase is cleared, and `espnowsetpassphrase`, `espnowmeshes rename` and `espnowmeshes enable`
  refuse a change that would give one mesh another mesh's id on the device. Two meshes with one id in an
  edited settings file: the higher slot is off the air until a passphrase or label changes, with one WARN
  a boot; an ESP-NOW start or a settings reload no longer gives it the id back. A passphrase change now gives a new id (the reply says so).
  `espnowstats` counts frames dropped for an unknown mesh id with the last id and sender, and a paired
  device or key exchange sending another id is named in one WARN a minute. Neighbouring fleets that share
  a label but not a passphrase no longer pass each other's mesh gate, and the id no longer reveals the
  label.
- A bond partner whose firmware was built without bond mode (the P4X-EYE glasses build, for one) is no
  longer asked to bond. Its session's capability word says so; no BOND_REQUEST is sent to it (also not
  from a turn of the bond tick right as the session comes up, nor after a settings change), it is not
  shown online, and no handshake is started for it. The user is told once: `<name> was built without
  bond mode, so it cannot be a bond partner. Run 'bonddisconnect' here, or install a build with bond mode
  on it`; `bondstatus` shows it (`agreementReason` `no_bond_build` in JSON) and `bondconnect` to such a
  device is refused. A device answering a handshake trusts the word only after the first encrypted frame
  of the session arrives (a recorded SESSION_OPEN can be replayed); until then it only holds the request
  and does not set the partner online, but a bond that was online is not taken down either.
  A new session whose word has the bond bit (the partner was reflashed) asks again at once.
  `espnowsensorreq` is refused for a device whose build has no sensors (through `via`, for a bond master
  built without bond mode). `espnowsessions` lists each peer's capabilities; its JSON stays whole JSON with
  any number of sessions (those that do not fit the reply are counted in `more`). Host-tested; not yet run on hardware.
- ESP-NOW header flags have two classes (1.0 rule): bits 0xF000 are must-understand, and a frame with one
  this firmware does not know is dropped before it is acknowledged, remembered, authenticated or
  forwarded, and counted; every other unknown bit is ignored. 1.0 defines no must-understand bit. The
  flags nothing set or nothing read are removed: ENCRYPTED (0x0002), COMPRESS (0x0004), STREAM_BEGIN
  (0x0010), STREAM_END (0x0020), HANDSHAKE (0x0400) and PRIORITY_HIGH (0x0800); handshake frames carry
  only ACK_REQ now, and a remote command no longer sends the two empty STREAM frames before and after its
  output (the receiver never used them; an empty STREAM is now dropped as too short). Host-tested; not yet
  run on hardware.
- The ESP-NOW message history takes no memory until a peer has a message. It used to take about 791 KB
  of PSRAM at every ESP-NOW start (five peers' worth), and about 158 KB for each further peer. A peer's
  history is now 32 KB by default (16 KB received, 16 KB sent; 4 KB in all without PSRAM), kept in PSRAM
  only (in internal RAM only on boards without PSRAM, and only while 48 KB of 8-bit-capable internal RAM
  stays free; the classic ESP32's IRAM-only heap does not count). Records are
  packed, so how many messages a peer keeps depends on their length: about 270 forty-character messages
  per direction at the default (250 records of any length before), fewer long ones; the oldest whole
  messages make room. Records no longer carry a copy of the sender's name: readers show the peer's current
  name (the MAC text for a message whose sender was not proven, as before). File events in the history
  (file received, file failed, send failed) now show the paired peer's current name too, where they showed
  its MAC text. The on-device conversation views (OLED, glasses) show the newest messages when there are
  more than they hold; a received and a sent message of the same millisecond are ordered by message
  number; a fragment that arrives after more than 64 other messages of the same peer and direction starts
  a new row. The start line names the ring size in bytes when the cap lowers it below a whole KB. The
  history lines are new: the start line, one line per peer whose history is allocated, and the no memory,
  full and damaged lines at most once a minute instead of on every refused message. `text_rx` automations and their "Msg from" toast fire even when the history could not
  keep the message. A chunked history store keeps at most 255 pieces (51,000 bytes).
- `espnowsensorreq` takes words: the sensors as names from the one sensor table, comma separated
  (`tof,imu`, any case), `all`, or a mask as before (`0x6`, `6`; 1..0x7FF); the mode as
  `subscribe|sub|0`, `unsubscribe|unsub|1` or `oneshot|once|2`. A bad sensor, mask, mode, interval or
  lease is refused with an error that names the token (the sensor error lists the names).
- A device that takes sensor requests (`espnowacceptsensorcontrol on`) leases only the sensors it has
  running, the ones its sensor status lists: a subscribe or one-shot for a sensor it lacks (not in the
  build, or not started) leaves that sensor out, said once a minute ("Sensor request from hub: tof left
  out: this device does not have it running") and counted per sensor in `espnowsensorstatus`
  ("requested N times while not running here", JSON `requestsLeftOut`). Before, the lease was taken and
  the sensor streamed nothing. The same rule as the bond master applies to its partner.
- A bond worker sends its battery state and events to its bond master only, over the bond link as two
  new bond opcodes (180 BOND_POWER_STATUS, 182 BOND_EVENT_PUSH, the 152/132 payloads unchanged), and never
  to a mesh master, whatever master is named on it; it refuses sensor requests from a mesh master and
  sends no sensor status frame to one (`bondstatus` and `bondstatus json` count the refused requests:
  `sensorRequestsRefused`). Before, a bond worker that named a master sent its battery state
  and events there. `espnowsensorstatus` and `espnowbattery` say `bond_offline` while the partner is not
  connected. This reverses the earlier "battery state and events need no bond" for bond workers only.
- Wire (1.0 format, the fleet is reflashed together): one reserved flag bit and the reserved byte 7 of
  the reading header, byte 16 of the battery frame, and flag bit 4 and byte 7 of the event frame now mark
  a frame a bond master forwards for its partner; a frame whose bit and byte disagree is refused.
- `espnowmasterfingerprint` and `espnowbackupfingerprint` (admin) take `clear`, which names no
  master (or no backup master) on the device; before, the console could not empty them (an empty
  argument only shows the value). The reply says what that stops: with neither named the device
  takes no mesh time, sends its readings, battery state and events to no device and refuses sensor
  requests (a lease already running runs out). A value must be exactly 64 hexadecimal characters
  (the key `espnowidentity` shows on that master); anything else is refused with an error instead
  of being stored as a fingerprint that never matches. On the web settings page and in the OLED
  settings editor an emptied field is saved as `clear` (both reported a save and kept the old
  value); an empty value in a settings file also names none.
- ESP-NOW frame formats changed for the 1.0 format (a device with this firmware does not exchange
  sensor readings, sensor status or time with a device on an earlier build; install all devices
  together). Sensor readings (types 154, and 179 to a bond partner) have one 12-byte header with a
  counter, a boot tag, a part number and reserved bytes. Sensor status (151) is one frame with two
  masks, sent over the encrypted session to the device that receives the readings instead of as a
  signed broadcast, so it now also reaches a master through a relay. The sensor request (153) has
  two reserved bytes. Time (35) is a 16-byte frame over the encrypted session instead of a signed
  broadcast that relays passed on. Battery state (152, 24 bytes) and events (132, 128 bytes) are
  new. All of them are accepted only from a paired device over its session, and none needs a bond.
- One numbering of the sensor types. The capability and bond status masks used another bit order
  than the readings and requests (input, gesture, GPS, clock, presence and FM radio had different
  bits); every mask now uses the order of the readings. The bond page and the OLED bond screen take
  the bits from the firmware, and the capability lists name the input device "Input Device".
- Who keeps sensor readings follows the mesh role. A backup master now keeps the readings, battery
  state and events it is sent (it was treated like a worker) and still sends its own to the master
  until it takes over. A worker that is sent readings refuses them, counts them and says so once a
  minute; before, every device kept whatever a paired device sent it. A bond master keeps its bond
  partner's readings whatever its mesh role, as before. The memory for received readings (about
  15 KB, and 6 KB per sending device) is now taken only by a device that receives some, when the
  first one arrives, and no longer by every device that starts ESP-NOW.
- `espnowsensorstream <sensor> on` sends that sensor's readings to the master named on this device
  (`espnowmasterfingerprint`), which must be paired with it. Before, a stream switched on by hand
  went nowhere unless the master had asked for it first, and the command answered "streaming
  started" either way. The reply now says where the readings go ("OK: tof readings are sent to
  hub.") or why nothing is sent yet (no master named, the named master is not paired, no session
  with it yet, mesh mode off). A stream switched on by hand is no longer stopped when a request of
  the master for the same sensor runs out; a stream the master asked for still stops then, and
  `espnowsensorstream <sensor> on` for it makes it a stream switched on by hand (switching on a
  stream already switched on by hand, or off one that does not run, is an Error under the command
  reply contract). On the mesh master the command says that the master receives readings and sends
  none.
- A device that asked for readings is told why none come: without an encrypted session a reading is
  no longer kept back for later (the next one is newer), the session is started in the background
  with the usual back-off, and the drop is counted.
- MQTT publishes the state every 30 s by default instead of every 10 s. Devices that already saved
  their settings keep the interval they had; change it with `mqttpublishintervalms`.
- Command replies: a command that failed or was refused answers `Error: <reason>. <next action>.`
  and the executor reports it as failed on every interface. A reply counts as failed when it starts
  with `Error`/`ERROR`, `Usage:` or `Unknown command:` (`commandReplyIsFailure()` in
  `System_CommandReply.h`). Over Bluetooth the app gets only the text and applies the same three
  leads. More than 600 replies changed. What a script or an app has to expect:
  - Loose arguments are refused instead of guessed. A number has to be the whole token and in
    range: text that was read as 0 or as its leading digits, and a value that was clamped to the
    nearest limit, now answer `Error: Not a whole number. Give the value in digits, for example
    250.`, `Error: Not a number. Give the value in digits, for example 0.5.` (a value with a
    fraction) or the command's own range message. An on/off argument that is none of `on`/`off`,
    `1`/`0`, `true`/`false`, `enable`/`disable` answers `Error: Not an on/off value. Use on or
    off.` instead of being taken as off or as a status query. Most commands now also refuse
    unknown words and extra words that were ignored. Examples: `waypoint del Home` (used to delete waypoint 0),
    `wifiadd <ssid> <pass> abc`, `wifitxpower 99`, `lightsleep 99999`, `opencamera now`.
  - Failures that used to read as success are reported, for example `lightsleep` that did not
    sleep, `closewifi` whose radio stayed on, `automation run` held back by its condition or with
    steps that did not run, `automation trigger` while automations are switched off,
    `micdelete all` that left recordings behind, `espnowroomcmd` that reached no device, and
    `sdformat` without `confirm`.
  - JSON commands: when the reply cannot be built (out of memory, or larger than the reply buffer)
    `status`, `versions`, `devices`, `sensors`, `batterystatus`, `power`, `controls`, `banlist`,
    `c6status` and `mqttexternalsensors` with `json`, the `llm...` `json` reads and `cameraread`
    answer an `Error: ...` text instead of an `{"error":...}` object or a cut document, and
    `cameravideolist` without an SD card is an error. Test for the failure leads before parsing a
    reply as JSON. `espnowstatus json` before the first start of a boot answers
    `{"schema":1,"initialized":false}` instead of `{"schema":1,"ok":false,"error":...}`.
  - Reply shapes: `maplist json` adds `"truncated":true` when the device holds more than the 8
    maps listed; `images json` reports `usedBytes` and `totalBytes` as 64-bit values, so a card
    above 4 GB shows its real size.
  - Web API: `POST /api/cli` answers HTTP 400 for every failed reply and 403 for an admin or
    super-admin refusal, so the calls above that answered 200 now answer 400. `POST /api/cli/batch`
    still answers 200 with each reply in `results`. The new `failed` array holds the indexes into
    `results` of the commands the executor reported as failed. `POST /api/bond/exec` adds
    `"pending":true,"reqId":<n>` when the command was sent to the bonded device: `success` says
    only that the frame left, and the bonded device's answer arrives later under that request id.
  - Stopping, closing, unloading or disconnecting something that is not running, and starting,
    opening or loading something that is already running, answer an Error with the next step
    instead of a success, for example `closehttp` with no server: `Error: HTTP server is not
    running. Start it with 'openhttp'.` This covers the services' open/close and start/stop
    commands (Wi-Fi, HTTP, Bluetooth, sensors, camera, microphone, speech, MQTT, ESP-NOW, the SD
    card, maps, Edge Impulse, the glasses and the ring); `llmunload` and `llmstop` answer
    `{"ok":false,...}`. Saving `<x>enabled 0` for a stopped service stays a normal save. Removed
    because nothing read them: `espnowworker`, `espnowworkerstatusinterval`, `oledbootmode` and
    `oledthermalcolormode` with their settings. `ledstartupcolor` and `ledstartupcolor2` refuse an
    unknown colour name instead of saving it, and `oledthermalscale` refuses values below 1.0.
  `docs/APP_JSON_CONTRACT.md` carries the changed rows. Host-tested and built; not yet tested on
  hardware.
- Faster web file transfers. The file manager, maps upload and Edge Impulse model upload now send
  the file's bytes as they are instead of base64 form text, and every board's TCP window and send
  buffer go from 4 to 8 packets (11,520 bytes). The raw file download (`/api/files/read`) reads
  4 KB at a time instead of 512 bytes. Measured on the P4X-EYE with Bluetooth idle: file manager
  uploads to the SD card about 180 -> 650 KB/s, SD downloads about 330 -> 600 KB/s; a transfer uses
  about 3 KB more internal RAM. The form upload stays for the settings import. The model upload also no longer
  fails on models over about 100 KB in the browser. While Bluetooth is scanning (for example
  reconnecting to glasses), Wi-Fi transfers on the P4 run at about half speed; that is unchanged.
- OLED feedback is one shared message box. It replaces the animated status ribbon, the error boxes
  that the login, password, Settings editor and Health screens drew themselves, and the results
  shown in footers. A refused command shows the command's own reason (the admin gate as "Admin
  required"), an error stays at least eight seconds, up to twelve messages wait their turn,
  identical ones are shown once, and an open confirmation pauses them. Login, password change, User
  Manager, Settings editor, Quick Settings, Automations, ESP-NOW, File Browser, Bluetooth and Health
  use it; event banners use the same box (`docs/OLED_FEEDBACK.md`). Host-tested; not re-tested on
  hardware since it was merged with the other Unreleased work.
- OLED **System → CLI Output** is rebuilt as three states, Live, Paused and Reader, over a console
  history with stable record numbers: a paused selection stays on its record while output arrives,
  the Reader shows one whole record wrapped to the screen and keeps it after the ring has dropped
  it, and the status row counts arrivals and lost output (`docs/OLED_CLI_OUTPUT.md`). Host-tested at
  the 64, 88 and 128 pixel canvases; not re-tested on hardware since the merge.
- OLED lists keep every label inside its own field. A label that does not fit ends in `...`, and
  the selected row scrolls to show the whole text; cursors, markers, values and scrollbars keep
  fixed columns. Full file names, user names and automation names are shown instead of the first 12
  or 13 characters (`docs/OLED_LIST_TEXT.md`). Host-tested; not re-tested on hardware since the merge.
- OLED Health: all seven actions fit the P4X-EYE canvas and scroll inside the content area on
  smaller displays, and **Health → Graphs** draws heart rate, HRV, SpO2, temperature, battery and
  the three daily series with a scaled axis (`docs/OLED_HEALTH.md`). Host-tested; the graphs have
  not been checked against live ring data.
- `oledmode mic` and `oledmode microphone` open the microphone page.
- Build configurations: the guided setup is board first. `python3 tools/build_config.py new` asks
  for the board, then what it should do (a saved configuration of that board, listed by title, or the
  board's defaults), then lets you switch features on and off by plain name in eleven groups, and
  asks for the name at review. `configure` is the same command. On and off are the values the
  firmware will have for that board: the setup runs `System_BuildConfig.h` through the host C++
  preprocessor with the board's feature header, the layered SDK defaults and the choices
  (`tools/build_config_resolve.py`; on 12 built configurations it matched the real compiler on
  all 97 values compared). An item brings its prerequisites and says so, Bluetooth moves the SDK's
  Bluetooth stack with it, a change the header rejects is refused with the header's message, and a
  board default the header rejects (the bare Waveshare selection) can be repaired item by item. The
  plain names are in `tools/build_config_catalog.json`; the host test `build_config_catalog` fails
  when a switch or a board has none. Saved configurations may carry a `title` and a `summary`
  (shown by `list` and `show`, not build inputs), and `list configurations --board <id>` lists one
  board's. The evaluation does not know image size or what only Kconfig resolves: the build stays
  the final check.
- Saved configurations: fourteen bench, debugging and duplicate ones are removed and eleven remain,
  each a board and a job (`configurations/README.md` has the table, and what recreates each removed
  one). `xiao-no-bluetooth` was identical to `xiao-default`, which the README, the quick start and the
  watchdog-soak test now name. The three coverage selections (`xiao-no-network`, `xiao-no-web`,
  `qtpy-all-sensors`) and the Waveshare bring-up selection are `create` commands in
  `configurations/README.md` and `docs/WAVESHARE_P4_SUPPORT.md`; the tests that read removed files
  carry those choices themselves.
- Local STT (P4) input level: while a session runs, a software multiplier now levels the audio
  the speech detector and the recognizer hear. Every 0.1 s it moves at most x2 or x0.5 (between x1
  and x8) toward a -18 dBFS frame level; a window below the speech floor never raises it, and
  clipping halves it. It applies to the onboard mic while `sttautogain` is on, on top of the PDM gain
  chosen for the session, and to the glasses mic while the new `sttg2autogain` is on (default on):
  glasses audio, already past the glasses' own volume, starts at x1 and its session gain moves only
  when several sessions agree, like the onboard gain. `sttdetector` and `stt status` show the current
  `phraseGain` and the glasses gain. The raw recording (`sttraw`) now holds the levelled audio.
  Bench-checked on 9 November with the earlier detector and the 15x5 model; the Citrinet accuracy
  figures above were measured without it, and it has not yet been run with Citrinet and the 3.1
  onset. Host-tested.
- Local STT (P4) acoustic model: Citrinet-384 (2,000 h, the speech repository's Voice Model 3
  training data) replaces the QuartzNet 15x5 gen2-25397 as the default. It reads
  `/sd/STT Models/citrinet384-2000h.p4.stt` (22,700,240 bytes, SHA-256
  `3781e173c3595ebb3e2087c7a0a4dfc1b85219135c57c8335930f7bc0658a70a`; not published yet, built by the
  speech repository's `tools/stt_p4/package_citrinet.py` from its int8 export) and decodes
  `meeting.lm` through a new word-piece beam search (`stt/stt_lm_wordpiece.h`: LM weight 0.2, word
  bonus 0.75, tuned on held-out dev clips; the user vocabulary's hotwords as before); without the LM
  it decodes greedily (`HW1_STT_CITRINET_LM=0` builds it that way). Host replay of ten P4
  recordings: 40.6% word errors against 43.3% for the best 15x5 with the LM and 46.5% for
  gen2-25397 (Citrinet float; its int8 export costs 0.84 points on 600 dev clips).
  Build flags `ENABLE_STT_MODEL_CITRINET` (default 1) and `ENABLE_STT_MODEL_QUARTZNET` (default 0):
  one model per build, the other's runtime, front end and ESP-DL kernels are not compiled;
  a saved configuration that sets them the other way round builds the 15x5 instead (`ENABLE_STT_MODEL_15X5_GEN2` now
  applies to QuartzNet builds only and follows that choice on `p4x_eye`; the `p4-*` profiles no
  longer set it). Capture-time feature rows follow the model's front end (80 bands, 400-sample
  window). Image 5,722,672 bytes for `p4-glasses-test`. On a P4X-EYE at 1 ft with the LM and
  speaker labels on (16 Nov, a noisier take than the 15x5's own): 41.9% / 21.8% word errors on the
  two playlists against 49.1% / 33.3% for the 15x5 decode of the same recordings; 227-254 ms of
  processing per second of audio against 298-301 ms (acoustic model 180 against 276, LM decode
  20-46 against 16-17, front end 26 against 6); median caption latency 1.6-1.7 s against
  1.9-2.5 s; no overruns. Open: on the same recordings the device's int8 result is 2.2-3.6 points
  behind the Mac's float model.
- Local STT (P4) memory: Citrinet, `meeting.lm` and the speaker-label model run together (they
  needed 34.4 MB of the 33.0 MB PSRAM heap). The model file is packaged with what only a model
  build reads at its end (per-channel exponents, parameter shapes and names, test tensors) and the
  firmware returns that 1.32 MB once the session's model is built; ESP-DL keeps Citrinet's 150,338
  per-channel exponents as bytes (601 KB to 150 KB); the LM search works in the acoustic model's
  idle activation arena instead of allocating up to 0.67 MB per phrase; the speaker model asks for
  1.5 MiB of spare PSRAM after it instead of 3 MiB. PSRAM low point in the bench sessions
  1.44-1.46 MB (the 15x5's: 1.56 MB). The capture-time feature pool (0.78 MB, kept only while
  2 MiB stays free) does not load beside all three: features are computed at transcription
  time, about 20 ms per second of audio. `HW1_STT_SELFCHECK=1` builds run one fixed input through
  a fresh model on the whole image and through the session's model (trimmed image, byte exponents,
  arena zeroed and overwritten) and log whether the outputs are the same bytes: they are.
- Local STT (P4) speech detector: the level-robust phrase onset from the speech repository's
  version 3.1 replaces HardwareOne's own pre-emphasis judge. A phrase opens or stays open when
  either the raw level or the level of the pre-emphasised audio (x[n] - 0.97 x[n-1], matched to the
  room by an ambient gain re-learned on every idle frame, 150 %) passes its rule. The audio given
  to the recognizer is unchanged (measured with the 15x5 gen2-25397). `sttdecisionpre` and
  `sttg2decisionpre` keep their meaning and default (97), now 0-100, but the detector behind 97 is
  new: recordings and A/B results made with the earlier judge are not reproduced by
  `sttdecisionpre 97`; they need the previous image. 0 is the raw level only, the detector before
  12 November 2026, bit for bit. Speech repository host replay with this model and `meeting.lm`:
  1,568 -> 1,103 word errors over 2,614 words against raw only, 1,127 for the earlier judge; the
  cost is more room noise inside phrases and about 2-3x more audio to the recognizer. New opt-in
  noise controls, off by default (a noisy-room mode that gives back far speech): `sttdecisionmod`
  (modulation gate, 0 or 101-1000) and `sttdecisionhold` (raw-latch hold), and the `sttg2*` pair for
  the glasses. With the onset on, `noiseRms`, `thresholdRms` and `peakRms` in `stt status` are
  square roots of the detector's energies; `stt status`, `sttdetector` and the `sttraw` sidecar now
  name the detector (`"detector":"v3.1"`) and its gain and noise controls, and `stt_raw_replay`
  takes `--decision-gain`, `--decision-mod` and `--decision-hold`. Build flag
  `ENABLE_STT_LEVEL_ROBUST_ONSET 0` runs every session
  on the raw level only and leaves the saved settings alone. The segmenter, with the detector state,
  now lives in PSRAM per session, which leaves more of the `stt` task's stack free than before
  (low point 4,456 bytes against 3,192 on the bench). Host-tested (the speech repository's segmenter
  decision and boundary tests ported, the onset through the continuous broker) and run on the bench
  P4X-EYE on 16 November (14 sessions plus two at 1 ft: 0 audio overruns, decode queue at most 1).
- Command names have one form: lower-case letters and digits. The 22 camelCase `mqtt*` commands and
  `httpAutoStart` / `httpsEnabled` are now `mqtthost`, `mqttpublishgps`, `httpautostart`,
  `httpsenabled` and so on. Command lookup ignores case, so the earlier spelling still runs; help,
  usage text and the documents show the new one. `validate-conditions`, `g2ai-noask`,
  `g2ai-direct` and `c6_console` are now `validateconditions`, `g2ainoask`, `g2aidirect` and
  `c6console`; the old names are removed (see Removed). Setting keys in saved settings and in JSON
  are unchanged. Sub-command families keep their spaces (`phone pair new`, `ring panel feed`).

- Command arguments: a number must be a whole decimal number inside its range. `abc` used to be read
  as 0 and `12x` as 12; the command now answers "Error: Not a whole number". `i2crecover` and
  `matrixaddress` still take a hex address. On/off arguments take on/true/1/enable and
  off/false/0/disable in any letter case everywhere, and the commands that read a flag as a number
  (`webconsole`, `wifiautoreconnect`, the I2C bus enables, `ledstartupenabled` and others) refuse
  other text instead of treating any non-zero number as on.
- Command failures say why: a failing command answers `Error: <reason>` instead of a bare `ERROR`, so
  the OLED, the glasses, MQTT and the UART link, which show only the reply, show the reason. Live
  output lines that began `ERROR: ` now begin `Error: `; scripts that match the upper-case form need
  to match either.
- Memory: recurring paths make fewer short-lived blocks in internal RAM, the scarce kind (findings
  of the 2026-11-14 sweep). Replies, log lines, permission answers and the auth log are the same
  byte for byte. Host-tested and compiled for every board (Edge Impulse, which no saved configuration
  enables, is host-tested only); not yet measured on hardware.
  - A web request reads its session cookie once instead of up to three times. The warning "Failed
    to get Cookie header for URI" and the auth debug cookie lines now appear once per request.
  - A request that is not a security event is let go before it is turned into text for the auth log.
  - A command is redacted for the `debugcmdflow` trace only while that trace is on, and a command
    result (up to 4 KB) is no longer copied for it when it is off.
  - A file permission check reads its rules, the scope and the file name in place; it made 4 to 6
    text copies, twice per check.
  - Polled JSON replies (the LLM poll, Bluetooth status, the sessions list, map waypoints, Edge
    Impulse detection, the transcription panel, `srstatus`, the mesh peer state) are written into
    one measured PSRAM block, not an internal String regrown 31 characters at a time. When memory
    runs out they send an empty body, where they could send a cut-off document.
  - The transcription, notes, `stt`, OLED camera and ESP-NOW identity JSON documents are made in
    PSRAM.
  - The OLED camera preview's software JPEG decoder takes its workspace, its copy of the frame and
    the pixels from PSRAM first. With the diagnostic PSRAM bypass on, the pixels now stay in
    internal RAM, as the bypass asks.
  - `/api/cli/logs` (every 500 ms while the CLI page is open) and the MQTT state publish keep one
    PSRAM reply buffer (8 KB and 16 KB) instead of making it on every call; the MQTT one is released
    when MQTT stops.
  - Serial and system-log lines up to 320 bytes are written from the log task's own buffer, without
    the heap block printf made for every line over 64 bytes.
- Memory, continued: the log line path, the guarded file calls, command redaction and the glasses
  Terminal make fewer internal-RAM blocks (step 3 of the 2026-11-14 sweep). Audit text, log file
  bytes, the paths checked and opened, permission answers and Terminal results are the same; the
  redactor, path normalisation and capped log writes were compared with the earlier code over
  thousands of generated inputs. Host-tested and compiled for every board; not yet measured on
  hardware.
  - A guarded file call cleans up its path once, where it did it three times: 1 temporary block
    for a path of 14 or more characters instead of 4.
  - An error, event or event-stream line is written to its capped log from a kept PSRAM buffer:
    4 temporary blocks per line instead of 9, and the command audit line no longer copies its text.
  - Redacting a command for the audit log splits it into words once instead of once per rule: a
    20-character command makes 2 temporary blocks instead of 58, `status` none instead of 27.
  - A serial, UART-link or internal command moves its caller's identity into the command instead
    of copying it, and a serial command's result no longer copies the identity to clear one
    route.
  - The glasses Terminal view keeps one HTTP worker for the session instead of creating and
    deleting an 8 KB task for every host poll (every 500 ms on Wi-Fi). The worker's request, reply
    and credential are wiped after every request, as before. It leaves when the view closes, the
    configuration changes, after 60 s without a request, and before speech starts (a voice start
    waits up to 50 ms for it, so its 8 KB is free before the speech task is made). While the
    worker is kept, a start no longer needs a new PSRAM block, so it can be accepted where an
    out-of-memory state used to answer Busy.
- Code: the OTA handoff keys (`ap_pass`, `auth_token`), the OTA upload frame marker and its head
  length, and the HTTPS certificate and key paths each have one definition, used by the firmware,
  the recovery updater, the phone link and the web server alike (step 4 of the 2026-11-14 sweep). No
  behaviour change; keys, frames, paths and replies are byte-identical.
- Code: more values that were spelled in several places have one definition each (step 4 of the
  2026-11-14 sweep, second part): the eight `/system` state-file paths (settings, debug, users,
  pending users, per-user settings, boot anchors, automations, ESP-NOW devices), used by the
  owning modules, the file permission table, the boot checks, factory reset and the backup and
  restore tool; the phone-link enrolment and secret keys that factory reset clears; the
  `network.wifi` setting names the restore tool merges; and the sensor JSON keys a remote device
  sends over ESP-NOW and the controller reads back by name (GPS, IMU, ToF, FM radio, input). No
  behaviour change; paths, keys, permission rows, backups and replies are byte-identical. The
  command reference generator now resolves a path constant spliced into help text, so
  `docs/COMMAND_REFERENCE.md` is unchanged. Host-tested and built for six configurations; not run
  on hardware.
- Heap figures mean the same on every surface: free and lowest-since-boot are the internal
  byte-addressable heap. This changes four published values, with keys and layouts unchanged:
  the BLE system stream (`blestream system on`) `heap_free` and `heap_min`, about 25.8 KB lower on
  the classic ESP32; the peer free heap in ESP-NOW heartbeats and bond status, which the Bond page
  and the `BOND_PEER_HEAP` automation condition read (lower on the classic ESP32, so a saved
  threshold may need lowering; a peer on older firmware still reports the old figure); MQTT
  `heap_min`, which on boards with PSRAM used to include PSRAM and read megabytes above `heap_free`
  (Home Assistant's "Heap Min" steps down once at the update); and `heapBefore`, `heapAfter` and
  `heapDelta` of the task-create debug line.
- One fragmentation warning line (50 %) for `memsample` and the DEBUG_MEMORY task report;
  `memsample`'s "DRAM fragmentation" line printed above 30 %, which a healthy ESP32-S3 exceeds.
- The ESP-NOW and Logging web pages read JSON replies instead of matching command text. Refresh
  works for guests and non-admin users, the ESP-NOW channel card is filled on load and shows the
  applied channel, the bonded device is marked in the device list, and the network graph shows this
  device's MAC. New forms for this: `sensorlog status json` and (admin) `log status json`, both
  carried by `GET /api/logging/status`, and `nameValid` in `espnowdeviceinfo json`.
- Logging web page: when a status cannot be read (for example on a busy device), the card says
  "Not Available" and keeps its Start/Stop buttons instead of showing INACTIVE. The System Logging
  card shows NOT ROUTED with Stop when logging is started but not routed to the file.
- The OLED System Logging screen shows the same three states as `log status`: ACTIVE, NOT ROUTED,
  STOPPED.
- The web Files page shows the shared storage reading (at most 10 s old for internal storage)
  instead of walking LittleFS on every folder load (about 1.3 s on the P4X-EYE). A web upload, a
  file save, a new or removed folder and the delete commands mark the reading stale, so the page's
  reload after them is fresh. The SD card is still read on every load, and `files stats` on the
  CLI always reads fresh.
- The Bond page and migration replies read the station MAC from the driver once per boot (it was a
  round trip to the C6 on every request on the P4X-EYE).
- G2 lens: the **Peers** rows of the ESP-NOW app (main menu, Stats) and of Connect -> ESP-NOW, and
  the `g2network` text, show peers as up/paired, for example `Peers: 2/3 up`, by the status line's
  rule: every paired device except this one, up while it holds an encrypted session. They showed
  the registry size (one too many: it holds this device) or the number of peers with message
  history. The two peer lists (Apps -> ESP-NOW -> Peers, Connect -> ESP-NOW -> View Devices) no
  longer list this device. Host-tested; not yet run on hardware.
- G2 lens: the RTC row of the sensor list and the RTC page show local time (the timezone setting),
  as the OLED does; they showed UTC. Host-tested; not yet run on hardware.
- OLED Bluetooth -> G2 -> Status shows its own rows: state, each temple (`Left: up, batt 85%`,
  `Right: down`), the repair state and Nav Mode, and repaints while it is open when one of them
  changes. It printed the `g2status` line cut after 63 characters and repainted only when the
  glasses link as a whole came up or dropped. Host-tested; not yet run on hardware.
- OLED ESP-NOW: "Set Pretty Name" in a peer's Device Config is "Set Friendly Name".
- OLED ESP-NOW remote form: the Command field takes 128 characters (the keyboard's limit; it took
  64), so a command filled in from Device Config always fits it. `espnowremote` still refuses a
  line too long for one frame, with its reason. Host-tested; not yet run on hardware.
- MQTT / Home Assistant entities (object ids kept unless named new or removed; host-tested, not run
  with Home Assistant):
  - GPS Speed is declared in knots (`kn`, device class speed); the value always was knots but was
    labelled km/h. IMU Gyro X/Y/Z are rad/s (were labelled °/s; the driver reports rad/s).
  - Every sensor entity is unknown while its section is missing or not valid; GPS Latitude,
    Longitude, Altitude and Speed also while there is no fix (they showed 0).
  - Presence Ambient Temp reads `presence.ambient` (was `presence.ambient_temp`); Proximity and Color
    Red/Green/Blue read `apds.proximity` and `apds.r/g/b` (were `apds.color.*`), from the sensor's
    builder instead of single getters.
  - RTC DateTime is UTC with `Z` (`YYYY-MM-DDTHH:MM:SSZ`) from one reading, unknown when the reading
    is not valid or before 2020 (it was a time without zone from seven reads).
  - Input X/Y and Input Buttons (object ids `gamepad_x`, `gamepad_y`, `gamepad_buttons`) read the
    build's input reading under `input` (was `gamepad`); X/Y only on gamepad builds, Buttons on
    gamepad and encoder builds, with the same button bits as every other surface (they were the
    logical layout, "Input Buttons (logical)").
  - New: PSRAM Free (`system.psram_free`, boards with PSRAM), Input Position and Input Axis (ANO and
    GPIO encoder builds), and a peer's Last Seen (`system.last_seen`).
  - Removed from Home Assistant on connect (an empty retained config): Presence Object Temp (raw
    register counts shown as °C), a peer's Uptime (never had a value) and thermal entities (the mesh
    does not carry thermal), and the gamepad entities on encoder and touch builds.
  - The device block names the board (`BOARD_NAME`) as model and adds `sw_version` (the firmware); it
    said "ESP32-S3" on every board. Peers carry no model (it was "ESP32-S3"). An unnamed device is
    named by its fallback name (`HardwareOne-B2C3`, was "HardwareOne"), an unnamed peer `peer-B2C3`
    (was its 12-digit address).
- MQTT state document (`<base>/state`): new top-level `time` (UTC with `Z`, only while the clock is
  set), `deviceName` and `deviceNameSet`, and `system.psram_free`/`psram_total` on boards with PSRAM.
  Sensor sections are the sensors' own readings: `thermal` is published (`valid`, `connected`, `ts`,
  `min`, `avg`, `max`); `presence` has `ambient`, `presence`, `presenceDetected`, `motion`,
  `motionDetected`, `tempShock`, `tempShockDetected` (gone: `detected`, `presence_raw`, `motion_raw`,
  `ambient_temp`, `object_temp`); `gps.satellites` -> `gps.sats`; `apds.color.{r,g,b,c}` -> `apds.r/g/b/c`;
  `rtc.temperature` -> `rtc.temp`, and `rtc.datetime` ends in `Z`; `gamepad` -> `input`. Peer state
  documents are unchanged.
- Device name wording, with the two-byte fallback (see the device-name entry above): `devicename`
  without a name answers `Device name: HardwareOne-B2C3 (default). Set one with 'devicename <name>'.`
  (was "(not set)"); `bleinfo`, `espnowdeviceinfo`, the OLED ESP-NOW status and settings rows and the
  G2 network and status pages show `HardwareOne-B2C3 (default)` (were "(not set)", "(none)",
  "(unset)" or a fixed "HardwareOne"); `status` gains a `Device name:` line; the OLED Bluetooth page shows up to 15
  characters of the name (was 11), and for an unnamed device `Name: (default)` with the name on the
  next row; the OLED setup wizard's row shows `(default)`; the web Bluetooth page leaves the name box
  empty with the fallback as placeholder, so Save cannot store it by accident. The Bluetooth name,
  the hostname and ESP-NOW name fields carry no mark. Host-tested; not yet run on hardware.

### Removed
- One name per command: every command alias is removed. Removed name -> name to use: `bleread` ->
  `blestatus`, `wifiread` -> `wifistatus`, `httpread` -> `httpstatus`, `espnowread` ->
  `espnowstatus`, `oledstart` -> `openoled`, `oledstop` -> `closeoled`, `oledread` -> `oledstatus`,
  `srstart` -> `opensr`, `srstop` -> `closesr`, `sleep <ms>` -> `wait <ms>`, `debugespnow` ->
  `debugespnowcore`, `c6_console` -> `c6console`, `g2ai-noask` -> `g2ainoask`, `g2ai-direct` ->
  `g2aidirect`, `validate-conditions` -> `validateconditions`, `automationadd` -> `automation add`,
  `automationrun` -> `automation run`, `automationtrigger` -> `automation trigger`,
  `ring panel on` / `ring panel off` -> `ring panel feed on` / `ring panel feed off`. A saved
  automation, script or shortcut that still uses a removed name gets "Unknown command"
  (`ring panel on`/`off`: the `ring` usage text). Before updating, run `automationlist json` on the
  device and look for these names. Audit-log masking still covers `automationadd` and
  `validate-conditions` lines. `tools/command_registry.py audit` now fails on a handler registered
  under two names or a removed name registered again.
- Every per-feature "allowed" switch (owner decision 2026-11-21). A feature now has one saved
  switch, `<x>autostart` (start at boot); off means "not started", and `open<x>` (or the feature's
  own start command) is never refused because of a setting. Removed commands, with the switch that
  stays: `wifienabled`, `httpenabled`, `bleenabled`, `espnowenabled`, `mqttclientenabled`,
  `oledenabled`, `cameraenabled`, `micenabled`, `thermalenabled`, `tofenabled`, `imuenabled`,
  `gpsenabled`, `fmradioenabled`, `apdsenabled`, `rtcenabled`, `presenceenabled`, `inputenabled`,
  `srenabled`, `llmenabled` -> `<x>autostart`; `sensorlogenabled` -> `sensorlog autostart`;
  `systemlogenabled` -> `log autostart`; `eienable` -> `eiautostart` (loads the default model at
  boot; `eimodelload` / `eimodelunload` by hand); the saved `automationsEnabled` switch is gone and
  `automation system enable|disable` starts or stops the scheduler now without saving anything
  (`automationautostart` decides boot). `espnowautostart`, `oledautostart` and `eiautostart` now
  default to off, so a fresh board starts the same features as before. Saved Bluetooth peers
  (glasses, ring, phone) reconnect at boot only with `bleautostart` on. The setup wizard's
  Wi-Fi, ESP-NOW, MQTT and Local Display rows set start at boot; its separate "WiFi auto-connect"
  and "MQTT auto-start" rows are gone. Stale keys of the removed switches in a saved settings file
  are ignored. JSON: `/api/mqtt/status` drops `enabled`; the sensor status drops `eiEnabled`
  (`eiModelLoaded` stays); `connectivity.espnow.enabled` and `espnowmode json` `enabled` now
  report `espnowautostart`; `automation system ... json` `enabled` and `/api/automations`
  `systemEnabled` report whether the scheduler runs now; in `features json`, `enabled` is the
  start-at-boot switch on every row except `led` and `i2c`.

### Security
- Review fixes (host-tested; not checked on a device):
  - `/api/bond/fs/stat` (the bonded peer's storage figures) now needs an admin, like the peer
    file list and file pull.
  - `/espnow/` follows the user-data rule: accounts below admin read, create and upload there,
    and no longer overwrite, rename or delete (admins keep write and delete). `/espnow/received/`
    stays admin-only.
  - One password rule everywhere: changing, resetting and setting a password (`userchangepassword`,
    `userresetpassword`, `useradd`, the OLED change form, first-time setup) now refuse a password
    over 64 characters as adding a user and account requests already did; still 6 at least.
  - A wrong password at the serial console login now posts the `login_fail` event (user name and
    `serial`; never the password), as the web, Bluetooth and UART logins do, so automations and
    notifications see it.
  - Speech page (ESP-SR boards): the model folder list shows SD file names as text (they went into
    the page as markup), lists the folder through the file API instead of the non-existent `ls`
    command, and uploads to `/api/files/upload` (it posted to `/api/upload`, which does not exist,
    so model upload from the page never worked).
- ESP-NOW room and tag commands: `espnowroomcmd` and `espnowtagcmd` send a command together with an
  account name and password to every device in a room or with a tag, and room and tags are what each
  device says about itself. Any paired device that set its own room to `Kitchen` therefore got the
  password sent to room Kitchen. This device now keeps, per paired peer, the room and tags its admin
  accepted, and the two commands (also when they come in over MQTT as `room:` or `tag:`) go only by
  those. A room or tag a peer newly announces is pending: shown, not used, and reported once with
  `[EVENT][ESPNOW] <name> says it is in room 'Kitchen'; not used for room commands until accepted
  here: espnowgroupaccept <name>` (a peer that keeps changing is reported once a minute, with the
  number of changes in between). A room or tag a peer stops announcing is dropped at once, so a move
  from Garage to Kitchen is out of Garage immediately and pending for Kitchen. So that such a change
  is not missed, the metadata frames of several peers received at the same moment are all handled
  (one shared buffer kept only the last), a peer's registry record follows its metadata also when
  the metadata cache is full, and a device asks each paired peer for its metadata once when a
  session with it has come up. `espnowtagcmd` takes one tag and refuses a list. New admin commands:
  `espnowgroups [json] [name_or_mac]` lists what each peer announces, what is accepted and what is
  pending; `espnowgroupaccept [json] <name_or_mac|all>` accepts what is announced at that moment and
  says what it accepted; `espnowgroupdrop [json] <name_or_mac|all>` takes it back. The replies of
  the two group commands say how many devices were sent to and how many were skipped as pending.
  Unpairing, `espnowforget` and a new identity key for a peer's address clear what was accepted for
  it. `espnowdevices`, `espnowrooms`, `espnowfind`, the web peer metadata panel (with an Accept
  button), the web bond device list and the OLED and glasses device lists still show the announced
  room and mark it when it is not accepted; `espnowdevices json` and `/api/espnow/metadata` carry
  `pendingRoom` and `pendingTags` when something is pending, `espnowrooms json` has `accepted` per
  device, and both listings now leave out and count (`notShown`) what does not fit one reply
  (`espnowrooms json` was cut at 1 KB before). A name that two paired devices share is not used for
  a peer: lists and notices give the MAC address and the three commands refuse the name. The
  accepted room and tags are stored in the device registry (`acceptedRoom`, `acceptedTags`); after
  an update nothing is accepted yet, so run `espnowgroups` and `espnowgroupaccept` once on a device
  that sends room or tag commands. The registry now also records when a peer clears its room or
  tags. Host-tested; not yet tested on hardware.
- G2 glasses and R1 ring frames: one bounded protobuf reader for both parsers. A malformed frame whose
  declared length was near 2^64 passed the bounds check of the old skip and moved the read cursor
  backwards; it is now refused, as is a varint that overflows 64 bits. Well-formed frames are read as
  before.

- MQTT: with `mqttSubscribeExternal` on, a command sent to the device over MQTT, user name and
  password included, was stored as an external sensor reading and shown by `mqttexternalsensors`,
  which needs no admin, and on the MQTT page. The device's own command and response topics are no
  longer stored. A wildcard subscription can still deliver another device's command topic, and
  that is still stored. Host-tested; not yet tested on hardware.
- MQTT page: external sensor names and values, which whoever publishes to a subscribed topic
  chooses, were written into the page as markup. They are HTML-escaped now, as is the
  subscribed-topics line. Host-tested; not yet tested on hardware.
- Audit log: the redactor masked a forwarded command (`espnowremote`, `espnowroomcmd`,
  `espnowtagcmd`) by calling itself, so a crafted 2047-byte line of nested forwards could use tens of
  KB of stack on whichever task logged it (web, serial, Bluetooth, ESP-NOW and MQTT receive, OLED,
  glasses, automations). Nested forwards are now redacted in a loop: the audit text is unchanged at
  every depth (compared with the old code over 7125 generated lines) and the stack no longer grows
  with nesting. Host-tested; not yet tested on hardware.
- Bond mode: bond requests (heartbeat, settings, schema, manifest, status, capability, sensor
  streaming) were accepted from any paired device, not only the bond partner. Another paired device
  could keep the partner looking online, reset the sync, read the settings and schema, or switch
  sensor streaming. They are accepted only from the configured partner now. Host-tested, and
  checked on two boards (a P4X-EYE build with bond mode on, and a XIAO S3; 185508b3): the bond
  formed and synced (capabilities, a 61.9 kB manifest, settings, automation list), bond commands
  worked both ways, and with another partner configured on the P4 the XIAO's bond frames were
  dropped with one log line a minute ("12 more dropped") and none of its requests answered; with
  the right partner set again the bond re-formed.
- ESP-NOW receive path: a device without the mesh passphrase could make a device discard a peer's
  genuine encrypted frames (after acknowledging them) by sending forged frames with that peer's
  message numbers first, and could fill the peer tables with invented addresses so real peers got no
  slot. Duplicate detection is now keyed on what a frame proved, heartbeats must be signed or
  encrypted once a mesh key is set, and a slot is created only for a paired device or a frame that
  proves its sender. Host-tested; not yet tested on hardware.
- ESP-NOW pairing: a recorded pairing hello could be replayed, and each copy cost a flash write and
  a reply. An unchanged identity is no longer rewritten (at most one refresh an hour), and a hello
  from one device for one mesh is answered at most once a second. Host-tested; not yet tested on
  hardware.
- ESP-NOW remote commands: a user name or password longer than 31 bytes was cut to fit and the
  shortened name was checked, which could be another account's name. Such a command is refused and
  counts as a failed attempt. Host-tested; refused on the bench with a 36-byte name.
- ESP-NOW test commands that rewrite live topology state (`teststreams`, `testconcurrent`,
  `testcleanup`) and `espnowhbmode` now need an admin account.
### Docs
- USERGUIDE: removed command names dropped from the command lists; notes on SD auto-mount, system log
  generations and batching, capture retention, roles coming only from users.json, `userdelete`
  disabling automations, the sensor enable gate and automatic restart, saved ESP-SR tuning and the
  two new notification toasts. COMPATIBILITY: the new settings keys, the role and system-log upgrade
  notes, the removed aliases and the `custom ESP-NOW v1` name. APP_JSON_CONTRACT: the `memreport`
  keys, a `c6status` row, the `espnow` version string, and `blestatus` / `wifistatus` without
  aliases. P4X_EYE_PERIPHERALS: a card put back is mounted on its own.
- Release gate, tracked-tree hygiene: the `git grep` in `RELEASING.md` could never come back empty,
  because the firmware and the tools use example and SoftAP addresses on purpose. It is now the host
  suite `tree_hygiene_gate`, which fails on an account home path or a `192.168.x` address outside a
  short list of allowed ranges. It found one home subnet quoted in the readiness appendix; replaced
  with a placeholder.
- Deployment builds: the three `updater/dependencies.lock*` files still recorded ESP-IDF 5.5.1, so
  building any OTA deployment under 5.5.5 rewrote a tracked file and `tools/build_deployment.sh`
  refused the next one ("the tree has uncommitted changes"). They now record 5.5.5, and the host
  suite `managed_components_stamp` checks that they match the main project's lock.
- Host suite `esp_hosted_mempool` compiles on macOS again (fortified `memset` is turned off for the
  host build of the ESP-Hosted pool); `RELEASING.md` names the option that includes it in the gate.
- `CONTRIBUTING.md` states the code rules the cleanup applied, each kept by a host test: acronyms in
  code names are written as words (`code_name_spelling`), the logging routes (`logging_routes`), one
  declaration of a shared name in its header (`extern_declarations`), each feature header owns its
  disabled branch and there is no central stub file (`disabled_feature_branches`), reserved identity
  and role names live in `System_User.h` (`identity_names`), reply words in `System_CommandReply.h`
  (`reply_wording`, `command_reply_contract`), and the shared text, number and MAC helpers
  (`shared_text_helpers`, `arg_parse_tests`).
- Source files that stood outside their family were renamed (for example `Bluetooth.cpp` is
  `BLE_Server.cpp`, `System_G2_Protocol.cpp` is `G2_Protocol.cpp`, `System_LLM_Model.h` is
  `System_LLMModel.h`), and `G2_Glasses.cpp` is split into a core and eleven part files. Patches made
  against the old names need the new paths; earlier changelog entries keep the names as written.
- The GitHub Actions "Host tests" workflow is removed: the host suite runs on the development
  machine and `RELEASING.md` step 2 is the gate. The issue templates stay.
- The user guide and `KNOWN_ISSUES.md` named a `wifidrop` command that does not exist; the command is
  `wifidisconnect`. In the code, each command handler is now named after the command it serves
  (`closewifi` is handled by `cmd_closewifi`, `wifidisconnect` by `cmd_wifidisconnect`), and the
  host test `command_handler_names` keeps it so.
- `README.md` is now a short overview and getting started that leads with the guided build setup
  (`python3 tools/build_config.py new`). The device roles, feature table, hardware tables, support
  matrix, speech-model install steps and build-system notes moved to `docs/README_DETAILS.md`; the
  other documents link there. The mesh protocol is named "custom ESP-NOW v1" (the feature table
  and the user guide said "ESP-NOW V3").

## [0.99.99.1] - 2026-11-08

Everything user-visible since v0.99.99.

### Added
- G2 Health panel feed: the glasses' stock Health panel can show the R1 ring's steps, calories,
  heart rate, SpO2 and sleep score, pushed by the device (`ring panel status|preview|send`,
  `ring panel feed on|off`, off by default; `ring panel history <minutes>`). See `docs/G2_HEALTH_PANEL.md`.
- STT raw recorder (`sttraw on|off|status`, admin, off by default): the next continuous session saves
  exactly what the speech detector receives to `/sd/STT Raw/`, and `stt_raw_replay` replays it on a host.
- Microphone and speech-detector tuning, applied at the next session: `pdmamplify` (PDM gain 1-15),
  `pdmhpf` (hardware high-pass), `sttspeechfloor`, `sttsilencefloor`, `sttnoisepercentile` (0-50),
  `sttdecisionpre` (pre-emphasis onset judge), separate `sttg2*` values for the G2 glasses' mic, and
  `sttdetector` to show what is in effect.
- Waveshare ESP32-P4 Touch LCD 5 board (`waveshare_p4_touch_lcd_5`, experimental): DSI display with
  GT911 single-touch navigation, landscape UI with right-side touch controls, onboard speaker, battery
  voltage sensing, SDMMC card slot, OV5647 camera through the shared CSI backend, ES7210 onboard
  microphone through the audio HAL, local transcription, glasses and phone links with display-side
  error messages, and a legacy-C6 upgrade path (`c6update`).
- Shared monochrome camera viewer on the local display (P4X-EYE and Waveshare).
- System log bounded and rotated: the debug-capture log rotates to `<path>.1` at 8 MB; size limit and
  rotation count are settings, as for the sensor logger.
- `status` labels USB and the later reset reasons instead of "Unknown".
- `otastatus` names the recovery updater in the factory slot ("Factory updater" line,
  `factoryUpdaterVersion` in `otastatus json`). The updater now has its own version (1.1.0, was a fixed
  1.0.0 on every build), so a release can require a newer one through the signed manifest's
  `minUpdaterVersion` (`HW1_MIN_UPDATER_VERSION` in `tools/build_deployment.sh`, which refuses a floor
  newer than the updater it builds); the manifest format is unchanged. Updaters built before this report
  `1.0.0+<suffix>` and cannot be told apart.
- `versions` (and `versions json`) lists the firmware version and every version a separately built
  part must match: recovery updater and OTA layout, the ESP-NOW format (shown as
  `mesh v4 on ESP-NOW v1 frames`) and the radio's ESP-NOW stack, BLE console channel, phone link and
  pipe, CM5 control protocol, the C6 companion's reported and expected versions, the local STT model,
  the ESP-NOW identity and peer file versions, the automations file and backup bundle formats
  (`automations_file`, `backup_format`) and the ESP-IDF and Arduino core. `status json` carries the
  same keys as `versions`, and `BUILD_INFO.md` gains a Versions table with the build-time half.
- Crash record captures the faulting task, stack-guard bounds and a RISC-V stack scan.
- Build and release tooling: `tools/vendor_arduino.sh` (a fresh clone vendors and patches arduino-esp32
  3.3.5 in one step), the OTA protocol host suite under the main ctest gate, and the pre-tag gate in
  `RELEASING.md`.
- `NOTICE.md` listing bundled third-party code and licences; `docs/COMPATIBILITY.md` (peer versions and
  what an update keeps).
- Heap-poisoning diagnostic build profile for memory-corruption hunts (bench use).
- Task-watchdog soak build (bench use): `tools/build_board.sh <board> [--config <name>] --wdt-soak`
  builds in its own `-wdt-soak` directory with a 20 s watchdog that panics, and subscribes the main
  loop; the commands and watch list are in `RELEASING.md`, "Soak builds". Ordinary builds are
  unchanged. `BUILD_INFO.md` now shows the watchdog panic and timeout, and a soak build's manifest
  gives the `--wdt-soak` command. Configuration names may not end in `-wdt-soak`.
- New `heap_low` event when internal RAM runs low, so automations and `events.log` can react
  (previously a console warning only).

### Changed
- Local speech-to-text on the P4 is automatic: the pre-emphasis onset judge is on by default
  (`sttdecisionpre 97`), and with `sttautogain 1` (default) STT opens the onboard mic with a 120 Hz
  high-pass and a gain that changes only when three speech sessions agree. On a P4X-EYE at
  about 1 ft, device captions went from 71% to 43-47% word errors and quiet speech is no longer missed.
- ESP32-P4 local STT always runs the published 15x5 model from the microSD card. The plain `p4x_eye`
  board and the handheld deployment build with local STT off unless the card is enabled.
- `g2_worn` event renamed `g2_plugin_alive`; the old name resolves as an alias so saved automations and
  notification rules keep firing.
- The C6 console-mirror command is `c6console` again (`c6_console` remains as an alias).
- Legacy companion compatibility is limited to explicit firmware updates (`c6update`).
- Glasses keep the saved mate when AUTO rediscovers one admitted arm.
- First-time setup refuses reserved owner names (`system`, `AuthBypass`, the bond admin) and passwords
  shorter than 6 characters.
- Bare `Usage:` replies and "Unknown feature." count as failed commands (no `OK:` stamp, non-success
  to the web client).
- BLE setup worker: the stuck-job report threshold is 360 s, above the longest legitimate run (a 300 s
  manual `ring scan`).
- Licence statement: README and the User Guide say PolyForm Noncommercial 1.0.0 (the User Guide had said
  MIT) and point at `NOTICE.md`.
- `automations.json` format version 2 is now checked on every read. A file from newer firmware (a
  higher `"version"`) is not loaded or run and is left unchanged; the console says so once, and
  `automation` commands, the web Automations page and its exports name the version instead of
  listing the file. A file with no version, or version 1, loads as before.
- Import from Backup refuses a bundle whose `formatVersion` is newer than 1 (or not a whole number)
  before staging anything, with a console line and a `400` reply that names both versions. A bundle
  without `formatVersion` is treated as format 1.

### Fixed
- ESP32-P4: occasional reboots (heap corruption or a VFS load fault) around speech sessions. The CPU
  clock switch now runs with the PSRAM speed-mode sync and memory quiesced.
- Local STT sessions no longer fail to start with `warm-up failed: Cancelled`.
- Saved `pdmamplify` and `pdmhpf` values now apply to STT after a reboot.
- Two crashes: the QuickNote worker's stack and Arduino's unlocked `NetworkEvents`.
- Three resident task stacks raised, as they ran with 312 to 700 B free: the command executor
  (`cmd_exec`) 8 to 10 KB, the log writer (`log_out`) 4 to 6 KB, the glasses owner (`g2_owner`) 6 to
  8 KB. All stay in internal RAM. This costs 4 KB of internal RAM on every board, and 2 KB more while
  glasses are connected; on the classic ESP32 boards (Feather ESP32 V2, QT Py ESP32) free internal
  RAM at boot is about 4 KB lower. On those boards the glasses start now needs 2 KB more free RAM,
  so free RAM after the glasses connect stays where it was.
- BLE setup worker retires a client after an OPEN timeout and bounds a stuck job.
- Phone pipe isolates CLOSE and DISCONNECT by peer address and keeps the first cause of a lost session.
- Ring: setup handles stay valid through a disconnect, discovery fails fast, the HCI reason is recorded.
- Arduino BLE client (local patch 2026-11-06): records the disconnect reason and releases connect
  semaphores on timeout.
- Waveshare: DSI scanout protected from CPU downclocking, DSI refresh interrupts kept active during
  flash writes, backlight dark until the wake frame settles, steady login popup, touch latency.
- ESP-NOW discover-then-accept pairing no longer ends half-paired when a control frame is lost: the
  request repeats every 1.5 s until answered (45 s limit), a repeated request gets the same answer
  without a second prompt (also after the discovery window closed under an open prompt), and a device
  that already paired the requester answers Accept. The timeout names the repair command and the
  display's pairing screen shows the request's state. Not yet tested on hardware (host model only).
- A short write on a nearly full filesystem no longer replaces the ESP-NOW identity (or a peer's
  identity file) with a truncated copy, which took the mesh offline until a bond-wiping
  `espnowregenidentity`; the old file is kept. `certgen` stages both the HTTPS key and certificate as
  checked temps before replacing either, so a failed save keeps the old matching pair and is reported
  instead of truncating them. Boot cleanup also removes
  leftover temps in `/system/espnow` and `/system/certs`. Host tests only.
- First-time setup "Import from Backup": the confirm prompt now shows the staged bundle's claimed
  hostname and board, the bytes received, the first 8 hex of their SHA-256 and whether its fingerprint
  matched this device, did not, or was missing (shown as unverified, never as this device; such a bundle
  is still restored with credentials, as before), on the serial line and the OLED prompt, still
  defaulting to No. The serial line also says what to compare the size and hash with; for a forced
  cross-device upload, whose body adds a `force` flag, it says they will not match the file. Discarding a staged bundle frees
  it before clearing the pending flag, and stopping the restore server discards only after the server
  has stopped. Host suite `migration_restore` covers both; not yet tested on hardware.
- Host suite: nine harnesses re-pinned after the Waveshare merge; the event-catalog structure test walks
  what git would commit; the continuous-STT suites run serially under ctest.
- Recovery OTA: the first `ota0-flash` in a fresh build directory no longer fails with
  `FileNotFoundError`; the pair audit now builds the partition table and blank otadata it reads.
  `OTA_DEVICE_SETUP.md` states that `idf.py erase-flash` is not refused and wipes the recovery
  updater, and gives the re-provisioning steps; the same warning is in `KNOWN_ISSUES.md`, and
  COMPATIBILITY and the user guide name the OTA re-provisioning steps after a full erase.
  Host suite `ota_pair_audit_depends`.
- Boot automations whose condition is false no longer leak their command strings on every boot.
- Glasses pages and connects refuse when memory is short instead of rebooting the device.
- The HT16K33 matrix brightness, rotation, square and panel settings can be saved from the web and
  display settings editors: their rows named `matrixbrightness`, `matrixrotation`, `matrixsquare` and
  `matrixpanel`, and no such commands existed. The four admin commands now save the value; the matrix
  picks it up on the next `matrix` command, as before (`matrix brightness|rotation|size|panel` still
  apply at once).
- `help llm` gives the model search order the code uses: internal `/system/llm` first, then `/sd/llm`.
- `tools/command_registry.py audit` exits 0 on a clean tree: the two `otaCommands[]` tables in opposite
  `#if HW1_OTA_LAYOUT` branches count as one table instead of nine duplicate commands. New
  `reference --check` fails when `docs/COMMAND_REFERENCE.md` is out of date; host suite
  `command_registry_gate` runs both, and the RELEASING gate names it.

### Docs
- `docs/COMMAND_REFERENCE.md` regenerated: it lacked `memdiag`, the four matrix setters and the
  microphone/STT tuning commands added since the last regeneration, and listed the OTA commands twice.
- The user guide's multi-hop section states one rule for pairing: the discover/request/accept exchange
  is single-hop (the code never relays `PAIR_*` frames), while key exchange and encrypted session setup
  between devices that share the mesh passphrase do travel through relays. It no longer also claims
  relays carry the initial pairing handshake.
- `KNOWN_ISSUES.md` lists that `openwifi` holds the shared command executor while it connects: up to
  about 150 s for the best-network hunt (the web "save and connect" button) and up to about 160 s for
  `--index`/`--saved-id` (three 35 s attempts, then the rejoin of the previous network), with the web
  caller timing out at 60 s. Deferred.
- Private network names, addresses and account paths replaced with placeholders throughout the tracked
  tree; the Arduino patch README names every patch in replay order and the stale variant note is gone;
  QUICKSTART and README make vendoring step 1; two P4X-EYE Bluetooth reliability investigations and the
  cross-board integration results recorded.
- The 0.99.98.4 known issue (P4X-EYE USB serial console stops answering in phone-client mode) is
  closed as a mode, not as a fix. 0.99.98.5 folded phone-client mode into client mode: `blemode` keeps
  `client` and `server` only and the phone pipe still runs, as a device on the shared client stack.
  The hang was not seen on the 2026-10-21 bench runs (the P4X-EYE driven over serial with the
  glasses, ring and phone linked) or the 2026-10-24 check (all four companion BLE links over
  serial), but those records do not say whether the HTTP server was up or how long the console was
  watched. The cause was never found.

## [0.99.99] - 2026-10-28

This release confines the firmware's own file access, cuts the fixed cost of every command, and changes the default power mode. Every file the firmware opens for itself is now limited to one folder and the unguarded file API is gone; a backup restore writes only the files a backup contains. Commands stop re-reading the user list for each permission check and file opens stop creating every parent folder first, which takes a plain `uptime` on the P4X-EYE from 107-280 ms to 61-66 ms. Adaptive replaces PowerSaver as the default power mode and every mode raises the clock for transcription, the camera and recording. I2C sensors report when they stop responding and when they come back, the R1 ring reconnects after a failed connect instead of blocking every Bluetooth connect until reboot, and the display's LLM Chat, WiFi, Web and Bluetooth screens match the glasses.

### Added
- A sensor that stops answering on I2C (three failed exchanges in a row) is reported as "<sensor> not responding" on the display, the web page, the glasses and the phone app, and as "<sensor> reconnected" when it answers again. Each outage is announced once however often the firmware retries, two sensors dropping together each get their own notice, and only a sensor that has answered since boot is announced, so a configured but unplugged sensor stays quiet at boot and its start failure is reported as before. They are two new events, `sensor_unresponsive` and `sensor_recovered` (subject: the sensor's name; detail: address, bus and, for the first, `nack` or `timeout`), so automations can react to them and the notification settings can mute them. The I2C log file and the automatic bus reset are unchanged. Host suite `i2c_health_events` drives the I2C manager's own health code into the notification text; not yet tested on hardware.
- LLM Chat on the display opens on the same home menu as the glasses' LLM app: Open chat, Ask (Mic / Keys), Ask (guided) when the model has guided questions, New chat, Re-run last when the source supports it, and Model: <name> (or Select Model), plus the low-context warning. Both screens build the list from `System_LLMHomeMenuCore.h`. The chat view reads a reply as the glasses do: the question, then the whole reply with its line breaks, opened at the first line; up/down scroll a line and left/right a screen, to the end of a 16 KB OpenClaw reply. "Waiting for reply..." shows until text arrives, the model picker lists "Unload model" first and marks the loaded model with `*`, and before the first question a model without a description card shows "No messages yet. Press A to ask." Host suites `llm_home_menu` and `oled_llm_reader`.
- `ENABLE_DEBUG_ALL_BY_DEFAULT` (off by default) builds an image on which a freshly set-up device starts with every debug flag and sub-flag on and the web console switch on, so the first boot already logs everything; the flags stay editable at runtime, only their default changes, and the boot banner names the switch. `configurations/p4-full-debug.json` builds such an image for the P4X-EYE. Not for release images.
- `tools/p4/serial_capture.py` records the USB console with host timestamps and opens the port without resetting the board unless asked (`--reset` captures from the ROM banner); `tools/p4/serial_first_time_setup.py` drives Basic first-time setup over the same console after an erase and flash, and never writes the credentials to its log.
- Host suites `ble_service_search` (the Bluetooth library's shipped service discovery run through the failing sequence), `oled_power_cpu_rows`, and two `migration_restore` cases (a foreign path refused, a map file restored).

### Changed
- Every command asked for the caller's role by reading and parsing the user list from flash: about 33 ms on the P4X-EYE, twice for admin-only commands, and the web and display gates did the same on their own schedules. The four verdicts an account can get from the roster (role, admin, super admin, legacy guest) are now computed from one read and kept per username in internal memory until the roster changes: add, approve, role change, ban or unban, delete, ESP-NOW user sync and first-time setup all invalidate the entries. Measured on the P4X-EYE: the first command after login 47 ms, every later one 57 us. A banned, unknown, malformed or unreadable account keeps the original fail-closed read path, and only the verdicts are stored, never the roster text or any hash.
- Opening a file for writing no longer creates every parent folder first. The file library's `create=true` open ran `mkdir()` on every parent on every call, two directory walks per one-line audit append, so each command stalled 95-230 ms after its handler had finished. The firmware now opens plainly (a write mode already creates a missing file) and retries with folder creation only when that fails. On the P4X-EYE a one-line append went from 115 ms to about 40 ms and `uptime` end to end from 107-280 ms to 61-66 ms; settings saves and every other file write take the same path.
- Adaptive is the default power mode and replaces PowerSaver, which it matches clock for clock: the CPU stays at the lowest clock (100 MHz on the P4X-EYE, 80 MHz on the S3 and classic ESP32) and rises to the maximum only while transcription, the camera or a recording is running. That boost applies in every mode. The clock policy runs on every build, including boards without a display, and blanking the screen and dropping the clock are separate ticks. `cpufreq` lasts until the policy next changes its target instead of being undone by the next wake. `power` and `power json` report the target clock and the busy workload (`targetMhz`, `boost`) and the web Power page shows them; `power json` is schema 2, `powerSaveSupported` became `displayPowerSave`. Host suite `power_save_tick` runs the clock policy and the panel tick from the production sources with and without a display (660 scenarios, including the millis() wrap, a mode change during a boost and a refused clock change that still moved the clock) and measures the worst-case `power json` against its 1 KB buffers. Flashed to the P4X-EYE on 2026-10-26; the battery checks have not been run.
- A command from the glasses, phone, web, serial, ESP-NOW or MQTT no longer lights the local display; it keeps the clock at the mode's in-use clock. Only local input, the display's own commands and on-device voice wake the screen, so transcription started from the glasses runs with the screen dark.
- Connect > Network on the display is now **WiFi**, with the glasses' rows in one scrolling list: Radio on/off (off asks first), Connect or Disconnect, Status, Scan Networks, Saved Networks, Add Network, Remove Network, Auto Start, and Settings; the separate WiFi Management screen is gone, the top line shows the network and signal, and WiFi Status adds the gateway, channel and MAC. The web server moved from the WiFi menu to **Web**, which opens whether or not the server runs: start or stop, Auto Start, HTTPS on builds with HTTPS, Status (address, sessions, failed logins) and Settings. **Bluetooth** opens while Bluetooth is off and leads with an on/off row (stopping asks first), adds the saved boot role and Auto Start as on the glasses, and G2 gains Reconnect and AutoReconnect while R1 gains Reconnect.
- Hardware no longer has its own Microphone row; the microphone is listed under Hardware > Sensors with the other sensors.
- The P4X-EYE build includes automations, which its board feature set had switched off. Add, list and delete were checked on the device.
- On the glasses, the LLM app's Model row shows the model's display name (for example "Model: openclaw", without `.bin`/`.gguf`) instead of the end of its path.
- The R1 ring's "service not found" path no longer runs a third service search just to list services for a debug message; that listing runs only with ring debug logging on, as the glasses' does.

### Fixed
- If the R1 ring left range while it was being set up, the connect could fail with "ring service not found" and then never let go: every later reconnect was skipped as "attempt already in flight" until the device was rebooted, and because all Bluetooth connects share one worker, the glasses could not reconnect either (seen on the P4X-EYE on 2026-10-25). The cause was in the Bluetooth library's service discovery: a search that timed out left its completion lock held, and the next search on that link waited for it with no time limit, which a link that has already gone never ends. Discovery now takes the lock before sending its request instead of waiting after it, and returns at once for a disconnected link (recorded as `docs/arduino-local-patches/arduino-local-patches-2026-10-25-ble-search-wait.patch`). Not yet tested on hardware.
- Transcription in PowerSaver ran at 100 MHz, about three times slower than speech, because transcription only stopped the clock from dropping and never raised it; in Performance mode a single glasses tap meant 400 MHz for ten minutes. The busy-work boost above replaces both behaviours.
- A headless build never left its full clock, because the idle downclock lived inside the display power-save tick that such builds do not run. A refused clock change no longer keeps the screen on, and a refused screen blank no longer keeps the clock up, since the two are separate ticks now.
- `log stop` could race the logging task: the task passed its check, lost the lock to the stop, and reopened an empty path, which the permission check refused. Stop now retires the file, the running flag and the path in one lock hold, and the task re-checks under the lock before reopening.
- LLM Chat on the display opened blank before the first question, kept only the newest 12 lines of the conversation so the start of a long answer could not be reached (the P4X-EYE screen now shows 9 lines instead of 4), and showed "Waiting for reply..." until a key was pressed, because the screen never marked itself changed while a reply, a model load or an unload was in flight; it now asks for the next frame while anything is in flight, as the Speech screen does. Its key hints and status lines ("New chat ready", load failures with their reason) had never been visible because the shared footer was drawn over them on every frame.
- The title bar names every display screen by the name it registered; LLM Chat and Change Password showed "Unknown".
- Power > Adjust CPU Power listed each mode as, for example, "Performance 400/100MHz", wider than the 128-pixel screen, so Performance and UltraSaver wrapped onto the next line. The rows now show the speeds without the unit ("Performance 400/100", active/idle) under the title "CPU (MHz)", and every row fits with the ESP32/S3 clocks and both P4 clock sets.
- On the 128x64 display, R1's AutoReconnect row, G2's last rows, two G2 status lines and Web's failed-login count were hidden under the footer; those lists now scroll under a status line.

### Security
- When the firmware reads or writes a file on its own behalf (settings, the user list, automations, logs, captures, ESP-NOW state, speech, language and vision models, certificates, maps) it now names the folder it may use, and the filesystem refuses any path outside it. Before, the system identity passed every permission check, so a mistake or a crafted file name anywhere in the firmware could reach any file, the user list included. Four accesses stay unconfined on purpose and say why in the code: the boot-time temp sweep, boot folder creation, factory reset and the battery log at the filesystem root. The settings and debug-flag writers now stage their temporaries under `/system` (they used the filesystem root, which the new scope refuses; the P4X-EYE check caught that before release).
- The unguarded file API is gone: every open, rename, remove and directory operation in the firmware passes the permission check. `fileview` and the glasses Files page read a file as the signed-in user, never as the system, and `eifile` classifies an image as the user who named it.
- `log start`, `sensorlog start` and their auto-start accept only a path inside the capture tree (`/logging_captures` or `/sd/logging_captures`) and refuse anything else before creating or opening a file. A saved log path outside the tree is no longer reopened at boot.
- Restoring a backup writes only the files a backup contains: the six state files, per-user settings, certificates and the map tree. A bundle naming any other path is refused by name and nothing is staged. Map files restore under a `/maps` scope and everything else under `/system`; the restore-only web server reads its certificates under the certificate scope. Checked on the P4X-EYE on 2026-10-28 (boot, logging start/stop, user add/delete, automations, settings saves, two idle minutes) with zero permission denials; host suites `gpslog_start`, `migration_restore`, `quicknote_store` and the file-write suites cover the refusals.

## [0.99.98.5] - 2026-10-24

### System logging options on the display

- Logging > System Logging on the display has a **Configure** screen, as
  Sensor Logging already did. **Tags** turns the `[CATEGORY]` prefix on log
  lines on or off for the next start. **Categories** lists the debug-message
  families with how many are on (for example `ESP-NOW 1/6`), and each family
  opens a list of its categories to switch on or off. **Path** shows the log
  file the next start writes to; it is read-only here.
- Category changes save the whole selection through `systemlogflags`, so the
  categories you didn't touch are kept and the change applies straight away.
  Tags use `logcategorytags`, which takes effect the next time logging starts.
- The settings page, `/api/debug/flags` and the display list now read each
  category's name from one shared column of the debug-flag table.
- On the web Logging page, System Logging > Configuration opens on the saved
  tags and categories instead of an empty grid with tags always ticked, and
  **Apply Configuration** now saves them (it used to only check the
  selection). Starting from the web therefore no longer replaces the saved
  categories or turns tags back on unless you changed them.
  `/api/logging/status` includes the saved options for admins.

### Readable JSON in every file viewer

- The display file browser offers **Pretty View** and **JSON View** for
  `.json` files, as the glasses Files page does: Pretty View indents the file
  one member per line, JSON View shows it as stored. A file longer than the
  viewer's line limit now ends with `[truncated]` instead of stopping silently.
- `fileview` re-indents JSON files by default and says so in its page header;
  add `raw`, before or after the page number, for the stored text.
- The web file viewer, glasses Files page, display browser and `fileview` now
  share one JSON re-indenter (`System_JsonPretty.h`). It formats as the text
  goes by, keeps no parsed copy in memory, and still lays out malformed or
  cut-off JSON. On the glasses, broken JSON is indented as far as it goes
  instead of a "Pretty parse failed" note; in the web viewer, empty `{}` and
  `[]` stay on one line and indentation stops growing after 16 levels.

### Release review and connected P4 check

- The XIAO default and OpenClaw saved profiles disable application Bluetooth
  and its SDK stack for image space. Both build with more than 1.5 MB free in
  their app partition; shared and board defaults are unchanged.
- `p4-phone-pipe` explicitly enables the camera. The 0.99.98.5 image built at
  6,019,808 bytes with 1,406,240 bytes free, and was flashed to the connected
  P4X-EYE's existing factory app partition only. Accounts, NVS and the
  filesystem were preserved. Serial confirmed the version and existing login,
  a successful camera frame, Wi-Fi, the glasses, ring and phone link, with all
  four companion BLE links active and no reported crash during the check.
  This was a bench check; speech accuracy, field endurance and relay traffic
  were not qualified by it.
- Review fixed the protocol-vector harness's callback-slab allocation, a
  race in the STT harness's publish-wake assertion, and stale icon baselines.
  Passphrase tests now account for the renamed `openphone` CLI guidance while
  keeping the frozen interoperability fixtures and their derived keys intact.
  Phone crypto/session vectors, 226 phone-peer tests, Terminal/browser/TLS
  checks and the corrected STT suite passed. The six recorded Arduino patches
  reconstructed all 87 changed dependency paths exactly.

### Speech: editable vocabulary, readable live text, ordered offline transcripts

Ported from the standalone `HardwareOne_Speech_To_Text` handoff of 21 October
2026 (docs/STT_VOCABULARY_AND_FORMATTING.md). Engine, model, LM, speaker
labels, storage rules and receipts are unchanged.

- `sttvocab list | add DISPLAY[|spoken] | remove <spoken> | reload`: a
  device-wide vocabulary in `STT Models/user_vocab.tsv` (card copy wins). Each
  entry is a decoder hotword and a display spelling; edits need an
  administrator, validate the whole list, go through the staged file writer and
  apply to the next phrase without a reload or reflash. The Transcription panel
  on the Sensors page has a Vocabulary section. The fixed `custom_words.txt`
  is no longer read; a card that still has one gets a one-time notice.
- Recognized text is shown with collapsed whitespace, capitalized *I* and its
  contractions, the vocabulary's spellings and a capital at the start of a
  paragraph (a speaker's turn on the lens and in the browser). The raw words
  are what receipts acknowledge and what the transcript saves. `transcription
  next` and `GET /api/transcription` return the copy as `display`; the draft is
  returned formatted.
- The browser live view groups phrases by speaker like the lens page
  (`Person 1:` paragraphs, `?:` while a label is pending) and shows the draft
  as a `~` line.
- The OLED live view combines confirmed phrases with the provisional draft
  for either microphone source. Previously it ignored that draft, so live
  speech from the glasses microphone could leave the OLED looking empty
  while the glasses showed the words correctly.
- Transcript headers gain `Boot:`, `Power-on:`, `Session:`, `Domain:` and
  `Title:` (first phrase, same rule as notes), so transcripts saved with no
  clock still list in order. `System_BootState` now keeps a power-on counter
  and an NVS ordering domain beside the boot counter.
- Host suites: new `stt_transcript_tests` and `stt_vocabulary`; extended
  local-LM, transcript writer, adapter, OLED, lens and web suites. Built green
  as `p4-glasses-test` (5,572,832 B, 25% headroom) and `xiao-no-bluetooth`
  (+6.5 KB). `xiao-default` no longer fits its partition on this tree (over by
  31 KB, of which about 6 KB is this change). Flashed to a P4X-EYE
  (app slot only) and it boots to a complete setup; glasses qualification is
  still pending.

Bench-tested on the P4X-EYE (`p4-phone-pipe-camera-off-test`, 2026-10-21): with the
glasses, the ring and the phone linked the device sits at 293.5 K of internal DRAM
used; `closeg2` returns 65.8 K, `closering` 13.5 K, `closephone` the link only;
`closeble` lands at 168.6 K — 1.3 K above a boot with Bluetooth disabled (167.3 K)
and 22 tasks — and stays there across five open/close cycles; every `openble`,
and a boot with `bleenabled 0` followed by `bleenabled 1` + `openble`, brought
all three peers back by themselves. Not yet exercised by hand: peers out of
range and back, the OLED/lens/web rows.

### Bluetooth lifecycle: one shared stack, open/close per device, memory returned on close

- The Bluetooth central stack (Bluedroid host, its controller link, the setup
  worker) has one owner, `BLE_CentralStack`. The glasses, the R1 ring and the
  phone pipe open on it independently: `closeg2` no longer drops the ring or
  the phone, `closephone` touches only the phone, `closering` only the ring.
  A soft disconnect (out of range, a timeout) powers nothing down.
- The verbs follow `openX`/`closeX` throughout. `openble`/`closeble` are the
  whole Bluetooth runtime, like `openwifi`/`closewifi`: `openble` brings the
  client stack up and the peers with auto-reconnect on come back by
  themselves; `closeble` closes every device and the app console and stops
  the host. The app console server is `openconsole`/`closeconsole`
  (previously `openble`/`closeble`). `openring`/`closering` replace
  `ring connect`/`ring disconnect`; `openphone`/`closephone` replace
  `phone start`/`phone stop`/`phone connect`/`phone disconnect`.
  `g2init`/`g2deinit` and the `closeg2 full` argument are gone: `closeg2` is
  the close. No aliases. The OLED Bluetooth menu, the lens Bluetooth rows and
  the web Bluetooth page use the new verbs; the Android app must follow.
- An explicit close returns memory. Measured on the P4 before this change,
  Bluetooth with four links held 126,220 B of internal DRAM, 82,728 B of it in
  eleven task stacks that never went away; `bleenabled 0` gave back 40 KB and
  left the Bluedroid host and six parked worker tasks resident. Now `closeg2`
  releases the glasses' page-swap, tap, notes, session and control workers
  and the per-temple GATT mirrors; `closering` the ring owner task;
  `closephone` the phone pipe task; `closeble` the setup worker and the host.
  Each worker exits cooperatively and is recreated on the next open; the lazy
  initialisers refuse while their device is closed. `blestatus` now says what
  the host is doing after an off (`Bluetooth: off` / `on, client stack up, no
  device open` / `fault (reboot required)`; JSON `host`).
- The saved `blemode` keeps `client` and `server` only; the phone-client mode
  folded into client (the pipe is a device on the shared stack). Stack
  recoveries (wedged host, stuck phone, companion reset) and the role switch
  to the console server use the stack owner's teardown and bring-up.
- The ring owner is woken through a static semaphore instead of a task
  notification, so a release can never notify a deleted task; the memory
  floors split into `blestack` (host + setup worker) and `g2client` (the
  glasses runtime).
- Reconnects open their device: with the stack up and a device closed, the
  reconnect scheduler's admission opens the glasses runtime, the ring owner or
  the phone pipe itself (boot, `openble` and the stack recoveries rely on
  this), so a boot with only the ring enabled opens only the ring. `blemode`
  stores the boot role only and changes nothing running; a failed
  `openconsole` puts the saved role back and brings the client stack back for
  the devices it closed. The OLED quick toggle follows the saved boot role
  (`openble` or `openconsole`; `closeble` either way). The lens and OLED phone
  menus have one Open/Close Phone row; the web Bluetooth page reads the new
  `host` field of `/api/ble/status` so a stack that is up with the glasses
  closed no longer shows as Off; `bluetoothMode`'s choices use the role words
  ("App console", "Glasses" / "Glasses+pipe"). `closering`/`closephone` on an
  already-closed device still stamp the user's intent, so auto-reconnect stays
  quiet until `openring`/`openphone`.
- The repo-wide internal-DRAM/PSRAM audit that motivated this (41 confirmed
  findings, the P4 measurements, what is left after the rework) is in
  `docs/MEMORY_PRESSURE_AUDIT_2026_10_21.md`.

### Internal DRAM to PSRAM: the audit's safe moves (tranche B)

- Static scratch that only task code touches now lives in PSRAM
  (`EXT_RAM_BSS_ATTR`): the G2 pages' row-label buffers, the Transcription
  render rows, the OLED power-mode labels, remote-settings module table and
  system-status render data, the CLI help/error reply buffers, the Wi-Fi
  saved-network presentation snapshots (no credentials by contract), the OLED
  map route scratch and the loaded-map record, and the phone pipe's DNS
  hostnames (the slot state stays internal and is claimed under the spinlock;
  the name is written after it).
- The phone GATT adapter's 16-slot callback queue (8.5 KB) keeps only one-byte
  slab indices and atomic ownership bytes internal; the 17 callback bodies are
  PSRAM slabs owned by the pipe, filled on the BTC task after the reservation.
- Heap that only tasks touch is PSRAM-first: the ESP-NOW inbound RX ring and
  broadcast ACK trackers (`isSelfMac` now copies its six bytes before its
  spinlock), the automation scheduler's due-cache, and the software JPEG
  decoder's workspace, which follows the caller's allocator like the pixels
  (the camera capture path now passes a PSRAM-first allocator).
- The hijack FSM queue keeps a pointer to its (literal) debug tag instead of a
  24-byte copy, and a no-op `__cxa_atexit` in `app_main`'s translation unit
  keeps newlib's atexit registry out of an image that never exits.
- Measured on a P4X-EYE (flashed and read over serial): internal `.bss`
  72,176 → 58,192 B (−13,984 B); after `closeble` 168,604 → 154,484 B used,
  still 22 tasks; the FeatherS3 image's `.bss` is 42,080 B after the moves.
  The heap moves (ESP-NOW, automations, JPEG scratch, FSM queue) count at
  runtime on the boards that run those features.

### Bluetooth library heap: slimmer semaphores, no app-id bitmap, dead objects gone (tranche C)

- The vendored BLE library's `FreeRTOS::Semaphore` is 8 bytes, down from 48:
  the debug name and owner Strings (read only by `toString()`, itself reached
  only from compiled-out verbose logs and failure lines) and the dead pthread
  branch are gone, and with them a heap String per take or wait on every
  GATTC/GAP dispatch. Its kernel object (a 92-byte internal queue) is made on
  the first take or wait instead of in the constructor; most per-attribute
  semaphores (remote reads, RSSI, descriptor reads, indications) are never
  taken, and a give before any take is exactly a give on the already-available
  semaphore the constructor used to leave behind. Call sites pass literals.
- Two semaphores nothing ever waited on are deleted: one per remote service
  (`m_semaphoreGetCharEvt`, referenced only inside a commented-out handler)
  and the advertising singleton's `m_semaphoreSetAdv`.
- The 4 KB GATTC app-id bitmap in internal `.bss` (`sReservedAppIds[1024]`)
  is a 64-entry table (128 bytes). Bluedroid registers at most four GATTC
  apps and the application keeps at most three retired clients, so a full
  table means a leak, not a load; the allocator then refuses as it did when
  the id space ran out, and `test_phone_sdk_lifetime` exercises the table.
- Ring scans pass `wantDuplicates=true` like the glasses scans, so the
  library frees each advertisement report after the callback instead of
  keeping one object per advertiser (about 330 bytes each) until the scan
  ends; the ring callback already stashes its own copy of the one match.
- Static: FeatherS3 internal `.bss` 42,368 → 38,088 B. Flash: the FeatherS3
  image's headroom grows from 41.3 KB to 74.4 KB as the Semaphore String code
  leaves 77 call sites.
- Not applied, recorded in the audit report: filtered GATT service discovery
  (BLE-01, touches the historically fragile connect path for about 3.8 KB), a
  native GATT server for the app console (BLE-10, large), and the P4
  ESP-Hosted task stacks (BLE-12, P4 only, overflow margins unmeasured under
  load).
- Measured on a P4X-EYE (flashed 2026-10-21 22:06, same serial drive as
  tranche A, right temple again silent): internal `.bss` 58,496 → 54,208 B;
  with the left temple, ring and phone linked 248,588 B used, where the
  tranche A image read 260,956 B (−12,368 B); `closephone` → 239,008 B
  (−9,580 B, as before); `closeble` → 151,304 B used, 22 tasks (tranche A:
  154,880); `openble` → all three back, 248,720 B, 32 tasks, no drift. The
  P4 image is 31.7 KB smaller.

### One lifecycle for the idle service workers (`ServiceWorker`)

- The three idle-retiring service tasks (`qnote`, `dictation_svc`,
  `cm5_presence`) no longer each hand-roll the create claim, the wake
  semaphore and the exit: `ServiceWorker` in System_TaskUtils.h holds that
  protocol once (one creator at a time, the wake made once and published
  under the module's spinlock before the task exists, the handle published
  under it, `give()` to the semaphore and never a task handle, `retireIf()`
  running the module's idle predicate and nulling the handle in the same
  critical section). Each module keeps its body, its name and stack, and its
  predicate. The new `service_worker` host suite runs the struct over a faked
  kernel and pins that the three users keep no lifecycle primitive of their
  own. The map renderer, the phone pipe task and the LLM worker keep their
  own exits: each has a different lock and a different exit ground.

### Idle workers leave: service tasks, the map renderer, the LLM worker, stale glasses clients (tranche A)

- The lazily created service workers `qnote` (5 KB), `dictation_svc` (5 KB,
  6 KB with local STT) and `cm5_presence` (2 KB) leave on their own after 60 s
  with nothing to do (`SERVICE_TASK_IDLE_RETIRE_MS`, System_TaskUtils.h) and
  give their stack and TCB back; the next request creates them again. The
  exit is the task's own: it re-checks its idle predicate and nulls its
  published handle in one critical section of the lock its creator checks,
  then deletes itself. Wakes go to a static binary semaphore each module
  keeps across workers, never to a task handle, so a wake given to a worker
  that is leaving waits for its successor. `qnote` never leaves past a note
  running or starting, a restamp or sweep due, or a boot note waiting for
  the clock, and a start claims its note before it brings the worker;
  `dictation_svc` never leaves with work pending and every publisher's wake
  brings a worker back; `cm5_presence` leaves only while the host's evidence
  is stale, and every new evidence re-creates it before waking it.
- The OLED map's render task (8 KB) comes with the map and leaves 10 s after
  the OLED left it (`ensureMapRenderTask`, `mapRenderTask`); the render
  semaphore outlives the task. A create the heap refuses is retried every
  2 s and the frame shows "Map: low memory" instead of a raster that will not
  update (before, a failed create was never retried and the map never
  appeared).
- The on-device LLM's generation worker (12 KB stack + TCB) is now a logged
  dynamic task created at model load and released when the model is unloaded
  (`llmReleaseWorker` from `llmUnload`: raised and woken under `gLLM.mutex`,
  the worker leaves from its own park, 500 ms fail-closed). `llmStartAsync`
  wakes the worker under the same mutex. The tokenizer's vocab pointer array,
  reachability scratch and presplit table, and the per-generation prompt
  copy and token array, are PSRAM-first (the raw-allocation ratchet drops
  from 10 to 6 sites).
- Glasses: a temple's stale `BLEClient` and its remote GATT mirror (about
  8 KB of internal heap per temple) are retired before every connect job's
  scan (`g2RetireStaleTempleClients`), not only when its own temple
  advertises again, so they go while the glasses are off or away instead of
  staying until the next successful connect. `connectTemple` keeps the late
  catch through the same helper.
- The phone pipe task (8 KB) leaves on its own 2 s after the pipe is idle on
  an up host (`closephone`: stopped, step Idle, GATT adapter idle with its
  app id released, no job, scan, forget, pair window or reset pending, no
  phone setup turn held); `openphone` makes a new one. `phoneLinkOpen`
  publishes `active` and then looks for the task under the same lock the
  exit nulls it under, so it finds the task or makes one. `bleStackDown`'s
  release of a still-parked task is unchanged.
- Host suites: `quicknote_service` gains the idle-exit scenario and pins the
  claim-then-ensure order; `dictation_local` splices the work predicate and
  pins the exit; `g2_client_lifecycle` pins the pre-scan retirement;
  `phone_runtime` gains the idle exit on an up host (held by an app id, a
  job, an active pipe or a phone turn); the tokenizer harness fakes the
  PSRAM-first calloc; `raw_allocation_inventory` ratchets to 6/6.
- Measured on a P4X-EYE (flashed 2026-10-21 21:37, driven over serial;
  the glasses' right temple again never advertised, as in the tranche B run):
  with the left temple, ring and phone linked 260,956 B used; `closephone` →
  251,376 B used ten seconds later (−9,580 B; the `phone_pipe` task is gone
  from the task list, 32 → 31 tasks) where the lifecycle rework measured
  −880 B (link only, task parked); `openphone` → pipe back and ready in
  7.6 s, 260,920 B used (no drift); `closeble` → 154,880 B used, 22 tasks
  (tranche B measured 154,484: run-to-run noise); `openble` → all three
  back, 261,148 B used, 32 tasks. The service-worker, map, LLM and
  glasses-away levers are not on this bench (no mic session, no OLED map or
  LLM on the P4, temples never out of range); they count on the boards and
  in the sessions that use them.

### Phone link v2: the app console inside the phone pipe, relay optional

- The phone pipe's inner protocol is version 2. Phones that speak only v1
  (the Android app up to 2.7.x) can no longer connect over the phone link;
  after three tries the device stops reconnecting and shows "phone app too
  old". `openconsole` keeps the direct app-console connection available.
- The app console runs as a third stream inside the pipe, beside the two
  relay streams, on the one phone link. It needs no `blesecret`: the link is
  paired once with a code the device makes. The console still needs `login`,
  even with `blerequireauth` off.
- New `phone pair new` (superadmin, on serial or the OLED only): makes a
  16-symbol pairing code, shows it once (one serial line, or the OLED code
  screen), and keeps pairing open for 3 minutes. The OLED has Bluetooth >
  Phone > New code and pair. A passphrase set with `phone secret` still
  works for the relay only.
- Relay forwarding is optional: the link and the console stay up when the
  phone has relay off or no destination, and the LLM HTTP source uses the
  phone only while it reports relay on. The relay never needs a login, and
  the 15-minute console idle logout never closes the link or the relay.
- `bleinfo`, `blestatus`, `/api/ble/status`, `status json` and the web
  Bluetooth page show a "Phone link" block: state, console, relay, streams
  and end reasons.
- `blemode` saves `client` or `server`; `glasses` is a client alias. The phone
  pipe is a device on the shared client stack, not a separate boot role.
- `bledisconnect` answers "App console session ended; the phone link stays
  and the console starts a new signed-out session".
- Fixes: a Bluetooth console session could be logged out at once by a race
  in the idle check (also behind the unexplained OTA logout of 2026-08-30);
  `help` sent its menu only to `outble` users, so apps got a bare "OK";
  switching from the app console back to the shared client stack left the R1
  ring disconnected.

### Bluetooth: the app console beside the glasses, ring and relay pipe

- In glasses mode on builds with the phone relay pipe, the app console now
  runs on the phone pipe's existing link. The glasses, the R1 ring, the pipe
  and the app console can all be connected at once, with no extra link and no
  advertising.
  - Only the authenticated phone pipe's link can use the console; the glasses'
    and ring's links are ignored.
  - The legacy GATT console attach requires its own Secure Channel
    (`blesecret`), and commands per write are smaller (the link's MTU is 244).
    The v2 console stream described above instead uses the phone link's
    encryption and a device-made pairing code.
  - The console session follows the pipe: when the pipe drops, the app signs
    in again on the next link.
  - The Android app needs a matching update to attach over the phone link;
    see docs/ANDROID_AGENT_PROMPT_CONSOLE_ON_PHONE_LINK.md.
- New `bleconsole on|off|status` (on by default) controls this.
- Secure Channel has a new REJECT reason `0x03` ("no channel"): the app runs
  the handshake again.
- The command request characteristic is write-only.
- Server mode (`openconsole`) provides a direct app connection that stops the
  glasses and the pipe.

### Bluetooth status: role, relay pipe and app console shown separately

- Every Bluetooth status surface (OLED, lens, web Bluetooth page and
  dashboard, `blestatus`, `phone status`, `status json`) shows three things in
  the same words:
  - the shared client stack or app-console server running now (and the saved
    boot role when it differs);
  - the relay pipe (for example "ready", "searching", "fail: not found");
  - the app console (for example "waiting for the phone link", "app signed
    in").

  Before, "phone connected" meant the pipe and could be mistaken for the app.
- A phone attempt that never connected keeps its reason ("phone not found",
  "BLE setup timed out") instead of reading "disconnected".
- `/api/ble/status` has a new `link` object, and its `phone` object is
  schema 2.
- `status json` `connectivity.bluetooth` gains the same keys; the existing
  keys are unchanged.
- The `phone-status` event carries the pipe phase (`p`) and reason (`r`)
  instead of the raw text.
- OLED, lens and web controls open and close the glasses, ring and phone
  independently on the client stack. `openconsole` selects the direct
  app-console server; `openble` starts the shared client stack.
- `blemode phone` and `blemode phone-client` are gone; use
  `blemode server|client`.
- Server mode keeps advertising while fewer than four apps are connected.
  Before, one connected (or stale) app made the device invisible until every
  app had gone.

### G2: the one-temple repair keeps trying

- When one temple drops, the repair tries 7 times over about 13 minutes, then
  once every 10 minutes for as long as one temple is up and you haven't
  disconnected.
  - Before, it restarted its 7-try cycle forever, and its give-up message never
    printed.
  - Putting the glasses back on restarts the quick tries. A lens gesture does
    too, at most once per 30 minutes.
  - `g2recover` restarts them at once.
- `g2status`, the `g2-status` event and `/api/ble/status` show the repair
  state (`repair=3/7`, `slow`, `held` or `none`).
- With `bleautoreconnect g2-glasses on`, the reconnect ladder now waits while
  one temple is up instead of scanning for it too.
- The repair's log line no longer prints the temple's address.

## [0.99.98.4] - 2026-10-15

Work-in-progress checkpoint of the Android BLE relay pipe and the P4X-EYE
companion work. It is not qualified on hardware, and the P4 has an open fault
in phone-client mode (see Known issue).

- Phone relay pipe (P4X-EYE): a new phone-client Bluetooth mode lets the
  device reach its relay through an enrolled Android phone over an encrypted,
  bonded BLE link. Enrollment uses numeric comparison, and unpairing removes
  only the phone's own bond. Saved configurations `p4-phone-only` and
  `p4-phone-pipe` select it. HTTP chat and Terminal try Wi-Fi first and fall
  back to the phone once, before any request byte is sent, and never replay a
  request.
- The pipe tolerates bursts of up to 13 phone notifications between polls,
  scans longer for the phone (30 ms of every 100 ms for up to 2 s), and caches
  up to 128 phone GATT entries.
- Boot joins Wi-Fi in the background, so setup no longer waits for the network
  hunt; network services start when the connection resolves.
- The ESP32-C6 companion reports how many BLE links it allows, and `c6status`
  shows `BLE links:`. This release added reporting; shared P4 admission was
  not yet implemented.
- ESP32-P4 panics no longer need flash: the panic handler, Arduino's panic
  wrap and the crash-record hook run from IRAM. A fault during a flash write
  previously left the board silent until a watchdog reset about ten minutes
  later.
- Local Arduino core changes are now fully recorded and checked by
  `verify_patches.sh`, including the 2026-08-30 removal of firmware download
  from a URL compiled into the image.

Known issue: on the P4X-EYE in phone-client mode, the USB serial console stops
responding a few seconds after the HTTP server starts. A watchdog then resets
the board about ten minutes later. The scheduler keeps running during the
silence. Under investigation. (Closed in 0.99.98.5, which folded phone-client mode into client
mode; not reproduced since, cause not found; see [Unreleased] > Docs.)

Verification: the `p4-phone-only` P4 build passes, and the phone pipe, GATT,
identity, runtime, forget and BLE coordinator host tests pass. The image was
flashed once to the P4X-EYE and shows the known issue. No other board was
rebuilt for this checkpoint.

## [0.99.98.3] - 2026-10-14

- Native G2 Terminal presents questions directly in the active conversation,
  avoiding the generic permission cue. Background, dismissed and replaced
  questions retain their exact identity and cannot accept stale replies.
- Short or silent recordings with no transcript return to the conversation
  instead of closing Terminal; an unanswered question is restored when needed.
- Host question activity recognizes deferred tool wrappers without displaying
  their internal JSON. Accepted answers appear as readable receipts, including
  bounded replay when reopening a conversation.
- The current computer host, relay, launcher and conversation skill now live in
  [HardwareOne G2 Terminal Bridge](https://github.com/CadenGithubB/HardwareOne_G2_Terminal_Bridge).
  Its first-party host replaces the Even Terminal dependency. The coordinated
  bridge release includes natural paragraph wrapping aligned to native display
  lines and refreshed Connect help. The legacy host files here are preserved
  as an integration snapshot, not the current installation source.

Verification: the firmware fixes match the previously sanitized, built and
flashed P4 source; both P4 profiles passed their builds and installed firmware
was checked by readback. The preserved host snapshot passes 24 tests. The
standalone bridge passes 121 tests plus independent native-layout comparisons;
the user confirmed the installed wrapping fix. This commit advances the source
release identity; it does not rebuild or reflash the already working device.

## [0.99.98.2] - 2026-10-13

Source checkpoint combining the reviewed 0.99.98 release with the transferred
G2/P4 work and the locally preserved P4X enclosure revisions through R26.

- Native Terminal suppresses internal answer envelopes for both the bare and
  namespaced OpenClaw `ask_user` tool names, including replayed tool events.
- Failed native STT questions discard previously decoded partial text. Normal
  continuous captions retain their completed segments after a failure.
- Host CTest registration includes Terminal projection and the optional pinned
  SDK DMA regression, and passes supported arguments to the Hey Even harness.
- Preserves enclosure revisions R22–R26, their STL sets, manufacturing checks
  and tooling. R26 restores continuous screw-well sleeves after R25's thin-band
  regression. Provenance paths are portable; geometry and STL bytes are retained.
- Native G2 Terminal can use the P4's local speech recognition and a local
  OpenClaw provider for Even Terminal 0.10.5. Adds Mingus session browsing,
  recent history, voice follow-ups, streamed replies/tool activity, exact-run
  interruption, and offered approval/question controls. A bounded Terminal
  API extends the existing HTTPS relay; Gateway credentials and paired
  approval identity remain on the host. The dedicated host launcher excludes
  Even account/cloud, update and tunnel paths. Build and hardware qualification
  status, native display limits and setup are tracked in
  `docs/G2_TERMINAL_WORK.md`. The glasses' own Terminal menu enters the same
  connection path; background status refreshes preserve its recording and
  transcript-confirmation screens. Host sends use the existing non-admin
  Gateway scopes; a preserving updater applies host fixes without reinstalling
  dependencies or replacing private setup. New session accepts the glasses'
  implicit single-agent selection and acknowledges creation before binding the
  conversation, preventing rejection or a cleared native session.
- P4's shared Wi-Fi TX pool aligns every block to the DMA/cache requirement,
  preventing SDIO invalid-argument failures with 128-byte PSRAM cache lines.
  The pinned Hosted override preserves PSRAM allocation and C6 recovery policy.
- The OpenClaw relay permits slow upstream replies within its existing total
  deadline and logs fixed failure categories without chat text or credentials.
- G2 Apps/LLM replies use a full-width paged reader. Tap/scroll navigates without
  losing the current page while text streams; double-tap returns to the menu.
  Fragmented text refresh fills six body lines per page instead of limiting
  ordinary text to about three; stale screen updates stop between writes.
  A plain hold opens microphone entry for a follow-up in the same conversation,
  with transcript review and Done before sending. Retained replies now have a
  shared 16 KiB bound; web, OLED and serial readers use bounded storage/output.
  Verification and physical gesture qualification are tracked in
  `docs/G2_LLM_READER_WORK.md`.
- Native G2 **Hey Even** can use the shared local STT broker and selected chat
  source, including OpenClaw, to display a spoken question and streamed answer
  in the glasses' built-in popup. Retains paired-user/connection authority,
  exact-turn cancellation, bounded single-question capture and the CM5 UART
  route. Native voice remains available when the independent custom-app
  renderer is silent. Local replies finish with their last text chunk and use
  packet sizes accepted by the glasses. No relay configuration or agent-policy
  changes are required.
  Build/host checks and pending hardware qualification are recorded in
  `docs/G2_EVENAI_LOCAL_WORK.md`.

Integration verification: 21 selected host suites passed, including both STT
trim policies and the DMA regression against ESP-IDF 5.5.5 source; 71 OpenClaw
client/relay/setup tests passed. Enclosure source/STL hashes and four package
CRC/member manifests were verified. This source checkpoint does not represent
a new firmware build, flash, or physical enclosure qualification.

## [0.99.98] - 2026-10-12

Development checkpoint combining the committed 0.99.97.4 fixes, OpenClaw
integration, and the current P4 speech/G2 work in one main-line source tree.
It also carries the fixes from the 2026-10-12 program review, merged on
2026-10-13: 113 findings in two halves (web, accounts, core services, network,
OTA, media, power and LLM; then ESP-NOW, Bluetooth, ring and health, G2 pages
and OLED), a bond-manifest size fix found on hardware, and about 25 follow-up
changes made on the merged tree where a fix needed both halves. The owners
these fixes created are listed in `docs/MODULARIZATION_PLAN.md`.

### Added
- Optional HTTP(S) chat source for OpenClaw, using the existing shared chat,
  source selection, web, display and G2 interfaces. Includes verified TLS,
  streamed replies, conversation continuity and New chat, bounded responses,
  cancellation and explicit retry restrictions.
- Restricted local HTTPS relay for a fixed OpenClaw agent, with a separate
  device credential; the gateway can retain its loopback listener. Device
  credentials use the existing secret settings storage and audit redaction.
- Saved `xiao-openclaw` and `p4-openclaw` profiles. The XIAO profile omits only
  onboard LLM inference to fit its existing app slot; the P4 profile preserves
  local STT, SDMMC and the selected 15x5 gen2 model while adding HTTP chat.
- P4 session speaker labels, pinned STT model selection, model export/training
  tools and host regressions. Translation feasibility work and enclosure
  references remain in the same repository.
- Ring and health: the admin command
  `ringcontrol <collection|lowpower> <preserve|on|off>` sets ring health
  collection and low power from any command interface. The web and OLED
  Health pages now run it, so these changes are in the command audit log.
- Camera: `opencamera async` and `closecamera async` queue a camera power
  change and return at once, reporting only whether it was accepted.

### Security
- Logins: one failed-login lockout (30 s, 5 min and 30 min after 5, 10 and 20
  failures) now covers, on every build, the web `/login` form and Basic Auth,
  serial, the UART link, Bluetooth, the device screen (its login screen, a
  `login` typed there and the gamepad-pattern check), MQTT, ESP-NOW password
  commands and the user-sync admin check, and a `login` aimed at another
  console. A running lock no longer ends early, a success clears only
  failures that named the same account, and a locked web address is never
  evicted (while eight are locked, new addresses are refused until one ends).
  MQTT (per broker), Bluetooth and ESP-NOW keep one entry each, so one
  guessing client locks that interface's password logins for everyone while
  the lock runs; ESP-NOW bond-token commands are not affected.
- Accounts: a forced password change can no longer be skipped. Until it is
  done, web API calls, the web CLI and event streams get 403
  `password_change_required`, pages redirect to the change form, and every
  command interface accepts only `userchangepassword`, `whoami` and a plain
  `login` or `logout`. `/api/user/settings` accepts only theme, notification
  level and dashboard layout keys (400 `setting_not_allowed` otherwise), so
  it can no longer clear that flag or erase a stored password.
- Accounts: the reserved `bond-admin` name has authority only in a live
  ESP-NOW bond session and elsewhere ranks no higher than a user. Logins and
  new accounts refuse the reserved names, including ESP-NOW user sync, which
  now follows `useradd`'s rules (valid names, passwords of at least 6
  characters, no reused ids). `unbanuser`, `sessionrevoke user` and a
  `logout` aimed at another console follow `banuser`'s rank rule.
- Accounts: `factoryreset` also removes pending requests, per-user settings
  and every account's notes and transcripts under `/stt` (the new owner could
  read the old ones), and accounts created later never reuse an earlier id.
  A concurrent account-file write can no longer undo a ban or role change,
  and approving a request while the account file is missing no longer
  creates a super admin.
- Web server and pages: `/api/cli` caps its request body (413), so a forged
  `Content-Length` can no longer reboot the device. The Battery and ESP-NOW
  pages show logged and peer-supplied text as plain text, so neither can run
  script in a viewer's browser. Administrator toasts no longer reach another
  user in the same session slot, and toast text is escaped. IP bans survive
  a full filesystem or low memory, and a ban that cannot be saved stays in
  force until reboot.
- Files: `imagedelete` deletes only photos, under the caller's permissions
  (an administrator could delete settings or account files), and over
  Bluetooth needs the secure channel. The battery log is a system file that
  only its logger writes, and the ESP-NOW inbox (`/espnow/received`) is
  administrator-only.
- ESP-NOW: files are listed and served only to the bonded partner during a
  live bond session (any securely paired device could pull any file, account
  files included), and the Bond page's file browser and the OLED peer file
  browser need a local administrator. Replayed rekey and session-open frames
  are ignored, and frames recorded under the previous key are refused.
  Subscription changes need an encrypted session. Once the mesh has a
  passphrase, text, boot and sensor frames must be authenticated; without
  one, plain text is listed under the sender's address and raises no notice
  or `text_rx` automation. The message history no longer frees memory in
  use, malformed multi-frame messages are refused, and a remote command's
  output streams only to the peer that sent it.
- ESP-NOW bond: a `remote:` or `@` command needs a local administrator,
  because the bonded partner runs it as administrator (with user-level file
  commands, any signed-in user could otherwise have deleted the partner's
  files). Only the partner's sensor start and stop commands, which the Bond
  page and the OLED bond screen send, stay open to signed-in users.
- Bluetooth: the console mirror (`outble`), `blesend` and the streams reach
  only logged-in, non-guest connections, each encrypted for that
  connection's own secure channel when it has one. A command result goes only
  to the session that issued it and is dropped after a logout. Secure-channel
  replies and handshakes go only to their own connection, file commands run
  only when the command itself arrived encrypted, `blesecure` needs a super
  admin, and a plaintext command buffer, which can hold a password, is wiped.
- OLED: only a super admin can change the display login requirement, with
  `displayrequireauth`; before, any admin could turn it off, and
  `oledrequireauth on` turned it off. Unpair Device, the pairing window and
  Power Saving need an administrator, and every OLED password field,
  including the gamepad pattern and the user manager's, shows `*`.
- LLM: loading and unloading a model from the web or the device screen needs
  an administrator, as `llmload` and `llmunload` already did.
- Ring and health: ring telemetry relayed by the glasses is strictly
  length-checked, so a malformed frame can no longer hang the parser or make
  it read past the frame.
- OTA: the recovery updater no longer carries a failed update's downgrade or
  forced-power permission into a later upload. This takes an updater from
  this release in the factory slot; application images alone do not change
  it. Updaters up to 0.99.99 all report `1.0.0+<suffix>`, so a device cannot
  show whether its factory updater has this fix; a factory updater reporting
  1.1.0 or later in `otastatus` ("Factory updater" line) has it.

### Changed
- P4 STT retains model state for a session, computes frontend features during
  capture, and uses the qualified ESP-DL, decoder and cache optimizations.
- The selected speech path preserves complete phrases, drains pending speaker
  work and allows delayed labels; no retraining or new accuracy claim is made.
- G2 live transcription keeps the four-child layout, a single input-capturing
  header, scrolling, readiness handling and firmware-specific wear settings.
- CMake retains the checked feature parser from 0.99.97.4 and selects both
  HTTP and speaker-label sources. SDK patches and optimized STT kernels remain
  under their existing owners.
- P4 speech: trailing-silence trimming and early finals are on again, with a
  500 ms tail after the last detected speech instead of 200 ms, so about
  100 ms of a closing pause is trimmed and quiet word endings stay in.
  `-DHW1_STT_TRIM_SILENCE=0` keeps whole phrases.
- P4: PSRAM runs at 250 MHz instead of 200 MHz (revision 3 silicon). A build
  folder configured earlier keeps 200 MHz until it is recreated.
- Accounts: `userlist json` returns only id, username, role, banned and
  createdAt for each account.
- Files: the file commands are no longer administrator-only; the Files
  page's path rules decide on every interface, so serial, Bluetooth, the web
  CLI and the OLED give the same answer. The OLED browser's Rename and Delete
  run as audited commands and show "Not found or denied" for a file that is
  gone or that the account can no longer read.
- Commands: for integrators, `executeCommand` refuses callers other than the
  command executor task (early boot excepted); other tasks use
  `executeInternalStatusCommand`, as `/api/logging/status` and
  `/api/espnow/status` now do. `help` lists no command twice, and the
  Bluetooth, OLED and ring overviews give the right tiers.
- Web server and API: the login form and the account approve and deny forms
  answer 413 to a body too large to hold and 400 to one that cannot be
  received, as `/api/cli` does. `/api/backup` errors carry HTTP status codes,
  and a restore needs free space for the whole bundle. A successful
  `/api/llm/load` returns the `llmload` reply, and `/api/power/status`
  replaces `batteryThreshold` with `autoModeSupported: false`.
- Camera: `images json` and `cameravideolist json` replies over 4 KB drop
  trailing entries and add `"truncated":true`. Unmounting, remounting or
  formatting the card is refused while a video records, and a failed
  recording raises the new `video_record_failed` event. The glasses' CAM
  toggle runs as an audited `opencamera async` or `closecamera async`
  command and is refused while `cameraenabled 0`.
- MQTT: a command that cannot be queued is answered at once, and the 60 s
  timeout reply is gone.
- Ring and health: `healthstatus force-history` is a separate admin command;
  a non-admin gets the standard refusal on every interface, and `help` lists
  it. It was already refused to non-admins.
- ESP-NOW: room, zone, tag and friendly names refuse control characters and
  `< > " ' & \`, and `espnowrekey` is refused within 30 s of a key change.
  Streamed command output keeps at most 202 bytes per line (130 through a
  relaying device). A bonded `remote:` command replies with its request id
  ("... (reqId N)"), which the OLED bonded-settings editor waits for. That
  editor offers only settings whose command is built in, and
  `/api/bond/settings/schema` returns the peer's schema already narrowed to
  the settings a bonded peer may edit.
- Bluetooth: `bledisconnect [connId]` disconnects one app client or, bare,
  every app client (it used to drop the first connection), never the ring or
  the glasses. `blestatus` and `bleread` report the `bleinfo json` snapshot,
  whose JSON adds `connId` and `authed`; `outble` status shows how many
  sessions receive the mirror.
- Build and tools: the Bluetooth event-catalog client expects 165 event
  kinds, and the command-registry audit also scans OLED command calls.
  `docs/COMMAND_REFERENCE.md` is regenerated from the merged command table.

### Fixed
- HTTP request and configuration cleanup uses explicit object lifetimes and
  secure memory clearing, retaining credential wiping with the P4 compiler's
  strict class-memory checks.
- Accounts: a `}` or `]` in a ban reason no longer corrupts the account file
  (deleting such an account could make every login fail); `useradd` and
  approval leave nothing half-made; public web registration works again
  (broken since 0.99.1); the ban commands work without the web server;
  account JSON lists are never cut off; and the device-screen user manager
  acts on names longer than 23 characters.
- Sessions and commands: a web password change while the account is signed
  in on the device screen or serial no longer freezes the device, a full web
  session table signs out the session nearest expiry and tells it, a
  `validate=1` check no longer silences other sessions, and status pages no
  longer show another command's output.
- Crash records and OTA: brownouts no longer send a board to the recovery
  updater or roll back a trial boot. Saved networks out of range (a connect
  now stops within 150 s, sooner on a trial boot) and a slow first-time setup
  no longer roll back an update. The P4X-EYE companion-failure reboot
  finalizes a recording and records its reason.
- Files and web pages: the web editor saves text exactly as typed, through a
  staged copy; Create refuses an existing name instead of emptying the file;
  slow downloads no longer hold up logins; LLM and Health requests whose body
  never arrives no longer block the web server; JSON replies are escaped. A
  backup too large to restore drops maps or is refused, and a restore
  changes nothing unless every file was staged.
- Wi-Fi: the OLED and glasses Add Wi-Fi forms refuse `"` (one saved a
  different password), and every interface refuses control characters in a
  saved network's name or password. A connect started from the web,
  Bluetooth or MQTT no longer reads console keystrokes. After a timed-out
  `closeespnow`, Wi-Fi commands no longer stop the driver under ESP-NOW.
- MQTT: a slow MQTT command no longer freezes the main loop, and a long base
  topic no longer overflows memory.
- Storage and camera: a key read error no longer replaces the capture key,
  which made sealed captures unreadable, and the time-anchor file survives a
  full filesystem. `capture` and `images` use the storage they name, a card
  mounted after boot is used, and a recording is reported saved only when
  complete and plays at real speed. A failed camera start no longer turns
  camera auto-start off, and on display builds a video recording holds off
  idle power-save.
- LLM and Edge Impulse: loads and unloads run one at a time as `llmload` and
  `llmunload`, `llmmaxcontext` limits every load, and a model with an
  inconsistent tokenizer is refused. Edge Impulse (host-tested only) takes its
  input geometry from the model and serializes inference.
- ESP-NOW: a lost rekey is retried, then the session dropped after about 6 s;
  it used to block encrypted sends until a reboot. Two devices browsing each
  other no longer wedge on "busy", large replies no longer hold up
  heartbeats, metadata changes are pushed to subscribed peers, and timers
  survive the 49.7-day wrap. Bond sync completes with a manifest over 64 KB
  (the XIAO default's is about 70 KB), and the OLED bonded-peer editor sends
  real commands.
- Bluetooth: `blesend`, `blestream` and `bleevent` read their first argument
  again, the web page's per-client Kick disconnects that client, `closeble`
  reports a server that could not stop, plaintext commands no longer stall
  other connections, and `fileread ... bin` sends raw binary on the first
  connection. On the P4X-EYE, a companion reset while the ring is busy no
  longer forces the Bluetooth host down.
- Ring and health: a 2.2.9 ring's history page is acknowledged only after
  Health accepted it. A stored day that cannot be opened is merged into, not
  replaced, and a corrupt day no longer stops later sweeps until a reboot.
- G2 glasses: background updates draw only on their own page and taps act on
  the rows shown, so a stale row can no longer start a recording or a delete.
  Files actions use full paths without blocking the queue, Automations show
  every trigger type, QuickNote cleans up partial saves, and notes saved to
  internal flash stay reachable after a card is inserted.
- OLED: Map waypoint and track actions take effect, the automation wizard
  keeps commands up to 128 characters (they were cut at 32), actions report
  refusals, an unpair is saved and drops the peer's keys, the pair-request
  dialog no longer locks the display, and menus stop reading the account file
  every frame. Display commands from other interfaces no longer garble a
  frame being drawn, `oledenabled on` turns the display on, and the saved
  brightness survives a reboot.

### Removed
- The MJPEG `/api/sensors/camera/stream` endpoint (poll
  `/api/sensors/camera/frame`); automatic power mode and camera auto-capture,
  which never worked; `eiinputsize`. Their saved values are ignored.
- `oledrequireauth`, its settings row and `oledmode unified`;
  `/login/setsession` and `/api/notice`; the Bluetooth stream-control
  characteristic; `debugringbridge` (saved debug settings that name it still
  load); the retired ESP-NOW sensor broadcast.
- Unused code, including the experimental ESP-IDF Bluetooth host (`BLE_IDF`),
  the ring bridge experiment and an unused second login check.

### Verification scope
- Earlier XIAO hardware tests passed verified HTTPS chat to Mingus, a second
  turn recalling conversation context, and a fresh conversation after Clear.
- Earlier P4 hardware qualification passed local STT, speaker-label display and
  G2 scrolling. The preserved baseline passed nine focused ASan/UBSan suites.
- Consolidated-source build and host verification are recorded in
  `docs/CONSOLIDATION_0.99.98.md`. The combined P4-to-OpenClaw voice path still
  needs hardware qualification; this checkpoint does not claim that test.
- Merged tree: 259 of the 262 registered host suites passed with ASan/UBSan
  (the three browser suites need Node.js and were reported disabled), and all
  51 web UI tests passed. Each review fix has a host suite or source check
  that fails without it. The xiao-default, qtpy-maps-test and p4x_eye builds
  succeeded.
- Image sizes: xiao-default 5,933,248 bytes (51,008 bytes of app headroom,
  down from 78,912 in 0.99.97.4), qtpy-maps-test 3,736,448 bytes, p4x_eye
  6,679,072 bytes (746,976 bytes free).
- No device pass was run on the merged build. Each half's own build had a
  short pass on 2026-10-13. The first (XIAO, P4X-EYE) confirmed the serial
  lockout, the ban-reason, forced-password, rank and `imagedelete` fixes, the
  IP ban list, camera storage arguments and the OLED brightness after a
  reboot. The second (XIAO, QT Py, P4X-EYE) confirmed encrypted ESP-NOW text,
  rekeying with its retry and recovery, the metadata text rule and push,
  bonded commands streaming back, bond sync with a 70 KB manifest, the
  Bluetooth and OLED command fixes, the waypoint refusal and `ringcontrol`.
- Not exercised on hardware: the web pages, the P4 camera, the G2 lens pages,
  gamepad-driven OLED pages, the bonded-peer file gate, phone-side Bluetooth,
  the ring, MQTT with a broker, Edge Impulse, factory reset, OTA recovery, the
  Wi-Fi connect budget with unreachable networks, and the follow-up changes
  made on the merged tree, such as the Bluetooth, display and ESP-NOW
  lockouts.
- Known gaps: a second replayed rekey within the 5 s reply grace can
  desynchronize a pair; replayed key-exchange hellos still rewrite the peer
  identity file; Bond page device JSON is not escaped; a card not mounted during
  `factoryreset` keeps the old accounts' folders, which pass to the new owner; a
  microphone recording does not yet block unmounting the card; `outble` and
  `oledenabled` are not admin-only; the user guide is not yet updated.

## [0.99.97.4] - 2026-10-12

Review fixes for the 0.99.97 cleanup series. Each fix lives in its owning
module; where the old behavior was observable on a host, the new or changed
suite fails against the 0.99.97.3 code.

### Fixed
- Sensor and battery logs: a header staging file left by a reset no longer
  stops logging, and a new log is created only by promoting its staged header.
  SD log rotation with a single kept copy now rotates (it never did).
- First-time setup: cancelling the Advanced wizard returns to the setup menu
  instead of finishing with default settings. Skipping the MQTT page keeps a
  configured broker. At password prompts, `cancel` is taken as the password in
  the serial, CLI and display wizards; `b` still goes back. A wizard change
  applies unbatched when a settings write batch cannot start, and the serial
  Wi-Fi picker accepts `skip` and `rescan`.
- `featuresetup` over a serial session now shows its pages. The wizard used to
  hide its own output while it owned the console (seen in 0.99.96.1 too).
- Display power: preparing for sleep twice is harmless, a failed wake hands
  the panel to `oledstart`, and a refused CPU clock change waits 5 s before
  the next attempt instead of stalling every loop.
- G2 and Bluetooth: the microphone page retries a failed shutdown, secure BLE
  replies no longer hold the Bluetooth lifecycle lock, the Health logging
  toggle shows its result, and ring name and address copies are bounded.
- Maps and web files: guests can no longer start, stop or save a map or load a
  track file. Live map recording no longer changes the saved logger selection.
  Uploads stop after two consecutive receive timeouts and replace the file
  through a staged copy. The file manager acts on the full path of the entry
  the user selected, and refuses when another task changed the folder so
  that entry can no longer be told apart. An unusable camera capture folder
  is refused with a reason.
- Settings and storage: a failed firmware-version stamp is logged only and is
  cleared by the next full settings save. Staging files left by interrupted
  merges or exports are overwritten by the next run and hidden from the track
  pickers, stray `.jpg.tmp` photos are swept once per mount, and boot recovery
  checks each capped log's SD mirror for an orphaned rotation copy.
- Wi-Fi: `wifistatus` and `wifilist` report a saved network they cannot read
  instead of failing, removing a network by id no longer aborts on a copy
  failure, and saved passwords are cleared from memory when records are
  removed, replaced or reloaded.
- Sensors: stop commands are refused when the I2C bus is not running and
  report no event for a sensor that never started; start hints appear only
  when the start was accepted. The thermal sensor allocates its zeroed frame
  buffers at start, so a busy cache is no longer counted as a device error.
  APDS9960 mode writes are serialized with its polling task, colour readings
  keep their last valid values, the gesture FIFO is read at least every 100
  ms, a swipe split by a FIFO overflow is no longer decoded as a new one, and
  `apdsgesture` shows the last gesture and its age.
- Automation: turning automation on or off from any setting applies to the
  scheduler, the scheduler's own writes no longer trigger an extra pass, and
  replacing an active automation log writes a stop marker into the previous
  file. `uartlinkbaud` restarts the link only when the rate changed, and task
  stack reports read one consistent snapshot.
- Build tooling: saved configurations are checked by real path, publishing
  falls back when hard links are unavailable, and CMake refuses feature flags
  that are not plain integers.

### Changed
- Removed the unused `runOLEDSetupWizard()` wrapper and a write-only wizard
  field.
- Host tests: the five camera suites and new `log_level_application`,
  `system_log_status` and `command_feed` suites are registered, 163 in total.
  The browser suites are reported disabled when Node.js is missing, and the
  command header boundary check ignores files outside the repository.
- Records: the last workstation references in diagnostics, enclosure and audio
  records are placeholders now.

### Verification scope
- 160 of the 163 registered host suites passed with ASan/UBSan; the three
  browser suites need Node.js and were reported disabled. All 52 OTA tests
  passed.
- Release builds for XIAO default, QT Py Maps and P4 board defaults embed
  `0.99.97.4` and fit their application partitions. XIAO default: 5,904,880
  bytes with 79,376 bytes of app headroom, down from 88,080 in 0.99.97.3; the
  next feature for that board needs to fit in it.
- Device checks during the review: the setup wizard on the P4 X Eye, XIAO and
  QT Py; Maps, uploads and file manager on the XIAO and QT Py; Wi-Fi, sensor,
  APDS and automation changes on the QT Py. The release images then booted on
  the XIAO and QT Py and passed a short serial check, including the serial
  `featuresetup` pages; the P4 image was built but not flashed, since that
  board runs the STT test build. Not exercised on hardware: skipping MQTT with
  a configured broker (no broker available), the OLED-only cancel paths, Wi-Fi
  scan failures, injected storage faults and the ghost-address case of the
  simpler I2C probe (the QT Py's six devices scan cleanly).

## [0.99.97.3] - 2026-10-11

Cleanup checkpoint for shared runtime helpers and checked persistence.

### Changed
- Put shared utility declarations with their implementation owner and remove
  duplicate prototypes and unused command wrappers.
- Share task-report calculations, serial/display session snapshot mechanics,
  command-origin formatting and authenticated web command-context preparation.
- Keep runtime log-level application and system-log status with their owners.
- Reuse checked JSON snapshot writing across main, debug, version-stamp and
  per-user settings while retaining each writer's document and locking policy.
- Share checked log-row and capture-copy operations. Use guarded file
  replacement for completed GPS exports, capture merges/exports and photos.
- Route the existing bounded boot temporary-file sweep through shared VFS
  directory traversal and filesystem locking.

### Fixed
- Preserve previous settings files when replacement fails and reject
  incomplete temporary output; a failed version stamp is attempted again at
  the next boot. Serialize version stamping with other settings writers to
  prevent stale overwrite.
- Detect partial log appends, rotation copies, GPS exports and capture output
  before reporting success. Keep successful-write accounting consistent with
  accepted output and stage headers for new or empty sensor/battery logs before
  appending rows. A capped log on a full LittleFS without SD overflow now stays
  at its cap instead of being replaced by a partial copy; it shrinks again only
  once space is freed elsewhere.
- Check R1 history output, complete photo writes and final WAV header/size
  consistency before publishing completion. Retain recoverable backups in the
  shared SD capture-replacement path when promotion or rollback fails.
- Preserve header staging files during boot cleanup, handle backend directory
  names consistently and report failed removals accurately.

### Verification scope
- All 155 registered firmware host suites passed with ASan/UBSan and Node
  checks enabled (the count includes three browser suites that run only when
  Node.js is found at configure time; without it they are reported disabled);
  all 52 OTA tests passed, including release-version and deployment contracts.
- Release rebuilds for XIAO default, QT Py Maps and P4 board defaults embed
  `0.99.97.3` and fit their existing application partitions. Saved choices
  passed compiler verification. No firmware was flashed for this checkpoint.
- Dated milestone records describe XIAO hardware checks of reporting, sessions,
  HTTP commands, logging, captures, boot cleanup and per-user settings. Host
  failure injection checks observable write results; it does not establish
  physical power-loss durability. Arduino File still has void flush/close APIs
  and never sets Print's write-error flag, so the reported-write-error check
  is meaningful only for File implementations that do; byte-count and size
  checks are the gate on the device.
- Physical SD qualification and memory slimming remain deferred. Capped-log
  SD rotation retains its existing remove/rename recovery protocol. No STT
  engine or Conversate behavior changed, and no files or host suites moved.
- The release-scope privacy review found no added personal information or
  live credentials. Unrelated enclosure work is outside this checkpoint.

## [0.99.97.2] - 2026-10-10

Cleanup checkpoint for shared runtime settings, setup and service ownership.

### Changed
- Keep saved Wi-Fi entries and their public/internal interfaces together under
  `network/wifi`, with a module map for their consumers.
- Give GPS tracks copied status and owned point snapshots so OLED, web and
  file operations do not borrow replaceable track buffers.
- Keep automation logging sessions, checked appends, scheduling and due-cache
  lifetime with the automation owner.
- Route ordinary setting changes through `setSetting`, with validation,
  change notifications and scoped persistence requests.
- Share one draft and completion operation across setup interfaces. Finish
  applies edited choices; cancellation, timeout and session loss discard them.
- Organize advanced setup into Connections, Display & Controls, Sensors and
  System, using shared rows, actions and ordering on serial, OLED and P4.
- Share Basic/Advanced/Import choices and initial-admin creation between the
  first-time setup paths.

### Fixed
- Preserve concurrent changes to settings that the wizard did not edit.
- Check initial credential storage before publishing the user index or
  declaring first-time setup complete.
- Include I2C in setup, distinguish startup flags from enablement, and make
  Import availability independent of the regular web interface.
- Continue through remaining setup pages after Wi-Fi, preserve accepted
  choices on Back, and keep device-name edits consistent on revisits.

### Verification scope
- The cleanup baseline passed all 146 firmware host suites with ASan/UBSan
  and Node-based checks (146 with Node.js found at configure time, 143
  without), followed by final focused menu/draft checks. Its
  production source is unchanged for this release.
- All 52 OTA tests passed, including release-version and deployment contracts.
- Rebuilt QT Py Maps, XIAO default and P4 board-default firmware. All three
  application descriptors report `0.99.97.2` and images fit their existing
  partitions with unchanged feature selections.
- Privacy review found no personal information or live credentials in the
  checkpoint. No image was flashed; physical qualification limits remain in
  the dated implementation and hardware records. Memory slimming and SD
  qualification remain deferred.

## [0.99.97.1] - 2026-10-09

Checkpoint of the configuration and module-ownership work. Boards remain
general-purpose, with selectable features and shared editable build defaults.

### Added
- Saved build configurations and a terminal setup wizard that share discovery,
  validation, persistence and the existing board build workflow. Build reports
  show compiler-resolved choices, image size and partition headroom.
- Contributor guidance defining configuration ownership and module boundaries,
  plus focused host tests and hardware verification records.

### Changed
- Give command registration, network time synchronization and saved Wi-Fi
  entries their own implementations and smaller public interfaces.
- Share sensor snapshots, I2C lifecycle requests, display hardware control,
  physical input state, icon lookup and CPU-frequency changes through their
  existing owners.
- Consolidate directory iteration, storage statistics, checked writes and
  upload cleanup while retaining caller authorization and filesystem guards.
- Route OLED, web and G2 controls through shared operations for Bluetooth,
  power, sensors and logging. Keep connection state and asynchronous outcomes
  with the owning service.
- Share Map live-recording startup and stop behavior. A Map recording owns a
  specific logger session; stopping it preserves an unrelated replacement.

### Fixed
- Correct APDS9960 gesture handling and sensor start/restart outcomes.
- Reopen the G2 menu through the existing teardown/bootstrap sequence, and
  preserve acknowledgement and failure handling for display controls.
- Escape all JSON control bytes in the locally patched ArduinoJson formatter.
- Remove personal workstation references from published source and test notes.
  Not complete: the `experiments/stt_*` copies kept their data-drive defaults
  (the HardwareOne_Speech_To_Text repository is their maintained copy), and a
  device port, a radio MAC, investigation paths and a viewer path remained in
  four records until 0.99.97.4 removed them.

### Verification scope
- Checkpoint verification passed 243 host/Python tests across the firmware,
  updater, web UI, OTA and model suites. The firmware host suite used ASan/UBSan
  and included browser tests.
- Rebuilt `qtpy-maps-test`, `qtpy-logging-test` and `xiao-default`; all three
  binaries embed `0.99.97.1` and fit their existing application partitions.
- Hardware records distinguish observed results from host tests and builds.
  The latest Map recording changes have host/build coverage; they have not
  been flashed for physical qualification.
- Broader Map buffer concurrency, additional R1 firmware compatibility, SD
  testing and memory slimming remain outside this checkpoint.

## [0.99.96.1] - 2026-10-07

The ESP32-C6 radio companion on the P4X-EYE is now a managed subsystem with
a watchdog, soft recovery, firmware update over SDIO and power that follows
the P4. A ring or temple hold on the glasses becomes a lens input, and
QuickNote turns a hold into a private spoken note transcribed on the device.
The local-transcription patch from the STT experiment is part of `main`, and
command buffers are 4 KB on every transport.


### Added
- **The ESP32-C6 radio companion is a managed subsystem** on the P4X-EYE
  (`components/hardwareone/HAL_Radio.cpp`, `System_RadioCompanion.cpp`,
  `Radio_CompanionCore.h`; replaces `main/radio_backend.cpp`). Every part of
  it compiles to nothing on boards with an on-chip radio.
  - A companion that does not answer at boot no longer stops the P4: the
    firmware boots without Wi-Fi, BLE and ESP-NOW, says why, retries with a
    growing back-off and starts the configured features when the C6 answers.
  - `c6status [json]`: ESP-Hosted version against the qualified one, image,
    running slot and confirmation state, ESP-NOW bridge, heartbeat, memory,
    bridge and recovery counters; also under `companion` in `/api/system`.
  - A "Radio companion" family of System Events (`companion_online`,
    `companion_offline`, `companion_restarted`, `companion_mismatch`,
    `companion_low_memory`, `companion_updated`, `companion_reboot`) that the
    notification system routes like every other family.
  - A watchdog (ESP-Hosted heartbeat, `c6heartbeat`, default 5 s) and soft
    recovery without a P4 reboot: the radio users stop, the transport is
    rebuilt (which resets the C6) and what was running comes back. The P4
    reboots only after three failed soft recoveries within ten minutes.
    `c6restart` is the manual restart; `c6autorecover off` disables the
    automatic one.
  - `c6update "<file>"`: companion firmware update over SDIO (ESP-Hosted OTA)
    from the P4's storage. The image is checked for the bridge marker before
    anything is sent, the C6 build enables bootloader rollback, and the new
    image is confirmed only once the bridge answers from it (`c6confirm` by
    hand).
  - Power follows the main processor: `lightsleep` pauses the watchdog,
    `deepsleep` and `c6hold on` hold the C6 in reset (radio fully off),
    `c6hold off` restores what ran, and `c6autohold on` does that by itself
    after 30 s of radio idleness. The companion never changes power on its
    own.
  - Bridge protocol: `GET_INFO` (image state, slot, uptime, heap, reset
    reason, build) and `CONFIRM_IMAGE`; the slave carries the marker string
    `c6update` looks for.
  - Arduino local patch (2026-10-02): a "transport lost" flag so Wi-Fi
    teardown completes on a dead companion without RPC timeouts, while the
    BLE controller is reported as lost so the host refuses to reopen BLE
    until a reboot rather than re-initialising on unconfirmed state.
  - `c6console [on|off]`: the C6's UART console mirrored into the P4 log as
    `C6>` lines (on by default), the only view of the companion's own boot
    log and crash backtraces while HardwareOne runs.
  - The reboot escalation fires at most once per power cycle; the boot after
    it retries slowly instead of rebooting again.

### Added (local transcription, landed from the STT experiment)
- The `experiments/stt_p4` deploy patch is now part of `main`: the stored
  (uncompressed) model container and loader with load timings, Conversate
  captions produced by local transcription when no UART host is present
  (plus a caption test build flag), a transcription page keep-alive, paced
  and preemptible drafts, inference watchdog scoping, a recording clock, and
  the word language model read from the SD card first. The experiment's
  snapshot build is no longer the only firmware with these features.

### Added (glasses hold input and QuickNote)
- **A ring or temple hold is a lens input** (`G2_HoldGesture.h`,
  `G2_Glasses.cpp`). A plain hold on a HardwareOne lens page arrives as
  `LONG_PRESS` (9) when the glasses recognise it and `LONG_RELEASE` (10) when
  the finger lifts. HardwareOne pairs the two, absorbing mirrored and duplicate
  copies, and closes a hold whose release can no longer come (a firmware
  overlay, a page exit, the end of the page, a timeout). The press goes to the
  current page's hold handler, else to the global hold action; the release
  goes to whoever took the press.
  - Hold actions run only on exact glasses firmware profiles: both arms
    2.3.2.14 (the glasses report ring, right or left temple) or 2.2.9.22 (no
    source reported). Any other pair is unprofiled: holds are recorded and
    posted as events, not acted on. `g2holdunprofiled` is the admin override
    for testing.
  - Settings `g2holdaction` (Off / QuickNote), `g2holdsource` (ring only by
    default, or ring + temples) and `g2holdunprofiled` (module `g2hold`).
  - `g2hold [status|clear]`: firmware profile, settings, the open hold,
    counters and the last 16 holds. `g2hold sim press|release|abort` (admin)
    drives the real dispatcher without the glasses.
  - Events `g2_long_press` / `g2_long_release`: source, who took the hold or
    why it was ignored, and the held time. Event-only, at most two a second.
  - Nothing is written to the glasses: not the gesture table, the menu or any
    other persistent setting. HardwareOne never answers or imitates the Even
    app's own Press & hold or QuickNote binding.
- **QuickNote, private spoken notes** (`System_QuickNote`, `QuickNote_Store`,
  `QuickNote_Policy.h`, `ENABLE_QUICKNOTE`, on by default wherever dictation,
  the G2 glasses and Bluetooth are built). Hold the ring on a HardwareOne page,
  speak and let go: the note is transcribed (on the device on the P4X-EYE, by
  the Pi on CM5 builds) and saved under the speaker's own
  `/stt/u<id>/notes/`, on the SD card when it is writable. One note at a time,
  at most `notemaxsec` long and 4 KB of text; a slip, a take under 0.6 s of
  audio or a filler-only take is discarded.
  - Apps -> Notes on the lens: `● New note`, a recording timer, the six newest
    notes, a reader and delete.
  - `note start|stop|cancel|status|list|read|delete`. `note start glasses`
    starts on the paired wearer's glasses from serial, the BLE app or UART,
    for the wearer only, with no admin override. Automations, ESP-NOW, MQTT
    and voice cannot start a note. Replies are private.
  - Settings `notemaxsec` (default 60 on the P4X-EYE; 30, and capped there,
    on CM5 builds) and `notemic` (module `quicknote`).
  - Events `note_started`, `note_saved` and `note_failed` never carry the note
    text. By default `note_saved` and `note_failed` go to the
    notification-center queue only, never to a banner, a toast or a card on
    the glasses.
  - Notes saved before the clock is set (Wi-Fi off, no ring) record the boot
    (`Boot:`, the boot counter) and the uptime (`Uptime-s:`) in their header.
    The list then shows `5m ago` for this boot's notes and `earlier` for older
    ones instead of `--:--` (`note list` rows carry it as `when`). Their ids
    start with the boot counter and the uptime, so they list newest first.
    When the clock is set later in the same boot, those notes get their real
    time and their normal file name.
  - On the P4X-EYE the speech model stays loaded while the Notes page is open
    and for two minutes after it or the last note, so a hold there starts
    transcribing without the ~4 s model load. Transcription and Conversate
    reuse it; it is freed after that, or at once when PSRAM runs short. It is
    not loaded beside ESP-SR, or without room for it above that floor.
  - User guide: `docs/QUICKNOTE.md`.
- **Unmapped glasses messages are logged with their bytes** (`G2_Glasses.cpp`).
  With `debugg2` on, a message on a service HardwareOne does not handle is
  logged with up to 64 bytes of payload in hex, so it can be decoded. Service
  0x12, which the glasses' own QuickNote sends on 2.3.2.14, is named
  `QuickNote?` in `g2protostats`. HardwareOne still never answers it.

### Changed
- Command-line buffers now match the command limits on every transport that
  had a smaller one: the USB console receive and transmit buffers are 4 KB
  each (the 256-byte defaults dropped long lines and sent results in sixteen
  pieces), the console discards an over-limit line whole instead of running
  a prefix, the MQTT client buffers are 4 KB in and out, and the help-exit
  result lives in PSRAM at the full 4 KB. ESP-NOW remote, browse, fetch, room
  and tag commands, the web bond exec endpoint and automation IF/THEN/ELSE
  parts now reject an over-long command instead of silently truncating it.
- A companion restart, hold or update takes the BLE host down whole (role
  retirement, then the checked host and controller teardown) before the C6
  is reset, and the roles re-initialise it afterwards; retiring only the
  role left the host inconsistent and crashed the P4 on the bench.
- P4 images set `CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE=n`: an SDIO
  failure is handled by the companion monitor instead of a P4 reboot.
- Settings gain `c6AutoRecover`, `c6AutoHold` and `c6HeartbeatSec` (module
  `companion`), present on every board so the settings layout stays one.
- `debugg2events` on its own now prints the G2 list, text and system event
  lines (before, they needed `debugg2`), and system events 9 and 10 are named
  `LONG_PRESS` and `LONG_RELEASE`.
- A hold on a HardwareOne page counts as user activity, and a running note
  keeps the page open, so the 60-second safety timeout no longer closes Blocks
  while the wearer holds the ring.
- Dictation App leases carry a purpose (Transcription or QuickNote):
  `transcription status` and the web Transcription panel never pick up a
  note, and the reverse. A dictation exchange can also ask for a microphone,
  a CM5 silence window and no transcript copy; the defaults behave as before.
- The event catalog has 164 kinds (159 before), the five new ones appended at
  the end; BLE event-catalog clients pin the new count.
- QuickNote sources are compiled for size (`-Os`). The XIAO-S3 image keeps
  just over 100 KB of app headroom with QuickNote built; a deployment can set
  `ENABLE_QUICKNOTE 0` to get the room back (the hold input stays).

### Verified on hardware (P4X-EYE, 2026-10-03)
- Boot with the companion online, `c6status`, heartbeat and memory monitor
  configuration, `c6restart` (companion reset, back in 2 s, BLE client
  restored), `c6hold on` and `c6hold off`, the console mirror, and automatic
  soft recovery of a crashing companion (the bench found and the mirror
  showed a companion crash in the first bridge build, fixed in the same day).
- A 946 KB chunked upload over the USB console with the 4 KB buffers.

### Not yet verified on hardware
- `c6update` itself: the test device's LittleFS had 0.9 MB free, less than
  the 1.2 MB companion image, so the transfer and the rollback confirmation
  were not exercised. The deep-sleep hold and the once-per-power-cycle reboot
  guard are covered by host tests only.
- The hold input and QuickNote firmware. Only the glasses' side was observed,
  with the previous firmware on the P4X-EYE (G2 2.3.2.14 on both arms,
  2026-10-05): each plain hold on a HardwareOne list page delivered one
  `LONG_PRESS` and one `LONG_RELEASE`, from the right arm only, with the source
  filled in (right temple 1, ring 2, left temple 3) and no overlay. Those holds
  did not yet count as activity, and the safety timeout closed Blocks during
  them. The hold dispatch, the Notes page, QuickNote recording and saving,
  holds on text pages, a page change mid-hold and CM5 notes have host-test
  coverage only, and going back to the phone afterwards is unchecked.

## [0.99.96] - 2026-10-02

The ESP32-P4X-EYE becomes a regular board that builds from a clean checkout,
its ESP32-C6 radio companion becomes a first-class firmware of this
repository, and local transcription on the P4 gains a language model. Every
board now builds on one ESP-IDF version, 5.5.5. Work that lived only in side
folders - a translation study, the P4X feasibility study, STT results and
tools, Bluetooth pairing diagnostics and the P4X-EYE enclosure - is now part
of the repository.

### Added
- **ESP32-P4X-EYE as a regular board** (`tools/build_board.sh p4x_eye`):
  `boards/p4x_eye.defaults`, the ESP32-P4 chip defaults, its own dependency
  lock, an optional per-board feature profile (`boards/<board>.features.h`,
  applied only for that board) and `tools/p4/prepare_sdk.sh`, which stages
  patched ESP-IDF `bt` (TinyCrypt ECC fix) and `esp_driver_jpeg` copies.
- **Wi-Fi, BLE and ESP-NOW through the onboard ESP32-C6** (ESP-Hosted): radio
  startup in `main/radio_backend.cpp`, a `HAL_Bluetooth` controller lifecycle
  for native and Hosted controllers, and the `components/esp_now_hosted`
  bridge. The Arduino patches this needs are recorded in
  `docs/arduino-local-patches`.
- **C6 companion firmware in the main tree** (`tools/p4/companion`): the pinned
  ESP-Hosted slave plus the HardwareOne ESP-NOW bridge, its build and
  preparation scripts, the P4 programmer service and the C6 backup/flash tool.
  The pins live in one header that the firmware also checks.
- **Companion check at boot**: the P4 compares the C6's ESP-Hosted version
  with the pinned one and asks whether the ESP-NOW bridge is present, then
  logs one clear line (bridge present, stock firmware without ESP-NOW, or not
  answering). Nothing is fatal.
- **Language model for local transcription** (`ENABLE_STT_LM`, on wherever
  local STT is): a word n-gram model with CTC prefix beam search and custom
  words, loaded and verified from storage, with a fallback to plain decoding.
  Host tests, parity fixtures and the model builder/tuner live in
  `experiments/stt_train/lm`.
- **Factory-only deployments** (`OTA_LAYOUT=0`): a reproducible release with a
  feature header, partition table and size gate, but no recovery updater or
  signing, for boards without a recovery layout. `deployments/handheld/boards/p4x_eye`
  is the first (`tools/build_deployment.sh handheld p4x_eye`).
- **P4X-EYE enclosure** under `physical_enclosures/p4x_eye`: OpenSCAD source,
  measured dimensions, revision 21 STL files and manufacturing drawings, and
  the geometry, clearance and packaging scripts.
- **Offline translation study** (`experiments/translation_p4`): English to
  Spanish on the P4, Mozilla/Bergamot tiny and EuroNano compared on a host
  reference, with a port assessment and a training plan.
- **P4X feasibility study** (`docs/investigations/2026-09-27-p4x`): the
  investigation behind the P4 work, with code links pinned to the audited
  commit.
- **STT results and tools**: 5x5 fine-tune results and plan, the 15x5 run
  report, the dataset fetch script, the bench and device scripts behind the
  STT validation files, 15x5 deploy analysis scripts, an int8 LM evaluation
  script and a measured 68-second transcription timeline.
- **Bluetooth SMP pairing diagnostics** (`experiments/p4_ble_roles/diagnostics`)
  and the local dictation provider draft (`experiments/stt_p4/dictation-provider`).
- Tracked host tests `hal_bluetooth` and `esp_now_hosted_protocol`.

### Changed
- `tools/build_board.sh` checks the recorded local patches to the vendored
  `components/arduino` before every build and refuses to build without them.
- The mesh never asks the radio for its own identity per message: STA and AP
  addresses are cached for each ESP-NOW session, and on Hosted radios
  `esp_now_is_peer_exist()` answers from the host's mirror of the C6 peer
  table. This removes a blocking SDIO round trip from every received frame
  on the P4 and repeated driver calls on other boards.
- Power presets and `cpufreq` use each chip's clock steps (P4: 400/200/100
  MHz); the web, OLED and G2 power pages list them from firmware.
- BLE Device Information reports the board name instead of "ESP32-S3 Hub".
- ESP-IDF 5.5.5 is the single documented SDK for every board, and the
  ESP32-S3 dependency lock is re-resolved against the current manifest.
- The P4X-EYE has its own partition table (7 MB factory partition, LittleFS
  moved to `0x725000`). **A P4X-EYE flashed with the old table needs one full
  reflash, which reformats its data partition**; NVS and saved Wi-Fi
  credentials survive.
- The coverage and size-sweep tools take the board as their first argument and
  respect board feature profiles.
- The 15x5 STT deploy patch now carries its PSRAM and language-model
  instrumentation, and the deploy script's feature headers and staging script
  are tracked.
- `experiments/p4_espnow` builds its probes against `components/esp_now_hosted`
  and delegates the companion builds to `tools/p4/companion`.

### Fixed
- The vendored Adafruit GPS library no longer uses truncating `strncpy`
  copies, which fixes a GCC 14 build failure and an unterminated and an
  out-of-range write in its field parser.
- The login screen accepts wheel-only navigation from rotary input devices.
- BLE server callbacks are no longer leaked on each start; notification
  descriptors are reclaimed after a checked host teardown.
- `blename` and `bletxpower` skipped their first argument as if it were the
  command name; a TX-power change that fails is no longer reported as applied.
- G2/R1 MTU exchange waits for service discovery instead of colliding with it;
  R1 requests link encryption before subscribing to notifications.
- Bounded string copies in BLE, events and help history no longer rely on
  `strncpy` termination.
- Host tests: the event-catalog structure scan skips ignored experiment copies,
  and the raw-allocation ratchet matches the tree.

### Security
- Device MAC addresses in experiment results, tests and notes are replaced by
  fixed placeholders; local user paths, a home-network address and a device
  identity in the STT deploy script are removed. Hardware test runners and
  benches read real board addresses and credentials from the environment
  (`HW1_P4_MAC`, `HW1_S3_MAC`, `HW1_CREDENTIALS`, `P4_USER`/`P4_PASS`) or from
  ignored local files. Earlier releases in git history still contain the
  original values.

## [0.99.95] - 2026-09-28

Shared camera, audio, battery and transcription services now support the P4
investigation alongside the existing ESP32/S3 paths. P4 hardware qualification
uses pinned ESP-IDF 5.5.5 experiment builds; this is not an ESP-IDF 6 migration.

### Added
- Portable JPEG and camera backends: P4 hardware JPEG and CSI camera support,
  with the existing S3 camera and software JPEG path retained.
- Shared onboard PDM microphone support for P4X-EYE and XIAO ESP32-S3 Sense,
  alongside the existing G2 microphone source.
- P4X-EYE battery voltage telemetry through the shared battery backend, with
  explicit capability reporting where charge or state-of-charge data is absent.
- Experimental fully local English STT on P4, including continuous capture,
  phrase-by-phrase results, bounded memory and session-cached model weights.
- Optional per-account transcript saving through the shared local/Pi dictation
  path. The persistent setting is captured when each session starts.
- Apps -> Transcription on G2 and OLED, plus a collapsible Transcription panel
  under Web Sensors -> Microphone: start/stop, recent text and saved-file browsing.
- Native G2 Conversate lifecycle and shared PCM transport.
- Pinned investigation profiles and hardware results for P4/C6 mesh,
  Wi-Fi/web, BLE server and G2/R1 client modes, SPI display, wheel and buttons.

### Changed
- ESP-SR dependency is pinned to 2.5.5 with improved model admission, grammar
  lifetime, microphone ownership and teardown. S3 speech qualification is
  deferred until suitable model storage is available.
- P4 investigation power controls expose its supported CPU clock choices.
- One existing ESP-NOW web script is served as a checked, byte-exact gzip asset,
  saving flash without removing its functionality.

### Fixed
- JPEG validation and fallback handling reject damaged S3 camera frames and
  handle P4 DMA/cache and decoder compatibility requirements.
- Transcription controls use authenticated session ownership, retry-safe result
  delivery and private file access; background polling does not count as user
  activity or fill command audit logs.

### Qualification limits
- P4 board/radio/display integration still uses the documented experiment
  overlays and preserved local source snapshots, rather than a self-contained
  clean-checkout board build. See `experiments/stt_p4/README.md` and the earlier
  qualification profiles.
- Local STT remains experimental in accuracy and latency. Continuous sessions
  have no fixed total duration, but process bounded segments and stop visibly
  if inference or a consumer cannot keep up. Pi UART v1 retains its existing
  finite recording/result flow; continuous Pi transport is not implemented.
- Native-target dependency locks predate the ESP-SR/DSP update and must be
  resolved against the current manifest; a fresh native-target release build
  has not been qualified.
- The new transcription interfaces passed host tests and P4 USB checks.
  Physical G2/OLED/SD/Pi and end-to-end web interface qualification remain open.

## [0.99.94.1] - 2026-09-19

Checked-in deployment profiles: build a reproducible Headless Node or Pocket
Assistant image for a board, with its own features, partition table and OTA
identity. Versions may now carry a fourth point-release number.

### Added
- Deployment profiles under `deployments/`: Headless Node for Feather ESP32 V2
  and FeatherS3, and Pocket Assistant for the Seeed XIAO ESP32-S3 (G2 glasses,
  R1 ring, CM5 UART link). Each has a contract, feature header, partition table
  and migration guide.
- `tools/build_deployment.sh` builds a deployment as a paired recovery-updater
  and main release. The OTA tools (manifest, bundle, build audit, migration
  confirmation, fixtures, qualification) take `--deployment`.
- OTA identities for the three deployment layouts, and XIAO ESP32-S3 support in
  the recovery updater.
- Point-release versions: the OTA protocol, recovery updater and host tools
  accept an optional fourth number, ordered `0.99.94 < 0.99.94.1 < 0.99.95`.
- Host OTA tools validate versions with the same rule as the device.

### Changed
- Each build points at its own checked-in partition table instead of a shared
  generated `partitions.csv`, so different boards can build at the same time.
  Stale partition paths in saved configs are cleared automatically.
- Component-manager lock files are per target, and the updater declares its own
  managed dependencies.
- XIAO ESP32-S3 builds keep Bluetooth on and leave out MQTT, I2C, OLED and local
  input to fit the G2 stack.
- Build info reports the deployment feature header and reads the app partition
  size from the build's own partition table.
- README, Quick Start, Board Switching, OTA setup, OTA tools and release docs
  cover deployments, concurrent builds and point-release versions.

### Removed
- The saved updater configs `updater/sdkconfig.feather_esp32_v2` and
  `updater/sdkconfig.qtpy_esp32`; the updater builds from
  `updater/boards/<board>.defaults`.
- The shared `partitions.csv` filename from `config/sdkconfig.defaults`.

### Fixed
- `.gitignore` hid every `partitions.csv`, including the deployment tables; it
  now ignores only the generated root file.

## [0.99.94] - 2026-09-10

This release hardens the boundaries where long-lived firmware services meet:
command execution, settings persistence, radio teardown, filesystem output,
I2C transactions, and web responses. It also adds an HT16K33 LED-matrix driver
and a browser power-status surface. More task-context buffers now prefer PSRAM,
with checked internal fallback.

### Added
- HT16K33 monochrome LED matrices support 16x8 and single-panel 8x8 layouts,
  rotation, brightness, blink, text, pixels, selectable I2C bus/address, and a
  diagnostic pattern through the new `matrix` command module.
- The Power web page and `power json` expose live CPU frequency, display and
  idle-power state, supported sleep modes, and the interlocks currently
  preventing a sleep transition.
- Host coverage grows to 45 sanitized tests, including production state-machine
  cores for command lookup, help paging, settings batching, MQTT lifecycle,
  I2C transaction policy, filesystem capacity caching, sensor lifetime, file
  output, OTA replies, and web response policy.

### Changed
- The existing help display now keeps page boundaries stable while device state
  changes, wraps long text safely, and respects both byte and display-frame
  limits across serial, web, BLE, OLED, and glasses output.
- Command lookup is allocation-free and resolved once for authorization,
  redaction, logging, and execution. Synchronous requests now use explicit
  shared ownership across executor completion and caller timeout.
- Settings write batching is scoped to the originating request or session,
  tracks main and debug files independently, verifies complete writes before
  replacement, and retains failed persistence for bounded retry.
- File listings, file reads, G2 file rendering, web batch replies, and OTA
  command responses use checked caller-owned PSRAM-preferred buffers without
  publishing partial output after allocation failure.
- I2C device identity and health are separated from per-transaction clock,
  bus, and lock-wait policy. Optional sensor wrapper objects prefer PSRAM and
  pair placement construction with explicit destruction on every exit path.
- Unused web/OLED icon representations and feature-specific assets compile out
  with their owning feature. LLM diagnostic scans and calculations no longer
  run when their debug output is disabled.

### Fixed
- MQTT command callbacks can no longer race client stop/destroy, and BLE stack
  teardown resumes safely after a partially failed controller or host phase.
- ESP-NOW registry writes are atomic, persisted metadata is bounded and safely
  migrated, fixed-width wire strings are terminated before use, and topology
  collection rejects unexpected, duplicate, late, or internally inconsistent
  frames.
- Filesystem permission metadata now uses canonical paths and capability scope;
  presentation capacity reads use generation-fenced snapshots while admission
  decisions remain fresh.
- Sensor and RTC shutdown paths no longer force-delete C++ tasks that may own
  locks. Multi-bus discovery, presence polling, FM seek completion, OLED bus
  ownership, and sensor health attribution use the configured physical bus.
- G2 health history deduplicates samples across the live series and its graph
  no longer draws a false vertical spike at the newest point.
- Recovery networking retains live resources after a partial stop failure and
  refuses a new start until teardown can safely finish.

### Security
- Browser file responses install restrictive content security and no-store
  policies before streaming; SVG files receive an opaque origin so embedded
  scripts and authenticated same-origin requests cannot execute.
- Authentication consolidates credential-roster reads, removes redundant path
  probes, lazily resolves command admin status, and derives an entered PBKDF2
  password only once when checking multiple credential forms.
- Repository ignores now cover serial captures, Bluetooth snoops, private
  signing material, and internal security-review documents that may contain
  credentials or exploit details.

## [0.99.92] - 2026-08-26

The largest release since the OTA work, and most of it is things that were quietly broken. The glasses get a real QWERTY keyboard and stop inventing taps out of app-lifecycle traffic, `closewifi` stops crashing the board outright, recovery OTA grows past the FeatherS3 to four boards, `memreport` measures what it used to estimate, dictation works from the glasses instead of only the on-device screen, a corrupt config file is quarantined instead of deleted, and credential redaction in the audit log fails closed instead of falling back to the raw line.

### Added
- Text entry on the glasses is a real QWERTY keyboard. A 288x144 key grid drawn as four bands beside a seven-row navigation list (Cancel, Done, the four arrows, Mic and Keys) covers the whole character set across three pages with no list rebuilds, and a double-tap on the ring selects the highlighted key. It replaces the old six-group cycling keyboard, and a measured canonical action now takes 147 ms against 246 ms for the one-tile surface it replaces. If the four-band push does not go through, the pad falls back to a single image and then to the legacy grouped character list on its own.
- Dictation is no longer tied to the on-device screen. The keyboard's Mic row opens a speech page on the lens (GET READY, SPEAK NOW, TRANSCRIBING, auto-stopping on silence, tap Mic to cancel) and the transcript lands in the field being edited. Each surface drains only its own transcript, so an on-screen session and a glasses session can no longer take each other's text, and a secret field refuses dictation outright and renders the row as "Mic disabled". The host transcript timeout went from 15 to 90 seconds to cover a voice fetch plus a cold model load on the co-processor, and arming now fails with `host not present`, `host stale` or `host not ready` rather than recording audio nobody will ever transcribe.
- Recovery OTA works on four boards instead of one. `feather_esp32_v2` and `qtpy_esp32` join `feathers3` and `feathers3_fe` in the board registry, each carrying its own board id, layout id and version suffix together in the manifest, so a 16 MB image cannot be staged onto an 8 MB board even though the two 8 MB layouts are byte-identical. The classic ESP32 boards also get a UART0 recovery console, since they have no USB-Serial/JTAG peripheral to fall back on, and the recovery power interlock is now selectable per board rather than assuming a fuel gauge exists.
- `memreport` reports measurement rather than arithmetic. One section is cumulative allocation traffic — attempts, successes, failures, fallbacks and per-tag DRAM and PSRAM bytes from a live tracker — and the other measures every task stack and control block off the allocator in a single heap walk. It used to fold hardcoded "FreeRTOS ~8192" and "WiFi Driver ~32768" credits into a supposedly measured total while summing no stacks or control blocks at all, hiding a 24 KB shortfall and dropping 20,992 bytes of live heap on a minimal build. TOTALS now prints actual DRAM used, allocator metadata, what was attributed, and a signed unattributed residual that is never padded to zero; when the task snapshot cannot be taken it says "NOT MEASURED this run" and asks you to run it again instead of printing zero as though it were a reading.
- R1 firmware 2.2.9.0003 is recognised as its own profile with a per-primitive capability list, so an operation the connected ring cannot serve settles immediately as unsupported instead of arming a transaction whose only possible outcome is a timeout. The web health page follows: `Poll Now` renders disabled with the reason and the logging line reads `passive/on-demand` rather than a fake poll interval, and `/api/health/action` names the missing capability and states that no command was sent, replacing a flat "ring is not connected" that was never true.

### Changed
- A critical config file that fails the boot JSON check is renamed to `<path>.corrupt` and left on flash instead of being deleted. Deleting it turned "corrupt" into "absent", which every load gate treats as the legitimate first-boot case, so the next save wrote defaults straight over a file that was still recoverable — for `users.json` that meant losing every account with nothing to seed them back. Anything that assumed a clean absent-file state after a bad boot now has to cope with the quarantined copy, and with the flash it occupies.
- `dictate` is no longer a command anyone can type. It moved off the command registry onto the authenticated UART control plane, is claimed before the command dispatcher runs, and the host daemon must advertise `dictate hostready v1` against its exact login epoch after every login or the firmware refuses to arm. Nothing outside an authorized co-processor session can invoke it at all, and a build without dictation answers plainly instead of falling through to the CLI.
- The Pet app is gone with no replacement: `g2pet`, its Apps launcher row and `/system/pet.json` are all removed. The on-lens transport test bench and its `g2probe` and `g2imgprobe` commands now exist only in builds made with `ENABLE_G2_TESTSUITE=1`, so without the flag the System launcher has no Tests row at all; scripts calling either command must check for it or build with the flag.
- The NTP server and timezone offset moved out of the WiFi settings module into their own `system.time` clock module. The timezone reverted on every reboot on a build with the radio compiled out, because both settings lived inside the WiFi block and had no row to persist through — even though a timezone is perfectly meaningful with an RTC and a manually set clock. The `ntpserver` and `tz` commands are unchanged.

### Fixed
- `closewifi` could crash the board outright, jumping to a garbage address assembled from ASCII bytes of a JSON buffer. Disconnecting the station is not a power-down: it clears only the station bit, so from the combined access-point mode a previous ESP-NOW session leaves behind, the radio stayed powered with a hidden channel-parking access point still beaconing while the command cheerfully reported "WiFi off." Switching straight to off was worse, destroying both network interfaces while an access-point-stop event was still queued, so its deferred cleanup ran against memory already reused. The access point is now dropped as a real mode change, the stop event is given 150 ms to drain, and only then does the historically safe station power-down run. `radiopower off` had the same shape and the same fix, and teardown no longer deinitialises the driver underneath a live ESP-NOW send, nor changes mode with sensor polling still in flight.
- The glasses stop inventing taps. Every lens gesture used to be guessed from a heuristic read of one byte channel that 2.2.9 captures prove is app lifecycle, not input — wake-word beacons and app-switch snapshots were read as user taps and display-off teardowns, dismissing pages, exiting text views and tearing down containers with nobody touching the device. Gestures and terminal events now come only from the typed event channel, and the grace windows and 150-370 ms beacon workarounds built on top of the old misreading are gone in favour of one reducer fed by real exit events, a debounced ownership loss, BLE disconnect or a 60-second safety fallback.
- Several WiFi controls had never worked at all. The web Settings "Save and connect" button posted a verb that does not exist; both Connect buttons and every scan-result Select button did nothing when clicked, because their inline handlers were double-quoted and contained double quotes; on-device "Forget network" failed every single time, because it quoted the name and the handler matched the quotes as part of it; a 32-character SSID could never join, ever, because the copy into the driver's fixed-width field reserved a terminator it does not use and handed over 31 characters; and `wifiadd "My"Net" pass123` silently stored the wrong credentials outright, while an over-long SSID or password was refused with "saved-network list is full", the wrong reason entirely.
- The recovery access point had been refusing to start on the 16 MB FeatherS3 since the partitions grew on 16 August: three of the eight layout constants in the recovery preflight described a partition table that no longer existed. A device that needs recovery stays dark, which makes it invisible at the worst possible moment. The updater and the application now compile one tracked partition table chosen by board and flash size, and every candidate-image size check reads the running partition table instead of a hard-coded slot offset that matched no current layout — one that under-reported the real slot on 16 MB boards and over-reported it by roughly 650 KiB on the 8 MB Feather V2, letting an oversized image pass validation and then die partway through flashing.
- `otaupdate confirm` refused for want of power on every routine update on the voltage-only battery boards, because the battery percentage it tested is never populated on that path — the check was always `0 >= 30` — so `force-power` on every single update had become muscle memory. On a board with no battery subsystem at all it refused permanently after the first thirty seconds of uptime, demanding fresh power telemetry the hardware cannot produce. Power is now judged from voltage where a cell exists, treated as external power where none is fitted, and skipped entirely on boards with no monitor.
- One corrupt `debug.json` plus one flag change silently flattened the operator's entire debug-flag set, because the writer rebuilds the file from RAM and RAM after a failed read holds nothing but compiled defaults. The notification policy file had the same hole, committing all-zero masks that were byte-identical to "no policy file", so the next per-kind write erased every override. A password change on a user whose settings file would not parse wrote a file containing only that password, destroying every other per-user setting and, on the gamepad path, the account's own login hash. A corrupt `boot_anchors.json` collapsed sixteen anchors to one. All of these now refuse the write, preserve the file and raise a corrupt-config event.

### Security
- Credential redaction in the command audit log now fails closed. `wifiadd "My Net pass123` with an unterminated quote swallowed the rest of the line as one token and `wifiadd "My"Net" pass123` shifted the masked position onto an SSID fragment — both returned the raw line, password included. Whenever tokenization up to the masked position is ambiguous, the log now records the verb plus `***` and nothing else. `usersync` left passwords readable by the same class of bug and was caught by nothing downstream; dictation results and failures used to write the transcript and the host's reason into the audit trail verbatim and are now reduced to the operation, a hex id and `***`.
- The plaintext WiFi password was written into the debug queue on every connect attempt, and that queue lives in PSRAM — a probeable external chip on boards where flash encryption is off. The password now prints as a length only, the SSID prints bounded so it cannot run off a full-width field into the adjacent key, and the deferred Bluetooth login job that also carries a plaintext password is now a hard internal-DRAM requirement instead of a preference that could spill outward under memory pressure.
- Basic Auth decoding sized a heap allocation straight from the attacker-supplied header length; the header is now bounded to the protocol's real ceiling, parsed in a stack buffer, wiped on every exit path, and rejected outright if the decoded payload contains an embedded NUL rather than being silently truncated. Dictation results and failures were previously accepted from any logged-in UART session, and an over-long Bluetooth write ran as a silently truncated command — the copy stopped at 511 bytes and executed whatever prefix fit. The whole record is discarded now, and the session is told exactly why.

## [0.99.91.1] - 2026-08-19
A memory release for the classic ESP32 boards, which have no second heap to fall back
on when internal RAM runs out. About nineteen and a half kilobytes of internal DRAM
were handed back on the Adafruit Feather ESP32 V2: free memory at boot went from
137,599 to 157,151 bytes and the resident internal footprint from 64,520 to 45,760.
Nothing was moved on faith - every buffer was checked against interrupt, DMA,
early-boot, spinlock, cache-off and secrets rules before it left internal RAM, and the
result was measured on hardware rather than estimated.

### Changed
- Large buffers that are only ever touched by ordinary tasks now live in external PSRAM: the system event ring, the UART link's frame, reply and status buffers, the ESP-NOW address scratch used at thirty-seven call sites and its topology streams, the notification preference cache and app sinks, the CLI confirmation state, the on-screen file browser's render data, and the R1 transaction history. The one UART buffer that stays internal is the wire buffer, because the driver copies it out from inside a spinlock where PSRAM cannot be read.
- Reading back the event history no longer holds the ring's lock for the whole fetch. It copies four entries at a time instead, which is what makes the ring safe to keep in PSRAM, and the count of entries lost to overflow stays exact across the chunks.
- The R1 ring's protocol debug scratches, worth 4.7 KB, are allocated only while the protocol debug gate is actually open and released when it closes, instead of sitting resident for a session that may never turn debugging on. Decoded health records still never touch PSRAM, and the boot self-test borrows its working memory from PSRAM and gives it straight back.
- ESP-NOW peer buffering and the mesh retry queue were deleted. Neither had a caller left; `espnowmeshstatus` reports the same JSON it always did.
- Constant tables that were being copied into RAM at startup now stay in flash, including the audio codec's pointer tables, the log file-path strings and the on-screen Bluetooth text seed.

### Fixed
- ESP-NOW is switched back on. A test build for the language-model work turned it off and the resulting configuration was never linked, so the feature was absent from a build that reported it as present.
- The two file-transfer buffer sizes are declared once and shared, ending a mismatch where one translation unit and the web server disagreed about their type.

### Security
- The on-screen ESP-NOW remote-login form wipes the username, password and command on send, on cancel, when it opens and when it is initialised, and the send path clears its own command buffer as well. Cancelling out of that form used to leave the typed password sitting in memory indefinitely.
- The deferred Bluetooth login job now demands internal memory for its working copy, so a plaintext password can no longer land in PSRAM, which is readable off the chip.

## [0.99.9] - 2026-08-19
The largest release since the OTA work, and mostly about identity: who issued a
command, over which interface, and whether that session was still alive by the
time the command ran. Every transport now carries a session epoch and refuses
work admitted by a session that has since died. Around that, the Raspberry Pi
co-processor becomes a first-class part of the device - it answers language-model
prompts, transcribes dictation, reports its own fan and temperature and can
correct a dark-boot clock - the Android app becomes a notification sink over
Bluetooth, and a rewritten redaction pass stops credentials leaking into logs,
audits, exports and mesh frames.

This release also grows the application partition, so it has to be installed over
a cable rather than over the air.

### Added
- Sessions can now be addressed by name. `login <user> <pass> [serial|uart|display]` and `logout [serial|uart|display]` act on the interface you name, the bare form acts on the interface you typed it on rather than always on the serial console, targeted forms are accepted only from a named serial, UART or display session, and five failures in a row cost sixty seconds. `whoami` answers with your name, your role and the transport you are on, an unauthenticated serial console says so plainly, and guest is now a real named view-only role that can do nothing but log in, log out and ask who it is.
- The Raspberry Pi co-processor is controlled from the device. `cm5 power` replaces `hostpower`, `cm5 fan` reports temperature, PWM, RPM and health and takes quiet, auto or max, `cm5 heartbeat` gives the Pi a presence lease so the device knows whether the host is starting, ready, busy or degraded, `cm5 time set` lets a Pi with a synced clock finish a dark boot and nudge an already-set clock only when it is more than two minutes out and was not set by hand or by NTP, and `cm5 status`, `cm5 capabilities` and `help cm5` describe the link.
- The language model can now run on the Pi instead of on the device. Models are named `<source>:<name>` and come from one registry, the default build ships the feature with the Pi source on and the on-board PSRAM engine compiled out, and the web `/llm` page with its dashboard card and nav link, plus the OLED menu of Ask, Guided, Switch and Unload, all follow whichever backend is selected. Streamed answers are idempotent by sequence number and are given up on by a sixty-second stall watchdog and a two-minute selection watchdog rather than hanging.
- Dictation from the on-device keyboard. A MIC page records what you say, shows the elapsed seconds and input level while it runs, hands the audio to the Pi and types the transcript back into the field, reporting `Transcribing...` and then a named reason if it fails. The recording is deleted once it has been delivered, a result is only accepted for the display session that asked for it, and the keyboard's maximum entry grew from 32 to 128 characters.
- The Android app is a notification sink. With `notifydeviceapp` on, which is the default, notifications are delivered as `#NOTIF` lines to authenticated Bluetooth sessions, capped just under two hundred bytes, honouring each user's per-kind level floor and mutes, and `notifstats` counts what was sent to the app and what was dropped.

### Changed
- Serial, UART, Bluetooth, web, the on-device screen and the glasses each carry a session epoch, and a command is refused with an error ending "before command execution." if the session that admitted it died first, if a `*requireauth` policy flipped underneath it, or if the glasses' voice authority changed. A command could previously be admitted under one identity and execute under another, or execute after the session that authorised it was gone. Any whitespace is now a command separator too, so a tab no longer slips past authorisation.
- A confirm prompt belongs to the session that opened it and is answered as an addressed reply, with the caller's rank re-checked when the answer arrives; someone else's "yes" is now an unknown command rather than a confirmation of your file deletion, user deletion or factory reset. Machine transports - UART, MQTT, automations, the glasses, Bluetooth and `/api/cli` without the interactive flag - cannot open or answer prompts at all, help renders for them without holding a slot, and log suppression while help or a prompt is on screen is now serial-only, with security, auth and error lines still passing.
- A command that failed says so on every interface it can reach: `/api/cli` answers HTTP 400 on an error result, MQTT reports its ok field honestly, the UART link says "Error: command failed" and voice says the command was rejected. Those surfaces previously could not tell a failure from a success, because the real result was discarded before it got to them.
- Operations that take time now queue and tell you where to watch them. `ringscan` answers with a queued scan and points at `ringstatus`, `ringconnect` says queued and stamps pairing authority on every call, and `g2recover` answers "repair queued - use g2status"; all three used to report inline and hold the console while they worked. `ringconnect` also waits up to ninety seconds for a real glasses recording or speech session instead of declining outright.
- WiFi has a single radio owner. `closewifi`, `wifidisconnect`, `radiopower off` and `openespnow` now fail with an explicit busy error instead of fighting a scan that is already running, scans release the driver's result list before returning, a failed scan says why on every surface rather than showing an empty list, each connection attempt gets 25 seconds instead of 12 with power save off during the handshake, and `closewifi` was reordered so a busy radio leaves the web interface usable.
- The application partition is half a megabyte larger on five of the six layouts, which buys back the room the year's features have eaten. This release must therefore be installed over a cable, speech-recognition boards must re-flash their model blob as well, and only a provably blank data region is auto-formatted so your files survive. NVS is untouched, but the OTA tooling and the recovery updater still assume the old slot size and were not updated in this release.

### Fixed
- Bluetooth sessions are properly separated from each other and from the rest of the device. A Bluetooth `login` was re-serialized into a command whose last word was read as an interface name, so `login alice hunter2 display` could mint a session on the on-device screen; replies were broadcast, so every connected peer saw every other peer's output; a reply could land on a connection id that a new peer had since been given; and decrypted frames or queued commands from a peer that had already disconnected still executed. Logins now take a native quote-aware path with the password zeroed after use, replies are point-to-point, and every connection carries its own epoch.
- Recordings no longer lose the ends of words - "potato" came back as "potat" - because the discard threshold was an absolute level rather than one measured against the noise floor. Auto-stop behaviour is unchanged. Separately, `micsource` could latch a preference of the glasses while the on-board microphone was actually the active source for a whole session, which is why some recordings came back around −25 dBFS.
- Two ways to end up with a device that will not come back are closed. `esptool erase_flash` left a board that could not boot, because a completely blank filesystem partition was read as corrupt instead of being formatted once; and a power cut during first-time setup locked the device out permanently, because the user database was written before the credential that opens it. Setup now writes the credential first and withholds the user database with an explicit error if it cannot, so setup simply re-runs on the next boot.
- The language-model surfaces stop misreporting themselves. All seventeen `llm*` setting commands wrote the wrong field, because their table was indexed by position after two rows were prepended to it. The result endpoint split multi-byte characters and emitted invalid JSON on control bytes, which left the web client polling forever, and truncated a fast answer to a single 511-byte window. The glasses viewer cut every turn at 127 bytes and wrote past the end of its buffer. Prompt casing flipped ordinary words, so "How do" was sent as "how Do".

### Security
- Redaction was rewritten to work on tokens with whitespace awareness rather than by matching text, and is now applied everywhere a command or its result is recorded or echoed: exec traces, unknown-command echoes, automation logs and exports, glasses hijack logs, Bluetooth, serial and UART logins, `/api/cli` bodies, feeds and batches, the on-device echo and result, and every ESP-NOW frame, log, event and stored record. Previously a tab character bypassed every rule, a command spelled `loginXYZ` dodged the login rule, MQTT logged the broker password, and `automation list` printed stored credentials verbatim. Automation exports now fail closed on a malformed file instead of dumping it, MQTT logs a byte count rather than the payload, and `testencryption` and `testpassword` print lengths and a verdict only.
- ESP-NOW command, response and stream frames are accepted only when they are session-encrypted and come from a paired peer, so plaintext frames from older peers are dropped rather than executed. Mesh routing driven over MQTT is admin-only and goes through the authorized command registry with escaped JSON, on its own task rather than the MQTT one.
- Role lookup fails closed: an account that cannot be resolved is treated as anonymous rather than as an ordinary user, which is exactly how the web guest gate could previously be escaped, and the same lookup now backs command authorization, the nav bar and file access. Session lists show only an eight-character prefix of a session id, and revoke accepts that short form, so full identifiers are no longer written where another authenticated user can read them.

## [0.99.89] - 2026-08-11
The glasses answer "Hey Even" with no phone anywhere in the loop, a Linux
co-processor can drive the device over a wire, and the microphone pipeline stops
losing audio it used to lose silently. The firmware now plays the phone's part in
the glasses' own voice flow, a new UART machine channel gives a co-processor its
own logged-in session for commands, audio and host power, and recording moved off
a single boolean onto a state machine that still finalizes a WAV when the source
disappears mid-capture. Settings also lose the ability to erase themselves after
one bad read.

### Added
- The glasses answer "Hey Even" without a phone. The firmware now plays the phone's part in the native voice flow: a wake opens a session, a heartbeat holds the listening card open, replies stream back as they are produced, and an idle exchange exits itself after a minute. `g2evenai` drives all of it, wearer dismissals ride a small priority queue ahead of general traffic so a burst cannot drop one, and a wake that arrives with no host to answer it is declined outright so the glasses fall back to their own no-phone timeout instead of sitting on a listening card nobody is listening to.
- A wake with a logged-in host attached starts recording on its own and tells the host everything without a round trip: the saved file path when the recording auto-stops, the wake, claim, first-audio and endpoint timestamps with the sample count, a cancellation notice delivered three times with retry, and a stream-complete marker. The capture is endpointed by voice activity and bound to the wearer who woke it.
- A Linux co-processor can now drive the device over a wire. `uartlink` brings up a machine command channel on dedicated UART pins: newline text commands run through the normal dispatcher under their own transport and audit source, and a framed binary lane shares the same wire for audio and events without ever interleaving with a text reply. The channel has its own session - in-band `login`, `logout` and `whoami`, its own lockout and idle window - and `uartrequireauth` and `uartlinkbaud` tune it. The IDF console moved to USB-Serial-JTAG to free the port.
- `voicefetch` sends a finished recording to the host as framed binary with byte and frame totals and a whole-file checksum, and an opt-in live stream tees an in-progress capture to the host in real time. The live tee is a shadow: it can abort itself if it falls behind, but it can never delay or damage the recording it is copying.
- `hostpower` changes the Linux host's power profile and asks it to reboot, halt, suspend or sleep for a set time. Requests carry their own ids through an acknowledged state machine and are reconciled afterwards against the host's boot identity, so a lost final acknowledgement is completed rather than executed a second time, and an outcome that stays ambiguous fails closed until an operator runs `hostpower recover confirm`. The destructive verbs need super-admin and a confirmation on the same line.
- `micrecord start` gained `vad <ms>`, which stops the recording after that much silence, and `trim`, which tracks the ambient floor from both ends and drops the room tone before you started speaking. A capture owned by a live voice exchange also keeps up to 1.2 seconds of audio from before it was told to start, recovering the words spoken in the gap between the wake and the microphone being claimed, and a capture that never latches onto speech records straight through instead of producing a stub.
- Recordings can carry a caller's own 64-bit token. `micrecord startid`, `statusid` and `stopid` plus `micdeleteid` let a host start, watch, stop and delete exactly the capture it owns, filenames are derived from the token, a completion history ring remembers results after the fact, and a delete matches an exact path only.

### Changed
- Recording is a five-state machine instead of a boolean. Starting, capturing, stopping and finalizing are separate states behind one finalizer and one serialized open/close lock, with a non-blocking hook for a source that vanishes - so glasses that drop mid-recording now leave a properly finalized WAV where they used to leave a corrupt one. A reboot drains an in-flight recording before restarting, a factory reset refuses to run over one, a failed capture says exactly why and removes the unusable partial file, and the wake-word engine waits for a busy recorder instead of seizing the microphone or reviving one that a lost source had already shut down.
- Microphone-over-glasses statistics mean something now. `gap_events`, `lost` and `stalls` are read from the real per-packet counter in the stream trailer instead of being guessed at, a delivered-rate watchdog marks a recording degraded when delivery sinks below seventeen packets a second and seals that flag into the result, and captures hold the Bluetooth link at its fast interval for their duration because the glasses' idle power state halves mic delivery. Ring reconnection is held off while a glasses capture is running, and interval readouts finally show real milliseconds (15.00, not 15.15).
- Boards build in isolation. `tools/build_board.sh <board>` builds into its own directory with its own configuration, so switching boards no longer means a full clean first, and every successful build drops a manifest of the resolved flags, sizes and source commit it was made from. The blank-filesystem restore target now exists on every board, with the multi-device port guard extended to cover it.
- Flash and memory headroom for the smaller boards: NeoPixel is a real feature flag whose commands, icon, settings and screen rows compile out together while the shared power rail stays asserted so I2C and STEMMA still work, the XIAO S3 carrier profile drops the screen, sensor layer, maps and web extras, voice phrases moved out of every command table into one speech-owned route table to reclaim about eleven kilobytes in builds without speech recognition, and SD cards mount fastest-first at 16 MHz with a full bus reset between attempts.

### Fixed
- Settings can no longer erase themselves after one bad read. Saving now refuses to rebuild settings.json from memory when this boot never successfully loaded the file, and refuses to overwrite an on-disk file it could not parse - previously a single failed read was flattened into compiled defaults, silently destroying Bluetooth pairings and the ESP-NOW mesh configuration. A refusal is logged, raises a system event, and leaves the file intact for recovery. The firmware-version stamp inside the file is now rewritten one key at a time with the rest byte-preserved, so the settings-carried-over notice fires once per update instead of on every boot.
- The raw glasses recorder stops losing its first packets. It wrote the SD card directly from the Bluetooth callback and lost two packets every session, deterministically; packets now land in a PSRAM ring drained in the background, and stopping flushes the staged tail and reports the ring counters.
- `openble` no longer crashes the device with a double free. The server and client roles were fighting over the radio because neither `openble` nor `closeble` recorded which role was actually wanted, so a client reconnect intent survived into server ownership; the desired role is persisted now, `closeble` hands the radio back to the glasses client, and a vendored Bluetooth patch clears the library's static client alias on destruction, which was the other half of the same crash.
- The ring's clock is set to your time zone rather than UTC. Time sync sent an offset of zero, so the ring keyed its daily pages to the wrong midnight; the configured offset is sent now and an out-of-range one is refused. Daily parsing also labels day and latest-reading timestamps by what they actually are instead of inventing 1970-era times when it guessed wrong.
- The glasses' voice protocol is parsed the way the stock app actually speaks it. The response command id is two bytes and is 161, not the 12 it was being read as; the heartbeat, the real configuration message shape and the shared command prefix were corrected against captures, and self-test vectors lock every one of them byte-for-byte.
- Login auditing works on a device with no web server. It lived inside the HTTP code, so headless builds lost the audit trail on every other transport, and the stub that stood in for it passed its arguments in the wrong order. Every transport now goes through one canonical front door.

### Security
- Every voice exchange is bound to the connection that started it. A wake mints a 64-bit exchange id tied to the temple that sent it, the Bluetooth connection generation and the host login epoch, and every later message is checked against that binding: an exit is honoured only from the exact connection generation that delivered the wake, an in-flight reply re-checks the session between fragments and cancels if the exchange has gone terminal, and the older untagged commands fail closed and terminate any live exchange rather than acting on someone else's.
- A UART host's session is fenced to its login. In-flight transfers stop at the next frame boundary when the host logs in again, serial-console login and logout are rejected over the link, UART sessions appear in the session list and are revoked along with their user, and a UART session can never become a lens's persistent paired-by owner.

## [0.99.82] - 2026-08-06
Observability and safety work on top of the OTA release. Signed updates now have
their own event group instead of a single catch-all, changing the recovery
credential needs someone physically at the device, the recovery updater narrates
the multi-minute parts of a transfer instead of going silent, and cable-flash
targets say which board they are about to write.

### Added
- Firmware updates are now their own event group. `Firmware & OTA` joins the eleven existing groups and carries ten kinds: credential changed, upload started and finished, staged, staging rejected, trial started, accepted, rolled back, recovery entered, and the general transaction result. Each one shows up in notifications and can be muted or forced per user like any other event, and automations can trigger on them individually.
- Setting or clearing the recovery credential now raises an alert naming which of the two happened and who did it. The command log could not tell them apart, because it redacts everything after the verb and renders both as `otapin ***`.
- The recovery updater says how long the slow parts will take before starting them, then prints progress every ten percent and a completion line. Writing a five megabyte image takes one to three minutes, during which it previously printed nothing at all and looked hung.
- Cable-flash targets print the port they are about to write, and refuse outright when more than one USB serial device is attached and none was named. `idf.py -p` never reached these targets - it was accepted and discarded - so with two boards connected they would silently write whichever one answered first.

### Changed
- `otapin` is restricted to the physical serial console. It decides whether the recovery updater will bring up its network at all, so a hijacked super-admin session could previously take recovery offline from anywhere. Everything else in the update lifecycle still works remotely; only changing the credential now needs physical presence.
- The recovery web page keeps the result of an install where you can read it. The status poller used to overwrite it a second later, so the one line that said whether the update worked was the line guaranteed to disappear.
- The recovery web page warns before the image transfer that it takes minutes and reports nothing until it finishes, and shows elapsed seconds while it runs.
- A command context with no explicitly assigned origin is treated as a web request rather than a physical serial one, so the two commands that accept only serial fail closed if a future transport forgets to identify itself.

### Fixed
- A rolled-back image now really does appear in `otastatus`. The 0.99.81 release notes said it did; it did not, because the boot path consumed the breadcrumb before an operator could ever read it. The record is now kept until the next rollback replaces it, and is still logged only once.
- `otastage` no longer tells operators of an already-provisioned device to go and set a credential they set months ago, and the two commands that genuinely need one now name the serial console in their error.
- The recovery updater accepts a request while another operation is running by refusing it immediately rather than waiting a second first. It runs on a single task, so that wait stalled every other connection before failing anyway.

### Security
- Both setting and clearing the recovery credential are refused from the web UI, Bluetooth, MQTT, ESP-NOW, voice, the on-device screen and the glasses. This is a deterrent rather than a boundary: physical access still allows a full reflash, and only flash encryption with secure boot makes that a real barrier.

## [0.99.81] - 2026-08-05
A follow-up to the OTA release that closes the gaps found by actually provisioning
devices with it. The biggest one: first-time setup was being rolled back. A freshly
cable-flashed image serves a probation that it can only clear by finishing startup,
but the setup wizard blocks waiting for a human, so an operator who read the menu
slowly blew the five-minute deadline, the image was marked aborted, and the device
came back to the recovery updater needing a full re-provision. Reaching the wizard
now accepts the image outright, which proves more than the probation would.

The recovery updater also stops being an open console. Once a recovery credential is
set, the serial console requires an `unlock` before it will accept anything
destructive, and both the console and the network interface share one per-peer
throttle that turns repeated failures into escalating lockouts. Provisioning got
simpler too: a blank filesystem image is now built on the host and flashed like any
other partition, so the special `formatfs` build that existed only to wipe storage is
gone entirely.

### Added
- The recovery serial console requires authentication once a recovery credential is set. `unlock <credential>` opens the session; `setpin`, `apply`, `allowdowngrade confirm` and `resetjournal confirm` are refused until it succeeds. `status`, `help`, `reboot` and `cancel` stay open so a locked-out operator can still see state and back out of a bad transfer.
- Failed credential attempts feed a per-peer leaky bucket shared by the network interface and the serial console: five failures inside ten minutes lock that peer out for thirty seconds, doubling to thirty minutes, with a global backstop and a separate lockout per station so one attacker cannot deny service to everyone. Blocked-peer and failure counts are reported in the recovery status JSON.
- `help` (or `?`) in the recovery console lists every command with its arguments, and an unrecognised command now says what was typed and points at `help` instead of failing silently.
- A trial image that gets rolled back now leaves a breadcrumb naming which check rejected it - setup timeout, loop stall, health timeout, supervisor allocation failure, or a refused OTA journal - along with how long it had been running. All five previously arrived as one indistinguishable rollback, and the image itself is destroyed by the rollback, so there was nothing left to inspect. It appears in `otastatus` and is written to the durable event log.
- A `factory-flash` build target programs just the recovery updater and touches nothing else, with the same refusal on flash-encrypted builds that the other partition targets already had.
- Host-side unit tests for the authentication throttle compile the real device source and cover paced guessing, lockout escalation, slot eviction, attempts with no credential set, and the constant-time comparison boundaries.

### Changed
- Provisioning now flashes a blank LittleFS image built on the host, so the separate `formatfs` firmware variant that existed only to erase the data partition has been removed along with its command. The migration tool warns that the data partition is replaced rather than formatted on a later boot.
- On flash-encrypted builds, `littlefs-flash` refuses to run rather than quietly writing a plaintext filesystem image to a partition the device will only read as ciphertext.
- The recovery HTTP server accepts request headers up to 2 KB, so browsers that send large cookie or header sets no longer get a 431 on the upload page.
- An upload or apply request that arrives while another OTA operation is already running is refused straight away instead of waiting a second first. The recovery server runs on a single task, so that wait stalled every other connection - including status and cancel - before failing anyway.

### Fixed
- First-time setup no longer trips the OTA probation deadline. Reaching the interactive setup wizard, with the filesystem confirmed mounted, accepts the running image immediately - the wizard can only be reached on a cable-provisioned device, because an OTA-delivered image arrives on a filesystem that still holds its user database.
- Recovery URL matching stops at `?` or `#`, so a request with a query string reaches the handler it names instead of falling through to a 404.
- A recovery peer whose address could not be read no longer shares a throttle slot with the peer at address zero.

### Security
- The recovery console's destructive commands are no longer reachable by anyone with a USB cable once a credential is provisioned. This is a deterrent, not a boundary: physical access still allows a full re-flash, and only flash encryption plus secure boot make that a real barrier.
- A failed unlock attempt does not refresh the recovery updater's activity timer, so a guesser cannot hold the recovery session open indefinitely by typing wrong credentials.

## [0.99.8] - 2026-08-05
This release adds signed over-the-air updates with a recovery path that cannot be bricked. An opt-in partition layout puts an immutable, pure-ESP-IDF recovery updater in the `factory` slot and moves the application into `ota_0`. The recovery updater is the only thing that ever writes the application slot, and the bootloader falls back to it automatically whenever the application fails validation, so a bad image, an interrupted write, or a power cut mid-flash always lands on a device that can still be talked to. Firmware is authenticated by an RSA-3072 signature over a manifest that commits to the image digest, size, board, layout and version; the signature is checked when the image is staged, again before it is applied, and a third time inside the recovery updater before a byte of flash is touched, after which the written slot is read back and re-hashed. A new image then serves a 60-second probation and is rolled back automatically if it cannot prove it is healthy.

The R1 ring link was rebuilt around a single serialized owner that turns every ring write into a tracked transaction with a real acknowledged outcome, and the daily health history it collects is now merged, validated and stored encrypted on flash so it survives a reboot. ESP-NOW stops being a single-hop star: nodes now carry each other's traffic, so a peer that is out of radio range is reachable through a neighbour, and two devices that have never heard each other can pair and hold an encrypted conversation through a relay that cannot read a word of it. The glasses gained explicit, verifiable control over device-side settings, with the policy you asked for always reported separately from what the device actually confirmed.

The release also makes the device far less willing to destroy your data. A filesystem or NVS problem at boot is now reported and preserved rather than silently wiped, and three long-standing holes are closed: an unauthenticated remote crash reachable through the HTTP Basic auth header, a filesystem permission check that could be sidestepped by respelling a path, and session identifiers being written in full to a log any authenticated user could read.

### Added
- Signed recovery OTA, enabled with the opt-in `HW_OTA_LAYOUT=1` build on 16 MB FeatherS3 boards. The `factory` partition holds a recovery updater that owns the application slot; migration to the layout is a one-time cable operation that preserves NVS.
- `otawrite` streams a firmware image to the device over the encrypted Bluetooth channel. A dropped link no longer discards the transfer - the partial image is kept, and a later `otawrite begin` under the same size and digest contract re-hashes what is already on flash and resumes from that byte.
- Nine `ota*` commands cover the whole lifecycle: `otastatus` reports journal and image state, `otapin` provisions the recovery credential, `otawrite` uploads, `otastage` validates and journals a candidate, `otaupdate` applies a staged pair, `otarecovery` boots to recovery for a direct upload, `otacancel` backs out, `otaack` acknowledges a durable result, and `otaresetjournal` repairs the journal from serial.
- The recovery updater brings up a WPA2 SoftAP and an authenticated HTTP interface for uploading and applying firmware, and exposes the same operations on a serial console so bench work needs no network join. It refuses to start the radio at all until a recovery credential has been provisioned.
- `tools/ota` provides host-side manifest and bundle signing, reproducible bundle output, device backup and restore with integrity verification, and a build-time audit that refuses to flash unless the application and recovery updater were built from the same signing key and partition layout.
- ESP-NOW is now a real multi-hop mesh. Broadcast text and time sync flood the whole mesh and each node acts on a message exactly once, `espnowmeshroutes` shows what this node can reach and through which neighbour with hop count and path signal strength, and `espnowmeshrelay <0|1>` opts a node out of carrying other nodes' traffic while still using multi-hop for its own.
- Ring health-collection and low-power policy can be set from the `/r1-health` web page and the OLED R1 Health screen as Preserve, On or Off. The choice is saved and re-applied on every reconnect, defaults to Preserve so a first boot never changes your ring, and every surface shows the policy you asked for separately from what the ring reported back.
- R1 daily history is kept on flash under `/logging_captures/r1-health-history`, so trends and activity survive a reboot. Files are named with a keyed pseudonym rather than the ring's MAC address, are sealed at rest according to the capture-encryption setting, and are pruned to the newest 30 days.
- The G2 Health menu gained an Activity screen showing the day's steps and active, resting and total calories, along with how many of the day's 144 ten-minute slots the ring has actually delivered. The same figures appear on the web page.
- `g2control` sets and reports a persisted policy for the glasses' head-up display and native notifications, with a background worker that re-applies and verifies your choice across reconnects and reports the phase and reason in plain English.
- `g2nativeconfig` replays the official app's captured dashboard, notification and menu configuration messages, and `g2nativeconfig selftest` checks offline that the firmware still builds every captured message byte-for-byte.
- `healthstatus` now reports ring setup state and protocol profile, desired versus observed collection and low-power state, local logging status, typed daily history, and the state of the on-disk store, with `history`, `force-history` and `refresh-controls` subcommands.

### Changed
- Ordinary non-OTA builds are unaffected by the OTA work: the subsystem compiles down to about 800 bytes of stub commands that explain why OTA is unavailable, and costs no static RAM at all.
- Installing an older signed image is refused unless you ask for it explicitly. The device compares the candidate's version against what is installed and requires `allow-downgrade` to go backwards.
- Every write to the ring goes through one serialized owner task. Commands such as `ringquery` and the Poll Now buttons now answer with a transaction handle and the word queued rather than claiming the frame was sent, and each transaction ends in a real outcome: acked, verified, refused, timeout or disconnected.
- Connecting to the ring walks pairAuth, deviceInfo, time sync and advStart one acknowledged step at a time and fails outright if any step is refused, reporting which stage failed and why. Firmware-specific payloads are only used when the ring reports a profile that was actually validated; any other firmware is treated as read-only.
- Ring setup now requires a real host clock rather than adopting the ring's own time, so a dark boot can no longer push a 1970 epoch that would corrupt the ring's daily history buckets.
- History refresh is one coordinated sweep over heart rate, HRV, SpO2, sleep and activity instead of separate per-metric queries, skipped when a sweep already ran recently unless an admin forces it.
- Health Track is now Health Logging everywhere, including the `healthlogging` command, so it is clear this is HardwareOne's own local capture of ring vitals and is independent of whether the ring itself is collecting.
- `espnowmeshttl` now controls something real: it is the hop budget stamped on relay-eligible frames. The `adaptive` sub-verb and the `espnowmeshadaptivettl` setting are gone, because they toggled a mode no code ever read.
- Traffic returns to a direct radio link the moment a relayed peer becomes audible again, and fails over to a relay path when it goes quiet, with no manual step.
- Connecting to the glasses no longer silently rewrites their notification settings. Enabling native notification cards is now the explicit `g2notifenable` action, and `g2glasses` writes are refused unless the connected temple reports a firmware version the settings profile was validated against.
- A LittleFS mount failure no longer reformats the data partition, and an NVS partition reporting no free pages or a newer layout is no longer bulk-erased at boot. Retained files, WiFi credentials, BLE bonds and capture-sealing material are preserved and repair is left to an explicit tool.
- `oledbrightness` applies to the panel immediately rather than waiting for the next reboot or wake.

### Fixed
- The OLED no longer sits on a stale frame after a change made over CLI, web, Bluetooth or ESP-NOW, and a change that lands while a frame is already being pushed over I2C survives into the next frame instead of being swallowed. `oledflip` no longer leaves the screen black, and `oledtext` updates the message when you are already on the custom-text page.
- Ring notify frames are copied out of the Bluetooth callback and parsed on the owner task, keeping heavy work off the radio stack's small stack. The same change was made for glasses traffic, which is now reassembled across protocol frames and checked against the checksum of the whole message.
- Repeated or retransmitted ring frames are recognised and skipped, so a duplicate daily page can no longer be counted twice into the day's history.
- Trends and graphs can no longer show a mix of two days or two different rings, and the health sample series is protected against concurrent access so a graph render cannot read a series while it is being rewritten.
- A day is only reported as complete when the activity page is present and verified for the whole day; anything less is honestly labelled partial.
- Fragmented ESP-NOW messages report their true reassembled length instead of guessing from whichever fragment completed the set, and a broadcast that loops back to its sender is discarded instead of being shown as an incoming message from yourself.
- A peer restored from saved settings is no longer treated as something this node can currently hear, so sends to a paired but out-of-range peer take a relay path instead of a link that is not there.
- Cached glasses settings are wiped when a temple reconnects, and firmware version is tracked per temple, so one arm's values can no longer masquerade as the other's.
- `closeg2 full`, `g2deinit` and the automatic Bluetooth stack recycle no longer free the glasses' buffers and GATT client while a worker might still be using them; they report that teardown was deferred instead.
- Deriving the Bluetooth secure-channel key from a passphrase yields periodically so a handshake cannot starve other tasks and trip the task watchdog, and a failed derivation aborts the handshake rather than continuing with a zeroed key.
- The file APIs use the shared URL decoder, so filenames containing `+`, `#`, `%`, spaces or UTF-8 characters round-trip correctly.

### Security
- Fixed an unauthenticated remote reboot. An oversized HTTP Basic auth header decoded to exactly the size of the receiving buffer and wrote its terminator onto the stack canary, aborting the device - on a code path that runs before the login lockout and before any user validation, so it needed no credentials and was not rate-limited.
- Fixed a filesystem permission bypass. Paths were checked in whatever spelling the caller sent, so a path with no leading slash, a `.` segment, or surrounding whitespace matched no rule row and fell through to a permissive default while the storage layer still resolved it to the real file. Paths are now rebuilt from their segments before the permission lookup.
- Session identifiers are no longer written in full. The web CLI mirror, readable by any authenticated non-guest, carried the complete session cookie for every login, and an SSE diagnostic dumped the live session table under a debug flag that is on by default. The mirror carries no part of the session ID and the debug lanes keep only a short prefix.
- The OTA signing key never enters the repository. Build tooling passes only a key path and receives the signature through a temporary file, the generated OTA sdkconfig is ignored by git, and a missing key fails the build loudly rather than silently producing an unsigned image.
- No unverified byte can become bootable. The recovery updater verifies the signature before erasing anything, re-reads and re-hashes the written slot against the signed manifest, and only then sets the boot partition; a failed or abandoned upload leaves the boot selection untouched.
- Sensitive ring payloads are no longer written to logs. The device serial number, algorithm key material, NV-recovery blob and stored user demographics are reported as a redacted byte count instead of a hex dump.
- Ring and glasses writes that change device state now require authorization. `ringquery raw` needs admin plus an interactive confirmation for every SET and refuses a raw userInfo SET outright, and the generic `g2probe` escape hatch can no longer reach the services that mutate dashboard, menu, notification and device settings.
- A mesh time sync that would shift the clock by more than an hour is rejected once the device already has a time, so a stale or replayed frame cannot silently corrupt timestamps on logs and health data.
- Relayed ESP-NOW text from a device this node has never paired with and has no route to is dropped, multi-frame messages that are not end-to-end encrypted are refused, and pairing, heartbeats, route advertisements and the bonded remote-execution channel are single hop by design so joining a mesh stays proximity-scoped.

## [0.99.7] - 2026-08-03
This release turns the G2 lens into a more complete control surface and hardens the storage and Bluetooth paths underneath it. Maps now render as an interactive three-pane page with pan, zoom, recenter, GPS/fix status, and name search. The camera viewfinder can take snapshots, start or stop AVI recording, open settings, select FPS, and choose one of four tone maps. Image pushes automatically use bare-block LZ4 when it saves bytes, reducing BLE traffic for maps, camera frames, health graphs, and other lens visuals while retaining raw transfer for incompressible frames.

BLE recovery now treats repeated instant connection refusals as evidence of a wedged host stack rather than retrying forever. When no peripheral is linked and the worker is idle, the firmware records the failure and safely recycles Bluedroid. The same release closes a broad set of filesystem races: the global lock exists before the first boot-time file access, SD lifecycle transitions and long-lived handles are serialized, and optional radio-callback diagnostics drop work instead of blocking the host task.

### Added
- `g2glasses` reads and writes supported glasses-device settings, including brightness, auto-brightness, wear detection, display position, silent mode, and unit preferences, and reports the glasses' own acknowledgement.
- G2 Maps gains native move controls, live GPS/fix status, feature-name search, recentering, and highlighting alongside the rendered map.
- The G2 camera viewfinder gains Snapshot, Record start/stop, and Settings controls. Lens camera settings now expose FPS plus Linear, Balanced, Shadows, and Legacy tone mapping.
- G2 System Events is now a paged, wrapped snapshot of the recent event ring instead of an eight-row clipped live panel.
- G2 image tests gain bare-block LZ4 mixed-container canaries and a raw-versus-compressed benchmark.

### Changed
- G2 image transfer selects LZ4 `CompressMode=2` only when the compressed BMP is smaller; current verified glasses firmware paints the bare-block format, and raw remains the fallback. External protocol decoders must understand mode 2 when inspecting these pushes.
- Camera power work is allocated lazily, avoiding the permanent worker stack on builds that never turn the camera on.
- Health Track always resumes in per-day CSV mode and keeps its first sample due while waiting for the ring to reconnect.
- The checked-in build profile now targets the XIAO ESP32-S3 Sense: 8 MB flash, octal PSRAM, camera and microphone enabled, with I2C, OLED, and gamepad disabled. Bonded mode is enabled in that profile.

### Fixed
- Repeated G2/R1 connection failures now produce durable diagnostics, and a wedged BLE host can recover without rebooting the device.
- AVI start/stop is serialized across lens and web callers; short SD writes stop cleanly, final header patches are checked, camera shutdown no longer waits while holding the camera lock, and the web player can recover complete frames from an unfinalized clip.
- Filesystem locking now covers SD mount/unmount, camera and microphone captures, sensor logs, model loads, manifests, backups, and other long-lived file operations. Cross-core glasses settings snapshots and acknowledgements are read coherently.
- Health graph axes no longer turn synthetic backfill times into false wall-clock labels, jitter at minute boundaries, or show indistinguishable endpoints for a 24-hour window.
- Boot-folder promotion uses collision-proof names and never overwrites a prior capture; failed or unrecognized entries no longer make a folder look finished.
- Notification mute/force policy now covers all event kinds above index 127 and fails the build if the event list ever outgrows its mask again.
- The timezone is applied immediately after settings load, so early crash-history and boot-time file timestamps no longer appear in UTC while later logs use local time.
- The LZ4 encoder handles short inputs without forming out-of-range pointers, and its production image path remains bounded to the supported input size.

### Security
- Normal S3 board defaults now pin NVS encryption off as well as flash encryption off, preventing stale flash-encryption trial state from selecting HMAC key protection and burning an eFuse on an ordinary board.

## [0.99.6] - 2026-07-30
This release ends a heap mystery and lays the groundwork for flash encryption. The mystery: the web output mirror's trim loop had an off-by-one that let its string terminator land one byte past the buffer, zeroing the low byte of whatever heap block header sat next door - usually an lwIP connection block the web server allocates moments later - so the eventual free of that neighbour asserted deep inside the allocator, minutes or hours after the actual overwrite and nowhere near it. That is the crash the TLSF investigation had been chasing with the new crashlog. The glasses protocol's per-stream stats table had a smaller cousin: two tasks appending concurrently could both pass the bounds check, and the loser wrote a whole entry past the array.

The flash-encryption groundwork is config-only and changes nothing about a normal build: a dedicated `feathers3_fe` board variant carries the encryption trial config (AES-128, development mode, encrypted NVS, partition table at 0x9000) while the regular boards now pin encryption explicitly off, guarding against a stale setting from an encrypted build silently producing a bootloader that permanently encrypts whatever board it boots on. Every partition layout moves NVS to 0xA000 and gains the small key partition the encrypted build requires - inert without encryption, though the NVS move reformats it once (saved WiFi credentials re-enter on next connect).

### Added
- G2 Health graphs grew a time axis. Trends label hours into the ring's day ("0:00 / 12:00 / 24:00"), live views label local wall-clock time when the clock is synced and elapsed-from-start when it is not, and a graph with no honest time domain shows no axis rather than a misleading one. Labels are anchored to the data window, not the render instant, so a repaint never moves them.
- `feathers3_fe` board variant for the flash-encryption trial (config only - nothing burns fuses until it is deliberately flashed to the sacrificial board).
- `tools/command_registry.py`: generates docs/COMMAND_REFERENCE.md from the command registry source, and audits for drift - duplicate names, command tables never registered, commands invoked in code that resolve to nothing.

### Fixed
- Web mirror buffer one-byte heap overflow (see above) - the trim bound now keeps the terminator inside the allocation, in both append paths.
- Stopping the HTTP server from a command (`httpstop`, `closewifi`, radio power-off) while a web request was mid-flight deadlocked both sides for 60 seconds - the handler was waiting on the command pipeline and the command was waiting on the handler's task to exit - freezing every command surface (G2, OLED, MQTT, automations) with them. The stop now defers to the main loop when a request is in flight and completes a moment later.
- SSE fetch frames undercounted their fixed framing by 4 bytes, so payloads large enough to spill to the heap were truncated - dropping the blank line that terminates an SSE event and stalling the client's parse of everything after it.
- G2 protocol per-stream stats: lookup-or-append is now locked; concurrently recording streams could corrupt neighbouring memory (see above).
- G2 WiFi menu: the Auto Start toggle submitted `wifiautoreconnect` instead of `wifiautostart` - it appeared to do nothing while silently clearing the unrelated reconnect preference.

### Changed
- Board-defaults `=n` guard lines are now satisfied by sdkconfig's "# not set" form, so a guard no longer strips and rewrites sdkconfig on every configure.
- The in-tree sdkconfig now reflects the `feathers3_fe` trial build; plain-board builds recover automatically via the new board guards.

## [0.99.5] - 2026-07-30
This release is mostly about time. The firmware only ever applied the configured timezone as a side effect of NTP setup, so any boot that never joined WiFi silently rendered every "local" timestamp as UTC while claiming otherwise - dated capture folders, sensor-log day rollover, log-line prefixes, the date shown on the glasses, and the hour a TIME automation fired were all shifted. The timezone is now applied on every boot path. Underneath that, the five ways the clock can be set - NTP, the DS3231 RTC, manual `timeset`, the R1 ring, and background SNTP corrections - each hand-rolled a different subset of the chores that should follow a clock change (sync event, boot anchor, RTC write-back, scheduler wake, pending-timestamp resolution); those now funnel through one chokepoint so every source gets all of them. The ring earns a promotion out of this: it has a battery-backed clock of its own, so a boot with no other time source now adopts the ring's time, the connect ritual echoes the ring's clock back instead of stomping it with a 1970 epoch (which had been corrupting the day boundaries of the ring's own stored history), and once real time arrives a corrective push repairs the ring - and the glasses - automatically.

Two new subsystems ship alongside. First, a crash now leaves a note: a panic-time hook copies the assert text, faulting core and program counter, a backtrace, and a boot-phase marker into memory that survives the reboot, so the next boot can print what happened at the very top of its output (even when the device is boot-looping before the console comes up), append it to a persistent crash-history log, and serve it anywhere via the new `crashlog` command. Second, health captures are encrypted at rest by default: rows are sealed as they are written using a key minted on and never leaving the device, viewers you are authorized to use (CLI, web, display, glasses) decrypt transparently, and raw byte surfaces - file reads, downloads, ESP-NOW transfers - deliberately ship ciphertext, with `capturecrypt export` as the explicit plaintext escape hatch. Closing that loop also closed a real hole: the health-log merge command carried unscoped system authority and could truncate the command audit log.

The third thread is the glasses. Typing used to rebuild the whole keyboard list on every keystroke, resetting the highlight and scroll each time; the keyboard is now a character list on the left with a live buffer panel on the right, keystrokes patch only the panel, and switching character groups is a fast in-place refresh instead of a full page swap. Password keyboards leave no trace in the logs, and every other tap now logs which row you tapped and where it went. Below the surface, the Bluetooth plumbing shared by the glasses and the ring got a hardening pass that includes a genuine memory-corruption fix (a fragment-count error that wrote past a stack buffer for particular payload sizes), bounded connect timeouts where an infinite wait could wedge the shared connect worker for hours, per-link MTU negotiation that stops one device's preference from breaking another's, and several object leaks - one of which made a manual ring disconnect/reconnect come back mute every time. And as usual, a crop of things that looked fine turned out to be quietly broken: an idle ring was fabricating a fake health sample every five seconds and wiping a day of Trends history in eight minutes, the web Games gamepad panel had been polling an API renamed two releases ago, and two sensor drivers responded to a failing sensor by crashing the entire device.

### Added
- **Crash forensics.** A panic hook records the last crash (panic/assert text, core, PC, up to 12 backtrace frames, build id, boot phase) in RTC memory that survives the reboot. On the next boot it prints a `=== PREVIOUS CRASH ===` banner over the raw ROM console - visible even in a boot loop before anything else comes up - lands in the boot crash event, and is appended to `/system/sys_logs/crash-history.log` (64 KB, oldest-trimmed). New `crashlog [json]` command on every surface shows it, including a consecutive-crash counter and a same-crash repeat streak that resets when you flash a fix. Instrumentation only: it never gates boot behavior.
- **Capture at-rest encryption.** New setting `captureEncryptMode` (Off / Health / All, default Health): capture sessions that include R1 ring data are sealed at rest. Sealed files keep their names and plaintext header, but every data row is encrypted with a device-local key held in NVS; a file is always entirely sealed or entirely plain, and a session refuses to start (with a clear error) if sealing is required but the key is unavailable. New admin command `capturecrypt [status|off|health|all|export "<in>" "<out>"]`; export writes a decrypted copy inside the capture tree, since the key never leaves the device. The file viewers on the CLI (`fileview`), web Logging page and file viewer, display file browser, and glasses Files page decrypt transparently for authorized users; `fileread`, raw downloads, and ESP-NOW transfers deliberately ship ciphertext. `healthstatus` reports the mode and whether the live session is sealed. Existing plaintext files are left exactly as they are.
- **The ring as a backup clock.** On a boot with no time source, connecting the R1 ring adopts the ring's battery-backed time (broadcast as `[RING] Adopted ring clock`), which un-breaks automations, dated capture folders, and date display downstream. Once NTP or a manual set arrives, a corrective push repairs the ring; the same drift rule (2 minutes) keeps the glasses' clock and timezone correct mid-session instead of only at connect.
- Ring connect failures are now loud: broadcast messages on every failure path (link timeout, missing service or characteristic, submit refused, attempt stuck) and a throttled `ring_reconnect_failed` entry in the event history. Previously all of it was debug-only silence.
- Glasses tap logs name what you tapped: `Hijack tap: item N (label) -> target` instead of a bare index, resolved against the rows actually on the lens. During a password keyboard the log says only `keyboard (secret)`.
- `ntpstatus` gains a `Time source` line (none/rtc/ntp/manual/ring), and `ntpsync` now reports what actually happened: server replied, clock kept while NTP retries in background, or time taken from the RTC instead.
- Reset reasons USB, JTAG, eFuse, power glitch, and CPU lockup are now labeled instead of rendering as "Unknown" - USB being what an ordinary reflash produces.
- The glasses Files page shows sealed captures with an `(encrypted)` mark in file info, and the path readout is a taller wrapped box (up to 95 characters) instead of one truncated 36-character line.

### Changed
- **Breaking for anything parsing sensor JSON:** the derivable `age` key is removed from every sensor reading (staleness comes from `ts`, which is now always present); `anoencoder json` moved to the standard envelope (`schema` and `position` gone, `position` -> `pos`); IMU `temp` is now an integer and accel has 2 decimals (the hardware never had more - and the narrower payload stops motion readings being dropped by the mesh size gate); `thermalread json` lost its stray `enabled` key; and `/api/sensors/status` renames its non-I2C map from `sensors` (which collided with an array of the same name elsewhere) to `nonI2c`. Failure replies now keep the envelope shape too, instead of a bare `{"valid":false}`.
- **Breaking for external readers of health captures:** with the new default, capture files containing ring data are ciphertext off-device. Set `captureEncryptMode` to off, or use `capturecrypt export`, if you post-process them elsewhere.
- **Breaking:** `healthlogmerge` and `gpstrackmerge` now refuse output paths outside the capture tree - and refuse before truncating anything. `healthlogmerge` also refuses to stitch sealed and plaintext inputs together.
- **Breaking for automations:** an automation more than 15 minutes overdue (device was off, or the clock jumped) is advanced to its next occurrence with a logged event instead of firing late; `automation add` rejects interval triggers under 1000 ms (they rewrote the automations file every loop pass - real flash wear); and `IF SATS` conditions fail closed while GPS is deliberately off, instead of firing continuously against a zeroed reading.
- **Breaking:** the display's default orientation is no longer flipped 180 degrees (`oledFlipped` default true -> false). A device without a saved value for this setting will boot rotated relative to before.
- `automation recompute` actually recomputes now. The old implementation was a no-op for single-trigger automations and actively corrupted multi-trigger ones; the new one recomputes each clock trigger with the scheduler's own arithmetic and leaves manual/boot/event triggers and armed timers alone.
- `time` reports the real sync ledger (`source: rtc|ntp|manual|ring` or "carried over soft reboot") instead of always implying NTP, and RTC-sourced time displays as local time - it was raw UTC on RTC boards but local on NTP-only boards. `timeset` rejects values outside 2020-2099 and malformed input (`timeset 100` used to silently un-sync a good clock), and runs the full post-sync chore chain like every other source.
- First NTP sync after WiFi is faster and more reliable: the random 0-5 s SNTP startup delay is cut to 100 ms, and the two backup servers actually register (the sdkconfig allowed exactly one server, silently dropping the rest). Background hourly SNTP corrections are now visible to the rest of the system instead of stepping the clock behind its back. The DS3231 is written back whenever any non-RTC source sets the clock.
- The glasses keyboard is a compound page: characters on the left, a live buffer panel on the right showing the prompt, wrapped text with a cursor, and an (n/max) counter. Rows reordered - Cancel/Space/Backspace/Done, then prev/next group rows replacing the single forward-only cycle; the buffer is no longer a tappable row. Group switching is an in-place ~80 ms refresh with a full-swap fallback.
- The three glasses worker stacks grew by ~10.5 KB total, each sized from a measured worst-case call chain rather than a guess - one of them was 112 bytes short of its real worst case, a latent overflow. Each worker now reports its exact stack peak when it sets a new one.
- The web Bluetooth page polls status 4x slower in the background (6 s active / 60 s idle): every poll is an audited command, and an overnight review found it writing ~800 audit-log lines in four minutes. Action-triggered refreshes still give immediate feedback.
- Temple and ring BLE connects use a hard 35-second timeout instead of waiting forever, so one lost connect event can no longer wedge the shared connect worker - the suspected cause of a two-hour no-reconnect window in field testing. A 240-second watchdog also clears a stuck in-flight connect flag rather than refusing all future attempts.
- Note for builders: the BLE lifecycle work depends on a locally patched Arduino BLE library (a `connectTimeout` overload and a GATT-interface accessor); building against a stock copy of the library will fail. The patch file, a verify script, and instructions are now tracked in `docs/arduino-local-patches/`.

### Fixed
- **Local time was UTC on every boot that never joined WiFi.** Dated capture folders, day-file rollover, log prefixes, the glasses' date, and TIME automation firing hours all silently used UTC while labeled local. The timezone now applies on every boot path, immediately after a timezone change (no WiFi needed), and on leaving the setup wizard's timezone page - which previously left the running system on the old offset until reboot.
- **An idle ring destroyed its own Trends history.** Every live-cache resample was stamped with the current time, defeating the deduplication gate, so an unchanging reading fabricated one sample per metric per 5 seconds and refilled all 96 history slots in about 8 minutes - evicting a full day of real data. Samples are now stamped with their actual receive time and an unchanged reading dedupes forever.
- Trends drawing and labeling: daily backfill now spans its real 24-hour window instead of compressing into half the plot; sparklines draw in time order (the polyline used to jump from the newest live point back to the start of history); and screens claim a date only when one exists - "Trends (Jul 29)" with a real clock, "boot N" without, never a false "today".
- **A specific payload size corrupted memory on the glasses link.** The fragment counter folded the trailing CRC into its arithmetic, so for payload lengths just under a fragment boundary it over-counted, underflowed a size, and memcpy'd wildly over a stack frame. Fragments are now counted from the payload alone with a CRC-only tail fragment when needed, matching the reference implementation.
- **Manual `ringdisconnect` then `ringconnect` came back mute.** Disconnect dropped the client object without freeing it (leaking ~10-14 KB per cycle) and stranded a stale flag that gated all transmission off forever. Teardown now frees clients behind proper gates - or deliberately leaks one it cannot prove safe to free - and clears the flag on successful connect.
- A late MTU negotiation no longer strands a link at 20-byte chunks: the send path re-reads the live per-link MTU instead of trusting a snapshot taken before negotiation finished. The ring also stopped setting the process-global MTU preference downward, which had been breaking glasses discovery after a ring connect.
- Disabling and re-enabling the glasses client now cleanly closes the ring link too, so the next `ringconnect` is not refused with "already connected".
- The gesture and presence sensor tasks crashed the whole device when auto-disabling after repeated I2C failures - the shutdown path returned from the FreeRTOS task entry point, a guaranteed panic. Both now shut down cleanly.
- The RTC driver no longer mutates the process-global timezone to do UTC conversions (a window where every other task got wrong local time, and a failure mode that could pin the device to UTC all boot), and it refuses to adopt implausible RTC time - a dead coin cell reporting year 2000 used to step a good clock back decades.
- After `closegps` / `closertc`, consumers no longer see stale valid readings: GPS-gated automations see the fix drop immediately, and the RTC envelope stops reporting valid data from a stopped sensor.
- Sensors hot-plugged and opened after boot now appear in `sensors json`; their readings were silently dropped until reboot because the aggregate gated on the boot-scan flag. A gamepad on the alternate I2C address auto-starts correctly, and reboot-and-resume marks the input device's autostart failures again ("gamepad" -> "input" rename fallout in both cases).
- The web Games page gamepad panel worked again after being silently dead since the input rename two releases ago - it polled `sensor=gamepad` and read a key the server no longer sends.
- The dashboard's sensor-status stream could truncate mid-event and swallow the following system event, freezing that panel; status events are no longer copied through a fixed buffer smaller than their producer allows. `/api/sensors` tof and imu return an explicit unavailable error instead of an empty body that made browser JSON parsing throw.
- Large BLE debug flushes silently duplicated or vanished: the flush buffer exceeded what the BLE attribute accepts, and an oversize write keeps the previous payload - so every size-triggered flush re-notified stale data. The buffer now fits the transport.
- Log timestamp prefixes are correct immediately after any clock change; they previously latched an offset computed from the first pre-sync log line and only some sources ever refreshed it.
- ESP-NOW peers no longer receive every boot notification twice, and a boot notification can no longer be permanently suppressed by the heartbeat task failing to start.
- Boot anchors are upserts now: a boot that anchors twice (ring adoption, then NTP minutes later) updates its anchor in place instead of appending a second row that always lost to the first, and the user-timestamp resolver holds the filesystem lock across its whole read-modify-write so a concurrent user add is not clobbered.

### Security
- **`bleevent` could smash the stack and inject JSON.** The message from this non-admin command was interpolated unescaped into a fixed buffer with unchecked appends: a long message wrote past the stack frame, and a quote in the message could inject arbitrary keys into the event JSON delivered over BLE. Messages are now escaped with a bounded escaper and every append is bounds-checked.
- **`healthlogmerge` could truncate the command audit log.** It ran under an unscoped system identity that bypassed path scoping entirely, so an admin could target `/system/sys_logs` files that admins are deliberately not allowed to write. It and `gpstrackmerge` now run under identities scoped to the capture tree and refuse out-of-tree outputs before opening (and truncating) anything.
- FM radio RDS text - station name and radio text, controlled entirely by whoever broadcasts - is scrubbed to printable ASCII at ingest. An unescaped quote in radio text could previously inject keys into the sensor JSON envelope, poison the mesh remote-sensor response, and freeze the FM web panel. One scrub point fixes every consumer; the cost is that non-ASCII station names render as spaces.
- Credentials stop leaking into logs: the echo of a bonded remote command (`@login bob hunter2`) is redacted before it fans out to every output sink including the log file, and a mistyped credential command (`logni user pass`) has its arguments masked in the audit log instead of landing verbatim.
- Password entry on the glasses is fully mute in the logs - no row index, no label, no buffer content - via an explicit secret-session contract on the keyboard.

## [0.99.4] - 2026-07-27
Capture files can now tell you when they were written. A board without an RTC does not know the time at boot, so a session started before the clock syncs was named by boot counter and uptime - ordered, but undated. This release records one time anchor per boot the moment real time is learned, which makes the files written earlier in that boot datable after the fact, and a background sweep moves them into dated folders. CSV capture also targets one file per calendar day and stamps its rows with wall-clock time, so a day of health data graphs as one continuous series instead of a scatter of per-session files.

The other substantial thread is working out how the G2 glasses actually behave on Bluetooth, so that pairing and talking to an R1 ring at the same time works properly. Wearing both means three links sharing one controller, and nearly everything that went wrong there came from assuming what the controller would accept instead of measuring it. Two new diagnostics do the measuring - one probes the connection-interval range the controller will actually admit, the other lets image-transfer pacing be tuned by hand - and what they turned up accounts for most of the trouble people hit with a ring connected: the interval the firmware had been compiling in was refused outright once several links were up, a refused request was cached as though it had succeeded so every later attempt was skipped, and pushing an image to the lens dropped both temples to a slower interval for the whole transfer. Link speed is now arbitrated between the things that need it rather than set directly by whoever asked last, and transfer pacing follows the interval actually in force rather than whether a ring happens to be connected.

Alongside that, a run of things that looked like they worked turn out not to have been running at all. Choosing a saved WiFi network on the display did nothing, because the menu invoked a command name that was only ever the C function's name and was never registered. The display's input toggle called `opengamepad` / `closegamepad`, which stopped existing when the gamepad and the rotary encoder moved behind a shared input layer. ESP-NOW pinned every peer to the channel it happened to be added on, so any later channel change silently killed key exchange to it. And the I2C subsystem classified every failure as the same kind of error, so a timeout, an absent device and a stuck bus were indistinguishable and two of the three responses to them could never fire.

### Added
- **Locked power mode** (`power mode locked`, `lock`, `max`, or `power mode 4`): holds 240 MHz through idle power-save, so the screen still blanks but the core never downclocks. It is also a row on the display's Power -> CPU menu and on the glasses' Power -> CPU Power picker. The existing modes are unchanged; the display rows now show each mode's idle clock alongside its active one (Performance 240/80MHz, Balanced 160/80MHz).
- **Dated capture folders.** A single anchor line per boot (`.anchors.csv`) makes files written before the clock synced datable after the fact, and a low-duty background sweep promotes them from `boot-N/` folders into `YYYY-MM-DD/` ones - including on a later boot, for boots that ended before they ever learned the time. Three deliberate limits: the file an active session still holds open is promoted only after the session stops, a file whose computed date lands more than 40 days from its anchor is left boot-named rather than mis-dated, and the anchor registry keeps 32 boots. A boot that never learned the time keeps its `boot-N/` folder.
- **One CSV per day.** A capture session appends to that day's file instead of minting a new one, and rolls over quietly at midnight. A session that started before the clock synced rolls onto the day file as soon as it syncs. If the day's file has incompatible columns - because the sensor selection changed - the session mints a numbered variant beside it (`health-2026-07-27-2.csv` through `-9`), falling back to a per-session timestamped name rather than refusing to start. Rotation size is seeded from the file already on disk, so an appended file rotates on time instead of one full size late.
- **Paginated Files browsing on the glasses.** Directories past about twenty entries used to fail to render at all, silently, because the compound payload that builds the list ran out of buffer. They now page through twelve at a time with Prev / Next. The file-browser directory cache also grew from 64 to 256 entries.
- **R1 ring events**: `ring_connected`, `ring_disconnected`, `ring_worn` and `ring_not_worn`, available as automation triggers in the web builder and as notification-center entries, so an automation can react to putting the ring on or taking it off.
- **Measured ESP-NOW link quality.** Each peer now tracks the signal strength our own radio sees for that peer's frames, kept separately from the strength the peer reports about itself. The two answer different questions and only the first describes the link between the two devices.
- **`espnowstats` reports RX-ring drops.** The counter was already being incremented but had no display anywhere; it now appears as `rxRingDrops` in JSON and as a text line, and `espnowresetstats` clears it with the rest.
- **Two instruments for the glasses-and-ring work above**: `g2connpri` reports each temple's measured connection interval, latency and timeout, and sets the range to request - so you can find where the controller stops admitting requests rather than guessing; `g2envgap` overrides the gap between image envelopes, for tuning transfer pacing against a live link. Also `espnowrelayblock`, which drops every inbound frame from one MAC so a peer can be made to look out-of-range on the bench.
- New glasses Test Suite -> Image Tests -> Motion Tests submenu, with a safe container-reposition probe and a riskier one that is documented as able to wedge the lens firmware until Bluetooth is reconnected.

### Changed
- **Breaking for anything parsing capture CSVs:** the `timestamp_ms` column now carries wall-clock milliseconds since the epoch (13+ digits) whenever the clock is synced, and falls back to milliseconds since boot only when it is not. A parser that assumes small uptime numbers will misread synced files. This is what makes a day file a genuinely continuous series rather than several sessions concatenated.
- **Breaking for automations on builds without bonded mode:** the `BOND_MODE`, `BOND_ROLE`, `BOND_ONLINE` and `BOND_SYNCED` conditions now fail outright instead of returning placeholder values. An automation written against a placeholder - `BOND_ROLE == WORKER`, for instance - stops firing. Bonded mode is off in the committed build configuration.
- `i2cmetrics` reports every initialized bus separately instead of only the first, with its warnings scoped per bus so "high contention" says which bus to fix, and it now exposes the wait times, transaction durations and duration histogram it had been collecting but never showing. `i2chealth` gained a bus column - the device registry is keyed on address plus bus, so the same address can legitimately appear twice and was previously indistinguishable. Both report `schema: 2` in JSON.
- The capture selection is now protected while a CSV session is running: `sensorlog sensors <list>` refuses to change it mid-session, and `healthtrack on` during a running non-R1 CSV session restarts the session rather than appending seven ring columns under a header that does not describe them. Text sessions still allow live changes.
- CSV capture no longer writes a bare-timestamp row every few seconds when no selected sensor has anything to report. Text and track formats keep their heartbeat lines.
- The saved capture path now stores the un-shaped base path rather than the last session's dated one, so restarts stop compounding date-in-date folders and variant digits. A literal path you typed yourself is still stored exactly as typed.
- **Link speed to the glasses is now arbitrated rather than set directly.** Anything that genuinely needs throughput asks for it and releases it when done; overlapping requesters compose, and whoever finishes first cannot drag the link back out from under someone still using it. When nobody is asking, the glasses run their own idle power state machine, which is easier on their battery than being pinned fast. The compiled fast-interval floor also moved to the boundary the controller was measured to admit - the previous value was refused outright once several links were up, which is exactly the condition a ring creates.
- Boot-time command-registry diagnostics now reach you. The overflow warning was emitted before the debug system existed and was therefore discarded every time; it is now a system-event line that echoes immediately and persists. The module table also grew from 32 to 64 entries so the summary lists all of them on a full-feature build instead of quietly truncating.
- Committed FeatherS3 build configuration: GPS, thermal camera, RTC, on-device LLM and bonded mode are off, web speech and web bond pages are off, and the web MQTT page is on. Turn any of them back on in `System_BuildConfig.h` for your own hardware.

### Fixed
- **Choosing a saved WiFi network on the display did nothing.** The menu row ran `wificonnect`, which is the C handler's function name and was never registered as a command, so the selection silently went nowhere. It now runs `openwifi`.
- **The display's input open/close toggle did nothing**, for the same class of reason: it called `opengamepad` / `closegamepad`, removed when the Seesaw gamepad and the ANO encoder moved behind the shared input layer. It now calls `openinput` / `closeinput`.
- **ESP-NOW key exchange died silently after any channel change.** Peers were added pinned to the channel in force at the time, so an access-point roam or an `espnowchannel` change broke key exchange to that peer with nothing to indicate why. Peers now follow the radio.
- **Pushing an image to the glasses with a ring connected could wedge the link** - the most visible symptom of the coexistence problem above. Every push dropped both temples to a slower connection interval for its whole duration, backing the host queue up into aborts that stranded the write lock. Pacing, retry and backoff now key off the connection interval actually in force rather than off whether a ring happens to be connected.
- Three further connection-parameter faults found by the same investigation: a refused request stayed cached as though it had been applied, so every later attempt was skipped and the link sat at the wrong speed for the rest of the session; a reconnect inherited that stale cache and ran at the peer's default interval indefinitely; and an unconditional request fired on every temple connect always failed on one side, with an alarming log line to match.
- **I2C bus recovery recovered the wrong bus.** It counted degraded devices across the whole registry and then always reset the primary bus, so a cascade on the secondary bus tore down the healthy one and left the sick one untouched. Each bus is now judged and recovered on its own, with a quorum floor so a sparsely populated bus does not tear itself down over a single sick device, and a five-second cooldown so a persistently broken bus cannot recover in a tight loop.
- **I2C error classification never ran.** Every failure was recorded as a device NACK regardless of cause, so of the five error types three could never occur: timeouts never adapted a timeout, bus faults never triggered recovery, and the per-device TIMEOUT and BUS_ERR counters sat permanently at zero. Failures are now classified by asking the bus itself, and the status table was rewritten against the codes this build actually returns - the real timeout code was previously unhandled and would have been escalated to a full bus reset. The adaptive timeout, reachable for the first time as a result, now decays back toward its configured value instead of only ever ratcheting up.
- **I2C device health was blind to the second bus.** The address-keyed health helpers all resolved to the primary bus, so for a sensor on the secondary one every health check quietly did nothing: auto-disable could never fire, `i2crecover` reported the device as unregistered, and the thermal camera's diagnostics omitted their health section entirely.
- `i2chealth json` truncated into unparseable output past roughly eight devices, having been sized against a buffer a quarter of the real one, and dropped devices silently when it ran out of room; it now says how many it omitted. `espnowmeshstatus` had the same bug and failed with "Response too large" on larger meshes.
- Capture files could be written without a header: only the session-start create wrote one, so files created by a rotation, by the SD overflow mirror, or by the append path's rollover began mid-stream. A short or failed header write is now detected too, and reported rather than leaving a truncated file behind.
- Health Track restarts now shape their path like every other entry point, instead of writing to the bare configured filename.
- The map and track pickers on both the web interface and the display now descend into session subfolders, without which none of the dated or boot-numbered captures this release introduces would have been selectable. The display's picker additionally never looked in the capture directory at all.
- The glasses' Files page re-scans when you return to it from another page or after a timeout, so sizes and files written while you were away appear without a folder hop.
- Renaming the ESP-NOW identity from the glasses now quotes the submitted name, so a name containing a space is cleanly rejected instead of being silently truncated. The lens keyboard has no quote key, so this could not be worked around.
- Two non-default build configurations compile again: Bluetooth disabled, and bonded mode disabled.

### Security
- On builds without bonded mode, an inbound bonded remote command over ESP-NOW is now explicitly rejected instead of falling through to a path whose token validation does not exist in that configuration. Bonded mode is off in the build this release ships.

### Docs
- The README, Quick Start and User Guide gained sections for the glasses interface, user roles and access, notifications, and backup and restore, plus a per-board configuration table, the rotary-encoder input commands, and a fuller description of the setup wizard - including the identity question that disables the mesh entirely if you decline it.
- A batch of corrections to commands the docs described but that never existed under those names: `webstart` / `webauto` are `openhttp` / `httpAutoStart`, `battery status` is `batterystatus`, `espnow setname` is `espnowsetname`, `useradd`'s trailing flag forces a password change rather than granting admin, `usersync` takes six arguments, there is no web Pair page, and `opengamepad` / `closegamepad` / `gamepadautostart` are gone.

## [0.99.3] - 2026-07-26
Every feature now has two independent settings instead of one: whether it is allowed to run at all, and whether it starts itself at boot. Before this each feature had a single saved setting and that setting was the boot flag, so there was no way to say "keep this available, just do not start it on its own" - the feature switch and the start-at-boot switch were the same switch. Starting and stopping something for the session was always separate from that, and is unchanged. Alongside this, a long-standing fault in the settings-to-command binding is fixed: an audit of all 407 controls found 243 that silently discarded writes and 6 that ran a different command entirely - most memorably, toggling the camera's "Capture" debug flag took a real photo and saved it to storage.

### Added
- **Apps → Health** on the G2 lens (replaces the old Apps → Ring live-text vitals page): Pet-style left metric list + right 288×144 sparkline image for R1 HR / HRV / SpO2 / temperature / battery, with Poll Now, in-RAM history, and optional daily-history backfill when a metric is focused. CLI: `g2health`.
- **Apps → Health → Trends**: submenu for ring daily history (HR / HRV / SpO2 today + Refresh), graphed separately from live sparklines. Weekly aggregation deferred.
- **R1 wear detection** and **sample age** on Health Overview, OLED R1 Health, Web `/r1-health`, and `healthstatus` / `healthstatus json` (schema 2). Wear comes from `deviceStatus` byte[1]; ages prefer ring epoch timestamps when the wall clock is synced. Overview / OLED show one shared recentness (freshest vital, 5s buckets under 1 min) instead of a per-line age tick.
- **Health Track** — `healthtrack on` / Apps → Health → Toggle Track enables R1 logging and starts capture (persists for boot). While on, mines R1 vitals on a configurable interval (default 15 min; setting `healthTrackPollIntervalSec` / `healthtrack interval <sec>`). Apps → Health entry and Poll Now also write a sensorlog sample after the refresh when R1 logging is active. Setting `healthTrackingEnabled`. Still uses the shared sensor logger (`sensorlog sensors r1` remains available for manual control).
- **`ENABLE_R1_HEALTH`** compile gate (default on with Bluetooth + G2): R1 Health UI and Track can be stripped while keeping ring connect under `ENABLE_G2_GLASSES`. Web page gate: `CUSTOM_ENABLE_WEB_R1_HEALTH` / `ENABLE_WEB_R1_HEALTH`.
- **OLED R1 Health** mode (vitals + Poll Now + Track) and **Web `/r1-health`** page; Bluetooth OLED/Web keep ring connect only. CLI/BLE: `healthstatus` / `healthstatus json` / `healthstatus poll` (+ existing `healthtrack`, `ringquery`).
- **BLE mid-session auto-reseek:** with `bleautoreconnect <peer> on`, unexpected drops of R1/G2 now retry with backoff (boot reconnect already existed). Intentional `ringdisconnect` / `closeg2` does not reseek. Per-peer flag: `bluetooth.peers.<name>.autoReconnect` in `settings.json`.
- **`healthlogmerge`** — stitch health/sensor TEXT logs like `gpstrackmerge` (`"<out>" "<in1>" …`).
- Two switches for every feature: `<thing>enabled` decides whether anything may start it, `<thing>autostart` decides whether it starts at boot. Boot now requires both. Applies to the thermal camera, ToF, IMU, GPS, FM radio, gesture sensor, clock, presence sensor, input device, camera, microphone, speech recognition, on-device AI, web server, Bluetooth, ESP-NOW, display, camera AI, automations, and both logs. Every new switch defaults to on, so nothing changes until you deliberately separate them.
- WiFi gained a third switch, because "connect at boot" and "keep retrying after a drop" are genuinely different things: `wifienabled` (may WiFi run at all), `wifiautostart` (connect at boot), and `wifiautoreconnect` (keep hunting for the access point after an unexpected disconnect). The last one is what you want on a device you expect to stay online.
- The 2.4 GHz radio has its own section in the web interface's Network Services, instead of appearing as a badge inside the WiFi card. It is shared by WiFi and ESP-NOW, so it was never a WiFi property. The section explains why the radio is on ("held up by ESP-NOW"), says whether it will be on after the next reboot and what to change if you want that different, and has On/Off buttons. Powering it off warns first, since it drops WiFi and ESP-NOW together.
- `espnowcapturetosd` and `espnowcaptureskipheartbeats`. The ESP-NOW frame capture these control was already implemented and read these settings, but no command ever wrote them, so the feature could not be switched on from anywhere.
- `sensorlogenabled` and `systemlogenabled` as master switches for the two logs. Sensor logging in particular can be started from several places that do not announce themselves as "start logging" - opening the map screen begins a GPS track log - so there was previously no way to say "never write logs on this device".
- A `cmd` field in the machine-readable control list the companion app reads, naming the exact command for each setting. Clients should send that and must not guess a command from the setting's key - see Fixed.

### Changed
- BLE central TX no longer holds the controller gate for a whole multi-envelope image burst. Each envelope takes `bleCentralTx` then releases it before the inter-fragment delay so G2 heartbeats can land; R1 writes that miss the gate are queued (coalesced polls, small FIFO) and drained in those gaps instead of being dropped.
- G2 image push aligned with g2-kit-unofficial known-good path (`ble/docs/images.md` / `ui/image-streamer.ts`): Cmd=3 window=4, tolerate ≤3 ack misses, bumping `MapSessionId` on abort. ESP32-only: slower envelope gaps with R1 up + out-of-lock `rc=-1` fragment retry (in-lock retry can hang). Health skips g2-kit’s sacrificial warmup on FW 2.2.4.34 (first stream already paints).
- Health no longer stays in `ImageProbing` for the whole session (that swallowed firmware `SYSTEM_EXIT reason=0` / connection-lost as a page-swap echo). Probe state covers CREATE/graph bursts only; settle after image push; stop `UPDATE_TEXT` on `TextFailed`; never echo-suppress `SYSTEM_EXIT reason=0`.
- Health graph push is a **single** Cmd=3 stream (no sacrificial warmup). On FW 2.2.4.34 the first stream already paints; the old warmup+real double push (~40 KB) was what looked like “sent again” and then tripped `rc=-1` / connection-lost with the ring up.
- `deinitBluetooth` / `openg2` now call `g2RingInvalidateLink()` before `BLEDevice::deinit`, so a prior `ringconnect` cannot leave dangling GATT pointers that panic on Health poll (`LoadProhibited` in `BLERemoteCharacteristic::writeValue`).
- G2 long-lived hijack UI sessions (Health, Map, LLM, Pet, BMP/JPG/camera viewers, live pages) now run on one persistent `g2_session_w` (8 KB INTERNAL stack, job queue, single-flight abort) instead of a fresh `xTaskCreate` per Apps tap. Lens page-swap stays on `g2_page_swap_w`. Shared PSRAM scratch stages Health/Pet/Map/full-viewer tiles. Expected: less DRAM fragmentation after long hijack use; `memreport` should show `g2_session_w` rather than leftover `g2_health_page` / `g2_bmp_view` task names after exit.
- BLE peer auto-reconnect setting/CLI is now `autoReconnect` / `bleautoreconnect`.
- Settings screens now list Enabled and Auto-start first in every module, on the web interface, the display, and the glasses.
- Turning WiFi off with `wifienabled 0` does not take ESP-NOW down with it. They share the radio but are separate features.
- Commands and settings that control whether a feature runs are admin-only. Starting or stopping something for the session stays open to any signed-in user.
- Restoring a backup onto a different device now forces all three WiFi switches on, not one, so a restored device reliably gets back on the network.
- `tools/settings_registry.py` no longer regenerates the settings matrix when run with no arguments. That default meant an exploratory run silently rewrote a tracked file.
- Several always-reserved buffers are now claimed only when the feature that needs them starts, and released when it stops: the web server's 64 KB JSON buffer and console mirror, the debug message pool (which took ~28 KB at boot and now grows on demand), the map waypoint table, the display's console history on devices with no display, MQTT's external-sensor table, and the ESP-NOW remote-sensor cache. The memory-diagnostics table moved to PSRAM.
- **Breaking for anything reading the API:** live-state fields in sensor and status JSON are renamed from `*Enabled` to `*Running`, because they report what is currently running, not what is permitted. `/api/sensors/status` is the one most likely to be consumed externally. The `*Enabled` names now belong to the persistent master switches.
- **Breaking for the companion app:** the machine-readable control list no longer implies that a setting's key is its command. Each control carries an explicit `cmd`, and a control without one must be shown read-only. An app built against the old contract writes nothing until it is updated. See `docs/BLE_SENSOR_CONTROLS_CONTRACT.md`.
- The stored setting `bluetoothRequireAuth` is now `bleRequireAuth`, alongside `bluetoothAutoStart` becoming `bleAutoStart`.

### Fixed
- Apps → Health no longer dies ~60 s into a passive graph watch: the page worker feeds the hijack safety timer while it is alive (same idea as camera streaming). Force-exit (safety-timeout / DISPLAY_OFF) also skips the second Shutdown + Apps rebuild that raced CREATE, re-armed a phantom hijack, and left BLE central TX stuck (`Heartbeat skipped — central TX busy`). Failed page-swap CREATE now leaves Idle instead of Hijacked with no widget.
- Apps → Health metric graphs are one-shot (~20 KB BLE push once after daily settle, or again on Poll Now). Live vitals still UPDATE_TEXT; the sparkline no longer re-pushes every few seconds as samples accumulate.
- BLE central TX gate serializes G2 L/R and R1 ring GATT writes on the shared BT controller. Large image bursts no longer collide with heartbeats or ring polls; heartbeats skip while the gate is busy. On `writeValue` rc=-1 we abort the burst and release the gate (no in-lock retry — that path can hang forever on Bluedroid's write semaphore). Health graph pushes retry once out-of-lock after a drain. When the ring is up, image pushes also drop glasses to BALANCED and use wider inter-envelope gaps (Health/Q30 under 3-link load).
- Master `*enabled` toggles now stop a live subsystem immediately (same idea as `mqttclientenabled`), not only on the next boot. Clearing `httpenabled` stops the web server; `bleenabled` tears down G2 client + BLE server; sensors/camera/mic/SR/LLM/logs call their matching `close*`/`stop` commands. `espnowenabled 0` and `oledenabled 0` do the same. Turning a switch off works everywhere; refusing to *start* while off is implemented for the thermal camera, camera, microphone, speech recognition, on-device AI, Bluetooth, WiFi, the web server, ESP-NOW and both logs — see Known gaps for the eight sensors where it is still boot-only.
- Turning Edge Impulse off actually releases it now: `eienable 0` runs `eicontinuous 0` and `eimodelunload` instead of only flipping the flag, so live inference stops and the model leaves memory. `srstart` and `llmload` refuse with a pointer to `srenabled 1` / `llmenabled 1` when their master switch is off.
- `wifiautoreconnect` now reaches the WiFi driver on boot (`setupWiFi`) and when toggled while STA is up or the reconnect hunt is already armed. Before, boot never called `WiFi.setAutoReconnect`, and the setting command only persisted — so `wifiautoreconnect 0` could be ignored until a later `openwifi`/`closewifi`.
- Health Track R1-only sessions no longer write 5 s empty timestamp “heartbeats” while the ring is down; they log only on the Track mine interval (default 15 min) and Poll Now / page refresh.
- Apps → Health opened to a black screen then bounced back to Apps: CREATE/push magics were 258/259 (over the lens uint8 ≤255 limit), so CREATE was silently dropped. Health now uses the same 242/243 magic band as Pet/Maps.
- Apps → Health Overview vitals are native lens text (list+text) instead of unreadably small BMP glyphs; HR/HRV/SpO2/Battery keep list+image line graphs with auto-scaled Y so trails aren’t flat. Tests → Image → Streaming → Compound adds Q30/Q30b/Q30c probes for unproven list+text+image 3-pane CREATEs.
- Apps → Health: tapping a metric row after Overview failed to open the list+image graph (and bounced to Apps) because Overview CREATE never marked `containerReady`, so the shape-switch skipped SHUTDOWN and tried to CREATE on top of the live text compound.
- Apps → Health metric rows use the Q30-proven 3-pane layout: native text (title/value/n/range) above a graph-only 288×144 image so the sparkline can use the full tile.
- Settings written from the companion app now reach the right command. The device published only a setting's key and claimed it doubled as the command name; for most settings it did not. 243 of 407 controls silently discarded writes, and 6 ran an unrelated command that happened to share the key - toggling the camera's "Capture" debug flag took a real photo and wrote it to storage. Settings now carry their command explicitly, and anything without one is shown as read-only rather than quietly doing nothing or something else.
- The same fault made about a hundred settings look editable on the web Settings page while silently throwing the change away. Those now save.
- The "Auto-Reconnect" switch on the web WiFi card was setting whether WiFi connects at boot, not whether it reconnects after a drop. Reconnect was not adjustable at all - it was fixed on in the firmware - so a device could not be told to stop hunting for a network that was gone.
- Sensor status indicators, the words used in the firmware for "this sensor is currently running", and the settings that mean "this sensor is allowed to run" were all spelled the same. They are now distinct, so a running sensor and a permitted one can no longer be confused.
- The Automations on/off switch never worked. It was pressing a command that was never registered.
- Long command results are no longer truncated. A command may return up to 4 KB, but the output queue carries one 255-byte line per message, so anything longer arrived cut short with a `[CUT]` marker in the system log, the display console, the web console mirror and over Bluetooth - `files`, long help output and JSON status blobs were all affected. Results are now split across as many frames as they need, paced so the tail is not dropped when the queue is busy.
- On the serial console the result of a command is now written straight out, whole and undecorated, instead of being pushed back through the line-oriented log queue in chunks. JSON from `memreport json`, `status json` and friends can be selected and pasted somewhere useful; the `$ ` prompt now appears after the result rather than racing it. Every other destination - the log file, the display console, the web console - receives the result exactly as it did before. Lines a command prints while it is still running are unchanged.
- ESP-NOW file transfers are verified end to end with a CRC of the whole file, a receiver that cancels now stops the sender mid-flight instead of logging a complaint afterwards, and `espnowsendfile` reports failure when the transfer actually failed instead of always claiming success. The receiver also explains rejections and dead chunks rather than going quiet. **This changes the wire format: both devices must be on this release. A device running 0.99.1 or earlier sends zero where the checksum belongs, and this build rejects that as a mismatch, so every non-empty transfer between old and new firmware fails.**
- Several ESP-NOW cases where a good transfer was reported as failed at the very end, and same-filename conflicts that rejected legitimate sends.
- The web interface's file-fetch progress never reported success even when the fetch worked, and a failed send showed green.
- Six LED settings (brightness, and the five startup-effect settings) and three input-device settings could not be edited from any settings surface, because they were never bound to a command. They save now.
- A failed 64 KB allocation at boot used to hang the device forever in a retry loop with no message. That buffer is only claimed when the web server starts, and a failure is now reported instead of hanging.
- The R1 Health screen on the display now has a menu entry, under Apps, after Automations - the same place Health sits in the glasses launcher. It was previously reachable only by typing `oledmode r1health`.
- The R1 columns in a new sensor CSV are labelled correctly. The header named five fields while each row wrote seven, so temperature and wear landed in unnamed columns and, worse, reading positionally mislabelled them. Note this applies to newly created files - a log that already exists keeps the header it was created with.
- `oledautostart` and `automationautostart` now actually do something. Both saved, read back, and were ignored at boot. When the display declines to start it says so on the console and names both cures, because a dark screen is otherwise indistinguishable from a dead device.
- Automations triggered by BOOT no longer run when automations are switched off. `runAutomationsOnBoot()` was gated by nothing at all - it checked only a once-per-boot latch and the filesystem - so a device with automations disabled still fired every boot-triggered automation on the way up.

### Removed
- The old behaviour where a setting's storage key doubled as its command name. It is the reason most of the faults above existed.

### Known gaps
These shipped and are known; they are written down so they are not rediscovered as mysteries.
- Eight sensor master switches are honoured at boot but not by their start commands: with `tofenabled`, `imuenabled`, `gpsenabled`, `apdsenabled`, `rtcenabled`, `presenceenabled`, `fmradioenabled` or `inputenabled` set to 0, the device will not start that sensor on its own, but `opentof`, `openimu`, `opengps`, `openapds`, `openrtc`, `openpresence`, `openfmradio` and `openinput` still will. Turning a switch off does stop a running sensor.
- `eiautostart` saves and reads back but nothing acts on it. Edge Impulse is compiled out of the default build and has no boot-start path at all, so the setting is waiting on the feature rather than the other way round. It also answers "setting not found for this command" on builds where Edge Impulse is off, because the command is registered even though the setting row is compiled out.
- Twenty-three companion-app controls send `on` where the firmware expects `1`. The fix is in the app, not here.

## [0.99.1] - 2026-07-24
The two screens you can actually reach without a browser - the on-device display and the G2 glasses - stopped being read-only status panels and became places you can administer the device from: user accounts, LED control, an editable settings screen, file rename and delete, automation authoring, live performance stats, and an I2C scan. Both menus were rearranged into the same six categories so the two surfaces finally match. Alongside that: a view-only Guest role enforced end-to-end, ESP-NOW pairing that asks before it pairs, a real airplane-mode switch, one debug-category vocabulary shared by every surface, and two separate crash loops closed.

### Added
- A view-only Guest role below regular user. A guest can sign in and look around, but the only commands they may run are `login` and `logout`; anything else answers "Guest accounts are view-only." The web interface hides every control that would change something and drops the Command Line link, the display hides the screens a guest cannot use and answers "View-only" to the rest, and file access is read-only everywhere. Grant it with `useradd <user> <pass> guest` or `userdemote <user> guest`.
- Config > Users, on both the display and the glasses: an admin-only account manager. List every account with its role, add one through a guided username/password/role sequence, change a role, or delete an account behind a confirm step. Everything runs the real `useradd`, `userpromote`, `userdemote` and `userdelete` commands, so the usual rank rules apply, a regular admin is only offered roles up to admin, the founder account is shown locked, and a refusal appears on screen instead of the action silently doing nothing.
- LED control on both screens. Pick a colour from the named palette, pick an effect (fade, pulse, blink, rainbow, strobe), step brightness through a preset ladder, or switch the LED off. The row only appears on boards that have a NeoPixel pin.
- System > Perf on the display: a live performance screen refreshing twice a second, showing main-loop laps per second, average lap time and recent stalls, then every running task with a bar and its CPU percentage, busiest first. A second page lists each task's lowest-ever free stack in bytes with a "!" beside anything under 512.
- Hardware > I2C Scan on the display: sweep both I2C buses and get a scrollable list of every address that answered, with its bus number and the identified device name.
- Connect > Bluetooth > R1 Ring on the display: live heart rate, heart-rate variability, blood oxygen and battery from a paired ring, with Connect, Disconnect and an AutoRecon toggle. Opening the screen asks the ring for readings straight away instead of waiting for it to volunteer them.
- Apps > Automations on the display gained a "+ New" row that walks you through creating one: name, trigger type (Interval, Daily @time, On event, or Delay), the matching detail, then the command, then a summary screen. Event triggers are picked by family first, so the 134 event kinds never arrive as one endless list. New automations are created switched on.
- Notification settings on the device itself: press Y on the notification list for "Notif config". "My mutes" ticks kinds off for your own account; "Device kinds", for admins, cycles each kind between all, admin and off device-wide. Both write through the same commands as the web.
- A per-file menu in the display's file browser: View, Rename, Delete. View shows text wrapped and scrolled a line at a time for the usual text formats; Rename opens the keyboard pre-filled; Delete asks first, defaulting to No.
- On the glasses: System > System Events (the eight most recent events, refreshed every second), System > Logging (start and stop sensor logging and tick which sensors it captures), Config > OLED Login (sign in at the device's display by typing on the lens), and file rename and delete with the same confirm steps.
- Apps > Pet on the glasses: a Tamagotchi-style creature with Feed, Play, Clean, Medicine and Sleep, drawn as an animated sprite. It hatches from an egg and grows through baby and child into one of two adult forms depending on how well you looked after it, can get dirty or sick, and can die from neglect or old age. Its state lives in `/system/pet.json` and time only passes while the page is open. Also openable with `g2pet`.
- A guided question menu for the on-device AI, on all three surfaces. A model can now ship its own curated questions; the web page gets a "Guided:" row of group/question/subject dropdowns that fills the ask box, the display's LLM Chat opens the same picker with X, and the command line gets `llmmenu` to list what a model offers and `llmask <group> <template> [entity]` to ask one (`llmask repeat` re-asks the last). The web interface gained `GET /api/llm/menu`.
- `radiopower [on|off|toggle]`: an airplane-mode switch for the whole 2.4 GHz radio, powering WiFi and ESP-NOW down together rather than just dropping the network connection. Turning it back on restores exactly what was running. It appears as a "Radio" row in the display's Quick Settings and on the glasses' WiFi page, and is runtime-only, so the radio returns to its configured state on the next boot.
- `deepsleep`: powers the device off in the closest way an ESP32 can, with no wake source, so only the physical reset button brings it back. This is what Power Off on the glasses now runs.
- `espnowchannel` sets the radio channel two devices meet on when there is no WiFi to follow: pin it to 1-13, `auto` to follow the access point you are joined to, or `resync` to force the radio back onto the right channel now. With no argument it prints the preference, the channel the radio is actually on, and an OK/MISMATCH verdict. Both devices need the same value to meet away from a shared access point. Also on the display, the glasses, and a Radio Channel card on the web ESP-NOW page.
- `espnowdiscovered` lists what the discovery window has heard - name, MAC, signal strength, and how many seconds ago - holding up to 16 devices and dropping anything unheard for 15 seconds.
- Secure sensor fetching over the mesh: a master can ask a paired worker to stream a chosen set of sensors for a fixed lease, and the worker stops on its own when the lease runs out. The worker must opt in with `espnowacceptsensorcontrol on` (off by default) and name who may ask, via `espnowmasterfingerprint` and `espnowbackupfingerprint`; a request from an unmatched device identity is dropped.
- `micsource [auto|pdm|g2]` makes the microphone a device-wide choice, so a board with no microphone hardware of its own gets a working one as soon as the glasses connect. `auto` uses the onboard mic when the board has one and the glasses otherwise. Selecting `g2` before the glasses connect is allowed and takes effect when they do.
- `debugflags` prints the live debug mask as four hex words followed by the name of every category currently switched on, and counts any bits it cannot name.
- Settings > System Logging gained a "Debug message categories" checkbox grid covering every debug category the firmware has, grouped under family headings. The same value can be set with `systemlogflags <0x...>`.
- `sensorlogmask` chooses which sensors get logged and `sensorlogformat` picks text, CSV or track output, both without starting a session. Sensor logs gained size and rotation settings (256 KB and 3 old logs by default).
- The log viewer can now read the device's always-on logs - errors.log, system-events.log, events.log and i2c_errors.log - with real dates instead of raw numbers, event lines filed under the event kind they carry, and a new EVENT level in the filter.
- Automations can act on how far you are from a saved map waypoint: `WP_DIST:<name>` gives metres from the current GPS fix, for example `IF WP_DIST:Home > 200 THEN closewifi`. The name is matched case-insensitively, and the condition is simply false when maps are off, there is no fix, or no such waypoint exists, so an automation cannot fire on a missing reading.
- The device's 134 event kinds are now grouped into eleven named families. `events kinds` prints one section per family with a count, and the same grouping drives the event pickers on the display and the glasses and the notification list on the web Settings page.
- Notifications can be pushed to the glasses as native cards on the lens, titled with the event's family. The card is only offered while the glasses are connected, and the person they are paired to is treated as the viewer, so admin-only kinds and that person's preferences decide what appears.
- The glasses can show true firmware-native notification cards, drawn by the glasses themselves rather than the full-screen placeholder `g2notify` uses. Send one with `g2nativenotify <title>|<body>`; `g2nativenotify selftest` checks the checksum path first.
- `taskstats json` and `perftop json` return machine-readable output, which is what the phone app's performance view and the display's Perf screen both read, so all three show the same numbers from the same source.
- Join a WiFi network from the glasses: tapping a network in Scan Networks opens the lens keyboard for the password and saves it with `wifiadd`. Both on-screen keyboards also gained a symbols page, so real passwords and HH:MM times can be typed.
- Folder rows in the glasses file browser show how many items are inside, as "[12]" after the name ("[99+]" past ninety-nine), the same count the web and phone app show.
- Creating a user from the web Settings page now includes a Role picker. Roles above your own are shown greyed out and marked "(requires higher role)" rather than hidden.

### Changed
- Both menus were rearranged into the same six categories: System, Config, Connect, Hardware, Apps, and Power. On the display "Tools" is now "Apps" and holds ESP-NOW, Files, Maps, LLM Chat and Automations; on the glasses "Sensors" is now "Hardware" and "Network" is now "Connect", and Status, Settings and Tests are no longer top-level rows.
- Config > Settings on the glasses is now an editor, not just a viewer. Tap an entry to change it: a switch flips, a choice opens a tick-list, and anything else opens the lens keyboard pre-filled with the current value. Every change is saved by running that setting's own command, so it is checked and logged like any other. Settings that cannot be edited safely say so ("Read-only", "Secret - edit on web", "Bitmask - edit on web").
- The display's settings editor can now edit text and multiple-choice settings, not just numbers and switches. A setting with fixed choices opens a scrollable list; a free-text setting opens the keyboard pre-filled.
- ESP-NOW pairing is now discover-then-accept instead of instant auto-pair. `espnowpairmode` opens a discovery window, you pick a device and send a request with `espnowpairrequest`, and the other side has to answer `espnowaccept` or `espnowreject`. On the display an incoming request pops a prompt wherever you happen to be, defaulting to No, so an unattended device never pairs itself.
- Actions taken from the glasses now run the real commands. Restart, RAM Flush and Power Off run `reboot`, `ramflush` and `deepsleep`; the connect entries run `openg2`, `closeg2`, `ringconnect` and `ringdisconnect`; Bluetooth actions on the display dispatch `openble`, `closeble`, `bleadv` and `bledisconnect`. They obey the same permission checks as everywhere else and each gets a normal audit-log line.
- Commands arriving over MQTT and from on-device voice recognition now run in the same single queue as every other command source instead of on their own background task, so two sources can no longer collide on shared state mid-command. Their output is labelled `[mqtt]` and `[voice]` and the audit log records them as such.
- Routine happenings no longer pop a banner or a web toast by default; they go straight to the notification center. Affected: USB plugged and unplugged, a successful sign-in, a setting change, a sensor starting or stopping, a file deleted, wake word and voice commands, a WiFi network added or removed, ESP-NOW switched on or off, a mesh peer pairing, and battery reaching full. Security and safety events always interrupt.
- Turning the network on or off is now admin-only: `openwifi`, `closewifi`, `wifidisconnect`, `radiopower`, `openhttp` and `closehttp`. So are the Bluetooth controls (`openble`, `closeble`, `bledisconnect`, `bleadv`, `bleautostart`, `blemode`, `bleautoreconnect`), the wearable connect verbs (`openg2`, `closeg2`, `ringconnect`, `ringdisconnect`), and `openmqtt`/`closemqtt`. Read-only status commands stay open to any signed-in user. An automation owned by a non-admin that calls one of these will now fail, since automations run as their owner.
- Bluetooth no longer starts itself at boot on a newly set-up device; "Auto-start at boot" now defaults to off. Choose the "G2 Companion" profile during setup, or run `bleautostart on`. A peer already set to auto-reconnect still brings the radio up in client mode.
- `useradd` can create an account at a role directly: `useradd <username> <password> [0|1] [guest|user|admin|superadmin]`, with the two optional pieces in either order. You cannot create an account ranked above your own, and the check runs before the account exists so a refusal leaves nothing half-made. `userpromote` now also accepts `user` and `userdemote` now also accepts `guest`.
- Usernames are restricted to letters, digits, dot, underscore and hyphen, 1 to 64 characters, and passwords to 6 to 64 characters - the same rules whether an admin runs `useradd` or someone submits the sign-up form.
- `fileview` now pages through a file instead of cutting it off at 8 KB. It takes a page number, each page is about 3.5 KB broken at line ends with a `page 2/7` header, long lines wrap at 200 columns, and stray control bytes are dropped so opening a binary by mistake no longer sprays escape codes at your terminal.
- UltraSaver no longer makes the device feel broken to use. Its headline 40 MHz is now reserved for when idle power-saving has already blanked the screen; while you are using the device it holds 80 MHz, because 40 MHz made the screen and controls roughly six times slower to respond.
- `closewifi` now actually stops the radio hunting for the network it just left, and powers the radio down completely when nothing else needs it. Previously the driver kept scanning channels for the lost network, which could knock ESP-NOW off its channel.
- The "Debug Message Categories" list on the Logging page is now generated by the device rather than hand-written into the page, so it covers every category instead of the roughly forty it listed. The hand-maintained list had fallen about 71 categories behind.
- Settings entries that are really a set of on/off choices now render as a labelled checkbox grid with Select All and Select None instead of a raw number or hex box.
- Notification lists on the web Settings page and the Dashboard are grouped by event family and collapsed by default, with a count and a "set all" control per family. One flat list of about 134 dropdowns is what made this unusable.
- The web interface stopped scraping the command line for status. The Bluetooth, ESP-NOW, Speech, MQTT, Automations, Logging and notification screens now read purpose-built read-only addresses, which is also what lets a view-only guest load those pages at all.
- Promote and Demote on the web move one tier at a time and say which tier. Accounts you cannot act on show "Higher-privileged account - no actions available at your role" instead of a row of buttons guaranteed to fail.
- Log files moved into one capture tree: system logs to `/logging_captures/system/` and sensor logs to `/logging_captures/sensors/`, created at boot.
- System logging remembers which categories you chose. `log start flags=0x...` saves the mask, a plain `log start` re-applies the last one, and auto-start replays it at boot instead of logging whatever happened to be enabled. The tags choice sticks too.
- Model files carry their metadata in a new sectioned layout, which is what makes room for a question menu inside the model. Models need converting again with the current converter. An older model still loads and answers, but this firmware ignores its description, icon and topic list - so a model that used to refuse off-topic questions will answer them.
- Voice control listens through whichever microphone `micsource` selects, and starting speech recognition now tells the glasses to actually stream audio instead of arming the local decoder and hearing silence. Speech-recognition logging follows the `debugsr` family rather than the microphone switch.
- The microphone is no longer labelled PDM-only across the interface, and "Connected" now means a microphone is reachable at all - onboard or via glasses - rather than whether it happens to be capturing.
- Work that talks to the sensor bus is kept off the processor core that handles WiFi and Bluetooth: starting sensors, powering the camera, camera-AI detection and the microphone visualizer each run on a fixed core now.
- More scarce internal memory stays free: the thermal camera's driver object (about 4.7 KB of calibration data), the I2C device table, several command response buffers, and the ring's checksum table moved to external memory or program flash.
- A backup's list of protected fields is now built from the file that was actually created, naming every encrypted value it contains plus each user's stored password. It was a two-line hardcoded guess that had drifted. A cross-device restore now blanks values encrypted with the source device's key instead of writing dead blobs.
- A peer that has gone away stops eating airtime: heartbeats to a peer unheard from for 30 seconds slow to one every 10 seconds, then 20 after two minutes, then 30 after five. Any heartbeat back puts it straight to full rate.
- Every `debug*` switch now rejects anything that is not 0 or 1 and prints its usage line, instead of quietly treating any other number as "on".

### Fixed
- The device no longer panics and restarts whenever it loses or drops a WiFi connection. The handler that logged the lost connection ran on a system task whose stack had been cut to a quarter of its intended size, and the logging overflowed it. The stack is restored and the logging now happens on the main loop.
- The device no longer crash-loops when you take it out of range of your home network with GPS running. Every sensor on the I2C bus now runs on the second processor core, away from the WiFi work; out of range the WiFi stack hunts hard for the missing network and starved a GPS read mid-transaction, wedging the bus and resetting the device within seconds of boot.
- Connecting to or disconnecting from a WiFi network no longer knocks the ESP-NOW mesh off the air, and the mesh keeps working when you join, leave, or roam between networks. Peers now follow whatever channel the radio is actually using, and the device re-pins its channel whenever the connection changes.
- ESP-NOW messages are no longer silently dropped on a device not connected to WiFi - out and about, with your home network nowhere in range, which is exactly when the mesh matters most. The radio's power-saving mode slept the receiver between beacons and was only switched off after a successful WiFi join; it is now switched off whenever ESP-NOW starts.
- Later pages of the glasses settings module list are reachable again. The list tried to fit ten modules plus the view switch, back row and both page arrows onto one screen; the last row was silently dropped, and it was the "Next page" arrow.
- Setting rows on the glasses show the setting's name instead of its storage key. Every debug entry shares the storage key "enabled", so the whole debug module rendered as identical "enabled=..." rows.
- Errors and warnings written to the system log were all filed under the AUTH category, whatever raised them. They now carry the category of the subsystem that produced them, so filtering by category or colour works for error lines.
- `debugespnow` and `debugespnowcore` control the same category but were saved as two separate settings, so switching it off with one and on with the other left the device disagreeing with itself after a restart. They are now one setting.
- Recordings are no longer written with a wrong WAV header. Every recording is 16-bit, so a device left on `micbitdepth 32` no longer produces a file that plays as noise, and a recording made through the glasses is stamped 16 kHz instead of the onboard mic's rate.
- Microphone sample rate, gain and bit depth now survive a reboot. All three replied "(saved)" but were never written to the settings file.
- On the display's Microphone screen, Y really starts and stops a recording. It used to only flip the on-screen "REC" label - no file was opened and nothing was ever saved.
- Seeking a station on the FM radio no longer freezes the device. `fmradioseek` starts the seek and returns immediately; previously it sat on the shared sensor bus for up to five seconds, stalling the gamepad and display with it.
- LED effects no longer lock up the device while they run. `ledeffect` starts the effect and returns straight away, and `ledeffect off`, `ledcolor` and `ledclear` genuinely cancel a running one. Previously the command ran the whole effect inline.
- Running an automation from the display now tells you what actually happened. It used to flash "Running..." set after the work had already finished, and nothing kept the screen refreshing, so the message stayed frozen indefinitely. You now get "Done" or "Run failed", and action messages fade on their own.
- Back-to-back notification banners no longer cut each other off. A banner arriving while another is showing waits its turn (up to twelve queued) and appears as soon as the ribbon frees up.
- Connecting the R1 ring from the glasses no longer looks like it failed. The command returns as soon as the attempt starts, but the scan and handshake take several seconds, so the menu repainted "disconnected" and never updated. It now shows "Ring: connecting..." and flips when it really is.
- Paired glasses and rings no longer end up with no owner, and signing out at the glasses or banning the person who paired them no longer strands the lens. Ownership is re-assigned immediately, falling back to the device's founding account. An unowned pairing was the cause of glasses-menu commands running as nobody and being refused by admin checks.
- Deleting a user whose name was passed in quotes now works. The Users screens quote the name so names with spaces survive, but `userdelete` compared the quote characters as part of the name, so nothing ever matched.
- The user list in web Settings shows the right role. A Super Admin matched neither the admin nor the user test and was drawn as a plain "User" with a Promote button. Demoting a Super Admin also no longer drops them two tiers in one click.
- The Migration Tool's browser request to `/api/backup` no longer fails with a CORS error. Full-featured builds register about 110 web addresses but the server only had room for 100, so the last handlers registered were silently dropped; the budget is now 160 and a failure to register is reported instead of passing silently.
- The Reboot button on the Settings page no longer blanks the page when the reboot is refused, and the ESP-NOW user-sync switch no longer claims to be Enabled when the device refused. On the Bluetooth page, "Auto-Start on Boot" and "Require Authentication" now flip only after the device confirms.
- Refused actions in Settings report the device's actual reason instead of "Error: Error: ...".
- On the Speech page, an error from the model-file listing is no longer turned into a fake model. A refusal like "Error: Permission denied" was split on spaces and its last word offered as a selectable model file called "denied".
- A command whose answer is too big for the connection it arrived on now says so, with the size and the limit, instead of handing back a torn-off fragment that looks like a complete answer. That silent cut is how `events kinds json` reached MQTT as a fragment and how the web notification editor got a bare "OK".
- `events kinds json` returns the list of event kinds instead of a bare "OK". The list was printed to the console while the actual reply was just the word OK.
- The Notifications section on the web Settings page works again. It said "Not available (admin login required)" even to an administrator, because the machine-readable form of `notifydevicekind list json` grew past what any connection can carry back.
- Removing your last saved WiFi network now sticks; `wifirm` on the final network appeared to work but the empty list was never written to disk. A settings save issued after a failed settings load no longer rewrites the network list at all, so a bad load cannot wipe stored networks.
- Saving, removing or re-prioritising a WiFi network now reports a failed write instead of claiming success and quietly reverting on the next reboot. A full list returns a proper "saved-network list is full" error rather than a misleading blank-SSID message.
- `wifiscan json` no longer breaks when a nearby network has a quotation mark or backslash in its name. Results are now properly escaped, and a crowded area is trimmed with a `dropped` count rather than running past the end of the reply.
- `wifiinfo` showed a blank "Saved SSID" even with networks saved - it read a dead single-network field frozen empty for the life of the device. It now shows your top-priority saved network, or "(none)".
- A WiFi network saved during first-time setup on a freshly erased device was kept in memory but not written to storage, so it was gone after the first reboot.
- Viewing a file over serial, the event stream or Bluetooth showed only the first 255 bytes, because the whole file was sent as a single message and the output path clamps one message at 255 bytes.
- `ramflush` never brought the camera or the on-device model back after the reboot; it checked for them using feature switches that do not exist in this firmware, so both always read as "was not running".
- Waking from idle power-saving now always restores the clock speed it lowered. The wake path only ever un-did a downclock from above 80 MHz.
- Requesting an account no longer lets the same name pile up in the approval queue, the queue is capped at 32 outstanding requests, and the pending list is written as real JSON so a name containing a quote can no longer corrupt the file.
- Lines sent to the web console appeared twice when WiFi was down - added once by the normal delivery path and once by a backfill that was no longer needed.
- The Power menus now scroll; all three drew every entry unconditionally, so adding a row would have pushed one off the bottom with no way to reach it. Yes/No confirmation boxes are no longer clipped by the header bar.
- The status and network screens now separate the radio being powered from being joined to a network, so "(off)" no longer reads as the radio being powered down when it is merely disconnected.
- The settings list on the display no longer shows rows it cannot edit. Secrets, read-only entries and settings hidden because their sensor is absent are filtered out of the list, the navigation and the first-item jump using one shared rule; previously drawing and the cursor used different rules, so scrolling could land on a row that was not on screen.
- Backing out of a screen with the Home button no longer leaves it half-finished for next time.
- Starting or stopping the FM radio from the glasses sensor list used to send `openfm`/`closefm`, which are not real commands. It never showed up because no board with the FM radio had shipped.
- Turning the microphone on or off from the glasses no longer saves the auto-start preference when the microphone failed to start.
- A glasses microphone recording no longer hangs forever when the temple carrying the audio drops mid-session; the disconnect stops the capture, closes the file and releases the microphone.
- If the glasses disconnect while they are the microphone source, the mic stops reporting itself as live within one refresh instead of showing an active mic with a dead level meter.
- `g2status` no longer reports "idle" when the glasses client was never started - it now says "off" - and says "connecting" while only one temple is linked instead of claiming "connected". The web Bluetooth page reports the same states honestly.
- Unpairing a device now cleans up after itself completely: the peer's stored identity, any half-written temp file, and the now-empty folder are all removed. In direct mode it also stops being counted as an online peer.
- A mesh message too large for the receiver to reassemble now fails immediately with a clear reason instead of appearing to send successfully.
- Sensor streaming on a worker no longer risks crashing or wedging the device; stopping the last sensor could have two parts of the firmware tear down the same task at once, and the task's shutdown left a stale reference that meant streaming could never restart until reboot.
- Retry on a guided AI question re-asks the same question instead of banning the words of the previous answer. That behaviour is right for a question you typed but guaranteed a worse answer for a fixed fact question.
- Loading a model from the web page capped the context window at 2048 tokens even when `llmmaxcontext` was set higher. The web page is the only place that setting is read, so a raised value never took effect.
- When memory is short as a model loads, the device shrinks its context window to fit - which used to happen silently and left the model answering in one or two words. It now says so on every surface and records a system event.
- `outserial` no longer accepts nonsense; `outserial banana` was read as 0 and silently switched serial output off.
- `devices json`, `sensors json`, `features json` and `devicefile` now say the list outgrew the response buffer instead of returning a document silently cut in half.
- Commands run in the first moments of boot get the same output allowance as the same command run a moment later.
- Sensor-log auto-start no longer tries to create the old `/logs/sensors` folder before writing, which would have aborted the start.
- `log start` with a nested path now creates every missing folder along the way instead of only the last one.
- The battery log table keeps its column headings visible while you scroll and fits the width of the panel.

### Removed
- The `g2mic` and `setmicsource` commands. There is one device-wide microphone choice now, `micsource [auto|pdm|g2]`, which both recording and voice control follow. Low-level probing is still available via `g2micon`, `g2micoff` and `g2micstats`.
- The `outweb` and `outdisplay` commands and the "Web Output", "Display Output" and "G2 Glasses Output" switches. None of them routed anything - output to the web page follows the web server being up, output to the glasses is turned on per session with `outg2`, and the display console was never gated by that switch. "Serial Output" (`outserial`) is the one output switch that is saved.
- The unused output-routing web addresses `/api/output` and `/api/output/temp`. No page ever called them.
- The unused single-network `wifiSSID` and `wifiPassword` settings. Saved credentials have lived in the saved-networks list for a while and nothing read these.
- The "All ESP-NOW" master checkbox in the ESP-NOW debug settings group - a duplicate that switched the same logging as "Core". The `debugespnow` command still works as an alias of `debugespnowcore`.
- The "Auto-Start" row from the display's Logging menu. Those switches now live in Config > Settings, and the old row only ever showed and toggled the sensor-log setting despite sitting above both.

### Security
- Actions taken from the glasses no longer quietly bypass the permission check when the device is busy. Every toggle on the WiFi, Bluetooth, HTTP, ESP-NOW and sensor screens used to fall back to changing the setting directly if the command queue was full, which skipped the permission check entirely. They now do nothing and log it.
- If the glasses have no recorded pairing owner, taps are refused outright instead of running as an anonymous user.
- A command arriving over an outside connection with no signed-in account is refused with "Authentication required" and logged as a failed attempt. An empty identity had been slipping past the guest and admin checks.
- An empty identity is never treated as an administrator. If the account file could not be parsed, the "first account is the owner" fallback compared an empty name against an empty name and matched, so an unnamed caller could pass admin checks.
- Demoting the first account in the user list now takes effect. The device treats the first-listed account as an administrator when no role is recorded - a fallback for user files predating roles - but that fired even when the account had an explicit role of user or guest, so a demoted first account kept admin rights.
- The audit log no longer records WiFi passwords in the clear. Redaction counted plain spaces to find the password, so a quoted network name containing a space shifted the count and logged the password unmasked.
- The audit log now shows which role a new account was given. `useradd` masked everything after the username, so creating a plain user and creating a super admin left identical entries.
- The sign-in page no longer trusts the username it echoes back. A failed login redisplayed whatever was typed straight into the form's value attribute, so a crafted username could inject markup into the page shown to the next person at that address.
- Requesting an account is now rate-limited and validated like signing in, and the failure page shows one of a fixed set of messages instead of splicing the device's raw command output into a public, unauthenticated page. Sign-in and account-request submissions are capped at 2 KB; a huge body previously got a matching allocation before anything checked it.
- Rejecting a reserved username answers a plain "Invalid username" instead of naming which reserved word was hit, so the sign-up page no longer confirms that internal identities exist.
- Restoring a backup over the network no longer writes to storage on its own. During first-time setup the device accepts the file, holds it in memory and prints "BACKUP RECEIVED - CONFIRM ON DEVICE"; nothing touches flash until someone answers the prompt on the display or types yes/no at the serial console. Previously anyone who could reach the device on the network during setup could overwrite it outright.
- Sensor readings no longer go out over the mesh as a plaintext broadcast any listening device could pick up. A worker now sends each reading as an encrypted message addressed only to the master holding the lease, with no fall back to plaintext. Note the consequence: on a mesh, `espnowsensorstream` on its own no longer delivers anything - the master has to take out a lease with the fingerprint-checked sensor request described above, and until it does, the web ESP-NOW page's sensor-streaming toggle will report success while no readings arrive. Bonded-pair sensor streaming is unaffected.
- File transfers between paired devices require an established encrypted session in both directions. Knowing a paired device's address is no longer enough to push a file, cancel someone else's transfer, or claim a transfer failed.
- The special bonded-pair files a partner sends (its settings, manifest and schema) are accepted only from the configured bond partner, while bond mode is on and that partner is online. Another paired mesh device can no longer overwrite what your device believes its partner's settings are.
- `espnowsensorstream` can only be run at the device itself now, so a signed-in remote account can no longer switch on another device's sensors through general remote command execution.
- File access now recognises guests and super admins. A guest can read what its role could already read and nothing else; a super admin has unrestricted access, including the certificate, key and firmware files hidden from everyone else. Denied-access log lines name the role that was refused.
- Commands sent over Bluetooth are recorded with the connected phone's address instead of a bare "ble", so the audit log says which device ran what. When `blerequireauth` is off, those commands run as the reserved name AuthBypass, matching serial and the display.
- File content shown inside the web interface now escapes apostrophes as well as quotes and angle brackets, closing the remaining way a file's contents could break out of a single-quoted attribute.
- A guest signed in at the display can no longer change settings; both Config > Settings and the Quick Settings panel refuse guest input.

## [0.99.0] - 2026-07-18
Adds a Super Admin role above admin so the most destructive commands are no longer in reach of every admin, a `ramflush` command that reboots to reclaim memory and brings your running features back with it, and a round of ESP-NOW reliability work. Several commands that could reboot, wipe, or reach across the mesh were admin-gated for the first time.
### Added
- Super Admin: a new role above admin, granted with `userpromote <user> superadmin` and removed with `userdemote <user> admin`. Only a super admin can run the commands that can destroy or take over the device - factory reset, formatting storage, regenerating the device identity, changing the mesh passphrase, and the switches that control whether serial, display, and Bluetooth require a login.
- `ramflush`: reboots the device to reclaim fragmented memory, then restores the features that were actually running when you ran it. It never changes your configured autostart settings, and it deliberately forgets the session if anything else caused the restart, so a feature that wedges the device cannot bring itself back on the next boot.
### Changed
- A bonded ESP-NOW peer now acts with super admin rights. Bonding joins two devices as one unit and the bond token is the proof, so the far side no longer needs a separate login. Ordinary mesh pairing is unaffected and still gets only the role the account was given.
- About two dozen commands that take real action are now admin-only: `power` and `powersave`, the remote ESP-NOW verbs (`espnowremote`, `espnowfetch`, `espnowbrowse`, `espnowsendfile`), the bond control verbs, `imagesend`, `features`, `log`, and `automation run`/`trigger`. Read-only status commands stay open. An automation owned by a non-admin that calls one of these will now fail, since automations run as their owner.
- A regular admin can no longer demote, ban, delete, or reset the password of a super admin. A super admin can do all of those to a regular admin, and the first account stays protected from everyone.
- ESP-NOW reliability: the receive ring and broadcast trackers moved off fixed arrays onto checked allocations, and several large tables moved to PSRAM to free scarce internal memory. The mesh fingerprint is now verified on both send and receive, and regenerating the device identity with `--confirm-wipe-all-bonds` now clears every stored peer.
### Removed
- The `espnowbuffers` command and the `txQueueSize`, `rxBufferSize`, `chunkSize`, and `fileChunkSize` settings. These tuned buffers that are now sized automatically.
- The "Reassembly Timeouts" line from `routerstats`, along with the counter behind it.
### Fixed
- The FM radio driver failed to compile on any board with the radio enabled, because of a half-finished rename. Boards with FM radio switched off were unaffected, which is why it went unnoticed.
- `ramflush` checked whether the gesture sensor was running using a setting name that does not exist, so it always read "off". Restoring a session could therefore switch off a gesture sensor you had configured to start automatically.
- Stack usage reported for kernel tasks is now labelled as an estimate. Only the free-space column was ever measured; the rest assumed a fixed margin and was printed as though measured.
### Security
- Resetting another user's password now obeys the same rank rules as promoting or banning them. Previously any admin could reset a super admin's password and then sign in as them.

## [0.98.9] - 2026-07-18
Brings a batch of features to the G2 glasses display: automations and ring health readouts on the Apps menu, a live view of on-device AI replies, plain-text and CSV file previews, and map panning.
### Added
- Apps > Automations on the glasses: browse your saved automations, run one, and switch it on or off. The on/off badge only changes when the device confirms it, so a denied action will not look like it worked.
- Apps > Ring: a live readout of heart rate, heart-rate variability, blood oxygen, and battery from a paired R1 ring. Values that are not yet known show as "--" rather than zero.
- A read-only view of on-device AI conversations on the glasses, showing prompts and replies as they stream in. This is a first pass: it shows the most recent part of the answer, with scroll-back still to come.
- Text and CSV file previews in the glasses file browser, alongside the existing JSON view.
- Map panning from the glasses: step the map north, south, east, or west.
### Changed
- The three separate paged-text viewers on the glasses (files, settings, and ESP-NOW chat) now share one engine. Long lines wrap instead of being cut off, which is what makes CSV and plain text readable on the lens.
- Several glasses screens keep their row buffers in PSRAM, freeing scarce internal memory.

## [0.98.8] - 2026-07-18
A small round of fixes.
### Fixed
- Viewing a file in the web interface now follows the theme you chose in the app. Previously it followed the browser or operating system setting, so a light-mode app could open a file as white text on black. Plain text, CSV, and empty files were unstyled entirely and now match the rest of the interface.
- Merged GPS tracks no longer draw a long straight line across the map. Where a stitched log jumps more than five miles between fixes, that leg is left undrawn instead of being joined up.
- The device no longer restarts itself after sitting idle. Entering and leaving power saving changes the processor clock, which could collide with a sensor read already in progress; the switch now waits for the sensor bus to be clear.

## [0.98.7] - 2026-07-14
A device-wide event system is the centerpiece: a single event register now records what happens on the device, drives notifications, and lets automations react to live events. Notifications were rebuilt on top of it with per-kind and per-user controls. Also splits debug settings into their own file and fixes a batch of bugs.
### Added
- System event register: the new `events` command shows the most recent system events (last 48), each stamped with who or what caused it (e.g. "by web:hub"); `events kinds` lists every event type — the same vocabulary automation event triggers use. Events are also written to a durable, machine-parseable log at `/system/sys_logs/events.log` (one line per event, capped at 256 KB, on by default via the `eventlog` setting), with a gap marker if events ever outrun the writer.
- Event-triggered automations: automations can now fire the moment something happens on the device, not just on a clock or interval. Choose "On Event" (`type=event on=<kind>`) with an optional case-insensitive `match=` filter on the event's subject/detail. Event triggers fire even when the clock isn't synced (when time-scheduled automations can't run), are rate-limited to about once every 2 seconds per automation to prevent runaway loops, and round-trip through automation import/export.
- Events across the device: dozens of subsystems now raise named events that feed automations and the notification/event log.
  - ESP-NOW & mesh: peer online/offline, auto-pair complete, text/file received, bonded peer online/offline, an unpaired device probing the bond channel, ESP-NOW on/off, pairing window open/close/expire, backup-master promote/demote, an authenticated remote command running here (and, on the sending device, the command being sent and its result coming back), a failed remote-command login, and metadata changes.
  - Sensors & inputs: IMU shake/tap/freefall and orientation flips, APDS gesture swipes, presence detected/cleared, GPS fix gained/lost, FM-radio RDS station name, and gamepad/rotary-encoder buttons — plus a "sensor fault" event when a sensor auto-disables after repeated I2C errors (IMU, ToF, thermal, GPS, presence, gesture, gamepad, encoder).
  - Camera, audio & on-device AI: camera on/off, photo saved and video recording finished (with filename, plus frame count for video), a microphone recording saved, and the camera-AI recognizing or losing an object (Edge Impulse object detection).
  - System: battery and charger changes; WiFi, MQTT, BLE, and glasses connect/disconnect, plus WiFi networks added or removed and connection failures; the first successful clock sync; storage mounts, file deletes, low-storage and SD write-failure warnings, and a failed settings save; logins (success and failure, now including MQTT and web), user account and password changes, and access requests; per-sensor start, stop, and start-failure; voice wake and commands; on-device model load and generation; power-save enter/exit; and an intentional reboot (posted on the next boot, tagged with its reason — reboot command, first-time setup, factory reset, or the G2 power menu). (`events kinds` lists the full set.)
- A codebase-wide event-coverage pass added the security, fault, and capability happenings that were still missing: privilege and access actions (a user promoted, demoted, or banned; an IP banned; a brute-force lockout; an ESP-NOW peer unpaired or the device's identity rotated; voice control armed; a storage volume formatted; glasses silent mode), fault conditions (a device crash, an MQTT or on-device-model start failure, an unrecoverable LLM engine fault, an RTC that lost power), and more (a microphone recording started, thermal-sensor motion, an automation firing). Security alerts and faults also raise a notification; the rest are automation-triggerable and in the event log.
- A second pass rounded out the vocabulary with service and session lifecycle (web server up/down, Bluetooth on/off, TLS certificate generated, a session logout, power mode changed, battery full, the on-device model unloaded, voice control disarmed, glasses interactive session start/end), configuration and audit actions (factory reset, a feature toggled, firmware updated, a backup created or restored, a config file failing its integrity check, a stored secret failing to decrypt, a denied privileged command, a mesh passphrase change, an ESP-NOW output tap or failed file transfer, an automation created/deleted or an action dropped mid-run), and sensor thresholds (a thermal hotspot, a ToF object approaching or leaving, the FM radio tuned, walking started/stopped, continuous camera-AI detection on, an MQTT sensor discovered). The device now raises about 130 distinct event kinds.
- Per-kind notification policy (admin): the new `notifydevicekind` command sets each notification kind's device-wide visibility — `all`, `admin` (admin viewers only), or `off` — saved to `/system/notifications.json` and applied across the OLED banner, web toast, and notification center. The web Settings page gains a matching admin-only "Notifications" section.
- Per-user notification mutes: the new `notifyusermute` command, and a "Customize notifications" / "My notifications" panel on the web dashboard, let any signed-in user silence specific notification kinds just for themselves. Muted kinds disappear from that user's banners, toasts, and notification center only; the underlying events and any automations are unaffected.
- Notification channel switches: independent device-wide on/off switches for the three notification sinks — OLED banners, web toasts, and the notification center — on by default.
- Notification diagnostics: the new `notifstats` command reports pipeline counters (events that became banners/toasts, how many were filtered by device policy or per-user mutes, suppressed by a per-kind cooldown, or dropped; `notifstats reset` zeroes them), and the new `debugnotifications` flag streams live pipeline diagnostics.
- More notifications: Bluetooth connect/disconnect, G2 glasses connect/disconnect and worn/removed, and web sign-in success/failure (web logins previously raised no notification, unlike the CLI and OLED).
### Changed
- Notifications were rebuilt on the event bus: every subsystem posts an event and a single rules table decides what becomes a banner, toast, or notification-center entry, with per-viewer routing (admin-only kinds and per-user mutes) and per-kind cooldowns. Most existing notifications are unchanged, but a few were retuned in the cutover: the failed-login cooldown is now 30 seconds (was 10), USB connect and disconnect are cooled independently, and the "remote command running" notification on the executing device is now recorded to the event log instead of popping on screen.
- The on-device notification center now draws from the unified event log and filters by whoever is logged in at the display, so per-user mutes and admin-only kinds are honored on the local screen too.
- Debug flags — plus the log level, the web-console toggle, and the memory-sample interval — moved out of `/system/settings.json` into a new `/system/debug.json`. They were roughly half of the ~5 KB settings document and every toggle rewrote the whole file; splitting them out frees that space for other settings and limits a debug change to a small, isolated write. The web, bonded-peer, and G2 settings views are unchanged, and device backups now include the new file.
- `log start flags=` now accepts a full 256-bit debug mask (one hex string up to 64 digits, or colon-separated 64-bit words highest-first) instead of the old 128-bit form. Debug flags were regrouped by family into per-byte banks, so raw hex masks written for earlier firmware no longer select the same categories; the named per-feature toggles (`debuggps`, `debugwifi`, …) are unaffected.
- The OLED status ribbon uses larger, cleaner icons — a checkmark when linked, an X when down, a refresh glyph while syncing, and a magnifier while searching for peers.
- Changing the FM radio volume now shows a brief "Vol: N/15" banner on the OLED instead of posting a notification, so routine volume tweaks no longer pile up in the notification center.
- The internal ESP-NOW message-type numbering was reorganized; there is intentionally no cross-version compatibility, so every meshed or bonded device must be reflashed to this version to talk to the others.
### Fixed
- Multi-trigger automations built in the web UI are no longer silently dropped: the command parser now understands backslash-escaped quotes, so secondary triggers, quoted command text, and event match patterns are parsed in full instead of being cut off at the first inner quote.
- ESP-NOW traffic capture to SD now records frames. With capture enabled it had been silently writing nothing because it filtered on an outdated protocol version that no live frame matched.
- The thermal camera and distance (ToF) sensor tasks no longer peg a CPU core at 100% while their polling is paused or the sensor isn't ready; they now idle like the other sensor tasks, saving power and freeing the core.
### Removed
- The `debugespnowencryption` debug toggle was removed — it never controlled any log output, so enabling it did nothing.

## [0.98.6] - 2026-07-13
First-time setup now works fully over a serial-only connection, and a bug that silently disabled ESP-NOW during setup is fixed.
### Fixed
- First-time setup over serial (no OLED) can now choose HTTPS and Server/G2-Bluetooth modes, matching the serial/OLED options already offered for the WiFi, MQTT, and ESP-NOW pages.
- Typing a device name at the ESP-NOW setup prompt no longer fell through to the skip branch that silently turned ESP-NOW off; a typed name now configures ESP-NOW so it auto-starts at boot. Fixed identically in the serial, OLED, and CLI setup engines.

## [0.98.5] - 2026-07-12
A small cleanup pass: a latent MQTT link error, dead scheduler code, and an unimplemented automation trigger mode.
### Fixed
- Corrected a misspelled `isMqttConnected()` definition that would have failed to link if MQTT were compiled in.
### Removed
- Dead automation-scheduler code, and the non-functional "once when it becomes true" trigger mode, whose web control was never backed by any logic.

## [0.98.4] - 2026-07-12
BLE file uploads are now limited by free storage instead of a fixed 256 KB cap.
### Changed
- BLE file upload drops the 256 KB ceiling. Uploads stream one append at a time and never buffer the whole file, so the only limit is free storage, matching the web upload. A volume that fills mid-upload returns cleanly ("storage full?") instead of corrupting. Pairs with the companion app's storage-based cap.

## [0.98.3] - 2026-07-12
The on-device LLM runs about 50% faster, with a new per-section forward profiler.
### Changed
- On-device LLM matmul quantizes activations to INT16 once per matmul and accumulates int8xint16 in int32, replacing a per-weight int-to-float convert in the hot loop. HW-validated ~1.6 -> ~2.5 tok/s, output quality-neutral. Weights stay INT8, so PSRAM bandwidth is unchanged.
### Added
- `llmprofile` command/setting: per-section forward timing (matmul vs attention vs the rest) dumped after each generation. Default off, near-zero overhead when off.

## [0.98.2] - 2026-07-12
Automations can now check far more of the device's own state, the trigger form is simpler, and a multi-trigger scheduling bug is fixed.
### Added
- Automation conditions can check about 30 new things, usable in both the "fire when" condition and IF/THEN command logic: battery percent, free memory (heap, PSRAM, storage), uptime, chip temperature, hour of day, day of week, and whether the clock is synced; WiFi state and signal strength, Bluetooth state, and GPS fix/speed/satellites; the on-device model's state; and a range of ESP-NOW/bond signals - bond online/synced/paired/role, bond link signal strength, the bonded peer's free memory and uptime, whether pairing mode is open, how many mesh peers are known, and the oldest peer's heartbeat age.
### Changed
- The automation form now shows one unified "Triggers" list - the main trigger plus a quiet "+ Add trigger" button for extra ones (up to 4, auto-numbered) - replacing the separate always-visible "Additional Triggers" panel.
### Fixed
- Automations with more than one trigger now fire on each trigger's own schedule. Previously only the first trigger's schedule was honored, so an added trigger set to fire sooner than the main one never ran on its own cadence, and the scheduler repeatedly re-read the automations file until the main trigger came due.

## [0.98.1] - 2026-07-12
Fixes to the on-device LLM's domain refusal gate: it stops refusing basic help questions, and the web chat now shows the refusal message for off-topic prompts instead of going blank.
### Fixed
- The domain refusal gate no longer refuses universal help and identity questions like "what are you", "what do you do", or "help" - any model can answer those even though they contain no topic word. Works on the web, the phone app, and the OLED.
- Web chat now shows the model's refusal message for an off-topic prompt instead of a blank reply. The phone app and OLED already showed it.

## [0.98.0] - 2026-07-11
The on-device LLM comes online with guardrails that keep it on-topic and controls to steer its answers, plus a round of auth-store hardening and crash fixes.
### Added
- On-device LLM is now built into the firmware: load a tiny model from LittleFS or SD and chat with it from the web, OLED, CLI, or over BLE.
- Domain refusal gate: a model can carry a list of its own topic words and now declines a prompt that mentions none of them (with a custom refusal line) instead of inventing an answer.
- Answer controls you can tune per model or per message - a confidence gate that prefixes "I'm not sure, but" when the model is unsure, an n-gram blocker that breaks phrase-repeat loops, and a content boost that keeps replies on topic; the phone app can override sampling per message.
- Model info card: a loaded model can carry an icon and a short description, shown on the OLED ready screen.
- New `bootcount` command reports boot count, crash count, and last reset reason.
- Files can transfer to the phone as raw binary over the secure BLE channel instead of base64 (about a third smaller), speeding up offline map downloads.
### Changed
- Web chat and CLI now fall back to your saved LLM settings for any field left blank, instead of forcing fixed defaults.
- Casually typed names (like "bulbasaur") are matched to the model's trained form, so casing no longer hurts answers.
- KV cache defaults to FP16, giving about twice the context in the same memory.
- Re-saving a known Wi-Fi network with a blank password now keeps the stored password instead of clearing it.
### Fixed
- GPS could corrupt the I2C bus when it collided with other sensors; reads are now serialized through the shared bus lock and served from a cached snapshot, and a southern/western-hemisphere sign error in the cached position is fixed.
- Sensor tasks low on stack could hard-fault; they now shut down cleanly instead.
- Large file reads no longer truncate the reply during map downloads.
- The offline map tile cache is now shared safely between the OLED and the glasses.
### Security
- Auth-database hardening against secret loss: the boot counter moved to its own NVS partition so it no longer rewrites the whole user database every boot (a power cut in that window could wipe all logins). Every user-database write is now atomic. Device-key handling self-heals across key derivations, validates decrypted padding strictly, and refuses to overwrite a still-recoverable secret with an empty value after a failed load.
### Docs
- New specs and plans: per-message LLM generation overrides (app integration), an exact-answer retrieval-hybrid plan, and an LLM settings/control-surface audit; updated the BLE secure-channel framing doc for the new binary frame.

## [0.97.5] - 2026-07-07
A much clearer GPS-track experience on the web: readable start/end/direction and stitched multi-log day-tracks.
### Added
- GPS Tracks (web): a loaded track now shows a green START circle and a red END square, each labelled, plus direction-of-travel arrows along the path - so where you began, where you finished, and which way you went are obvious at a glance.
- GPS track stitching: pick several logs in the order you want and merge them into one continuous day-track (`gpstrackmerge` CLI, or the Stitch panel on the web Maps page) - for an outing a power interruption split across several files.
### Changed
- GPS tracks can hold up to 10000 points (was 500); the buffer lives in PSRAM (~117 KB) - about 14 hours of continuous logging at the default 5-second interval.
### Fixed
- Web Maps: the GPS Tracks Load and Stitch buttons (and camera video delete) now quote the file path, so names that need quoting work instead of failing with "cannot load file".
- Stitching or saving a track now writes under the captures folder with the right permissions (was failing with "cannot create output").
- Loading a track over the web now runs with the caller's identity, fixing a "file not found" when the file was really there.
- The track reader now skips a GPS line that has no fix even when other sensors are co-logged on the same line, so a stray comma can't inject a bogus point.

## [0.97.4] - 2026-07-07
Clearer, more legible offline maps on the glasses and OLED, and no more missing chunks.
### Added
- Map feature differentiation on the glasses and OLED: roads render with a thick-to-thin weight hierarchy (highway / major / minor) and each class has a distinct line style, so the map is far easier to read. The G2 lens additionally uses 16-level green shading and surfaces water bodies and coastlines (drawn cleanly, without tracing the tile grid).
### Changed
- G2 glasses maps render at the lens's native 288x144 in 16-level grayscale, instead of a 128x64 1-bit page upscaled 2.25x - crisp uniform lines and feature classes that stand out. The OLED stays 128x64 but now shares the road weight hierarchy and line styles (it can't show brightness at 1-bit, but thickness and pattern read fine).
- Larger default map tile cache: 1.25 MB, up from 1 MB (PSRAM).
### Fixed
- Chunks of the map no longer go missing. Tiles larger than the tile cache's biggest size class were silently dropped every frame, so dense and coastal areas showed rectangular holes; the cache now always sizes its top tier to the largest tile in the map (the generator caps tiles at 20 KB).
### Docs
- Updated the G2 map multi-shade rendering plan for the shipped native-resolution renderer and the OLED / water-coast follow-ups.

## [0.97.3] - 2026-07-06
Maps on the G2 glasses, WPS-style ESP-NOW pairing, and a batch of OLED, web, and build fixes.
### Added
- G2 glasses: a "Maps" page under a new "Apps" hijack submenu renders the offline map to the lens as a list+image compound (Zoom In/Out, Reset View, Recenter); the `g2map` CLI opens it too. GPS and RTC re-enabled.
- ESP-NOW WPS-style pairing mode: open a timed window (`espnowpairmode`, or the OLED ESP-NOW > Pairing screen) on two same-mesh devices and they broadcast a discovery beacon and auto secure-pair. Admin-only; refuses without a mesh passphrase.
- OLED CLI Input page shows an inline OK/FAILED result screen after each command.
- OLED Power menu: "Restart Device" moved to the top menu behind a Yes/No confirmation.
### Changed
- Setup wizard timezone list shows a representative city (e.g. "US Eastern - New York") instead of only an abbreviation.
- Web logging page: the debug-flag checkbox pane is now wired to its select-all/none and flag-collection JS.
### Fixed
- G2 hijack map and camera pages refresh the 60s safety-timeout on every control tap, so active use no longer drops back to the menu mid-interaction.
- OLED Change Password: the on-screen keyboard now draws when a field is selected (was active but never rendered).
- OLED ESP-NOW settings/device-config keyboards exit on a single B press (was leaving a title-less ghost keyboard).
- Build: prefer `-DIDF_TARGET` over a stale sdkconfig so `idf.py set-target` can switch boards without tripping the target-mismatch guard.
### Docs
- Planning docs: sensor reading-envelope / envelope-cleanup / rendering-unification, ESP-NOW pairing-mode brief, a settings.json lifecycle audit, and a G2 map multi-shade rendering plan.

## [0.97.2] - 2026-07-03
Durable system event log: the firmware now keeps a persistent, always-on record of what it does at the system level, so an unexpected event (like an odd startup message) can be read back from the device instead of reconstructed after the fact.
### Added
- logSystemEvent() writes always-on [EVENT][CAT] lines to /system/sys_logs/system-events.log (256 KB capped ring), independent of debug flags and viewable from the web logging page. Early-boot events are held in a small buffer and flushed once the log system is up.
- Lifecycle coverage across boot, filesystem (mount/format, file deletions, orphan cleanup), settings load/save/failures, WiFi, MQTT, HTTP/HTTPS server, ESP-NOW init and mesh/bond peer online-offline, users, I2C buses and sensors, camera, OLED, voice (SR), LLM, automations, and every reboot path - logged in both directions (came up / went down) where it applies.
- Per-boot orientation divider ("Device Powered On | boot #N | reset=...") written to the login, i2c, and error logs so each log file reads correctly on its own.
### Docs
- New docs/AUTH_LOG_FORMAT.md documents the boot divider and time-sync anchor lines.
- Sensor JSON comments aligned with the unified reading envelope (valid/connected/ts fields).

## [0.97.1] - 2026-07-01
Sensors web page: a remote (ESP-NOW peer) sensor now renders as a readable card instead of a raw JSON dump.
### Added
- Shared `hwRenderGenericSensor` labeled-field card for remote sensors (ToF, thermal, GPS, RTC, presence, IMU), replacing the raw `JSON.stringify` fallback.
### Changed
- Remote gamepad / rotary-encoder now reuse the local card renderer (parameterized `hwRenderAnoState` + a shared `hwBuildAnoInner`); removed the duplicate `hwRenderRemoteInput`.

## [0.97.0] - 2026-07-01
Unified sensor reading format: every sensor now shares one envelope shape, and the bodies were trimmed to just the measurement.
### Added
- Shared reading envelope (`valid`, `connected`, `ts`, `age`) at the head of every sensor's data, via `sensorEnvelopeBegin()`.
- Thermal min/avg/max summary reading (`thermalread json`), also embedded in `sensors json` like the other sensors.
- FM radio readings now carry a real `ts`/`age` (added a `lastUpdate` to its cache).
### Changed
- Sensor bodies trimmed to measurement-only: dropped bookkeeping (`seq`, `total_objects`) and device-state already in the discovery layer (`enabled`, IMU init flags, APDS mode flags).
- ToF emits only detected objects (was 4 fixed slots padded with nulls); dropped the redundant `distance_cm`.
- Not-ready / error readings now report `valid:false` instead of an `{"error":...}` shape; renamed `val` -> `valid` and `timestamp`/`ageMs` -> `ts`/`age` where they differed.
### Fixed
- ToF JSON builder could underflow its remaining-length; APDS read its cache without holding the mutex.
- Disabled the thermal ESP-NOW broadcast: the 768-pixel frame never fit the 200-byte packet limit, so it was built and silently dropped every second.

## [0.96.3] - 2026-07-01
Small CLI fixes: imagesend needs an explicit path, and espnowbroadcast flags no-peers as an error.
### Changed
- `imagesend <device> "<path>"` now requires an explicit path (removed the implicit "send the most recent image").
### Fixed
- `espnowbroadcast` with no paired devices now returns an `Error:` message instead of a plain string.

## [0.96.2] - 2026-06-28
CLI self-documentation: the built-in `help` now describes every module and command accurately.
### Added
- Per-module subsystem overviews printed atop `help <module>` (all 43 modules).
### Changed
- ESP-NOW and bond commands now state when they are asynchronous and name where the result lands (`espnowmessages json`, `espnowtoporesults`, `bondshowremotemanifest`, and so on); fire-and-forget sends say "no reply".
- Fixed stale usage strings: `log` (added `autostart`), `sensorlog` (added `interval`/`autostart`), `power` (real per-subcommand syntax).
### Fixed
- Corrected range bounds: `ledBrightness` (0-100), `tzoffsetminutes` (now reaches UTC+13/+14), `oledBootDuration` (500-10000 ms), and board-derived i2c SDA/SCL pin limits (39 on ESP32-classic, 48 on ESP32-S3).

## [0.96.1] - 2026-06-24
G2 on-device image decode and display-mode robustness.
### Added
- G2 glasses: decode and display JPG/BMP files on-device without a camera sensor; app partition grown to fit.
### Fixed
- OLED Bluetooth and Remote-Settings mode files anchored so `--gc-sections` no longer strips them.

## [0.96.0] - 2026-06-23
Guided recovery after a partial restore.
### Added
- Guided post-restore login flow and cross-device WiFi preservation.
### Docs
- Expanded CLI usage and settings documentation.

## [0.95.13] - 2026-06-21
### Changed
- User-sync now authenticates against the receiving device's admin; synced users land as standard role; `createdBy`/`createdAtSource` split.

## [0.95.12] - 2026-06-20
### Added
- ESP-NOW deferred-writer big-file streaming (chunk-87 fix); espnow-core cleanup.

## [0.95.11] - 2026-06-19
### Added
- JSON command surface; unified auth logging.
### Fixed
- espnow/bond audit; bonded-CLI socket fix.

## [0.95.10] - 2026-06-19
### Added
- Peer metadata over BLE/CLI with a shared serializer; chunked CMD results.

## [0.95.9] - 2026-06-18
### Changed
- G2 ESP-NOW messages UI brought in line with the chunked message store.

## [0.95.8] - 2026-06-18
### Fixed
- Reliable device-to-app secure-channel delivery and framing (BLE).

## [0.95.7] - 2026-06-14
### Changed
- JSON schema-version field renamed `v` to `schema`; unified sensor error shape.

## [0.95.6] - 2026-06-14
### Added
- On-device LLM registered as a first-class feature with auto-start; JSON list-command envelope; HW_BOARD board files extended to ESP32 boards.

## [0.95.5] - 2026-06-09
### Changed
- Migrated to ESP-IDF 5.5.1 (from 5.3.1), including the new `i2c_master` driver.

## [0.95] - 2026-06-01
### Added
- Per-transport session idle-logout, plus accumulated fixes.

## [0.94] - 2026-05-25
### Added
- ANO rotary-encoder support; OLED input unification.

## [0.93] - 2026-05-10
### Added
- Per-sensor sub-flag debug system.
### Changed
- Settings JSON restructure.

## [0.92] - 2026-04-24
### Added
- Video recording.
### Changed
- Logging hardening; SD overflow routing.

## [0.91] - 2026-04-03
### Fixed
- NTP timestamp resolution.
### Changed
- Debug-flag cleanup; UI color variables.

## [0.9] - 2026-03-14
### Added
- Version single-sourced from CMakeLists.txt (`PROJECT_VER`) and surfaced at runtime: boot banner, `status` CLI, OLED, settings JSON, `/api/ping`, and backup metadata.
