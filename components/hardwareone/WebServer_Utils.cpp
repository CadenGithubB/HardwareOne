// WebServer_Utils.cpp - Web server utility functions and helpers
// Stateless utilities for HTTP request handling, navigation, tokens, etc.

#include "WebServer_Utils.h"
#include "System_BuildConfig.h"

#if ENABLE_HTTP_SERVER

#include "System_Debug.h"
#include "System_MemUtil.h"
#include "System_Mutex.h"
#include "System_User.h"
#include "System_Utils.h"
#include "System_UserSettings.h"
#include "System_Settings.h"
#include "System_VFS.h"
#include "System_HttpsCertPaths.h"  // HW1_HTTPS_CERT_PATH, HW1_HTTPS_KEY_PATH
#include "System_I2C.h"             // the IMU's device names for the pages
#include <lwip/sockets.h>
#include "http_parser.h"     // webRequestPath: the path httpd routes on
#include <esp_random.h>
#include <memory>
#include <mbedtls/platform_util.h>  // mbedtls_platform_zeroize: request bodies
#include <mbedtls/pk.h>             // the HTTPS key-matches-certificate check
#include <mbedtls/x509_crt.h>

// ============================================================================
// Web Mirror Buffer Implementation
// ============================================================================

// Global instance
WebMirrorBuf gWebMirror;
size_t gWebMirrorCap = 8192;  // 8KB default capacity (reduced from 14KB)

// Constructor
WebMirrorBuf::WebMirrorBuf()
  : buf(nullptr), cap(0), len(0), seq(0), mutex(nullptr) {}

// Initialize buffer with given capacity
void WebMirrorBuf::init(size_t capacity) {
  if (buf || capacity == 0) return;
  cap = capacity;
  len = 0;
  seq = 1;
  buf = (char*)ps_alloc(cap, AllocPref::PreferPsram, "gWebMirror.buf");
  if (buf) buf[0] = '\0';
  // Create mutex for thread-safe access
  if (!mutex) {
    mutex = xSemaphoreCreateMutex();
  }
}

// Clear buffer content
void WebMirrorBuf::clear() {
  if (mutex && xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    len = 0;
    if (buf) buf[0] = '\0';
    bumpSeq();
    xSemaphoreGive(mutex);
  }
}

// Append String with optional newline
void WebMirrorBuf::append(const String& s, bool needNewline) {
  if (!buf || cap == 0) return;
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  
  size_t addNl = (needNewline && len > 0) ? 1 : 0;
  size_t slen = s.length();
  size_t need = addNl + slen;
  
  // If overflow, drop oldest to keep only last cap bytes
  if (need >= cap) {
    // Only last portion of s will remain
    const char* src = s.c_str() + (slen - (cap - 1));
    memcpy(buf, src, cap - 1);
    len = cap - 1;
    buf[len] = '\0';
    bumpSeq();
    xSemaphoreGive(mutex);
    return;
  }
  
  // Ensure space by trimming from front if required. The bound is `>= cap`,
  // not `> cap`: buf holds exactly cap bytes, and the terminator below writes
  // buf[len], so len must never reach cap. Exiting at len + need == cap wrote
  // buf[cap] — one byte past the allocation, zeroing the low byte of the next
  // TLSF block header. When that neighbour was an lwIP pcb (they are allocated
  // right after this buffer in startHttpServer) its size field became 0 and the
  // eventual free asserted !block_is_last, minutes or hours later.
  while (len + need >= cap) {
    // remove up to and including first '\n' or at least 1 char
    int nl = -1;
    for (size_t i = 0; i < len; ++i) {
      if (buf[i] == '\n') {
        nl = (int)i;
        break;
      }
    }
    size_t drop = (nl >= 0 ? (size_t)(nl + 1) : (size_t)1);
    memmove(buf, buf + drop, len - drop);
    len -= drop;
    buf[len] = '\0';
  }

  if (addNl) { buf[len++] = '\n'; }
  memcpy(buf + len, s.c_str(), slen);
  len += slen;
  buf[len] = '\0';
  bumpSeq();

  xSemaphoreGive(mutex);
}

// Append const char* with optional newline
void WebMirrorBuf::append(const char* s, bool needNewline) {
  if (!s) return;
  appendDirect(s, strlen(s), needNewline);
}

// Zero-copy append with pre-calculated length (hot path optimization)
void WebMirrorBuf::appendDirect(const char* s, size_t slen, bool needNewline) {
  if (!buf || cap == 0 || !s) return;
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  
  size_t addNl = (needNewline && len > 0) ? 1 : 0;
  size_t need = addNl + slen;
  
  // If overflow, drop oldest to keep only last cap bytes
  if (need >= cap) {
    // Only last portion of s will remain
    const char* src = s + (slen - (cap - 1));
    memcpy(buf, src, cap - 1);
    len = cap - 1;
    buf[len] = '\0';
    bumpSeq();
    xSemaphoreGive(mutex);
    return;
  }
  
  // Ensure space by trimming from front if required. `>= cap` for the same
  // reason as the String overload above: len must stay below cap so the
  // terminating buf[len] write lands inside the allocation.
  while (len + need >= cap) {
    // remove up to and including first '\n' or at least 1 char
    int nl = -1;
    for (size_t i = 0; i < len; ++i) {
      if (buf[i] == '\n') {
        nl = (int)i;
        break;
      }
    }
    size_t drop = (nl >= 0 ? (size_t)(nl + 1) : (size_t)1);
    memmove(buf, buf + drop, len - drop);
    len -= drop;
    buf[len] = '\0';
  }

  if (addNl) { buf[len++] = '\n'; }
  memcpy(buf + len, s, slen);
  len += slen;
  buf[len] = '\0';
  bumpSeq();

  xSemaphoreGive(mutex);
}

// Replace buffer content with string
void WebMirrorBuf::assignFrom(const String& s) {
  if (!buf || cap == 0) return;
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  
  size_t sl = s.length();
  if (sl >= cap) {
    memcpy(buf, s.c_str() + (sl - (cap - 1)), cap - 1);
    len = cap - 1;
    buf[len] = '\0';
  } else {
    memcpy(buf, s.c_str(), sl);
    len = sl;
    buf[len] = '\0';
  }
  bumpSeq();

  xSemaphoreGive(mutex);
}

// Return snapshot of current buffer content (legacy - allocates String)
String WebMirrorBuf::snapshot() {
  if (!buf) return String("");
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) != pdTRUE) return String("");
  
  String result(buf);
  xSemaphoreGive(mutex);
  return result;
}

// Zero-copy snapshot to caller-provided buffer (hot path optimization)
// Returns actual bytes copied (excluding null terminator)
size_t WebMirrorBuf::snapshotTo(char* dest, size_t destSize, uint32_t* seqOut) {
  if (seqOut) *seqOut = 0;
  if (!dest || destSize == 0) return 0;
  if (!buf) {
    dest[0] = '\0';
    return 0;
  }
  if (!mutex || xSemaphoreTake(mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
    dest[0] = '\0';
    return 0;
  }
  
  size_t copyLen = (len < destSize - 1) ? len : (destSize - 1);
  memcpy(dest, buf, copyLen);
  dest[copyLen] = '\0';
  if (seqOut) *seqOut = seq;

  xSemaphoreGive(mutex);
  return copyLen;
}

// ============================================================================
// HTTP Request Utilities
// ============================================================================

// Client IP extraction
void getClientIp(httpd_req_t* req, char* ipBuf, size_t bufSize) {
  if (!ipBuf || bufSize < 2) return;
  ipBuf[0] = '-';
  ipBuf[1] = '\0';

  int sockfd = httpd_req_to_sockfd(req);
  if (sockfd < 0) { return; }
  struct sockaddr_storage addr;
  socklen_t len = sizeof(addr);
  if (getpeername(sockfd, (struct sockaddr*)&addr, &len) == 0) {
    if (addr.ss_family == AF_INET) {
      struct sockaddr_in* a = (struct sockaddr_in*)&addr;
      inet_ntop(AF_INET, &(a->sin_addr), ipBuf, bufSize);
      return;
    }
#if LWIP_IPV6
    else if (addr.ss_family == AF_INET6) {
      struct sockaddr_in6* a6 = (struct sockaddr_in6*)&addr;
      inet_ntop(AF_INET6, &(a6->sin6_addr), ipBuf, bufSize);
      return;
    }
#endif
  }
}

// Legacy String version for compatibility (calls zero-churn version)
void getClientIp(httpd_req_t* req, String& ipOut) {
  char buf[64];
  getClientIp(req, buf, sizeof(buf));
  ipOut = buf;
}

// Get session ID from cookie
String getCookieSid(httpd_req_t* req) {
  size_t hdr_len = httpd_req_get_hdr_value_len(req, "Cookie");
  if (hdr_len == 0) {
    // Limit URI length in logs to avoid format-truncation warnings
    DEBUG_AUTHF("No Cookie header for URI: %.96s", req->uri);
    return "";
  }
  static const size_t COOKIE_BUF_SIZE = 512;  // 512 bytes (empirically sized: actual usage is ~40 bytes, with headroom)

  if (hdr_len > COOKIE_BUF_SIZE) {
    DEBUG_AUTHF("Cookie header unusually large (%d bytes) – capping read to %u", hdr_len, (unsigned)COOKIE_BUF_SIZE);
    hdr_len = COOKIE_BUF_SIZE;
  }

  // Read into a PSRAM buffer to avoid heap allocations and also avoid large stack usage
  static char* cookieBuf = nullptr;
  if (!cookieBuf) {
    cookieBuf = (char*)ps_alloc(COOKIE_BUF_SIZE, AllocPref::PreferPsram, "cookie.buf");
    if (!cookieBuf) return "";
  }

  if (httpd_req_get_hdr_value_str(req, "Cookie", cookieBuf, COOKIE_BUF_SIZE) != ESP_OK) {
    // Limit URI length in logs to avoid format-truncation warnings
    WARN_SESSIONF("Failed to get Cookie header for URI: %.96s", req->uri);
    return "";
  }

  // DEBUG: Log cookie buffer usage (only if unusually large)
  size_t cookieLen = strlen(cookieBuf);
  if (cookieLen > 100) {  // Only log if cookie is larger than expected
    int usagePct = (cookieLen * 100) / COOKIE_BUF_SIZE;
    // Limit URI length in logs to avoid format-truncation warnings
    DEBUG_MEMORY_BUFFERSF("[COOKIE_BUF] Used %u/%u bytes (%d%%) for %.96s",
                  (unsigned)cookieLen, (unsigned)COOKIE_BUF_SIZE, usagePct, req->uri);
  }
  // Trim leading spaces
  char* p = cookieBuf;
  while (*p == ' ' || *p == '\t') ++p;
  // Find "session=" token
  const char key[] = "session=";
  const size_t klen = sizeof(key) - 1;
  char* s = p;
  char* sidStart = nullptr;
  while (*s) {
    if (strncmp(s, key, klen) == 0) {
      sidStart = s + klen;
      break;
    }
    // Not this cookie: go to the start of the next one (after ';' and blanks),
    // so "xsession=" or a value that holds "session=" is never taken for it.
    while (*s && *s != ';') ++s;
    if (*s == ';') ++s;
    while (*s == ' ' || *s == '\t') ++s;
  }
  if (!sidStart) {
    DEBUG_AUTHF("No session cookie found");
    return "";
  }
  // Find end of value (semicolon or end)
  char* sidEnd = sidStart;
  while (*sidEnd && *sidEnd != ';') ++sidEnd;
  // Create String from the exact slice by temporarily NUL-terminating
  char saved = *sidEnd;
  *sidEnd = '\0';
  String sid = String(sidStart);
  *sidEnd = saved;
  return sid;
}

// Generate a random session token
String makeSessToken() {
  // Hex-only token: 96 bits random + 32 bits time (approx)
  uint32_t r1 = esp_random();
  uint32_t r2 = esp_random();
  uint32_t r3 = esp_random();
  uint32_t t = millis();
  char buf[(8 * 4) + 1];  // 8 hex chars * 4 values + NUL
  // Cast to unsigned long and use %08lx to satisfy GCC's format checking on this platform
  snprintf(buf, sizeof(buf), "%08lx%08lx%08lx%08lx",
           (unsigned long)r1, (unsigned long)r2,
           (unsigned long)r3, (unsigned long)t);
  return String(buf);
}

// Receive a complete request body into the caller's buffer.
WebBodyStatus webRecvRequestBody(httpd_req_t* req, char* buf, size_t bufSize, size_t* outLen) {
  if (outLen) *outLen = 0;
  if (!req || !buf || bufSize == 0) return WebBodyStatus::NoMemory;
  buf[0] = '\0';
  const size_t contentLen = req->content_len;
  if (contentLen == 0) return WebBodyStatus::Empty;
  if (contentLen >= bufSize) return WebBodyStatus::TooLarge;

  size_t received = 0;
  int idleTimeouts = 0;  // consecutive recv_wait_timeout results
  const WebRecvPace pace;
  while (received < contentLen) {
    const int r = httpd_req_recv(req, buf + received, contentLen - received);
    if (r <= 0) {
      // One idle wait is a slow client; two in a row is a half-open socket
      // that would otherwise pin this httpd worker forever.
      if (r == HTTPD_SOCK_ERR_TIMEOUT && ++idleTimeouts < 2 && !pace.tooSlow(received)) continue;
      DEBUG_HTTPF("[http.body] recv failed r=%d received=%u of %u", r, (unsigned)received, (unsigned)contentLen);
      buf[0] = '\0';
      return WebBodyStatus::RecvFailed;
    }
    idleTimeouts = 0;
    received += (size_t)r;
    if (received < contentLen && pace.tooSlow(received)) {
      DEBUG_HTTPF("[http.body] too slow: %u of %u bytes", (unsigned)received, (unsigned)contentLen);
      buf[0] = '\0';
      return WebBodyStatus::RecvFailed;
    }
  }
  buf[received] = '\0';
  if (outLen) *outLen = received;
  return WebBodyStatus::Ok;
}

void WebBodyDeleter::operator()(char* p) const {
  if (!p) return;
  mbedtls_platform_zeroize(p, size);
  free(p);
}

// Receive a complete request body into a bounded PSRAM-preferred buffer.
WebBodyBuffer webReadRequestBody(httpd_req_t* req, size_t maxLen, const char* allocTag) {
  WebBodyBuffer body;
  const size_t contentLen = req ? req->content_len : 0;
  if (contentLen == 0) {
    body.status = WebBodyStatus::Empty;
    return body;
  }
  if (contentLen > maxLen) {
    DEBUG_HTTPF("[http.body] content_len=%u over cap %u (%s)", (unsigned)contentLen, (unsigned)maxLen, allocTag ? allocTag : "");
    body.status = WebBodyStatus::TooLarge;
    return body;
  }
  char* raw = (char*)ps_alloc(contentLen + 1, AllocPref::PreferPsram, allocTag);
  if (!raw) {
    ERROR_MEMORYF("request body of %u bytes not allocated (%s)", (unsigned)(contentLen + 1), allocTag ? allocTag : "");
    body.status = WebBodyStatus::NoMemory;
    return body;
  }
  body.data = std::unique_ptr<char, WebBodyDeleter>(raw, WebBodyDeleter{contentLen + 1});
  body.status = webRecvRequestBody(req, raw, contentLen + 1, &body.len);
  if (body.status != WebBodyStatus::Ok) {
    body.data.reset();
    body.len = 0;
  }
  return body;
}

// Reply for a failed body read; see the header for the status mapping.
esp_err_t webSendBodyReadError(httpd_req_t* req, WebBodyStatus status, bool json) {
  const char* code = "400 Bad Request";
  const char* text = "Request body incomplete";
  esp_err_t result = ESP_FAIL;
  switch (status) {
    case WebBodyStatus::Ok:
      return ESP_OK;
    case WebBodyStatus::Empty:
      text = "Request body required";
      result = ESP_OK;
      break;
    case WebBodyStatus::TooLarge:
      code = "413 Payload Too Large";
      text = "Request body too large";
      break;
    case WebBodyStatus::NoMemory:
      code = "413 Payload Too Large";
      text = "Request body too large for free memory";
      break;
    case WebBodyStatus::RecvFailed:
      break;
  }
  httpd_resp_set_status(req, code);
  if (json) {
    char out[96];
    snprintf(out, sizeof(out), "{\"success\":false,\"error\":\"%s\"}", text);
    sendJsonResponse(req, out);
  } else {
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, text);
  }
  return result;
}

// ============================================================================
// JSON text values
// ============================================================================

void webStreamImuIdentityJs(httpd_req_t* req) {
  char names[96];
  i2cModuleDeviceNamesJs("imu", names, sizeof(names));
  const char* part = i2cModuleFirstDeviceName("imu");
  if (!part) part = "IMU";
  char js[256];
  const int n = snprintf(js, sizeof(js), "window.__hwImu={names:%s,part:'%s',label:'IMU (%s)'};", names, part, part);
  if (n <= 0 || (size_t)n >= sizeof(js)) {
    httpd_resp_send_chunk(req, "window.__hwImu={names:{},part:'IMU',label:'IMU'};", HTTPD_RESP_USE_STRLEN);
  } else {
    httpd_resp_send_chunk(req, js, HTTPD_RESP_USE_STRLEN);
  }
  // has(name): the name is one of the table's, as an own key (a scanned
  // device called "constructor" or "toString" is not the IMU).
  httpd_resp_send_chunk(req, "window.__hwImu.has=function(n){return Object.prototype.hasOwnProperty.call(this.names,n);};",
                        HTTPD_RESP_USE_STRLEN);
}

esp_err_t sendJsonError(httpd_req_t* req, const String& message) {
  String body = "{\"success\":false,\"error\":";
  body += jsonQuote(message);
  body += "}";
  return sendJsonResponse(req, body.c_str(), body.length());
}

#if ENABLE_HTTPS
const char* const kHttpsCertPath = HW1_HTTPS_CERT_PATH;
const char* const kHttpsKeyPath  = HW1_HTTPS_KEY_PATH;

// mbedTLS blinds the private-key operations of the pair check with this.
static int webPkCheckRng(void*, unsigned char* out, size_t len) {
  esp_fill_random(out, len);
  return 0;
}

// True when keyPem is the private half of certPem's public key.
// httpd_ssl_start accepts a mismatched pair and then every handshake fails, so
// the server would run an HTTPS no browser can reach (TLS audit C-17).
static bool webHttpsKeyMatchesCert(const String& certPem, const String& keyPem) {
  // Contexts in PSRAM, as cmd_certgen does, not on the caller's stack.
  mbedtls_x509_crt* crt = (mbedtls_x509_crt*)ps_alloc(sizeof(mbedtls_x509_crt), AllocPref::PreferPsram, "https.check.crt");
  mbedtls_pk_context* key = (mbedtls_pk_context*)ps_alloc(sizeof(mbedtls_pk_context), AllocPref::PreferPsram, "https.check.key");
  if (!crt || !key) {
    free(crt);
    free(key);
    // Unchecked, as before the check existed: httpd_ssl_start still decides.
    WARN_WEBF("HTTPS key/certificate check skipped: no memory for it");
    return true;
  }
  mbedtls_x509_crt_init(crt);
  mbedtls_pk_init(key);
  const char* problem = nullptr;
  int ret = mbedtls_x509_crt_parse(crt, (const unsigned char*)certPem.c_str(), certPem.length() + 1);
  if (ret != 0) {
    problem = "the certificate does not parse";
  } else if ((ret = mbedtls_pk_parse_key(key, (const unsigned char*)keyPem.c_str(), keyPem.length() + 1,
                                         nullptr, 0, webPkCheckRng, nullptr)) != 0) {
    problem = "the private key does not parse";
  } else if ((ret = mbedtls_pk_check_pair(&crt->pk, key, webPkCheckRng, nullptr)) != 0) {
    problem = "the private key does not match the certificate";
  }
  mbedtls_pk_free(key);
  mbedtls_x509_crt_free(crt);
  free(key);
  free(crt);
  if (!problem) return true;
  char line[160];
  snprintf(line, sizeof(line), "WARNING: HTTPS certificate refused: %s (mbedTLS -0x%04X). Run certgen for a new pair.",
           problem, (unsigned)-ret);
  broadcastOutput(line);
  return false;
}

bool webLoadHttpsCertPair(String& certOut, String& keyOut, const char* reason) {
  certOut = "";
  secureClearString(keyOut);
  const AuthContext auth = VFS::systemAuth(VFS::Scopes::CERTS, reason);
  if (!VFS::existsGuarded(kHttpsCertPath, auth) || !VFS::existsGuarded(kHttpsKeyPath, auth)) return false;
  {
    FsLockGuard fsGuard(reason);
    File certFile = VFS::openGuarded(kHttpsCertPath, "r", auth);
    File keyFile  = VFS::openGuarded(kHttpsKeyPath, "r", auth);
    if (certFile && keyFile) {
      certOut = certFile.readString();
      // Not readString() for the key: it reallocs per byte and leaves key
      // prefixes in freed heap. One sized read, wiped after the single copy.
      const size_t keySize = keyFile.size();
      if (keySize > 0 && keySize <= 16384) {
        char* keyBuf = (char*)ps_alloc(keySize, AllocPref::PreferPsram, "https.key.read");
        if (keyBuf) {
          const size_t got = keyFile.read((uint8_t*)keyBuf, keySize);
          if (got == keySize) keyOut.concat(keyBuf, (unsigned int)got);
          mbedtls_platform_zeroize(keyBuf, keySize);
          free(keyBuf);
        }
      }
    }
    if (certFile) certFile.close();
    if (keyFile) keyFile.close();
  }
  // The pair check runs after the filesystem lock is released.
  if (certOut.length() > 0 && keyOut.length() > 0 && webHttpsKeyMatchesCert(certOut, keyOut)) return true;
  certOut = "";
  secureClearString(keyOut);
  return false;
}
#endif

// ============================================================================
// Guest HTTP access gate
// ============================================================================

// The refusal a page shows as it is: "error" is the sentence (pages put
// data.error in their status line or the refusal popup), "code" is the
// machine-readable reason the page helpers match (hw._refusal).
static void webGuestSendForbidden(httpd_req_t* req) {
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req,
    "{\"success\":false,\"code\":\"guest_forbidden\","
    "\"error\":\"Guest accounts are view-only\","
    "\"message\":\"Guest accounts are view-only\"}");
}

// A private read a guest does not see (owner, guest privacy 2026-11-22): the
// page that loads it shows "not available to guests" ("code" is what the page
// matches; "error" the sentence it can show).
static void webGuestSendPrivate(httpd_req_t* req) {
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req,
    "{\"success\":false,\"code\":\"guest_private\","
    "\"error\":\"Not available to guests\","
    "\"message\":\"Not available to guests\"}");
}

// A read only an administrator may make, refused for a user.
void webSendAdminRequired(httpd_req_t* req) {
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_sendstr(req,
    "{\"success\":false,\"code\":\"admin_required\","
    "\"error\":\"Admin access required\","
    "\"message\":\"Admin access required\"}");
}

// Reads only an administrator may make (owner, guest privacy 1, 2026-11-22):
// the ESP-NOW message history carries the output of bonded remote commands
// (espnowremote, espnowbrowse, espnowfetch, room and tag commands), which are
// admin commands. The command that reads the same history (espnowmessages) is
// an admin row too.
//
// /api/cli/logs is the one shared CLI mirror: every account's command lines
// and web replies, serial command lines and the login lines. It has no
// per-account view, so only an administrator may read it. Other accounts see
// their own replies, which /api/cli returns directly.
static bool webApiAdminOnly(const char* path) {
  static const char* const kAdminOnly[] = {
    "/api/espnow/messages",
    "/api/cli/logs",
  };
  for (const char* admin : kAdminOnly) {
    if (strcmp(path, admin) == 0) return true;
  }
  return false;
}

// Private data a guest does not see (owner, guest privacy 1-3, 2026-11-22):
// the ESP-NOW message history, the ring's health data (heart rate, HRV, SpO2,
// temperature, activity), and the LLM conversation (the turns, and the
// streamed answer of the current turn). The pages that load them say they are
// not available to guests. Checked before the allowlist.
static bool webGuestApiPrivate(const char* path) {
  static const char* const kPrivate[] = {
    "/api/espnow/messages",
    "/api/health/status",
    "/api/llm/chat/turns",
    "/api/llm/result",
  };
  for (const char* priv : kPrivate) {
    if (strcmp(path, priv) == 0) return true;
  }
  return false;
}

// The path httpd routed this request on: req->uri parsed the way
// httpd_uri.c parses it (http_parser_parse_url, UF_PATH). The raw req->uri
// is the request-target as sent, so a fragment ("/api/cli/logs#x") or the
// absolute form ("http://host/api/cli/logs") reaches the same handler while
// a raw prefix or exact compare misses it. False (the caller refuses) when
// the target does not parse, has no path, or the path does not fit `out`.
// httpd_req_t::uri is a fixed-size char array, never NULL.
static bool webRequestPath(const httpd_req_t* req, char* out, size_t outSize) {
  if (outSize == 0) return false;
  out[0] = '\0';
  const char* uri = req->uri;
  struct http_parser_url url;
  http_parser_url_init(&url);
  if (http_parser_parse_url(uri, strlen(uri), req->method == HTTP_CONNECT, &url) != 0) {
    return false;
  }
  if (!(url.field_set & (1 << UF_PATH))) return false;
  const size_t len = url.field_data[UF_PATH].len;
  if (len + 1 > outSize) return false;
  memcpy(out, uri + url.field_data[UF_PATH].off, len);
  out[len] = '\0';
  return true;
}

// Surface-level status / list APIs guests may poll. Not files, camera
// capture, bond FS, admin, or other deep/control surfaces. The command line
// (POST /api/cli) is not on this list: it is let through by
// webGuestAccessAllowed so the command chokepoint (commandAllowedForGuest)
// runs the read-only status lines the pages poll and answers every other line
// with the guest refusal.
static bool webGuestApiAllowed(const char* path) {
  static const char* const kAllow[] = {
    "/api/ping",
    "/api/buildconfig",
    "/api/system",
    "/api/devices",
    "/api/sessions",
    "/api/settings",
    "/api/settings/schema",
    "/api/user/settings",
    "/api/events",
    "/api/events/kinds",
    "/api/logging/status",
    "/api/espnow/status",
    "/api/espnow/metadata",
    "/api/ble/status",
    "/api/speech/status",
    "/api/mqtt/status",
    "/api/automations",
    "/api/battery/status",
    "/api/power/status",
    "/api/sensors",
    "/api/sensors/status",
    "/api/sensors/remote",
    "/api/sensors/camera/status",
    "/api/llm/status",
    "/api/llm/models",
    "/api/llm/menu",
    "/api/bond/status",
    "/api/bond/paired-devices",
    "/api/waypoints",
    "/api/gps/tracks",
    "/api/icon",
  };
  for (const char* allow : kAllow) {
    if (strcmp(path, allow) == 0) return true;
  }
  return false;
}

// Resolve whether this session's account is a Guest from one locked roster
// snapshot. Returns false when the account cannot be verified.
//
// This is an authorization boundary, so do not use isGuestUser() here: that
// UI-oriented helper deliberately falls back to ordinary User when an account
// cannot be resolved.  A live web session whose account was deleted, banned,
// or became unreadable must lose access rather than escape the Guest
// allowlist.  getUserAuthorizationRole() reads the role the account's own
// entry states; an entry with no role is an ordinary User (G-55: the first
// account gets no special rule).
static bool webResolveGuestRole(const AuthContext& ctx, bool& guestRole) {
  bool roleVerified = false;
  guestRole = false;
  FsLockGuard roleGuard("web.guestAccess");
  if (roleGuard.held || isFsLockedByCurrentTask()) {
    String role;
    roleVerified = getUserAuthorizationRole(ctx.user, role);
    // A super admin is never treated as Guest; decided only after the account
    // was resolved positively from the same locked roster snapshot.
    guestRole = roleVerified && role == kRoleGuest &&
                !isSuperAdminUser(ctx.user);
  }
  return roleVerified;
}

bool webGuestMutationAllowed(httpd_req_t* req, const AuthContext& ctx) {
  if (!req) return false;
  if (!hasNamedUser(ctx)) return true;
  bool guestRole = false;
  if (!webResolveGuestRole(ctx, guestRole) || guestRole) {
    webGuestSendForbidden(req);
    return false;
  }
  return true;
}

bool webGuestAccessAllowed(httpd_req_t* req, const AuthContext& ctx) {
  if (!req) return false;
  if (!hasNamedUser(ctx)) return true;
  bool guestRole = false;
  if (!webResolveGuestRole(ctx, guestRole)) {
    webGuestSendForbidden(req);
    return false;
  }
  char path[128];
  if (!webRequestPath(req, path, sizeof(path))) {
    webGuestSendForbidden(req);
    return false;
  }
  if (!guestRole) {
    // A user or an administrator: only the admin-only reads are checked
    // (isAdminUser reads the roster, so only for those paths).
    if (webApiAdminOnly(path) && !isAdminUser(ctx.user)) {
      webSendAdminRequired(req);
      return false;
    }
    return true;
  }

  // CORS preflight — never a mutate.
  if (req->method == HTTP_OPTIONS) return true;

  // The single command line: the executor decides, with the same guest
  // surface every transport has (read-only status lines pass; any other line
  // gets kCommandReplyGuestViewOnly, which handleCliCommand sends as a 403 the
  // page shows as the refusal popup). /api/cli/batch stays refused here: the
  // pages batch only settings writes and confirmations.
  if (req->method == HTTP_POST && strcmp(path, "/api/cli") == 0) return true;

  if (req->method != HTTP_GET && req->method != HTTP_HEAD) {
    webGuestSendForbidden(req);
    return false;
  }

  // HTML view pages + logout + browser chrome. Every page opens; one whose
  // data a guest may not see says so itself (the /cli page answers with its
  // view-only notice).
  if (strncmp(path, "/api/", 5) != 0) {
    return true;
  }

  if (webGuestApiPrivate(path)) {
    webGuestSendPrivate(req);
    return false;
  }
  if (!webGuestApiAllowed(path)) {
    webGuestSendForbidden(req);
    return false;
  }
  return true;
}

bool webPasswordChangeAllows(httpd_req_t* req, const String& user) {
  if (!req || user.length() == 0 || !userMustChangePassword(user)) return true;

  // httpd_req_t::uri is a fixed-size array, never NULL.
  const char* uri = req->uri;
  const size_t pathLen = strcspn(uri, "?");
  static const char* const kOpen[] = {"/account/password-change", "/logout"};
  for (const char* open : kOpen) {
    if (strlen(open) == pathLen && strncmp(uri, open, pathLen) == 0) return true;
  }

  bool wantsJson = strncmp(uri, "/api/", 5) == 0 ||
                   (req->method != HTTP_GET && req->method != HTTP_HEAD);
  char accept[128] = {0};
  if (!wantsJson &&
      httpd_req_get_hdr_value_str(req, "Accept", accept, sizeof(accept)) == ESP_OK &&
      strstr(accept, "application/json") != nullptr) {
    wantsJson = true;
  }
  if (wantsJson) {
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req,
      "{\"success\":false,\"error\":\"password_change_required\","
      "\"message\":\"Change your password at /account/password-change first\"}");
  } else {
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/account/password-change");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, "", 0);
  }
  return false;
}

// ============================================================================
// Navigation HTML Generation
// ============================================================================

String generatePublicNavigation() {
  String nav =
    "<div class=\"top-menu\">"
    "<div class=\"menu-left\">";
  nav += "</div>";
  nav += "<div class=\"user-info\">";
  nav += "<a href=\"/login\" class=\"login-btn\">Login</a>";
  nav += "</div></div>";
  return nav;
}

String generateNavigation(const String& activePage, const String& username, const char* initialTheme) {
  String nav =
    "<div class=\"top-menu\">"
    "<div class=\"menu-left\">";
  auto link = [&](const char* href, const char* id, const char* text) {
    nav += "<a href=\"";
    nav += href;
    nav += "\" class=\"menu-item";
    if (activePage == id) nav += " active";
    nav += "\">";
    nav += text;
    nav += "</a>";
  };
  link("/dashboard", "dashboard", "Dashboard");
  // Every page is listed for a guest too (owner rule: refuse, do not hide);
  // the /cli page answers a guest with its view-only notice.
  link("/cli", "cli", "Command Line");
#if ENABLE_WEB_SENSORS
  link("/sensors", "sensors", "Sensors");
#endif
#if ENABLE_WEB_MAPS
  link("/maps", "maps", "Maps");
#endif
#if ENABLE_WEB_GAMES
  link("/games", "games", "Games");
#endif
#if ENABLE_WEB_BLUETOOTH
  link("/bluetooth", "bluetooth", "Bluetooth");
#endif
#if ENABLE_WEB_R1_HEALTH
  link("/r1-health", "r1-health", "R1 Health");
#endif
#if ENABLE_WEB_ESPNOW
  link("/espnow", "espnow", "ESP-NOW");
#if ENABLE_WEB_BOND && ENABLE_BONDED_MODE
  link("/bond", "bond", "Bond");
#endif
#endif
#if ENABLE_WEB_MQTT
  link("/mqtt", "mqtt", "MQTT");
#endif
  link("/files", "files", "Files");
  link("/logging", "logging", "Logging");
#if ENABLE_WEB_BATTERY
  link("/battery", "battery", "Battery");
#endif
#if ENABLE_WEB_POWER
  link("/power", "power", "Power");
#endif
#if ENABLE_WEB_SPEECH
  link("/speech", "speech", "Speech");
#endif
// Match the ROUTE's gate, not a source's. WebPage_LLM.cpp and the /llm handler
// registration both compile under ENABLE_LLM_BACKEND, so gating this link on
// ENABLE_LLM_SOURCE_ONBOARD hid the menu entry on a CM5-only build while the
// page itself stayed live and reachable by typing the URL — a working surface
// with no way to navigate to it. The backend flag is what says the page exists;
// which source answers is the page's business, not the nav's.
#if ENABLE_LLM_BACKEND
  link("/llm", "llm", "LLM");
#endif
#if ENABLE_AUTOMATION
  link("/automations", "automations", "Automations");
#endif
  link("/settings", "settings", "Settings");
  nav += "</div>";
  nav += "<div class=\"user-info\">";
  // A signed-in guest is a named account like any other: it sees its name and
  // Logout (it used to get a Login button and no way to sign out).
  if (username.length() == 0) {
    nav += "<a href=\"/login\" class=\"login-btn\">Login</a>";
  } else {
    nav += "<div class=\"username\">";
    // A restored roster is the one source of a name outside the allowlist.
    for (size_t i = 0; i < username.length(); ++i) {
      const char c = username[i];
      switch (c) {
        case '&': nav += "&amp;"; break;
        case '<': nav += "&lt;"; break;
        case '>': nav += "&gt;"; break;
        case '"': nav += "&quot;"; break;
        case '\'': nav += "&#39;"; break;
        default: nav += c; break;
      }
    }
    nav += "</div>";
    nav += "<button type=\"button\" class=\"menu-item\" id=\"theme-toggle-icon\" onclick=\"(function(){var t=document.documentElement.dataset.theme||'light';var n=(t==='dark')?'light':'dark';if(window.hw&&window.hw.applyTheme){window.hw.applyTheme(n);window.hw.saveThemePref(n)}else{document.documentElement.dataset.theme=n}})()\" style=\"padding:0.4rem 0.8rem;min-width:auto;font-size:1.2rem;\">"; nav += (initialTheme && strcmp(initialTheme, "dark") == 0) ? "\U0001F319" : "\u2600\uFE0F"; nav += "</button>";
    nav += "<a href=\"/logout\" class=\"logout-btn\">Logout</a>";
  }
  nav += "</div>";
  nav += "</div>";
  return nav;
}

// ============================================================================
// HTTP Streaming Helpers
// ============================================================================

esp_err_t streamChunkC(httpd_req_t* req, const char* s) {
  if (!req || !s) return ESP_FAIL;
  size_t len = strlen(s);
  esp_err_t ret = httpd_resp_send_chunk(req, s, len);
  if (ret != ESP_OK) {
    WARN_WEBF("Failed to send chunk of %d bytes, error: %d", len, ret);
  }
  return ret;
}

void streamChunk(httpd_req_t* req, const String& str) {
  httpd_resp_send_chunk(req, str.c_str(), str.length());
}

void streamChunk(httpd_req_t* req, const char* str) {
  httpd_resp_send_chunk(req, str, strlen(str));
}

const char* resolveUserThemePref(const String& username) {
  if (!username.length()) return "light";
  uint32_t uid = 0;
  if (!getUserIdByUsername(username, uid) || uid == 0) return "light";
  PSRAM_JSON_DOC(settings);
  if (!loadUserSettings(uid, settings)) return "light";
  const char* t = settings["theme"] | "light";
  if (!t) return "light";
  if (strcmp(t, "dark") == 0) return "dark";
  if (strcmp(t, "system") == 0) return "system";
  return "light";
}

void streamHtmlEscaped(httpd_req_t* req, const char* buf, size_t len) {
  (void)streamHtmlEscapedChecked(req, buf, len);
}

esp_err_t streamHtmlEscapedChecked(httpd_req_t* req, const char* buf, size_t len) {
  if (!req || !buf) return ESP_ERR_INVALID_ARG;
  // Copy whole runs of safe bytes rather than one byte at a time, and hand a
  // run longer than the staging buffer straight to the socket. Each chunk
  // costs three httpd_send_all calls (length, body, CRLF) — a TLS record each
  // over HTTPS — so text with nothing to escape must stay one chunk per call,
  // as it was before this viewer existed. Escape-dense input (pretty-printed
  // JSON) still batches through `out` instead of emitting a chunk per entity.
  // Keep `out` small: it lands on the httpd task stack, which is 11 KB.
  // After the first failed send nothing more is written: each further chunk to
  // a client that stopped reading would cost another send timeout.
  char out[512];
  size_t o = 0;
  esp_err_t err = ESP_OK;

  auto flush = [&]() {
    if (o && err == ESP_OK) err = httpd_resp_send_chunk(req, out, o);
    o = 0;
  };
  auto put = [&](const char* src, size_t n) {
    if (err != ESP_OK) return;
    if (n >= sizeof(out)) {  // too big to be worth staging — send it as-is
      flush();
      if (err == ESP_OK) err = httpd_resp_send_chunk(req, src, n);
      return;
    }
    if (o + n > sizeof(out)) flush();
    if (err != ESP_OK) return;
    memcpy(out + o, src, n);
    o += n;
  };

  size_t run = 0;  // start of the current run of bytes needing no escape
  for (size_t i = 0; i < len && err == ESP_OK; i++) {
    const char* rep;
    switch (buf[i]) {
      case '&': rep = "&amp;"; break;
      case '<': rep = "&lt;"; break;
      case '>': rep = "&gt;"; break;
      case '"': rep = "&quot;"; break;  // safe inside double-quoted attributes
      case '\'': rep = "&#39;"; break;  // safe inside single-quoted attributes
      default: continue;                // extend the run
    }
    if (i > run) put(buf + run, i - run);
    put(rep, strlen(rep));
    run = i + 1;
  }
  if (len > run) put(buf + run, len - run);
  flush();
  return err;
}

void streamBeginHtml(httpd_req_t* req,
                     const char* title,
                     bool isPublic,
                     const String& username,
                     const String& activePage) {
  if (!req) return;
  httpd_resp_set_type(req, "text/html");
  // httpd keeps the pointers until the send: literals only. same-origin, not
  // no-referrer: a no-referrer POST carries Origin: null.
  httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
  httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  httpd_resp_set_hdr(req, "Referrer-Policy", "same-origin");
  // No includeSubDomains or preload: other hosts under the device's name may be plain HTTP.
  // One day: a long max-age would lock browsers out after 'httpsenabled 0'.
  if (gServerIsHttps) httpd_resp_set_hdr(req, "Strict-Transport-Security", "max-age=86400");

  // "system" can't be resolved without the client's OS setting, so paint light
  // and let hw.initTheme() (streamed below) correct it once the page loads.
  const char* initialTheme = "light";
  if (!isPublic && username.length()) {
    if (strcmp(resolveUserThemePref(username), "dark") == 0) initialTheme = "dark";
  }

  // Basic head start
  streamChunkC(req, "<!DOCTYPE html>\n<html data-theme=\"");
  streamChunkC(req, initialTheme);
  streamChunkC(req, "\"><head><meta charset=\"utf-8\">");
  streamChunkC(req, "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">");
  {
    char tb[160];
    const char* t = (title && title[0]) ? title : "HardwareOne";
    snprintf(tb, sizeof(tb), "<title>%s</title>", t);
    streamChunkC(req, tb);
  }

  // Stream CSS directly - no String allocation
  streamChunkC(req, "<style>");
  streamCommonCss(req);
  streamChunkC(req, "</style>");

  // Add inline background style to prevent flash of unstyled content (FOUC)
  // The CSS variables may not be parsed immediately, so we set the background directly
  if (isPublic) {
    streamChunkC(req, "</head><body class=\"public\" style=\"background:linear-gradient(135deg,#667eea 0%,#764ba2 100%)\">");
  } else {
    if (strcmp(initialTheme, "dark") == 0) {
      streamChunkC(req, "</head><body class=\"auth\" style=\"background:linear-gradient(135deg,#07070b 0%,#151520 100%)\">");
    } else {
      streamChunkC(req, "</head><body class=\"auth\" style=\"background:linear-gradient(135deg,#667eea 0%,#764ba2 100%)\">");
    }
  }

  // Navigation
#ifdef ARDUINO
  if (isPublic) {
    String nav = generatePublicNavigation();
    if (nav.length()) httpd_resp_send_chunk(req, nav.c_str(), nav.length());
  } else {
    String nav = generateNavigation(activePage, username, initialTheme);
    if (nav.length()) httpd_resp_send_chunk(req, nav.c_str(), nav.length());
  }
#endif

  // Web console debug gate — suppress console.log/warn/debug unless setting is on.
  // console.error always preserved. Originals saved so DevTools can call __restoreConsole().
  if (!gSettings.webConsoleDebug) {
    streamChunkC(req,
      "<script>(function(c){"
      "var L=c.log,W=c.warn,D=c.debug;"
      "c.log=c.warn=c.debug=function(){};"
      "window.__restoreConsole=function(){c.log=L;c.warn=W;c.debug=D;L('Console restored')}"
      "})(console)</script>");
  }

  // Shared lightweight client helpers (available as window.hw)
  if (!isPublic) {
    // Role snapshot for every authenticated page (mirrors /api/settings user.*).
    // Pages use hw.isGuest() / [data-guest-hide] instead of re-fetching settings.
    {
      const bool isAdm = username.length() > 0 && isAdminUser(username);
      const bool isGst = username.length() > 0 && isGuestUser(username);
      const int rank = username.length() > 0 ? userAccountRank(username) : kRoleRankUser;
      String s = "<script>window.__hwRoleRank={guest:";
      s += kRoleRankGuest;
      s += ",user:";
      s += kRoleRankUser;
      s += ",admin:";
      s += kRoleRankAdmin;
      s += ",superadmin:";
      s += kRoleRankSuperAdmin;
      s += "};window.__hwRank=";
      s += rank;
      s += ";window.__hwUser={username:";
      // JS string escape for username; '<' as a unicode escape so "</script>"
      // cannot close the tag, control characters dropped.
      s += "\"";
      for (size_t i = 0; i < username.length(); ++i) {
        char c = username[i];
        if ((unsigned char)c < 0x20 || c == 0x7f) continue;
        if (c == '<') { s += "\\u003c"; continue; }
        if (c == '"' || c == '\\') s += '\\';
        s += c;
      }
      s += "\",isAdmin:";
      s += isAdm ? "true" : "false";
      s += ",isGuest:";
      s += isGst ? "true" : "false";
      s += ",roleRank:";
      s += rank;
      s += "};</script>";
      httpd_resp_send_chunk(req, s.c_str(), s.length());
    }
    streamChunkC(req,
      // Owner rule (2026-11-21): a guest sees every control; pressing one that
      // changes the device answers with the refusal popup (hw._cliRefusal), so
      // [data-guest-hide] only marks those controls and hides nothing.
      "<style>.guest-view .guest-banner{display:block!important}</style>");
    streamChunkC(req, "<script>(function(w){'use strict';var hw=w.hw||(w.hw={});function sysTheme(){try{return (w.matchMedia&&w.matchMedia('(prefers-color-scheme: dark)').matches)?'dark':'light'}catch(_){return 'light'}}function dbg(){try{return !!(w.localStorage&&w.localStorage.getItem('hwDebugTheme')==='1')}catch(_){return false}}function log(){try{if(dbg())console.log.apply(console,arguments)}catch(_){}}hw.updateThemeIcon=function(){var btn=document.getElementById('theme-toggle-icon');if(btn){var t=document.documentElement.dataset.theme||'light';btn.textContent=(t==='dark')?'🌙':'☀️'}};hw.applyTheme=function(pref){var v=(pref==='system'||!pref)?sysTheme():pref;document.documentElement.dataset.theme=v;hw._themePref=pref||'light';if(document.body){document.body.style.background=(v==='dark')?'linear-gradient(135deg,#07070b 0%,#151520 100%)':'linear-gradient(135deg,#667eea 0%,#764ba2 100%)'}hw.updateThemeIcon();log('[theme] apply pref=',pref,'->',v)};hw.loadThemePref=function(){log('[theme] load pref from /api/user/settings');return (hw.fetchJSON?hw.fetchJSON('/api/user/settings') : fetch('/api/user/settings',{credentials:'include',cache:'no-store',headers:{'Accept':'application/json'}}).then(function(r){return r.json()})).then(function(d){var pref=(d&&d.settings&&d.settings.theme)?d.settings.theme:'light';log('[theme] loaded',pref,'raw=',d);return pref}).catch(function(e){log('[theme] load failed',e);return 'light'})};hw.saveThemePref=function(pref){var body={theme:pref};log('[theme] save',body);return (hw.postJSON?hw.postJSON('/api/user/settings',body) : fetch('/api/user/settings',{method:'POST',credentials:'include',headers:{'Content-Type':'application/json','Accept':'application/json'},body:JSON.stringify(body)}).then(function(r){return r.json()})).then(function(d){log('[theme] save resp',d);return d}).catch(function(e){log('[theme] save failed',e);return null})};hw.initTheme=function(){var initial=document.documentElement.dataset.theme||'light';document.documentElement.dataset.theme=initial;log('[theme] init initial=',initial);hw.loadThemePref().then(function(pref){hw.applyTheme(pref)});try{var mq=w.matchMedia('(prefers-color-scheme: dark)');if(mq&&mq.addEventListener){mq.addEventListener('change',function(){if(hw._themePref==='system')hw.applyTheme('system')})}}catch(_){}};hw.cycleTheme=function(){var cur=hw._themePref||'light';var next=(cur==='light')?'dark':((cur==='dark')?'system':'light');hw.applyTheme(next);hw.saveThemePref(next)};hw.isGuest=function(){return !!(w.__hwUser&&w.__hwUser.isGuest)};hw.isAdmin=function(){return !!(w.__hwUser&&w.__hwUser.isAdmin)};hw.applyGuestViewOnly=function(){if(!hw.isGuest())return;try{document.documentElement.classList.add('guest-view');var ban=document.getElementById('hw-guest-banner');if(ban)ban.style.display='block'}catch(_){}};try{hw.initTheme();}catch(_){}})(window);</script>");
    streamChunkC(req,
      "<div id=\"hw-guest-banner\" class=\"guest-banner\" style=\"display:none;margin:0.75rem 1rem 0;padding:0.6rem 0.9rem;"
      "background:rgba(113,128,150,0.15);border:1px solid var(--border);border-radius:6px;color:var(--panel-fg);font-size:0.9rem\">"
      "View-only guest session — you can look at every page; a control that changes the device answers with a refusal."
      "</div>");
    streamChunkC(req,
      "<script>document.addEventListener('DOMContentLoaded',function(){"
      "try{if(window.hw&&hw.applyGuestViewOnly)hw.applyGuestViewOnly()}catch(_){}"
      "});</script>");
  }
    streamChunkC(req, "<script>(function(w){'use strict';var hw=w.hw||(w.hw={});hw.qs=function(s,c){return (c||document).querySelector(s)};hw.qsa=function(s,c){return (c||document).querySelectorAll(s)};hw.on=function(e,v,f){if(e)e.addEventListener(v,f)};hw.$=function(x){return typeof x==='string'?document.getElementById(x):x};hw.setText=function(x,t){var el=hw.$(x);if(el)el.textContent=t};hw.setHTML=function(x,h){var el=hw.$(x);if(el)el.innerHTML=h};hw.show=function(x){var el=hw.$(x);if(el)el.style.display=''};hw.hide=function(x){var el=hw.$(x);if(el)el.style.display='none'};hw.toggle=function(x,sh){(sh?hw.show:hw.hide)(x)};hw._auth401=function(r){if(r.status!==401)return r;return r.json().then(function(d){if(d&&d.error==='auth_required'&&d.reload){w.location.href='/login'}throw new Error('auth_required')}).catch(function(){w.location.href='/login';throw new Error('auth_required')})};hw.esc=function(s){return String(s==null?'':s).replace(/[&<>\"']/g,function(c){return c==='&'?'&amp;':c==='<'?'&lt;':c==='>'?'&gt;':c==='\"'?'&quot;':'&#39;'})};hw._httpError=function(r){return Promise.resolve().then(function(){return r.text()}).catch(function(){return ''}).then(function(t){var s=String(t||'').trim(),m=s;if(s){var d=null;try{d=JSON.parse(s)}catch(_){}if(d&&typeof d==='object'){var v=(d.error!=null&&d.error!=='')?d.error:d.message;m=(v==null)?'':String(v)}}m=m.trim().replace(/^Error:\\s*/,'');var e=new Error(m||('HTTP '+r.status));e.status=r.status;e.reply=t;throw e})};hw.fetchJSON=function(u,o){o=o||{};if(!o.credentials)o.credentials='include';if(!o.cache)o.cache='no-store';if(!o.headers)o.headers={};o.headers['Accept']='application/json';return fetch(u,o).then(hw._auth401).then(hw._cliRefusal(u,o)).then(function(r){if(!r.ok)return hw._httpError(r);return r.json()})};hw.postJSON=function(u,b,o){o=o||{};o.method='POST';o.headers=Object.assign({'Content-Type':'application/json'},o.headers||{});o.body=JSON.stringify(b||{});return hw.fetchJSON(u,o)};hw.cliFailed=function(t){return /^(?:Error|ERROR|Usage:|Unknown command:)/.test(String(t||'').trim())};hw._shownErr={};hw.showCliError=function(t){var m=String(t||'').trim().replace(/^Error:\\s*/,'');if(!m||m==='auth_required')return;var n=Date.now(),last=hw._shownErr[m];if(last&&n-last<8000){var tw=document.getElementById('hw-toast-wrap');if(!tw||[].some.call(tw.children,function(c){return !c.classList.contains('out')&&String(c.textContent).indexOf(m)>=0}))return}hw._shownErr[m]=n;var dd=document.getElementById('hw-dlg'),dm=document.getElementById('hw-dlg-msg');if(dd&&dm&&dd.style.display!=='none'&&String(dm.textContent).indexOf(m)>=0)return;if(typeof hw.notify==='function')hw.notify('error',m,8000);else if(typeof w.hwAlert==='function')w.hwAlert(m);else w.alert(m)};hw._recentErr=function(t){t=String(t||'');var n=Date.now();for(var k in hw._shownErr){if(n-hw._shownErr[k]<8000&&t.indexOf(k)>=0)return true}return false};hw.showCliReply=function(t){if(hw.cliFailed(t))hw.showCliError(t);return t};hw._cliUrl=function(u){return /^\\/api\\/(?:bond\\/)?cli(?:\\?|$)/.test(String(u||''))};hw._refusalText=function(t){var s=String(t||'').trim();if(s.charAt(0)==='{'){try{var d=JSON.parse(s);var v=d&&(d.error||d.message);if(v)return String(v)}catch(_){}}return s};hw._cliRefusal=function(u,o){return function(r){if(r&&r.status===403&&!(o&&o.hwQuietRefusal)){var cli=hw._cliUrl(u),m=String((o&&o.method)||'GET').toUpperCase();if(cli||(m!=='GET'&&m!=='HEAD')){try{r.clone().text().then(function(t){if(!cli){var d=null;try{d=JSON.parse(t)}catch(_){}if(!d||d.code!=='guest_forbidden')return}hw.showCliError(hw._refusalText(t))}).catch(function(){})}catch(_){}}}return r}};hw.postForm=function(u,form,o){o=o||{};o.method='POST';o.headers=Object.assign({'Content-Type':'application/x-www-form-urlencoded'},o.headers||{});var b=[];for(var k in (form||{})){if(Object.prototype.hasOwnProperty.call(form,k)){b.push(encodeURIComponent(k)+'='+encodeURIComponent(form[k]))}};o.body=b.join('&');if(!o.credentials)o.credentials='include';if(!o.cache)o.cache='no-store';return fetch(u,o).then(hw._auth401).then(hw._cliRefusal(u,o))};hw.fetchText=function(u,o){o=o||{};if(!o.credentials)o.credentials='include';if(!o.cache)o.cache='no-store';return fetch(u,o).then(hw._auth401).then(function(r){if(!r.ok)return hw._httpError(r);return r.text()})};hw.postFormText=function(u,form,o){return hw.postForm(u,form,o).then(function(r){if(!r.ok)return hw._httpError(r);return r.text()})};hw.cliConfirm=function(cliCmd,userPrompt,opts){opts=opts||{};var url=(opts.target==='bond')?'/api/bond/cli/batch':'/api/cli/batch';var ask=(typeof w.hwConfirm==='function')?w.hwConfirm(userPrompt):Promise.resolve(w.confirm(userPrompt));return ask.then(function(ok){if(!ok)return {cancelled:true,ok:false,pending:false,result:''};return hw.postJSON(url,{commands:[cliCmd,'yes'],interactive:true}).then(function(data){var rs=(data&&data.results)||[];var fl=(data&&Array.isArray(data.failed))?data.failed:null;var first=rs[0]||'';var bad=/^(?:Error|ERROR|Usage:|Unknown command:)/;var firstBad=bad.test(first)||(fl&&fl.indexOf(0)>=0);if(!data||firstBad)return {cancelled:false,ok:false,pending:false,result:first||(data&&data.error)||'Error: no response'};if(data.ok===false)return {cancelled:false,ok:false,pending:false,result:rs[1]||data.error||first||'Error: no response'};var result=rs[1]||'';var pending=/^Pending(?:\\s|:|$)/i.test(result);var failed=!result||(fl?fl.indexOf(1)>=0:(bad.test(result)||/^(?:Failed|Cancelled|\\[ERROR\\])(?:\\s|:|$)/i.test(result)));return {cancelled:false,ok:!failed,pending:pending,result:result};});});};try{console.log('[HW] helpers ready');}catch(_){} })(window);</script>");
    // One authoritative event-kind vocabulary for every page. Loading stays
    // lazy: pages that never expose an event picker do not spend an HTTP
    // request or hold a second copy of the catalog in their streamed HTML.
    streamChunkC(req, R"HW_EVENT_KINDS(<script>
(function(w){
  'use strict';
  var hw=w.hw||(w.hw={});
  var cachedFamilies=null;
  var pendingFamilies=null;

  function validateFamilies(data){
    if(!data||!Array.isArray(data.families)){
      throw new Error('no event-kind families in response');
    }
    var seen=Object.create(null);
    var seenFamilies=Object.create(null);
    var families=[];
    var total=0;
    for(var i=0;i<data.families.length;i++){
      var family=data.families[i];
      if(!family||typeof family.n!=='string'||!family.n||
         seenFamilies[family.n]||!Array.isArray(family.k)||!family.k.length){
        throw new Error('invalid event-kind family');
      }
      seenFamilies[family.n]=true;
      var kinds=[];
      for(var j=0;j<family.k.length;j++){
        var kind=family.k[j];
        if(typeof kind!=='string'||!/^[a-z0-9_]+$/.test(kind)||
           /^(?:boot|none|set|patch|all|list)$/.test(kind)||seen[kind]){
          throw new Error('invalid or duplicate event kind');
        }
        seen[kind]=true;
        kinds.push(kind);
        total++;
      }
      families.push({n:family.n,k:kinds});
    }
    if(!total) throw new Error('event-kind catalog is empty');
    return families;
  }

  hw.getEventKindFamilies=function(){
    if(cachedFamilies) return Promise.resolve(cachedFamilies);
    if(pendingFamilies) return pendingFamilies;
    pendingFamilies=hw.fetchJSON('/api/events/kinds').then(function(data){
      return validateFamilies(data);
    }).then(function(families){
      cachedFamilies=families;
      pendingFamilies=null;
      return cachedFamilies;
    },function(error){
      pendingFamilies=null;
      throw error;
    });
    return pendingFamilies;
  };

  hw.eventKindDisplayName=function(kind){
    var acronyms={
      ai:'AI',api:'API',ble:'BLE',db:'DB',ei:'EI',espnow:'ESP-NOW',
      fm:'FM',fs:'FS',g2:'G2',gps:'GPS',http:'HTTP',imu:'IMU',
      ip:'IP',llm:'LLM',mqtt:'MQTT',ntp:'NTP',ota:'OTA',r1:'R1',
      rds:'RDS',rtc:'RTC',rx:'RX',sd:'SD',tls:'TLS',tof:'ToF',
      usb:'USB',wifi:'WiFi'
    };
    var parts=String(kind||'').split('_');
    for(var i=0;i<parts.length;i++) parts[i]=acronyms[parts[i]]||parts[i];
    var label=parts.join(' ');
    if(label&&!acronyms[String(kind||'').split('_')[0]]){
      label=label.charAt(0).toUpperCase()+label.slice(1);
    }
    return label;
  };

  function replaceWithOption(select,value,label,disabled){
    while(select.firstChild) select.removeChild(select.firstChild);
    var option=document.createElement('option');
    option.value=value;
    option.textContent=label;
    option.disabled=!!disabled;
    option.selected=true;
    select.appendChild(option);
  }

  function dispatchSelectChange(select){
    try{
      select.dispatchEvent(new Event('change',{bubbles:true}));
    }catch(_){
      try{
        var event=document.createEvent('Event');
        event.initEvent('change',true,false);
        select.dispatchEvent(event);
      }catch(__){}
    }
  }

  hw.fillEventKindSelect=function(target,options){
    var select=hw.$(target);
    if(!select) return Promise.reject(new Error('event-kind select not found'));
    options=options||{};
    var hasSelected=Object.prototype.hasOwnProperty.call(options,'selected');
    var desired=hasSelected?String(options.selected||''):String(select.value||select.__hwEventKindSelected||'');
    select.__hwEventKindSelected=desired;
    var loadId=(select.__hwEventKindLoadId||0)+1;
    select.__hwEventKindLoadId=loadId;
    select.disabled=true;
    replaceWithOption(select,'','Loading event kinds...',true);

    return hw.getEventKindFamilies().then(function(families){
      if(select.__hwEventKindLoadId!==loadId) return families;
      while(select.firstChild) select.removeChild(select.firstChild);
      var found=false;
      for(var i=0;i<families.length;i++){
        var family=families[i];
        if(!family.k.length) continue;
        var group=document.createElement('optgroup');
        group.label=family.n;
        for(var j=0;j<family.k.length;j++){
          var kind=family.k[j];
          var option=document.createElement('option');
          option.value=kind;
          option.textContent=hw.eventKindDisplayName(kind)+' ('+kind+')';
          if(kind===desired){option.selected=true;found=true;}
          group.appendChild(option);
        }
        select.appendChild(group);
      }
      if(desired&&!found){
        var unavailable=document.createElement('optgroup');
        unavailable.label='Unavailable';
        var stored=document.createElement('option');
        stored.value=desired;
        stored.textContent='Unavailable event ('+desired+')';
        stored.disabled=true;
        stored.selected=true;
        unavailable.appendChild(stored);
        select.appendChild(unavailable);
      }
      select.disabled=false;
      select.title='';
      select.__hwEventKindSelected=select.value;
      dispatchSelectChange(select);
      return families;
    }).catch(function(error){
      if(select.__hwEventKindLoadId===loadId){
        var message=(error&&error.message)?error.message:'unknown error';
        if(desired){
          replaceWithOption(select,desired,'Stored event ('+desired+') - catalog unavailable',false);
        }else{
          replaceWithOption(select,'','Event kinds unavailable',true);
        }
        select.disabled=true;
        select.title='Unable to load event kinds: '+message;
        dispatchSelectChange(select);
      }
      throw error;
    });
  };
})(window);
</script>)HW_EVENT_KINDS");
  // Shared Expand/Collapse pane toggle. Global on purpose: pages invoke it
  // from inline onclick attributes. Was pasted verbatim into ESP-NOW,
  // Settings and Logging before it moved here.
  streamChunkC(req, "<script>window.togglePane=function(paneId,btnId){var p=hw.$(paneId);var b=hw.$(btnId);if(!p||!b){console.warn('[togglePane] Element not found:',paneId,btnId);return;}var isHidden=(p.style.display==='none'||!p.style.display);p.style.display=isHidden?'block':'none';b.textContent=isHidden?'Collapse':'Expand';};</script>");
  // Grow-to-content fallback for .input-fit fields on engines without CSS
  // field-sizing. Event delegation, so fields added after load still work.
  streamChunkC(req, "<script>(function(){"
    "if(window.CSS&&CSS.supports&&CSS.supports('field-sizing','content'))return;"
    "function fit(el){"
      "if(!el||!el.classList||!el.classList.contains('input-fit'))return;"
      "var min=el.classList.contains('input-l')?36:(el.classList.contains('input-m')?18:9);"
      "var len;"
      "if(el.tagName==='SELECT'){var o=el.options[el.selectedIndex];len=(o?o.text.length:0)+6}"
      "else{len=String(el.value||el.placeholder||'').length+(el.type==='number'?5:3)}"
      "el.style.width=Math.max(min,len)+'ch';"
    "}"
    "function all(){var n=document.querySelectorAll('.input-fit');for(var i=0;i<n.length;i++)fit(n[i])}"
    "document.addEventListener('input',function(e){fit(e.target)});"
    "document.addEventListener('change',function(e){fit(e.target)});"
    "if(document.readyState!=='loading')all();"
    "else document.addEventListener('DOMContentLoaded',all);"
    "setTimeout(all,600);"
  "})();</script>");
  streamChunkC(req, "<script>(function(w){var hw=w.hw||(w.hw={});hw.pollJSON=function(u,ms,cb){try{cb=cb||function(){};ms=ms||1000;var h=setInterval(function(){hw.fetchJSON(u).then(cb).catch(function(e){if(e&&e.message==='auth_required'){clearInterval(h)}})},ms);return function(){clearInterval(h)};}catch(_){return function(){}}};try{console.log('[HW] page=\"");
  streamChunkC(req, activePage.c_str());
  streamChunkC(req, "\"');}catch(_){}})(window);</script>");

  // Global themed dialog system (hwAlert / hwConfirm / hwPrompt + window.alert override)
  if (!isPublic) {
    streamCommonDialogs(req);
  }

  // Shared notification toast system (CSS + container + JS)
  if (!isPublic) {
    // Toast CSS - minimal, matches OLED ribbon feel (slides from top-right)
    streamChunkC(req,
      "<style>"
      "#hw-toast-wrap{position:fixed;top:60px;right:12px;z-index:9999;display:flex;flex-direction:column;gap:8px;pointer-events:none;max-width:calc(100vw - 24px)}"
      ".hw-toast{pointer-events:auto;display:flex;align-items:center;gap:8px;padding:10px 16px;border-radius:8px;"
      "background:rgba(30,30,40,0.92);color:#fff;font:600 13px/1.3 -apple-system,sans-serif;"
      "box-shadow:0 4px 12px rgba(0,0,0,0.3);backdrop-filter:blur(8px);"
      "animation:hwToastIn .3s ease-out;max-width:480px;overflow-x:auto;white-space:nowrap}"
      ".hw-toast.out{animation:hwToastOut .25s ease-in forwards}"
      // An error (a refusal names its reason in a full sentence) wraps rather
      // than scrolling sideways, so a phone shows the whole reason.
      ".hw-toast.hw-toast-err,.hw-toast-err .hw-toast-msg{white-space:normal;overflow-wrap:anywhere}"
      ".hw-toast-icon{flex-shrink:0;width:18px;text-align:center;font-size:14px}"
      ".hw-toast-msg{overflow-x:auto;white-space:nowrap;scrollbar-width:thin;scrollbar-color:rgba(255,255,255,0.3) transparent}"
      ".hw-toast-msg::-webkit-scrollbar{height:4px}"
      ".hw-toast-msg::-webkit-scrollbar-thumb{background:rgba(255,255,255,0.3);border-radius:2px}"
      "@keyframes hwToastIn{from{opacity:0;transform:translateY(-12px)}to{opacity:1;transform:translateY(0)}}"
      "@keyframes hwToastOut{to{opacity:0;transform:translateY(-12px)}}"
      "[data-theme=dark] .hw-toast{background:rgba(255,255,255,0.12);border:1px solid rgba(255,255,255,0.15)}"
      "</style>");

    // Toast container
    streamChunkC(req, "<div id=\"hw-toast-wrap\"></div>");

    // Toast JS - hw.notify(level, msg, durationMs) + SSE auto-listener
    streamChunkC(req,
      "<script>(function(w){'use strict';"
      "var hw=w.hw||(w.hw={});"
      "var icons={success:'\\u2714',error:'\\u2716',warning:'\\u26A0',info:'\\u2139'};"
      "var wrap=null;"
      "hw.notify=function(level,msg,ms){"
        "if(!wrap)wrap=document.getElementById('hw-toast-wrap');"
        "if(!wrap)return;"
        "ms=ms||4000;"
        "var el=document.createElement('div');"
        "el.className=level==='error'?'hw-toast hw-toast-err':'hw-toast';"
        "var ic=icons[level]||icons.info;"
        "el.innerHTML='<span class=\"hw-toast-icon\">'+ic+'</span><span class=\"hw-toast-msg\">'+hw._esc(msg)+'</span>';"
        "wrap.appendChild(el);"
        "var t=setTimeout(function(){el.classList.add('out');setTimeout(function(){if(el.parentNode)el.parentNode.removeChild(el)},300)},ms);"
        "el.onclick=function(){clearTimeout(t);el.classList.add('out');setTimeout(function(){if(el.parentNode)el.parentNode.removeChild(el)},300)};"
        "if(wrap.children.length>5){var old=wrap.children[0];if(old&&old.parentNode)old.parentNode.removeChild(old)}"
      "};"
      "hw._esc=function(s){var d=document.createElement('div');d.textContent=s;return d.innerHTML};"
      // SSE auto-connect for notifications (optional transport - page works without it)
      // Reuses window.__es if Dashboard already created one; otherwise creates and stores it
      "function sseNotify(){"
        "if(!w.EventSource)return;"
        "try{"
          "var es=w.__es;"
          "if(!es||es.readyState===2){"
            "es=new EventSource('/api/events',{withCredentials:true});"
            "w.__es=es;"
            // The server ends every event response, which fires 'error' while the
            // browser reconnects by itself (readyState 0) and keeps the listeners.
            // Only a closed stream (2) is replaced here.
            "es.onerror=function(){if(es.readyState===2){w.__es=null;setTimeout(sseNotify,10000)}}"
          "}"
          "es.addEventListener('notification',function(e){"
            "try{var d=JSON.parse(e.data);hw.notify(d.level||'info',d.msg||'',d.ms||4000)}catch(_){}"
          "})"
        "}catch(_){}"
      "}"
      "if(document.readyState==='loading'){document.addEventListener('DOMContentLoaded',sseNotify)}else{sseNotify()}"
      "})(window);</script>");
  }

  // Open content container
  streamChunkC(req, "<div class=\"content\">");
}

void streamEndHtml(httpd_req_t* req) {
  if (!req) return;
  streamChunkC(req, "</div></body></html>");
  httpd_resp_send_chunk(req, nullptr, 0);  // End chunked response
}

#endif // ENABLE_HTTP_SERVER
