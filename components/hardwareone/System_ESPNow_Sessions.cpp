#include "System_BuildConfig.h"

#if ENABLE_ESPNOW

#include "System_ESPNow_Sessions.h"

#include <Arduino.h>
#include <string.h>
#include <sodium.h>

#include "System_Debug.h"
#include "System_ESPNow_AnswerCore.h"  // busy / no slot vs other refusal statuses
#include "System_ESPNow_Crypto.h"
#include "System_ESPNow_Deadline.h"  // wrap-safe prev-key window
#include "System_ESPNow_HandshakeBackoff.h"  // WarnLimiter
#include "System_ESPNow_Handlers_Crypto.h"  // espnowSessionOpenInitiate (SESSION_UNKNOWN)
#include "System_ESPNow_HandshakeCore.h"   // the session key input (C2)
#include "System_ESPNow_MeshKeys.h"        // the session mesh's bootstrap key (C2)
#include "System_ESPNow_Identity.h"  // peerIdentityFindByMac (pendingFrameDrainSettled)
#include "System_ESPNow_Wire.h"  // EspNowV4Header, flag constants
#include "System_MemUtil.h"      // ps_alloc, AllocPref
#include "System_Mutex.h"        // EspNowTxGuard — serializes the session TX critical section
#include "System_ESPNow.h"

namespace {

constexpr uint8_t kSessionSlots = 16;
SessionState* gSessions = nullptr;

}  // namespace

bool sessionsInit() {
  if (gSessions) return true;
  gSessions = (SessionState*)ps_alloc(sizeof(SessionState) * kSessionSlots,
                                      AllocPref::PreferPsram, "espnow.sessions");
  if (!gSessions) {
    ERROR_ESPNOWF("sessions: failed to allocate %u-slot table",
                  (unsigned)kSessionSlots);
    return false;
  }
  memset(gSessions, 0, sizeof(SessionState) * kSessionSlots);
  return true;
}

SessionState* sessionFindByPeer(const uint8_t peerMac[6], uint8_t meshId) {
  if (!gSessions) return nullptr;
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state != SESSION_FREE &&
        s.meshId == meshId &&
        memcmp(s.peerMac, peerMac, 6) == 0) {
      return &s;
    }
  }
  return nullptr;
}

SessionState* sessionFindBySessionId(uint16_t sessionId, const uint8_t peerMac[6]) {
  if (!gSessions || sessionId == 0) return nullptr;
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state != SESSION_FREE &&
        s.sessionId == sessionId &&
        memcmp(s.peerMac, peerMac, 6) == 0) {
      return &s;
    }
  }
  return nullptr;
}

SessionState* sessionAllocate(const uint8_t peerMac[6], uint8_t meshId) {
  if (!gSessions) {
    if (!sessionsInit()) return nullptr;
  }
  // Reuse existing slot for this peer/mesh if present.
  SessionState* existing = sessionFindByPeer(peerMac, meshId);
  if (existing) {
    // Remember the id being replaced (newest first) so a re-delivered
    // SESSION_OPEN of it is recognised (sessionOpenIdStale); the caller
    // writes the new sessionId.
    if (existing->sessionId != 0) {
      memmove(&existing->recentSessionIds[1], &existing->recentSessionIds[0],
              sizeof(existing->recentSessionIds) - sizeof(existing->recentSessionIds[0]));
      existing->recentSessionIds[0] = existing->sessionId;
    }
    // No rekey exchange survives a new handshake.
    sodium_memzero(existing->rekeyEphPrivKey, sizeof(existing->rekeyEphPrivKey));
    existing->rekeyInitiatedAtMs     = 0;
    existing->rekeyTxSeqAtInit       = 0;
    existing->rekeyReplyGraceUntilMs = 0;
    memset(existing->lastPeerRekeyNonce, 0, sizeof(existing->lastPeerRekeyNonce));
    sodium_memzero(existing->aeadKeyTx, sizeof(existing->aeadKeyTx));
    sodium_memzero(existing->aeadKeyRx, sizeof(existing->aeadKeyRx));
    existing->state = SESSION_ESTABLISHING;
    existing->userStarted = 0;   // set again by the caller when a user asked
    existing->openResent = 0;    // a new attempt may be sent once more after a glare
    existing->txSeqNext = 0;
    existing->rxSeqHighWater = 0;
    existing->rxSeqBitmap = 0;
    existing->establishedAtMs = 0;
    existing->peerSessionCaps = 0;          // the new handshake brings the peer's word
    existing->peerSessionCapsConfirmed = 0;
    existing->lastUseMs = (uint32_t)millis();
    return existing;
  }
  // Otherwise grab a free slot.
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state == SESSION_FREE) {
      memset(&s, 0, sizeof(s));
      memcpy(s.peerMac, peerMac, 6);
      s.meshId = meshId;
      s.state = SESSION_ESTABLISHING;
      s.lastUseMs = (uint32_t)millis();
      return &s;
    }
  }
  ERROR_ESPNOWF("sessions: no free slots (cap=%u)", (unsigned)kSessionSlots);
  return nullptr;
}

void sessionClear(SessionState* s) {
  if (!s) return;
  sodium_memzero(s->aeadKeyTx, sizeof(s->aeadKeyTx));
  sodium_memzero(s->aeadKeyRx, sizeof(s->aeadKeyRx));
  memset(s, 0, sizeof(*s));
  s->state = SESSION_FREE;
}

bool sessionIsASide(const uint8_t myMac[6], const uint8_t peerMac[6]) {
  return memcmp(myMac, peerMac, 6) < 0;
}

bool sessionDeriveKeyMaterial(const uint8_t bootstrapKey[32], const uint8_t shared[32],
                              uint8_t keyAtoB[32], uint8_t keyBtoA[32], uint8_t bondToken[16]) {
  uint8_t input[espnowhs::kSessionKeyInputLen];
  uint8_t prk[32];
  espnowhs::sessionKeyInput(input, shared);
  bool ok = bootstrapKey && espnowCryptoHmacSha256(prk, bootstrapKey, 32, input, sizeof(input),
                                                   nullptr, 0, nullptr, 0);
  sodium_memzero(input, sizeof(input));
  ok = ok && espnowCryptoKdfSubkey(keyAtoB, prk, 1, "esp-AtoB");
  ok = ok && espnowCryptoKdfSubkey(keyBtoA, prk, 2, "esp-BtoA");
  if (ok && bondToken) {
    uint8_t bondTok[32];
    ok = espnowCryptoKdfSubkey(bondTok, prk, 3, "esp-bond");
    memcpy(bondToken, bondTok, 16);
    sodium_memzero(bondTok, sizeof(bondTok));
  }
  sodium_memzero(prk, sizeof(prk));
  if (!ok) {
    sodium_memzero(keyAtoB, 32);
    sodium_memzero(keyBtoA, 32);
    if (bondToken) sodium_memzero(bondToken, 16);
  }
  return ok;
}

bool sessionDeriveAeadKeys(SessionState* s, const uint8_t shared[32]) {
  if (!s) return false;
  const MeshDerivedKeys* mk = meshKeysGet(s->meshId);
  if (!mk) {
    WARN_ESPNOWF("sessions: mesh slot %u has no key (no passphrase): no session opens on it",
                 (unsigned)s->meshId);
    return false;
  }
  uint8_t keyAtoB[32], keyBtoA[32], bondTok[16];
  // The bond auth token (subkey id 3, "esp-bond") comes from the SAME key
  // material for EVERY session regardless of bond-mode state. This decouples
  // bond-token existence from the order in which a session is established vs.
  // bond mode is enabled: previously the token was only derived when
  // bondModeEnabled was already true at handshake time, so bonding on top of an
  // existing session (e.g. mesh-paired first, then bondconnect) left the token
  // absent forever. Only the configured bond peer's token is ever consulted
  // (see bondPeerActiveSession), so deriving it for all peers is cheap and harmless.
  if (!sessionDeriveKeyMaterial(mk->bootstrapKey, shared, keyAtoB, keyBtoA, bondTok)) return false;
  s->meshKeyGen = meshKeysGeneration(s->meshId);
  if (s->myDirection == 0) {
    // We are A: encrypt with AtoB, decrypt with BtoA
    memcpy(s->aeadKeyTx, keyAtoB, 32);
    memcpy(s->aeadKeyRx, keyBtoA, 32);
  } else {
    memcpy(s->aeadKeyTx, keyBtoA, 32);
    memcpy(s->aeadKeyRx, keyAtoB, 32);
  }
  sodium_memzero(keyAtoB, sizeof(keyAtoB));
  sodium_memzero(keyBtoA, sizeof(keyBtoA));
  memcpy(s->bondToken, bondTok, 16);
  s->bondTokenValid = 1;
  sodium_memzero(bondTok, sizeof(bondTok));
  return true;
}

uint8_t sessionCloseMesh(uint8_t meshSlot) {
  if (!gSessions) return 0;
  uint8_t closed = 0;
  EspNowTxGuard g("sessCloseMesh");   // no seal or claim runs while the slots go
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state == SESSION_FREE || s.meshId != meshSlot) continue;
    sessionClear(&s);
    closed++;
  }
  return closed;
}

const SessionState* sessionAt(uint8_t i) {
  if (!gSessions || i >= kSessionSlots) return nullptr;
  const SessionState& s = gSessions[i];
  return (s.state == SESSION_FREE) ? nullptr : &s;
}

uint8_t sessionSlotCount() {
  return kSessionSlots;
}

// ============================================================================
// Phase 3.5a — frame wrap / unwrap + replay window
// ============================================================================
//
// Nonce construction (12 bytes for ChaCha20-Poly1305 IETF):
//   [0..1]  sessionId   (uint16 LE)
//   [2]     direction   (0 = A→B traffic, 1 = B→A traffic)
//   [3..6]  frameSeq    (uint32 LE)
//   [7..11] zero
// Direction is fixed per session — we always TX with our own direction byte,
// receive frames with the opposite direction. The direction-byte difference
// makes nonce-reuse between A's TX and B's TX impossible even if they pick
// the same frameSeq.
//
// AAD = first 30 bytes of the V4 header (everything except the crc16 field
// at offsets 30–31, which is set to zero on SESSION_FRAME frames anyway).
// Binding AAD to the tag stops in-flight header tampering (msgId, type,
// flags, fragment fields) without us having to defend each field separately.

namespace {

constexpr size_t kAeadTagBytes = 16;

void buildNonce(uint8_t outNonce[12],
                uint16_t sessionId,
                uint8_t direction,
                uint32_t frameSeq) {
  outNonce[0]  = (uint8_t)(sessionId & 0xFF);
  outNonce[1]  = (uint8_t)((sessionId >> 8) & 0xFF);
  outNonce[2]  = direction;
  outNonce[3]  = (uint8_t)(frameSeq & 0xFF);
  outNonce[4]  = (uint8_t)((frameSeq >> 8) & 0xFF);
  outNonce[5]  = (uint8_t)((frameSeq >> 16) & 0xFF);
  outNonce[6]  = (uint8_t)((frameSeq >> 24) & 0xFF);
  outNonce[7]  = 0;
  outNonce[8]  = 0;
  outNonce[9]  = 0;
  outNonce[10] = 0;
  outNonce[11] = 0;
}

// Replay-window check + insert on one (highWater, bitmap) pair. Returns true
// to accept the frame.
//   Strictly newer frame  → shift window, advance highWater, accept.
//   Within 64-frame window → check bitmap; accept once, reject duplicate.
//   Below window low edge → reject (too old).
// A session owns two pairs: the current RX key's window and the previous
// key's (rxSeqHighWaterPrev / rxSeqBitmapPrev). sessionUnwrapFrame passes the
// pair that belongs to the key that opened the frame, so a late old-key frame
// is checked against the window it was sent into and never seeds or advances
// the fresh window.
bool replayCheckAndInsert(uint32_t& highWater, uint64_t& bitmap, uint32_t frameSeq) {
  if (frameSeq == 0) {
    // We never send frameSeq=0 (txSeqNext starts at 0 and ++s to 1 on first
    // send), but reject defensively in case a peer is misbehaving.
    return false;
  }
  if (highWater == 0) {
    // First frame under this key — accept and seed.
    highWater = frameSeq;
    bitmap    = 1ULL;  // bit 0 = this very frame
    return true;
  }
  if (frameSeq > highWater) {
    uint32_t shift = frameSeq - highWater;
    if (shift >= 64) {
      bitmap = 1ULL;
    } else {
      bitmap = (bitmap << shift) | 1ULL;
    }
    highWater = frameSeq;
    return true;
  }
  uint32_t diff = highWater - frameSeq;
  if (diff >= 64) return false;  // too old
  uint64_t mask = 1ULL << diff;
  if (bitmap & mask) return false;  // duplicate
  bitmap |= mask;
  return true;
}

}  // namespace

// Phase 5 follow-up: tag each failure path so the caller's log
// ("sessionWrapFrame failed") is no longer opaque. A field-test fallback
// from v4_send_payload_smart didn't tell us which branch fired — these
// WARNs close that gap. State enum names mirror SessionStateLifecycle:
//   FREE=0, ESTABLISHING=1, ACTIVE=2, REKEYING=3, CLOSED=4.
static const char* kSessionStateNames[] = {
  "FREE", "ESTABLISHING", "ACTIVE", "REKEYING", "CLOSED"
};
static const char* sessionStateName(uint8_t s) {
  return (s < sizeof(kSessionStateNames) / sizeof(kSessionStateNames[0]))
           ? kSessionStateNames[s] : "?";
}

// ackDuringRekey: the ACK-only exception (sessionWrapAck). The state is read
// again under the TX lock, so a session that leaves ACTIVE/REKEYING between
// the caller's lookup and the seal is refused there.
static bool sessionWrapImpl(SessionState* s,
                            struct EspNowV4Header* headerInOut,
                            const uint8_t* plaintext, uint16_t plaintextLen,
                            uint8_t* outCipherWithTag, bool ackDuringRekey) {
  if (!s) {
    WARN_ESPNOWF("session: wrap reject — null session pointer");
    return false;
  }
  if (s->state != SESSION_ACTIVE && !(ackDuringRekey && s->state == SESSION_REKEYING)) {
    // Most common cause for an intermittent fallback: caller looked up the
    // session and saw ACTIVE, but by the time wrap runs the state flipped
    // (REKEYING during a rekey round, CLOSED if peer tore down, etc.).
    WARN_ESPNOWF("session: wrap reject (sessionId=%u) — state=%s (need ACTIVE)",
                 (unsigned)s->sessionId, sessionStateName(s->state));
    return false;
  }
  // `plaintext` is allowed to be NULL when `plaintextLen == 0` — some opcodes
  // (METADATA_REQ, app-ping HEARTBEAT) have an empty payload; the AEAD seal
  // still produces a 16-byte authenticator over the AAD, which is what the
  // receiver verifies. libsodium's chacha20poly1305 ietf_encrypt_detached
  // explicitly accepts (NULL, 0) for the plaintext input.
  if (!headerInOut || !outCipherWithTag ||
      (plaintextLen > 0 && !plaintext)) {
    WARN_ESPNOWF("session: wrap reject (sessionId=%u) — null arg (hdr=%p pt=%p len=%u out=%p)",
                 (unsigned)s->sessionId,
                 (const void*)headerInOut, (const void*)plaintext,
                 (unsigned)plaintextLen,
                 (const void*)outCipherWithTag);
    return false;
  }
  if (s->txSeqNext == 0xFFFFFFFFu) {
    // Refuse to wrap the seq counter around. In practice the Phase 3.6
    // auto-rekey threshold (txSeq >= 10k, see kRekeyTxFramesThreshold) rotates
    // keys long before this — a fresh session after REKEY resets txSeqNext to
    // 0. This is the last-resort hard stop if a session somehow reached seq
    // exhaustion without rekeying.
    WARN_ESPNOWF("session: wrap reject (sessionId=%u) — txSeqNext exhausted (rekey needed)",
                 (unsigned)s->sessionId);
    return false;
  }

  // Serialize the nonce-counter bump + AEAD seal against every other session
  // sender. Before bonded sensor streaming, espnow_task was the sole sender so
  // this was race-free by construction; now SENSOR_BCAST_TASK (core 1, 10 Hz)
  // and cmd_exec also reach here. Without this, two cores racing the
  // ++txSeqNext below would mint duplicate frameSeq values → nonce reuse.
  // The guard holds only for the bump+seal (microseconds, no blocking calls).
  EspNowTxGuard txGuard("sessionWrap");
  if (s->state != SESSION_ACTIVE && !(ackDuringRekey && s->state == SESSION_REKEYING)) {
    return false;  // the state changed after the check above
  }

  uint32_t mySeq = ++s->txSeqNext;  // first frame uses seq=1

  // Stamp the header fields the AEAD binds to.
  headerInOut->sessionId = s->sessionId;
  headerInOut->frameSeq  = mySeq;
  headerInOut->flags    |= ESPNOW_V4_FLAG_SESSION_FRAME;
  headerInOut->crc16     = 0;

  uint8_t nonce[12];
  buildNonce(nonce, s->sessionId, s->myDirection, mySeq);

  // AAD = first 30 bytes of header (everything except crc16). Cast through
  // uint8_t* — header is __packed so layout is stable.
  const uint8_t* aad = reinterpret_cast<const uint8_t*>(headerInOut);

  // Tag goes after the ciphertext in the payload region: [cipher(N) || tag(16)]
  uint8_t* cipherOut = outCipherWithTag;
  uint8_t* tagOut    = outCipherWithTag + plaintextLen;
  if (!espnowCryptoAeadSeal(cipherOut, tagOut,
                            plaintext, plaintextLen,
                            aad, 30,
                            nonce, s->aeadKeyTx)) {
    // Roll the seq counter back — we didn't actually send anything.
    s->txSeqNext = mySeq - 1;
    ERROR_ESPNOWF("session: AEAD seal failed (sessionId=%u seq=%lu)",
                  (unsigned)s->sessionId, (unsigned long)mySeq);
    return false;
  }
  s->lastUseMs = (uint32_t)millis();
  return true;
}

bool sessionWrapFrame(SessionState* s,
                      struct EspNowV4Header* headerInOut,
                      const uint8_t* plaintext, uint16_t plaintextLen,
                      uint8_t* outCipherWithTag) {
  return sessionWrapImpl(s, headerInOut, plaintext, plaintextLen, outCipherWithTag, /*ackDuringRekey=*/false);
}

bool sessionWrapAck(SessionState* s,
                    struct EspNowV4Header* headerInOut,
                    const uint8_t* plaintext, uint16_t plaintextLen,
                    uint8_t* outCipherWithTag) {
  return sessionWrapImpl(s, headerInOut, plaintext, plaintextLen, outCipherWithTag, /*ackDuringRekey=*/true);
}

bool sessionUnwrapFrame(SessionState* s,
                        const struct EspNowV4Header* header,
                        const uint8_t* cipherWithTag, uint16_t payloadLen,
                        uint8_t* outPlain, uint16_t* outPlainLen) {
  if (!s || (s->state != SESSION_ACTIVE && s->state != SESSION_REKEYING)) return false;
  if (!header || !cipherWithTag || !outPlain || !outPlainLen) return false;
  if (payloadLen < kAeadTagBytes) return false;
  uint16_t cipherLen = (uint16_t)(payloadLen - kAeadTagBytes);
  const uint8_t* cipher = cipherWithTag;
  const uint8_t* tag    = cipherWithTag + cipherLen;

  // Peer's direction = opposite of ours.
  uint8_t peerDir = (uint8_t)(s->myDirection ^ 1);
  uint8_t nonce[12];
  buildNonce(nonce, s->sessionId, peerDir, header->frameSeq);

  const uint8_t* aad = reinterpret_cast<const uint8_t*>(header);
  bool opened = espnowCryptoAeadOpen(outPlain, cipher, cipherLen, tag,
                                     aad, 30, nonce, s->aeadKeyRx);
  bool openedWithPrev = false;
  // Phase 3.6 — if the current key fails AND we have a recent prev key in the
  // retention window, try it. This catches frames sent by the peer under the
  // old key before they processed our REKEY-driven key swap.
  if (!opened &&
      espnowDeadlinePending(s->prevKeysValidUntilMs, (uint32_t)millis())) {
    openedWithPrev = espnowCryptoAeadOpen(outPlain, cipher, cipherLen, tag,
                                          aad, 30, nonce, s->aeadKeyRxPrev);
    if (openedWithPrev) {
      INFO_ESPNOWF("session: decrypted under prev key (sessionId=%u seq=%lu) — "
                   "peer hadn't applied REKEY yet",
                   (unsigned)s->sessionId, (unsigned long)header->frameSeq);
      opened = true;
    }
  }
  if (!opened) {
    WARN_ESPNOWF("session: AEAD open failed (sessionId=%u seq=%lu) — "
                 "tampered, wrong key, or wrong direction",
                 (unsigned)s->sessionId, (unsigned long)header->frameSeq);
    return false;
  }
  // AEAD verified; now run the replay check against the window of the key
  // that opened the frame. A frame under the previous key is checked against
  // the window that key was live with and must never seed or advance the
  // current key's fresh window — otherwise every frame of the previous epoch
  // replays once after a REKEY, and a late old-key frame poisons the new
  // high-water mark so genuine new-key frames are rejected as too old.
  uint32_t& highWater = openedWithPrev ? s->rxSeqHighWaterPrev : s->rxSeqHighWater;
  uint64_t& bitmap    = openedWithPrev ? s->rxSeqBitmapPrev    : s->rxSeqBitmap;
  if (!replayCheckAndInsert(highWater, bitmap, header->frameSeq)) {
    WARN_ESPNOWF("session: replay reject (sessionId=%u seq=%lu hwm=%lu%s)",
                 (unsigned)s->sessionId,
                 (unsigned long)header->frameSeq,
                 (unsigned long)highWater,
                 openedWithPrev ? " prev-key" : "");
    // Don't expose the plaintext that we just decrypted — wipe it.
    sodium_memzero(outPlain, cipherLen);
    return false;
  }
  *outPlainLen = cipherLen;
  s->lastUseMs = (uint32_t)millis();
  // The peer holds this session's keys, so the capability word its OPEN
  // carried is its current one, not a replayed copy (SessionCapsCore.h).
  s->peerSessionCapsConfirmed = 1;
  return true;
}

// ============================================================================
// Phase 3.5 step 3 — pending-frame queue
// ============================================================================
//
// The rules are in System_ESPNow_PendingQueue.h (per-peer FIFO of
// kPendingFramesPerPeer, kPendingFrameSlots in all, the newest refused when
// full). This file owns the table, its lock (EspNowTxGuard, a mutex: the
// table is PSRAM), the sends and the tracked-send updates.

namespace {

struct PendingFrame {
  bool     inUse;
  uint8_t  peerMac[6];
  uint8_t  type;
  uint16_t flags;
  uint32_t msgId;
  uint32_t seq;            // queue order: a peer's frames go out oldest first
  uint8_t  ttl;
  uint16_t plaintextLen;
  uint32_t queuedAtMs;
  uint8_t  plaintext[kPendingFramePlaintextMax];
};

PendingFrame* gPending = nullptr;
uint32_t gPendingSeq = 0;

// A peer that does not answer makes the frames sent to it fill its queue, be
// refused and then time out. One line a minute each, with the count held
// back. Both are touched only under the EspNowTxGuard the queue holds.
constexpr uint32_t kPendingWarnWindowMs = 60000;
WarnLimiter gPendingRefuseWarn = {};
WarnLimiter gPendingTimeoutWarn = {};

bool ensurePendingAllocated() {
  if (gPending) return true;
  gPending = (PendingFrame*)ps_alloc(sizeof(PendingFrame) * kPendingFrameSlots,
                                     AllocPref::PreferPsram, "espnow.pendframes");
  if (!gPending) {
    ERROR_ESPNOWF("pending: failed to allocate %u-slot table", (unsigned)kPendingFrameSlots);
    return false;
  }
  memset(gPending, 0, sizeof(PendingFrame) * kPendingFrameSlots);
  return true;
}

// Free a slot; a frame that did not go out is marked failed in the tracked-
// send table (and so in the message history) at once. Caller holds the lock.
void pendingFrameRelease(PendingFrame& p, bool failed) {
  if (failed) sendStatusMarkFailed(p.msgId, p.peerMac);
  sodium_memzero(p.plaintext, p.plaintextLen);
  memset(&p, 0, sizeof(p));
}

}  // namespace

bool pendingFrameQueue(const uint8_t peerMac[6], uint8_t type, uint16_t flags,
                       uint32_t msgId, uint8_t ttl,
                       const uint8_t* plaintext, uint16_t plaintextLen,
                       PendingAdmit* outAdmit) {
  // *outAdmit is set only once the table was looked at: left as the caller
  // set it, a false return means bad arguments or no memory for the table.
  if (!peerMac || (plaintextLen > 0 && !plaintext)) return false;
  if (plaintextLen > kPendingFramePlaintextMax) {
    ERROR_ESPNOWF("pending: plaintext %u > max %u",
                  (unsigned)plaintextLen, (unsigned)kPendingFramePlaintextMax);
    return false;
  }
  // Serialize the lazy table alloc + slot scan/claim against the drain and the
  // timeout sweep (which run on espnow_task / cmd_exec). Same lock as the
  // session seal; this path does no blocking work, so the hold is brief.
  EspNowTxGuard g("pendQueue");

  if (!ensurePendingAllocated()) return false;

  int idx = -1;
  const PendingAdmit admit = pendingAdmit(gPending, kPendingFrameSlots, peerMac, kPendingFramesPerPeer, &idx);
  if (outAdmit) *outAdmit = admit;
  if (admit != PendingAdmit::Queued || idx < 0) {
    // The newest frame is refused; the ones already queued keep their place
    // (each of them was answered "queued").
    uint32_t held = 0;
    if (warnLimiterTake(gPendingRefuseWarn, (uint32_t)millis(), kPendingWarnWindowMs, &held)) {
      WARN_ESPNOWF("pending: refused msgId=%lu to " MAC_FMT " — %s "
                   "(%lu more in the last minute)",
                   (unsigned long)msgId, MAC_ARGS(peerMac), pendingAdmitReason(admit),
                   (unsigned long)held);
    }
    sendStatusMarkFailed(msgId, peerMac);
    return false;
  }
  PendingFrame* slot = &gPending[idx];
  slot->inUse        = true;
  memcpy(slot->peerMac, peerMac, 6);
  slot->type         = type;
  slot->flags        = flags;
  slot->msgId        = msgId;
  slot->seq          = ++gPendingSeq;
  slot->ttl          = ttl;
  slot->plaintextLen = plaintextLen;
  slot->queuedAtMs   = (uint32_t)millis();
  if (plaintextLen) memcpy(slot->plaintext, plaintext, plaintextLen);
  return true;
}

void pendingFrameDrainForPeer(const uint8_t peerMac[6]) {
  if (!gPending || !peerMac) return;
  // Hold the lock across the drain. Safe because each send here is
  // v4_send_session_wrapped — a SINGLE frame (≤202 B), which seals + queues to
  // the radio and returns WITHOUT waiting for an ACK. So we never block on
  // espnow_task while holding the lock (no ACK-wait deadlock), and the inner
  // sessionWrapFrame take is a same-task reentrant no-op. Holding it for the
  // whole drain also keeps a sender on another task (which waits for this
  // lock to seal) from putting a new frame on the air between two queued ones.
  EspNowTxGuard g("pendDrain");
  // Oldest first, one slot freed per pass, so this ends.
  for (int i = pendingOldestFor(gPending, kPendingFrameSlots, peerMac); i >= 0;
       i = pendingOldestFor(gPending, kPendingFrameSlots, peerMac)) {
    PendingFrame& p = gPending[i];
    char err[96] = {0};
    bool ok = v4_send_session_wrapped(p.peerMac, p.type, p.flags, p.msgId,
                                      p.plaintext, p.plaintextLen, p.ttl,
                                      err, sizeof(err));
    if (ok) {
      INFO_ESPNOWF("pending: drained msgId=%lu to " MAC_FMT,
                   (unsigned long)p.msgId,
                   MAC_ARGS(p.peerMac));
    } else {
      ERROR_ESPNOWF("pending: drain failed for msgId=%lu to " MAC_FMT " — %s",
                    (unsigned long)p.msgId,
                    MAC_ARGS(p.peerMac),
                    err[0] ? err : "(no detail)");
    }
    // Free the slot regardless — we don't auto-retry.
    pendingFrameRelease(p, /*failed=*/!ok);
  }
}

uint8_t pendingFrameTimeoutSweep(uint32_t nowMs) {
  if (!gPending) return 0;
  // Same lock as queue/drain — serializes the slot scan + free against a
  // concurrent enqueue. No sends here, so the hold is a brief scan.
  EspNowTxGuard g("pendSweep");
  uint8_t expired = 0;
  for (uint8_t i = 0; i < kPendingFrameSlots; i++) {
    PendingFrame& p = gPending[i];
    if (!p.inUse) continue;
    if (!pendingExpired(p.queuedAtMs, nowMs, kPendingFrameTimeoutMs)) continue;
    uint32_t held = 0;
    if (warnLimiterTake(gPendingTimeoutWarn, nowMs, kPendingWarnWindowMs, &held)) {
      WARN_ESPNOWF("pending: timeout msgId=%lu to " MAC_FMT " "
                   "(no SESSION_CONFIRM in %ums) — dropping (%lu more in the last minute)",
                   (unsigned long)p.msgId,
                   MAC_ARGS(p.peerMac),
                   (unsigned)kPendingFrameTimeoutMs,
                   (unsigned long)held);
    }
    // Phase 3.5 task #49 — propagate the drop into the tracked-send table
    // so the web UI flips the bubble to ✗ Failed instead of hanging at ✓ Sent.
    pendingFrameRelease(p, /*failed=*/true);
    expired++;
  }
  return expired;
}

uint8_t pendingFrameDrainSettled(uint32_t nowMs) {
  // Runs on every espnow_task pass: nothing waiting (the usual case) costs no
  // lock. A frame queued just after this read is seen on the next pass.
  if (!gPending || pendingCountAll(gPending, kPendingFrameSlots) == 0) return 0;
  // Same lock as queue/drain/sweep; the drain below takes it again (reentrant).
  // The session is looked up the way the send path finds it (identity, then
  // its mesh's slot), so a frame is only handed to a drain that can send it.
  EspNowTxGuard g("pendSettled");
  uint8_t drained = 0;
  for (uint8_t i = 0; i < kPendingFrameSlots; i++) {
    if (!gPending[i].inUse) continue;
    uint8_t mac[6];
    memcpy(mac, gPending[i].peerMac, 6);
    const PeerIdentity* pid = peerIdentityFindByMac(mac);
    const SessionState* s = pid ? sessionFindByPeer(mac, pid->meshId) : nullptr;
    if (!s || s->state != SESSION_ACTIVE || !pendingSessionSettled(s->establishedAtMs, nowMs)) continue;
    // Every frame of this peer goes, the earlier slots included (a frame of
    // this peer in an earlier slot would have been drained already).
    drained = (uint8_t)(drained + pendingCountFor(gPending, kPendingFrameSlots, mac));
    pendingFrameDrainForPeer(mac);
  }
  return drained;
}

// A session stuck in ESTABLISHING means our SESSION_OPEN never got a CONFIRM
// (the peer was offline/booting when we kicked it). Left alone, the slot stays
// ESTABLISHING forever and v4_send_encrypted_or_queue only re-kicks a fresh
// SESSION_OPEN from FREE/CLOSED — so the bond silently never reconnects. Reset
// stale ESTABLISHING slots to FREE so the next encrypted/bond send re-initiates.
//   * lastUseMs is stamped when the slot enters ESTABLISHING and is NOT bumped
//     again until the session goes ACTIVE, so it accurately ages the handshake.
//   * Only ESTABLISHING is swept — REKEYING still holds valid current keys and
//     has its own abort path; a healthy OPEN->CONFIRM completes in well under
//     this window, so this never disturbs a live handshake.
static constexpr uint32_t kSessionEstablishTimeoutMs = 6000;  // > pending-frame 5s

uint8_t sessionEstablishingTimeoutSweep(uint32_t nowMs) {
  if (!gSessions) return 0;
  // A peer that is not there times out at every automatic try (backed off up
  // to 5 min): one line per 15 minutes, with the count held back. A handshake
  // a user command started is always reported (sessionMarkUserStarted).
  // espnow_task.
  static uint32_t sLastEstabWarnMs = 0;
  static uint32_t sEstabWarnHeld = 0;
  uint8_t reset = 0;
  // Same lock as the SESSION_OPEN slot claim on a sender task: a slot is not
  // cleared while it is being claimed. A slot stamped after the caller read
  // nowMs has a negative age and is left alone.
  EspNowTxGuard g("sessEstabSweep");
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state != SESSION_ESTABLISHING) continue;
    if ((int32_t)(nowMs - s.lastUseMs) < (int32_t)kSessionEstablishTimeoutMs) continue;
    if (s.userStarted) {
      WARN_ESPNOWF("session: ESTABLISHING timeout for " MAC_FMT " "
                   "(no SESSION_CONFIRM in %ums) — the peer did not answer the handshake",
                   MAC_ARGS(s.peerMac),
                   (unsigned)kSessionEstablishTimeoutMs);
    } else if (logCooldownOk(sLastEstabWarnMs, 15UL * 60UL * 1000UL)) {
      WARN_ESPNOWF("session: ESTABLISHING timeout for " MAC_FMT " "
                   "(no SESSION_CONFIRM in %ums) — resetting so the next send re-kicks SESSION_OPEN "
                   "(%lu more in the last 15 min)",
                   MAC_ARGS(s.peerMac),
                   (unsigned)kSessionEstablishTimeoutMs,
                   (unsigned long)sEstabWarnHeld);
      sEstabWarnHeld = 0;
    } else {
      sEstabWarnHeld++;
    }
    sessionClear(&s);
    reset++;
  }
  return reset;
}

void sessionMarkUserStarted(const uint8_t peerMac[6]) {
  if (!gSessions || !peerMac) return;
  EspNowTxGuard mark("sessMarkUser");   // same lock as the SESSION_OPEN slot claim
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state == SESSION_ESTABLISHING && memcmp(s.peerMac, peerMac, 6) == 0) s.userStarted = 1;
  }
}

bool sessionHandshakeInFlight(const SessionState* s, uint32_t nowMs) {
  if (!s) return false;
  if (s->state == SESSION_ESTABLISHING) {
    // lastUseMs is the moment the slot entered ESTABLISHING (see the sweep above).
    return (uint32_t)(nowMs - s->lastUseMs) < kSessionEstablishTimeoutMs;
  }
  if (s->state == SESSION_REKEYING) {
    // rekeyRetrySweep clears an unanswered REKEY after the same budget; twice
    // that leaves it room to do so first.
    return (uint32_t)(nowMs - s->rekeyInitiatedAtMs) < 2 * kSessionEstablishTimeoutMs;
  }
  return false;
}

uint8_t pendingFrameCount() {
  return pendingCountAll(gPending, kPendingFrameSlots);
}

uint8_t pendingFrameCountForPeer(const uint8_t peerMac[6]) {
  return pendingCountFor(gPending, kPendingFrameSlots, peerMac);
}

bool pendingFrameHasForPeer(const uint8_t peerMac[6]) {
  return pendingCountFor(gPending, kPendingFrameSlots, peerMac) > 0;
}

bool pendingFrameIsWaiting(uint32_t msgId, const uint8_t peerMac[6]) {
  if (!gPending || !peerMac) return false;
  EspNowTxGuard g("pendWaiting");   // a drain on another task frees slots
  return pendingFind(gPending, kPendingFrameSlots, msgId, peerMac) >= 0;
}

uint8_t pendingFrameDropForPeer(const uint8_t peerMac[6]) {
  if (!gPending || !peerMac) return 0;
  // Same lock as queue/drain/sweep. No sends here.
  EspNowTxGuard g("pendDrop");
  uint8_t dropped = 0;
  for (uint8_t i = 0; i < kPendingFrameSlots; i++) {
    PendingFrame& p = gPending[i];
    if (!p.inUse || memcmp(p.peerMac, peerMac, 6) != 0) continue;
    pendingFrameRelease(p, /*failed=*/true);
    dropped++;
  }
  return dropped;
}

uint8_t pendingFrameDropAll() {
  if (!gPending) return 0;
  EspNowTxGuard g("pendDropAll");
  uint8_t dropped = 0;
  for (uint8_t i = 0; i < kPendingFrameSlots; i++) {
    PendingFrame& p = gPending[i];
    if (!p.inUse) continue;
    pendingFrameRelease(p, /*failed=*/true);
    dropped++;
  }
  return dropped;
}

// ============================================================================
// Phase 3.5 task #49 — tracked-send status (web-UI delivery confirmation)
// ============================================================================

namespace {

// Registered, marked and read on several tasks (senders, the ACK receive path
// and sweep on espnow_task, the web snapshot): every access to the table,
// its first allocation included, holds EspNowTxGuard (a mutex: the table is
// PSRAM). The history stamp and the session strike run after the release.
constexpr uint8_t kSendStatusSlots = 16;
SendStatus* gSendStatus = nullptr;

// Caller holds EspNowTxGuard.
bool ensureSendStatusAllocated() {
  if (gSendStatus) return true;
  gSendStatus = (SendStatus*)ps_alloc(sizeof(SendStatus) * kSendStatusSlots,
                                      AllocPref::PreferPsram, "espnow.sendstatus");
  if (!gSendStatus) {
    ERROR_ESPNOWF("sendstatus: failed to allocate %u-slot table", (unsigned)kSendStatusSlots);
    return false;
  }
  memset(gSendStatus, 0, sizeof(SendStatus) * kSendStatusSlots);
  return true;
}

// Caller holds EspNowTxGuard, as for allocateSlot below.
SendStatus* findByMsgId(uint32_t msgId) {
  if (!gSendStatus || msgId == 0) return nullptr;
  for (uint8_t i = 0; i < kSendStatusSlots; i++) {
    if (gSendStatus[i].inUse && gSendStatus[i].msgId == msgId) {
      return &gSendStatus[i];
    }
  }
  return nullptr;
}

// Pick a slot for a new registration: prefer FREE; else evict the oldest
// resolved entry (DELIVERED/TIMEOUT/FAILED); else evict the oldest entry
// overall. Newest-wins eviction policy keeps recent activity visible.
SendStatus* allocateSlot(uint32_t nowMs) {
  if (!gSendStatus) return nullptr;
  SendStatus* freeSlot     = nullptr;
  SendStatus* oldestResolved = nullptr;
  SendStatus* oldestAny    = nullptr;
  uint32_t resolvedAge = 0, anyAge = 0;
  for (uint8_t i = 0; i < kSendStatusSlots; i++) {
    SendStatus& s = gSendStatus[i];
    if (!s.inUse) { freeSlot = &s; continue; }
    uint32_t age = nowMs - s.registeredAtMs;
    if (s.state != SEND_STATUS_PENDING) {
      if (!oldestResolved || age > resolvedAge) { oldestResolved = &s; resolvedAge = age; }
    }
    if (!oldestAny || age > anyAge) { oldestAny = &s; anyAge = age; }
  }
  if (freeSlot)       return freeSlot;
  if (oldestResolved) return oldestResolved;
  return oldestAny;
}

}  // namespace

void sendStatusRegister(uint32_t msgId, const uint8_t peerMac[6]) {
  if (msgId == 0 || !peerMac) return;
  EspNowTxGuard g("sendStatReg");
  if (!ensureSendStatusAllocated()) return;
  uint32_t nowMs = (uint32_t)millis();
  // De-dup: if msgId already exists, just refresh it (drain re-sends the
  // same msgId — we don't want two entries for one logical send).
  SendStatus* existing = findByMsgId(msgId);
  SendStatus* slot = existing ? existing : allocateSlot(nowMs);
  if (!slot) return;
  slot->inUse          = true;
  slot->state          = SEND_STATUS_PENDING;
  memcpy(slot->peerMac, peerMac, 6);
  slot->msgId          = msgId;
  slot->registeredAtMs = nowMs;
  slot->resolvedAtMs   = 0;
  slot->status         = 0;
}

// Mirror the resolved send state onto the DURABLE sent[] history record so the
// conversation keeps showing Delivered/Failed/No-ACK after this ephemeral entry
// is swept (kSendStatusKeepResolvedMs). Declared in System_ESPNow.h; forward-
// declared here to avoid pulling that heavy header into the session unit.
void espnowUpdateSentDeliveryState(const uint8_t* peerMac, uint32_t msgId, uint8_t state, uint8_t status);

// TX-driven session liveness. Tracks consecutive unicast send-timeouts on a peer's
// ACTIVE session: a delivered ACK clears the run; each no-ACK timeout bumps it, and
// once it reaches kSessionSendTimeoutsBeforeReestablish the keys have very likely
// desynced (a handshake/REKEY frame dropped under load — nothing else tears down a
// wedged-but-"active" session). Drop it; the encrypt-or-queue send path re-handshakes
// on the next send. Driven ONLY by our own send results (no remote trigger / DoS
// surface); requiring several in a row + the 10s no-ACK window means a transient blip
// can't tear down a healthy session.
static void sessionNoteSendResult(const uint8_t peerMac[6], bool delivered) {
  if (!gSessions) return;
  // Same lock as the seal (sessionWrapFrame): a seal on another task never
  // reads a key this clear is zeroing.
  EspNowTxGuard g("sessNoteSend");
  for (uint8_t j = 0; j < kSessionSlots; j++) {
    SessionState& sess = gSessions[j];
    if (sess.state != SESSION_ACTIVE || memcmp(sess.peerMac, peerMac, 6) != 0) continue;
    if (delivered) {
      sess.consecutiveSendTimeouts = 0;
    } else if (++sess.consecutiveSendTimeouts >= kSessionSendTimeoutsBeforeReestablish) {
      WARN_ESPNOWF("session: %u send-timeouts in a row (sessionId=%u) — dropping suspected-"
                   "desynced session; next send re-handshakes",
                   (unsigned)sess.consecutiveSendTimeouts, (unsigned)sess.sessionId);
      sessionClear(&sess);
    }
  }
}

void sessionNoteSendOutcome(const uint8_t peerMac[6], V4SendOutcome outcome) {
  if (!peerMac) return;
  if (outcome == V4SendOutcome::Delivered || outcome == V4SendOutcome::Refused) {
    sessionNoteSendResult(peerMac, /*delivered=*/true);   // an answer: the session is alive
  } else if (outcome == V4SendOutcome::NoAnswer) {
    sessionNoteSendResult(peerMac, /*delivered=*/false);  // silence: one strike
  }
}

void sendStatusMarkDelivered(uint32_t msgId, const uint8_t srcMac[6]) {
  if (!gSendStatus || msgId == 0 || !srcMac) return;
  {
    EspNowTxGuard g("sendStatDeliv");
    SendStatus* s = findByMsgId(msgId);
    if (!s || s->state != SEND_STATUS_PENDING) return;
    // Safety: confirm the ACK source matches the original dst. If they differ
    // a stale msgId from a different peer slipped in — leave the entry pending
    // rather than mark it delivered against the wrong peer.
    if (memcmp(s->peerMac, srcMac, 6) != 0) return;
    s->state        = SEND_STATUS_DELIVERED;
    s->resolvedAtMs = (uint32_t)millis();
  }
  espnowUpdateSentDeliveryState(srcMac, msgId, SEND_STATUS_DELIVERED);
  sessionNoteSendResult(srcMac, /*delivered=*/true);  // a real ACK → session healthy, clear the run
}

void sendStatusMarkRefused(uint32_t msgId, const uint8_t srcMac[6], uint8_t status) {
  if (!gSendStatus || msgId == 0 || !srcMac) return;
  const bool busy = status == espnowanswer::kBusy || status == espnowanswer::kNoSlot;
  const uint8_t state = busy ? SEND_STATUS_BUSY : SEND_STATUS_REFUSED;
  {
    EspNowTxGuard g("sendStatRefused");
    SendStatus* s = findByMsgId(msgId);
    if (!s || s->state != SEND_STATUS_PENDING) return;
    if (memcmp(s->peerMac, srcMac, 6) != 0) return;
    s->state        = state;
    s->status       = status;
    s->resolvedAtMs = (uint32_t)millis();
  }
  espnowUpdateSentDeliveryState(srcMac, msgId, state, status);
  sessionNoteSendResult(srcMac, /*delivered=*/true);  // an answer: the session is alive
}

void sendStatusMarkFailed(uint32_t msgId, const uint8_t peerMac[6]) {
  if (!gSendStatus || msgId == 0) return;
  uint8_t mac[6] = {0};
  {
    EspNowTxGuard g("sendStatFailed");
    SendStatus* s = findByMsgId(msgId);
    if (!s || s->state != SEND_STATUS_PENDING) return;
    if (peerMac && memcmp(s->peerMac, peerMac, 6) != 0) return;
    s->state        = SEND_STATUS_FAILED;
    s->resolvedAtMs = (uint32_t)millis();
    memcpy(mac, s->peerMac, 6);
  }
  espnowUpdateSentDeliveryState(mac, msgId, SEND_STATUS_FAILED);
}

void sendStatusSweep(uint32_t nowMs) {
  if (!gSendStatus) return;
  for (uint8_t i = 0; i < kSendStatusSlots; i++) {
    if (!gSendStatus[i].inUse) continue;   // a look without the lock; read again under it
    uint8_t mac[6] = {0};
    uint32_t msgId = 0;
    {
      EspNowTxGuard g("sendStatSweep");
      SendStatus& s = gSendStatus[i];
      if (!s.inUse) continue;
      // A slot stamped on another task after the caller read nowMs has a
      // negative age: it is neither timed out nor freed on this pass.
      if (s.state != SEND_STATUS_PENDING) {
        // Resolved — free the slot after the polling-window retention period.
        if ((int32_t)(nowMs - s.resolvedAtMs) >= (int32_t)kSendStatusKeepResolvedMs) {
          memset(&s, 0, sizeof(s));
        }
        continue;
      }
      if ((int32_t)(nowMs - s.registeredAtMs) < (int32_t)kSendStatusPendingTimeoutMs) continue;
      s.state        = SEND_STATUS_TIMEOUT;
      s.resolvedAtMs = nowMs;
      memcpy(mac, s.peerMac, 6);
      msgId = s.msgId;
    }
    espnowUpdateSentDeliveryState(mac, msgId, SEND_STATUS_TIMEOUT);
    // TX-driven session self-heal: count this no-ACK against the peer's ACTIVE
    // session. After kSessionSendTimeoutsBeforeReestablish in a row (a delivered
    // ACK resets it), the keys have desynced — drop it so the next send
    // re-handshakes. Only our own send failures drive this; establishing
    // sessions aren't ACTIVE yet, so an in-progress handshake is never cleared.
    sessionNoteSendResult(mac, /*delivered=*/false);
  }
}

bool sendStatusGet(uint32_t msgId, SendStatus* out) {
  if (!out) return false;
  EspNowTxGuard g("sendStatGet");
  SendStatus* s = findByMsgId(msgId);
  if (!s) return false;
  *out = *s;
  return true;
}

// Allow the WebPage_ESPNow handler to walk all entries for the snapshot
// JSON payload. Returns the static slot count; caller passes i = 0..N-1 and
// checks the copied slot's inUse flag.
extern "C" uint8_t sendStatusSlotCount() { return kSendStatusSlots; }
extern "C" bool sendStatusAt(uint8_t i, SendStatus* out) {
  if (!gSendStatus || !out || i >= kSendStatusSlots) return false;
  EspNowTxGuard g("sendStatAt");
  *out = gSendStatus[i];
  return true;
}

// ============================================================================
// Phase 3.6 — REKEY helpers
// ============================================================================

void sessionApplyRekeyedKeys(SessionState* s,
                             const uint8_t newKeyTx[32],
                             const uint8_t newKeyRx[32]) {
  if (!s || !newKeyTx || !newKeyRx) return;
  {
    // Serialize the key + seq swap against in-flight senders. sessionWrapFrame
    // holds gEspNowSessionTxMutex while it reads aeadKeyTx and bumps txSeqNext;
    // without this guard a rekey running on cmd_exec could swap the TX key
    // or reset txSeqNext mid-seal on another core, producing a frame sealed
    // with a torn key/nonce pair. Same lock, so the seal and the swap are
    // mutually exclusive. Scope ends BEFORE the drain below — the drain sends
    // (re-entering sessionWrapFrame), which must not run under the held lock.
    // Section is a handful of memcpys (microseconds, no blocking calls).
    EspNowTxGuard txGuard("rekeyApply");
    // Stash current RX key as the prev — gives in-flight frames from the peer
    // (sent under the old key before they processed our REKEY) a window to
    // decrypt. We don't keep old TX keys because we control when we switch.
    memcpy(s->aeadKeyRxPrev, s->aeadKeyRx, 32);
    s->prevKeysValidUntilMs = espnowDeadlineAfter((uint32_t)millis(), kRekeyPrevKeysWindowMs);
    // The prev key keeps the replay window it was live with, so a late
    // old-key frame is still replay-checked and never touches the fresh
    // window below.
    s->rxSeqHighWaterPrev = s->rxSeqHighWater;
    s->rxSeqBitmapPrev    = s->rxSeqBitmap;
    // Install the new keys.
    memcpy(s->aeadKeyTx, newKeyTx, 32);
    memcpy(s->aeadKeyRx, newKeyRx, 32);
    // New keys = new nonce namespace. Reset frame counters and start a fresh
    // replay window for the new RX key.
    s->txSeqNext      = 0;
    s->rxSeqHighWater = 0;
    s->rxSeqBitmap    = 0;
    // Done with the rekey transient state.
    sodium_memzero(s->rekeyEphPrivKey, sizeof(s->rekeyEphPrivKey));
    s->rekeyInitiatedAtMs     = 0;
    s->rekeyTxSeqAtInit       = 0;
    s->rekeyReplyGraceUntilMs = 0;
    s->state          = SESSION_ACTIVE;
    s->establishedAtMs = (uint32_t)millis();  // age clock resets on rekey
    s->lastUseMs       = s->establishedAtMs;
  }
  // Phase 3.5 task #6 — drain any app-layer sends that got queued while we
  // were in REKEYING state (sessionWrapFrame rejects sends in that state, so
  // v4_send_encrypted_or_queue parks them in the pending-frame ring). Without
  // this drain, those frames would just expire via the 5 s timeout sweep.
  pendingFrameDrainForPeer(s->peerMac);
}

bool sessionMarkRekeyInitiated(SessionState* s,
                               const uint8_t ephPrivKey[32],
                               uint32_t txSeqAtSign) {
  if (!s || !ephPrivKey) return false;
  if (s->state != SESSION_ACTIVE) return false;
  memcpy(s->rekeyEphPrivKey, ephPrivKey, 32);
  s->rekeyInitiatedAtMs     = (uint32_t)millis();
  s->rekeyTxSeqAtInit       = txSeqAtSign;
  s->rekeyReplyGraceUntilMs = 0;  // the parked key now belongs to this REKEY
  s->state                  = SESSION_REKEYING;
  return true;
}

// Phase 3.6 — the third leg of the rekey lifecycle (mark → apply | abort).
// Reverts REKEYING → ACTIVE *without* installing new keys, discarding the
// parked ephemeral private key. runDeferredRekey calls this when the ECDH or
// KDF fails after it has already entered REKEYING, so a failed rekey can no
// longer strand the session in REKEYING forever (sessionWrapFrame rejects all
// sends in that state — the prior silent `return` left the session unusable
// until reboot). The current AEAD keys were never touched, so the session
// keeps working on them. Mirrors sessionApplyRekeyedKeys' tail by draining the
// pending-frame queue: frames parked while we were briefly REKEYING can now go
// out under the still-current keys.
void sessionAbortRekey(SessionState* s) {
  if (!s || s->state != SESSION_REKEYING) return;
  sodium_memzero(s->rekeyEphPrivKey, sizeof(s->rekeyEphPrivKey));
  s->rekeyInitiatedAtMs     = 0;
  s->rekeyTxSeqAtInit       = 0;
  s->rekeyReplyGraceUntilMs = 0;
  s->state                  = SESSION_ACTIVE;
  s->lastUseMs          = (uint32_t)millis();
  pendingFrameDrainForPeer(s->peerMac);
}

void sessionRekeyPrevKeysSweep(uint32_t nowMs) {
  if (!gSessions) return;
  for (uint8_t i = 0; i < kSessionSlots; i++) {
    SessionState& s = gSessions[i];
    if (s.state == SESSION_FREE) continue;
    if (s.prevKeysValidUntilMs != 0 && !espnowDeadlinePending(s.prevKeysValidUntilMs, nowMs)) {
      sodium_memzero(s.aeadKeyRxPrev, sizeof(s.aeadKeyRxPrev));
      s.prevKeysValidUntilMs = 0;
      s.rxSeqHighWaterPrev   = 0;
      s.rxSeqBitmapPrev      = 0;
    }
    // An expired reply grace: the peer did not answer our REKEY reply as an
    // initiation, so the reply's parked ephemeral key is no longer needed.
    if (s.rekeyReplyGraceUntilMs != 0 && !espnowDeadlinePending(s.rekeyReplyGraceUntilMs, nowMs)) {
      if (s.state != SESSION_REKEYING) sodium_memzero(s.rekeyEphPrivKey, sizeof(s.rekeyEphPrivKey));
      s.rekeyReplyGraceUntilMs = 0;
    }
  }
}

// ============================================================================
// Handshake freshness — re-delivered REKEY / SESSION_OPEN
// ============================================================================

SessionPeerRekeyVerdict sessionClassifyPeerRekey(const SessionState* s,
                                                 const uint8_t nonceRekey[16],
                                                 uint32_t prevTxSeqAtRekey,
                                                 uint32_t nowMs) {
  // The exact frame we already acted on: a re-delivery or a retransmit.
  if (!sodium_is_zero(s->lastPeerRekeyNonce, sizeof(s->lastPeerRekeyNonce)) &&
      memcmp(nonceRekey, s->lastPeerRekeyNonce, sizeof(s->lastPeerRekeyNonce)) == 0) {
    return SESSION_REKEY_NONCE_SEEN;
  }
  // We initiated (REKEYING), or we just replied and the peer is answering
  // that reply: derive with the parked key and send nothing.
  if (s->state == SESSION_REKEYING) return SESSION_REKEY_COUNTERPART;
  if (espnowDeadlinePending(s->rekeyReplyGraceUntilMs, nowMs)) return SESSION_REKEY_COUNTERPART;
  // An initiation. establishedAtMs is stamped whenever the keys change
  // (handshake or rekey apply), so it is the applied-at clock.
  if ((uint32_t)(nowMs - s->establishedAtMs) < kRekeyMinIntervalMs) return SESSION_REKEY_TOO_SOON;
  // A genuine initiation is signed at the peer's live txSeqNext, which our
  // high-water mark can pass only by the few frames minted while it signed.
  if (s->rxSeqHighWater > prevTxSeqAtRekey &&
      (s->rxSeqHighWater - prevTxSeqAtRekey) > kRekeySeqSlack) {
    return SESSION_REKEY_STALE_SEQ;
  }
  return SESSION_REKEY_INITIATION;
}

void sessionNotePeerRekey(SessionState* s, const uint8_t nonceRekey[16]) {
  if (!s || !nonceRekey) return;
  memcpy(s->lastPeerRekeyNonce, nonceRekey, sizeof(s->lastPeerRekeyNonce));
}

void sessionHoldRekeyReply(SessionState* s, const uint8_t ephPrivKey[32]) {
  if (!s || !ephPrivKey || s->state != SESSION_ACTIVE) return;
  memcpy(s->rekeyEphPrivKey, ephPrivKey, sizeof(s->rekeyEphPrivKey));
  s->rekeyReplyGraceUntilMs = espnowDeadlineAfter((uint32_t)millis(), kRekeyPrevKeysWindowMs);
}

bool sessionOpenIdStale(const SessionState* s, uint16_t sessionId) {
  if (sessionId == 0 || s->sessionId == sessionId) return true;
  for (uint16_t id : s->recentSessionIds) {
    if (id != 0 && id == sessionId) return true;
  }
  return false;
}

// ============================================================================
// A peer restarted: the session with it ends (System_ESPNow_PeerRestartCore.h)
// ============================================================================

namespace {

PeerRestartTable* gPeerRestart = nullptr;

// Caller holds EspNowTxGuard.
bool ensurePeerRestartAllocated() {
  if (gPeerRestart) return true;
  gPeerRestart = (PeerRestartTable*)ps_alloc(sizeof(PeerRestartTable), AllocPref::PreferPsram,
                                             "espnow.peerrestart");
  if (!gPeerRestart) return false;
  memset(gPeerRestart, 0, sizeof(PeerRestartTable));
  return true;
}

// The session the send path would use for `mac`: identity first, then its
// mesh's slot. nullptr when there is no identity or no slot.
SessionState* sessionForPeer(const uint8_t mac[6]) {
  const PeerIdentity* pid = peerIdentityFindByMac(mac);
  return pid ? sessionFindByPeer(mac, pid->meshId) : nullptr;
}

bool sessionLiveState(const SessionState* s) {
  return s && (s->state == SESSION_ACTIVE || s->state == SESSION_REKEYING);
}

}  // namespace

PeerBootVerdict sessionPeerBootCounter(const uint8_t peerMac[6], uint32_t bootCounter) {
  if (!peerMac) return PeerBootVerdict::NoSession;
  const uint32_t nowMs = (uint32_t)millis();
  uint16_t closedId = 0;
  uint8_t waiting = 0;
  PeerBootVerdict verdict = PeerBootVerdict::NoSession;
  {
    // Same lock as the seal (sessionWrapFrame) and the pending queue: a seal
    // on another task and this clear do not interleave.
    EspNowTxGuard g("peerBootCounter");
    // Paired peers only (a stored identity): a mesh member that is not paired
    // with this device holds no session with it, and must not use up entries.
    if (!peerIdentityFindByMac(peerMac)) return PeerBootVerdict::NoSession;
    if (!ensurePeerRestartAllocated()) return PeerBootVerdict::NoSession;
    SessionState* s = sessionForPeer(peerMac);
    const bool live = sessionLiveState(s);
    const uint32_t age = live ? (uint32_t)(nowMs - s->establishedAtMs) : 0;
    verdict = peerRestartOnBootCounter(*gPeerRestart, peerMac, bootCounter, live, age, nowMs);
    if (verdict == PeerBootVerdict::DropSession) {
      closedId = s->sessionId;
      sessionClear(s);
      waiting = pendingCountFor(gPending, kPendingFrameSlots, peerMac);
    }
  }
  if (verdict != PeerBootVerdict::DropSession) return verdict;
  // One line per restart: the next heartbeat carries the same counter, a newer
  // one is refused by the 10 s limit.
  String name = getEspNowDeviceName(peerMac);
  char who[40];
  if (name.length() > 0) strlcpy(who, name.c_str(), sizeof(who));
  else snprintf(who, sizeof(who), MAC_FMT, MAC_ARGS(peerMac));
  // A counter of 0 never ends a session (PeerBootVerdict::NoCounter).
  BROADCAST_PRINTF("[ESP-NOW] %s restarted (boot #%lu): its session ended; the next message to it "
                   "opens a new one", who, (unsigned long)bootCounter);
  DEBUG_ESPNOWF("session: closed sessionId=%u with " MAC_FMT " (peer restarted)",
                (unsigned)closedId, MAC_ARGS(peerMac));
  // Frames that already wait for this peer would otherwise wait for a send
  // that kicks the handshake: start it now so they go out on the new session.
  if (waiting) (void)espnowSessionOpenInitiate(peerMac, nullptr);
  return verdict;
}

bool sessionPeerBootSeen(const uint8_t peerMac[6], uint32_t bootCounter) {
  if (!peerMac) return false;
  EspNowTxGuard g("peerBootSeen");
  if (!peerIdentityFindByMac(peerMac) || !ensurePeerRestartAllocated()) return false;
  return peerRestartBootSeen(*gPeerRestart, peerMac, bootCounter, (uint32_t)millis());
}

bool sessionUnknownFrameSeen(const uint8_t srcMac[6], const struct EspNowV4Header* h) {
  if (!srcMac || !h) return false;
  const uint32_t nowMs = (uint32_t)millis();
  UnknownSessionReply reply = UnknownSessionReply::RateLimited;
  {
    EspNowTxGuard g("sessUnknownRx");
    // Only a registry peer whose identity this device holds is answered: it
    // is the only kind that can hold a session with us, and nobody else can
    // make this device transmit by sending sealed-looking frames (an unpaired
    // or revoked device gets no hint).
    if (!espnowIsRegistryPeer(srcMac) || !peerIdentityFindByMac(srcMac)) return false;
    if (!ensurePeerRestartAllocated()) return false;
    // Id 0 is never a session (sessionFindBySessionId never matches it).
    const SessionState* s = sessionForPeer(srcMac);
    const bool idKnown = h->sessionId == 0 || (s && sessionOpenIdStale(s, h->sessionId));
    reply = peerRestartOnUnknownSession(*gPeerRestart, srcMac, idKnown, nowMs);
  }
  if (reply != UnknownSessionReply::SendHint) return false;
  V4PayloadSessionUnknown hint = {};
  hint.sessionId = h->sessionId;
  hint.frameSeq  = h->frameSeq;
  hint.msgId     = h->msgId;
  return v4_send_frame(srcMac, ESPNOW_V4_TYPE_SESSION_UNKNOWN, ESPNOW_V4_FLAG_BROADCAST_AUTH,
                       generateMessageId(), reinterpret_cast<const uint8_t*>(&hint),
                       (uint16_t)sizeof(hint), 1);
}

SessionHintVerdict sessionUnknownHintReceived(const uint8_t srcMac[6],
                                              const struct V4PayloadSessionUnknown* hint) {
  if (!srcMac || !hint) return SessionHintVerdict::NoSession;
  const uint32_t nowMs = (uint32_t)millis();
  SessionHintVerdict verdict = SessionHintVerdict::NoSession;
  {
    EspNowTxGuard g("sessUnknownHint");
    if (!ensurePeerRestartAllocated()) return SessionHintVerdict::NoSession;
    SessionState* s = sessionForPeer(srcMac);
    const bool live = sessionLiveState(s);
    verdict = peerRestartOnHint(*gPeerRestart, srcMac, live, live ? s->sessionId : 0,
                                live ? s->txSeqNext : 0, hint->sessionId, hint->frameSeq, nowMs);
    if (verdict == SessionHintVerdict::DropSession) sessionClear(s);
  }
  if (verdict != SessionHintVerdict::DropSession) {
    DEBUG_ESPNOWF("session: SESSION_UNKNOWN from " MAC_FMT " for sessionId=%u ignored (verdict %u)",
                  MAC_ARGS(srcMac), (unsigned)hint->sessionId, (unsigned)verdict);
    return verdict;
  }
  // The frame it could not open never arrived: say so now, not after the
  // 10 s ACK timeout.
  sendStatusMarkFailed(hint->msgId, srcMac);
  String name = getEspNowDeviceName(srcMac);
  char who[40];
  if (name.length() > 0) strlcpy(who, name.c_str(), sizeof(who));
  else snprintf(who, sizeof(who), MAC_FMT, MAC_ARGS(srcMac));
  BROADCAST_PRINTF("[ESP-NOW] %s no longer had the session with this device (it restarted?): "
                   "the session ended and a new one is opening; messages sent in the old one did not "
                   "arrive", who);
  (void)espnowSessionOpenInitiate(srcMac, nullptr);
  return verdict;
}

#endif  // ENABLE_ESPNOW
