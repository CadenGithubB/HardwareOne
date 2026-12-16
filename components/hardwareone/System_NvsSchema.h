#pragma once

// System_NvsSchema.h - the "schema" key of each HardwareOne NVS namespace.
//
// Every namespace this firmware owns (bootstate, hw1cap, hw1bootdbg, hw1wipe,
// hw1devkey) holds a u8 key "schema" with the value kSchema, written the first
// time the namespace is opened for writing. Keys are only ever added under that number
// (the same rule as the JSON state files, System_ConfigLoad.h). A higher value
// means a newer release owns the namespace: this firmware still reads the keys
// it knows, but writes nothing there. The namespace is named once per boot on
// the console and in the system log (ConfigLoad::reportNewer) and counted in
// the `versions` row state_newer_files.
//
// The OTA namespace hw1up is shared with the recovery updater, which is plain
// C, so its copy of this rule lives in hw1_ota_nvs.h (HW1_OTA_NVS_SCHEMA_KEY,
// hw1_ota_nvs_may_write()).

#include <stdint.h>
#include <stdio.h>

#include "nvs.h"

#include "System_ConfigLoad.h"  // reportNewer

namespace nvsschema {

constexpr uint8_t kSchema = 1;
constexpr const char* kKey = "schema";

// Call with a READWRITE handle on `ns` before writing to it. True when this
// firmware may write: the key is this firmware's number (or lower), or it was
// missing and has just been stored and committed. False when the namespace is
// a newer release's, or its marker is not a u8 this firmware can read; the
// caller then writes nothing. `report` false skips the reportNewer line (for
// a caller holding a lock the system log may need; it logs its own line).
inline bool mayWrite(nvs_handle_t handle, const char* ns, bool report = true) {
  uint8_t stored = 0;
  const esp_err_t err = nvs_get_u8(handle, kKey, &stored);
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    // A new namespace (or one from before the marker): stamp it. A failed
    // stamp does not stop the write; the next open tries again.
    if (nvs_set_u8(handle, kKey, kSchema) == ESP_OK) (void)nvs_commit(handle);
    return true;
  }
  if (err == ESP_OK && stored <= kSchema) return true;
  if (!report) return false;
  char what[40];
  snprintf(what, sizeof(what), "NVS namespace %s", ns);
  ConfigLoad::reportNewer(what, err == ESP_OK ? stored : ConfigLoad::kSchemaNotANumber);
  return false;
}

}  // namespace nvsschema
