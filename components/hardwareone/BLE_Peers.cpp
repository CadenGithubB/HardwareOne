// =============================================================================
// BLE_Peers.cpp — runtime peer registry implementation
// =============================================================================
//
// IDENTITY-GENERATION BUMP SITE
// -----------------------------
// `bleStampPairedByIfBlank` bumps gIdentityGeneration when it successfully
// stamps a previously-empty pairedByUser. That signals to consumers (e.g.
// FileManager's directory cache) that the G2 hijack identity just gained
// a real user, and any cache that was filled under the previous (anon /
// blank) identity should re-fill. The bump is one line, immediately after
// setSetting succeeds — see CASE C inside the helper. The corresponding
// consumer protocol lives in System_AuthIdentity.h.

#include "BLE_Peers.h"
#include "BLE_PhonePipeKeys.h"  // peers.phone enrolment keys, shared with factory reset

#if ENABLE_BLUETOOTH

#include "System_Settings.h"   // setSetting, persisted peer rows
#include "BLE_Server.h"         // live server/client role predicates
#include "System_Debug.h"
#include "System_Utils.h"      // RETURN_VALID_IF_VALIDATE_CSTR, parseBoolArg
#include "System_Command.h"    // CommandEntry, ensureDebugBuffer, getDebugBuffer
#include "System_MemUtil.h"    // PSRAM_JSON_DOC
#include <ArduinoJson.h>
#include "System_User.h"
#include "System_AuthIdentity.h"  // currentAuthContext + bumpIdentityGeneration

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>
#include <esp_attr.h>  // EXT_RAM_BSS_ATTR

// -----------------------------------------------------------------------------
// Storage
// -----------------------------------------------------------------------------

struct BlePeerData {
  String mac1;
  String mac2;
  bool autoReconnect = false;
  // Separate from the legacy console MAC. Only verified pipe enrollment writes this.
  String pipeEnrollment;
};
// PSRAM: every access holds the recursive PeerDataGuard mutex (task context
// only), and peerConfigApply snapshots effAuto before taking sReconnectMux,
// so no byte of this array is read or written inside a spinlock window.
// The rollback writes in the bail paths run AFTER portEXIT — keep it that way.
static EXT_RAM_BSS_ATTR BlePeerData sBlePeerData[BLE_PEER_MAX] = {};

namespace {

// Arduino String fields are retained only as the settings-file compatibility
// mirror. Runtime policy/targets live in fixed storage below. Guard every
// mirror mutation/snapshot with a task-level mutex; never hold it across flash
// or filesystem I/O.
StaticSemaphore_t sPeerDataMutexStorage;
SemaphoreHandle_t sPeerDataMutex = nullptr;
portMUX_TYPE sPeerDataInitMux = portMUX_INITIALIZER_UNLOCKED;

SemaphoreHandle_t peerDataMutex() {
  portENTER_CRITICAL(&sPeerDataInitMux);
  if (!sPeerDataMutex) {
    sPeerDataMutex =
        xSemaphoreCreateRecursiveMutexStatic(&sPeerDataMutexStorage);
  }
  SemaphoreHandle_t mutex = sPeerDataMutex;
  portEXIT_CRITICAL(&sPeerDataInitMux);
  return mutex;
}

class PeerDataGuard {
 public:
  explicit PeerDataGuard(TickType_t wait = portMAX_DELAY) {
    SemaphoreHandle_t mutex = peerDataMutex();
    locked_ = mutex && xSemaphoreTakeRecursive(mutex, wait) == pdTRUE;
  }
  ~PeerDataGuard() {
    if (locked_) xSemaphoreGiveRecursive(sPeerDataMutex);
  }
  explicit operator bool() const { return locked_; }
 private:
  bool locked_ = false;
};

struct PeerReconnectRuntime {
  bool userDisconnect = false;
  bool wantReconnect = false;
  bool reseekEvenIfNoAuto = false;
  bool autoReconnect = false;
  bool hasSavedTarget = false;
  bool ownerAuthorityAvailable = false;
  bool admissionInFlight = false;
  // The admitted job was dropped unrun before its admission was committed.
  bool droppedBeforeCommit = false;
  uint8_t launchedAttempts = 0;
  uint32_t dueMs = 0;
  // Phone only: a one-shot reseek (manual openphone, a radio restore) keeps
  // retrying until this time instead of ending after its first attempt. 0:
  // no window.
  uint32_t reseekUntilMs = 0;
  // The last admission result (BlePeerConnectAdmission), 0xff before any.
  uint8_t lastAdmission = 0xff;
  uint32_t intentGeneration = 0;
  uint32_t identityGeneration = 0;
  uint32_t ownerGeneration = 0;
  BlePeerSavedTarget savedTarget;
};

PeerReconnectRuntime sReconnect[BLE_PEER_MAX];
// The phone's reseek windows: a manual openphone, and a radio restore
// (blePeerRequestReseek: recycle, role switch, stuck-phone recovery).
constexpr uint32_t kPhoneManualReseekWindowMs = 60000;
constexpr uint32_t kPhoneRestoreReseekWindowMs = 120000;
char sPhoneConsoleAddress[BLE_PEER_ADDRESS_TEXT_CAPACITY]{};
portMUX_TYPE sReconnectMux = portMUX_INITIALIZER_UNLOCKED;

uint32_t nextReconnectGeneration(uint32_t current) {
  do {
    ++current;
  } while (current == 0);
  return current;
}

void reconnectBumpIntentLocked(PeerReconnectRuntime& state) {
  state.intentGeneration = nextReconnectGeneration(state.intentGeneration);
}

void reconnectBumpIdentityLocked(PeerReconnectRuntime& state) {
  state.identityGeneration =
      nextReconnectGeneration(state.identityGeneration);
}

// The phone's reseek window (reseekUntilMs) is still open at `now`.
bool reseekWindowOpenLocked(const PeerReconnectRuntime& state, uint32_t now) {
  return state.reseekUntilMs != 0 && (int32_t)(state.reseekUntilMs - now) > 0;
}

// Opens (or extends) the reseek window to now + windowMs; never shortens it.
void reseekWindowExtendLocked(PeerReconnectRuntime& state, uint32_t now,
                              uint32_t windowMs) {
  if (!windowMs) return;
  uint32_t until = now + windowMs;
  if (!until) until = 1;
  if (!reseekWindowOpenLocked(state, now) ||
      (int32_t)(until - state.reseekUntilMs) > 0) {
    state.reseekUntilMs = until;
  }
}

// Publish fixed-size mirrors of persisted reconnect configuration. Arduino
// Strings remain the persistence representation, but callback/main-loop
// scheduling never reads them concurrently after this publication.
bool copySavedAddress(const String& source,
                      char (&destination)[BLE_PEER_ADDRESS_TEXT_CAPACITY]) {
  destination[0] = '\0';
  if (source.length() == 0) return true;
  if (source.length() >= BLE_PEER_ADDRESS_TEXT_CAPACITY) return false;
  strlcpy(destination, source.c_str(), sizeof(destination));
  return true;
}

struct PeerConfigApplyResult {
  bool applied = false;
  bool targetChanged = false;
  bool policyChanged = false;
  bool persistenceChanged = false;
  uint32_t identityGeneration = 0;
};

enum class PeerIntentAction : uint8_t {
  Preserve = 0,
  UserDisconnect,
  UserConnect,
};

// One coherent persistence/runtime transaction. Every target or auto-policy
// writer takes PeerDataGuard first and publishes the fixed scheduler mirror
// before releasing it. Readers therefore observe either the old tuple or the
// new tuple; they can no longer combine a new persisted MAC with an old
// reconnect policy (or vice versa).
PeerConfigApplyResult peerConfigApply(
    BlePeerKind kind,
    bool replaceMac1, const String& requestedMac1,
    bool replaceMac2, const String& requestedMac2,
    bool replaceAutoReconnect, bool requestedAutoReconnect,
    uint32_t expectedIdentityGeneration = 0,
    PeerIntentAction intentAction = PeerIntentAction::Preserve,
    uint32_t expectedOwnerGeneration = 0,
    bool requireOwnerAuthority = false) {
  PeerConfigApplyResult result;
  if (kind >= BLE_PEER_MAX) return result;
  PeerDataGuard guard;
  if (!guard) return result;

  BlePeerData& data = sBlePeerData[kind];
  const String oldMac1 = data.mac1;
  const String oldMac2 = data.mac2;
  const bool oldAutoReconnect = data.autoReconnect;
  if (replaceMac1) data.mac1 = requestedMac1;
  if (replaceMac2) data.mac2 = requestedMac2;
  if (replaceAutoReconnect) data.autoReconnect = requestedAutoReconnect;
  // sBlePeerData lives in PSRAM: capture the effective (post-update) policy
  // before portENTER_CRITICAL so the spinlock window never touches external
  // RAM. Must stay AFTER the conditional write above.
  const bool effAuto = data.autoReconnect;

  char phoneConsoleAddress[BLE_PEER_ADDRESS_TEXT_CAPACITY]{};
  if (kind == BLE_PEER_PHONE) (void)copySavedAddress(data.mac1, phoneConsoleAddress);
  BlePeerSavedTarget target;
  // A legacy phone console MAC never grants pipe reconnect authority.
  const bool mac1Representable = copySavedAddress(
      kind == BLE_PEER_PHONE ? data.pipeEnrollment : data.mac1, target.mac1);

  const bool mac2Representable = copySavedAddress(data.mac2, target.mac2);
  // G2 can legitimately have only one temple persisted. The right temple is
  // stored in mac2, so treating mac1 as the universal gate strands a
  // right-only pairing even though the coordinator can reconnect it.
  const bool hasSavedTarget =
      (mac1Representable && target.mac1[0] != '\0') ||
      (kind == BLE_PEER_G2_GLASSES && mac2Representable &&
       target.mac2[0] != '\0');
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if ((expectedIdentityGeneration != 0 &&
       state.identityGeneration != expectedIdentityGeneration) ||
      (expectedOwnerGeneration != 0 &&
       state.ownerGeneration != expectedOwnerGeneration) ||
      (requireOwnerAuthority && !state.ownerAuthorityAvailable)) {
    portEXIT_CRITICAL(&sReconnectMux);
    data.mac1 = oldMac1;
    data.mac2 = oldMac2;
    data.autoReconnect = oldAutoReconnect;
    return result;
  }
  const bool firstIdentity = state.identityGeneration == 0;
  result.targetChanged =
      memcmp(state.savedTarget.mac1, target.mac1,
             sizeof(target.mac1)) != 0 ||
      memcmp(state.savedTarget.mac2, target.mac2,
             sizeof(target.mac2)) != 0 ||
      state.savedTarget.addressType1 != target.addressType1 ||
      state.savedTarget.addressType2 != target.addressType2 ||
      state.savedTarget.addressType1Known != target.addressType1Known ||
      state.savedTarget.addressType2Known != target.addressType2Known;
  result.persistenceChanged = oldMac1 != data.mac1 || oldMac2 != data.mac2 ||
      oldAutoReconnect != data.autoReconnect;
  result.policyChanged = state.autoReconnect != effAuto;
  state.autoReconnect = effAuto;
  state.hasSavedTarget = hasSavedTarget;
  state.savedTarget = target;
  if (kind == BLE_PEER_PHONE)
    memcpy(sPhoneConsoleAddress, phoneConsoleAddress, sizeof(sPhoneConsoleAddress));
  if (!hasSavedTarget ||
      (!effAuto && !state.reseekEvenIfNoAuto)) {
    state.wantReconnect = false;
    state.launchedAttempts = 0;
    state.dueMs = 0;
    if (!hasSavedTarget) state.reseekEvenIfNoAuto = false;
  }
  if (result.targetChanged || firstIdentity) reconnectBumpIdentityLocked(state);
  if (intentAction == PeerIntentAction::UserDisconnect) {
    state.userDisconnect = true;
    state.wantReconnect = false;
    state.reseekEvenIfNoAuto = false;
    state.launchedAttempts = 0;
    state.dueMs = 0;
  } else if (intentAction == PeerIntentAction::UserConnect) {
    state.userDisconnect = false;
    state.wantReconnect = false;
    state.reseekEvenIfNoAuto = false;
    state.launchedAttempts = 0;
    state.dueMs = 0;
  }
  if (intentAction != PeerIntentAction::Preserve || result.policyChanged ||
      state.intentGeneration == 0) {
    reconnectBumpIntentLocked(state);
  }
  result.identityGeneration = state.identityGeneration;
  result.applied = true;
  portEXIT_CRITICAL(&sReconnectMux);
  if (!mac1Representable || !mac2Representable) {
    WARN_BLUETOOTHF("[BLE-Peers] saved address for kind=%u exceeds %u text bytes; reconnect target rejected",
                    (unsigned)kind,
                    (unsigned)(BLE_PEER_ADDRESS_TEXT_CAPACITY - 1));
  }
  return result;
}

void reconnectPublishOwnerAuthority(BlePeerKind kind, bool available,
                                    uint32_t ownerGeneration) {
  if (kind >= BLE_PEER_MAX) return;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.ownerAuthorityAvailable != available ||
      state.ownerGeneration != ownerGeneration ||
      state.identityGeneration == 0) {
    state.ownerAuthorityAvailable = available;
    state.ownerGeneration = ownerGeneration;
    reconnectBumpIdentityLocked(state);
    if (!available) {
      state.userDisconnect = true;
      state.wantReconnect = false;
      state.reseekEvenIfNoAuto = false;
      state.launchedAttempts = 0;
      state.dueMs = 0;
      reconnectBumpIntentLocked(state);
    }
  }
  portEXIT_CRITICAL(&sReconnectMux);
}

// pairedByUser is persisted as an Arduino String for settings compatibility,
// but it is also an execution authority read from several tasks. Keep the
// runtime authority in fixed storage behind one mutex; the String is only a
// mirror updated under that same mutex and serialized via snapshots below.
// No peer-owner lock is ever held across writeSettingsJson()/user-database I/O.
struct PeerOwnerAuthority {
  char user[kPublicUsernameMaxLen + 1] = {};
  uint32_t generation = 0;
  TransportSessionEpoch transportEpoch = kNoTransportSessionEpoch;
};

// PSRAM: every access takes the recursive PeerOwnerGuard mutex itself (verified
// 2026-08-19). The adjacent mutex storage + init spinlock MUST stay internal.
EXT_RAM_BSS_ATTR PeerOwnerAuthority sPeerOwner[BLE_PEER_MAX];
StaticSemaphore_t sPeerOwnerMutexStorage;
SemaphoreHandle_t sPeerOwnerMutex = nullptr;
portMUX_TYPE sPeerOwnerInitMux = portMUX_INITIALIZER_UNLOCKED;

SemaphoreHandle_t peerOwnerMutex() {
  SemaphoreHandle_t mutex = nullptr;
  portENTER_CRITICAL(&sPeerOwnerInitMux);
  if (!sPeerOwnerMutex) {
    sPeerOwnerMutex =
        xSemaphoreCreateRecursiveMutexStatic(&sPeerOwnerMutexStorage);
  }
  mutex = sPeerOwnerMutex;
  portEXIT_CRITICAL(&sPeerOwnerInitMux);
  return mutex;
}

class PeerOwnerGuard {
 public:
  explicit PeerOwnerGuard(TickType_t wait = portMAX_DELAY) {
    SemaphoreHandle_t mutex = peerOwnerMutex();
    locked_ = mutex && xSemaphoreTakeRecursive(mutex, wait) == pdTRUE;
  }
  ~PeerOwnerGuard() {
    if (locked_) xSemaphoreGiveRecursive(sPeerOwnerMutex);
  }
  explicit operator bool() const { return locked_; }

 private:
  bool locked_ = false;
};

uint32_t nextPeerOwnerGeneration(uint32_t current) {
  do {
    ++current;
  } while (current == 0);
  return current;
}

// Publish one owner incarnation. The caller has already resolved/validated
// `user`; this function performs no filesystem work. G2 is the only peer kind
// that currently submits commands, so it alone consumes a central transport
// session slot. Returns true only when the authority actually changed.
bool peerOwnerPublish(BlePeerKind kind, const String& user,
                      bool onlyIfBlank) {
  if (kind >= BLE_PEER_MAX || user.length() > kPublicUsernameMaxLen) {
    return false;
  }
  PeerOwnerGuard guard;
  if (!guard) return false;

  PeerOwnerAuthority& authority = sPeerOwner[kind];
  if (onlyIfBlank && authority.user[0] != '\0') return false;

  const bool sameUser = user == authority.user;
  const bool liveG2Epoch =
      kind == BLE_PEER_G2_GLASSES &&
      authority.transportEpoch != kNoTransportSessionEpoch &&
      transportSessionEpochIsLive(SOURCE_G2_GLASSES,
                                  authority.transportEpoch);
  if (sameUser &&
      (user.length() == 0 || kind != BLE_PEER_G2_GLASSES || liveG2Epoch)) {
    return false;
  }

  const TransportSessionEpoch oldEpoch = authority.transportEpoch;
  authority.transportEpoch = kNoTransportSessionEpoch;
  transportSessionClose(SOURCE_G2_GLASSES, oldEpoch);

  // The outg2 stream was opted into under the owner who is leaving.
  if (kind == BLE_PEER_G2_GLASSES && !sameUser && authority.user[0] != '\0') {
    gOutputFlags &= ~MSG_ROUTE_G2;
  }

  authority.generation = nextPeerOwnerGeneration(authority.generation);
  strlcpy(authority.user, user.c_str(), sizeof(authority.user));
  if (kind == BLE_PEER_G2_GLASSES && user.length() > 0) {
    authority.transportEpoch = transportSessionOpen(SOURCE_G2_GLASSES);
  }
  const bool authorityAvailable =
      user.length() > 0 &&
      (kind != BLE_PEER_G2_GLASSES ||
       authority.transportEpoch != kNoTransportSessionEpoch);
  reconnectPublishOwnerAuthority(kind, authorityAvailable,
                                 authority.generation);
  return true;
}

void peerOwnerPersistAfterUnlock(BlePeerKind kind, const char* reason) {
  // Deliberately outside PeerOwnerGuard: an immediate persistence request
  // takes FsLock and calls blePeersWriteJson(), which takes a fresh owner
  // snapshot. A scoped settings batch may instead record this write as dirty.
  (void)requestSettingsPersist();
  bumpIdentityGeneration(reason ? reason : "ble.peer_owner");
}

bool savedTargetMatches(const BlePeerSavedTarget& left,
                        const BlePeerSavedTarget& right) {
  return memcmp(left.mac1, right.mac1, sizeof(left.mac1)) == 0 &&
         memcmp(left.mac2, right.mac2, sizeof(left.mac2)) == 0 &&
         left.addressType1 == right.addressType1 &&
         left.addressType2 == right.addressType2 &&
         left.addressType1Known == right.addressType1Known &&
         left.addressType2Known == right.addressType2Known;
}

bool connectRequestIsCurrentLocked(
    const PeerReconnectRuntime& state,
    const BlePeerConnectRequest& request) {
  const bool policyStillAllows =
      request.autoReconnect ? state.autoReconnect : request.explicitReseek;
  return state.intentGeneration == request.intentGeneration &&
         state.identityGeneration == request.identityGeneration &&
         policyStillAllows && !state.userDisconnect &&
         state.hasSavedTarget && state.ownerAuthorityAvailable &&
         savedTargetMatches(state.savedTarget, request.savedTarget);
}

void noteLinkUpLocked(PeerReconnectRuntime& state) {
  state.wantReconnect = false;
  state.reseekEvenIfNoAuto = false;
  state.launchedAttempts = 0;
  state.dueMs = 0;
  state.reseekUntilMs = 0;
  reconnectBumpIntentLocked(state);
}
}  // namespace

bool blePeerReconnectSnapshot(BlePeerKind kind,
                              BlePeerReconnectSnapshot& out) {
  out = BlePeerReconnectSnapshot{};
  if (kind >= BLE_PEER_MAX) return false;
  portENTER_CRITICAL(&sReconnectMux);
  const PeerReconnectRuntime& state = sReconnect[kind];
  out.intentGeneration = state.intentGeneration;
  out.identityGeneration = state.identityGeneration;
  out.userDisconnect = state.userDisconnect;
  out.wantsReconnect = state.wantReconnect;
  out.explicitReseek = state.reseekEvenIfNoAuto;
  out.autoReconnect = state.autoReconnect;
  out.hasSavedTarget = state.hasSavedTarget;
  out.ownerAuthorityAvailable = state.ownerAuthorityAvailable;
  out.admissionInFlight = state.admissionInFlight;
  out.launchedAttempts = state.launchedAttempts;
  out.dueMs = state.dueMs;
  out.reseekUntilMs = state.reseekUntilMs;
  out.lastAdmission = state.lastAdmission;
  portEXIT_CRITICAL(&sReconnectMux);
  return true;
}

bool blePeerAutoReconnectEnabled(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return false;
  portENTER_CRITICAL(&sReconnectMux);
  const bool enabled = sReconnect[kind].autoReconnect;
  portEXIT_CRITICAL(&sReconnectMux);
  return enabled;
}

void blePeerPhoneConsoleAddressSnapshot(char (&out)[BLE_PEER_ADDRESS_TEXT_CAPACITY]) {
  portENTER_CRITICAL(&sReconnectMux);
  memcpy(out, sPhoneConsoleAddress, sizeof(out));
  portEXIT_CRITICAL(&sReconnectMux);
}

bool blePeerSavedTargetSnapshot(BlePeerKind kind,
                                BlePeerSavedTargetSnapshot& out) {
  out = BlePeerSavedTargetSnapshot{};
  if (kind >= BLE_PEER_MAX) return false;
  portENTER_CRITICAL(&sReconnectMux);
  const PeerReconnectRuntime& state = sReconnect[kind];
  out.identityGeneration = state.identityGeneration;
  out.target = state.savedTarget;
  portEXIT_CRITICAL(&sReconnectMux);
  return true;
}

bool blePeerConnectRequestIsCurrent(
    BlePeerKind kind, const BlePeerConnectRequest& request) {
  if (kind >= BLE_PEER_MAX || request.intentGeneration == 0 ||
      request.identityGeneration == 0 ||
      (!request.autoReconnect && !request.explicitReseek)) {
    return false;
  }
  bool current = false;
  portENTER_CRITICAL(&sReconnectMux);
  const PeerReconnectRuntime& state = sReconnect[kind];
  current = connectRequestIsCurrentLocked(state, request);
  portEXIT_CRITICAL(&sReconnectMux);
  return current;
}

bool blePeerBeginManualConnectRequest(
    BlePeerKind kind, BlePeerConnectRequest& out) {
  out = BlePeerConnectRequest{};
  if (kind >= BLE_PEER_MAX) return false;

  bool admitted = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.hasSavedTarget && state.ownerAuthorityAvailable) {
    // A manual saved-target request supersedes any scheduler incarnation and
    // carries the exact target/identity it admitted. A later OFF, disconnect,
    // owner change, or target replacement advances one of these generations
    // and makes the queued job harmless.
    state.userDisconnect = false;
    // Preserve persistent retry intent until the asynchronous job actually
    // succeeds. If queue allocation/admission fails after this snapshot, the
    // normal scheduler must still have work to retry instead of silently
    // stranding a down peer. A manual gesture also re-enables retry after an
    // older explicit disconnect when auto-reconnect remains configured.
    if (state.autoReconnect && !state.wantReconnect) {
      state.wantReconnect = true;
      state.dueMs = millis() + 5000;
      if (!state.dueMs) state.dueMs = 1;  // 0 reads as "due now"
    }
    if (kind == BLE_PEER_PHONE) {
      // A manual openphone starts a fresh burst: the attempt it admits, then
      // 2/4/8/16 s retries (blePeerNoteAttemptFailed) for 60 s, even with
      // auto-reconnect off. The pipe calls this only with no job in flight.
      state.launchedAttempts = 0;
      reseekWindowExtendLocked(state, millis(), kPhoneManualReseekWindowMs);
    }
    reconnectBumpIntentLocked(state);
    out.intentGeneration = state.intentGeneration;
    out.identityGeneration = state.identityGeneration;
    out.autoReconnect = false;
    out.explicitReseek = true;
    out.savedTarget = state.savedTarget;
    admitted = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return admitted;
}

bool blePeerOwnerSessionSnapshot(BlePeerKind kind,
                                 BlePeerOwnerSession& out) {
  out = BlePeerOwnerSession{};
  if (kind >= BLE_PEER_MAX) return false;
  PeerOwnerGuard guard;
  if (!guard) return false;
  const PeerOwnerAuthority& authority = sPeerOwner[kind];
  out.user = authority.user;
  out.generation = authority.generation;
  out.transportEpoch = authority.transportEpoch;
  return true;
}

bool blePeerOwnerSessionIsCurrent(BlePeerKind kind,
                                  const BlePeerOwnerSession& expected) {
  if (kind >= BLE_PEER_MAX || !expected.live()) return false;
  bool matches = false;
  {
    PeerOwnerGuard guard;
    if (!guard) return false;
    const PeerOwnerAuthority& authority = sPeerOwner[kind];
    matches = authority.generation == expected.generation &&
              authority.transportEpoch == expected.transportEpoch &&
              expected.user == authority.user;
  }
  return matches &&
         transportSessionEpochIsLive(SOURCE_G2_GLASSES,
                                     expected.transportEpoch);
}

bool blePeerOwnerSessionClearIfCurrent(
    BlePeerKind kind, const BlePeerOwnerSession& expected) {
  if (kind >= BLE_PEER_MAX || !expected.live()) return false;
  {
    PeerOwnerGuard guard;
    if (!guard) return false;
    PeerOwnerAuthority& authority = sPeerOwner[kind];
    if (authority.generation != expected.generation ||
        authority.transportEpoch != expected.transportEpoch ||
        expected.user != authority.user) {
      return false;
    }

    const TransportSessionEpoch oldEpoch = authority.transportEpoch;
    authority.transportEpoch = kNoTransportSessionEpoch;
    transportSessionClose(SOURCE_G2_GLASSES, oldEpoch);
    if (kind == BLE_PEER_G2_GLASSES) gOutputFlags &= ~MSG_ROUTE_G2;
    authority.generation = nextPeerOwnerGeneration(authority.generation);
    authority.user[0] = '\0';
    reconnectPublishOwnerAuthority(kind, false, authority.generation);
  }
  peerOwnerPersistAfterUnlock(kind, "ble.cas_clear.pairedByUser");
  return true;
}

bool blePeerOwnerSessionClear(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return false;
  const bool changed = peerOwnerPublish(kind, String(), false);
  if (changed) {
    peerOwnerPersistAfterUnlock(kind, "ble.clear.pairedByUser");
  }
  return changed;
}

// Registration table — indexed by kind. Slots are nullptr until
// bleRegisterPeer fills them. We keep the specs themselves stable
// (caller-owned, typically a static const) and just store pointers.
static const BlePeerSpec* sPeerByKind[BLE_PEER_MAX] = { nullptr };

// Insertion-ordered list for iteration. Up to BLE_PEER_MAX entries.
static const BlePeerSpec* sPeerInOrder[BLE_PEER_MAX] = { nullptr };
static size_t             sPeerCount               = 0;

// -----------------------------------------------------------------------------
// Built-in metadata-only peers
// -----------------------------------------------------------------------------
// Phone has no owning module yet — when phone integration arrives, this
// registration moves to that module. Until then, BLE_Peers owns the spec
// so the peer appears in `blepeers` and the JSON schema with macCount=1.

static const BlePeerSpec kPhonePeerSpec = {
  BLE_PEER_PHONE,
  "phone",
  "Phone",
  /*macCount=*/1,
  /*connectable=*/false,   // no connect ops yet
  /*ops=*/nullptr,
};

void bleRegisterBuiltinPeers(void) {
  bleRegisterPeer(kPhonePeerSpec);
}

// -----------------------------------------------------------------------------
// Registration
// -----------------------------------------------------------------------------

bool bleRegisterPeer(const BlePeerSpec& spec) {
  if (spec.kind >= BLE_PEER_MAX) {
    DEBUG_G2F("[BLE-Peers] Reject: kind=%u out of range", (unsigned)spec.kind);
    return false;
  }
  if (!spec.name) {
    DEBUG_G2F("[BLE-Peers] Reject: kind=%u name is null", (unsigned)spec.kind);
    return false;
  }
  // Name collision check: a different kind already using this name?
  for (size_t i = 0; i < sPeerCount; i++) {
    if (sPeerInOrder[i] &&
        sPeerInOrder[i]->kind != spec.kind &&
        strcmp(sPeerInOrder[i]->name, spec.name) == 0) {
      DEBUG_G2F("[BLE-Peers] Reject: name '%s' already used by kind=%u",
                spec.name, (unsigned)sPeerInOrder[i]->kind);
      return false;
    }
  }

  const bool firstTime = (sPeerByKind[spec.kind] == nullptr);
  sPeerByKind[spec.kind] = &spec;
  if (firstTime) {
    if (sPeerCount < BLE_PEER_MAX) sPeerInOrder[sPeerCount++] = &spec;
  } else {
    // A re-registration replaces the spec in place, keeping its order.
    // Boot registers the metadata-only phone and the pipe later swaps in
    // its connectable spec; reconnect and name lookup walk this list.
    for (size_t i = 0; i < sPeerCount; i++) {
      if (sPeerInOrder[i] && sPeerInOrder[i]->kind == spec.kind) {
        sPeerInOrder[i] = &spec;
        break;
      }
    }
  }
  DEBUG_G2F("[BLE-Peers] Registered '%s' (kind=%u, %s%s, macCount=%u)",
            spec.name, (unsigned)spec.kind,
            spec.connectable ? "connectable" : "metadata-only",
            firstTime ? "" : ", re-reg",
            (unsigned)spec.macCount);
  return true;
}

bool bleIsPeerRegistered(BlePeerKind kind) {
  return (kind < BLE_PEER_MAX) && (sPeerByKind[kind] != nullptr);
}

const BlePeerSpec* bleFindPeer(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return nullptr;
  return sPeerByKind[kind];
}

const BlePeerSpec* bleFindPeerByName(const char* name) {
  if (!name) return nullptr;
  for (size_t i = 0; i < sPeerCount; i++) {
    if (sPeerInOrder[i] && strcmp(sPeerInOrder[i]->name, name) == 0) {
      return sPeerInOrder[i];
    }
  }
  return nullptr;
}

size_t bleRegisteredPeerCount(void) { return sPeerCount; }

const BlePeerSpec* bleRegisteredPeerAt(size_t i) {
  return (i < sPeerCount) ? sPeerInOrder[i] : nullptr;
}

// -----------------------------------------------------------------------------
// MAC auto-save
// -----------------------------------------------------------------------------

// Stamp the running user's identity onto the peer record if it isn't already
// set. Callers must be explicit authenticated ownership gestures such as
// `bleautoreconnect <peer> on`, `openg2`, or an OLED scan-and-pair action.
// bleSavePeerMac deliberately does not call this helper because it also runs
// from anonymous automatic reconnect workers.
// Idempotent: once a user owns the peer, re-pairing under a different
// account doesn't silently transfer ownership. To re-assign, clear the
// peer first (e.g. via bondrm or settings edit). This avoids surprise
// privilege swaps if a non-admin briefly handles the device.
// Resolve who should own a peer when stamping. Prefer the calling task's
// TLS identity, then live serial/OLED sessions, then the device founder.
// Never returns guests or synthetic names (AuthBypass / bond-admin).
static String bleResolveStampUsername(BlePeerKind kind) {
  String who = currentAuthContext().user;
  auto usable = [](const String& u) -> bool {
    if (u.length() == 0) return false;
    if (u.equalsIgnoreCase(kAuthBypassUser)) return false;
    if (u.equalsIgnoreCase(kBondAdminUser)) return false;
    // Positive account resolution is intentional. `isGuestUser()` falls back
    // to ordinary User when users.json is unavailable; pair ownership is
    // persistent authority, so unknown/malformed/missing identities fail
    // closed just like targeted session control.
    String role;
    return getUserAuthorizationRole(u, role) && role != kRoleGuest;
  };

  // The UART host link is a machine channel: its account must never become
  // the lens's persistent pair-time owner (the stamp outlives the session and
  // grants the lens that identity until re-pair). Fall through to the live
  // human sessions / device owner below instead.
  if (currentAuthContext().transport == SOURCE_UART) who = String();

  if (usable(who)) return who;

  String displayUser;
  bool displayAuthed = false;
  (void)localDisplayTransportSessionSnapshot(displayUser, displayAuthed);
  if (displayAuthed && usable(displayUser)) return displayUser;

  String serialUser;
  bool serialAuthed = false;
  (void)serialTransportSessionSnapshot(serialUser, serialAuthed);
  if (serialAuthed && usable(serialUser)) return serialUser;

  // An explicit ownership gesture can originate from a UI/command path whose
  // task-local identity is empty. After checking the live human sessions,
  // fall back to the non-guest device founder for that explicit gesture.
  (void)kind;
  String owner = getDeviceOwnerUsername();
  if (usable(owner)) return owner;
  return String();
}

void bleStampPairedByIfBlank(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  const BlePeerSpec* spec = bleFindPeer(kind);
  const char* name = spec ? spec->name : "?";
  const char* task = pcTaskGetName(xTaskGetCurrentTaskHandle());

  // CASE A — peer already owned. Idempotent re-pair gestures land here.
  BlePeerOwnerSession existing;
  (void)blePeerOwnerSessionSnapshot(kind, existing);
  if (existing.user.length() > 0) {
    // A G2 owner whose central epoch could not be allocated remains
    // fail-closed. A later explicit stamp is allowed to retry publication.
    if (kind == BLE_PEER_G2_GLASSES && !existing.live() &&
        peerOwnerPublish(kind, existing.user, false)) {
      (void)blePeerOwnerSessionSnapshot(kind, existing);
      if (existing.live()) {
        // The durable username did not change, so do not rewrite settings.
        // The boot-local authority incarnation did change; invalidate caches
        // that may have observed the earlier fail-closed state.
        bumpIdentityGeneration("ble.reopen.pairedByUser");
      }
    }
    DEBUG_G2F("[BLE-Peers] stamp '%s': already owned by '%s' — no-op (task='%s')",
              name, existing.user.c_str(), task ? task : "?");
    return;
  }

  // CASE B — resolve an owner (TLS → live session → device founder).
  // Historically TLS-empty paths (boot reconnect workers, G2 stuck-stamp)
  // silently skipped and left mac/autoReconnect without pairedByUser.
  String who = bleResolveStampUsername(kind);
  if (who.length() == 0) {
    WARN_BLUETOOTHF("stamp '%s' SKIPPED: no usable owner (task='%s', no task-local identity/session/owner account).",
                    name, task ? task : "?");
    WARN_BLUETOOTHF("  Effect: peer '%s' remains UNOWNED until a real user pairs it.",
                    name);
    WARN_BLUETOOTHF("  Recovery: log in (web/serial/OLED) and run `bleautoreconnect %s on` or `openg2`.",
                    name);
    return;
  }

  // CASE C — stamping happens here.
  const bool fromTls = (currentAuthContext().user == who);
  // Resolve outside the peer lock, then publish only if the owner is still
  // blank. Concurrent pair/reconnect workers cannot overwrite one another.
  if (!peerOwnerPublish(kind, who, true)) {
    BlePeerOwnerSession winner;
    (void)blePeerOwnerSessionSnapshot(kind, winner);
    DEBUG_G2F("[BLE-Peers] stamp '%s': owner race won by '%s' (task='%s')",
              name,
              winner.user.length() ? winner.user.c_str() : "(none)",
              task ? task : "?");
    return;
  }
  peerOwnerPersistAfterUnlock(kind, "ble.stamp.pairedByUser");
#if ENABLE_HTTP_SERVER
  // One-time security-audit record — G2 only. The glasses have no credential
  // login, so pair-time is when their owning user is captured (this is the
  // login-equivalent for that transport). Other BLE peers (ring/phone) aren't
  // audited here: pairing them isn't a login and doesn't grant command rights.
  if (kind == BLE_PEER_G2_GLASSES) {
    logAuthAttempt(true, "g2/pair", who, String("ble"),
                   fromTls ? "G2 glasses paired" : "G2 glasses owner healed");
  }
#endif
  DEBUG_G2F("[BLE-Peers] stamp '%s': pairedByUser='%s' (from task='%s'%s)",
            name, who.c_str(), task ? task : "?",
            fromTls ? "" : ", healed/fallback");
}

void bleSavePeerMac(BlePeerKind kind, const String& mac1, const String& mac2) {
  if (kind >= BLE_PEER_MAX) return;
  const BlePeerSpec* spec = bleFindPeer(kind);
  BlePeerOwnerSession owner;
  (void)blePeerOwnerSessionSnapshot(kind, owner);
  DEBUG_G2F("[BLE-Peers] savePeerMac '%s' enter: mac1='%s' mac2='%s' currentUser='%s' priorPairedBy='%s' task='%s'",
            spec ? spec->name : "?",
            mac1.c_str(), mac2.c_str(),
            currentAuthContext().user.c_str(),
            owner.user.c_str(),
            pcTaskGetName(xTaskGetCurrentTaskHandle()));
  const PeerConfigApplyResult applied = peerConfigApply(
      kind, mac1.length() > 0, mac1, mac2.length() > 0, mac2,
      false, false);
  if (!applied.applied) return;
  if (applied.persistenceChanged) (void)requestSettingsPersist();
  // Deliberately do not establish owner authority here. This function also
  // runs on anonymous auto-reconnect workers; ownership must be captured at
  // an explicit authenticated pairing or autoReconnect-enable intent site.
  // Don't auto-flip autoReconnect — that's an explicit user opt-in. Pairing
  // saves the MAC; turning on auto-reconnect is a separate gesture.
  DEBUG_G2F("[BLE-Peers] Saved MAC for '%s': mac1='%s'%s%s",
            spec ? spec->name : "?",
            mac1.c_str(),
            mac2.length() > 0 ? " mac2='" : "",
            mac2.length() > 0 ? mac2.c_str() : "");
}

bool bleSavePeerMacIfIdentityCurrent(
    BlePeerKind kind, uint32_t expectedIdentityGeneration,
    const String& mac1, const String& mac2) {
  if (kind >= BLE_PEER_MAX || expectedIdentityGeneration == 0) return false;
  const PeerConfigApplyResult applied = peerConfigApply(
      kind, mac1.length() > 0, mac1, mac2.length() > 0, mac2,
      false, false, expectedIdentityGeneration);
  if (!applied.applied) return false;
  if (applied.persistenceChanged) (void)requestSettingsPersist();
  return true;
}

bool blePeerCommitLearnedTargetIfCurrent(
    BlePeerKind kind, uint32_t intentGeneration,
    uint32_t identityGeneration, const String& mac1,
    const String& mac2, uint8_t replaceMask, bool completeTopology,
    bool* persistNeeded) {
  if (persistNeeded) *persistNeeded = false;
  if (kind >= BLE_PEER_MAX || kind == BLE_PEER_PHONE || intentGeneration == 0 ||
      identityGeneration == 0) return false;

  bool targetChanged = false;
  {
    PeerDataGuard guard;
    if (!guard) return false;
    BlePeerData& data = sBlePeerData[kind];
    const String oldMac1 = data.mac1;
    const String oldMac2 = data.mac2;
    // Bit 0/1 are explicit replacement authority for primary/secondary.
    // A set bit with an empty address deliberately clears an unseen side;
    // this prevents a first-time AUTO scan from manufacturing new-L/old-R.
    if (replaceMask & 0x01) data.mac1 = mac1;
    if (replaceMask & 0x02) data.mac2 = mac2;

    BlePeerSavedTarget target;
    const bool mac1Representable = copySavedAddress(data.mac1, target.mac1);
    const bool mac2Representable = copySavedAddress(data.mac2, target.mac2);
    if (!mac1Representable || !mac2Representable) {
      data.mac1 = oldMac1;
      data.mac2 = oldMac2;
      return false;
    }

    portENTER_CRITICAL(&sReconnectMux);
    PeerReconnectRuntime& state = sReconnect[kind];
    const bool current = state.intentGeneration == intentGeneration &&
        state.identityGeneration == identityGeneration &&
        !state.userDisconnect && state.ownerAuthorityAvailable;
    if (!current) {
      portEXIT_CRITICAL(&sReconnectMux);
      data.mac1 = oldMac1;
      data.mac2 = oldMac2;
      return false;
    }

    // Preserve an observed address type while the corresponding address did
    // not change; the current JSON schema persists address text only.
    if (memcmp(state.savedTarget.mac1, target.mac1,
               sizeof(target.mac1)) == 0) {
      target.addressType1 = state.savedTarget.addressType1;
      target.addressType1Known = state.savedTarget.addressType1Known;
    }
    if (memcmp(state.savedTarget.mac2, target.mac2,
               sizeof(target.mac2)) == 0) {
      target.addressType2 = state.savedTarget.addressType2;
      target.addressType2Known = state.savedTarget.addressType2Known;
    }
    targetChanged = !savedTargetMatches(state.savedTarget, target);
    state.savedTarget = target;
    state.hasSavedTarget = target.mac1[0] != '\0' ||
        (kind == BLE_PEER_G2_GLASSES && target.mac2[0] != '\0');
    if (targetChanged) reconnectBumpIdentityLocked(state);
    if (completeTopology) {
      noteLinkUpLocked(state);
    } else if (state.autoReconnect && state.hasSavedTarget) {
      // A first-time G2 scan may learn only one temple. Keep persistent retry
      // armed so the missing side is not silently stranded; the finite
      // topology-repair FSM can add its MAC without this worker consuming the
      // scheduler intent prematurely.
      state.wantReconnect = true;
      if (state.dueMs == 0) state.dueMs = millis() + 5000;
    }
    portEXIT_CRITICAL(&sReconnectMux);
  }
  // Report the mutation independently of the current persistence policy. The
  // outer G2/R1 caller is already responsible for requesting persistence after
  // releasing its completion lock; a scoped batch can safely defer it there.
  if (persistNeeded) *persistNeeded = targetChanged;
  return true;
}

// Runtime calls this only after the dedicated-key channel and inner HELLO
// succeed under the enrollment authority. The saved target is a logical token,
// never an observed Bluetooth address or an OS bond. Enrollment also turns on
// automatic reconnect: an enrolled phone is the standing fallback path, so it
// comes back at boot and after link loss in both client modes without a
// separate `bleautoreconnect phone on`. That command can still turn it off.
bool blePeerCommitPhonePipeEnrollmentIfCurrent(
    uint32_t& intentGeneration,uint32_t& identityGeneration,bool* persistNeeded) {
  if(persistNeeded)*persistNeeded=false;
  if(!intentGeneration || !identityGeneration)return false;
  constexpr char address[]="app-key-v1";
  bool changed = false;
  {
    PeerDataGuard guard;
    if (!guard) return false;
    BlePeerData& data = sBlePeerData[BLE_PEER_PHONE];
    const String oldIdentity = data.pipeEnrollment;
    const bool oldAutoReconnect = data.autoReconnect;
    data.pipeEnrollment = address;
    if (data.pipeEnrollment != address) { data.pipeEnrollment = oldIdentity; return false; }
    // PSRAM mirror: write before the spinlock window, roll back after it.
    data.autoReconnect = true;
    BlePeerSavedTarget target;
    strlcpy(target.mac1, address, sizeof(target.mac1));
    portENTER_CRITICAL(&sReconnectMux);
    PeerReconnectRuntime& state = sReconnect[BLE_PEER_PHONE];
    if (state.intentGeneration != intentGeneration ||
        state.identityGeneration != identityGeneration ||
        state.userDisconnect || !state.ownerAuthorityAvailable) {
      portEXIT_CRITICAL(&sReconnectMux);
      data.pipeEnrollment = oldIdentity;
      data.autoReconnect = oldAutoReconnect;
      return false;
    }
    const bool targetChanged = !savedTargetMatches(state.savedTarget, target);
    changed = targetChanged || !oldAutoReconnect;
    state.autoReconnect = true;
    state.savedTarget = target;
    state.hasSavedTarget = true;
    if (targetChanged) reconnectBumpIdentityLocked(state);
    noteLinkUpLocked(state);
    // Return the new incarnation for the live link's authority checks.
    intentGeneration = state.intentGeneration;
    identityGeneration = state.identityGeneration;
    portEXIT_CRITICAL(&sReconnectMux);
  }
  if (persistNeeded) *persistNeeded = changed;
  return true;
}

bool blePeerBeginPhonePipeForget(uint32_t ownerGeneration, BlePhoneForget& out) {
  out = {};
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[BLE_PEER_PHONE];
  const bool accepted = ownerGeneration && state.ownerGeneration == ownerGeneration &&
      state.ownerAuthorityAvailable && state.hasSavedTarget;
  if (accepted) {
    state.userDisconnect = true;
    state.wantReconnect = state.reseekEvenIfNoAuto = false;
    state.launchedAttempts = 0; state.dueMs = 0;
    reconnectBumpIntentLocked(state);
    out.intent = state.intentGeneration; out.identity = state.identityGeneration;
    out.target = state.savedTarget;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return accepted;
}

bool blePeerPhonePipeForgetIsCurrent(const BlePhoneForget& expected) {
  portENTER_CRITICAL(&sReconnectMux);
  const PeerReconnectRuntime& state = sReconnect[BLE_PEER_PHONE];
  const bool current = expected.intent && expected.identity &&
      state.intentGeneration == expected.intent && state.identityGeneration == expected.identity &&
      state.userDisconnect && state.ownerAuthorityAvailable && state.hasSavedTarget;
  portEXIT_CRITICAL(&sReconnectMux);
  return current;
}

bool blePeerCommitPhonePipeForget(const BlePhoneForget& expected) {
  PeerDataGuard guard;
  if (!guard) return false;
  BlePeerData& data = sBlePeerData[BLE_PEER_PHONE];
  // Existing PeerData -> reconnect lock order. Validate before changing either
  // publication; clearing the String afterward needs no allocation or rollback.
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[BLE_PEER_PHONE];
  const bool current = expected.intent && expected.identity &&
      state.intentGeneration == expected.intent && state.identityGeneration == expected.identity &&
      state.userDisconnect && state.ownerAuthorityAvailable && state.hasSavedTarget;
  if (current) {
    state.savedTarget = {};
    state.hasSavedTarget = state.wantReconnect = state.reseekEvenIfNoAuto = false;
    state.launchedAttempts = 0; state.dueMs = 0;
    reconnectBumpIdentityLocked(state); reconnectBumpIntentLocked(state);
  }
  portEXIT_CRITICAL(&sReconnectMux);
  if (current) { data.pipeEnrollment = ""; }
  return current;
}

bool blePeerClearPhonePipeEnrollment() {
  PeerDataGuard guard;if(!guard)return false;
  sBlePeerData[BLE_PEER_PHONE].pipeEnrollment="";
  portENTER_CRITICAL(&sReconnectMux);
  auto& state=sReconnect[BLE_PEER_PHONE];
  state.savedTarget={};state.hasSavedTarget=state.wantReconnect=state.reseekEvenIfNoAuto=false;
  state.launchedAttempts=0;state.dueMs=0;state.userDisconnect=true;
  reconnectBumpIdentityLocked(state);reconnectBumpIntentLocked(state);
  portEXIT_CRITICAL(&sReconnectMux);
  return true;
}

bool blePeerCommitRepairIfCurrent(
    BlePeerKind kind, uint32_t intentGeneration,
    uint32_t identityGeneration, const String& mac1,
    const String& mac2, bool* persistNeeded) {
  return blePeerCommitLearnedTargetIfCurrent(
      kind, intentGeneration, identityGeneration, mac1, mac2,
      (uint8_t)((mac1.length() > 0 ? 0x01 : 0) |
                (mac2.length() > 0 ? 0x02 : 0)),
      /*completeTopology=*/true, persistNeeded);
}

// -----------------------------------------------------------------------------
// Boot reconnect
// -----------------------------------------------------------------------------

bool bleAnyPeerWantsAutoReconnect(void) {
  // Peer modules register after this early boot gate, so consult the fixed
  // mirrors published by blePeersReadJson rather than the registry or the
  // cross-task Arduino Strings. Missing owner authority is intentionally not
  // healed here: automatic recovery may preserve an owner, never create one.
  bool wants = false;
  portENTER_CRITICAL(&sReconnectMux);
  for (size_t i = 0; i < BLE_PEER_MAX; i++) {
    const PeerReconnectRuntime& state = sReconnect[i];
    if (state.autoReconnect && state.hasSavedTarget &&
        state.ownerAuthorityAvailable) {
      wants = true;
      break;
    }
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return wants;
}

// -----------------------------------------------------------------------------
// Reconnect admission and synchronized intent state
// -----------------------------------------------------------------------------

static uint32_t bleReconnectBackoffMs(BlePeerKind kind, uint8_t attempt) {
  // 5s, 15s, 45s, 90s, then 180s capped for the glasses.
  //
  // The phone is the standing internet path out and about, so its schedule
  // never stops and starts fast: 2, 4, 8, 16 s, then 30 s up to attempt 24
  // (about 10 min of outage), then 60 s for good. Success resets it
  // (noteLinkUpLocked), so a drop starts again at 2 s. The next try is timed
  // from the end of the attempt (blePeerNoteAttemptFailed), not its admission.
  //
  // The ring follows faceclaw (ConnectionOptions.kt RING_RECONNECT_DELAY_MS /
  // RING_RECONNECT_MAX_DELAY_MS): 2 s after a drop, then 2 s doubling to 60 s.
  // The ring's admission holds each automatic attempt that long from the
  // failure that ended the one before (ringRetryHoldRemainingMs, answering
  // BUSY, which spends no step here), and step n here equals that hold after
  // failure n, so the ring's hold decides the gap. These steps only bound a
  // job that ends without counting a failure (dropped unrun by the setup
  // worker) to the same 60 s cap.
  static const uint32_t kSteps[] = { 5000, 15000, 45000, 90000, 180000 };
  static const uint32_t kPhoneSteps[] = { 2000, 4000, 8000, 16000, 30000 };
  static const uint32_t kRingSteps[] = { 2000, 2000, 4000, 8000, 16000, 32000, 60000 };
  static constexpr uint8_t kPhoneSlowAfter = 24;  // attempts at 30 s before 60 s
  const uint32_t* steps = kSteps;
  size_t n = sizeof(kSteps) / sizeof(kSteps[0]);
  if (kind == BLE_PEER_PHONE) {
    if (attempt > kPhoneSlowAfter) return 60000;
    steps = kPhoneSteps;
    n = sizeof(kPhoneSteps) / sizeof(kPhoneSteps[0]);
  } else if (kind == BLE_PEER_R1_RING) {
    steps = kRingSteps;
    n = sizeof(kRingSteps) / sizeof(kRingSteps[0]);
  }
  return steps[attempt < n ? attempt : n - 1];
}

static constexpr uint32_t kAdmissionBusyRetryMs = 2000;
static constexpr uint32_t kAdmissionRoleRetryMs = 15000;
static constexpr uint32_t kAdmissionCoalescedRetryMs = 30000;
// Boot (and a companion restore) only arms the saved peers; the tick opens
// them. The first open waits for the client stack to settle, and two peers'
// first opens are kept this far apart so they do not take the radio together.
static constexpr uint32_t kBootSettleMs = 2000;
static constexpr uint32_t kBootPaceMs = 2000;

// A peer whose first attempt of an episode is due in a tick that already
// started another peer's attempt waits kBootPaceMs, as the boot pacing did.
static bool deferDueFirstAttempt(BlePeerKind kind, uint32_t now) {
  if (kind >= BLE_PEER_MAX) return false;
  bool deferred = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  const bool due = state.dueMs == 0 ||
      (int32_t)(now - state.dueMs) >= 0;
  if (state.wantReconnect && due && !state.admissionInFlight &&
      state.launchedAttempts == 0) {
    state.dueMs = now + kBootPaceMs;
    deferred = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return deferred;
}

struct ReconnectAdmissionClaim {
  BlePeerKind kind = BLE_PEER_G2_GLASSES;
  uint32_t intentGeneration = 0;
  uint32_t identityGeneration = 0;
  uint8_t launchedAttempts = 0;
  bool autoReconnect = false;
  bool explicitReseek = false;
  bool hasSavedTarget = false;
  bool ownerAuthorityAvailable = false;
  BlePeerSavedTarget savedTarget;
};

static bool peerHasConnectAdmission(const BlePeerSpec* peer) {
  return peer && peer->connectable && peer->ops &&
      (peer->ops->connectSavedAdmission || peer->ops->connectSaved);
}

static BlePeerConnectAdmission sanitizeAdmission(
    BlePeerConnectAdmission result) {
  switch (result) {
    case BlePeerConnectAdmission::STARTED:
    case BlePeerConnectAdmission::COALESCED:
    case BlePeerConnectAdmission::BUSY:
    case BlePeerConnectAdmission::ALREADY_UP:
    case BlePeerConnectAdmission::NO_TARGET:
    case BlePeerConnectAdmission::ROLE_BLOCKED:
      return result;
  }
  return BlePeerConnectAdmission::BUSY;
}

static const char* admissionName(BlePeerConnectAdmission result) {
  switch (result) {
    case BlePeerConnectAdmission::STARTED: return "started";
    case BlePeerConnectAdmission::COALESCED: return "coalesced";
    case BlePeerConnectAdmission::BUSY: return "busy";
    case BlePeerConnectAdmission::ALREADY_UP: return "already-up";
    case BlePeerConnectAdmission::NO_TARGET: return "no-target";
    case BlePeerConnectAdmission::ROLE_BLOCKED: return "role-blocked";
  }
  return "busy";
}

static BlePeerConnectAdmission requestPeerConnectAdmission(
    const BlePeerSpec* peer, const ReconnectAdmissionClaim& claim,
    bool roleAllowed) {
  if (!roleAllowed || !claim.ownerAuthorityAvailable) {
    return BlePeerConnectAdmission::ROLE_BLOCKED;
  }
  if (peer && peer->ops && peer->ops->isConnected &&
      peer->ops->isConnected()) {
    return BlePeerConnectAdmission::ALREADY_UP;
  }
  if (!claim.hasSavedTarget) return BlePeerConnectAdmission::NO_TARGET;
  if (!peerHasConnectAdmission(peer)) return BlePeerConnectAdmission::BUSY;
  if (peer->ops->connectSavedAdmission) {
    const BlePeerConnectRequest request = {
      claim.intentGeneration,
      claim.identityGeneration,
      claim.autoReconnect,
      claim.explicitReseek,
      claim.savedTarget,
    };
    return sanitizeAdmission(peer->ops->connectSavedAdmission(request));
  }
  return peer->ops->connectSaved()
             ? BlePeerConnectAdmission::STARTED
             : BlePeerConnectAdmission::BUSY;
}

static void fillAdmissionClaimLocked(BlePeerKind kind,
                                     const PeerReconnectRuntime& state,
                                     ReconnectAdmissionClaim& claim) {
  claim.kind = kind;
  claim.intentGeneration = state.intentGeneration;
  claim.identityGeneration = state.identityGeneration;
  claim.launchedAttempts = state.launchedAttempts;
  claim.autoReconnect = state.autoReconnect;
  claim.explicitReseek = state.reseekEvenIfNoAuto;
  claim.hasSavedTarget = state.hasSavedTarget;
  claim.ownerAuthorityAvailable = state.ownerAuthorityAvailable;
  claim.savedTarget = state.savedTarget;
}

static bool claimDueAdmission(BlePeerKind kind, uint32_t now,
                              ReconnectAdmissionClaim& claim) {
  if (kind >= BLE_PEER_MAX) return false;
  bool claimed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  const bool due = state.dueMs == 0 ||
      (int32_t)(now - state.dueMs) >= 0;
  if (state.wantReconnect && !state.userDisconnect &&
      (state.autoReconnect || state.reseekEvenIfNoAuto) && due &&
      !state.admissionInFlight) {
    state.admissionInFlight = true;
    fillAdmissionClaimLocked(kind, state, claim);
    claimed = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return claimed;
}

// Arm one peer's boot reconnect for `dueMs`: a fresh auto-reconnect episode
// with a new intent, admitted later by the tick. No admission is claimed here.
static bool armBootReconnect(BlePeerKind kind, uint32_t dueMs) {
  if (kind >= BLE_PEER_MAX) return false;
  bool armed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.autoReconnect && state.hasSavedTarget &&
      state.ownerAuthorityAvailable && !state.userDisconnect &&
      !state.admissionInFlight) {
    // The scheduler state is boot-local, so any suppression visible here was
    // issued during this boot and must win over automatic recovery.
    state.wantReconnect = true;
    state.reseekEvenIfNoAuto = false;
    state.launchedAttempts = 0;
    state.dueMs = dueMs ? dueMs : 1;  // 0 reads as "due now"
    reconnectBumpIntentLocked(state);
    armed = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return armed;
}

// Commit only against the exact intent+identity incarnation that made the
// call. A callback/user action may replace either while the peer admission
// function runs; that newer state always wins.
static bool commitAdmission(const ReconnectAdmissionClaim& claim,
                            BlePeerConnectAdmission result, uint32_t now) {
  if (claim.kind >= BLE_PEER_MAX) return false;
  bool committed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[claim.kind];
  const bool sameIncarnation =
      state.intentGeneration == claim.intentGeneration &&
      state.identityGeneration == claim.identityGeneration;
  // No second claim can start while this bit is true. Always release it even
  // when a newer callback invalidated the captured generations.
  state.admissionInFlight = false;
  const bool droppedBeforeCommit = state.droppedBeforeCommit;
  state.droppedBeforeCommit = false;
  state.lastAdmission = (uint8_t)result;
  if (sameIncarnation) {
    switch (result) {
      case BlePeerConnectAdmission::STARTED:
        if (state.launchedAttempts < 250) state.launchedAttempts++;
        // Explicit non-persistent nudges are consumed only after real work was
        // admitted. Persistent auto-reconnect retains intent until LinkUp. A
        // job dropped unrun before this commit keeps its nudge, retried like a
        // restored one (blePeerRestoreDroppedReseek).
        if (droppedBeforeCommit && !state.autoReconnect && state.reseekEvenIfNoAuto) {
          state.dueMs = now + kAdmissionRoleRetryMs;
        } else if (!state.autoReconnect && state.reseekEvenIfNoAuto &&
                   reseekWindowOpenLocked(state, now)) {
          // The phone's reseek window (a manual openphone, a radio restore)
          // keeps the nudge until it ends; the attempt's end times the next
          // one (blePeerNoteAttemptFailed).
          state.dueMs = now +
              bleReconnectBackoffMs(claim.kind, state.launchedAttempts);
        } else if (!state.autoReconnect && state.reseekEvenIfNoAuto) {
          state.wantReconnect = false;
          state.reseekEvenIfNoAuto = false;
          state.dueMs = 0;
          // Do not advance the user-intent generation here: the admitted
          // asynchronous job owns exactly claim.intentGeneration until a
          // later user/link/config event replaces or cancels it.
        } else {
          state.dueMs = now +
              bleReconnectBackoffMs(claim.kind, state.launchedAttempts);
        }
        break;

      case BlePeerConnectAdmission::COALESCED:
        // The peer attached this intent to existing work. Preserve the intent
        // but avoid hammering its admission callback while that work completes.
        state.dueMs = now + kAdmissionCoalescedRetryMs;
        break;

      case BlePeerConnectAdmission::BUSY:
        state.dueMs = now + kAdmissionBusyRetryMs;
        break;

      case BlePeerConnectAdmission::ROLE_BLOCKED:
        state.dueMs = now + kAdmissionRoleRetryMs;
        break;

      case BlePeerConnectAdmission::ALREADY_UP:
        state.userDisconnect = false;
        state.wantReconnect = false;
        state.reseekEvenIfNoAuto = false;
        state.launchedAttempts = 0;
        state.dueMs = 0;
        // A READY phone pipe job holds the current intent (committed at link
        // up); bumping it here would make the pipe drop that working link as
        // "phone intent changed". Other peers keep the bump.
        if (claim.kind != BLE_PEER_PHONE) reconnectBumpIntentLocked(state);
        break;

      case BlePeerConnectAdmission::NO_TARGET:
        state.wantReconnect = false;
        state.reseekEvenIfNoAuto = false;
        state.launchedAttempts = 0;
        state.dueMs = 0;
        reconnectBumpIntentLocked(state);
        break;
    }
    committed = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return committed;
}

void bleBootReconnect(void) {
  // Arm only, and return at once: setup must not wait for a phone, ring or
  // glasses open (initG2Client, g2RingInit, the phone's key derivation). Each
  // armed peer is due kBootSettleMs from now, the next ones kBootPaceMs apart,
  // and bleAutoReconnectTick admits it then with the usual ladder and backoff.
  const uint32_t now = millis();
  uint32_t armed = 0;
  for (size_t i = 0; i < sPeerCount; i++) {
    const BlePeerSpec* p = sPeerInOrder[i];
    if (!peerHasConnectAdmission(p)) continue;
    BlePeerReconnectSnapshot snapshot;
    if (!blePeerReconnectSnapshot(p->kind, snapshot) ||
        !snapshot.autoReconnect || !snapshot.hasSavedTarget) {
      continue;
    }
    if (!snapshot.ownerAuthorityAvailable) {
      DEBUG_G2F("[BLE-Peers] Skip boot auto-reconnect '%s' — owner authority unavailable",
                p->name);
      continue;
    }
    if (p->ops->isConnected && p->ops->isConnected()) {
      DEBUG_G2F("[BLE-Peers] Skip boot auto-reconnect '%s' — already connected",
                p->name);
      continue;
    }
    const uint32_t delayMs = kBootSettleMs + armed * kBootPaceMs;
    if (!armBootReconnect(p->kind, now + delayMs)) continue;
    DEBUG_G2F("[BLE-Peers] Boot reconnect '%s': armed, first open in %lums",
              p->name, (unsigned long)delayMs);
    armed++;
  }
  if (armed == 0) {
    DEBUG_G2F("[BLE-Peers] No boot reconnect armed");
  }
}

// The client host is up. Arm every down peer the same way
// `bleautoreconnect <peer> on` does: blePeerNoteLinkLost starts a reconnect
// episode only with auto-reconnect on, a saved target, owner authority and no
// explicit user disconnect, and leaves an episode already scheduled as it is.
void bleArmAutoReconnectPeers(void) {
  DEBUG_G2F("[BLE-Peers] Client host up: arming auto-reconnect peers");
  for (size_t i = 0; i < sPeerCount; i++) {
    const BlePeerSpec* p = sPeerInOrder[i];
    if (!p) continue;
    const bool linked = p->ops && p->ops->isConnected && p->ops->isConnected();
    if (!linked) blePeerNoteLinkLost(p->kind);
  }
}

// -----------------------------------------------------------------------------
// Mid-session drop → reseek (autoReconnect peers with a saved MAC)
// -----------------------------------------------------------------------------
// WiFi has wifiautoreconnect for link drops; BLE peers historically only
// reconnected at boot (bleBootReconnect). These helpers close that gap:
// unexpected onDisconnect schedules connectSaved with exponential backoff.
// Intentional disconnect (CLI/OLED/Web) stamps userDisconnect so we stay down.

void blePeerNoteUserDisconnect(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  state.userDisconnect = true;
  state.wantReconnect = false;
  state.reseekEvenIfNoAuto = false;
  state.launchedAttempts = 0;
  state.dueMs = 0;
  state.reseekUntilMs = 0;
  reconnectBumpIntentLocked(state);
  portEXIT_CRITICAL(&sReconnectMux);
  DEBUG_G2F("[BLE-Peers] User disconnect stamped for kind=%u — no auto-reseek",
            (unsigned)kind);
}

void blePeerNoteUserConnectIntent(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  state.userDisconnect = false;
  // Do not destroy persistent retry state before an asynchronous manual job is
  // actually admitted. If its queue/gate loses a race, configured auto-retry
  // must remain available rather than stranding the peer. The generation bump
  // still fences any older job; a successful new job consumes retry at commit.
  if (state.autoReconnect && state.hasSavedTarget && !state.wantReconnect) {
    state.wantReconnect = true;
    state.dueMs = millis() + 5000;
  }
  reconnectBumpIntentLocked(state);
  portEXIT_CRITICAL(&sReconnectMux);
  DEBUG_G2F("[BLE-Peers] User connect intent stamped for kind=%u",
            (unsigned)kind);
}

bool blePeerBeginManualLearn(BlePeerKind kind,
                             uint32_t& intentGeneration,
                             uint32_t& identityGeneration) {
  intentGeneration = 0;
  identityGeneration = 0;
  if (kind >= BLE_PEER_MAX) return false;

  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (!state.ownerAuthorityAvailable) {
    portEXIT_CRITICAL(&sReconnectMux);
    return false;
  }
  state.userDisconnect = false;
  if (state.autoReconnect && state.hasSavedTarget && !state.wantReconnect) {
    state.wantReconnect = true;
    state.dueMs = millis() + 5000;
  }
  reconnectBumpIntentLocked(state);
  intentGeneration = state.intentGeneration;
  identityGeneration = state.identityGeneration;
  portEXIT_CRITICAL(&sReconnectMux);
  DEBUG_G2F("[BLE-Peers] Manual learned-target intent stamped for kind=%u",
            (unsigned)kind);
  return true;
}

void blePeerNoteLinkLost(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  if (!bleIsPeerRegistered(kind)) return;
  const BlePeerSpec* p = bleFindPeer(kind);
  if (!peerHasConnectAdmission(p)) return;

  const uint32_t delayMs = bleReconnectBackoffMs(kind, 0);
  const uint32_t now = millis();
  bool userSuppressed = false;
  bool scheduled = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  userSuppressed = state.userDisconnect;
  if (!userSuppressed && state.autoReconnect && state.hasSavedTarget &&
      state.ownerAuthorityAvailable) {
    const bool newEpisode = !state.wantReconnect || state.dueMs == 0;
    if (newEpisode) {
      state.wantReconnect = true;
      state.launchedAttempts = 0;
      state.dueMs = now + delayMs;
      // Duplicate callbacks for the same down episode (for example, both G2
      // temples reporting loss) must not invalidate work already admitted for
      // that episode. LinkUp clears wantReconnect, so a later real drop still
      // creates a fresh generation here.
      reconnectBumpIntentLocked(state);
    }
    scheduled = newEpisode;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  if (userSuppressed) {
    DEBUG_G2F("[BLE-Peers] Link lost kind=%u ignored (user disconnect)",
              (unsigned)kind);
    return;
  }
  if (scheduled) {
    DEBUG_G2F("[BLE-Peers] Link lost '%s' — reseek in %lums (autoReconnect)",
              p->name, (unsigned long)delayMs);
  }
}

// An admitted attempt ended without reaching the link (the phone: not found,
// a link or handshake failure, a turn that ended unused). Schedules the next
// try from the end of this one, without bumping the intent: the scheduler's
// own STARTED due was measured from the admission. A one-shot already
// consumed is re-armed while its reseek window is open. Generations that are
// no longer current (a user disconnect, a target or owner change, a newer
// manual intent) change nothing.
void blePeerNoteAttemptFailed(BlePeerKind kind, uint32_t intentGeneration,
                              uint32_t identityGeneration) {
  if (kind >= BLE_PEER_MAX || intentGeneration == 0 ||
      identityGeneration == 0) return;
  const uint32_t now = millis();
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.intentGeneration == intentGeneration &&
      state.identityGeneration == identityGeneration &&
      !state.userDisconnect && state.hasSavedTarget &&
      state.ownerAuthorityAvailable) {
    bool schedule = false;
    if (state.wantReconnect) {
      schedule = state.autoReconnect || state.reseekEvenIfNoAuto;
    } else if (state.autoReconnect) {
      // Auto-reconnect is on but no episode is armed (a manual attempt after
      // the scheduler's intent was consumed): every end schedules the next.
      state.wantReconnect = true;
      schedule = true;
    } else if (reseekWindowOpenLocked(state, now)) {
      state.wantReconnect = true;
      state.reseekEvenIfNoAuto = true;
      schedule = true;
    }
    if (schedule) {
      state.dueMs = now + bleReconnectBackoffMs(kind, state.launchedAttempts);
      if (!state.dueMs) state.dueMs = 1;
    }
  }
  portEXIT_CRITICAL(&sReconnectMux);
}

// Brings the next attempt forward without bumping the intent, so an attempt in
// flight is never cancelled. Critical section only: safe from the BTC task.
bool blePeerExpediteReconnect(BlePeerKind kind, uint32_t windowMs) {
  if (kind >= BLE_PEER_MAX) return false;
  // A linked peer has nothing to bring forward: arming it would reach the
  // scheduler as ALREADY_UP (the phone's READY flag is an atomic, BTC-safe).
  const BlePeerSpec* p = bleFindPeer(kind);
  if (p && p->ops && p->ops->isConnected && p->ops->isConnected()) return false;
  const uint32_t now = millis();
  bool accepted = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  const bool armedOneShot = state.wantReconnect && state.reseekEvenIfNoAuto;
  // With auto-reconnect off and no window asked for, only a reseek already
  // armed or a window already open may be brought forward: the user's
  // auto=off stays as it is.
  const bool allowed = state.autoReconnect || windowMs != 0 || armedOneShot ||
      reseekWindowOpenLocked(state, now);
  if (!state.userDisconnect && state.hasSavedTarget &&
      state.ownerAuthorityAvailable && allowed) {
    state.wantReconnect = true;
    if (!state.autoReconnect) {
      state.reseekEvenIfNoAuto = true;
      reseekWindowExtendLocked(state, now, windowMs);
    }
    state.launchedAttempts = 0;
    if (state.dueMs == 0 || (int32_t)(state.dueMs - now) > 0) {
      state.dueMs = now ? now : 1;
    }
    accepted = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return accepted;
}

void blePeerNoteLinkUp(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  // A late manual/internal success must not undo a newer explicit disconnect.
  if (!state.userDisconnect) noteLinkUpLocked(state);
  portEXIT_CRITICAL(&sReconnectMux);
}

bool blePeerNoteLinkUpIfCurrent(
    BlePeerKind kind, const BlePeerConnectRequest& request,
    uint32_t* committedIntent, uint32_t* committedIdentity) {
  if (kind >= BLE_PEER_MAX || request.intentGeneration == 0 ||
      request.identityGeneration == 0 ||
      (!request.autoReconnect && !request.explicitReseek)) {
    return false;
  }
  bool committed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (connectRequestIsCurrentLocked(state, request)) {
    noteLinkUpLocked(state);
    if (committedIntent) *committedIntent = state.intentGeneration;
    if (committedIdentity) *committedIdentity = state.identityGeneration;
    committed = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return committed;
}

bool blePeerIntentIsCurrent(BlePeerKind kind, uint32_t intentGeneration,
                            uint32_t identityGeneration) {
  if (kind >= BLE_PEER_MAX || intentGeneration == 0 ||
      identityGeneration == 0) return false;
  portENTER_CRITICAL(&sReconnectMux);
  const PeerReconnectRuntime& state = sReconnect[kind];
  const bool current = state.intentGeneration == intentGeneration &&
      state.identityGeneration == identityGeneration &&
      !state.userDisconnect && state.ownerAuthorityAvailable;
  portEXIT_CRITICAL(&sReconnectMux);
  return current;
}

bool blePeerNoteLinkUpIfIntentCurrent(BlePeerKind kind,
                                      uint32_t intentGeneration,
                                      uint32_t identityGeneration) {
  if (kind >= BLE_PEER_MAX || intentGeneration == 0 ||
      identityGeneration == 0) return false;
  bool committed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.intentGeneration == intentGeneration &&
      state.identityGeneration == identityGeneration &&
      !state.userDisconnect && state.ownerAuthorityAvailable) {
    noteLinkUpLocked(state);
    committed = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return committed;
}

void blePeerRequestReseek(BlePeerKind kind) {
  if (kind >= BLE_PEER_MAX) return;
  if (!bleIsPeerRegistered(kind)) return;
  const BlePeerSpec* p = bleFindPeer(kind);
  if (!peerHasConnectAdmission(p)) return;
  if (p->ops->isConnected && p->ops->isConnected()) return;

  const uint32_t now = millis();
  bool accepted = false;
  bool userSuppressed = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  userSuppressed = state.userDisconnect;
  if (!userSuppressed && state.hasSavedTarget &&
      state.ownerAuthorityAvailable) {
    state.wantReconnect = true;
    state.reseekEvenIfNoAuto = true;
    state.launchedAttempts = 0;
    state.dueMs = now;
    // A phone restore keeps trying for 2 min instead of one scan.
    if (kind == BLE_PEER_PHONE) {
      reseekWindowExtendLocked(state, now, kPhoneRestoreReseekWindowMs);
    }
    reconnectBumpIntentLocked(state);
    accepted = true;
  }
  portEXIT_CRITICAL(&sReconnectMux);
  if (userSuppressed) {
    DEBUG_G2F("[BLE-Peers] Reseek request kind=%u ignored (user disconnect)",
              (unsigned)kind);
  } else if (accepted) {
    DEBUG_G2F("[BLE-Peers] Reseek requested for '%s' (saved target)",
              p->name);
  }
}

// Put back a one-shot nudge whose admitted job was dropped before it ran (the
// connect worker drops ring jobs once the ring must give way to the phone
// pipe). STARTED consumed it without changing the intent generation, so a
// still-current generation means nothing newer replaced it. Auto-reconnect
// keeps its own intent and needs nothing here. The worker can drop the job
// before the main loop commits its admission; the commit then keeps the nudge.
bool blePeerRestoreDroppedReseek(BlePeerKind kind, uint32_t intentGeneration,
                                 uint32_t identityGeneration) {
  if (kind >= BLE_PEER_MAX) return false;
  const uint32_t now = millis();
  bool restored = false;
  portENTER_CRITICAL(&sReconnectMux);
  PeerReconnectRuntime& state = sReconnect[kind];
  if (state.intentGeneration == intentGeneration &&
      state.identityGeneration == identityGeneration &&
      !state.userDisconnect && state.hasSavedTarget &&
      state.ownerAuthorityAvailable) {
    if (state.admissionInFlight) {
      state.droppedBeforeCommit = true;
      restored = true;
    } else if (!state.wantReconnect) {
      state.wantReconnect = true;
      state.reseekEvenIfNoAuto = true;
      state.dueMs = now + kAdmissionRoleRetryMs;
      restored = true;
    }
  }
  portEXIT_CRITICAL(&sReconnectMux);
  return restored;
}

void bleAutoReconnectTick(void) {
  // Debug lines only. A peer that stays ROLE_BLOCKED retries every 15 s for as
  // long as the block lasts (the ring paused for the phone pipe), so its
  // repeats stay quiet until the result changes. The ring's BUSY is the same:
  // it answers BUSY every 2 s while an attempt runs and while its backoff
  // hold lasts. Main loop only.
  static BlePeerConnectAdmission sLastResult[BLE_PEER_MAX] = {};
  const uint32_t now = millis();
  bool startedThisTick = false;
  for (size_t i = 0; i < sPeerCount; i++) {
    const BlePeerSpec* p = sPeerInOrder[i];
    if (!peerHasConnectAdmission(p)) continue;
    const BlePeerKind kind = p->kind;
    // Two first attempts never start in one tick (the boot arms several peers,
    // and a late first loop can find them all due).
    if (startedThisTick && deferDueFirstAttempt(kind, now)) continue;
    ReconnectAdmissionClaim claim;
    if (!claimDueAdmission(kind, now, claim)) continue;
    const BlePeerConnectAdmission quietResult =
        kind == BLE_PEER_R1_RING &&
                sLastResult[kind] == BlePeerConnectAdmission::BUSY
            ? BlePeerConnectAdmission::BUSY
            : BlePeerConnectAdmission::ROLE_BLOCKED;
    const bool wasBlocked = sLastResult[kind] == quietResult;
    if (!wasBlocked) {
      DEBUG_G2F("[BLE-Peers] Reseek '%s' attempt=%u",
                p->name, (unsigned)claim.launchedAttempts + 1);
    }
    // Dispatch against the live application owner, not the persisted desired
    // mode. Boot may intentionally coerce server-configured settings into the
    // client role for a saved-peer recovery without rewriting the setting.
    const bool roleAllowed =
        bleSubsystemActive() && !isBleServerInitialized();
    const BlePeerConnectAdmission result =
        requestPeerConnectAdmission(p, claim, roleAllowed);
    const bool committed = commitAdmission(claim, result, now);
    sLastResult[kind] = result;
    if (result == BlePeerConnectAdmission::STARTED) startedThisTick = true;
    if (!wasBlocked || result != quietResult) {
      DEBUG_G2F("[BLE-Peers] Reseek '%s': admission=%s committed=%d",
                p->name, admissionName(result), (int)committed);
    }
  }
}

// -----------------------------------------------------------------------------
// CLI: bleautoreconnect <peer-name> [on|off]
// -----------------------------------------------------------------------------

const char* cmd_bleautoreconnect(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  EXT_RAM_BSS_ATTR static char buf[160];

  // Parse "<name> [on|off]". Empty arg → list all peers' state.
  String arg = argsInput;
  arg.trim();
  if (arg.length() == 0) {
    return cmd_blepeers(arg);
  }

  // First token is the peer name; the rest is the optional on/off.
  int sp = arg.indexOf(' ');
  String name = (sp > 0) ? arg.substring(0, sp) : arg;
  String rest = (sp > 0) ? arg.substring(sp + 1) : String();
  rest.trim();

  const BlePeerSpec* p = bleFindPeerByName(name.c_str());
  if (!p) {
    snprintf(buf, sizeof(buf),
             "Error: Unknown peer '%s'. Run blepeers for the peer names.",
             name.c_str());
    return buf;
  }

  BlePeerReconnectSnapshot live;
  BlePeerSavedTargetSnapshot target;
  (void)blePeerReconnectSnapshot(p->kind, live);
  (void)blePeerSavedTargetSnapshot(p->kind, target);

  if (rest.length() == 0) {
    snprintf(buf, sizeof(buf),
             "[BLE] %s auto-reconnect: %s (mac1='%s'%s%s)",
             p->displayName ? p->displayName : p->name,
             live.autoReconnect ? "enabled" : "disabled",
             target.target.mac1[0] ? target.target.mac1 : "(none)",
             target.target.mac2[0] ? " mac2='" : "",
             target.target.mac2[0] ? target.target.mac2 : "");
    return buf;
  }

  int on = parseBoolArg(rest);
  if (on < 0) {
    snprintf(buf, sizeof(buf),
             "Usage: bleautoreconnect %s [on|off]", p->name);
    return buf;
  }
  // The saved state above is readable for every peer; only a peer with
  // connect support can have it changed. That is a property of the registered
  // spec, not of an open link: the phone starts with the built-in spec (no
  // connect ops) and gets the pipe's spec when the stack comes up, in a build
  // that has the phone link. openble exists in every Bluetooth build.
  if (!p->connectable) {
    snprintf(buf, sizeof(buf),
             "Error: Peer '%s' has no connect support yet, so auto-reconnect was not changed. "
             "Run openble and retry. A build without the phone link cannot set it.",
             p->name);
    return buf;
  }
  if (!on) {
    // Cancellation is execution policy, not a persistence side effect. Publish
    // it before persistence can block in writeSettingsJson(), otherwise the
    // main-loop tick can admit one last stale attempt during that flash write.
    const PeerConfigApplyResult config = peerConfigApply(
        p->kind, false, String(), false, String(), true, false, 0,
        PeerIntentAction::UserDisconnect);
    if (config.applied && config.policyChanged) {
      (void)requestSettingsPersist();
    }
  } else {
    // Resolve owner authority before publishing or persisting auto=true. A
    // power loss can no longer leave an ownerless enabled record on disk.
    bleStampPairedByIfBlank(p->kind);
    // Never leave autoReconnect on for an unowned peer — that is the stuck
    // state (MAC reconnects, hijack submits reject). Roll back if stamp
    // still failed (no founder / no session yet).
    PeerConfigApplyResult config;
    bool ownerAvailable = false;
    {
      // Keep the owner incarnation stable through the config transaction.
      // Merely snapshotting its generation leaves a window where revocation
      // can race an old `on` command and persist ownerless auto-reconnect.
      PeerOwnerGuard ownerGuard;
      if (ownerGuard) {
        const PeerOwnerAuthority& authority = sPeerOwner[p->kind];
        ownerAvailable = authority.user[0] != '\0' &&
            (p->kind != BLE_PEER_G2_GLASSES ||
             (authority.transportEpoch != kNoTransportSessionEpoch &&
              transportSessionEpochIsLive(SOURCE_G2_GLASSES,
                                          authority.transportEpoch)));
        if (ownerAvailable) {
          config = peerConfigApply(
              p->kind, false, String(), false, String(), true, true, 0,
              PeerIntentAction::UserConnect, authority.generation,
              /*requireOwnerAuthority=*/true);
        }
      }
    }
    if (!ownerAvailable) {
      const PeerConfigApplyResult rollback = peerConfigApply(
          p->kind, false, String(), false, String(), true, false, 0,
          PeerIntentAction::UserDisconnect);
      // The owner can disappear after an earlier path enabled reconnect but
      // before this command establishes authority. If rollback changes the
      // persisted policy, save it after peerConfigApply releases PeerDataGuard
      // so reboot cannot resurrect the ownerless auto-reconnect state.
      if (rollback.applied && rollback.policyChanged) {
        (void)requestSettingsPersist();
      }
      snprintf(buf, sizeof(buf),
               "Error: %s auto-reconnect not enabled: no owner authority. "
               "Log in and retry, or create the owner account first.",
               p->displayName ? p->displayName : p->name);
      return buf;
    }
    if (!config.applied) {
      snprintf(buf, sizeof(buf),
               "Error: %s auto-reconnect not changed: the peer owner changed "
               "during the command. Retry the command.",
               p->displayName ? p->displayName : p->name);
      return buf;
    }
    if (config.policyChanged) (void)requestSettingsPersist();
    // The config transaction above also clears prior user-disconnect
    // suppression. If currently down, schedule the first retry afterwards;
    // a concurrent OFF transaction will win and LinkLost will observe it.
    const bool linked = (p->ops && p->ops->isConnected) ? p->ops->isConnected() : false;
    if (!linked) blePeerNoteLinkLost(p->kind);
  }
  snprintf(buf, sizeof(buf),
           "[BLE] %s auto-reconnect %s%s",
           p->displayName ? p->displayName : p->name,
           on ? "enabled" : "disabled",
           on ? " (boot + mid-session drop reseek)" : "");
  return buf;
}

// -----------------------------------------------------------------------------
// CLI: blepeers — list every registered peer with state
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// JSON load/save
// -----------------------------------------------------------------------------
// Settings load runs before peer modules call bleRegisterPeer (the
// modules typically register inside their init function which runs
// after settings load). So serialization can't iterate the registry —
// it walks a hardcoded name↔kind table. This is the single source of
// truth for the JSON schema; if you add a new BlePeerKind, add a row
// here at the same time.
struct PeerJsonEntry {
  BlePeerKind kind;
  const char* name;
};
static const PeerJsonEntry kPeerJsonTable[] = {
  { BLE_PEER_G2_GLASSES, "g2Glasses" },
  { BLE_PEER_R1_RING,    "r1Ring"    },
  { BLE_PEER_PHONE,      "phone"      },
};

void blePeersWriteJson(JsonDocument& doc) {
  // Materialise network.bluetooth.peers as a nested object keyed by peer
  // name. Each value is { mac1, [mac2], autoReconnect, [pairedByUser] }.
  JsonObject peers = doc["network"]["bluetooth"]["peers"].to<JsonObject>();
  for (const auto& row : kPeerJsonTable) {
    String mac1;
    String mac2;
    bool autoReconnect = false;
    String pipeEnrollment;
      {
      PeerDataGuard guard;
      if (!guard) continue;
      mac1 = sBlePeerData[row.kind].mac1;
      mac2 = sBlePeerData[row.kind].mac2;
      autoReconnect = sBlePeerData[row.kind].autoReconnect;
      if (row.kind == BLE_PEER_PHONE) {
        pipeEnrollment = sBlePeerData[row.kind].pipeEnrollment;
      }
    }
    BlePeerOwnerSession owner;
    (void)blePeerOwnerSessionSnapshot(row.kind, owner);
    JsonObject e = peers[row.name].to<JsonObject>();
    e["mac1"] = mac1;
    // Only emit mac2 if it has content — keeps single-MAC peers tidy.
    if (mac2.length() > 0) e["mac2"] = mac2;
    e["autoReconnect"] = autoReconnect;
    // Enrolment keys come from BLE_PhonePipeKeys.h, whose list factory reset
    // removes: a key written here must be in kPhonePipeEnrollmentKeys.
    for (const char* key : hw1pipekeys::kPhonePipeEnrollmentKeys) e.remove(key);
    if(pipeEnrollment.length()) {e[hw1pipekeys::kPipeChannelVersion]=1;e[hw1pipekeys::kPipeEnrolled]=true;}
    // Only emit pairedByUser if set — legacy peers paired before this
    // field existed leave it blank.
    if (owner.user.length() > 0) e["pairedByUser"] = owner.user;
    DEBUG_G2F("[BLE-Peers] writeJson peer='%s' mac1='%s' autoReconnect=%d pairedByUser='%s'%s",
              row.name,
              mac1.c_str(),
              (int)autoReconnect,
              owner.user.c_str(),
              owner.user.length() == 0 ? " (OMITTED from JSON)" : "");
  }
}

void blePeersReadJson(JsonDocument& doc) {
  JsonObjectConst peers = doc["network"]["bluetooth"]["peers"].as<JsonObjectConst>();
  if (peers.isNull()) return;
  for (const auto& row : kPeerJsonTable) {
    JsonObjectConst e = peers[row.name].as<JsonObjectConst>();
    if (e.isNull()) continue;
    String oldMac1;
    String oldMac2;
    bool oldAutoReconnect = false;
    String newMac1;
    String newMac2;
    bool newAutoReconnect = false;
    {
      PeerDataGuard guard;
      if (!guard) continue;
      oldMac1 = sBlePeerData[row.kind].mac1;
      oldMac2 = sBlePeerData[row.kind].mac2;
      oldAutoReconnect = sBlePeerData[row.kind].autoReconnect;
      newMac1 = !e["mac1"].isNull()
          ? String(e["mac1"].as<const char*>()) : oldMac1;
      newMac2 = !e["mac2"].isNull()
          ? String(e["mac2"].as<const char*>()) : oldMac2;
      newAutoReconnect = !e["autoReconnect"].isNull()
          ? e["autoReconnect"].as<bool>() : oldAutoReconnect;
    }
    String loadedOwner;
    if (!e["pairedByUser"].isNull()) {
      loadedOwner = e["pairedByUser"].as<const char*>();
    }
    // Settings load precedes full account/filesystem availability, so this
    // is schema validation only. Runtime command authorization still
    // resolves the current account role fail-closed before execution.
    if (loadedOwner.length() > kPublicUsernameMaxLen) {
      WARN_BLUETOOTHF("[BLE-Peers] readJson '%s': rejecting oversized pairedByUser",
                      row.name);
      loadedOwner = String();
    }
    if (peerOwnerPublish(row.kind, loadedOwner, false)) {
      bumpIdentityGeneration("ble.load.pairedByUser");
    }
    {
      PeerDataGuard guard;
      if (!guard) continue;
      if (row.kind == BLE_PEER_PHONE) {
        // Old SMP/console addresses never establish app-channel authority.
        const bool valid=e[hw1pipekeys::kPipeChannelVersion].is<int>() &&
                         e[hw1pipekeys::kPipeChannelVersion].as<int>()==1 &&
                         e[hw1pipekeys::kPipeEnrolled].is<bool>() && e[hw1pipekeys::kPipeEnrolled].as<bool>();
        sBlePeerData[row.kind].pipeEnrollment=valid?"app-key-v1":"";
      }
      (void)peerConfigApply(row.kind, true, newMac1, true, newMac2,
                            true, newAutoReconnect);
    }
  }
  // A legacy record with a saved MAC but no pairedByUser remains deliberately
  // unowned. Automatic settings-load/boot recovery may preserve authority,
  // but only an explicit authenticated pairing or autoReconnect-enable intent
  // may establish it.
}

const char* cmd_blepeers(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: (no buffer)";

  if (argWantsJson(argsInput)) {
    PSRAM_JSON_DOC(doc);
    doc["schema"] = 1;
    JsonArray arr = doc["peers"].to<JsonArray>();
    for (size_t i = 0; i < sPeerCount; i++) {
      const BlePeerSpec* p = sPeerInOrder[i];
      if (!p) continue;
      BlePeerReconnectSnapshot reconnect;
      BlePeerSavedTargetSnapshot target;
      (void)blePeerReconnectSnapshot(p->kind, reconnect);
      (void)blePeerSavedTargetSnapshot(p->kind, target);
      BlePeerOwnerSession owner;
      (void)blePeerOwnerSessionSnapshot(p->kind, owner);
      const bool linked = (p->ops && p->ops->isConnected) ? p->ops->isConnected() : false;
      JsonObject o = arr.add<JsonObject>();
      o["name"]        = p->name;
      o["displayName"] = p->displayName ? p->displayName : "";
      o["connectable"] = p->connectable;
      o["connected"]   = linked;
      o["autoReconnect"] = reconnect.autoReconnect;
      o["mac1"]        = target.target.mac1;
      if (p->macCount > 1) o["mac2"] = target.target.mac2;
      o["pairedBy"]    = owner.user;
    }
    doc["count"] = (int)sPeerCount;
    doc["hint"] = "to see a bonded peer's data, run 'bondstatus' (or 'bondrequestcap' for its capabilities)";
    if (doc.overflowed()) return kCommandReplyOutOfMemory;
    if (measureJson(doc) >= 1024) {
      return "Error: Peer list too large for the reply. Run blepeers without json.";
    }
    serializeJson(doc, getDebugBuffer(), 1024);
    return getDebugBuffer();
  }

  char* out = getDebugBuffer();
  size_t cap = 1024;
  size_t pos = 0;
  pos += snprintf(out + pos, cap - pos, "BLE peers (%u registered):\n",
                  (unsigned)sPeerCount);
  for (size_t i = 0; i < sPeerCount && pos < cap; i++) {
    const BlePeerSpec* p = sPeerInOrder[i];
    if (!p) continue;
    BlePeerReconnectSnapshot reconnect;
    BlePeerSavedTargetSnapshot target;
    (void)blePeerReconnectSnapshot(p->kind, reconnect);
    (void)blePeerSavedTargetSnapshot(p->kind, target);
    BlePeerOwnerSession owner;
    (void)blePeerOwnerSessionSnapshot(p->kind, owner);
    const bool linked = (p->ops && p->ops->isConnected) ? p->ops->isConnected() : false;
    pos += snprintf(out + pos, cap - pos,
                    "  %-12s %-12s %s auto=%s mac1=%s",
                    p->name,
                    p->displayName ? p->displayName : "",
                    p->connectable ? (linked ? "[CONNECTED]" : "[disconn]")
                                   : "[metadata]",
                    reconnect.autoReconnect ? "on" : "off",
                    target.target.mac1[0] ? target.target.mac1 : "(none)");
    if (p->macCount > 1) {
      pos += snprintf(out + pos, cap - pos, " mac2=%s",
                      target.target.mac2[0] ? target.target.mac2 : "(none)");
    }
    pos += snprintf(out + pos, cap - pos, " pairedBy=%s",
                    owner.user.length() ? owner.user.c_str() : "(none)");
    // The scheduler: whether it wants the peer, when it tries next (seconds,
    // rounded up), the attempts in this outage and the last admission result.
    if (pos < cap) {
      const uint32_t now = millis();
      const int32_t left = (int32_t)(reconnect.dueMs - now);
      char next[12] = "-";
      if (reconnect.wantsReconnect) {
        snprintf(next, sizeof(next), "%lus",
                 (unsigned long)(left > 0 ? ((uint32_t)left + 999u) / 1000u : 0u));
      }
      pos += snprintf(out + pos, cap - pos, " want=%s next=%s try=%u last=%s",
                      reconnect.wantsReconnect ? "y" : "n", next,
                      (unsigned)reconnect.launchedAttempts,
                      reconnect.lastAdmission == 0xff
                          ? "-"
                          : admissionName((BlePeerConnectAdmission)reconnect.lastAdmission));
    }
    if (pos < cap) pos += snprintf(out + pos, cap - pos, "\n");
  }
  cliHint("to see a bonded peer's data, run 'bondstatus' (or 'bondrequestcap' for its capabilities)");
  return out;
}

#endif  // ENABLE_BLUETOOTH
