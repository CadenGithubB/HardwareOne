#pragma once
// Trust setup shared by the TLS clients this firmware configures itself (the
// LLM HTTP client and MQTT): the certificate-date check against the confirmed
// clock and the client cipher-suite list. Not the HTTPS server, not Wi-Fi.
#include "sdkconfig.h"
#include <esp_err.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

namespace TlsTrust {
// Trusts only `chain` (an admin-pinned CA, kept alive by the caller for as
// long as the config is used), with the date-aware verify callback and the
// client cipher suites. Hostname/CN checks and every other verify flag stay
// as mbedTLS sets them.
void usePinned(mbedtls_ssl_config* config, mbedtls_x509_crt* chain);
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
// The IDF certificate bundle, with the same date handling and cipher suites.
esp_err_t useBundle(mbedtls_ssl_config* config);
#endif
}  // namespace TlsTrust
