// System_ESPNow_FsList.cpp — bonded-peer remote directory listing protocol
//
// See the header for design notes. This file owns:
//   - The static pending-request table (sender side)
//   - The static deferred-work slot (receiver side)
//   - VFS directory enumeration + entry serialization
//   - msgId allocation for outgoing REQ/REPLY frames

#include "System_ESPNow_FsList.h"

#if ENABLE_ESPNOW

#include <string.h>
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "System_AuthIdentity.h"   // ExecIdentityGuard, currentAuthContext
#include "System_CommandTypes.h"   // ExecReq::DeferredFn (signature for submitDeferredToCmdExec)
#include "System_Utils.h"  // submitDeferredToCmdExec
#include "System_Debug.h"
#include "System_ESPNow.h"          // generateMessageId; isBondPeerMac — the one requester FS RPC serves
#include "System_ESPNow_Tx.h"       // espnowtx::sendAead / sendAeadSync (Step 3c)
#include "System_Filesystem.h"      // filesystemReady, getPermissions
#include "System_MemUtil.h"         // ps_alloc — PSRAM-backed reply buffer (off espnow_task stack)
#include "System_Mutex.h"           // FsLockGuard
#include "System_TranscriptPathPolicy.h"
#include "System_VFS.h"             // guarded storage access and directory traversal
#include <esp_attr.h>  // EXT_RAM_BSS_ATTR

// ============================================================================
// Sender (client) side — pending request table
// ============================================================================
//
// Single pending-request table shared by all three peer-FS operations
// (LIST, STAT, GET). Each entry carries an opcode tag that picks the
// callback variant; the receive paths use that tag to fire the right
// typed callback when a reply lands.

enum FsRpcOp : uint8_t {
  FS_OP_LIST = 0,
  FS_OP_STAT = 1,
  FS_OP_GET  = 2,
};

// Union of callback variants. Only the member matching the slot's `op` is valid.
union FsRpcCallback {
  FsListReplyCallback list;
  FsStatReplyCallback stat;
  FsGetAckCallback    get;
};

struct PendingRequest {
  uint32_t  reqId;        // 0 = slot free
  uint8_t   peerMac[6];
  uint8_t   op;           // FsRpcOp
  uint32_t  deadlineMs;
  FsRpcCallback cb;
};

static PendingRequest sPending[FS_LIST_MAX_PENDING];

// Monotonic reqId allocator. Starts at 1 (0 is the "no request" sentinel).
// Wraps after 4 billion — extremely unlikely to collide with any still-
// outstanding requests by the time it wraps.
static uint32_t sNextReqId = 1;

// ============================================================================
// Receiver (peer) side — single deferred slot
// ============================================================================
//
// One deferred-work slot serves all three operations; the `op` tag tells the
// tick handler which payload type the union holds and which response to
// build. If a second request arrives while one is queued, the receiver
// sends an immediate TOO_BUSY reply rather than queueing.

struct DeferredReply {
  bool      pending;
  uint8_t   op;           // FsRpcOp — which payload union member is valid
  uint8_t   srcMac[6];
  union {
    V4PayloadFsListReq list;
    V4PayloadFsStatReq stat;
    V4PayloadFsGetReq  get;
  } req;
};

EXT_RAM_BSS_ATTR static DeferredReply sDeferred;  // PSRAM: mutex-guarded task context only (initializer dropped: .ext_ram.bss is zeroed)

// ============================================================================
// Mutex — protects sPending[] and sDeferred against concurrent access from
// espnow_task (RX handlers + tick), cmd_exec (the deferred reply builder)
// and the client tasks (httpd, OLED) that call the send API.
//
// Invariant: the mutex guards table bookkeeping only. It is never held across
// a send (espnowtx::sendAeadSync can block for seconds), VFS work or a
// callback, so every critical section is microseconds long. Holders that run
// on espnow_task keep the short bounded wait (RX must never stall); holders on
// other tasks that would leak a slot or wedge the deferred slot by giving up
// wait with portMAX_DELAY instead.
// ============================================================================
static SemaphoreHandle_t sMutex = nullptr;

namespace {
struct ScopedLock {
  bool held;
  explicit ScopedLock(TickType_t wait = pdMS_TO_TICKS(50)) : held(false) {
    if (sMutex) held = (xSemaphoreTake(sMutex, wait) == pdTRUE);
  }
  ~ScopedLock() { if (held) xSemaphoreGive(sMutex); }
};
} // namespace

// ============================================================================
// Lifecycle
// ============================================================================

void fsListInit() {
  if (sMutex) return;
  sMutex = xSemaphoreCreateMutex();
  if (!sMutex) {
    ERROR_ESPNOWF("[FSLIST] Failed to create mutex");
    return;
  }
  memset(sPending, 0, sizeof(sPending));
  memset(&sDeferred, 0, sizeof(sDeferred));
  sNextReqId = 1;
  DEBUG_ESPNOWF("[FSLIST] Initialized");
}

// ============================================================================
// Sender (client) API
// ============================================================================

// Find a free slot in the pending table. Returns index, or -1 if full.
// Lock MUST be held.
static int allocPendingSlotLocked() {
  for (int i = 0; i < FS_LIST_MAX_PENDING; i++) {
    if (sPending[i].reqId == 0) return i;
  }
  return -1;
}

// Lookup pending request by reqId. Returns index, or -1 if not found.
// Lock MUST be held.
static int findPendingByIdLocked(uint32_t reqId) {
  if (reqId == 0) return -1;
  for (int i = 0; i < FS_LIST_MAX_PENDING; i++) {
    if (sPending[i].reqId == reqId) return i;
  }
  return -1;
}

// Common slot bookkeeping shared by all three send paths. Takes the lock,
// allocates a reqId + slot, fills the per-op fields and callback, and releases
// the lock before returning the reqId (0 on no-free-slot or lock miss). The
// caller sends WITHOUT the lock: a blocked send must not stall the RX handlers
// or the cmd_exec reply runner.
static uint32_t allocPendingRequest(uint8_t op, const uint8_t peerMac[6],
                                    const FsRpcCallback& cb) {
  ScopedLock lk;
  if (!lk.held) return 0;
  int slot = allocPendingSlotLocked();
  if (slot < 0) {
    WARN_ESPNOWF("[FSLIST] No free pending slot (sender table full)");
    return 0;
  }
  uint32_t reqId = sNextReqId++;
  if (sNextReqId == 0) sNextReqId = 1;   // skip sentinel on wrap
  sPending[slot].reqId = reqId;
  memcpy(sPending[slot].peerMac, peerMac, 6);
  sPending[slot].op = op;
  sPending[slot].deadlineMs = millis() + FS_LIST_REQUEST_TIMEOUT_MS;
  sPending[slot].cb = cb;
  return reqId;
}

// Free a pending slot by reqId. Waits for the (always short) lock rather than
// giving up: a leaked slot would fire its callback from the timeout sweep for
// a request the caller already saw fail or cancelled. No-op if the reqId is
// no longer in the table.
static void freePendingSlot(uint32_t reqId) {
  ScopedLock lk(portMAX_DELAY);
  if (!lk.held) return;
  int slot = findPendingByIdLocked(reqId);
  if (slot >= 0) sPending[slot].reqId = 0;
}

// Blocking request send, called WITHOUT sMutex (see allocPendingRequest).
// On failure the slot allocated for reqId is freed and false is returned.
static bool sendPendingRequest(uint32_t reqId, const uint8_t peerMac[6], uint8_t type,
                               const void* req, uint16_t reqLen,
                               const char* opName, const char* path) {
  uint32_t msgId = generateMessageId();
  // Step 3c: httpd / OLED task caller — submitSync gives backpressure. The
  // lock is not held because the send can block ~2 × 2000 ms.
  bool sent = espnowtx::sendAeadSync(peerMac, type, 0, msgId,
                                     (const uint8_t*)req, reqLen, 1, 2000);
  if (!sent) {
    freePendingSlot(reqId);
    WARN_ESPNOWF("[FSLIST] %s send failed reqId=%u path='%s'", opName, reqId, path);
  }
  return sent;
}

// A path that does not fit the request's 128-byte field is refused here, never
// cut (a cut path names another file or folder; 1.0 step 9, F7).
static bool fsRequestPathFits(const char* path, const char* opName) {
  if (strlen(path) < sizeof(V4PayloadFsListReq::path)) return true;
  WARN_ESPNOWF("[FSLIST] %s refused: the path is longer than %u bytes", opName,
               (unsigned)(sizeof(V4PayloadFsListReq::path) - 1));
  return false;
}
static_assert(sizeof(V4PayloadFsListReq::path) == sizeof(V4PayloadFsStatReq::path) &&
              sizeof(V4PayloadFsListReq::path) == sizeof(V4PayloadFsGetReq::path),
              "one path field size for every FS request");

uint32_t fsListSendRequest(const uint8_t peerMac[6],
                           const char* path,
                           uint16_t startIndex,
                           FsListReplyCallback callback) {
  if (!peerMac || !path || !callback) return 0;
  if (!fsRequestPathFits(path, "LIST")) return 0;

  fsListInit();
  FsRpcCallback cb;
  cb.list = callback;
  uint32_t reqId = allocPendingRequest(FS_OP_LIST, peerMac, cb);
  if (reqId == 0) return 0;

  V4PayloadFsListReq req = {};
  req.reqId = reqId;
  req.startIndex = startIndex;
  req.maxEntries = FS_LIST_ENTRIES_PER_REPLY;
  strlcpy(req.path, path, sizeof(req.path));

  if (!sendPendingRequest(reqId, peerMac, ESPNOW_V4_TYPE_FS_LIST_REQ,
                          &req, sizeof(req), "LIST", path)) {
    return 0;
  }
  DEBUG_ESPNOWF("[FSLIST] Sent LIST reqId=%u path='%s' startIdx=%u", reqId, path, startIndex);
  return reqId;
}

uint32_t fsStatSendRequest(const uint8_t peerMac[6],
                           const char* path,
                           FsStatReplyCallback callback) {
  if (!peerMac || !path || !callback) return 0;
  if (!fsRequestPathFits(path, "STAT")) return 0;

  fsListInit();
  FsRpcCallback cb;
  cb.stat = callback;
  uint32_t reqId = allocPendingRequest(FS_OP_STAT, peerMac, cb);
  if (reqId == 0) return 0;

  V4PayloadFsStatReq req = {};
  req.reqId = reqId;
  strlcpy(req.path, path, sizeof(req.path));

  if (!sendPendingRequest(reqId, peerMac, ESPNOW_V4_TYPE_FS_STAT_REQ,
                          &req, sizeof(req), "STAT", path)) {
    return 0;
  }
  DEBUG_ESPNOWF("[FSLIST] Sent STAT reqId=%u path='%s'", reqId, path);
  return reqId;
}

uint32_t fsGetSendRequest(const uint8_t peerMac[6],
                          const char* path,
                          FsGetAckCallback callback) {
  if (!peerMac || !path || !callback) return 0;
  if (!fsRequestPathFits(path, "GET")) return 0;

  fsListInit();
  FsRpcCallback cb;
  cb.get = callback;
  uint32_t reqId = allocPendingRequest(FS_OP_GET, peerMac, cb);
  if (reqId == 0) return 0;

  V4PayloadFsGetReq req = {};
  req.reqId = reqId;
  strlcpy(req.path, path, sizeof(req.path));

  if (!sendPendingRequest(reqId, peerMac, ESPNOW_V4_TYPE_FS_GET_REQ,
                          &req, sizeof(req), "GET", path)) {
    return 0;
  }
  DEBUG_ESPNOWF("[FSLIST] Sent GET reqId=%u path='%s'", reqId, path);
  return reqId;
}

void fsListCancel(uint32_t reqId) {
  // Just clear reqId — the union doesn't need to be wiped; the next allocation
  // overwrites it. Future replies for the cancelled reqId find no slot and drop.
  freePendingSlot(reqId);
}

// ============================================================================
// RX bridge — sender side (reply arrives)
// ============================================================================

// The receive style of System_ESPNow_Wire.h ("Frame rules"): the receive
// table has already dropped a frame shorter than its opcode's minimum, so a
// fixed frame is complete; a longer one is read up to the fields known here,
// and what a frame lacks (a direct call off the table) reads as 0.
template <class T>
static void fsWireRead(T& out, const uint8_t* payload, uint16_t payloadLen) {
  memset(&out, 0, sizeof(T));
  const size_t n = payloadLen < sizeof(T) ? payloadLen : sizeof(T);
  if (payload && n) memcpy(&out, payload, n);
}

void fsListOnReplyReceived(const uint8_t srcMac[6],
                           const uint8_t* payload, uint16_t payloadLen) {
  // Validate the structure: header followed by entryCount entries.
  V4PayloadFsListRespHeader hdr;
  fsWireRead(hdr, payload, payloadLen);
  uint16_t expectedLen = sizeof(hdr) + (uint16_t)hdr.entryCount * sizeof(V4PayloadFsEntry);
  if (payloadLen < expectedLen) {
    WARN_ESPNOWF("[FSLIST] REPLY reqId=%u entryCount=%u: payload %u < expected %u",
                 hdr.reqId, hdr.entryCount, payloadLen, expectedLen);
    return;
  }
  if (hdr.entryCount > FS_LIST_ENTRIES_PER_REPLY) {
    WARN_ESPNOWF("[FSLIST] REPLY reqId=%u entryCount=%u exceeds cap %u — clamping",
                 hdr.reqId, hdr.entryCount, FS_LIST_ENTRIES_PER_REPLY);
    hdr.entryCount = FS_LIST_ENTRIES_PER_REPLY;
  }

  // Snapshot callback + clear slot under lock so we can fire callback without
  // holding the mutex (callback may want to call fsListSendRequest again,
  // which would deadlock with a recursive lock attempt).
  FsListReplyCallback cb = nullptr;
  {
    ScopedLock lk;
    if (!lk.held) return;
    int slot = findPendingByIdLocked(hdr.reqId);
    if (slot < 0) {
      // Unknown reqId — likely a duplicate reply or a reply for a cancelled
      // request. Drop silently; this is normal.
      return;
    }
    // Defensive: only fire if the slot's op matches what we're handling. A
    // reqId collision between LIST and STAT/GET shouldn't happen (single
    // counter) but if it ever did we'd crash on type-punning.
    if (sPending[slot].op == FS_OP_LIST) {
      cb = sPending[slot].cb.list;
      sPending[slot].reqId = 0;
    }
  }

  // The entries are copied out of the frame (one parse style, no pointer cast
  // onto the payload; 1.0 step 9) into a PSRAM array the callback reads. Up to
  // 32 x 76 bytes: never on espnow_task's stack.
  if (!cb) return;
  V4PayloadFsEntry* entries = nullptr;
  if (hdr.entryCount > 0) {
    const size_t bytes = (size_t)hdr.entryCount * sizeof(V4PayloadFsEntry);
    entries = static_cast<V4PayloadFsEntry*>(ps_alloc(bytes, AllocPref::PreferPsram, "espnow.fslist.entries"));
    if (entries) {
      memcpy(entries, payload + sizeof(hdr), bytes);
    } else {
      // The request still ends, as a failure the caller shows, not a silence.
      ERROR_MEMORYF("[FSLIST] REPLY reqId=%u: no memory for %u entries", hdr.reqId, hdr.entryCount);
      hdr.status = FS_LIST_STATUS_NOT_READY;
      hdr.entryCount = 0;
      hdr.hasMore = 0;
    }
  }

  cb(srcMac, &hdr, entries);
  free(entries);
}

// ============================================================================
// RX bridge — receiver side (request arrives, defer to tick)
// ============================================================================

// Send an immediate TOO_BUSY response of the right shape for whatever the
// incoming request was. Called when sDeferred is already occupied, when the
// module lock is not available within espnow_task's bounded wait, or when the
// cmd_exec queue refuses the job.
static void sendBusyReply(uint8_t op, const uint8_t srcMac[6],
                          const uint8_t* payload) {
  uint32_t msgId = generateMessageId();
  switch (op) {
    case FS_OP_LIST: {
      V4PayloadFsListRespHeader busy = {};
      memcpy(&busy.reqId, payload, sizeof(busy.reqId));
      busy.status = FS_LIST_STATUS_TOO_BUSY;
      // Step 3c: espnow_task RX-handler context — fire-and-forget.
      espnowtx::sendAead(srcMac, ESPNOW_V4_TYPE_FS_LIST_RESP, 0, msgId,
                         (const uint8_t*)&busy, sizeof(busy), 1);
      break;
    }
    case FS_OP_STAT: {
      V4PayloadFsStatResp busy = {};
      memcpy(&busy.reqId, payload, sizeof(busy.reqId));
      busy.status = FS_LIST_STATUS_TOO_BUSY;
      // Step 3c: espnow_task RX-handler context — fire-and-forget.
      espnowtx::sendAead(srcMac, ESPNOW_V4_TYPE_FS_STAT_RESP, 0, msgId,
                         (const uint8_t*)&busy, sizeof(busy), 1);
      break;
    }
    case FS_OP_GET: {
      V4PayloadFsGetResp busy = {};
      memcpy(&busy.reqId, payload, sizeof(busy.reqId));
      busy.status = FS_LIST_STATUS_TOO_BUSY;
      // Step 3c: espnow_task RX-handler context — fire-and-forget.
      espnowtx::sendAead(srcMac, ESPNOW_V4_TYPE_FS_GET_RESP, 0, msgId,
                         (const uint8_t*)&busy, sizeof(busy), 1);
      break;
    }
  }
}

// Forward decl — full definition further down. Called by the cmd_exec
// runner below (which is declared before processDeferredLocked in source
// order so the runner can live near captureDeferred for readability).
static void processDeferredLocked();

// Runs on cmd_exec (8 KB stack). Locks sMutex, drains the deferred slot
// via processDeferredLocked() — the same code fsListTick used to invoke from
// espnow_task, but now on the task sized to absorb the VFS/LittleFS work
// instead of espnow_task's 6656 B.
//
// THE ARG IS UNUSED. We funnel through the single global sDeferred slot; the
// "what to do" is encoded in sDeferred.op, not in the arg. submitDeferred-
// ToCmdExec's callback signature is `void(*)(void*)` so the parameter is
// declared but ignored.
//
// Reentrancy: if cmd_exec picks up this job and starts running while a
// second FS request arrives on espnow_task, the second request will either
// (a) see sDeferred.pending == true (if the lock guard is held or the slot
// hasn't been cleared yet) and emit a TOO_BUSY reply, or (b) capture into
// the slot AFTER processDeferredLocked released the lock + cleared pending,
// in which case it will submitDeferredToCmdExec a fresh job — that job runs
// after this one finishes. Single-slot serialization is preserved.
//
// Lock wait: this job is the ONLY thing that clears sDeferred.pending, and
// nothing re-queues it. A bounded wait that missed would leave the slot
// pending forever (every later request answered TOO_BUSY until reboot), so it
// waits for the lock. Every holder releases within microseconds (the mutex is
// never held across a send or VFS work), so the wait is short.
static void runDeferredFsOpOnCmdExec(void* arg) {
  (void)arg;
  if (!sMutex) return;
  ScopedLock lk(portMAX_DELAY);
  if (!lk.held) return;
  processDeferredLocked();
}

// Common deferred-slot capture for any incoming request opcode. Verifies
// the payload size, copies into the union member matching `op`, sets the
// op tag, returns. If the deferred slot is already busy, fires a TOO_BUSY
// reply immediately from this espnow_task RX-handler context (a small
// fire-and-forget single-frame send is acceptable here).
static void captureDeferred(uint8_t op, const uint8_t srcMac[6],
                            const uint8_t* payload, uint16_t payloadLen,
                            uint16_t expectedSize) {
  // The receive table drops a request shorter than its opcode's minimum
  // (expectedSize); this check only guards a direct call.
  if (payloadLen < expectedSize) return;
  fsListInit();
  ScopedLock lk;
  if (!lk.held) {
    // espnow_task must not wait longer. Answer BUSY so the peer retries now
    // instead of waiting out its 5 s request timeout.
    sendBusyReply(op, srcMac, payload);
    return;
  }

  if (sDeferred.pending) {
    sendBusyReply(op, srcMac, payload);
    return;
  }

  memcpy(sDeferred.srcMac, srcMac, 6);
  sDeferred.op = op;
  // Copy into the right union member. The op tag tells the tick handler
  // which member to read.
  switch (op) {
    case FS_OP_LIST:
      memcpy(&sDeferred.req.list, payload, sizeof(sDeferred.req.list));
      sDeferred.req.list.path[sizeof(sDeferred.req.list.path) - 1] = '\0';
      DEBUG_ESPNOWF("[FSLIST] Deferred LIST reqId=%u path='%s'",
                    sDeferred.req.list.reqId, sDeferred.req.list.path);
      break;
    case FS_OP_STAT:
      memcpy(&sDeferred.req.stat, payload, sizeof(sDeferred.req.stat));
      sDeferred.req.stat.path[sizeof(sDeferred.req.stat.path) - 1] = '\0';
      DEBUG_ESPNOWF("[FSLIST] Deferred STAT reqId=%u path='%s'",
                    sDeferred.req.stat.reqId, sDeferred.req.stat.path);
      break;
    case FS_OP_GET:
      memcpy(&sDeferred.req.get, payload, sizeof(sDeferred.req.get));
      sDeferred.req.get.path[sizeof(sDeferred.req.get.path) - 1] = '\0';
      DEBUG_ESPNOWF("[FSLIST] Deferred GET reqId=%u path='%s'",
                    sDeferred.req.get.reqId, sDeferred.req.get.path);
      break;
  }
  sDeferred.pending = true;

  // Hand the deferred work off to cmd_exec. This used to run in fsListTick()
  // on espnow_task and overflowed it: VFS::openGuarded + LittleFS directory
  // iteration (plus, at the time, a 2.5 KB reply buffer on the stack) do not fit
  // in espnow_task's 6656 B, and espnow_task's whole job is draining the RX ring
  // fast. cmd_exec has 8 KB and exists for exactly this heavy crypto/FS work
  // — it's where SESSION_OPEN/CONFIRM defer to as well. See the "THREADING /
  // DEFERRAL RULE (Seam 2 invariant)" block above the v4 handler table in
  // System_ESPNow.cpp for the general rule.
  //
  // On submit failure (queue full) we send a TOO_BUSY response synchronously
  // and clear the pending flag so the peer can retry instead of waiting
  // for a reply that will never come.
  if (!submitDeferredToCmdExec(runDeferredFsOpOnCmdExec, nullptr)) {
    WARN_ESPNOWF("[FSLIST] cmd_exec queue full — sending BUSY for op=%u", op);
    sendBusyReply(op, srcMac, payload);
    sDeferred.pending = false;
  }
}

void fsListOnRequestReceived(const uint8_t srcMac[6],
                             const uint8_t* payload, uint16_t payloadLen) {
  captureDeferred(FS_OP_LIST, srcMac, payload, payloadLen,
                  sizeof(V4PayloadFsListReq));
}

void fsStatOnRequestReceived(const uint8_t srcMac[6],
                             const uint8_t* payload, uint16_t payloadLen) {
  captureDeferred(FS_OP_STAT, srcMac, payload, payloadLen,
                  sizeof(V4PayloadFsStatReq));
}

void fsGetOnRequestReceived(const uint8_t srcMac[6],
                            const uint8_t* payload, uint16_t payloadLen) {
  captureDeferred(FS_OP_GET, srcMac, payload, payloadLen,
                  sizeof(V4PayloadFsGetReq));
}

// ============================================================================
// Reply / ack receivers — match reqId, fire typed callback
// ============================================================================

void fsStatOnReplyReceived(const uint8_t srcMac[6],
                           const uint8_t* payload, uint16_t payloadLen) {
  V4PayloadFsStatResp reply;
  fsWireRead(reply, payload, payloadLen);

  FsStatReplyCallback cb = nullptr;
  {
    ScopedLock lk;
    if (!lk.held) return;
    int slot = findPendingByIdLocked(reply.reqId);
    if (slot < 0 || sPending[slot].op != FS_OP_STAT) return;
    cb = sPending[slot].cb.stat;
    sPending[slot].reqId = 0;
  }
  if (cb) cb(srcMac, &reply);
}

void fsGetOnAckReceived(const uint8_t srcMac[6],
                        const uint8_t* payload, uint16_t payloadLen) {
  V4PayloadFsGetResp ack;
  fsWireRead(ack, payload, payloadLen);

  FsGetAckCallback cb = nullptr;
  {
    ScopedLock lk;
    if (!lk.held) return;
    int slot = findPendingByIdLocked(ack.reqId);
    if (slot < 0 || sPending[slot].op != FS_OP_GET) return;
    cb = sPending[slot].cb.get;
    sPending[slot].reqId = 0;
  }
  if (cb) cb(srcMac, &ack);
}

// ============================================================================
// Reply builder — runs on cmd_exec (see runDeferredFsOpOnCmdExec)
// ============================================================================

// ============================================================================
// Per-op deferred work (LIST / STAT / GET). Called by processDeferredLocked
// WITHOUT holding sMutex — the dispatcher releases the mutex before invoking
// these so a slow VFS read or send doesn't block other API calls.
// ============================================================================

// Forward decls.
static void processListDeferred(const uint8_t srcMac[6], const V4PayloadFsListReq& req);
static void processStatDeferred(const uint8_t srcMac[6], const V4PayloadFsStatReq& req);
static void processGetDeferred(const uint8_t srcMac[6], const V4PayloadFsGetReq& req);

// Dispatcher. Lock is HELD on entry; we release before per-op work and
// re-acquire on the way out so the caller sees consistent state.
static void processDeferredLocked() {
  if (!sDeferred.pending) return;

  uint8_t op = sDeferred.op;
  uint8_t srcMac[6];
  memcpy(srcMac, sDeferred.srcMac, 6);

  // Snapshot the appropriate union member before clearing — sDeferred is
  // about to be freed for the next request.
  union {
    V4PayloadFsListReq list;
    V4PayloadFsStatReq stat;
    V4PayloadFsGetReq  get;
  } req;
  switch (op) {
    case FS_OP_LIST: req.list = sDeferred.req.list; break;
    case FS_OP_STAT: req.stat = sDeferred.req.stat; break;
    case FS_OP_GET:  req.get  = sDeferred.req.get;  break;
  }
  sDeferred.pending = false;

  xSemaphoreGive(sMutex);

  switch (op) {
    case FS_OP_LIST: processListDeferred(srcMac, req.list); break;
    case FS_OP_STAT: processStatDeferred(srcMac, req.stat); break;
    case FS_OP_GET:  processGetDeferred(srcMac, req.get);   break;
  }

  xSemaphoreTake(sMutex, portMAX_DELAY);
}

// FS RPC authenticates a device peer, not an account. The identity it serves
// under must not grant access to user-private transcripts (including FAT
// aliases).
static bool fsRpcPathAllowed(const char* rawPath) {
  String normalized;
  return normalizeFsPath(String(rawPath), normalized)
      && TranscriptPathPolicy::classify(normalized.c_str()).kind
          == TranscriptPathPolicy::Kind::Outside;
}

// FS RPC serves one requester: the bonded peer, while the bond session that
// authenticates it is live. It runs under the reserved bond identity, which the
// filesystem resolves to SUPER for the life of that session and to nobody
// otherwise (System_Filesystem.cpp resolveRole, kBondAdminUser) — the tier the
// bonded peer already holds for `remote:files`. Any other paired peer is refused
// before an identity is installed or the filesystem is touched; a peer that is
// not bonded fetches files with espnowbrowse/espnowfetch, which the target
// authorizes as the supplied account.
static bool fsRpcRequesterIdentity(const uint8_t srcMac[6], AuthContext& out) {
#if ENABLE_BONDED_MODE
  if (!isBondPeerMac(srcMac)) return false;
  if (!isBondSessionTokenValid()) return false;
  out.transport = SOURCE_ESPNOW;
  out.user      = kBondAdminUser;
  out.path      = "/espnow/fs";
  char ip[28];
  snprintf(ip, sizeof(ip), "espnow:" MAC_FMT,
           MAC_ARGS(srcMac));
  out.ip     = ip;        // same stamp as the bonded CMD path (v4_handle_cmd)
  out.sid    = "";
  out.opaque = nullptr;
  out.scope  = "";        // unconfined: the SUPER-while-bonded rule is the boundary
  return true;
#else
  (void)srcMac; (void)out;
  return false;
#endif
}

static void processListDeferred(const uint8_t srcMac[6], const V4PayloadFsListReq& req) {
  // Reply runs on cmd_exec (8 KB stack — see runDeferredFsOpOnCmdExec).
  // The reply buffer is 140 + 32*76 = 2572 B — nearly a third of that stack, so
  // PSRAM-allocating it is not just tidiness:
  //   (1) Stack headroom for VFS::openGuarded + LittleFS recursive directory
  //       iteration internals (LittleFS uses substantial stack for path
  //       resolution + per-entry metadata reads).
  //   (2) Defense in depth — if a future change re-introduces the espnow_task
  //       dispatch path, having the buffer already off-stack prevents a
  //       recurrence of the FS_LIST stack-overflow class of bug.
  // ps_alloc prefers PSRAM (~8 MB) but falls back to DRAM if PSRAM is full;
  // either way the allocation is off-task-stack. On alloc failure we send
  // a NOT_READY reply via a tiny on-stack header (acceptable — header alone
  // is ~140 B, no entry array needed for an error reply).
  const size_t kReplyBufSize = sizeof(V4PayloadFsListRespHeader)
                             + FS_LIST_ENTRIES_PER_REPLY * sizeof(V4PayloadFsEntry);
  uint8_t* replyBuf = (uint8_t*)ps_alloc(kReplyBufSize, AllocPref::PreferPsram,
                                         "fslist.reply");
  if (!replyBuf) {
    ERROR_MEMORYF("[FSLIST] ps_alloc(%zu) failed — sending NOT_READY for reqId=%u",
                  kReplyBufSize, req.reqId);
    V4PayloadFsListRespHeader errHdr = {};
    errHdr.reqId  = req.reqId;
    errHdr.status = FS_LIST_STATUS_NOT_READY;
    strlcpy(errHdr.path, req.path, sizeof(errHdr.path));
    uint32_t errMsgId = generateMessageId();
    // Step 3c: cmd_exec context (deferred handler).
    espnowtx::sendAeadSync(srcMac, ESPNOW_V4_TYPE_FS_LIST_RESP, 0, errMsgId,
                           (const uint8_t*)&errHdr, sizeof(errHdr), 1, 2000);
    return;
  }
  V4PayloadFsListRespHeader* hdr = (V4PayloadFsListRespHeader*)replyBuf;
  V4PayloadFsEntry* entries =
      (V4PayloadFsEntry*)(replyBuf + sizeof(V4PayloadFsListRespHeader));
  AuthContext peerCtx{};
  const bool served = fsRpcRequesterIdentity(srcMac, peerCtx);

  memset(replyBuf, 0, kReplyBufSize);
  hdr->reqId = req.reqId;
  strlcpy(hdr->path, req.path, sizeof(hdr->path));

  if (!filesystemReady) {
    hdr->status = FS_LIST_STATUS_NOT_READY;
    goto send_reply;
  }

  {
    // Served under the bond identity (see fsRpcRequesterIdentity): only the
    // bonded peer with a live bond session reads here, and the filesystem
    // decides what that identity may see. Everyone else is refused before an
    // identity is installed; the transcript policy is checked in front of it.
    if (!served) {
      WARN_ESPNOWF("[FSLIST] LIST reqId=%u refused: requester is not the bonded peer with a live session", req.reqId);
      hdr->status = FS_LIST_STATUS_PERM_DENIED;
      goto send_reply;
    }
    if (!fsRpcPathAllowed(req.path)) {
      hdr->status = FS_LIST_STATUS_PERM_DENIED;
      goto send_reply;
    }
    ExecIdentityGuard identity(peerCtx);
    const AuthContext& ctx = currentAuthContext();
    String dirPath = VFS::normalize(req.path);

    // existsGuarded + isDirectory check
    if (!VFS::existsGuarded(dirPath, ctx)) {
      hdr->status = FS_LIST_STATUS_NOT_FOUND;
      goto send_reply;
    }

    {
      FsLockGuard guard("fslist.reply");
      File dir = VFS::openGuarded(dirPath, "r", ctx);
      if (!dir) {
        hdr->status = FS_LIST_STATUS_PERM_DENIED;
        goto send_reply;
      }
      if (!dir.isDirectory()) {
        dir.close();
        hdr->status = FS_LIST_STATUS_NOT_A_DIR;
        goto send_reply;
      }

      // Phase 1: iterate the directory and count + capture entries past
      // startIndex up to FS_LIST_ENTRIES_PER_REPLY.
      uint16_t skip = req.startIndex;
      uint16_t emit = 0;
      uint16_t total = 0;
      uint16_t cap = req.maxEntries > FS_LIST_ENTRIES_PER_REPLY
                         ? FS_LIST_ENTRIES_PER_REPLY
                         : req.maxEntries;

      // VFS supplies virtual mounts first and translates backend entry names.
      // Hidden-file policy and wire pagination remain local to this protocol.
      VFS::DirectoryReader reader(dir, dirPath);
      VFS::DirectoryEntry entry;
      while (reader.next(entry)) {
        if (!entry.isVirtual && entry.name.startsWith(".")) continue;

        if (total >= skip && emit < cap) {
          V4PayloadFsEntry& e = entries[emit++];
          // A name over the field is cut for display and flagged, so the
          // requester does not offer to open it under the cut text.
          if (strlcpy(e.name, entry.name.c_str(), sizeof(e.name)) >= sizeof(e.name)) {
            e.flags |= FS_ENTRY_FLAG_NAME_CUT;
          }
          e.isFolder = entry.isFolder ? 1 : 0;
          e.size = e.isFolder ? 0 : (uint32_t)entry.size;
          // Permission metadata belongs to the real path, even when the wire
          // field is too short to carry its entire leaf name.
          e.perms = getPermissions(entry.path, ctx);
        }
        total++;
      }
      dir.close();

      hdr->status = FS_LIST_STATUS_OK;
      hdr->entryCount = (uint8_t)emit;
      hdr->totalEntries = total;
      hdr->hasMore = (skip + emit < total) ? 1 : 0;
      hdr->nextStartIndex = (uint16_t)(skip + emit);
    }
  }

send_reply: ;
  uint16_t payloadLen = sizeof(V4PayloadFsListRespHeader)
                      + (uint16_t)hdr->entryCount * sizeof(V4PayloadFsEntry);
  uint32_t msgId = generateMessageId();
  // Step 3c: cmd_exec context (deferred handler). The 3000 ms bound covers a
  // single-frame send only. A REPLY with a full entry list is 2572 B (140 B
  // header + 32 × 76 B), so it fragments (13 fragments at 200 B each) and runs
  // its fragment/ACK loop here on cmd_exec (System_ESPNow_Tx.h, MULTI-FRAME).
  bool sent = espnowtx::sendAeadSync(srcMac, ESPNOW_V4_TYPE_FS_LIST_RESP, 0, msgId,
                                     replyBuf, payloadLen, 1, 3000);
  DEBUG_ESPNOWF("[FSLIST] Sent LIST REPLY reqId=%u status=%u entries=%u/%u hasMore=%u sent=%d",
                hdr->reqId, hdr->status, hdr->entryCount, hdr->totalEntries,
                hdr->hasMore, (int)sent);
  // ps_alloc'd reply buffer — free here so heap (PSRAM or DRAM fallback)
  // isn't held across the next deferred request. v4_send_payload_smart
  // copies the payload into its own fragmentation buffers, so the original
  // can be freed immediately after the send call returns.
  free(replyBuf);
}

// ----------------------------------------------------------------------------
// STAT — return total/used/free bytes for the storage backing a path.
// ----------------------------------------------------------------------------
// Path resolution picks the storage tier:
//   - "/sd" or "/sd/..." → SDCARD
//   - everything else    → LITTLEFS (the root tier)
// VFS::getStats does the underlying capacity calls; we just translate to
// the wire payload.

static void processStatDeferred(const uint8_t srcMac[6], const V4PayloadFsStatReq& req) {
  V4PayloadFsStatResp reply = {};
  reply.reqId = req.reqId;
  strlcpy(reply.path, req.path, sizeof(reply.path));
  AuthContext peerCtx{};
  const bool served = fsRpcRequesterIdentity(srcMac, peerCtx);

  if (!filesystemReady) {
    reply.status = FS_LIST_STATUS_NOT_READY;
    goto send_stat;
  }

  {
    if (!served) {
      WARN_ESPNOWF("[FSLIST] STAT reqId=%u refused: requester is not the bonded peer with a live session", req.reqId);
      reply.status = FS_LIST_STATUS_PERM_DENIED;
      goto send_stat;
    }
    if (!fsRpcPathAllowed(req.path)) {
      reply.status = FS_LIST_STATUS_PERM_DENIED;
      goto send_stat;
    }
    // Every served op runs as the requester, STAT included (VFS::getStats
    // itself is not identity-guarded).
    ExecIdentityGuard identity(peerCtx);
    VFS::StorageType tier = VFS::getStorageType(req.path);
    if (tier == VFS::SDCARD && !VFS::isSdAvailable()) {
      reply.status = FS_LIST_STATUS_NOT_FOUND;
      goto send_stat;
    }
    uint64_t total = 0, used = 0, free = 0;
    if (!VFS::getStats(tier, total, used, free)) {
      reply.status = FS_LIST_STATUS_IO_ERROR;
      goto send_stat;
    }
    reply.status         = FS_LIST_STATUS_OK;
    reply.totalBytes     = total;
    reply.usedBytes      = used;
    reply.freeBytes      = free;
    reply.percentUsedX10 = (total > 0)
        ? (uint16_t)((used * 1000ULL + total / 2) / total)  // round to nearest 0.1%
        : 0;
  }

send_stat: ;
  uint32_t msgId = generateMessageId();
  // Step 3c: cmd_exec context (deferred handler).
  bool sent = espnowtx::sendAeadSync(srcMac, ESPNOW_V4_TYPE_FS_STAT_RESP, 0, msgId,
                                     (const uint8_t*)&reply, sizeof(reply), 1, 2000);
  DEBUG_ESPNOWF("[FSLIST] Sent STAT REPLY reqId=%u status=%u used=%llu/%llu pct=%u sent=%d",
                reply.reqId, reply.status,
                (unsigned long long)reply.usedBytes,
                (unsigned long long)reply.totalBytes,
                reply.percentUsedX10, (int)sent);
}

// ----------------------------------------------------------------------------
// GET — validate the requested file, ACK the request (with size), then
// kick the existing FILE_START/DATA/END pipeline to send it to the caller.
// ----------------------------------------------------------------------------
// The ACK lets the caller surface NOT_FOUND/PERM_DENIED synchronously; the
// FILE_* transfer that follows is async and lands the file via the existing
// receive path (System_ESPNow_Files).

// The longest name the requester's inbox stores: the same rule its FILE_START
// check applies (one LittleFS path component, below the wire's limit). Every
// board builds from the same config, so this side's value is the requester's.
#ifdef CONFIG_LITTLEFS_OBJ_NAME_LEN
static constexpr size_t kFsGetInboxNameMax = (CONFIG_LITTLEFS_OBJ_NAME_LEN - 1) < ESPNOW_V4_FILE_NAME_MAX
                                                 ? (size_t)(CONFIG_LITTLEFS_OBJ_NAME_LEN - 1)
                                                 : (size_t)ESPNOW_V4_FILE_NAME_MAX;
#else
static constexpr size_t kFsGetInboxNameMax = 63;
#endif

static void processGetDeferred(const uint8_t srcMac[6], const V4PayloadFsGetReq& req) {
  V4PayloadFsGetResp ack = {};
  ack.reqId = req.reqId;
  strlcpy(ack.path, req.path, sizeof(ack.path));
  AuthContext peerCtx{};
  const bool served = fsRpcRequesterIdentity(srcMac, peerCtx);

  if (!filesystemReady) {
    ack.status = FS_LIST_STATUS_NOT_READY;
    goto send_ack;
  }

  {
    if (!served) {
      WARN_ESPNOWF("[FSLIST] GET reqId=%u refused: requester is not the bonded peer with a live session", req.reqId);
      ack.status = FS_LIST_STATUS_PERM_DENIED;
      goto send_ack;
    }
    if (!fsRpcPathAllowed(req.path)) {
      ack.status = FS_LIST_STATUS_PERM_DENIED;
      goto send_ack;
    }
    ExecIdentityGuard identity(peerCtx);
    const AuthContext& ctx = currentAuthContext();
    String filePath = VFS::normalize(req.path);

    if (!VFS::existsGuarded(filePath, ctx)) {
      ack.status = FS_LIST_STATUS_NOT_FOUND;
      goto send_ack;
    }

    {
      FsLockGuard guard("fsget.size_probe");
      File f = VFS::openGuarded(filePath, "r", ctx);
      if (!f) {
        ack.status = FS_LIST_STATUS_PERM_DENIED;
        goto send_ack;
      }
      if (f.isDirectory()) {
        f.close();
        // Reuse NOT_A_DIR semantically inverted — caller wanted a file but
        // got a directory. We don't have a NOT_A_FILE code; PERM_DENIED is
        // misleading. Reuse NOT_A_DIR (status code 2) which is the inverse;
        // the wire docs say it means "type mismatch on the path".
        ack.status = FS_LIST_STATUS_NOT_A_DIR;
        goto send_ack;
      }
      ack.fileSize = (uint32_t)f.size();
      f.close();
    }
    // The requester's inbox takes a name of at most kFsGetInboxNameMax bytes
    // (63 on the shipped images; 1.0 step 7 refuses a longer one at
    // FILE_START): say so now, not after an OK the transfer cannot keep.
    {
      const int slash = filePath.lastIndexOf('/');
      const size_t baseLen = filePath.length() - (size_t)(slash + 1);
      if (baseLen == 0 || baseLen > kFsGetInboxNameMax) {
        ack.status = FS_LIST_STATUS_TOO_LARGE;
        goto send_ack;
      }
    }
    ack.status = FS_LIST_STATUS_OK;
  }

send_ack: ;
  uint32_t msgId = generateMessageId();
  // Step 3c: cmd_exec context (deferred handler).
  espnowtx::sendAeadSync(srcMac, ESPNOW_V4_TYPE_FS_GET_RESP, 0, msgId,
                         (const uint8_t*)&ack, sizeof(ack), 1, 2000);
  DEBUG_ESPNOWF("[FSLIST] Sent GET ACK reqId=%u status=%u fileSize=%u",
                ack.reqId, ack.status, ack.fileSize);

  // Initiate the actual file transfer if the ACK was OK. sendFileToMacResult
  // is synchronous: FILE_START waits for its ACK, the chunks are paced, then
  // it waits up to 10 s for the requester's FILE_RESULT (1.0 step 7), so this
  // blocks for several seconds on large files. Runs on cmd_exec (deferred
  // from espnow_task via submitDeferredToCmdExec — see
  // runDeferredFsOpOnCmdExec) which leaves espnow_task free to drain RX —
  // including the FILE_RESULT and any FILE_CANCEL for this very send. The
  // outcome is logged here; the requester itself knows it from its own
  // receive (its history line, the web page's fetch poller, the OLED toast).
  if (ack.status == FS_LIST_STATUS_OK) {
    // `served` is necessarily true here. sendFileToMac re-resolves the role
    // at transfer time (canRead under the installed identity), so a bond
    // session that ended between ACK and transfer is refused by the
    // filesystem.
    ExecIdentityGuard identity(peerCtx);
    String filePath = VFS::normalize(req.path);
    const FileSendOutcome out = sendFileToMacResult(srcMac, filePath);
    DEBUG_ESPNOWF("[FSLIST] GET transfer for reqId=%u path='%s': %s%s%s",
                  req.reqId, filePath.c_str(), fileSendResultWord(out.result),
                  out.why && out.why[0] ? ", " : "", out.why ? out.why : "");
  }
}

// ============================================================================
// Tick — process deferred replies, sweep timed-out senders
// ============================================================================

void fsListTick() {
  if (!sMutex) return;
  ScopedLock lk;
  if (!lk.held) return;

  // NOTE: deferred reply work used to be processed here — that path overflowed
  // espnow_task's 6656 B stack on the LIST reply (2.5 KB stack buffer + VFS +
  // LittleFS dir iteration). Capture now hands off to cmd_exec via
  // submitDeferredToCmdExec at the end of captureDeferred() — see the comment
  // there. This tick now only sweeps SENDER-side timeouts.

  // (2) Timeout sweep on pending sender requests
  uint32_t now = millis();
  for (int i = 0; i < FS_LIST_MAX_PENDING; i++) {
    if (sPending[i].reqId == 0) continue;
    if ((int32_t)(now - sPending[i].deadlineMs) < 0) continue;

    // Expired — fire the per-op callback with a synthesized IO_ERROR. We
    // snapshot fields and clear the slot before firing so a callback that
    // re-issues the request can grab a fresh slot without recursion.
    uint32_t expReqId = sPending[i].reqId;
    uint8_t expMac[6];
    memcpy(expMac, sPending[i].peerMac, 6);
    uint8_t op = sPending[i].op;
    FsListReplyCallback listCb = nullptr;
    FsStatReplyCallback statCb = nullptr;
    FsGetAckCallback    getCb  = nullptr;
    switch (op) {
      case FS_OP_LIST: listCb = sPending[i].cb.list; break;
      case FS_OP_STAT: statCb = sPending[i].cb.stat; break;
      case FS_OP_GET:  getCb  = sPending[i].cb.get;  break;
    }
    sPending[i].reqId = 0;

    xSemaphoreGive(sMutex);
    if (listCb) {
      V4PayloadFsListRespHeader err = {};
      err.reqId = expReqId;
      err.status = FS_LIST_STATUS_IO_ERROR;
      listCb(expMac, &err, nullptr);
    } else if (statCb) {
      V4PayloadFsStatResp err = {};
      err.reqId = expReqId;
      err.status = FS_LIST_STATUS_IO_ERROR;
      statCb(expMac, &err);
    } else if (getCb) {
      V4PayloadFsGetResp err = {};
      err.reqId = expReqId;
      err.status = FS_LIST_STATUS_IO_ERROR;
      getCb(expMac, &err);
    }
    DEBUG_ESPNOWF("[FSLIST] Timed out reqId=%u op=%u", expReqId, op);
    // Bounded like every wait on espnow_task; on a miss the next tick sweeps
    // the rest.
    lk.held = (xSemaphoreTake(sMutex, pdMS_TO_TICKS(50)) == pdTRUE);
    if (!lk.held) return;
  }
}

#endif // ENABLE_ESPNOW
