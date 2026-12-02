# HardwareOne OTA protocol component

This component is the shared native C contract between the HardwareOne main
application and the recovery updater. It contains no Arduino dependency, no
signing key, no partition-selection side effects, and no NVS initialization or
erase policy.

## Manifest v1

Release tooling serializes a canonical 224-byte payload, all numbers
little-endian (the full table is in `hw1_ota_protocol.h`): magic, `formatVersion`
(1), size, `boardId`, `layoutId`, `projectName`, `version`, `imageSize`,
`imageSha256`, `minUpdaterVersion`, `minDataSchema` (204), `maxDataSchema`
(206), `minReaderVersion` (208), 10 reserved bytes and a CRC-32. Writers zero
the reserved bytes and readers ignore them. A reader refuses a
`minReaderVersion` above `HW1_OTA_MANIFEST_READER_VERSION` with
`HW1_OTA_ERR_UNSUPPORTED_VERSION` ("needs a newer updater"), never as corrupt.
The detached signature is exactly 384 bytes and uses RSA-3072-PSS with SHA-256,
MGF1-SHA-256, and a 32-byte salt.

The JSON envelope carries `format`, `formatVersion`, `payload` and
`signature` {`algorithm`, `keyId`, `value`}; readers check those and ignore any
other key. `keyId` is the first 16 lower-case hex characters of the SHA-256 of
the signing public key's DER SubjectPublicKeyInfo.

`hw1_ota_manifest_parse_untrusted()` is for diagnostics only. Installation must
go through `hw1_ota_manifest_verify()` (in practice
`hw1_ota_idf_verify_manifest()`, which picks the trusted key the envelope names
from the table `cmake/HW1OtaTrustedKeys.cmake` generates) and then
`hw1_ota_manifest_validate()`. The first function fails if either the detached
signature or a verifier callback is absent. An unknown `keyId` is
`HW1_OTA_ERR_NOT_FOUND`.

`hw1_ota_manifest_validate()` refuses an image whose
`minDataSchema`..`maxDataSchema` leaves out the policy's
`device_data_schema`: the stored-data schema the main firmware records in
`hw1up/data_schema` (`hw1_ota_nvs_raise_data_schema()`, only ever raised;
0, nothing recorded, accepts any image).

The candidate copied into the transaction record is durable comparison
metadata, not a durable authentication token. Its CRC detects torn or corrupt
writes but cannot authenticate an NVS writer. After every reboot, consumers
must freshly verify the signed envelope and call
`hw1_ota_record_candidate_matches_verified()` before trusting the persisted
candidate or installing its image.

The v1 fleet IDs are:

| Build | boardId | layoutId | version suffix |
|---|---|---|---|
| Plain FeatherS3 | `feathers3` | `hw1-f3-ota-v1` | `+f3o1` |
| Flash-encrypted FeatherS3 | `feathers3_fe` | `hw1-f3fe-ota-v1` | `+f3feo1` |

Consumers should compile `HW1_OTA_BOARD_ID` and `HW1_OTA_LAYOUT_ID` and may use
`HW1_OTA_TARGET_POLICY_BUILD_INIT(...)` to bind them into validation policy.

## Persistent transaction sequence

`hw1_ota_nvs_commit()` alternates two CRC-protected blobs (`hw1up/tx_a` and
`hw1up/tx_b`), commits the inactive slot, reads it back, and preserves the
previous valid slot. It takes the sequence returned by the last load as an
optimistic concurrency check. Both-corrupt recovery requires an explicit
`HW1_OTA_SEQUENCE_ANY` commit; corruption is never silently reset.

Record format rules (table in `hw1_ota_protocol.h`, above
`hw1_ota_record_encode()`): every version keeps the magic, `formatVersion` and
the record length in bytes 0..7 and ends with a CRC-32 of everything before it.
This build writes 384-byte version-1 records. A reader accepts a version-1
record of 384 bytes or more: a later release adds fields after byte 379 (and
moves the CRC to the new end) without raising `formatVersion`, and the reader
skips them, as it skips stored bytes past the record length. Reserved bytes
(12..15, 34..35, 275) are written as zero and ignored on read. The firmware
and the updater take turns writing, and each writes its own record size, so an
older writer's next commit drops fields a newer release added after byte 379.
Such additions must be optional state a newer reader can do without or
rebuild; anything that has to survive needs a higher `formatVersion`.
`formatVersion` is raised only for a change an older reader must not ignore.

A record with a higher `formatVersion`, a stored blob longer than
`HW1_OTA_RECORD_MAX_STORED_SIZE` (4096), or a version-1 record that passes its
CRC but holds a phase, source, request flag bit, result code, terminal phase,
signature algorithm or embedded manifest version this reader does not know
(these fields are "must understand") was written by a newer release:
`hw1_ota_record_decode()` returns `HW1_OTA_ERR_UNSUPPORTED_VERSION`, and the
store reports it in `newer_slots`, not `corrupt_slots`. A load then returns
`HW1_OTA_NVS_ERR_NEWER` and uses neither slot, and a commit, even with
`HW1_OTA_SEQUENCE_ANY`, writes nothing. Callers show `HW1_OTA_NVS_NEWER_TEXT`.

`hw1up` carries a u8 `schema` key (`HW1_OTA_NVS_SCHEMA`, 1), the same rule as
the firmware's other namespaces (`System_NvsSchema.h`). The commit and
`hw1_ota_nvs_raise_data_schema()` stamp it when missing; a higher value, or a
key that is not a u8, makes them return `HW1_OTA_NVS_ERR_NEWER` without
writing. Code that writes or erases `hw1up` keys itself (the recovery
credential, a journal reset) calls `hw1_ota_nvs_may_write()` on its handle
first. Reads still work under a newer marker.

The intended durable ordering is:

1. `hw1_ota_begin()` and commit the request.
2. Transition to `RECOVERY_BOOT_ARMED` and commit **before** changing the boot
   target or rebooting.
3. In recovery, commit `RECOVERY_RUNNING`, then commit `APPLYING` **before**
   erasing or writing the main slot.
4. Authenticate and validate the manifest, verify the ESP image, then commit
   `IMAGE_VERIFIED`.
5. Commit `TRIAL_BOOT_ARMED` **before** selecting the main slot and rebooting.
6. Main commits `TRIAL_RUNNING`; after the health policy and IDF mark-valid
   operation succeed, it commits `SUCCEEDED`.

`hw1_ota_reconcile()` compares a durable phase with observed app/boot/image
state. When its decision contains both `COMMIT_EVENT` and external actions, the
suggested event must be transitioned and durably committed first. Terminal
results are not erased at boot. Ordinary new operations are rejected while a
result is unacknowledged. Automatic crash-loop/storage recovery and a manually
forced factory-recovery upload may set the explicit emergency-supersession flag;
because v1 retains one result slot, the old result then remains visible until
the emergency operation itself reaches a terminal result.
