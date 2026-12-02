// =============================================================================
// Capture at-rest sealing — implementation. See System_CaptureCrypto.h for the
// format and docs/HEALTH_AT_REST_ENCRYPTION_PLAN.md for the design/consumers.
// =============================================================================

#include "System_CaptureCrypto.h"

#include "System_Debug.h"
#include "System_MemUtil.h"   // ps_alloc — scratch lives in PSRAM, key does NOT
#include "System_NvsSchema.h"      // the namespace's schema key: a newer one is not written
#include "System_SealedLogCore.h"  // the mark line's format and how it is judged

#include <esp_attr.h>  // EXT_RAM_BSS_ATTR
#include <sodium.h>
#include <mbedtls/base64.h>
#include <nvs.h>
#include <limits.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "System_Events.h"   // systemEventPost — SYSEVT_SECRET_DECRYPT_FAILED

namespace {

constexpr const char* kNvsNamespace = "hw1cap";
constexpr const char* kNvsKeyName   = "k1";
// The additional data of a row: this tag, '|', and the class of the file the
// row belongs to (sealedlog::classOf: syslog, bootdebug, capture, stt|u<id>,
// or the exact path). A row read at a path of another class does not open.
constexpr char  kAadTag[]     = "HW1ENC1|";
constexpr size_t kAadTagLen   = sizeof(kAadTag) - 1;
constexpr size_t kAadCap      = kAadTagLen + sealedlog::kClassMax;
constexpr size_t kNonceLen    = 12;
constexpr size_t kTagLen      = 16;
constexpr size_t kPrefixLen   = sizeof(CAPCRYPT_ROW_PREFIX) - 1;  // "ENC1:"
constexpr size_t kMagicPfxLen = sizeof(CAPCRYPT_MAGIC_PREFIX) - 1;
// nonce || ct || tag for a max-size row
constexpr size_t kBinCap      = kNonceLen + CAPCRYPT_MAX_ROW + kTagLen + 4;

// The key lives in internal DRAM (static BSS) — never PSRAM, which is
// electrically probeable on this hardware.
uint8_t sKey[32];
bool    sKeyLoaded = false;

// PSRAM scratch: [0..kBinCap) binary stage, then a plaintext stage, then the
// additional data of the row being sealed or opened. Plaintext ROWS already
// transit PSRAM today (the row builders in System_SensorLogging are
// ps_alloc'd), so scratch placement adds no new exposure. Nothing of a seal
// or an open is a large local: these run on the log task's 6 KB stack.
char*  sScratch = nullptr;
char*  binScratch()   { return sScratch; }
char*  plainScratch() { return sScratch + kBinCap; }
constexpr size_t kPlainCap   = CAPCRYPT_MAX_ROW + 1;
char*  aadScratch()   { return sScratch + kBinCap + kPlainCap; }
constexpr size_t kScratchCap = kBinCap + kPlainCap + kAadCap;
size_t sAadLen = 0;  // of what aadScratch() holds; written under the mutex

SemaphoreHandle_t mx() {
  // Function-local static: thread-safe init without a boot-order hook.
  static SemaphoreHandle_t m = xSemaphoreCreateMutex();
  return m;
}

struct ScratchGuard {
  ScratchGuard()  { xSemaphoreTake(mx(), portMAX_DELAY); }
  ~ScratchGuard() { xSemaphoreGive(mx()); }
};

bool ensureScratchLocked() {
  if (!sScratch) {
    sScratch = (char*)ps_alloc(kScratchCap, AllocPref::PreferPsram, "capcrypt.scratch");
  }
  return sScratch != nullptr;
}

// Puts the additional data for rows of the file at `path` (a normalized path)
// into aadScratch(). Caller holds the mutex. False when the path has no class
// or the scratch is missing: nothing is sealed or opened then.
bool setAadLocked(const char* path) {
  sAadLen = 0;
  if (!ensureScratchLocked()) return false;
  memcpy(aadScratch(), kAadTag, kAadTagLen);
  if (!sealedlog::classOf(path, aadScratch() + kAadTagLen, sealedlog::kClassMax)) return false;
  sAadLen = kAadTagLen + strlen(aadScratch() + kAadTagLen);
  return true;
}

// Open one sealed line into plainScratch(), with the additional data
// setAadLocked() put in place. Caller holds the mutex and has verified the key
// is resident. Returns plaintext length or -1.
int openLineLocked(const char* line, size_t lineLen) {
  if (sAadLen == 0) return -1;
  if (lineLen <= kPrefixLen) return -1;
  if (strncmp(line, CAPCRYPT_ROW_PREFIX, kPrefixLen) != 0) return -1;
  if (!ensureScratchLocked()) return -1;
  size_t binLen = 0;
  if (mbedtls_base64_decode((unsigned char*)binScratch(), kBinCap, &binLen,
                            (const unsigned char*)(line + kPrefixLen),
                            lineLen - kPrefixLen) != 0) return -1;
  if (binLen < kNonceLen + kTagLen) return -1;
  const size_t ctLen = binLen - kNonceLen - kTagLen;
  if (ctLen + 1 > kPlainCap) return -1;
  const unsigned char* nonce = (const unsigned char*)binScratch();
  const unsigned char* ct    = nonce + kNonceLen;
  const unsigned char* tag   = ct + ctLen;
  if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(
          (unsigned char*)plainScratch(), nullptr,
          ct, ctLen, tag,
          (const unsigned char*)aadScratch(), sAadLen,
          nonce, sKey) != 0) {
    return -1;  // tag mismatch: a torn tail line, another device's key, or a
                // row that was sealed for a file of another class
  }
  plainScratch()[ctLen] = '\0';
  return (int)ctLen;
}

const char kUndecryptable[] = CAPCRYPT_UNDECRYPTABLE;
const char kUnsealed[] = CAPCRYPT_UNSEALED;

// The notice for marked text another device sealed, or a newer release
// sealed; 0 when the text is not marked, is ours, or names no key id (its
// rows are then tried as before).
size_t foreignMarkNotice(const char* text, size_t length, char* notice, size_t noticeCap) {
  char keyId[sealedlog::kKeyIdHexLength + 1];
  const size_t probe = length < sealedlog::kMarkProbeBytes ? length : sealedlog::kMarkProbeBytes;
  const CaptureMarkOwner owner = captureCryptoMarkOwner(text, probe, keyId);
  if (owner == CaptureMarkOwner::Newer) {
    const size_t n = sizeof(CAPCRYPT_NEWER_NOTICE) - 1;
    if (!notice || noticeCap <= n) return 0;
    memcpy(notice, CAPCRYPT_NEWER_NOTICE, n + 1);
    return n;
  }
  if (owner != CaptureMarkOwner::Other) return 0;
  return captureCryptoForeignNotice(keyId, notice, noticeCap);
}

}  // namespace

bool captureCryptoKeyReady() {
  if (sKeyLoaded) return true;
  // Honest status without minting: does the blob exist?
  nvs_handle_t h;
  if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return false;
  size_t len = 0;
  bool present = (nvs_get_blob(h, kNvsKeyName, nullptr, &len) == ESP_OK &&
                  len == sizeof(sKey));
  nvs_close(h);
  return present;
}

bool captureCryptoEnsureKey() {
  if (sKeyLoaded) return true;
  if (sodium_init() < 0) {
    ERROR_SYSTEMF("[CapCrypt] sodium_init failed");
    return false;
  }
  ScratchGuard lock;
  if (sKeyLoaded) return true;  // raced another caller past the fast path

  nvs_handle_t h;
  size_t len = sizeof(sKey);
  esp_err_t openRc = nvs_open(kNvsNamespace, NVS_READONLY, &h);
  if (openRc != ESP_OK && openRc != ESP_ERR_NVS_NOT_FOUND) {
    // Only a missing namespace means first use. Any other failure (for example
    // ESP_ERR_NO_MEM for the handle) says nothing about whether a key is stored,
    // so minting here could overwrite the real key. Fail closed; callers retry.
    ERROR_SYSTEMF("[CapCrypt] nvs_open(ro) failed: 0x%x - not minting a key", (unsigned)openRc);
    return false;
  }
  if (openRc == ESP_OK) {
    esp_err_t rc = nvs_get_blob(h, kNvsKeyName, sKey, &len);
    if (rc == ESP_OK && len == sizeof(sKey)) {
      nvs_close(h);
      sKeyLoaded = true;
      return true;
    }
    // A blob EXISTS but could not be read as a whole key — wrong length returns
    // ESP_ERR_NVS_INVALID_LENGTH, and a short blob succeeds with len != sizeof.
    // Falling through to the mint below would overwrite the REAL key and strand
    // every capture and health file already sealed with it, unrecoverably. There
    // is no way back from that: the plaintext does not exist anywhere else.
    // Refuse instead, and leave the stored blob untouched so it can be recovered.
    // ESP_ERR_NVS_NOT_FOUND is the genuine first-use case and must still mint.
    if (rc != ESP_ERR_NVS_NOT_FOUND) {
      nvs_close(h);
      ERROR_SYSTEMF("[CapCrypt] stored capture key unreadable (0x%x, len=%u) - refusing to mint "
                    "a replacement; sealed captures would be permanently unreadable",
                    (unsigned)rc, (unsigned)len);
      systemEventPost(SYSEVT_SECRET_DECRYPT_FAILED, "capture_key", "stored blob unreadable");
      sodium_memzero(sKey, sizeof(sKey));
      return false;
    }
    nvs_close(h);
  }

  // First use on this device (or post-NVS-erase): mint + persist. Failing to
  // PERSIST is fatal — a key that exists only in RAM would strand every file
  // sealed with it at the next reboot.
  randombytes_buf(sKey, sizeof(sKey));
  esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &h);
  if (err != ESP_OK) {
    ERROR_SYSTEMF("[CapCrypt] nvs_open(rw) failed: 0x%x", err);
    sodium_memzero(sKey, sizeof(sKey));
    return false;
  }
  // A newer release's namespace is not written (a key it holds was read
  // above). Quiet check: the system log may need this lock to seal its line.
  if (!nvsschema::mayWrite(h, kNvsNamespace, /*report=*/false)) {
    nvs_close(h);
    ERROR_SYSTEMF("[CapCrypt] NVS namespace %s is from a newer firmware: no key is minted there", kNvsNamespace);
    sodium_memzero(sKey, sizeof(sKey));
    return false;
  }
  bool ok = (nvs_set_blob(h, kNvsKeyName, sKey, sizeof(sKey)) == ESP_OK) &&
            (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  if (!ok) {
    ERROR_SYSTEMF("[CapCrypt] key persist failed");
    sodium_memzero(sKey, sizeof(sKey));
    return false;
  }
  DEBUG_SYSTEMF("[CapCrypt] capture key minted and stored");
  sKeyLoaded = true;
  return true;
}

bool captureCryptoPseudonym(const char* domain, const char* value,
                            char* outHex, size_t outCap) {
  if (!domain || !domain[0] || !value || !value[0] || !outHex || outCap < 33)
    return false;
  const size_t domainLen = strlen(domain);
  const size_t valueLen = strlen(value);
  if (domainLen > 64 || valueLen > 128 || !captureCryptoEnsureKey()) return false;

  unsigned char digest[16];
  crypto_generichash_state state;
  if (crypto_generichash_init(&state, sKey, sizeof(sKey), sizeof(digest)) != 0)
    return false;
  // Length-delimit the domain so ("ab", "c") cannot collide structurally
  // with ("a", "bc") before the keyed hash is applied.
  const uint8_t domainSize = static_cast<uint8_t>(domainLen);
  if (crypto_generichash_update(&state, &domainSize, sizeof(domainSize)) != 0 ||
      crypto_generichash_update(
          &state, reinterpret_cast<const unsigned char*>(domain), domainLen) != 0 ||
      crypto_generichash_update(
          &state, reinterpret_cast<const unsigned char*>(value), valueLen) != 0 ||
      crypto_generichash_final(&state, digest, sizeof(digest)) != 0) {
    sodium_memzero(digest, sizeof(digest));
    return false;
  }
  sodium_bin2hex(outHex, outCap, digest, sizeof(digest));
  sodium_memzero(digest, sizeof(digest));
  sodium_memzero(&state, sizeof(state));
  return true;
}

int captureCryptoSealChunk(const uint8_t* aad, size_t aadLen, const uint8_t* in, size_t inLen,
                           uint8_t* out, size_t outCap) {
  if (!out || (!in && inLen) || (!aad && aadLen)) return -1;
  if (inLen > (size_t)INT_MAX - CAPCRYPT_CHUNK_OVERHEAD) return -1;
  const size_t total = inLen + CAPCRYPT_CHUNK_OVERHEAD;
  if (outCap < total) return -1;
  // The ciphertext lands at out + 12; an input inside [out, out + total)
  // would be overwritten before it is read.
  const uintptr_t inAt = (uintptr_t)in, outAt = (uintptr_t)out;
  if (inLen && inAt < outAt + total && outAt < inAt + inLen) return -1;
  if (!captureCryptoEnsureKey()) return -1;
  ScratchGuard lock;   // the key is read under the module's one mutex
  unsigned char* nonce = (unsigned char*)out;
  unsigned char* ct    = nonce + kNonceLen;
  unsigned char* tag   = ct + inLen;
  randombytes_buf(nonce, kNonceLen);
  unsigned long long tagLen = 0;
  if (crypto_aead_chacha20poly1305_ietf_encrypt_detached(
          ct, tag, &tagLen, (const unsigned char*)in, inLen,
          (const unsigned char*)aad, aadLen, nullptr, nonce, sKey) != 0 ||
      tagLen != kTagLen) {
    sodium_memzero(out, total);
    return -1;
  }
  return (int)total;
}

int captureCryptoOpenChunk(const uint8_t* aad, size_t aadLen, const uint8_t* in, size_t inLen,
                           uint8_t* out, size_t outCap) {
  if (!in || !out || (!aad && aadLen) || inLen < CAPCRYPT_CHUNK_OVERHEAD) return -1;
  const size_t plainLen = inLen - CAPCRYPT_CHUNK_OVERHEAD;
  if (plainLen > (size_t)INT_MAX || outCap < plainLen) return -1;
  if (!captureCryptoEnsureKey()) return -1;
  ScratchGuard lock;
  const unsigned char* nonce = (const unsigned char*)in;
  const unsigned char* ct    = nonce + kNonceLen;
  const unsigned char* tag   = ct + plainLen;
  if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(
          (unsigned char*)out, nullptr, ct, plainLen, tag,
          (const unsigned char*)aad, aadLen, nonce, sKey) != 0) {
    sodium_memzero(out, plainLen);
    return -1;
  }
  return (int)plainLen;
}

bool captureCryptoKeyId(uint8_t out[8]) {
  if (!out) return false;
  char hex[33];
  if (!captureCryptoPseudonym("hw1-capture-key-id-v1", "k1", hex, sizeof(hex))) return false;
  for (int i = 0; i < 8; ++i) {
    uint8_t v = 0;
    for (int h = 0; h < 2; ++h) {
      const char c = hex[2 * i + h];
      const int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
      if (d < 0) return false;
      v = (uint8_t)((v << 4) | d);
    }
    out[i] = v;
  }
  return true;
}

// The key id in hex is public (it is written at the head of every sealed
// file), so one copy is kept, in external RAM, once the key has given it.
EXT_RAM_BSS_ATTR static char sKeyIdHex[sealedlog::kKeyIdHexLength + 1];
static volatile bool sKeyIdHexReady = false;

bool captureCryptoKeyIdHex(char out[17]) {
  if (!out) return false;
  if (!sKeyIdHexReady) {
    uint8_t id[8];
    if (!captureCryptoKeyId(id)) {
      out[0] = '\0';
      return false;
    }
    char hex[sizeof(sKeyIdHex)];
    static const char kDigits[] = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) {
      hex[2 * i] = kDigits[id[i] >> 4];
      hex[2 * i + 1] = kDigits[id[i] & 0x0f];
    }
    hex[16] = '\0';
    ScratchGuard lock;  // two first callers write the same bytes; the flag goes last
    memcpy(sKeyIdHex, hex, sizeof(sKeyIdHex));
    sKeyIdHexReady = true;
  }
  memcpy(out, sKeyIdHex, sizeof(sKeyIdHex));
  return true;
}

size_t captureCryptoMarkLine(char* out, size_t outCap) {
  char keyId[sealedlog::kKeyIdHexLength + 1];
  if (!out || !captureCryptoKeyIdHex(keyId)) return 0;
  return sealedlog::formatMark(keyId, out, outCap);
}

CaptureMarkOwner captureCryptoMarkOwner(const char* head, size_t headLen, char keyIdOut[17]) {
  if (keyIdOut) keyIdOut[0] = '\0';
  char own[sealedlog::kKeyIdHexLength + 1];
  const bool haveOwn = captureCryptoKeyIdHex(own);
  const sealedlog::MarkInfo info = sealedlog::classifyMark(head, headLen, haveOwn ? own : nullptr);
  if (keyIdOut) memcpy(keyIdOut, info.keyId, sizeof(info.keyId));
  switch (info.kind) {
    case sealedlog::Mark::Unmarked: return CaptureMarkOwner::None;
    case sealedlog::Mark::Own:      return CaptureMarkOwner::Ours;
    // Without this device's own id (its key did not load) a named id cannot
    // be told from ours: unknown, not "another device's".
    case sealedlog::Mark::Foreign:  return haveOwn ? CaptureMarkOwner::Other : CaptureMarkOwner::Unknown;
    case sealedlog::Mark::NoId:     break;
    case sealedlog::Mark::Newer:    return CaptureMarkOwner::Newer;
  }
  return CaptureMarkOwner::Unknown;
}

size_t captureCryptoForeignNotice(const char* keyIdHex, char* out, size_t outCap) {
  if (!keyIdHex || !out || outCap == 0) return 0;
  const int n = snprintf(out, outCap, "[sealed by device %s: its rows can only be read on that device]", keyIdHex);
  if (n <= 0 || static_cast<size_t>(n) >= outCap) {
    out[0] = '\0';
    return 0;
  }
  return static_cast<size_t>(n);
}

int captureCryptoSealLine(const char* path, const char* in, size_t inLen, char* out, size_t outCap) {
  if (!path || !in || !out) return -1;
  if (inLen > CAPCRYPT_MAX_ROW) return -1;
  if (!captureCryptoEnsureKey()) return -1;
  ScratchGuard lock;
  if (!setAadLocked(path)) return -1;

  unsigned char* nonce = (unsigned char*)binScratch();
  unsigned char* ct    = nonce + kNonceLen;
  randombytes_buf(nonce, kNonceLen);
  unsigned long long tagLen = 0;
  unsigned char tag[kTagLen];
  if (crypto_aead_chacha20poly1305_ietf_encrypt_detached(
          ct, tag, &tagLen,
          (const unsigned char*)in, inLen,
          (const unsigned char*)aadScratch(), sAadLen,
          nullptr, nonce, sKey) != 0) return -1;
  memcpy(ct + inLen, tag, kTagLen);

  if (outCap <= kPrefixLen) return -1;
  memcpy(out, CAPCRYPT_ROW_PREFIX, kPrefixLen);
  size_t b64Len = 0;
  if (mbedtls_base64_encode((unsigned char*)out + kPrefixLen, outCap - kPrefixLen - 1,
                            &b64Len, (const unsigned char*)binScratch(),
                            kNonceLen + inLen + kTagLen) != 0) return -1;
  out[kPrefixLen + b64Len] = '\0';
  return (int)(kPrefixLen + b64Len);
}

int captureCryptoOpenLine(const char* path, const char* line, size_t lineLen, char* out, size_t outCap) {
  if (!path || !line || !out) return -1;
  if (!captureCryptoEnsureKey()) return -1;
  ScratchGuard lock;
  if (!setAadLocked(path)) return -1;
  int n = openLineLocked(line, lineLen);
  if (n < 0) return -1;
  if ((size_t)n + 1 > outCap) return -1;
  memcpy(out, plainScratch(), (size_t)n + 1);
  return n;
}

bool captureCryptoIsMagicLine(const char* line) {
  return line && strncmp(line, CAPCRYPT_MAGIC_PREFIX, kMagicPfxLen) == 0;
}

bool captureCryptoIsSealedRow(const char* line) {
  return line && strncmp(line, CAPCRYPT_ROW_PREFIX, kPrefixLen) == 0;
}

bool captureCryptoLooksSealed(File& f) {
  if (!f) return false;
  char head[kMagicPfxLen];
  f.seek(0);
  size_t got = f.read((uint8_t*)head, sizeof(head));
  f.seek(0);
  return got == sizeof(head) &&
         strncmp(head, CAPCRYPT_MAGIC_PREFIX, kMagicPfxLen) == 0;
}

bool captureCryptoRevealLine(const char* path, String& line) {
  if (!captureCryptoIsSealedRow(line.c_str())) return false;
  if (!path || !captureCryptoEnsureKey()) { line = kUndecryptable; return true; }
  ScratchGuard lock;
  int n = setAadLocked(path) ? openLineLocked(line.c_str(), line.length()) : -1;
  if (n >= 0) line = plainScratch();
  else        line = kUndecryptable;
  return true;
}

sealedlog::Line captureCryptoRevealFileLine(const char* path, sealedlog::LineState& state, String& line) {
  const sealedlog::Line kind = sealedlog::classifyLine(state, line.c_str(), line.length());
  if (kind == sealedlog::Line::Row) (void)captureCryptoRevealLine(path, line);
  else if (kind == sealedlog::Line::Unsealed) line = kUnsealed;
  else if (kind == sealedlog::Line::NewerSeal) line = CAPCRYPT_NEWER_NOTICE;
  return kind;
}

size_t captureCryptoRevealCapacity(const char* text, size_t length, bool afterHeader) {
  if (!text || length == SIZE_MAX) return 0;
  size_t capacity = length + 1;
  if (length < kMagicPfxLen ||
      memcmp(text, CAPCRYPT_MAGIC_PREFIX, kMagicPfxLen) != 0) return capacity;
  // Another device's file: its rows are dropped and one notice is shown, so
  // the text grows by the notice at most (its other lines can still grow, as
  // below).
  char notice[CAPCRYPT_FOREIGN_NOTICE_MAX];
  const size_t noticeLen = foreignMarkNotice(text, length, notice, sizeof(notice));
  if (noticeLen > SIZE_MAX - capacity) return 0;
  capacity += noticeLen;
  // A line shorter than what it is shown as grows: a damaged row into the
  // failure marker, a plain line where only rows belong into its marker.
  // Counted as for a class without schema lines: the most any path's reveal
  // of this text can grow.
  sealedlog::LineState state;
  state.schema = false;
  size_t r = 0;
  bool first = true;
  while (r < length) {
    const size_t start = r;
    while (r < length && text[r] != '\n') ++r;
    const size_t lineLen = r - start;
    if (r < length) ++r;
    const sealedlog::Line kind = sealedlog::classifyLine(state, text + start, lineLen);
    if (first && afterHeader) state.inHeader = false;
    first = false;
    size_t shown = lineLen;
    if (kind == sealedlog::Line::Row && !noticeLen) shown = sizeof(kUndecryptable) - 1;
    else if (kind == sealedlog::Line::Unsealed) shown = sizeof(kUnsealed) - 1;
    if (shown > lineLen) {
      const size_t growth = shown - lineLen;
      if (growth > SIZE_MAX - capacity) return 0;
      capacity += growth;
    }
  }
  return capacity;
}

bool captureCryptoRevealText(const char* path, char* buf, size_t& length, size_t capacity,
                             size_t* outSealedRows, bool afterHeader) {
  if (outSealedRows) *outSealedRows = 0;
  if (!buf || !capacity || length >= capacity) return false;
  const size_t needed = captureCryptoRevealCapacity(buf, length, afterHeader);
  if (!needed || needed > capacity) return false;
  // Only marked presentation text is interpreted. Keep ordinary bytes intact.
  if (length < kMagicPfxLen ||
      memcmp(buf, CAPCRYPT_MAGIC_PREFIX, kMagicPfxLen) != 0) {
    buf[length] = '\0';
    return true;
  }
  const bool haveKey = path && captureCryptoEnsureKey();
  // Judged before the mutex is taken (the key id comes through it) and before
  // the text moves. The same answer captureCryptoRevealCapacity sized for.
  char notice[CAPCRYPT_FOREIGN_NOTICE_MAX];
  const size_t noticeLen = foreignMarkNotice(buf, length, notice, sizeof(notice));
  ScratchGuard lock;
  // Rows open only with the class of the path they are read at.
  const bool haveClass = haveKey && setAadLocked(path);

  // A line can be shorter than what it is shown as (a torn row such as ENC1:x
  // and the failure marker; a short plain line and "[unsealed line]").
  // Reserve all possible expansion BEFORE mutating, and move unread input out
  // of its way. Every output line is <= its input line plus the growth budget
  // counted for that line, so the write cursor cannot overtake the unread
  // tail (even with no key).
  const size_t growth = needed - length - 1;
  if (growth) memmove(buf + growth, buf, length);
  const size_t end = length + growth;
  size_t r = growth, w = 0, sealedRows = 0;
  sealedlog::LineState state = sealedlog::stateFor(path);
  bool first = true;
  while (r < end) {
    size_t lineStart = r;
    while (r < end && buf[r] != '\n') r++;
    size_t lineLen = r - lineStart;
    const bool hasNl = (r < end);
    if (hasNl) r++;

    const sealedlog::Line kind = sealedlog::classifyLine(state, buf + lineStart, lineLen);
    if (first && afterHeader) state.inHeader = false;
    first = false;
    if ((kind == sealedlog::Line::Row || kind == sealedlog::Line::NewerSeal) && noticeLen) {
      // Another device's rows, or every line a newer release sealed: the
      // notice once (growth holds its length), the rest dropped with their
      // line ends.
      if (sealedRows++ == 0) {
        memcpy(buf + w, notice, noticeLen);
        w += noticeLen;
        if (hasNl) buf[w++] = '\n';
      }
      continue;
    }
    if (kind == sealedlog::Line::Row) {
      sealedRows++;
      int n = haveClass ? openLineLocked(buf + lineStart, lineLen) : -1;
      if (n >= 0) {
        memcpy(buf + w, plainScratch(), (size_t)n);
        w += (size_t)n;
      } else {
        memcpy(buf + w, kUndecryptable, sizeof(kUndecryptable) - 1);
        w += sizeof(kUndecryptable) - 1;
      }
    } else if (kind == sealedlog::Line::Unsealed) {
      // Not written by a sealed writer: never shown as if it were a row.
      memcpy(buf + w, kUnsealed, sizeof(kUnsealed) - 1);
      w += sizeof(kUnsealed) - 1;
    } else {
      memmove(buf + w, buf + lineStart, lineLen);
      w += lineLen;
    }
    if (hasNl) buf[w++] = '\n';
  }
  buf[w] = '\0';
  length = w;
  if (outSealedRows) *outSealedRows = sealedRows;
  return true;
}

size_t captureCryptoRevealText(const char* path, String& text) {
  const size_t originalLength = text.length();
  if (originalLength < kMagicPfxLen ||
      memcmp(text.c_str(), CAPCRYPT_MAGIC_PREFIX, kMagicPfxLen) != 0) return 0;
  const size_t needed = captureCryptoRevealCapacity(text.c_str(), originalLength);
  if (!needed || needed - 1 > UINT_MAX || !text.reserve(needed - 1)) {
    WARN_SYSTEMF("[CapCrypt] reveal buffer allocation failed; text left sealed");
    return 0;
  }
  // String::remove() can shrink, but cannot extend its recorded length. Grow
  // the bookkeeping first, after the checked reserve. Padding is overwritten
  // by the bounded helper; this path only runs for malformed short rows.
  static const char padding[] = "                                ";
  while (text.length() < needed - 1) {
    size_t n = needed - 1 - text.length();
    if (n > sizeof(padding) - 1) n = sizeof(padding) - 1;
    if (!text.concat(padding, static_cast<unsigned int>(n))) {
      text.remove(originalLength);
      WARN_SYSTEMF("[CapCrypt] reveal padding failed; text left sealed");
      return 0;
    }
  }
  size_t length = originalLength, sealedRows = 0;
  if (!captureCryptoRevealText(path, const_cast<char*>(text.c_str()), length,
                               needed, &sealedRows)) {
    text.remove(originalLength);
    return 0;
  }
  text.remove(length);
  return sealedRows;
}
