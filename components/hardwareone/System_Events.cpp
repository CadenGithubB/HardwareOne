/**
 * System Events - in-memory event register (the "event bus")
 *
 * See System_Events.h for the design contract. Producers copy into a fixed
 * ring under a spinlock; consumers copy out under the same spinlock with
 * per-consumer cursors. No heap in the post path, no FS, no blocking.
 *
 * This file also owns the per-task source-attribution TLS context (moved
 * here from System_Notifications in the Phase-1 cutover — posts stamp
 * source+who from it, so every consumer gets attribution for free).
 */

#include "System_Events.h"
#include <esp_attr.h>   // EXT_RAM_BSS_ATTR (gEventRing)

#include <string.h>

#include "System_Automation.h"  // automationOnSystemEvent (stub when disabled)
#include "System_Debug.h"       // cliHint, debugQueueLine, MSG_ROUTE_*
#include "System_Settings.h"    // gSettings.eventLogEnabled
#include "System_Filesystem.h"  // filesystemReady
#include "System_Utils.h"       // everyMs, argWantsJson
#include "System_MemUtil.h"     // PSRAM_STATIC_BUF — command JSON return storage
#include "System_CommandLimits.h"  // CMD_RESULT_MAX — command adapter ceiling
#include "System_EventCatalogJson.h"
#include "System_EventCatalogTextCore.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"  // vTaskSetThreadLocalStoragePointerAndDelCallback

// ============================================================================
// Source-attribution TLS context — per-task (source, subsource)
// ============================================================================
//
// Each FreeRTOS task gets its own tuple so concurrent tasks never stomp each
// other's attribution, and the RAII guard save/restores so nesting composes.
//
// Slot coordination:
//   slot 0 — ESP-IDF pthread (PTHREAD_TLS_INDEX). DO NOT use.
//   slot 1 — auth identity (System_AuthIdentity.cpp).
//   slot 2 — this module (was System_Notifications pre-cutover).
//   slot 3 — short synchronous SettingsWriteScope (System_Settings.cpp).

static constexpr BaseType_t kNotifTlsSlot = 2;

namespace {

struct NotifContext {
  uint8_t source = NOTIF_SOURCE_UNKNOWN;
  char    subsource[32] = {};
};

const NotifContext& anonSentinel() {
  static const NotifContext kAnon{};
  return kAnon;
}

void deleteNotifContext(int /*index*/, void* p) {
  delete static_cast<NotifContext*>(p);
}

NotifContext* getOrCreateSlot() {
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  if (!self) return nullptr;  // pre-scheduler
  NotifContext* slot = static_cast<NotifContext*>(
      pvTaskGetThreadLocalStoragePointer(self, kNotifTlsSlot));
  if (!slot) {
    slot = new NotifContext{};
    vTaskSetThreadLocalStoragePointerAndDelCallback(
        self, kNotifTlsSlot, slot, deleteNotifContext);
  }
  return slot;
}

const NotifContext* getSlotReadOnly() {
  TaskHandle_t self = xTaskGetCurrentTaskHandle();
  if (!self) return &anonSentinel();
  NotifContext* slot = static_cast<NotifContext*>(
      pvTaskGetThreadLocalStoragePointer(self, kNotifTlsSlot));
  return slot ? slot : &anonSentinel();
}

}  // namespace

void setNotificationContext(uint8_t source, const char* subsource) {
  NotifContext* slot = getOrCreateSlot();
  if (!slot) return;  // pre-scheduler — no-op (no task to attribute to)
  slot->source = source;
  if (subsource && subsource[0]) {
    strncpy(slot->subsource, subsource, sizeof(slot->subsource) - 1);
    slot->subsource[sizeof(slot->subsource) - 1] = '\0';
  } else {
    slot->subsource[0] = '\0';
  }
}

void clearNotificationContext() {
  NotifContext* slot = getOrCreateSlot();
  if (!slot) return;
  slot->source = NOTIF_SOURCE_UNKNOWN;
  slot->subsource[0] = '\0';
}

NotificationContextGuard::NotificationContextGuard(uint8_t source, const char* subsource)
    : savedSource_(NOTIF_SOURCE_UNKNOWN),
      savedSubsource_{} {
  NotifContext* slot = getOrCreateSlot();
  if (slot) {
    savedSource_ = slot->source;
    memcpy(savedSubsource_, slot->subsource, sizeof(savedSubsource_));
  }
  setNotificationContext(source, subsource);
}

NotificationContextGuard::~NotificationContextGuard() {
  NotifContext* slot = getOrCreateSlot();
  if (!slot) return;
  slot->source = savedSource_;
  memcpy(slot->subsource, savedSubsource_, sizeof(slot->subsource));
}

// ============================================================================
// Ring storage
// ============================================================================

// PSRAM. Safe because no access ever holds a long PSRAM copy under the
// spinlock: systemEventPost and systemEventGetBySeq copy ONE 164 B slot per
// hold, and systemEventFetchSince (below) is chunked at 4 slots per hold —
// before that chunking, the automation drain bulk-copied up to the full 7.9 KB
// ring inside one taskENTER_CRITICAL, which would have been a real interrupt-
// latency regression with the ring in PSRAM. Posters are all task context
// (header contract: "from any task (not ISR)"; verified — no IRAM_ATTR poster,
// both esp_timer users are task-dispatch). Content is post-redaction (the
// REMOTE_CMD_RX posters run detail through redactCmdForAudit) and no SYSEVT
// kind carries decoded health values, so the secrets/health policy is clear.
EXT_RAM_BSS_ATTR static SystemEvent gEventRing[SYSEVT_RING_SIZE];
static uint32_t sEventNextSeq = 1;  // seq of the NEXT event to be posted
static portMUX_TYPE sEventMux = portMUX_INITIALIZER_UNLOCKED;

const char* systemEventSourceName(uint8_t source) {
  switch (source) {
    case NOTIF_SOURCE_CLI:    return "cli";
    case NOTIF_SOURCE_OLED:   return "oled";
    case NOTIF_SOURCE_WEB:    return "web";
    case NOTIF_SOURCE_VOICE:  return "voice";
    case NOTIF_SOURCE_REMOTE: return "remote";
    case NOTIF_SOURCE_SYSTEM: return "system";
    case NOTIF_SOURCE_G2:     return "g2";
    default:                  return "?";
  }
}

// Case-insensitive substring search (strcasestr is a GNU extension; keep a
// local bounded implementation so this module has zero libc surprises).
static bool ciContains(const char* haystack, const char* needle) {
  if (!needle || !needle[0]) return true;
  if (!haystack || !haystack[0]) return false;
  size_t nlen = strlen(needle);
  for (const char* h = haystack; *h; h++) {
    if (strncasecmp(h, needle, nlen) == 0) return true;
  }
  return false;
}

bool systemEventMatches(const SystemEvent& ev, const char* pattern) {
  if (!pattern || !pattern[0] || strcmp(pattern, "*") == 0) return true;
  return ciContains(ev.subject, pattern) || ciContains(ev.detail, pattern) ||
         ciContains(ev.who, pattern);
}

// ============================================================================
// Post / fetch
// ============================================================================

void systemEventPost(uint8_t kind, const char* subject, const char* detail,
                     uint8_t srcOverride, const char* whoOverride) {
  if (kind == SYSEVT_NONE || kind >= SYSEVT_COUNT) return;

  SystemEvent ev;
  ev.tsMs = millis();
  ev.kind = kind;
  ev.subject[0] = '\0';
  ev.detail[0] = '\0';
  ev.who[0] = '\0';
  if (subject && subject[0]) {
    strncpy(ev.subject, subject, sizeof(ev.subject) - 1);
    ev.subject[sizeof(ev.subject) - 1] = '\0';
  }
  if (detail && detail[0]) {
    strncpy(ev.detail, detail, sizeof(ev.detail) - 1);
    ev.detail[sizeof(ev.detail) - 1] = '\0';
  }

  // Attribution: explicit override wins; otherwise the calling task's TLS
  // context. A task with no context installed (sensor workers, radio tasks)
  // is firmware-initiated by definition — map UNKNOWN to SYSTEM.
  if (srcOverride != 0xFF) {
    ev.source = srcOverride;
  } else {
    const NotifContext& nctx = *getSlotReadOnly();
    ev.source = (nctx.source == NOTIF_SOURCE_UNKNOWN) ? NOTIF_SOURCE_SYSTEM : nctx.source;
    if (!whoOverride && nctx.subsource[0]) {
      strlcpy(ev.who, nctx.subsource, sizeof(ev.who));
    }
  }
  if (whoOverride && whoOverride[0]) {
    strncpy(ev.who, whoOverride, sizeof(ev.who) - 1);
    ev.who[sizeof(ev.who) - 1] = '\0';
  }
  // Fields can come from outside (a failed login's user name, peer text):
  // clean them once here so `events`, banners and notifications print one line.
  logScrubInPlace(ev.subject, strlen(ev.subject));
  logScrubInPlace(ev.detail, strlen(ev.detail));
  logScrubInPlace(ev.who, strlen(ev.who));

  taskENTER_CRITICAL(&sEventMux);
  ev.seq = sEventNextSeq++;
  gEventRing[ev.seq % SYSEVT_RING_SIZE] = ev;
  taskEXIT_CRITICAL(&sEventMux);

  // Wake the automation scheduler if any enabled automation has an event
  // trigger for this kind (cheap mask check; no-op stub when automation is
  // compiled out).
  automationOnSystemEvent(kind);
}

uint32_t systemEventLatestSeq() {
  taskENTER_CRITICAL(&sEventMux);
  uint32_t latest = sEventNextSeq - 1;
  taskEXIT_CRITICAL(&sEventMux);
  return latest;
}

uint32_t systemEventTotalPosted() { return systemEventLatestSeq(); }

// Ring-overwrite loss counter (all consumers). Guarded by sEventMux.
static uint32_t sEventRingSkipped = 0;

uint32_t systemEventRingSkippedTotal() {
  taskENTER_CRITICAL(&sEventMux);
  uint32_t v = sEventRingSkipped;
  taskEXIT_CRITICAL(&sEventMux);
  return v;
}

int systemEventFetchSince(uint32_t* cursor, SystemEvent* out, int maxOut,
                          uint32_t* skippedOut) {
  if (!cursor || !out || maxOut <= 0) return 0;

  taskENTER_CRITICAL(&sEventMux);
  uint32_t latest = sEventNextSeq - 1;
  if (*cursor == UINT32_MAX) {
    // First call with the "from now" sentinel: skip everything already live.
    *cursor = latest;
    taskEXIT_CRITICAL(&sEventMux);
    return 0;
  }
  taskEXIT_CRITICAL(&sEventMux);

  uint32_t from = *cursor + 1;
  int n = 0;
  // The ring lives in PSRAM: bound each spinlock hold to kFetchChunk slots so
  // a full-ring drain (automation passes maxOut=48) never parks a ~7.9 KB
  // cache-missing copy inside a critical section with interrupts masked.
  // latest/oldest are re-derived at every re-acquire, so slots the writer
  // overwrote between holds surface as from < oldest and land in the existing
  // silent-loss ledger exactly once — same accounting as the single-hold form.
  constexpr int kFetchChunk = 4;  // 4 x sizeof(SystemEvent) = 656 B per hold
  for (;;) {
    taskENTER_CRITICAL(&sEventMux);
    latest = sEventNextSeq - 1;
    // Oldest still-live seq: the ring holds the last SYSEVT_RING_SIZE posts.
    uint32_t oldest = (latest >= SYSEVT_RING_SIZE) ? latest - SYSEVT_RING_SIZE + 1 : 1;
    if (from < oldest) {
      // Consumer fell behind; the overwritten gap is SILENT LOSS — count it so
      // the diagnostics (`notifstats`, DEBUG_NOTIFICATIONS/[AUTO] warnings) can
      // surface what used to vanish without a trace.
      uint32_t skipped = oldest - from;
      sEventRingSkipped += skipped;
      if (skippedOut) *skippedOut += skipped;
      from = oldest;
    }
    int copied = 0;
    while (from <= latest && n < maxOut && copied < kFetchChunk) {
      out[n++] = gEventRing[from % SYSEVT_RING_SIZE];
      from++;
      copied++;
    }
    taskEXIT_CRITICAL(&sEventMux);
    if (copied == 0 || n >= maxOut) break;
  }
  if (n > 0) *cursor = out[n - 1].seq;
  else if (latest > *cursor) *cursor = latest;  // nothing live to copy
  return n;
}

bool systemEventGetBySeq(uint32_t seq, SystemEvent* out) {
  if (!out || seq == 0) return false;
  taskENTER_CRITICAL(&sEventMux);
  const SystemEvent& slot = gEventRing[seq % SYSEVT_RING_SIZE];
  bool live = (slot.seq == seq);
  if (live) *out = slot;
  taskEXIT_CRITICAL(&sEventMux);
  return live;
}

// ============================================================================
// `events` CLI command — inspect the ring (newest first, with attribution)
// ============================================================================

namespace {

namespace catalog_text = hw1_event_catalog_text_core;

size_t eventCatalogTextFamilyCount(void* /*context*/) {
  return systemEventCatalogFamilyCount();
}

bool eventCatalogTextFamilyAt(void* /*context*/, size_t index,
                              catalog_text::FamilyView* out) {
  if (!out) return false;
  SystemEventCatalogFamilyInfo family{};
  if (!systemEventCatalogFamilyAt(index, &family) || !family.label) {
    return false;
  }
  out->key = static_cast<size_t>(family.id);
  out->label = {family.label, strlen(family.label)};
  out->kindCount = family.kindCount;
  return true;
}

bool eventCatalogTextFamilyKindAt(void* /*context*/, size_t familyKey,
                                  size_t index,
                                  catalog_text::KindView* out) {
  if (!out || familyKey >= systemEventCatalogFamilyCount()) return false;
  SystemEventCatalogKindInfo kind{};
  if (!systemEventCatalogFamilyKindAt(
          static_cast<SystemEventFamily>(familyKey), index, &kind) ||
      !kind.name) {
    return false;
  }
  out->name = {kind.name, strlen(kind.name)};
  return true;
}

bool broadcastEventCatalogTextLine(void* /*context*/, const char* line,
                                   size_t length) {
  if (!line || length > DEBUG_MSG_SIZE - 1u || line[length] != '\0') {
    return false;
  }
  // broadcastOutput() has no queue-acceptance result. Reaching this boundary
  // preserves its existing best-effort downstream delivery semantics.
  broadcastOutput(line);
  return true;
}

}  // namespace

const char* cmd_events(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  String sub = argsInput;
  sub.trim();
  if (sub.startsWith("kinds") || sub.startsWith("Kinds") || sub.startsWith("KINDS")) {
    // List every valid kind name — the vocabulary for automation event
    // triggers ("on="), notifydevicekind levels, and notifyusermute lists. The json
    // form feeds the web editors.
    if (argWantsJson(sub)) {
      // The whole document goes in the RETURN VALUE and nothing is broadcast —
      // see the JSON contract in System_Utils.cpp. Broadcasting it meant the
      // addressed reply on every transport was a bare "OK", since only the
      // return value reaches those.
      // GROUPED ONLY — one shape, not two. Emitting a flat `kinds` array beside
      // the grouped copy would repeat every name and can push the result over
      // CMD_RESULT_MAX. A consumer that only wants the flat vocabulary can
      // flatten the groups, so the second copy buys nothing and costs headroom.
      PSRAM_STATIC_BUF(jbuf, CMD_RESULT_MAX);
      size_t written = 0;
      size_t required = 0;
      const SystemEventCatalogJsonStatus status =
          systemEventCatalogJsonToBuffer(jbuf, jbuf_SIZE, &written, &required);
      if (status != SystemEventCatalogJsonStatus::Ok ||
          required != written + 1u) {
        return "Error: event-kind list outgrew the response buffer";
      }
      return jbuf;
    }

    const catalog_text::ProviderView provider{
        nullptr, eventCatalogTextFamilyCount, eventCatalogTextFamilyAt,
        eventCatalogTextFamilyKindAt};
    char line[DEBUG_MSG_SIZE];
    const catalog_text::Status textStatus = catalog_text::writeCatalog(
        provider, broadcastEventCatalogTextLine, nullptr, line, sizeof(line),
        DEBUG_MSG_SIZE - 1u);
    if (textStatus == catalog_text::Status::LineTooLong) {
      return "Error: event-kind name outgrew the output line limit";
    }
    if (textStatus != catalog_text::Status::Ok) {
      return "Error: Could not enumerate event kinds. Retry; if it persists, check the system log.";
    }
    cliHint("drive automations with 'automation add ... type=event on=<kind>' or mute notifications with 'notifyusermute <kind,...>'");
    return "OK";
  }

  uint32_t latest = systemEventLatestSeq();
  BROADCAST_PRINTF("OK: %lu event(s) posted since boot (ring holds last %d)",
                   (unsigned long)latest, SYSEVT_RING_SIZE);
  uint32_t nowMs = millis();
  int shown = 0;
  SystemEvent e;
  for (uint32_t seq = latest; seq > 0 && shown < SYSEVT_RING_SIZE; seq--) {
    if (!systemEventGetBySeq(seq, &e)) break;  // fell off the ring
    uint32_t ageS = (nowMs - e.tsMs) / 1000;
    char attr[32];
    if (e.who[0]) {
      snprintf(attr, sizeof(attr), "  by %s:%s", systemEventSourceName(e.source), e.who);
    } else {
      snprintf(attr, sizeof(attr), "  by %s", systemEventSourceName(e.source));
    }
    if (e.detail[0]) {
      BROADCAST_PRINTF("  [%lu] %lus ago  %-17s %s (%s)%s", (unsigned long)e.seq,
                       (unsigned long)ageS, systemEventKindName(e.kind), e.subject, e.detail, attr);
    } else {
      BROADCAST_PRINTF("  [%lu] %lus ago  %-17s %s%s", (unsigned long)e.seq,
                       (unsigned long)ageS, systemEventKindName(e.kind), e.subject, attr);
    }
    shown++;
  }
  if (shown == 0) {
    broadcastOutput("  (no events yet)");
  }
  cliHint("these kinds can drive automations - add an Event trigger on the web Automations page, or 'automation add name=<n> type=event on=<kind> [match=<text>] commands=\"...\" enabled=1' (match also tests the by-who field); list all kinds with 'events kinds'");
  return "OK";
}

// ============================================================================
// Structured event-history file sink (third ring consumer)
// ============================================================================
// Drains the ring into /system/sys_logs/events.log — the complete, durable,
// machine-parseable tier alongside the curated free-text system-events.log.
// Lines go through the debug output task (the single log writer) via the
// [EVLOG] prefix tee; the route mask carries no display sinks, so nothing
// echoes to serial/web/OLED. Loss is self-recording: if this consumer ever
// falls >SYSEVT_RING_SIZE behind, a gap-marker line lands in the file where
// the missing events would have been.
// Copy src into dst replacing bytes that would break the one-line-per-event
// contract: control/non-ASCII chars (an embedded '\n' would split the record
// and confuse the rotation trim) become ' ', and the field separator '|'
// becomes '/'. subject/detail can carry remote-origin bytes (ESP-NOW chat
// text lands in SYSEVT_TEXT_RX detail verbatim) — same convention as the G2
// chat renderer's non-printable scrub.
static void sanitizeField(const char* src, char* dst, size_t dstLen) {
  size_t i = 0;
  for (; src[i] && i < dstLen - 1; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c < 0x20 || c > 0x7E) dst[i] = ' ';
    else if (c == '|') dst[i] = '/';
    else dst[i] = (char)c;
  }
  dst[i] = '\0';
}

void systemEventLogTick(bool force) {
  static uint32_t sCursor = 0;         // 0 = oldest live event (captures boot events)
  static uint32_t sSkipped = 0;        // ring overwrote events before we read them
  static uint32_t sSkippedLogged = 0;  // portion of sSkipped already gap-marked
  static uint32_t sDrainMs = 0;

  if (!force && !everyMs(&sDrainMs, 2000, loopLapMs())) return;
  if (!filesystemReady) return;  // events wait in the ring until FS is up
  if (!gSettings.eventLogEnabled) {
    // Disabled: track the head cheaply so a later enable doesn't dump stale
    // history or count the idle period as a ring-skip gap.
    sCursor = systemEventLatestSeq();
    return;
  }

  const uint8_t route = MSG_ROUTE_ALLOW_IN_HELP;  // file tee only, no display sinks

  // Up to 3 batches (24 lines) per drain so a full-ring backlog (boot replay,
  // lagged sink) can't monopolize the shared debug-message pool in one
  // main-loop lap; the remainder stays in the ring for the next drain.
  SystemEvent evs[8];
  for (int batch = 0; batch < 3; batch++) {
    int n = systemEventFetchSince(&sCursor, evs, 8, &sSkipped);
    if (n <= 0) break;

    // Ring-overwrite gap marker, emitted before this batch's lines — the
    // batch is the first data after the gap, so the marker lands where the
    // missing events would have been. If the marker enqueue fails, the
    // counters stay unbalanced and it retries next drain (a batch late, but
    // the per-line #seq discontinuity still pins the exact spot).
    if (sSkipped != sSkippedLogged) {
      char gap[96];
      snprintf(gap, sizeof(gap),
               "[EVLOG] !gap %lu event(s) overwritten before logging (sink lagged)",
               (unsigned long)(sSkipped - sSkippedLogged));
      if (debugQueueLine(gap, route)) sSkippedLogged = sSkipped;
    }

    for (int i = 0; i < n; i++) {
      const SystemEvent& e = evs[i];
      char who[SYSEVT_WHO_LEN], subj[SYSEVT_SUBJECT_LEN], det[SYSEVT_DETAIL_LEN];
      sanitizeField(e.who, who, sizeof(who));
      sanitizeField(e.subject, subj, sizeof(subj));
      sanitizeField(e.detail, det, sizeof(det));
      // Sized to the debug-transport ceiling (DEBUG_MSG_SIZE); with the wider
      // event fields the worst-case line is ~222 chars, still under it, and
      // debugQueueLine [CUT]-marks anything that would exceed it.
      char line[DEBUG_MSG_SIZE];
      int len = snprintf(line, sizeof(line), "[EVLOG] #%lu %s | %s%s%s | %s | %s",
                         (unsigned long)e.seq,
                         systemEventKindName(e.kind),
                         systemEventSourceName(e.source),
                         who[0] ? ":" : "", who,
                         subj[0] ? subj : "-",
                         det[0] ? det : "-");
      // The tee stamps wall-clock time at WRITE time; annotate lines written
      // long after the event occurred (boot replay, FS-not-ready backlog)
      // with the event's own uptime so ordering stays reconstructible.
      uint32_t ageMs = millis() - e.tsMs;
      if (ageMs > 5000UL && len > 0 && len < (int)sizeof(line) - 20) {
        snprintf(line + len, sizeof(line) - len, " (@%lums)", (unsigned long)e.tsMs);
      }
      if (!debugQueueLine(line, route)) {
        // Queue saturated. The event is still live in the ring — rewind the
        // cursor to just before it and retry next drain, so transient
        // saturation delays logging instead of losing it. Prolonged
        // saturation eventually surfaces as a ring-overwrite gap above.
        sCursor = e.seq - 1;
        return;
      }
    }
    if (n < 8) break;  // ring drained
  }
}

// Enqueue all pending ring events to events.log immediately, ignoring the 2s
// throttle. Called before a controlled reboot so the last couple seconds of
// typed history reach the file. The background writer still needs a moment to
// drain its queue to flash — the caller's reboot flush delay covers that.
void systemEventLogFlush() { systemEventLogTick(true); }
