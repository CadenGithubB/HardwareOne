/*
 * HardwareOne OTA protocol core.
 *
 * This header is deliberately ESP-IDF- and Arduino-free. Both the main app and
 * the recovery updater can share the exact wire format and state machine, and
 * the deterministic parts can be exercised by a host compiler.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HW1_OTA_RECORD_FORMAT_VERSION 1u
#define HW1_OTA_MANIFEST_FORMAT_VERSION 1u
/*
 * This reader's own number for the signed payload. A payload whose
 * minReaderVersion is higher is refused as needing a newer reader
 * (HW1_OTA_ERR_UNSUPPORTED_VERSION). Raise it when a later release gives a
 * reserved byte a meaning an older reader must not ignore; formatVersion
 * stays 1 for as long as the 224-byte layout holds.
 */
#define HW1_OTA_MANIFEST_READER_VERSION 1u
#define HW1_OTA_MANIFEST_ENVELOPE_FORMAT "hardwareone-ota-envelope"
#define HW1_OTA_MANIFEST_SIGNATURE_ALGORITHM "rsa-pss-sha256"

#define HW1_OTA_BOARD_ID_SIZE 24u
#define HW1_OTA_LAYOUT_ID_SIZE 24u
#define HW1_OTA_PROJECT_NAME_SIZE 32u
#define HW1_OTA_VERSION_SIZE 48u
#define HW1_OTA_MIN_UPDATER_VERSION_SIZE 32u
#define HW1_OTA_SHA256_SIZE 32u
#define HW1_OTA_RESULT_DETAIL_SIZE 96u

#define HW1_OTA_MANIFEST_PAYLOAD_WIRE_SIZE 224u
/*
 * The update journal record (hw1up/tx_a and tx_b). This build writes
 * HW1_OTA_RECORD_WIRE_SIZE bytes; the full table is above
 * hw1_ota_record_encode(). A reader accepts any stored record from
 * HW1_OTA_RECORD_MIN_HEADER_SIZE up to HW1_OTA_RECORD_MAX_STORED_SIZE bytes;
 * a longer blob can only come from a newer release and is left alone.
 */
#define HW1_OTA_RECORD_WIRE_SIZE 384u
#define HW1_OTA_RECORD_MIN_HEADER_SIZE 12u
#define HW1_OTA_RECORD_MAX_STORED_SIZE 4096u
#define HW1_OTA_RSA3072_SIGNATURE_SIZE 384u
#define HW1_OTA_PSS_SALT_LENGTH 32u

/*
 * Required HardwareOne build-metadata identities, one row per recovery-OTA
 * board. The board id, layout id and version suffix travel together: the
 * manifest names all three and the device refuses an image that disagrees
 * about any of them, which is what stops a FeatherS3 image from being staged
 * onto a Feather V2 (or an 8 MB layout image onto a 16 MB one).
 *
 * Every id must fit HW1_OTA_BOARD_ID_SIZE / HW1_OTA_LAYOUT_ID_SIZE including
 * its NUL. Keep the CMake registry in the root CMakeLists.txt, the board
 * tables under tools/ota and these constants in step.
 */
#define HW1_OTA_BOARD_ID_FEATHERS3 "feathers3"
#define HW1_OTA_BOARD_ID_FEATHERS3_FLASH_ENCRYPTED "feathers3_fe"
#define HW1_OTA_LAYOUT_ID_FEATHERS3_OTA_V1 "hw1-f3-ota-v1"
#define HW1_OTA_LAYOUT_ID_FEATHERS3_FLASH_ENCRYPTED_OTA_V1 "hw1-f3fe-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_FEATHERS3_PLAIN "+f3o1"
#define HW1_OTA_VERSION_SUFFIX_FEATHERS3_FLASH_ENCRYPTED "+f3feo1"

// Headless Node deployment for the same plain FeatherS3 physical board.  Its
// lean application/LittleFS split is intentionally incompatible with the
// generic FeatherS3 recovery layout.
#define HW1_OTA_LAYOUT_ID_HEADLESS_FEATHERS3_V1 "hw1-hl-f3-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_HEADLESS_FEATHERS3_V1 "+f3ho1"

/* Adafruit Feather ESP32 V2 -- classic ESP32, 8 MB flash, no flash encryption. */
#define HW1_OTA_BOARD_ID_FEATHER_ESP32_V2 "feather_esp32_v2"
#define HW1_OTA_LAYOUT_ID_FEATHER_ESP32_V2_OTA_V1 "hw1-fv2-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_FEATHER_ESP32_V2 "+fv2o1"

// Headless Node is a deployment identity layered onto the same physical board.
// It has different partition geometry and must never accept the legacy Feather
// V2 layout's artifacts (or vice versa).
#define HW1_OTA_LAYOUT_ID_HEADLESS_FEATHER_ESP32_V2_V1 "hw1-hl-fv2-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_HEADLESS_FEATHER_ESP32_V2_V1 "+fv2ho1"

/* Adafruit QT Py ESP32 -- same die and flash size as the Feather V2, but no
 * Bluetooth and no battery hardware. Distinct ids all the same: the layout is
 * byte-identical, yet the IMAGES are not interchangeable, and the manifest
 * check is what stops one being staged onto the other. */
#define HW1_OTA_BOARD_ID_QTPY_ESP32 "qtpy_esp32"
#define HW1_OTA_LAYOUT_ID_QTPY_ESP32_OTA_V1 "hw1-qtpy-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_QTPY_ESP32 "+qtpyo1"

/* Seeed XIAO ESP32-S3 -- ESP32-S3, 8 MB flash, octal PSRAM, no flash
 * encryption. Unlike every board above, this one has NO board-only recovery
 * layout: it reaches the OTA system solely as the Pocket Assistant deployment,
 * whose 8 MB split gives the application 5,760 KiB and LittleFS 1,216 KiB. */
#define HW1_OTA_BOARD_ID_XIAO_S3 "xiao_s3"
#define HW1_OTA_LAYOUT_ID_POCKET_ASSISTANT_XIAO_S3_V1 "hw1-pa-xiao-ota-v1"
#define HW1_OTA_VERSION_SUFFIX_POCKET_ASSISTANT_XIAO_S3_V1 "+xiaopa1"

/* Pass this expected sequence only when optimistic conflict checking is unwanted. */
#define HW1_OTA_SEQUENCE_ANY UINT32_MAX

typedef enum {
    HW1_OTA_OK = 0,
    HW1_OTA_ERR_INVALID_ARG = -1,
    HW1_OTA_ERR_CORRUPT = -2,
    HW1_OTA_ERR_UNSUPPORTED_VERSION = -3,
    HW1_OTA_ERR_INVALID_STATE = -4,
    HW1_OTA_ERR_INCOMPATIBLE = -5,
    HW1_OTA_ERR_AUTH_REQUIRED = -6,
    HW1_OTA_ERR_SIGNATURE_INVALID = -7,
    HW1_OTA_ERR_CONFLICT = -8,
    HW1_OTA_ERR_NOT_FOUND = -9,
    HW1_OTA_ERR_OVERFLOW = -10,
} hw1_ota_status_t;

/* The v1 detached signature contract is intentionally singular. */
typedef enum {
    HW1_OTA_SIGNATURE_NONE = 0,
    HW1_OTA_SIGNATURE_RSA_PSS_SHA256 = 1,
} hw1_ota_signature_algorithm_t;

typedef struct {
    hw1_ota_signature_algorithm_t algorithm;
    uint16_t rsa_key_bits;
    uint8_t digest_size;
    uint8_t pss_salt_length;
} hw1_ota_signature_spec_t;

/*
 * Canonical decoded v1 manifest payload. The signed payload is the exact
 * HW1_OTA_MANIFEST_PAYLOAD_WIRE_SIZE bytes produced by
 * hw1_ota_manifest_encode(), all numbers little-endian:
 *
 *   0  u32  magic "H1M1"           136 u32  imageSize
 *   4  u16  formatVersion (1)      140 32   imageSha256
 *   6  u16  payload size (224)     172 32   minUpdaterVersion (text)
 *   8  24   boardId (text)         204 u16  minDataSchema
 *  32  24   layoutId (text)        206 u16  maxDataSchema
 *  56  32   projectName (text)     208 u16  minReaderVersion
 *  88  48   version (text)         210 10   reserved
 *                                  220 u32  CRC-32 of bytes 0..219
 *
 * Text fields are NUL-padded printable ASCII. Writers set the reserved bytes
 * to zero; readers ignore them. min/maxDataSchema are the stored-data schema
 * numbers (System_ConfigLoad.h kStateSchema) the image can read.
 */
typedef struct {
    uint16_t format_version;
    char board_id[HW1_OTA_BOARD_ID_SIZE];
    char layout_id[HW1_OTA_LAYOUT_ID_SIZE];
    char project_name[HW1_OTA_PROJECT_NAME_SIZE];
    char version[HW1_OTA_VERSION_SIZE];
    uint32_t image_size;
    uint8_t image_sha256[HW1_OTA_SHA256_SIZE];
    char min_updater_version[HW1_OTA_MIN_UPDATER_VERSION_SIZE];
    uint16_t min_data_schema;
    uint16_t max_data_schema;
    uint16_t min_reader_version;
} hw1_ota_manifest_t;

/*
 * A verifier must authenticate the exact payload bytes using RSA-3072-PSS,
 * SHA-256, MGF1-SHA-256 and a 32-byte salt. Public-key ownership and loading
 * are application policy, so the protocol component never embeds a key.
 */
typedef hw1_ota_status_t (*hw1_ota_manifest_verify_fn)(
    void *context,
    const hw1_ota_signature_spec_t *spec,
    const uint8_t *payload,
    size_t payload_size,
    const uint8_t *signature,
    size_t signature_size);

/* Only hw1_ota_manifest_verify() should create this value from external data. */
typedef struct {
    hw1_ota_manifest_t manifest;
    hw1_ota_signature_algorithm_t signature_algorithm;
} hw1_ota_verified_manifest_t;

typedef struct {
    const char *board_id;
    const char *layout_id;
    const char *project_name;
    const char *required_version_suffix;
    const char *current_updater_version;
    uint32_t maximum_image_size;
    /*
     * The stored-data schema this device has recorded (hw1_ota_nvs_read_data_
     * schema()); 0 when none is recorded, which every image accepts. The image
     * must declare minDataSchema <= this <= maxDataSchema.
     */
    uint32_t device_data_schema;
} hw1_ota_target_policy_t;

/* Convenience initializer; it fails at compile time if the build IDs are absent. */
#define HW1_OTA_TARGET_POLICY_BUILD_INIT(project_, suffix_, updater_, max_size_, device_schema_) \
    {                                                                                            \
        .board_id = HW1_OTA_BOARD_ID,                                                            \
        .layout_id = HW1_OTA_LAYOUT_ID,                                                          \
        .project_name = (project_),                                                              \
        .required_version_suffix = (suffix_),                                                    \
        .current_updater_version = (updater_),                                                   \
        .maximum_image_size = (max_size_),                                                       \
        .device_data_schema = (device_schema_),                                                  \
    }

typedef enum {
    HW1_OTA_MANIFEST_MISMATCH_NONE = 0,
    HW1_OTA_MANIFEST_MISMATCH_FORMAT = 1u << 0,
    HW1_OTA_MANIFEST_MISMATCH_BOARD = 1u << 1,
    HW1_OTA_MANIFEST_MISMATCH_LAYOUT = 1u << 2,
    HW1_OTA_MANIFEST_MISMATCH_PROJECT = 1u << 3,
    HW1_OTA_MANIFEST_MISMATCH_VERSION_SUFFIX = 1u << 4,
    HW1_OTA_MANIFEST_MISMATCH_IMAGE_TOO_LARGE = 1u << 5,
    HW1_OTA_MANIFEST_MISMATCH_IMAGE_SIZE = 1u << 6,
    HW1_OTA_MANIFEST_MISMATCH_IMAGE_SHA256 = 1u << 7,
    HW1_OTA_MANIFEST_MISMATCH_UPDATER_VERSION = 1u << 8,
    HW1_OTA_MANIFEST_MISMATCH_DATA_SCHEMA = 1u << 9,
} hw1_ota_manifest_mismatch_t;

typedef enum {
    HW1_OTA_PHASE_IDLE = 0,
    HW1_OTA_PHASE_REQUESTED = 1,
    HW1_OTA_PHASE_RECOVERY_BOOT_ARMED = 2,
    HW1_OTA_PHASE_RECOVERY_RUNNING = 3,
    HW1_OTA_PHASE_APPLYING = 4,
    HW1_OTA_PHASE_IMAGE_VERIFIED = 5,
    HW1_OTA_PHASE_TRIAL_BOOT_ARMED = 6,
    HW1_OTA_PHASE_TRIAL_RUNNING = 7,
    HW1_OTA_PHASE_SUCCEEDED = 8,
    HW1_OTA_PHASE_FAILED = 9,
    HW1_OTA_PHASE_CANCELED = 10,
} hw1_ota_phase_t;

typedef enum {
    HW1_OTA_SOURCE_NONE = 0,
    HW1_OTA_SOURCE_STAGED_FILE = 1,
    HW1_OTA_SOURCE_RECOVERY_UPLOAD = 2,
    HW1_OTA_SOURCE_SERIAL = 3,
} hw1_ota_source_t;

typedef enum {
    HW1_OTA_REQUEST_NONE = 0,
    HW1_OTA_REQUEST_ALLOW_DOWNGRADE = 1u << 0,
    HW1_OTA_REQUEST_FORCED_POWER_OVERRIDE = 1u << 1,
    /* Emergency recovery may prioritize restoring service over retaining the
     * sole pending result slot. Ordinary operator flows must acknowledge the
     * pending result instead of setting this flag. */
    HW1_OTA_REQUEST_SUPERSEDE_PENDING_RESULT = 1u << 2,
} hw1_ota_request_flag_t;

typedef enum {
    HW1_OTA_RESULT_NONE = 0,
    HW1_OTA_RESULT_SUCCESS = 1,
    HW1_OTA_RESULT_CANCELED = 2,
    HW1_OTA_RESULT_MANIFEST_INVALID = 10,
    HW1_OTA_RESULT_SIGNATURE_INVALID = 11,
    HW1_OTA_RESULT_INCOMPATIBLE_IMAGE = 12,
    HW1_OTA_RESULT_DIGEST_MISMATCH = 13,
    HW1_OTA_RESULT_POWER_UNSAFE = 14,
    HW1_OTA_RESULT_STORAGE_ERROR = 20,
    HW1_OTA_RESULT_FLASH_ERROR = 21,
    HW1_OTA_RESULT_BOOT_SWITCH_ERROR = 22,
    HW1_OTA_RESULT_HEALTH_TIMEOUT = 30,
    HW1_OTA_RESULT_ROLLBACK_DETECTED = 31,
    HW1_OTA_RESULT_INTERNAL_ERROR = 255,
} hw1_ota_result_code_t;

typedef struct {
    uint32_t sequence;
    uint64_t operation_id;
    hw1_ota_result_code_t code;
    hw1_ota_phase_t terminal_phase;
    int32_t native_error;
    char detail[HW1_OTA_RESULT_DETAIL_SIZE];
} hw1_ota_result_t;

typedef struct {
    uint32_t sequence; /* assigned by the transactional store */
    uint64_t operation_id;
    hw1_ota_phase_t phase;
    hw1_ota_source_t source;
    uint16_t request_flags;
    uint32_t trial_boot_count;
    bool candidate_present;
    /*
     * Durable comparison metadata, not a durable authentication token. NVS
     * CRC protects against torn/corrupt writes but cannot prove who wrote the
     * record. After every load, re-verify the signed envelope and use
     * hw1_ota_record_candidate_matches_verified() before trusting this value.
     */
    hw1_ota_verified_manifest_t candidate;
    hw1_ota_result_t last_result;
    uint32_t acknowledged_result_sequence;
} hw1_ota_record_t;

typedef enum {
    HW1_OTA_EVENT_ARM_RECOVERY_BOOT = 1,
    HW1_OTA_EVENT_RECOVERY_STARTED = 2,
    HW1_OTA_EVENT_APPLY_STARTED = 3,
    HW1_OTA_EVENT_IMAGE_VERIFIED = 4,
    HW1_OTA_EVENT_ARM_TRIAL_BOOT = 5,
    HW1_OTA_EVENT_TRIAL_STARTED = 6,
    HW1_OTA_EVENT_MARK_VALID = 7,
    HW1_OTA_EVENT_FAIL = 8,
    HW1_OTA_EVENT_CANCEL = 9,
    HW1_OTA_EVENT_ROLLBACK_OBSERVED = 10,
    HW1_OTA_EVENT_CLEAR_TERMINAL = 11,
} hw1_ota_event_t;

/*
 * CANCEL is structurally valid through APPLYING so recovery can abandon a
 * direct-upload transaction before a writer owns the flash operation. The
 * recovery caller must first prove that ota_0 is still a complete, bootable
 * image; the protocol core deliberately has no partition access with which to
 * enforce that environmental precondition.
 */

typedef struct {
    const hw1_ota_verified_manifest_t *verified_manifest;
    hw1_ota_result_code_t result_code;
    int32_t native_error;
    const char *detail;
} hw1_ota_transition_args_t;

typedef enum {
    HW1_OTA_ROLE_UNKNOWN = 0,
    HW1_OTA_ROLE_MAIN = 1,
    HW1_OTA_ROLE_RECOVERY = 2,
} hw1_ota_role_t;

typedef enum {
    HW1_OTA_BOOT_TARGET_UNKNOWN = 0,
    HW1_OTA_BOOT_TARGET_MAIN = 1,
    HW1_OTA_BOOT_TARGET_RECOVERY = 2,
} hw1_ota_boot_target_t;

typedef enum {
    HW1_OTA_IMAGE_UNKNOWN = 0,
    HW1_OTA_IMAGE_ABSENT = 1,
    HW1_OTA_IMAGE_INVALID = 2,
    HW1_OTA_IMAGE_VALID = 3,
    HW1_OTA_IMAGE_PENDING_VERIFY = 4,
    HW1_OTA_IMAGE_ACCEPTED = 5,
} hw1_ota_image_state_t;

typedef struct {
    hw1_ota_role_t running_role;
    hw1_ota_boot_target_t configured_boot_target;
    hw1_ota_image_state_t main_image_state;
    bool staged_candidate_available;
} hw1_ota_observation_t;

typedef enum {
    HW1_OTA_ACTION_NONE = 0,
    HW1_OTA_ACTION_COMMIT_EVENT = 1u << 0,
    HW1_OTA_ACTION_SET_BOOT_RECOVERY = 1u << 1,
    HW1_OTA_ACTION_SET_BOOT_MAIN = 1u << 2,
    HW1_OTA_ACTION_REBOOT = 1u << 3,
    HW1_OTA_ACTION_START_APPLY = 1u << 4,
    HW1_OTA_ACTION_RESUME_APPLY = 1u << 5,
    HW1_OTA_ACTION_RUN_HEALTH_CHECK = 1u << 6,
    HW1_OTA_ACTION_REPORT_RESULT = 1u << 7,
    HW1_OTA_ACTION_HOLD_FOR_OPERATOR = 1u << 8,
} hw1_ota_action_t;

typedef struct {
    uint32_t actions;
    hw1_ota_event_t event_before_actions;
    hw1_ota_result_code_t event_result_code;
} hw1_ota_reconcile_decision_t;

uint32_t hw1_ota_crc32(uint32_t previous_crc, const void *data, size_t size);
bool hw1_ota_sequence_is_newer(uint32_t candidate, uint32_t reference);

const hw1_ota_signature_spec_t *hw1_ota_manifest_signature_spec(void);
hw1_ota_status_t hw1_ota_manifest_encode(
    const hw1_ota_manifest_t *manifest,
    uint8_t payload[HW1_OTA_MANIFEST_PAYLOAD_WIRE_SIZE]);
hw1_ota_status_t hw1_ota_manifest_parse_untrusted(
    const uint8_t *payload,
    size_t payload_size,
    hw1_ota_manifest_t *manifest);
hw1_ota_status_t hw1_ota_manifest_verify(
    const uint8_t *payload,
    size_t payload_size,
    const uint8_t *signature,
    size_t signature_size,
    hw1_ota_manifest_verify_fn verifier,
    void *verifier_context,
    hw1_ota_verified_manifest_t *verified_manifest);
hw1_ota_status_t hw1_ota_manifest_validate(
    const hw1_ota_verified_manifest_t *verified_manifest,
    const hw1_ota_target_policy_t *policy,
    uint32_t observed_image_size,
    const uint8_t observed_image_sha256[HW1_OTA_SHA256_SIZE],
    uint32_t *mismatches);
/* major.minor.patch[.revision][-prerelease][+build]; a missing revision is 0. */
int hw1_ota_semver_compare(const char *left, const char *right, bool *valid);

/*
 * The update journal record, all numbers little-endian:
 *
 *   0  u32  magic "H1OT"            260 u32  result sequence
 *   4  u16  formatVersion (1)       264 u64  result operation id
 *   6  u16  record size (384)       272 u16  result code
 *   8  u32  sequence                274 u8   result terminal phase
 *  12  4    reserved                275 1    reserved
 *  16  u64  operation id            276 i32  result native error
 *  24  u8   phase                   280 96   result detail (text)
 *  25  u8   source                  376 u32  acknowledged result sequence
 *  26  u16  request flags           380 u32  CRC-32 of bytes 0..379
 *  28  u32  trial boot count
 *  32  u8   candidate present (0/1)
 *  33  u8   candidate signature algorithm
 *  34  2    reserved
 *  36  224  candidate manifest payload (zero when no candidate)
 *
 * Fixed for every version: magic, formatVersion and record size at 0..7, and
 * the CRC-32 in the last four bytes of the record (at record size - 4),
 * covering every byte before it. A later release adds fields after byte 379
 * (moving the CRC to the new end) without changing formatVersion; this
 * reader reads the fields it knows and skips the rest, and ignores bytes of
 * the stored blob past the record size. Writers zero the reserved bytes;
 * readers ignore them. The two writers take turns, and a writer always
 * writes its own record size: an older writer's next commit drops fields a
 * newer release added after byte 379. Such additions must be optional state
 * that a newer reader can do without or rebuild; anything that has to
 * survive needs a higher formatVersion. formatVersion is raised only for a
 * change an older reader must not ignore: a record with a higher
 * formatVersion decodes to HW1_OTA_ERR_UNSUPPORTED_VERSION ("written by a
 * newer updater"), never to HW1_OTA_ERR_CORRUPT, and the NVS store leaves it
 * alone. The same holds for a formatVersion-1 record that passes its CRC but
 * holds a phase, source, request flag bit, result code, terminal phase,
 * signature algorithm or embedded manifest version this reader does not
 * know: these fields are "must understand", so a new value in any of them
 * makes older readers refuse the journal as newer.
 */
void hw1_ota_record_init(hw1_ota_record_t *record);
hw1_ota_status_t hw1_ota_record_validate(const hw1_ota_record_t *record);
hw1_ota_status_t hw1_ota_record_encode(
    const hw1_ota_record_t *record,
    uint8_t wire[HW1_OTA_RECORD_WIRE_SIZE]);
hw1_ota_status_t hw1_ota_record_decode(
    const uint8_t *wire,
    size_t wire_size,
    hw1_ota_record_t *record);

hw1_ota_status_t hw1_ota_begin(
    hw1_ota_record_t *record,
    uint64_t operation_id,
    hw1_ota_source_t source,
    uint16_t request_flags,
    const hw1_ota_verified_manifest_t *candidate);
hw1_ota_status_t hw1_ota_transition(
    hw1_ota_record_t *record,
    hw1_ota_event_t event,
    const hw1_ota_transition_args_t *args);
bool hw1_ota_result_pending(const hw1_ota_record_t *record);
/*
 * True for IDLE and the terminal phases (SUCCEEDED, FAILED, CANCELED): no
 * operation is live, so a new one may begin once a pending result is
 * acknowledged or explicitly superseded. Both binaries ask this question; keep
 * the answer here so a new phase is classified once.
 */
bool hw1_ota_phase_is_idle_or_terminal(hw1_ota_phase_t phase);
/*
 * Request flags for a new operation that replaces an idle or terminal record
 * without an operator choice of its own: a recovery upload over the updater's
 * network, or an emergency escape into recovery. No policy flag of the
 * replaced operation carries over, because allow-downgrade and the
 * forced-power override are decisions about one operation. Only
 * SUPERSEDE_PENDING_RESULT is set, and only while an unacknowledged result is
 * pending.
 */
uint16_t hw1_ota_replacement_request_flags(const hw1_ota_record_t *record);
/*
 * True while explicit downgrade permission can still reach the live
 * operation, that is before an image has been verified. IDLE and the terminal
 * phases are refused: the permission would only surface in a later, unrelated
 * operation.
 */
bool hw1_ota_phase_accepts_downgrade_permission(hw1_ota_phase_t phase);
/*
 * Compares the durable candidate with a manifest freshly produced by
 * hw1_ota_manifest_verify(). This is the required bridge across a reboot;
 * record->candidate alone must never authorize an installation.
 */
bool hw1_ota_record_candidate_matches_verified(
    const hw1_ota_record_t *record,
    const hw1_ota_verified_manifest_t *freshly_verified_manifest);
hw1_ota_status_t hw1_ota_acknowledge_result(
    hw1_ota_record_t *record,
    uint32_t result_sequence);
hw1_ota_status_t hw1_ota_reconcile(
    const hw1_ota_record_t *record,
    const hw1_ota_observation_t *observation,
    hw1_ota_reconcile_decision_t *decision);

#ifdef __cplusplus
}
#endif
