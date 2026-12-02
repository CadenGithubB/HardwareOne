#ifndef SYSTEM_ESPNOW_CHANNEL_SEEK_CORE_H
#define SYSTEM_ESPNOW_CHANNEL_SEEK_CORE_H

// ============================================================================
// The master finds a worker that went silent (owner request 2026-11-28; the
// other half of channel follow, System_ESPNow_ChannelFollowCore.h).
//
// Pure header (no Arduino, no ESP-IDF, no heap), like the follow core: the
// host test compiles it directly and System_ESPNow.cpp feeds it the radio,
// Wi-Fi and mesh state. One Seek object (all-zero default state, so it can
// live in EXT_RAM_BSS_ATTR) runs on espnow_task only.
//
//  - A worker joined to Wi-Fi is held on its access point's channel: every
//    heartbeat it sends sets kHeldBit in byte 3 (chanInfo), and a pinned
//    device not joined sets kPinnedBit. Both were reserved (sent 0, ignored),
//    so older firmware ignores them.
//  - The master tracks its paired workers (role worker in a proven direct
//    heartbeat; paired devices not heard yet count as workers until a
//    heartbeat says otherwise). One heard on the mesh channel is live.
//  - A worker silent for 60 s on a master that is not joined to Wi-Fi: the
//    master sweeps the other channels 1..11 (the channel the worker was last
//    found on first), one dwell each (250 ms, 300 ms on the P4), sending one
//    probe heartbeat per silent worker per dwell. Every silent worker rides
//    along in a sweep. A worker not found waits 60 s, 120 s, 240 s, then
//    480 s for the next look; being heard resets it. Sweeps are at least
//    30 s apart. No sweep while Wi-Fi is connecting or scanning, while the
//    radio is away, or while a file transfer, handshake, key exchange or
//    pairing runs.
//  - A held worker answers the probe (answer bit + held bit, its channel,
//    echoMsgId = the probe's msgId, so an old answer replayed later matches
//    nothing). The master then moves the mesh there: it states the new channel
//    in its heartbeats on the old channel for 1 s (two announcement rounds; a
//    sealed one moves a following worker at once), then switches and keeps
//    that channel until its own Wi-Fi state or pin changes. Not persisted: a
//    rebooted master finds the worker again.
//  - The master never moves while joined to Wi-Fi, while pinned
//    (espnowchannel 1..13: it still looks, so the check can name the cause),
//    to a channel above 11, or while another worker held by its Wi-Fi is live
//    on the mesh channel (the first one stays served; the other is named).
//  - Split and heal are levels per worker: held away from the mesh channel
//    (and why the master does not come) until heard on the mesh channel again.
//    tick() reports one change per call as an Event.
//
// Time math is uint32_t(now - then) (millis wraparound safe); stamps are kept
// at most 2^30 ms old by tick().
// ============================================================================

#include <stdint.h>
#include <string.h>

#include "System_ESPNow_ChannelCore.h"  // espnowch::validChannel

namespace espnowseek {

using espnowch::validChannel;

// ---- Heartbeat byte 3 (V4PayloadHeartbeat::chanInfo), bits 6 and 7 ----------
// (bits 0-3 channel, 0x10 probe, 0x20 answer: System_ESPNow_ChannelFollowCore.h)
inline constexpr uint8_t kHeldBit = 0x40;    // the sender is joined to Wi-Fi: its channel is its AP's, it cannot move
inline constexpr uint8_t kPinnedBit = 0x80;  // the sender is pinned (espnowchannel 1..13) and not joined
inline bool isHeld(uint8_t info) { return (info & kHeldBit) != 0; }
inline bool isPinned(uint8_t info) { return (info & kPinnedBit) != 0; }
inline uint8_t holdBits(bool joined, bool pinned) {
  return uint8_t((joined ? kHeldBit : 0) | (!joined && pinned ? kPinnedBit : 0));
}

// ---- Timing ---------------------------------------------------------------
inline constexpr uint8_t kSlots = 8;                // workers tracked
inline constexpr uint32_t kSilenceMs = 60000;       // a worker not heard on the mesh channel this long is looked for
inline constexpr uint32_t kGapMs[4] = {60000, 120000, 240000, 480000};  // after 1, 2, 3, 4+ looks that missed it
inline constexpr uint32_t kSweepGapMs = 30000;      // sweeps at least this far apart
inline constexpr uint16_t kDwellMs = 250;           // native radio
inline constexpr uint16_t kDwellHostedMs = 300;     // P4: RPC switch and the worker's reply inside the dwell
inline constexpr uint32_t kApplyTimeoutMs = 1000;   // a dwell whose switch never reports is skipped
inline constexpr uint32_t kAnnounceMs = 1000;       // the move is stated on the old channel this long
inline constexpr uint32_t kAnnounceRoundMs = 500;   // one announcement round per this
inline constexpr uint32_t kMaxAgeMs = 1u << 30;
inline constexpr uint8_t kNoSlot = 0xFF;

enum class Phase : uint8_t {
  Off,         // not a master (or ESP-NOW stopped)
  WifiHeld,    // a master joined to Wi-Fi: never moves, never sweeps
  Idle,        // on the mesh channel
  Sweeping,    // looking for silent workers on the other channels
  Announcing,  // stating the new channel on the old one before the move
};

// Why a worker held on another channel is not served.
enum class Why : uint8_t {
  None,
  Moving,      // the mesh moves (or just moved) to it
  Pending,     // nothing stops the move: it happens at the next look (soon)
  Pinned,      // this master is pinned
  WifiMaster,  // this master is joined to Wi-Fi
  OtherWorker, // another worker held by its Wi-Fi is live on the mesh channel (blocker)
  OutOfRange,  // channels above 11 are not used without Wi-Fi
};

enum class Event : uint8_t { None, Split, Healed, Moved };

struct Inputs {
  uint32_t nowMs = 0;
  bool master = false;      // Role Master (MESH_ROLE_MASTER or a promoted backup), ESP-NOW up
  bool joined = false;      // STA associated
  uint8_t pinned = 0;       // gSettings.espnowChannel (0 auto)
  uint8_t meshChannel = 0;  // gEspNow->channel (the radio's verified channel, or a dwell)
  uint8_t maxChannel = 11;  // outside 1..13 reads as 11
  bool busy = false;        // file transfer, handshake, key exchange or pairing in flight
  bool wifiBusy = false;    // Wi-Fi connecting, scanning or auto-reconnect retrying
  bool radioAway = false;   // radio off, P4 companion offline or restoring
  uint16_t dwellMs = kDwellMs;  // 0 reads as kDwellMs
};

struct Out {
  uint8_t channel = 0;        // be on this channel now (dwell, home to restore, or the moved channel); 0 no opinion
  uint8_t target = 0;         // the follow target to publish (never a dwell); 0 none
  bool sweepSwitch = false;   // `channel` is a dwell: light switch, then call applied()
  bool settle = false;        // a sweep that moved the radio just ended: one full apply
  uint8_t probeMask = 0;      // bit i: send slot i one probe now, on the current (dwell) channel
  uint8_t announce = 0;       // send one announcement round now stating this channel
  uint8_t statedChannel = 0;  // heartbeats state this channel now; 0 = the radio's
  Event event = Event::None;
  uint8_t eventSlot = kNoSlot;
  uint8_t eventFrom = 0, eventTo = 0;  // Moved: old and new channel
  Phase phase = Phase::Off;
};

// One worker, for status (copy out with view()).
struct SlotView {
  uint8_t mac[6];
  bool used, everHeard, worker, held;  // held: its last heartbeat on the mesh channel said so
  uint8_t splitCh;                     // held there by its Wi-Fi, away from the mesh (0 none)
  Why why;
  uint8_t blocker;                     // OtherWorker: the slot that keeps the mesh
  uint8_t fails;
  uint32_t silentMs, nextLookInMs;
};

inline const char* whyKey(Why w) {
  switch (w) {
    case Why::None: return "none";
    case Why::Moving: return "moving";
    case Why::Pending: return "pending";
    case Why::Pinned: return "pinned";
    case Why::WifiMaster: return "wifi";
    case Why::OtherWorker: return "other";
    case Why::OutOfRange: return "range";
  }
  return "none";
}
inline const char* phaseKey(Phase p) {
  switch (p) {
    case Phase::Off: return "off";
    case Phase::WifiHeld: return "wifi";
    case Phase::Idle: return "idle";
    case Phase::Sweeping: return "sweeping";
    case Phase::Announcing: return "moving";
  }
  return "off";
}
inline uint32_t gapAfter(uint8_t looks) { return kGapMs[looks <= 1 ? 0 : (looks >= 4 ? 3 : looks - 1)]; }

class Seek {
 public:
  // ESP-NOW start (and a device that stops being a master): nothing kept. Field
  // by field, so no 300-byte temporary lands on espnow_task's stack.
  void begin(uint32_t nowMs) {
    for (Slot& s : slots_) s = Slot();
    phase_ = Phase::Off;
    started_ = lastJoined_ = lastPinned_ = restoreOwed_ = swept_ = false;
    asked_ = switched_ = probed_ = annStarted_ = pendingMoved_ = false;
    home_ = movedCh_ = maxCh_ = hint_ = sweepIdx_ = dwellCh_ = annCh_ = annFrom_ = movedFor1_ = 0;
    dwellStartMs_ = annStartMs_ = annRoundMs_ = 0;
    lastSweepMs_ = nowMs - kSweepGapMs;
  }

  // A paired device (from the peer table): tracked as a worker until a heartbeat
  // says otherwise. Never evicts a slot.
  void track(uint32_t nowMs, const uint8_t mac[6]) {
    if (find(mac) != kNoSlot) return;
    for (uint8_t i = 0; i < kSlots; i++) {
      if (!slots_[i].used) {
        initSlot(i, mac, nowMs);
        return;
      }
    }
  }

  void forget(const uint8_t mac[6]) {
    const uint8_t i = find(mac);
    if (i != kNoSlot) slots_[i] = Slot();
  }

  // A proven direct heartbeat from a paired device. rxCh is the channel it
  // arrived on; echoMsgId its echo field.
  void heard(uint32_t nowMs, const uint8_t mac[6], bool isWorker, uint8_t chanInfo, uint8_t rxCh,
             uint32_t echoMsgId, bool isAnswer) {
    uint8_t i = find(mac);
    if (i == kNoSlot) {
      if (!isWorker || isAnswer) return;
      i = evictFor(nowMs);
      if (i == kNoSlot) return;
      initSlot(i, mac, nowMs);
    }
    Slot& s = slots_[i];
    s.worker = isWorker;
    if (!isWorker) {  // a master, backup or bond partner: never looked for
      clearSplit(s);
      return;
    }
    const uint8_t stated = uint8_t(chanInfo & 0x0F);
    if (isAnswer) {
      // An answer to this sweep's probe (fresh: it echoes the probe's msgId),
      // stating the channel it arrived on and that its Wi-Fi holds it there.
      if (phase_ == Phase::Sweeping && s.due && s.probeMsgId != 0 && echoMsgId == s.probeMsgId &&
          isHeld(chanInfo) && validChannel(stated) && stated == rxCh && rxCh != home_) {
        s.answered = true;
        s.foundCh = stated;
      }
      return;
    }
    if (!validChannel(rxCh) || rxCh != home_ || phase_ == Phase::Sweeping) return;  // not on the mesh channel
    s.everHeard = true;
    s.lastHeardMs = nowMs;
    s.heardCh = rxCh;
    s.held = isHeld(chanInfo);
    s.fails = 0;
    s.nextLookAtMs = nowMs;
    if (s.splitCh) s.healed = true;  // back on the mesh channel
    clearSplit(s);
  }

  void probeSent(uint8_t slot, uint32_t msgId) {
    if (slot < kSlots && slots_[slot].due) slots_[slot].probeMsgId = msgId;
  }

  // Result of a dwell switch (nowMs read after the switch returned).
  void applied(uint32_t nowMs, uint8_t ch, bool ok) {
    if (phase_ != Phase::Sweeping || !asked_ || switched_ || ch != dwellCh_) return;
    if (ok) {
      switched_ = true;
      dwellStartMs_ = nowMs;
    } else {
      nextDwell(nowMs);
    }
  }

  // The radio cannot be used now: back on the mesh channel without counting a miss.
  void abort(uint32_t nowMs) {
    if (phase_ != Phase::Sweeping) return;
    endSweep(nowMs, /*counted=*/false);
  }

  Out tick(const Inputs& in) {
    Out o;
    const uint32_t now = in.nowMs;
    maxCh_ = validChannel(in.maxChannel) ? in.maxChannel : 11;
    freshen(now);
    if (!in.master) {
      if (phase_ != Phase::Off) begin(now);
      return o;  // phase Off
    }
    const bool pinned = validChannel(in.pinned);
    if (!started_ || in.joined != lastJoined_ || pinned != lastPinned_) {
      if (started_ && in.joined != lastJoined_) movedCh_ = 0;  // Wi-Fi state changed again
      started_ = true;
      lastJoined_ = in.joined;
      lastPinned_ = pinned;
      if (pinned) {
        movedCh_ = 0;  // the pin decides
        home_ = in.pinned;
      }
      if (phase_ == Phase::Sweeping) endSweep(now, /*counted=*/false);
      if (phase_ == Phase::Announcing) phase_ = Phase::Idle;
      if (!in.joined) {
        for (uint8_t i = 0; i < kSlots; i++) {
          if (slots_[i].used && slots_[i].splitCh) slots_[i].nextLookAtMs = now;  // the reason may be gone
        }
        lastSweepMs_ = now - kSweepGapMs;
      }
    }

    if (in.joined) {
      phase_ = Phase::WifiHeld;
      restoreOwed_ = false;
      if (validChannel(in.meshChannel)) home_ = in.meshChannel;
    } else {
      if (phase_ == Phase::Off || phase_ == Phase::WifiHeld) phase_ = Phase::Idle;
      if (restoreOwed_ && phase_ != Phase::Sweeping && in.meshChannel == home_) restoreOwed_ = false;
      if (phase_ == Phase::Idle) {
        if (!restoreOwed_) {
          if (pinned) home_ = in.pinned;
          else if (validChannel(movedCh_)) home_ = movedCh_;
          else if (validChannel(in.meshChannel)) home_ = in.meshChannel;
        }
        if (!restoreOwed_ && !blocked(in) && age(now, lastSweepMs_) >= kSweepGapMs && anyDue(now)) startSweep(now);
      }
      if (phase_ == Phase::Sweeping) runSweep(in, now, o);
      if (phase_ == Phase::Announcing) runAnnounce(now, o);
    }

    // Outputs
    if (phase_ == Phase::Sweeping) {
      if (!o.channel) o.channel = dwellCh_ ? dwellCh_ : home_;
      o.statedChannel = home_;
    } else if (!in.joined) {
      if (restoreOwed_) o.channel = home_;
      else if (validChannel(movedCh_)) o.channel = movedCh_;
    }
    if (!in.joined && !pinned) {
      if (validChannel(movedCh_)) o.target = movedCh_;
      else if (phase_ == Phase::Sweeping || restoreOwed_ || phase_ == Phase::Announcing) o.target = home_;
    }
    if (phase_ == Phase::Announcing) o.statedChannel = annCh_;
    if (swept_ && phase_ != Phase::Sweeping) {
      swept_ = false;
      o.settle = true;
    }
    updateWhy(in, now);
    emitEvent(o);
    o.phase = phase_;
    return o;
  }

  // Status
  Phase phase() const { return phase_; }
  uint8_t movedChannel() const { return movedCh_; }
  uint8_t homeChannel() const { return home_; }
  uint8_t dwellChannel() const { return phase_ == Phase::Sweeping ? dwellCh_ : 0; }
  bool sweeping() const { return phase_ == Phase::Sweeping; }
  uint8_t movedFor() const { return movedFor1_ ? uint8_t(movedFor1_ - 1) : kNoSlot; }  // slot the mesh moved for
  bool view(uint8_t i, uint32_t nowMs, SlotView& v) const {
    if (i >= kSlots || !slots_[i].used) return false;
    const Slot& s = slots_[i];
    memcpy(v.mac, s.mac, 6);
    v.used = true;
    v.everHeard = s.everHeard;
    v.worker = s.worker;
    v.held = s.held;
    v.splitCh = s.splitCh;
    v.why = s.why;
    v.blocker = s.blocker;
    v.fails = s.fails;
    v.silentMs = age(nowMs, s.lastHeardMs);
    const int32_t d = int32_t(s.nextLookAtMs - nowMs);
    v.nextLookInMs = d > 0 ? uint32_t(d) : 0;
    return true;
  }

 private:
  struct Slot {
    uint8_t mac[6] = {};
    bool used = false, everHeard = false, worker = false, held = false, due = false, answered = false,
         reported = false, healed = false;
    uint8_t heardCh = 0, foundCh = 0, splitCh = 0, fails = 0, blocker = 0, reportedCh = 0;
    Why why = Why::None, reportedWhy = Why::None;
    uint32_t lastHeardMs = 0, nextLookAtMs = 0, probeMsgId = 0;
  };

  static uint32_t age(uint32_t now, uint32_t then) {
    const int32_t d = int32_t(now - then);
    return d < 0 ? 0 : uint32_t(d);
  }
  static void slide(uint32_t now, uint32_t& stamp) {
    if (int32_t(now - stamp) > int32_t(kMaxAgeMs)) stamp = now - kMaxAgeMs;
  }
  void freshen(uint32_t now) {
    slide(now, lastSweepMs_);
    slide(now, dwellStartMs_);
    slide(now, annStartMs_);
    slide(now, annRoundMs_);
    for (Slot& s : slots_) {
      if (!s.used) continue;
      slide(now, s.lastHeardMs);
      slide(now, s.nextLookAtMs);
    }
  }

  uint8_t find(const uint8_t mac[6]) const {
    for (uint8_t i = 0; i < kSlots; i++) {
      if (slots_[i].used && memcmp(slots_[i].mac, mac, 6) == 0) return i;
    }
    return kNoSlot;
  }
  void initSlot(uint8_t i, const uint8_t mac[6], uint32_t now) {
    slots_[i] = Slot();
    Slot& s = slots_[i];
    memcpy(s.mac, mac, 6);
    s.used = true;
    s.worker = true;
    s.lastHeardMs = now;  // silence counts from here
    s.nextLookAtMs = now;
  }
  // A slot for a newly heard worker: a free one, else a paired device never
  // heard, else one that is not a worker, else the longest-silent one that is
  // neither split nor the one the mesh moved for. Never during a sweep.
  uint8_t evictFor(uint32_t now) {
    if (phase_ == Phase::Sweeping) return kNoSlot;
    uint8_t best = kNoSlot;
    int bestRank = -1;
    uint32_t bestAge = 0;
    for (uint8_t i = 0; i < kSlots; i++) {
      const Slot& s = slots_[i];
      int rank;
      if (!s.used) rank = 4;
      else if (!s.everHeard && !s.splitCh) rank = 3;
      else if (!s.worker) rank = 2;
      else if (!s.splitCh && i != movedFor()) rank = 1;
      else continue;
      const uint32_t a = s.used ? age(now, s.lastHeardMs) : 0;
      if (rank > bestRank || (rank == bestRank && a > bestAge)) {
        best = i;
        bestRank = rank;
        bestAge = a;
      }
    }
    if (best != kNoSlot && best == movedFor()) movedFor1_ = 0;
    return best;
  }

  bool silent(const Slot& s, uint32_t now) const {
    return s.used && s.worker && age(now, s.lastHeardMs) >= kSilenceMs;
  }
  bool anyDue(uint32_t now) const {
    for (const Slot& s : slots_) {
      if (silent(s, now) && int32_t(now - s.nextLookAtMs) >= 0) return true;
    }
    return false;
  }
  static bool blocked(const Inputs& in) { return in.busy || in.wifiBusy || in.radioAway; }

  // Live on the mesh channel and held there by its Wi-Fi.
  bool heldHere(const Slot& s, uint32_t now) const {
    return s.used && s.worker && s.held && s.everHeard && s.heardCh == home_ && age(now, s.lastHeardMs) < kSilenceMs;
  }
  // Who keeps the mesh where it is: a worker held here by its Wi-Fi, or the
  // one the mesh just moved for (until it is heard on the new channel).
  uint8_t blockerFor(uint8_t i, uint32_t now) const {
    const uint8_t mf = movedFor();
    for (uint8_t j = 0; j < kSlots; j++) {
      if (j == i) continue;
      if (heldHere(slots_[j], now)) return j;
      if (j == mf && slots_[j].used && slots_[j].splitCh == home_) return j;
    }
    return kNoSlot;
  }

  // Dwell channels: the hint first (where a silent worker was last found), then
  // 1..max, never the mesh channel, each once.
  uint8_t channelAt(uint8_t idx) const {
    uint8_t n = 0;
    if (validChannel(hint_) && hint_ <= maxCh_ && hint_ != home_) {
      if (idx == 0) return hint_;
      n = 1;
    }
    for (uint8_t ch = 1; ch <= maxCh_; ch++) {
      if (ch == home_ || ch == hint_) continue;
      if (n == idx) return ch;
      n++;
    }
    return 0;
  }

  void startSweep(uint32_t now) {
    hint_ = 0;
    for (Slot& s : slots_) {
      s.due = silent(s, now);
      s.answered = false;
      s.probeMsgId = 0;
      if (s.due && !hint_) hint_ = s.splitCh ? s.splitCh : s.foundCh;
    }
    phase_ = Phase::Sweeping;
    lastSweepMs_ = now;
    sweepIdx_ = 0;
    setDwell(now);
  }
  void setDwell(uint32_t now) {
    dwellCh_ = channelAt(sweepIdx_);
    asked_ = switched_ = probed_ = false;
    dwellStartMs_ = now;
  }
  void nextDwell(uint32_t now) {
    sweepIdx_ = uint8_t(sweepIdx_ + 1);
    setDwell(now);
  }
  bool allAnswered() const {
    for (const Slot& s : slots_) {
      if (s.due && !s.answered) return false;
    }
    return true;
  }

  void runSweep(const Inputs& in, uint32_t now, Out& o) {
    if (blocked(in)) {
      endSweep(now, /*counted=*/false);
      return;
    }
    const uint16_t dwellMs = in.dwellMs ? in.dwellMs : kDwellMs;
    for (;;) {
      if (dwellCh_ == 0 || allAnswered()) {
        endSweep(now, /*counted=*/true);
        return;
      }
      o.channel = dwellCh_;
      if (!asked_) {
        asked_ = true;
        swept_ = true;
        dwellStartMs_ = now;
        o.sweepSwitch = true;
        return;
      }
      if (!switched_) {
        if (age(now, dwellStartMs_) < kApplyTimeoutMs) return;
      } else if (!probed_) {
        probed_ = true;
        for (uint8_t i = 0; i < kSlots; i++) {
          if (slots_[i].due && !slots_[i].answered) o.probeMask = uint8_t(o.probeMask | (1u << i));
        }
        return;
      } else if (age(now, dwellStartMs_) < dwellMs) {
        return;
      }
      nextDwell(now);
    }
  }

  // Back on the mesh channel. counted: the sweep ran to its end (or every
  // silent worker answered), so a worker that did not answer counts a miss.
  void endSweep(uint32_t now, bool counted) {
    phase_ = Phase::Idle;
    restoreOwed_ = true;
    dwellCh_ = 0;
    asked_ = switched_ = probed_ = false;
    uint8_t mover = kNoSlot;
    for (uint8_t i = 0; i < kSlots; i++) {
      Slot& s = slots_[i];
      if (!s.due) continue;
      s.due = false;
      s.probeMsgId = 0;
      if (!counted) continue;  // still due: looked for again once the hold ends
      if (s.fails < 255) s.fails++;
      s.nextLookAtMs = now + gapAfter(s.fails);
      if (!s.answered) {
        s.foundCh = 0;
        s.splitCh = 0;  // not found anywhere: no longer a known split (not a heal: no event)
        s.reported = false;
        s.reportedCh = 0;
        s.reportedWhy = Why::None;
        if (i == movedFor()) movedFor1_ = 0;
        continue;
      }
      s.answered = false;
      s.splitCh = s.foundCh;
      if (mover == kNoSlot && moveAllowed(i, now)) mover = i;
    }
    if (mover != kNoSlot) {
      phase_ = Phase::Announcing;
      annCh_ = slots_[mover].splitCh;
      annFrom_ = home_;
      movedFor1_ = uint8_t(mover + 1);
      annStarted_ = false;
    }
  }

  bool moveAllowed(uint8_t i, uint32_t now) const {
    const Slot& s = slots_[i];
    return !lastJoined_ && !lastPinned_ && validChannel(s.splitCh) && s.splitCh <= maxCh_ && s.splitCh != home_ &&
           blockerFor(i, now) == kNoSlot;
  }

  // The move is stated on the old channel (once the radio is back on it), then made.
  void runAnnounce(uint32_t now, Out& o) {
    if (restoreOwed_) return;  // the radio is not back on the old channel yet
    if (!annStarted_) {
      annStarted_ = true;
      annStartMs_ = now;
      annRoundMs_ = now;
      o.announce = annCh_;
      return;
    }
    if (age(now, annStartMs_) >= kAnnounceMs) {
      movedCh_ = annCh_;
      home_ = annCh_;
      phase_ = Phase::Idle;
      pendingMoved_ = true;
      return;
    }
    if (age(now, annRoundMs_) >= kAnnounceRoundMs) {
      annRoundMs_ = now;
      o.announce = annCh_;
    }
  }

  void clearSplit(Slot& s) {
    s.splitCh = 0;
    s.foundCh = 0;
    s.why = Why::None;
  }

  void updateWhy(const Inputs& in, uint32_t now) {
    for (uint8_t i = 0; i < kSlots; i++) {
      Slot& s = slots_[i];
      if (!s.used || !s.splitCh) {
        s.why = Why::None;
        continue;
      }
      Why w;
      s.blocker = 0;
      if (s.splitCh == home_ || (phase_ == Phase::Announcing && annCh_ == s.splitCh)) {
        w = Why::Moving;
      } else if (in.joined) {
        w = Why::WifiMaster;
      } else if (validChannel(in.pinned)) {
        w = Why::Pinned;
      } else if (s.splitCh > maxCh_) {
        w = Why::OutOfRange;
      } else {
        const uint8_t b = blockerFor(i, now);
        if (b != kNoSlot) {
          w = Why::OtherWorker;
          s.blocker = b;
        } else {
          w = Why::Pending;
          if (s.why != Why::Pending && phase_ != Phase::Sweeping) s.nextLookAtMs = now;  // look again soon
        }
      }
      s.why = w;
    }
  }

  // One change per tick: the move, then a split newly known (or its reason
  // changed), then a heal. Pending is not reported (it ends at the next look).
  void emitEvent(Out& o) {
    if (pendingMoved_) {
      pendingMoved_ = false;
      o.event = Event::Moved;
      o.eventSlot = movedFor();
      o.eventFrom = annFrom_;
      o.eventTo = movedCh_;
      return;
    }
    for (uint8_t i = 0; i < kSlots; i++) {
      Slot& s = slots_[i];
      if (!s.used) continue;
      if (s.splitCh && s.why != Why::Pending && (!s.reported || s.reportedCh != s.splitCh || s.reportedWhy != s.why)) {
        s.reported = true;
        s.reportedCh = s.splitCh;
        s.reportedWhy = s.why;
        o.event = Event::Split;
        o.eventSlot = i;
        return;
      }
      if (s.healed) {
        s.healed = false;
        const bool wasReported = s.reported;
        s.reported = false;
        s.reportedCh = 0;
        s.reportedWhy = Why::None;
        if (wasReported) {
          o.event = Event::Healed;
          o.eventSlot = i;
          return;
        }
      }
    }
  }

  // All-zero default state (EXT_RAM_BSS_ATTR is zero-filled).
  Slot slots_[kSlots];
  Phase phase_ = Phase::Off;
  bool started_ = false, lastJoined_ = false, lastPinned_ = false, restoreOwed_ = false, swept_ = false,
       asked_ = false, switched_ = false, probed_ = false, annStarted_ = false, pendingMoved_ = false;
  uint8_t home_ = 0, movedCh_ = 0, maxCh_ = 0, hint_ = 0, sweepIdx_ = 0, dwellCh_ = 0, annCh_ = 0, annFrom_ = 0;
  uint8_t movedFor1_ = 0;  // the slot the mesh moved for, plus 1 (0 none: the zero-filled default)
  uint32_t lastSweepMs_ = 0, dwellStartMs_ = 0, annStartMs_ = 0, annRoundMs_ = 0;
};

}  // namespace espnowseek

#endif  // SYSTEM_ESPNOW_CHANNEL_SEEK_CORE_H
