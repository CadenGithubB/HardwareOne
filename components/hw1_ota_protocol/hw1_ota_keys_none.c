/*
 * The trusted-key table of a build that has no OTA signing key (no recovery
 * layout). No key is trusted, so every manifest is refused. A signed build
 * compiles the table cmake/HW1OtaTrustedKeys.cmake generates instead.
 */
#include "hw1_ota_idf.h"

const hw1_ota_trusted_key_t *const hw1_ota_trusted_keys = NULL;
const size_t hw1_ota_trusted_key_count = 0u;
