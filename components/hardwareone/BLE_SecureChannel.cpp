#include "System_BuildConfig.h"

#if ENABLE_BLUETOOTH

#include "BLE_SecureChannel.h"
#include "BLE_SecureCrypto.h"
#include "System_Settings.h"
#include "BLE_Types.h"          // BLE_MAX_CONNECTIONS
#include "BLE_OtaWire.h"        // hw1otawire::kOtaMagic — the binary envelope marker

#include <sodium.h>
#include <string.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>     // vTaskDelay — inter-fragment pacing
#include <freertos/semphr.h>
#include "BLE_Server.h"
#include "System_Debug.h"

// Handshake diagnostics — one line per transition so interop can be watched on
// serial/web. Infrequent (per connection), so not gated behind a debug flag.
static void scLog(uint16_t connId, const char* msg) {
  char b[96];
  snprintf(b, sizeof(b), "[BLE-SC] conn %u: %s", (unsigned)connId, msg);
  broadcastOutput(b);
}

// ============================================================================
// Frame types (wire) — see BLE_SecureChannel.h for the full layout.
// ============================================================================
static const uint8_t kScHello       = 0x01;
static const uint8_t kScHelloAck   = 0x02;
static const uint8_t kScConfirm     = 0x03;
static const uint8_t kScConfirmAck = 0x04;
static const uint8_t kScData        = 0x10;
static const uint8_t kScReject      = 0x05;   // device->app: handshake refused, body = reason(1)

// kScReject reason codes — the app maps each to a human-readable message instead
// of showing a bare "handshake timed out". Sent best-effort right before the
// handshake aborts so the failure is never silent.
static const uint8_t kScRejNoPassphrase = 0x01;  // device has no blesecret configured
static const uint8_t kScRejAuthFailed   = 0x02;  // wrong passphrase (or tampering/MITM)
static const uint8_t kScRejNoChannel    = 0x03;  // DATA on a renewed console session: handshake again
static const uint8_t kScRejVersion      = 0x04;  // HELLO names another channel version; body + our version

// The channel version HELLO and HELLO_ACK carry (byte 1). Version N keys with
// the label "HW1-SC-v<N>": a label change is a version change.
static const uint8_t kScVersion     = 1;
static const size_t  kScHelloSize   = 1 + 1 + 32 + 16;  // type, version, key, nonce (a minimum)
static const char    kScInfo[]      = "HW1-SC-v1";   // HKDF info
static const char    kScPskSalt[]  = "HW1-SC-v1";   // PBKDF2 salt — MUST match app (verified vs test vectors)
static const uint32_t kScPbkdf2Iters = 100000;

// Conservative plaintext budget per DATA frame so the framed ciphertext fits a
// negotiated MTU. Frame = 1(type)+8(ctr)+N(ct)+16(tag). 200 -> 225-byte frame,
// safe for any client that negotiated MTU >= ~230 (Android with requestMtu(517)
// negotiates far higher). The app MUST request a large MTU; a tiny default MTU
// can't carry a frame and the channel won't establish.
static const size_t kScMaxPtPerFrame = 200;

// ============================================================================
// Per-connection state (small fixed table keyed by connId).
// ============================================================================
struct ScConn {
  bool     inUse;
  uint16_t connId;
  uint8_t  phase;        // 0 idle, 1 keys-derived (awaiting CONFIRM), 2 established
  uint8_t  ephSec[32];   // our ephemeral X25519 secret (handshake only)
  uint8_t  kC2D[32];     // app -> device
  uint8_t  kD2C[32];     // device -> app
  uint64_t rxCtr;        // last accepted c2d counter (strictly increasing)
  uint64_t txCtr;        // next d2c counter to emit
  uint16_t txMsgId;      // d2c application message id (increments per bleScSendEncrypted call)
  uint32_t generation;   // changes on every allocation, reset or new handshake (see bleScBind)
};
static ScConn sSc[BLE_MAX_CONNECTIONS];
static uint32_t sScGeneration = 0;

static uint8_t  sPsk[32];
static bool     sPskValid = false;

// Serializes device->app encryption: path A (log_out task) and path B (cmd_exec task)
// both emit DATA frames using the per-connection txCtr. Without this they could race the
// counter (nonce reuse / out-of-order frames the app rejects). Created in bleScInit().
static SemaphoreHandle_t sScTxMutex = nullptr;

// ----- libsodium init (idempotent) -----
static bool scSodiumReady() {
  static bool ready = false;
  if (ready) return true;
  if (sodium_init() < 0) return false;
  ready = true;
  return true;
}

using hw1sc::scHkdf;
using hw1sc::scPbkdf2;
using hw1sc::scNonce;

static bool scDerivePsk() {
  if (sPskValid) return true;
  if (!scSodiumReady()) return false;
  const String& s = gSettings.bleSecureChannelSecret;
  if (s.length() == 0) return false;  // no secret -> channel can't establish
  if (!scPbkdf2((const uint8_t*)s.c_str(), s.length(),
                (const uint8_t*)kScPskSalt, strlen(kScPskSalt),
                kScPbkdf2Iters, sPsk)) {
    return false;
  }
  sPskValid = true;
  return true;
}

void bleScInvalidatePsk() { sPskValid = false; sodium_memzero(sPsk, sizeof(sPsk)); }

void bleScWarmPsk() { scDerivePsk(); }  // derive+cache now (call off BTC_TASK)

void bleScInit() { if (!sScTxMutex) sScTxMutex = xSemaphoreCreateMutex(); }

const char* bleScProtocolLabel() { return kScInfo; }
unsigned bleScProtocolVersion() { return kScVersion; }

// ----- per-connection table helpers -----
static ScConn* scFind(uint16_t connId) {
  for (int i = 0; i < BLE_MAX_CONNECTIONS; i++)
    if (sSc[i].inUse && sSc[i].connId == connId) return &sSc[i];
  return nullptr;
}
static ScConn* scAlloc(uint16_t connId) {
  // Every allocation and every new handshake on a live slot invalidates the
  // bindings of senders that captured the previous generation.
  ScConn* c = scFind(connId);
  if (c) { c->generation = ++sScGeneration; return c; }
  for (int i = 0; i < BLE_MAX_CONNECTIONS; i++) {
    if (!sSc[i].inUse) {
      memset(&sSc[i], 0, sizeof(sSc[i]));
      sSc[i].inUse = true;
      sSc[i].connId = connId;
      sSc[i].generation = ++sScGeneration;
      return &sSc[i];
    }
  }
  return nullptr;
}

bool bleScBind(uint16_t connId, TransportSessionEpoch epoch, BleScBinding* out) {
  if (epoch == 0) return false;
  ScConn* c = scFind(connId);
  if (!c || c->phase != 2) return false;
  if (out) { out->connId = connId; out->epoch = epoch; out->generation = c->generation; }
  return true;
}

void bleScReset(uint16_t connId) {
  ScConn* c = scFind(connId);
  if (c) { sodium_memzero(c, sizeof(*c)); }  // clears inUse + keys
}

bool bleScEstablished(uint16_t connId) {
  ScConn* c = scFind(connId);
  return c && c->phase == 2;
}

// ----- AEAD wrappers (ChaCha20-Poly1305-IETF, 12B nonce, 16B tag, no AAD) -----
static const uint32_t kDirC2d = 0x00000000;
static const uint32_t kDirD2c = 0x00000001;

// Encrypt one DATA frame into buf (must hold 1+8+len+16). Returns frame length.
static size_t scBuildData(ScConn* c, const uint8_t* pt, size_t len, uint8_t* buf) {
  uint64_t ctr = c->txCtr++;
  uint8_t nonce[12]; scNonce(nonce, kDirD2c, ctr);
  buf[0] = kScData;
  for (int i = 0; i < 8; i++) buf[1 + i] = (ctr >> (8 * (7 - i))) & 0xFF;
  unsigned long long tagLen = 0;
  crypto_aead_chacha20poly1305_ietf_encrypt_detached(
      buf + 9, buf + 9 + len, &tagLen, pt, len, nullptr, 0, nullptr, nonce, c->kD2C);
  return 9 + len + 16;
}

// Per-frame application framing header (inside the encrypted plaintext, device->app only).
// Lets the app reassemble multi-frame messages and DETECT loss: the secure channel's d2c
// counter already flags a dropped frame as a gap, but without this header the app can't tell
// which message is incomplete or where the next one begins. With it, every frame self-
// describes (msgId, fragIdx, fragCount), so a lost fragment leaves an identifiable hole — the
// app discards that msgId and re-requests WITHOUT advancing its cursor, instead of silently
// parsing a short/garbled page and stalling. See docs/BLE_SECURE_CHANNEL_FRAMING.md for the
// wire format the app must implement.
//   layout: [ver(1)][msgId lo][msgId hi][fragIdx(1)][fragCount(1)][payload...]
//   ver 0x01 = text (UTF-8 command reply, the default); ver 0x02 = raw binary blob (payload is
//   opaque bytes the app must NOT UTF-8-decode or console-echo — e.g. `fileread ... bin`).
static const uint8_t  kScFrameVer     = 0x01;
static const uint8_t  kScFrameVerBin = 0x02;
static const size_t   kScAppHdr       = 5;
static const size_t   kScMaxPayFrame = kScMaxPtPerFrame - kScAppHdr;  // 195 payload bytes/frame

// Inter-fragment pacing. notify() only queues into the controller's tx buffers; firing a
// multi-fragment message back-to-back (~2ms apart) overruns what a connection event can
// carry and Android silently drops the surplus notifications — so the app never reassembles
// the page and re-requests it. Spacing fragments at ~one connection interval lets the phone
// keep up. 30ms matches Android's default (unforced) ~30ms interval — we deliberately do NOT
// request a faster interval because WiFi/ESP-NOW share this radio (coexistence). Applied
// between frames only (single-frame messages — the common case — pay nothing).
static const TickType_t kScFramePacing = pdMS_TO_TICKS(30);

bool bleScSendEncrypted(uint16_t connId, const char* plaintext, size_t len, bool blocking, bool binaryFrame) {
  BleScBinding binding;
  if (!bleScBind(connId, bleSessionEpochForConnection(connId), &binding)) return false;
  return bleScSendEncryptedBound(binding, plaintext, len, blocking, binaryFrame);
}

bool bleScSendEncryptedBound(const BleScBinding& binding, const char* plaintext, size_t len,
                             bool blocking, bool binaryFrame) {
  // Take the tx mutex for the WHOLE chunked message so its frames stay contiguous with
  // monotonic counters even when path A and path B send concurrently from two tasks.
  // blocking=false is the best-effort console-mirror path (the single debugOutputTask): if a
  // paced command result currently holds the mutex (hundreds of ms with pacing), skip rather
  // than stall the debug task — stalling it would back up gDebugOutputQueue and starve
  // serial/web/OLED. Command results pass blocking=true (must not drop).
  if (sScTxMutex && xSemaphoreTake(sScTxMutex, blocking ? portMAX_DELAY : 0) != pdTRUE) return false;
  // The slot still belongs to the peer the caller bound: a disconnect resets it (generation
  // 0) and a replacement peer or a re-handshake allocates a new generation, so a sender that
  // no longer holds the BLE lifecycle mutex cannot encrypt a stale result for a new peer.
  auto bound = [&]() -> ScConn* {
    ScConn* c = scFind(binding.connId);
    return (c && c->phase == 2 && c->generation == binding.generation) ? c : nullptr;
  };
  ScConn* c = bound();
  if (!c) { if (sScTxMutex) xSemaphoreGive(sScTxMutex); return false; }

  // fragCount is carried in one byte, so a single framed message tops out at 255 fragments
  // (~49 KB). Callers that emit more must page (the CLI already pages espnowmessages json).
  size_t fragCount = (len + kScMaxPayFrame - 1) / kScMaxPayFrame;
  if (fragCount == 0) fragCount = 1;             // a zero-length message still sends one frame
  if (fragCount > 255) { if (sScTxMutex) xSemaphoreGive(sScTxMutex); return false; }
  uint16_t msgId = c->txMsgId++;

  // BLE TX trace (debugging): gated behind `debugbluetoothdata` (bleDataDebugEnabled),
  // routed to serial/web/file but NOT BLE (0x2F = MSG_ROUTE_ALL & ~MSG_ROUTE_BLE) so the
  // trace can't feed back into the channel we're tracing.
  const bool scTrace = bleDataDebugEnabled();
  if (scTrace) { char b[100];
    int n = snprintf(b, sizeof(b), "[BLE-SC] send msgId=%u len=%zu frags=%zu", (unsigned)msgId, len, fragCount);
    if (n > 0) broadcastOutputCore_Routed(b, (size_t)n, 0x2F); }

  uint8_t framePt[kScMaxPtPerFrame];          // app-header + payload (pre-encryption)
  uint8_t frame[9 + kScMaxPtPerFrame + 16];   // ctr + ciphertext + tag (on the wire)
  size_t  off = 0;
  uint8_t idx = 0;
  bool ok = true;
  do {
    // Re-validate before every fragment: the bound session epoch and the slot
    // binding above. Pacing between fragments is where a disconnect or
    // replacement would otherwise slip in; checking before encrypting means a
    // dead session never advances txCtr.
    if (!bleSessionEpochMatches(binding.connId, binding.epoch) || !bound()) { ok = false; break; }
    size_t chunk = (len - off < kScMaxPayFrame) ? (len - off) : kScMaxPayFrame;
    framePt[0] = binaryFrame ? kScFrameVerBin : kScFrameVer;
    framePt[1] = (uint8_t)(msgId & 0xFF);
    framePt[2] = (uint8_t)((msgId >> 8) & 0xFF);
    framePt[3] = idx;
    framePt[4] = (uint8_t)fragCount;
    if (chunk) memcpy(framePt + kScAppHdr, (const uint8_t*)plaintext + off, chunk);
    size_t flen = scBuildData(c, framePt, kScAppHdr + chunk, frame);
    // Directed to this binding's connection and session; bounded backpressure
    // (blocking: 6 tries, best-effort: 1) lives in the raw sender.
    bool nok = bleRawNotifyToSession(binding.connId, binding.epoch, (const char*)frame, flen, blocking);
    if (scTrace) { char b[110];
      int n = snprintf(b, sizeof(b), "[BLE-SC]  frame %u/%u payload=%zu wire=%zu notify=%s",
                       (unsigned)idx, (unsigned)fragCount, chunk, flen, nok ? "ok" : "FAIL");
      if (n > 0) broadcastOutputCore_Routed(b, (size_t)n, 0x2F); }
    if (!nok) { ok = false; break; }
    off += chunk;
    idx++;
    if (off < len) vTaskDelay(kScFramePacing);   // pace fragments so the phone doesn't drop them
  } while (off < len);
  sodium_memzero(framePt, sizeof(framePt));
  sodium_memzero(frame, sizeof(frame));
  if (sScTxMutex) xSemaphoreGive(sScTxMutex);
  return ok;
}

// Tell the app *why* the handshake won't proceed instead of going silent — the
// app can only observe silence as a generic timeout. body = reason(1).
// Best-effort: a failed notify just degrades back to the old silent behavior.
// Sent only to the connection and session whose handshake is being refused.
static void scSendReject(uint16_t connId, TransportSessionEpoch epoch, uint8_t reason) {
  uint8_t frame[2] = { kScReject, reason };
  bleRawNotifyToSession(connId, epoch, (const char*)frame, sizeof(frame), true);
}

void bleScRejectNoChannel(uint16_t connId, TransportSessionEpoch epoch) {
  scSendReject(connId, epoch, kScRejNoChannel);
}

// ----- inbound handshake / data -----
BleScResult bleScHandleInbound(uint16_t connId, TransportSessionEpoch epoch, const uint8_t* data,
                               size_t len, char* out, size_t outCap, size_t* outLen) {
  if (len < 1) return BLE_SC_NOT_A_FRAME;
  uint8_t type = data[0];
  // Only our control/data type bytes are channel frames; printable input (CLI
  // commands start >= 0x20) is plaintext.
  if (type != kScHello && type != kScConfirm && type != kScData) return BLE_SC_NOT_A_FRAME;
  // A HELLO first names its channel version: another one (or a HELLO too short
  // to carry one: an app from before the version byte) is refused as such,
  // before the passphrase is looked at, so it never reads as a wrong passphrase.
  if (type == kScHello && (len < kScHelloSize || data[1] != kScVersion)) {
    scLog(connId, "HELLO names another channel version — rejecting (version)");
    const uint8_t frame[3] = { kScReject, kScRejVersion, kScVersion };
    bleRawNotifyToSession(connId, epoch, (const char*)frame, sizeof(frame), true);
    return BLE_SC_ERROR;
  }
  if (!scSodiumReady() || !scDerivePsk()) {                      // no secret -> can't run channel
    scLog(connId, "secure frame received but no passphrase set (blesecret) — rejecting");
    scSendReject(connId, epoch, kScRejNoPassphrase);
    return BLE_SC_ERROR;
  }

  if (type == kScHello) {
    const uint8_t* appPub   = data + 2;
    const uint8_t* appNonce = data + 34;
    // The keys are agreed in locals. The slot is then re-keyed under the TX
    // mutex, so a sender on another task finishes its message with the old
    // keys or finds the slot rebound; it never encrypts from a half-written one.
    uint8_t devPub[32], devSec[32], devNonce[16];
    crypto_kx_keypair(devPub, devSec);             // X25519 keypair
    randombytes_buf(devNonce, sizeof(devNonce));
    uint8_t ss[32];
    const bool keyOk = crypto_scalarmult(ss, devSec, appPub) == 0;
    uint8_t ikm[64];
    uint8_t k[64] = {0};
    if (keyOk) {
      // K = HKDF(ikm = ss||PSK, salt = appNonce||devNonce, info)
      memcpy(ikm, ss, 32); memcpy(ikm + 32, sPsk, 32);
      uint8_t salt[32]; memcpy(salt, appNonce, 16); memcpy(salt + 16, devNonce, 16);
      scHkdf(ikm, sizeof(ikm), salt, sizeof(salt), kScInfo, strlen(kScInfo), k, sizeof(k));
    }
    if (sScTxMutex) xSemaphoreTake(sScTxMutex, portMAX_DELAY);
    ScConn* c = scAlloc(connId);
    if (c && keyOk) {
      memcpy(c->ephSec, devSec, 32);
      memcpy(c->kC2D, k, 32); memcpy(c->kD2C, k + 32, 32);
      c->phase = 1; c->rxCtr = 0; c->txCtr = 1;  // CONFIRM uses ctr 0 both ways
    } else if (c) {
      bleScReset(connId);
    }
    if (sScTxMutex) xSemaphoreGive(sScTxMutex);
    sodium_memzero(devSec, sizeof(devSec));
    sodium_memzero(ss, sizeof(ss)); sodium_memzero(ikm, sizeof(ikm)); sodium_memzero(k, sizeof(k));
    if (!c) return BLE_SC_ERROR;
    if (!keyOk) { scLog(connId, "HELLO: invalid peer key, aborting"); scSendReject(connId, epoch, kScRejAuthFailed); return BLE_SC_ERROR; }
    // Reply HELLO_ACK = type || version || devPub || devNonce
    uint8_t ack[kScHelloSize];
    ack[0] = kScHelloAck; ack[1] = kScVersion; memcpy(ack + 2, devPub, 32); memcpy(ack + 34, devNonce, 16);
    bleRawNotifyToSession(connId, epoch, (const char*)ack, sizeof(ack), true);
    scLog(connId, "HELLO ok, keys derived, HELLO_ACK sent — awaiting CONFIRM");
    return BLE_SC_CONSUMED;
  }

  if (type == kScConfirm) {
    ScConn* c = scFind(connId);
    if (!c || c->phase != 1 || len != 1 + 2 + 16) return BLE_SC_ERROR;
    uint8_t nonce[12]; scNonce(nonce, kDirC2d, 0);
    uint8_t pt[2];
    if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(
            pt, nullptr, data + 1, 2, data + 3, nullptr, 0, nonce, c->kC2D) != 0) {
      scLog(connId, "CONFIRM failed to decrypt — wrong passphrase or MITM; dropping channel");
      scSendReject(connId, epoch, kScRejAuthFailed);
      bleScReset(connId); return BLE_SC_ERROR;   // wrong PSK / MITM
    }
    if (pt[0] != 'o' || pt[1] != 'k') { scLog(connId, "CONFIRM bad payload; dropping channel"); scSendReject(connId, epoch, kScRejAuthFailed); bleScReset(connId); return BLE_SC_ERROR; }
    // Reply CONFIRM_ACK = AEAD("ok", K_d2c, ctr 0)
    uint8_t ackNonce[12]; scNonce(ackNonce, kDirD2c, 0);
    uint8_t ack[1 + 2 + 16]; ack[0] = kScConfirmAck;
    unsigned long long tl = 0;
    const uint8_t okMsg[2] = { 'o', 'k' };
    crypto_aead_chacha20poly1305_ietf_encrypt_detached(
        ack + 1, ack + 3, &tl, okMsg, 2, nullptr, 0, nullptr, ackNonce, c->kD2C);
    c->phase = 2;  // established; data counters: c2d>0 expected, d2c next = txCtr(1)
    bleRawNotifyToSession(connId, epoch, (const char*)ack, sizeof(ack), true);
    scLog(connId, "secure channel ESTABLISHED");
    return BLE_SC_CONSUMED;
  }

  // kScData
  ScConn* c = scFind(connId);
  if (!c || c->phase != 2 || len < 1 + 8 + 16) return BLE_SC_ERROR;
  uint64_t ctr = 0;
  for (int i = 0; i < 8; i++) ctr = (ctr << 8) | data[1 + i];
  if (ctr <= c->rxCtr) return BLE_SC_ERROR;     // replay / reorder
  size_t ctLen = len - 9 - 16;
  if (ctLen + 1 > outCap) return BLE_SC_ERROR;
  uint8_t nonce[12]; scNonce(nonce, kDirC2d, ctr);
  if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(
          (uint8_t*)out, nullptr, data + 9, ctLen, data + 9 + ctLen, nullptr, 0, nonce, c->kC2D) != 0) {
    return BLE_SC_ERROR;
  }
  c->rxCtr = ctr;
  out[ctLen] = '\0';
  if (outLen) *outLen = ctLen;
  // App->device binary application envelope. Text commands can never begin
  // with NUL, so this marker is unambiguous and preserves opaque OTA bytes
  // without teaching the generic command parser to accept binary input.
  // Layout: 00 "HW1OTA" 01 offset_be32 payload... (BLE_OtaWire.h)
  if (ctLen >= sizeof(hw1otawire::kOtaMagic) &&
      memcmp(out, hw1otawire::kOtaMagic, sizeof(hw1otawire::kOtaMagic)) == 0) {
    return BLE_SC_BINARY_READY;
  }
  return BLE_SC_PLAINTEXT_READY;
}

#endif // ENABLE_BLUETOOTH
