#ifndef SYSTEM_ESPNOW_FILES_H
#define SYSTEM_ESPNOW_FILES_H

// ============================================================================
// ESP-NOW V4 Phase 4 — concurrent file-transfer slots.
//
// Replaces the original single-flight `gActiveFileTransfer*` + global
// `gFileTransferLocked` flag with a 4-slot table. Each slot tracks an
// independent in-progress transfer keyed by (peerMac, transferId). Multiple
// peers can upload simultaneously; same-destination-path conflicts are
// rejected; timed-out slots get reclaimed by a periodic sweep.
//
// Scope decisions:
//
// - HYBRID size-routed receive (Phase A/B). Files <= kFileSlotMaxFileSize (128 KB)
//   are buffered WHOLE in PSRAM and written once at FILE_END — the original,
//   unchanged path; small bond config files (_settings_out.json, automations.json)
//   always land here and keep their in-RAM FILE_END processing. Files LARGER than
//   that STREAM to a .part file on flash, bounded by flash, not PSRAM. espnow_task
//   only memcpy's each chunk into a 4 KB double-buffer; a filled buffer is handed to
//   cmd_exec (via submitDeferredToCmdExec), which does the actual flash write —
//   so the RX drain is never blocked on flash (the single-task inline-flush variant
//   dropped chunks at ~87 when an erase stalled RX). This is purely additive:
//   anything that worked at <= 128 KB behaves byte-for-byte as before; only
//   previously-rejected big files take the new path. See
//   docs/ESPNOW_FILE_STREAMING_PHASE_A.md.
//
// - 1.0 step 7 (the Q26 layout, DESIGN 3.6): a transfer is named by the
//   transferId FILE_START carries; every frame has its own msgId. FILE_START is
//   answered on its ACK (a refusal names the reason: no slot, too large, ...).
//   Every transfer the receiver accepted ends with one FILE_RESULT {transferId,
//   status, bytesStored}: 0 once the file is renamed into place (or a bond answer
//   processed), else why not (incomplete, crc_mismatch, io_error). The last
//   results are remembered (fileSlotsRememberResult) so a copy of FILE_END that
//   comes after the slot was released is answered with the same FILE_RESULT.
//   FILE_CANCEL (115) still stops a sender's pump mid-transfer (a gap, a chunk
//   for a transfer the receiver does not have, the 30 s timeout), and from the
//   sender it frees the receiver's slot. FILE_PROGRESS (114) remains reserved.
//
// - Boot-time cleanup: deletes /espnow/received/.part-* on init (orphaned RAM-path
//   staging temps AND streaming .part files from a transfer that died mid-flight).
//
// - Slot-table mutex: FILE_START / FILE_DATA / FILE_END all run INLINE on espnow_task
//   (the RX drain), so within a transfer the frames are serialized by that single
//   task. The timeout sweep runs on the heartbeat task and the slot table is shared,
//   so a single mutex protects allocation / find / release. In STREAMING mode the
//   actual .part writes (and all teardown) run on cmd_exec, never espnow_task;
//   the mutex guards the buffer/FIFO metadata while the flash write happens outside
//   it, and a streaming slot is only ever freed by its cmd_exec finalize/abort job
//   (RECEIVING → COMPLETING → FREE), so the sweep never closes a handle mid-write.
//   The mutex is never held across filesystem work or a wait for the filesystem
//   lock — teardown included — so a hold is a few memory operations long. The
//   per-frame receive path keeps a short bounded wait and reports a miss as BUSY
//   (never as "no such transfer"); cmd_exec jobs and the release / finalize
//   hand-off wait for the lock. Details: FileSlotsLockGuard in the .cpp.
// ============================================================================

#include "System_BuildConfig.h"

#if ENABLE_ESPNOW

#include <stdint.h>
#include <stddef.h>

// Opaque to callers — the implementation owns the layout.
struct FileTransferSlot;

// Slot states, exposed for diagnostics CLI.
enum FileSlotState : uint8_t {
  FILE_SLOT_FREE       = 0,
  FILE_SLOT_RECEIVING  = 1,
  FILE_SLOT_COMPLETING = 2,  // FILE_END arrived, processing on cmd_exec
  FILE_SLOT_FAILED     = 3,
};

// Reason codes for fileSlotsAllocate failure (set in *errOut).
// (PATH_BUSY was removed in the integrity pass: a same-peer same-name FILE_START
// now supersedes the stale transfer instead of being rejected against it, and
// different peers never conflicted in the first place — destinations are
// per-peer directories.)
constexpr const char* kFileSlotErrBusy     = "BUSY";       // all slots in use
constexpr const char* kFileSlotErrBadArgs  = "BAD_ARGS";   // size/chunk params invalid
constexpr const char* kFileSlotErrAlloc    = "ALLOC";      // PSRAM alloc failed
constexpr const char* kFileSlotErrTooBig   = "TOO_BIG";    // exceeds per-file budget
// FILE-3: LittleFS has no room for the file above the log reserve
// (VFS::admitBulkWrite). The caller answers it like every other allocation
// error, with FILE_CANCEL_REJECTED: no new frame, no new reason on the wire.
constexpr const char* kFileSlotErrStorage  = "NO_SPACE";

// The longest file name a slot keeps: FILE_START's nameLen limit (F7; equal to
// ESPNOW_V4_FILE_NAME_MAX, asserted in System_ESPNow.cpp). A longer name is
// refused at FILE_START (kTooLarge), never cut.
constexpr size_t kFileSlotNameMax = 96;

// Per-file PSRAM cap for the whole-file-in-PSRAM receive path. 128 KB; with 4 slots
// that's 512 KB peak PSRAM — fine on an 8 MB part.
//
// This is a ROUTING boundary, not a transfer ceiling: files over it are not rejected,
// they stream to flash instead (see kFileSlotMaxStreamSize below, which IS the hard
// ceiling and is what the sender pre-checks in cmd_espnow_sendfile). So raising this
// does not admit bigger transfers — it only moves more files onto the path that costs
// fileSize bytes of PSRAM per slot. 4 slots × the new value is the peak you're buying.
// The direction that helps is DOWN.
constexpr uint32_t kFileSlotMaxFileSize = 131072;

// Files LARGER than kFileSlotMaxFileSize are STREAMED chunk-by-chunk straight to
// a .part file on flash (no whole-file PSRAM buffer) — Phase A. Files <= the cap
// still use the original whole-file-in-PSRAM path, UNCHANGED, so the small config
// files the bond layer parses in RAM (_settings_out.json, automations.json, …) are
// never affected (they're always well under 128 KB → always the RAM path).
// Streaming is bounded by free flash; this is a sanity ceiling (and stays under the
// 16-bit chunk-count limit of ~13 MB). Per-file RAM in streaming mode is just two
// 4 KB double-buffers, regardless of file size.
constexpr uint32_t kFileSlotMaxStreamSize = 4u * 1024u * 1024u;  // 4 MB sanity ceiling

// Stale-slot reclaim threshold. No frame received in this window → drop.
constexpr uint32_t kFileSlotTimeoutMs = 30000;

// The files of the bond's own sync: the partner's settings, manifest and
// schema (parsed in RAM, never stored as received files) and its automation
// list, which sendBondSettings sends after the settings on every resync. They
// arrive from the bond partner while bond mode is on, every time the
// partner's settings change. Such a file is not a file a person sent: its
// arrival raises no file_rx / file_rx_failed event (which eventpush would
// carry to the mesh master), no message-history line and no toast, only a
// debug line (logFileTransferEvent). The same name from any other device, or
// with bond mode off, is an ordinary received file.
inline bool fileRxIsBondSync(bool bondModeOn, bool fromBondPartner, const char* filename) {
  if (!bondModeOn || !fromBondPartner || !filename) return false;
  static const char* const kNames[] = { "_settings_out.json", "_manifest_out.json", "_schema_out.json",
                                        "automations.json" };
  for (const char* name : kNames) {
    const char* a = name;
    const char* b = filename;
    while (*a && *a == *b) { ++a; ++b; }
    if (*a == '\0' && *b == '\0') return true;
  }
  return false;
}

// One-time allocation of the gFileSlots table in PSRAM + the slot-table mutex.
// Idempotent. Returns false on allocation failure (caller should disable
// file-transfer functionality).
bool fileSlotsInit();

// Boot-time cleanup. Walks /espnow/received and deletes files whose basename
// starts with ".part-" — staging temps left over from a previous boot that
// crashed mid-transfer (both the RAM path's ".part-<mac>-<hash>-<transferId>" and
// streaming's ".part-strm-<mac>-<hash>-<slot>"; also sweeps the older
// older id-keyed names from
// pre-integrity-pass firmware, since the prefix match doesn't care about the
// suffix). Idempotent; safe to call before any transfer activity.
void fileSlotsBootCleanup();

// Allocate a slot for a new incoming FILE_START. Returns nullptr if no
// slot is available; *errOut (if non-null) is set to a static reason string
// (one of the kFileSlotErr* constants).
//
// Conflict handling (integrity pass): a FILE_START from the SAME peer whose
// transferId OR filename-hash matches an active slot supersedes that slot — the
// old transfer is dead (a sender-side retry with a fresh transferId, or a hash
// collision; both mean the old stream will
// never complete). RAM slots are released inline; streaming slots are failed
// via the cmd_exec deferral (their .part/buffers may be mid-write) and the new
// transfer takes a DIFFERENT free slot. Different peers never conflict — the
// destination inbox is per-peer. A peer has one ordinary file (kind 0)
// arriving or being stored at a time: another is refused kFileSlotErrBusy.
//
// On success the slot transitions to RECEIVING and is fully populated —
// `filename` and the rest of the metadata are copied in here, so the caller
// (the v4h_file_start handler) has nothing to bind before FILE_DATA arrives.
//
// What gets allocated depends on the size routing (kFileSlotMaxFileSize):
// a RAM-path slot gets its whole-file PSRAM data buffer + chunk bitmap; a
// streaming slot gets two PSRAM half-buffers instead and leaves dataBuffer
// null — its .part is opened later, lazily, on cmd_exec.
FileTransferSlot* fileSlotsAllocate(const uint8_t peerMac[6],
                                     uint32_t transferId,
                                     const char* filename,
                                     uint32_t fileSize,
                                     uint16_t chunkCount,
                                     uint16_t chunkSize,
                                     uint8_t kind,
                                     const char** errOut);

// Why fileSlotsFindByTransfer returned what it did.
enum FileSlotLookup : uint8_t {
  FILE_SLOT_LOOKUP_FOUND     = 0,
  FILE_SLOT_LOOKUP_NOT_FOUND = 1,  // the table was read; no slot owns (peer, transferId)
  FILE_SLOT_LOOKUP_BUSY      = 2,  // the table lock was not obtained in the bounded
                                   // wait — NOTHING is known about the transfer, so
                                   // the caller must not answer it with FILE_CANCEL
};

// Lookup the slot that owns an incoming frame by (peerMac, transferId).
// Returns nullptr if no slot matches OR the table was busy; *resultOut (if
// non-null) tells the two apart. Runs on espnow_task with a bounded wait.
FileTransferSlot* fileSlotsFindByTransfer(const uint8_t peerMac[6], uint32_t transferId,
                                          FileSlotLookup* resultOut = nullptr);

// What a FILE_START's (peer, transferId) already holds (ARTEX #49: only a true
// duplicate skips v4FileAdmit). DUPLICATE is fileSlotsAllocate's duplicate
// test: a RECEIVING slot with the same name, size, chunk count, chunk size and
// kind. OTHER: the id belongs to another file, or to a transfer already
// finishing. espnow_task, bounded wait.
enum FileSlotStartMatch : uint8_t {
  FILE_SLOT_START_NONE      = 0,
  FILE_SLOT_START_DUPLICATE = 1,
  FILE_SLOT_START_OTHER     = 2,
  FILE_SLOT_START_BUSY      = 3,  // the table lock was not obtained
};
FileSlotStartMatch fileSlotsMatchStart(const uint8_t peerMac[6], uint32_t transferId, const char* filename,
                                       uint32_t fileSize, uint16_t chunkCount, uint16_t chunkSize, uint8_t kind);

// Bytes of ordinary files (kind 0) from `peerMac` still arriving or being
// stored, each rounded up to a 4 KB flash block: not yet in its inbox, so the
// push cap adds them. cmd_exec.
uint32_t fileSlotsPeerFileBytes(const uint8_t peerMac[6]);

// Write a chunk into the slot's buffer at offset = chunkIdx * chunkSize.
// RAM-path slots ONLY — a streaming slot returns false here; those go through
// fileSlotsStreamAppend. Bounds-checks against the slot's fileSize. Updates
// receivedBytes / receivedChunks / chunkMap.
//
// Returns false on bounds violation (or a streaming/non-RECEIVING slot). A
// duplicate chunk returns TRUE, not false: the data is re-written unconditionally
// so a retry can repair a corrupted earlier frame, and only the counters are
// suppressed on the second arrival.
bool fileSlotsWriteChunk(FileTransferSlot* slot,
                          uint16_t chunkIdx,
                          const uint8_t* data,
                          uint16_t dataLen);

// True when every expected chunk has arrived (or fileSize == 0). For a streaming
// slot, a gap or write error during receive makes this permanently false.
bool fileSlotsIsComplete(const FileTransferSlot* slot);

// --- Streaming mode (file > kFileSlotMaxFileSize) ---------------------------
// Big files don't buffer whole in PSRAM; they stream to a .part file on flash.
// CRITICAL: the flash writes do NOT run on espnow_task (that stalls RX and drops
// chunks). espnow_task only memcpy's each chunk into a small double-buffer; when a
// buffer fills it's handed to cmd_exec (via submitDeferredToCmdExec) which does
// the actual flash write. All teardown (close/rename/delete/free) also runs on
// cmd_exec so it never races espnow_task's fills. This mirrors the established
// "defer heavy/FS work off the RX task" pattern used by SESSION_OPEN/CONFIRM/REKEY.
//
// Lifecycle: RECEIVING → (FILE_END or gap/timeout) → COMPLETING (a finalize/abort
// job is queued on cmd_exec) → FREE (the job releases the slot). espnow_task and the
// timeout sweep never free a streaming slot directly.

// True if this slot streams to flash. For these, fileSlotsGetBuffer() returns null.
bool        fileSlotsIsStreaming(const FileTransferSlot* slot);
// The on-flash staging path of a streaming slot (the finalize job renames it).
const char* fileSlotsGetPartPath(const FileTransferSlot* slot);

enum StreamAppendResult : uint8_t {
  STREAM_APPEND_OK   = 0,  // chunk buffered (and a drain job submitted if a buffer filled)
  STREAM_APPEND_DUP  = 1,  // duplicate/old chunk — ignored
  STREAM_APPEND_FAIL = 2,  // gap, backpressure, or error — transfer aborted THIS chunk (cleanup queued); caller should FILE_CANCEL and log once
  STREAM_APPEND_ALREADY_FAILED = 3,  // slot was already aborting from an earlier chunk — caller should FILE_CANCEL but NOT re-log (avoids per-chunk durable-log flood)
  STREAM_APPEND_FINALIZING     = 4,  // slot left RECEIVING for a SUCCESSFUL finalize (FILE_END already processed); a late/duplicate chunk — caller must NOT cancel or log, the transfer is fine
  STREAM_APPEND_BUSY           = 5,  // the slot-table lock was not obtained in the bounded wait: the chunk was NOT buffered and the slot is unchanged — caller must NOT cancel (the slot is not failing; if the chunk stays missing the next one reports the gap)
};
// Append one in-order chunk to a streaming slot (runs on espnow_task). Self-
// contained: on a full buffer it submits a cmd_exec drain job; on failure it marks
// the slot failed and submits a cmd_exec abort job. Never touches flash itself.
StreamAppendResult fileSlotsStreamAppend(FileTransferSlot* slot, uint16_t chunkIdx,
                                         const uint8_t* data, uint16_t dataLen);
// FILE_END for a streaming slot (espnow_task): commit the last partial buffer and
// mark COMPLETING. Returns true if a finalize job should be submitted; false if the
// slot was already failing/aborting (caller should just FILE_CANCEL instead).
bool        fileSlotsStreamBeginFinalize(FileTransferSlot* slot);
// Abort a streaming transfer (gap/timeout/incomplete): mark failed + queue cleanup
// on cmd_exec. Idempotent. Safe to call from espnow_task or the heartbeat sweep.
void        fileSlotsStreamFail(FileTransferSlot* slot);
// cmd_exec finalize: drain remaining buffers + close the .part. Returns true if the
// whole file was written without error (caller then renames it into place).
bool        fileSlotsStreamFinalizeWrite(FileTransferSlot* slot);
// cmd_exec job entrypoints (submitted via submitDeferredToCmdExec, arg = slot ptr).
void        fileSlotsStreamDrainJob(void* arg);
void        fileSlotsStreamAbortJob(void* arg);

// Accessors for the FILE_END processor.
const uint8_t* fileSlotsGetBuffer(const FileTransferSlot* slot);
uint32_t       fileSlotsGetReceivedBytes(const FileTransferSlot* slot);
const char*    fileSlotsGetFilename(const FileTransferSlot* slot);
const uint8_t* fileSlotsGetSenderMac(const FileTransferSlot* slot);
uint16_t       fileSlotsGetReceivedChunks(const FileTransferSlot* slot);
uint16_t       fileSlotsGetTotalChunks(const FileTransferSlot* slot);
uint32_t       fileSlotsGetTotalSize(const FileTransferSlot* slot);
uint32_t       fileSlotsGetTransferId(const FileTransferSlot* slot);
uint8_t        fileSlotsGetKind(const FileTransferSlot* slot);  // FILE_START's kind
// The length chunk `chunkIdx` must have: chunkSize, or what is left of
// totalSize for the last one; 0 for an index past the end.
uint32_t       fileSlotsExpectedChunkLen(const FileTransferSlot* slot, uint32_t chunkIdx);
// Running esp_crc32_le over the chunks accepted so far (streaming slots only —
// RAM slots compute one-shot over the whole buffer at FILE_END instead, since
// their chunks can arrive out of order). Final once fileSlotsIsComplete().
uint32_t       fileSlotsGetReceivedCrc(const FileTransferSlot* slot);
// True while the slot is in RECEIVING. v4h_file_end uses this to drop a
// duplicated FILE_END for a streaming slot already handed to its cmd_exec
// finalize/abort job (fileSlotsFindByTransfer matches COMPLETING slots too, and
// re-entering the teardown path there would emit a spurious FILE_CANCEL for a
// transfer that is actually succeeding).
bool           fileSlotsIsReceiving(const FileTransferSlot* slot);
// A small (RAM-path) slot whose complete file was accepted at FILE_END: moves
// it from RECEIVING to COMPLETING so no chunk or copy of FILE_END changes it
// while the espnow_task loop finishes it (1.0 step 5b: the flash write runs
// after the ACK). False when it is streaming or no longer RECEIVING.
bool           fileSlotsBeginRamFinalize(FileTransferSlot* slot);
// True for a streaming slot that is being torn down after a failure (its
// FILE_CANCEL was sent): a FILE_END for it is refused, not taken for a copy.
bool           fileSlotsIsStreamFailing(const FileTransferSlot* slot);
// True for a RAM-path slot in that COMPLETING state.
bool           fileSlotsIsRamFinalizing(const FileTransferSlot* slot);

// Release a slot — free PSRAM buffer, return to FREE state. Idempotent.
// Waits for the slot-table lock (a skipped release would leave a finished
// transfer's slot behind for the sweep to report as a timeout).
// STREAMING slots: only call this from cmd_exec (their .part handle and
// buffers may be mid-write there). From espnow_task use
// fileSlotsMarkTeardownPending instead. The close + remove of the staging file
// happens under the filesystem lock with the slot-table lock released; the slot
// stays COMPLETING (claimed) until that is done.
void fileSlotsRelease(FileTransferSlot* slot);

// Park a streaming slot in COMPLETING with its teardown owed, for when the
// cmd_exec abort job could not be queued (queue full). The timeout sweep
// retries the submit each tick until it lands. Safe to call from espnow_task —
// it frees nothing itself, which is exactly the point.
void fileSlotsMarkTeardownPending(FileTransferSlot* slot);

// Identifies an expired transfer so the caller can notify its sender via
// FILE_CANCEL. Filled by fileSlotsTimeoutSweep when an `out` array is passed.
struct FileSlotExpiry {
  uint8_t  peerMac[6];
  uint32_t transferId;
};

// Periodic stale-slot sweep. Called from the espnow heartbeat tick.
// Slots with no frame in kFileSlotTimeoutMs are released. Returns the number
// of expired (peerMac,transferId) pairs actually RECORDED into `out` (never more
// than outCap — expired slots beyond the cap are still torn down, just not
// reported), so the caller can send each recorded sender a
// FILE_CANCEL(TIMEOUT). Pass nullptr/0 to skip collection.
// Each expired transfer's verdict (timeout) is also remembered for a late FILE_END.
uint8_t fileSlotsTimeoutSweep(uint32_t nowMs, FileSlotExpiry* out = nullptr, uint8_t outCap = 0);

// ---- Result memory (1.0 step 7) ---------------------------------------------
// The last kFileResultMemos verdicts this device sent as FILE_RESULT, each for
// kFileResultMemoryMs: a copy of FILE_END for a transfer whose slot is gone is
// answered with the same FILE_RESULT again (the sender asks again when the
// first FILE_RESULT did not reach it). Remembering waits for the slot lock (any
// task); the lookup is the receive path's bounded wait.
constexpr uint32_t kFileResultMemoryMs = 60000;
constexpr uint8_t  kFileResultTimeoutStatus = 10;  // espnowanswer::kTimeout (asserted in System_ESPNow.cpp)
void fileSlotsRememberResult(const uint8_t peerMac[6], uint32_t transferId, uint8_t status, uint32_t bytesStored);
enum FileResultLookup : uint8_t {
  FILE_RESULT_LOOKUP_FOUND     = 0,
  FILE_RESULT_LOOKUP_NOT_FOUND = 1,
  FILE_RESULT_LOOKUP_BUSY      = 2,  // the table lock was not obtained in the bounded wait
};
FileResultLookup fileSlotsFindResult(const uint8_t peerMac[6], uint32_t transferId, uint8_t* statusOut,
                                     uint32_t* bytesOut);
// ESP-NOW closes: nothing remembered survives into the next start.
void fileSlotsForgetResults();

// ---- Diagnostics ------------------------------------------------------------

uint8_t fileSlotsSlotCount();
uint8_t fileSlotsActiveCount();

struct FileTransferSlotInfo {
  uint8_t  state;             // FileSlotState
  uint8_t  peerMac[6];
  uint32_t transferId;
  char     filename[kFileSlotNameMax + 1];
  uint8_t  kind;
  uint32_t totalSize;
  uint32_t receivedBytes;
  uint16_t totalChunks;
  uint16_t receivedChunks;
  uint16_t chunkSize;
  uint32_t startedMs;
  uint32_t lastFrameMs;
};

// Snapshot a slot's metadata for the `espnowfiles` CLI. Returns false if
// the slot index is out of range or the slot is FREE.
bool fileSlotsSnapshot(uint8_t slotIdx, FileTransferSlotInfo* out);

#endif  // ENABLE_ESPNOW

#endif  // SYSTEM_ESPNOW_FILES_H
