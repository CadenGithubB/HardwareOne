#include "System_TlsTrust.h"
#include "System_BuildConfig.h"
#if ENABLE_MQTT || (ENABLE_LLM_BACKEND && ENABLE_LLM_SOURCE_HTTP)
#include "System_Clock.h"
#include <mbedtls/ssl_ciphersuites.h>
#include <ctime>
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include <esp_crt_bundle.h>
// The verify callback esp_crt_bundle_attach installs: exported, but not in
// esp_crt_bundle.h (IDF 5.5.5). The date-aware callback below chains to it.
extern "C" int esp_crt_verify_callback(void* context,mbedtls_x509_crt* crt,int depth,uint32_t* flags);
#endif

namespace {
// ARTEX #53: certificate dates. With CONFIG_MBEDTLS_HAVE_TIME_DATE mbedTLS
// marks each certificate of the chain EXPIRED/FUTURE against time(), which is
// 1970 after a dark boot (every certificate "not yet valid"). The verify
// callbacks decide both flags here instead: against the confirmed clock (an
// SNTP jump nothing has confirmed is not believed), and not at all while the
// clock is not set. Every other flag is left as mbedTLS set it.
int compareTime(const mbedtls_x509_time& a,const mbedtls_x509_time& b) {
  const int fields[][2]={{a.year,b.year},{a.mon,b.mon},{a.day,b.day},{a.hour,b.hour},{a.min,b.min},{a.sec,b.sec}};
  for(const auto& f:fields)if(f[0]!=f[1])return f[0]<f[1]?-1:1;
  return 0;
}
void checkDates(const mbedtls_x509_crt& crt,uint32_t& flags) {
  flags&=~uint32_t(MBEDTLS_X509_BADCERT_EXPIRED|MBEDTLS_X509_BADCERT_FUTURE);
  const time_t now=Clock::confirmedNow();
  if(!Clock::isValidEpoch(now))return;
  tm utc{};
  if(!gmtime_r(&now,&utc)){flags|=MBEDTLS_X509_BADCERT_EXPIRED;return;}
  const mbedtls_x509_time current{utc.tm_year+1900,utc.tm_mon+1,utc.tm_mday,utc.tm_hour,utc.tm_min,utc.tm_sec};
  if(compareTime(crt.valid_to,current)<0)flags|=MBEDTLS_X509_BADCERT_EXPIRED;
  if(compareTime(crt.valid_from,current)>0)flags|=MBEDTLS_X509_BADCERT_FUTURE;
}
int verifyPinned(void*,mbedtls_x509_crt* crt,int,uint32_t* flags){checkDates(*crt,*flags);return 0;}
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
// The bundle accepts a chain only when NOT_TRUSTED is its sole flag, so the
// dates are settled first.
int verifyBundle(void* context,mbedtls_x509_crt* crt,int depth,uint32_t* flags) {
  checkDates(*crt,*flags);
  return esp_crt_verify_callback(context,crt,depth,flags);
}
#endif
// AEAD with forward-secret key exchange only. The global config keeps CBC
// (esp_config.h defines it with no option and Wi-Fi needs AES-CBC); these
// clients drop it. mbedTLS keeps the pointer: static storage.
const int kClientSuites[]={
#if CONFIG_MBEDTLS_SSL_PROTO_TLS1_3
  MBEDTLS_TLS1_3_AES_256_GCM_SHA384,MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
#endif
  MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
  MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
  0};
}  // namespace

namespace TlsTrust {
void usePinned(mbedtls_ssl_config* config,mbedtls_x509_crt* chain) {
  mbedtls_ssl_conf_ca_chain(config,chain,nullptr);
  mbedtls_ssl_conf_verify(config,verifyPinned,nullptr);
  mbedtls_ssl_conf_ciphersuites(config,kClientSuites);
}
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
esp_err_t useBundle(mbedtls_ssl_config* config) {
  const esp_err_t result=esp_crt_bundle_attach(config);
  if(result!=ESP_OK)return result;
  mbedtls_ssl_conf_verify(config,verifyBundle,nullptr);
  mbedtls_ssl_conf_ciphersuites(config,kClientSuites);
  return ESP_OK;
}
#endif
}  // namespace TlsTrust
#endif
