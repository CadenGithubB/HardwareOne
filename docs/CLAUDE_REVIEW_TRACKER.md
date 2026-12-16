# Claude / Codex 1.0 review tracker

Updated: 2026-11-30

This note collects review findings and handoff items from the recent Claude fixes. The findings below are now implemented in the main checkout and mirrored to the public copy; validation results and the remaining image-size issue are recorded at the end. The main checkout remains uncommitted; do not commit, stash, reset, push, tag, or release this work without the owner's explicit go.

## Findings from review of Claude's recent changes

### Map bounds validation

- Claude added validation in `System_Maps.cpp` before unloading the currently loaded map. It checks coordinate ranges and that each map span is at least the tile-grid size, addressing zero or negative tile dimensions and division by zero.
- Static review found the validation placement and bounds logic sound for the reported crash. A rejected map should leave the currently loaded map intact.
- Closeout: the map-enabled `xiao-base` configuration compiled, linked, generated its image, and passed the app-partition size check. The public mirror check passes. No hardware map test was run.

### Slow web request bodies

- Implemented: the shared `WebRecvPace` policy retains the 15-second grace period and 1 KiB/s minimum average rate, and now also enforces a 120-second total cap.
- The shared request-body reader, file-upload receive loops, and migration-restore receive loop all use the policy. The cap is checked after receives return, so an in-progress socket receive can still last until its configured socket timeout.
- Closeout: `xiao-base` passed, and all four affected public-copy files pass mirror verification.

## Prior log and MQTT findings

### Logs: injection and flood controls

- Untrusted control characters can forge or distort log lines. Cleaning only the auth-log writer is insufficient if other sinks accept user/device text. Review and sanitize all relevant sinks (including MQTT user names, G2 device names, ESP-NOW text, and console output), preferably through a shared helper with a clear policy for control characters.
- Empty-name/password web login attempts are logged but were not counted toward lockout. Repeated attempts while locked out also emitted a line on every refusal. Count blank submissions and rate-limit repeated lockout logs.
- Follow-up review also found the MQTT command path returns early for missing/empty credentials before the credential lockout counters, while logging each warning. Ensure malformed blank-credential envelopes cannot bypass the failure limit or flood logs.
- Serial login refusals may still broadcast a “locked out” message for every attempt even when auth-log writing is throttled. Check and rate-limit that output too.
- Closeout: blank MQTT username/password envelopes now pass through the lockout gate, count as failures, and write the normal audit/event records without flooding refusal logs. Serial locked-out broadcasts use the same first-refusal gate as the auth log. Existing web blank-credential counting and shared log-safe text handling remain in place.

### MQTT command replay

- Reject broker-retained command deliveries before command handling (`MQTT_EVENT_DATA` / `handleMqttCommand`). This is the narrow fix for retained-command replay on reconnect.
- Nonce/timestamp replay protection for captured command envelopes is not useful while each envelope includes reusable username/password credentials: a capturer already has the credentials to issue commands. Prefer TLS and broker access controls; document this security model in `SECURITY.md`.
- Closeout: retained command envelopes are refused before parsing or command handling, and `SECURITY.md` documents the TLS/broker-ACL security model.

### MQTT external sensor table memory and growth

- The table allocation may be in PSRAM, but per-entry Arduino `String` fields (`topic`, `name`, `value`) allocate from the normal heap and can consume scarce internal RAM. Replace them with bounded fixed-size text storage in the PSRAM table, with explicit truncation/validation behavior.
- When all 32 slots are occupied, new topics were ignored and old entries never expired. Evict the least-recently-updated entry (or otherwise bound lifetime) and update both the `mqttexternalsensors` command and MQTT web-page readers.
- Closeout: external sensor rows use bounded fixed-size text in the PSRAM table with explicit UTF-8/truncation handling. A full table replaces the row updated longest ago, and both CLI and web readers use the bounded rows and locked snapshots.

## Additional implemented fixes

### Signup: hash before checks and rate limit

- Move cheap readiness, queue-capacity, and duplicate-name checks ahead of the expensive PBKDF2 hash so invalid/full-queue requests cannot consume hash work.
- Preserve concurrency safety: do not hold the filesystem lock while hashing; after hashing, reacquire the lock and recheck capacity/duplicates before writing.
- Add a rate limit for expensive signup attempts, including valid submissions. Counting only failed login attempts will not rate-limit successful signup requests.
- Check duplicate existing accounts as well as pending requests where the registration behavior requires it.
- Closeout: web registration and CLI `userrequest` share `submitAccountRequest`. Readiness, capacity, pending-name, and existing-account checks run before PBKDF2; hashing runs without the filesystem lock, and the complete storage gate runs again under the write lock before the atomic append.
- Expensive hash attempts have independent per-caller and device-wide limiters, consumed atomically for every admitted hash including successful requests. Web callers are keyed by IP; CLI callers use transport plus signed-in identity, or peer when auth is off. Successes do not reset the counters.
- The tiers match credential lockout: 5 attempts -> 30 seconds, 10 -> 5 minutes, 20 -> 30 minutes, with a 10-minute inactivity window. Invalid fields and preflight duplicate/capacity/storage refusals do not consume hash work.

### Bluetooth: disconnect sessions that never log in

- The current session tick skips inactive and unauthenticated connections, so a client that connects and never authenticates can hold a slot indefinitely. Add fixed connect/handshake and login deadlines (the inventory suggests a short handshake deadline and a longer login deadline), plus a bounded failed-handshake policy.
- Do not let incoming unauthenticated traffic extend a fixed login deadline. Respect configurations where authentication is intentionally disabled; apply a suitable idle policy there rather than unexpectedly disconnecting active unauthenticated clients.
- Use the normal disconnect lifecycle so connection counts and advertising recover correctly. Avoid disconnect calls while holding lifecycle locks or from an unsafe callback context.
- Closeout: direct app consoles now have a 15-second secure-channel handshake deadline, a fixed 120-second pre-authentication login window, and a five-failed-handshake disconnect policy. Auth-disabled, channel-ready consoles use the configured BLE idle policy. Logout, revocation, and auth-policy changes start a fresh login window.
- Ring and glasses peer links are excluded. Phone-pipe timeouts end and renew only the console session, not the underlying pipe or its pairing/enrollment. Direct phone disconnects likewise do not clear pairing or reconnect state. No physical reconnect test was run.

### OLED: finish background-command conversion

- Convert the remaining synchronous OLED screen actions to the shared background-command slot, including actions that need the verdict, reply text, a session binding, or a chained follow-up. No `oledRunCommand(...)` or `executeOledCommandWithResult[ForSession](...)` screen callers remain; the waiting helper is retained only as the non-display-task fallback in `executeOledCommand`.
- Completion callbacks receive the reply. A replaced display session suppresses its reply and success/failure UI, while still releasing waiting state; chained callbacks can start the next command because the shared slot is released first. Secret command and reply buffers used by these flows are cleared after use.
- FM tuning and LED brightness use coalescing value-scroll state: rapid steps update the displayed target immediately, only the newest pending value is sent when the slot is free, and steps do not block or produce a “Busy” refusal. Session boundaries discard values that have not been sent.
- Closeout: `qtpy-oled` compiled, linked, generated its image, and passed the app-partition size check. `xiao-display`, covering the display/Bluetooth/bonded configuration, also compiled, linked, and generated its image; its existing app-size gate remains unresolved as recorded below. A focused host test of the value-scroll state machine passed, including coalescing, shared-slot waits, failure recovery, settling, and session-boundary drops. All 21 OLED/background-command public-mirror checks passed. No device was flashed and no physical OLED behavior is claimed verified.

### ESP-NOW: routed mesh file transfer

- `espnowsendfile` can now use an existing multi-hop route. FILE_START, FILE_DATA, FILE_END, FILE_RESULT, and FILE_CANCEL are relay-eligible together; the generic `espnowfetch`/`espnowbrowse` FS protocol remains direct-only.
- Direct transfers retain 194-byte chunks, unacknowledged paced FILE_DATA, three local queue attempts, and the existing 200 ms START/END ACK timeout. Routed transfers use 138-byte chunks, stop-and-wait ACKs for every DATA chunk, three same-chunk/same-msgId attempts, and a 750 ms end-to-end ACK timeout for START/DATA/END.
- A direct-to-routed route change aborts before an oversized direct chunk could be relayed and asks the user to retry. A routed-to-direct change remains safe and completes with the smaller ACKed chunks. No wire layout or opcode changed, and no compatibility negotiation is needed because every 1.0 board is updated together.
- Closeout: the adapted host harness passed 30 cases and 3,589 checks under ASan/UBSan (baseline: 26 cases and 1,462 checks). Coverage includes direct parity, RAM and streamed routed receives, DATA/ACK loss, retries, duplicate suppression, retry exhaustion, transient slot contention, CRC rejection, cancellation, empty files, both route-change directions, and the FILE-versus-FS routing policy. `xiao-base` and `qtpy-oled` compiled, linked, generated their images, and passed their app-partition size checks. Command/settings registry checks and `git diff --check` passed. The three affected public-mirror files passed verification, retaining their intentional pre-existing deltas. No board was flashed and no physical multi-node radio test was run.

### Notifications: filtered events must not start cooldown

- The per-kind cooldown was stamped before viewer-specific OLED, web, G2 and companion-app filtering. An event accepted by no display could therefore suppress a later visible event of the same kind.
- The stamp now commits only after at least one sink accepts the event. Web fan-out returns the number of eligible sessions that queued the toast; zero eligible sessions, filtered sinks and failed G2/app enqueues leave cooldown unchanged.
- Closeout: the production web fan-out and notification payload harness passed 229,302 checks under ASan/UBSan, including its concurrent session-replacement race and explicit zero/one-recipient visibility cases. A source-contract negative control fails on the pre-fix ordering and passes on the new ordering. Both firmware targets and the public mirror pass. This finding concerns notification cooldown, not the OLED power-save or login-idle clocks.

### Encryption: identity-only key-epoch recovery

- **Superseded by ARTEX #15 (removed).** The MAC-only key fallback and epoch selection no longer exist: the device key is SHA-256(MAC:flash UID), or, when the UID cannot be read, a random 32-byte key kept in NVS (`hw1devkey/rndkey`). `ensureDeviceKeyEpochSelected()` now only checks and logs that single key. The notes below are history.
- Device secrets are AES-256-GCM sealed with a key derived from the eFuse MAC and flash UID. A transient UID-read failure can save a secret under the MAC-only epoch; authenticated decryption safely identifies which candidate opens the existing blob.
- Full selection during `readSettingsJson()` already includes the ESP-NOW identity blob, but it never ran when settings.json was absent or unreadable. A boot-time `ensureDeviceKeyEpochSelected()` fallback now performs identity-only selection in that case, before the identity load. It distinguishes an initialized current key from a validated epoch, avoids duplicate selection after a successful settings load, and never regenerates or rewrites the identity.
- Closeout: the production fallback body passed its selection/no-duplicate/retry behavior checks under ASan/UBSan, and source-contract checks pin the boot ordering, identity-blob candidate, MAC-only fallback, authenticated probe and read-only identity inspection. Both firmware targets and the public mirror pass. No physical flash-UID failure was injected.

## Status / closeout

- `xiao-base`: **PASS**. Image size 4,534,160 bytes; 1,450,096 bytes free in the smallest app partition.
- `qtpy-oled`: **PASS**. Image size 3,130,880 bytes; 2,853,376 bytes free in the smallest app partition.
- `xiao-display`: **compile/link/image generation passed; size gate failed**. The 6,569,936-byte image exceeds the factory partition by 585,680 bytes.
- `xiao-mqtt`: **compile/link/image generation passed; size gate failed**. The 6,576,480-byte image exceeds the factory partition by 592,224 bytes.
- `xiao-default`: **compile/link/image generation passed; size gate failed**. The 6,037,008-byte image exceeds the factory partition by 52,752 bytes.
- These size failures are not hidden or worked around by changing feature or partition selections. They need a separate owner decision about the desired configuration; the review fixes themselves compile and link.
- `tools/command_registry.py audit`: clean. `tools/command_registry.py reference --check`: current. `tools/settings_registry.py check`: OK, with no dead or duplicate command keys.
- `git diff --check` on the affected files: clean. File-scope naming remains at the pre-check count of 328 existing findings; unrelated naming work was not changed.
- Public mirror verification: 12 relevant files checked, 12 passed. The two `OK-DELTA` results are the pre-existing intentional code deltas in `WebServer_Utils.cpp` and `WebServer_Server.cpp`.
- Builds were run sequentially. No device was flashed and no hardware behavior is claimed verified. Generated `build-config-<config>/` directories are removed after validation.
