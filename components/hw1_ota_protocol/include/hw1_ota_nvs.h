#pragma once

#include "esp_err.h"
#include "hw1_ota_protocol.h"
#include "nvs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HW1_OTA_NVS_NAMESPACE "hw1up"
#define HW1_OTA_NVS_SLOT_A_KEY "tx_a"
#define HW1_OTA_NVS_SLOT_B_KEY "tx_b"
/*
 * Recovery credential: two different secrets, 12..63 printable characters
 * each. ap_pass is the recovery AP's WPA2 PSK and auth_token the HTTP Basic
 * password (user admin). The app's otapin and the updater's setpsk/setpin
 * write them; the updater raises its network only when both are valid and
 * differ.
 */
#define HW1_OTA_NVS_AP_PASS_KEY "ap_pass"
#define HW1_OTA_NVS_AUTH_TOKEN_KEY "auth_token"
/*
 * u32: the highest stored-data schema (System_ConfigLoad.h kStateSchema) any
 * firmware has run with on this device. The main firmware raises it at boot
 * and never lowers it; the main firmware and the updater refuse an image
 * whose minDataSchema..maxDataSchema does not include it.
 */
#define HW1_OTA_NVS_DATA_SCHEMA_KEY "data_schema"

/*
 * u8: the namespace's own schema number, the same rule as the firmware's
 * other namespaces (components/hardwareone/System_NvsSchema.h, which this
 * plain-C header cannot include). Written the first time a writer opens
 * hw1up; keys are only ever added under that number. A higher value, or a
 * marker that is not a u8, means a newer release owns hw1up: the firmware and
 * the updater still read the keys they know but write and erase nothing there.
 */
#define HW1_OTA_NVS_SCHEMA_KEY "schema"
#define HW1_OTA_NVS_SCHEMA 1u
/* hw1_ota_nvs_read_schema() value for a marker that is not a u8. */
#define HW1_OTA_NVS_SCHEMA_NOT_A_NUMBER 0xFFFFFFFFu

/*
 * Returned when hw1up, or a journal record in it, was written by a newer
 * release: a load finds a record with a higher formatVersion (or a blob
 * longer than HW1_OTA_RECORD_MAX_STORED_SIZE, or a formatVersion-1 record
 * holding a phase, source, flag bit, result code, signature algorithm or
 * embedded manifest version this reader does not know), or a write meets a newer
 * schema marker. Nothing is written, erased or replaced. Show the user
 * HW1_OTA_NVS_NEWER_TEXT.
 */
#define HW1_OTA_NVS_ERR_NEWER ESP_ERR_NOT_SUPPORTED
#define HW1_OTA_NVS_NEWER_TEXT \
    "update journal written by a newer updater or firmware; left as it is"

typedef struct {
    uint8_t valid_slots;   /* bit 0 = A, bit 1 = B */
    uint8_t corrupt_slots; /* bit 0 = A, bit 1 = B */
    uint8_t newer_slots;   /* bit 0 = A, bit 1 = B: written by a newer release */
    uint8_t selected_slot; /* 0 = A, 1 = B */
    uint32_t sequence;
    /* Highest formatVersion among newer_slots; 0 when a slot is newer only by
     * its length or by a value this reader does not know. */
    uint16_t newer_format_version;
} hw1_ota_nvs_info_t;

/*
 * These functions never initialize or erase NVS. The application owns that policy.
 * A load returns HW1_OTA_NVS_ERR_NEWER when either slot holds a newer
 * release's record (newer_slots says which); the other slot is not used, since
 * committing over it would replace the newer journal's fallback.
 */
esp_err_t hw1_ota_nvs_load(
    hw1_ota_record_t *record,
    hw1_ota_nvs_info_t *info);
esp_err_t hw1_ota_nvs_load_from_partition(
    const char *partition_name,
    hw1_ota_record_t *record,
    hw1_ota_nvs_info_t *info);

/*
 * Atomically writes the inactive slot and leaves the previous valid slot as a
 * fallback. expected_sequence is normally the sequence that was loaded (zero
 * for a new store), or HW1_OTA_SEQUENCE_ANY for an explicitly unconditional
 * write. stored receives the committed sequence. Refused with
 * HW1_OTA_NVS_ERR_NEWER, writing nothing, when the load would be or the
 * namespace marker is newer (hw1_ota_nvs_may_write()).
 */
esp_err_t hw1_ota_nvs_commit(
    const hw1_ota_record_t *desired,
    uint32_t expected_sequence,
    hw1_ota_record_t *stored,
    hw1_ota_nvs_info_t *info);
esp_err_t hw1_ota_nvs_commit_to_partition(
    const char *partition_name,
    const hw1_ota_record_t *desired,
    uint32_t expected_sequence,
    hw1_ota_record_t *stored,
    hw1_ota_nvs_info_t *info);

/* The recorded stored-data schema; 0 (and ESP_OK) when none is recorded. */
esp_err_t hw1_ota_nvs_read_data_schema(uint32_t *schema);
/* Records `schema` (nonzero) unless a higher number is already recorded;
 * HW1_OTA_NVS_ERR_NEWER (nothing written) when the namespace is newer. */
esp_err_t hw1_ota_nvs_raise_data_schema(uint32_t schema);

/*
 * Call with a READWRITE handle on hw1up before any write or erase there that
 * does not go through this component (the recovery credential, a journal
 * reset). ESP_OK when this build may write: the marker is
 * HW1_OTA_NVS_SCHEMA or lower, or it was missing and has just been stored.
 * HW1_OTA_NVS_ERR_NEWER otherwise; the caller then writes nothing.
 */
esp_err_t hw1_ota_nvs_may_write(nvs_handle_t handle);
/*
 * The namespace marker: 0 when hw1up or the key is missing,
 * HW1_OTA_NVS_SCHEMA_NOT_A_NUMBER when it is not a u8.
 */
esp_err_t hw1_ota_nvs_read_schema(uint32_t *schema);

#ifdef __cplusplus
}
#endif
