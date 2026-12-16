/**
 * Web Server - HTTP server session and authentication functions
 * 
 * This file contains HTTP session management functions used by web handlers.
 */

#include "System_BuildConfig.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include <esp_attr.h>

#if ENABLE_HTTP_SERVER

#include <Arduino.h>
#include <ArduinoJson.h>
#include <arpa/inet.h>
#include <FS.h>
#include <mbedtls/base64.h>
#include <mbedtls/platform_util.h>
#include <ctype.h>
#include <memory>
#include <optional>
#include <atomic>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include "System_Net.h"

#include "System_Automation.h"
#include "System_Deadline.h"  // deadlineAfter: a session expiry is never stored as 0 ("none")
#include "System_Debug.h"
#include "System_I2C.h"
#include "System_Icons.h"
#include "System_Logging.h"
#include "System_MemUtil.h"
#include "System_PsramBuffer.h"
#include "System_PsramJson.h"  // PsramJsonText: the sessions list reply
#include "System_Mutex.h"
#include "System_PollPause.h"
#include "System_Settings.h"
#include "System_TaskUtils.h"  // PRO_CORE, TASK_PRIORITY_NORMAL: where the web server task runs
#include "System_StatePaths.h"  // HW1_PENDING_USERS_JSON_PATH — the pending account list
#include "System_ConfigLoad.h"
#include "System_SelfDevice.h"
#include "System_Clock.h"
#include "System_Filesystem.h"
#include "System_JsonPretty.h"     // shared JSON re-indenter for the Pretty view
#include "System_CaptureCrypto.h"  // reveal sealed captures in the themed viewer
#include "System_User.h"
#include "System_AuthIdentity.h"  // ExecIdentityGuard — install web ctx into TLS before calling userChangePasswordCore
#include "System_CLI.h"
#include "System_CLIMode.h"
#include "System_CommandTypes.h"
#include "System_UserSettings.h"
#include "System_FirstTimeSetup.h"
#include "System_Utils.h"
#include "System_Notifications.h"  // notifyLoginSuccess/Failed — web login parity with CLI/OLED
#include "System_Events.h"         // systemEventPost — server up/down + logout events
#include "System_EventCatalogJson.h"  // shared event-kind JSON output adapter
#include "System_UartLink.h"       // exact UART login-generation publication
#include "WebServer_Utils.h"
#include "WebServer_GuestSettingsView.h"  // guestview::reduceSettingsForGuest
#include "WebAssets.h"
#include "WebServer_Server.h"
#include "WebPage_Automations.h"
#include "WebPage_CLI.h"
#include "WebPage_Dashboard.h"
#include "WebPage_Files.h"
#include "WebPage_Login.h"
#include "WebPage_Logging.h"
#include "WebPage_Battery.h"
#include "WebPage_Power.h"
#include "WebPage_R1_Health.h"
#include "WebPage_Settings.h"
#include "System_EdgeImpulse.h"
#include "System_ESPSR.h"
#include "System_VFS.h"
#include "WebServer_MigrationTool.h"
#include "System_CommandRegistry.h"
#include "System_ESPNow.h"
#include "System_ESPNow.h"
#if ENABLE_WIFI && ENABLE_MQTT
#include "System_MQTT.h"
#endif
#if ENABLE_BLUETOOTH
#include "BLE_Server.h"
#if ENABLE_G2_GLASSES
#include "G2_Glasses.h"
#endif
#endif

#if ENABLE_HTTPS
#include "esp_https_server.h"
#include "mbedtls/x509_crt.h"
#include <time.h>
#include "System_WiFi.h"  // cmd_certgen: a certificate for HTTPS with none on file
#if ENABLE_OLED_DISPLAY
#include "OLED_UI.h"      // oledToastShow: the web UI stayed off (HTTPS start failed)
#endif
#endif

#if ENABLE_WEB_BLUETOOTH
#include "WebPage_Bluetooth.h"
#endif
#if ENABLE_WEB_SPEECH
#include "WebPage_Speech.h"
#endif
#if ENABLE_WEB_ESPNOW
#include "WebPage_ESPNow.h"
#endif
#if ENABLE_WEB_BOND
#include "WebPage_Bond.h"
#endif
#if ENABLE_WEB_MQTT
#include "WebPage_MQTT.h"
#endif
#if ENABLE_LLM_BACKEND
#include "WebPage_LLM.h"
#include "System_LLM.h"
#endif
#if ENABLE_WEB_GAME_DARKROOM
#include "WebPage_DarkRoom.h"
#endif
#if ENABLE_WEB_MAPS
#include "WebPage_Maps.h"
#endif
#if ENABLE_WEB_SENSORS
#include "WebPage_Sensors.h"
#endif

// filesystemReady is provided by System_Filesystem.h (included above).


// Track whether the running server is HTTPS (true) or HTTP (false)
bool gServerIsHttps = false;

// --- Deadlock-safe teardown (contract documented in WebServer_Handle.h) ------
//
// httpd_stop() waits for the httpd task to exit, but the httpd task only
// notices the shutdown between requests. Commands run on cmd_exec, and a
// web handler mid-request is blocked in submitAndExecuteSync waiting on that
// same task — so an inline httpd_stop from a command deadlocks both until
// submitAndExecuteSync's 60 s timeout fires, freezing every command source.
// Stop inline only when no handler is waiting; otherwise let the main loop do
// it once the waiter drains.
std::atomic<int> gWebCmdWaiters{0};
static std::atomic<bool> sHttpStopPending{false};
static void webInvalidateAllSessionEpochs();
static void webRepublishLiveSessionEpochs();
#if ENABLE_HTTPS
static void httpsRedirectStop();
#endif

// Common bookkeeping for a completed stop. Callers previously open-coded this
// in three places (closewifi, closehttp, radio power-off) and drifted.
static void httpServerStopFinish() {
#if ENABLE_HTTPS
  httpsRedirectStop();  // port 80 lives only as long as the HTTPS server
#endif
  webInvalidateAllSessionEpochs();
  server = nullptr;
  gServerIsHttps = false;
  systemEventPost(SYSEVT_HTTP_SERVER_STOPPED, "http");
  gOutputFlags &= ~MSG_ROUTE_WEB;
}

bool httpServerStopSafe() {
  if (server == nullptr) { sHttpStopPending = false; return true; }

  const int webWaiters = gWebCmdWaiters.load(std::memory_order_acquire);
  if (webWaiters > 0) {
    // A web handler is blocked on cmd_exec right now. Stopping here would
    // wait on the task that is waiting on us. Hand it to the main loop.
    sHttpStopPending = true;
    DEBUG_CMD_FLOWF("[http] stop deferred — %d web waiter(s) in flight", webWaiters);
    return false;
  }

  httpd_stop(server);
  httpServerStopFinish();
  sHttpStopPending = false;
  return true;
}

bool httpServerStopPending() { return sHttpStopPending.load(); }

void httpServerStopPendingTick() {
  if (!sHttpStopPending) return;
  if (server == nullptr) { sHttpStopPending = false; return; }
  if (gWebCmdWaiters.load(std::memory_order_acquire) > 0) return;

  sHttpStopPending = false;
  httpd_stop(server);
  httpServerStopFinish();
  BROADCAST_PRINTF("[HTTP] Server stopped (deferred past in-flight request)");
}

// Navigation generators moved to WebServer_Utils.cpp
#include "WebServer_Utils.h"

// ============================================================================
// SSE Helper Functions (moved from .ino)
// ============================================================================


// The broadcast helpers and the fenced queue accessors live after the
// session fence below.


// ============================================================================
// Global Variables - MUST BE FIRST, before any functions
// ============================================================================

// Session Management Globals
SessionEntry* gSessions = nullptr;

// Logout reason tracking
LogoutReason* gLogoutReasons = nullptr;

// Boot ID for session versioning - changes on each reboot
String gBootId = "";

// Session TTL
const unsigned long SESSION_TTL_MS = 24UL * 60UL * 60UL * 1000UL;  // 24h

// JSON response buffer (shared across web modules)
char* gJsonResponseBuffer = nullptr;

// ============================================================================
// External Dependencies and Forward Declarations
// ============================================================================

// Memory allocation

// ============================================================================
// Session Management Functions
// ============================================================================

// getClientIp moved to WebCore_Utils.cpp

// Session lookup
int findSessionIndexBySid(const String& sid) {
  if (sid.length() == 0) return -1;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (gSessions[i].sid == sid) return i;
  }
  return -1;
}

namespace {
std::atomic<TransportSessionEpoch> sWebSessionEpoch[MAX_SESSIONS];
// The bearer SID and its command-generation must be published as one logical
// record. Keeping a fixed copy here avoids consulting the String-heavy
// SessionEntry table while cmd_exec is fencing a queued command.
static constexpr size_t kWebSessionSidChars = 32;
char sWebSessionSid[MAX_SESSIONS][kWebSessionSidChars + 1] = {};
// Per-slot generation, bumped under the fence whenever a slot is cleared,
// replaced or revoked. A caller that released the fence compares it to know
// the slot still holds the session it looked at.
uint32_t sWebSessionSlotGeneration[MAX_SESSIONS] = {};
StaticSemaphore_t sWebSessionFenceMutexStorage;
SemaphoreHandle_t sWebSessionFenceMutex =
    xSemaphoreCreateRecursiveMutexStatic(&sWebSessionFenceMutexStorage);

class WebSessionFenceGuard {
 public:
  WebSessionFenceGuard()
      : locked_(sWebSessionFenceMutex &&
                xSemaphoreTakeRecursive(sWebSessionFenceMutex,
                                        portMAX_DELAY) == pdTRUE) {}
  ~WebSessionFenceGuard() {
    if (locked_) xSemaphoreGiveRecursive(sWebSessionFenceMutex);
  }
  explicit operator bool() const { return locked_; }

 private:
  bool locked_;
};

void webInvalidateSessionSlotLocked(int idx) {
  TransportSessionEpoch old =
      sWebSessionEpoch[idx].exchange(0, std::memory_order_acq_rel);
  sWebSessionSid[idx][0] = '\0';
  ++sWebSessionSlotGeneration[idx];
  transportSessionClose(SOURCE_WEB, old);
}

void webInvalidateSessionSlot(int idx) {
  if (idx < 0 || idx >= MAX_SESSIONS) return;
  WebSessionFenceGuard guard;
  if (!guard) return;
  webInvalidateSessionSlotLocked(idx);
}

bool webPublishSessionSlot(int idx) {
  if (idx < 0 || idx >= MAX_SESSIONS) return false;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return false;

  webInvalidateSessionSlotLocked(idx);
  const String& sid = gSessions[idx].sid;
  if (gSessions[idx].revoked || sid.length() != kWebSessionSidChars) {
    return false;
  }
  TransportSessionEpoch epoch = transportSessionOpen(SOURCE_WEB);
  if (epoch == 0) return false;
  memcpy(sWebSessionSid[idx], sid.c_str(), kWebSessionSidChars);
  sWebSessionSid[idx][kWebSessionSidChars] = '\0';
  // Release-publish the epoch only after the fixed SID record is complete.
  sWebSessionEpoch[idx].store(epoch, std::memory_order_release);
  return true;
}
}  // namespace

// ============================================================================
// SSE fan-out and per-session queues
// ============================================================================
// Producers run on other tasks (the main-loop notification tick, BLE and G2
// workers); handleEvents drains the event queue on httpd, and login,
// logout and revoke replace slots there. Every queue access and slot read below
// runs under WebSessionFenceGuard. The guard is never held across a viewer
// predicate (it reads flash) or a socket write.

void broadcastEventToAllSessions(const char* eventName, const char* jsonData) {
  if (!eventName || !jsonData) return;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return;
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (gSessions[i].sid.length() > 0) {
      sseEnqueueEvent(gSessions[i], eventName, jsonData);
    }
  }
}

// Predicate-filtered variant: enqueue only to sessions whose authenticated
// username passes `allow`. Used by System_Notifications for per-user toast
// visibility (admin-only kinds, personal mutes). The predicate runs on a copy
// of the username with the fence released; the event is queued only if the
// slot generation is unchanged, so a slot that was signed out or handed to
// another login meanwhile never receives a decision made for its old user.
uint32_t broadcastEventToSessionsIf(const char* eventName, const char* jsonData,
                                    bool (*allow)(const char* username, void* arg), void* arg) {
  if (!eventName || !jsonData) return 0;
  uint32_t queued = 0;
  for (int i = 0; i < MAX_SESSIONS; i++) {
    uint32_t generation = 0;
    String user;
    {
      WebSessionFenceGuard guard;
      if (!guard || !gSessions) return queued;
      if (gSessions[i].sid.length() == 0) continue;
      generation = sWebSessionSlotGeneration[i];
      if (allow) user = gSessions[i].user;
    }
    if (allow && !allow(user.c_str(), arg)) continue;
    WebSessionFenceGuard guard;
    if (!guard || !gSessions) return queued;
    if (sWebSessionSlotGeneration[i] != generation || gSessions[i].sid.length() == 0) continue;
    sseEnqueueEvent(gSessions[i], eventName, jsonData);
    queued++;
  }
  return queued;
}

uint32_t sseEventDropsTotal() {
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return 0;
  uint32_t total = 0;
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (gSessions[i].sid.length() > 0) total += gSessions[i].eqDropped;
  }
  return total;
}

// handleEvents' side of the queues. `sid` is the session the SSE request was
// bound to: once that slot is cleared or holds another login these return
// false rather than draining the new session's queue.
bool webSessionDequeueSseEvent(int idx, const String& sid,
                               char* line, size_t capacity) {
  if (idx < 0 || idx >= MAX_SESSIONS || sid.length() == 0) return false;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions || gSessions[idx].sid != sid) return false;
  return sseDequeueEvent(gSessions[idx], line, capacity);
}

// Clears the pending-delivery flag once the session's event queue is empty.
void webSessionSettleSseQueues(int idx, const String& sid) {
  if (idx < 0 || idx >= MAX_SESSIONS || sid.length() == 0) return;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions || gSessions[idx].sid != sid) return;
  if (gSessions[idx].eqCount == 0) {
    gSessions[idx].needsNotificationTick = false;
  }
}

// Records a delivered sensor-status snapshot taken at `seqSent`. The update
// flag stays set if the main loop published a newer status meanwhile.
void webSessionMarkStatusSent(int idx, const String& sid, unsigned long seqSent) {
  if (idx < 0 || idx >= MAX_SESSIONS || sid.length() == 0) return;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions || gSessions[idx].sid != sid) return;
  gSessions[idx].lastSensorSeqSent = seqSent;
  if (gSensorStatusSeq == seqSent) gSessions[idx].needsStatusUpdate = false;
}

TransportSessionEpoch webSessionEpochForSid(const String& sid) {
  if (sid.length() != kWebSessionSidChars) return 0;
  WebSessionFenceGuard guard;
  if (!guard) return 0;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (memcmp(sWebSessionSid[i], sid.c_str(), kWebSessionSidChars) != 0 ||
        sWebSessionSid[i][kWebSessionSidChars] != '\0') {
      continue;
    }
    return sWebSessionEpoch[i].load(std::memory_order_acquire);
  }
  return 0;
}

bool webSessionEpochIsLive(TransportSessionEpoch epoch) {
  if (epoch == 0) return false;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (sWebSessionEpoch[i].load(std::memory_order_acquire) == epoch) {
      return true;
    }
  }
  return false;
}

static bool webNoteSessionInteraction(const String& sid,
                                      TransportSessionEpoch epoch) {
  if (sid.length() != kWebSessionSidChars || epoch == 0) return false;
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return false;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (sWebSessionEpoch[i].load(std::memory_order_acquire) != epoch ||
        memcmp(sWebSessionSid[i], sid.c_str(), kWebSessionSidChars) != 0 ||
        sWebSessionSid[i][kWebSessionSidChars] != '\0' ||
        gSessions[i].revoked || gSessions[i].sid != sid) {
      continue;
    }
    gSessions[i].lastInteractionMs = sessionStampNow();
    return true;
  }
  return false;
}

static void webInvalidateAllSessionEpochs() {
  WebSessionFenceGuard guard;
  if (!guard) return;
  for (int i = 0; i < MAX_SESSIONS; ++i) webInvalidateSessionSlot(i);
}

static void webRepublishLiveSessionEpochs() {
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return;
  const unsigned long now = millis();
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (gSessions[i].sid.length() == 0 || gSessions[i].revoked ||
        gSessions[i].bootId != gBootId ||
        (gSessions[i].expiresAt > 0 &&
         static_cast<long>(now - gSessions[i].expiresAt) >= 0) ||
        sessionIdleExpired(SOURCE_WEB, gSessions[i].lastInteractionMs, now)) {
      webInvalidateSessionSlot(i);
      if (gSessions[i].sid.length()) gSessions[i] = SessionEntry();
      continue;
    }
    if (!webPublishSessionSlot(i)) gSessions[i] = SessionEntry();
  }
}

int findFreeSessionIndex() {
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (gSessions[i].sid.length() == 0) return i;
  }
  // No free slot: the session that expires first (wrap-safe millis order).
  // Every slot is occupied here, so slot 0 seeds the comparison.
  int oldest = 0;
  for (int i = 1; i < MAX_SESSIONS; ++i) {
    if ((long)(gSessions[i].expiresAt - gSessions[oldest].expiresAt) < 0) {
      oldest = i;
    }
  }
  return oldest;
}

void pruneExpiredSessions() {
  static unsigned long lastPrune = 0;
  unsigned long now = millis();

  // Only prune every 30 seconds to reduce overhead
  if (now - lastPrune < 30000) return;
  lastPrune = now;

  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return;

  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (gSessions[i].sid.length() == 0) continue;
    bool ttlExpired  = gSessions[i].expiresAt > 0 && (long)(now - gSessions[i].expiresAt) >= 0;
    bool idleExpired = sessionIdleExpired(SOURCE_WEB, gSessions[i].lastInteractionMs, now);
    if (ttlExpired || idleExpired) {
      systemEventPost(SYSEVT_LOGOUT, gSessions[i].user.c_str(), idleExpired ? "idle" : "ttl");
      webInvalidateSessionSlot(i);
      gSessions[i] = SessionEntry();
    }
  }
}

// Build and send a Set-Cookie header for the session cookie. Empty `sid`
// clears the cookie (Max-Age=0); non-empty `sid` installs a new session
// value. Attributes are applied uniformly across set + clear paths:
//
//   * HttpOnly  — blocks document.cookie reads from JavaScript, mitigating
//                 session-theft via XSS.
//   * SameSite=Strict — browser never sends the cookie on cross-site
//                       requests, mitigating CSRF.
//   * Secure    — emitted only when serving HTTPS. On plaintext HTTP a
//                 Secure cookie is silently dropped by the browser, so
//                 gating on gServerIsHttps keeps HTTP-mode builds working.
//
// IMPORTANT lifetime contract: `httpd_resp_set_hdr` does NOT copy the value
// pointer. From the ESP-IDF doc: "Make sure that the lifetime of the field
// value strings are valid till send function is called." That makes a
// stack-local buffer here a use-after-free — this function returns to
// setSession, which returns to handleLogin, which only THEN calls
// httpd_resp_send. By that time a stack-local buffer is reclaimed memory
// and the browser sees whatever overwrote those bytes (typically a
// truncated/garbled Set-Cookie that fails to install).
//
// `static` is the correct lifetime here. ESP-IDF's httpd is single-task
// (all handlers run sequentially on httpd's worker task — `max_open_sockets`
// controls concurrent TCP connections but not concurrent handler execution),
// so there is no thread-safety concern from the static buffer either.
// If the request-processing model ever changes to be multi-threaded, this
// will need per-task storage (via vTaskSetThreadLocalStoragePointer, not
// thread_local — pthread owns FreeRTOS TLS slot 0; see System_AuthIdentity).
//
// Returns the esp_err_t from httpd_resp_set_hdr so callers can diagnose
// set-header failures via DEBUG_AUTHF if they want.
static esp_err_t writeSessionCookie(httpd_req_t* req, const String& sid) {
  static char cookieBuf[160];
  if (sid.length() > 0) {
    snprintf(cookieBuf, sizeof(cookieBuf),
             "session=%s; Path=/; HttpOnly; SameSite=Strict%s",
             sid.c_str(),
             gServerIsHttps ? "; Secure" : "");
  } else {
    snprintf(cookieBuf, sizeof(cookieBuf),
             "session=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict%s",
             gServerIsHttps ? "; Secure" : "");
  }
  return httpd_resp_set_hdr(req, "Set-Cookie", cookieBuf);
}

// Cookie/token helpers and makeSessToken moved to WebCore_Utils.cpp

// Session creation
String setSession(httpd_req_t* req, const String& u) {
  pruneExpiredSessions();

  // Get current client IP to avoid storing logout reason for same IP
  String currentIp;
  getClientIp(req, currentIp);
  const int currentSockfd = httpd_req_to_sockfd(req);
  String createdSid;
  int socketsToClose[MAX_SESSIONS] = {};
  size_t socketsToCloseCount = 0;

  // Serialize the String session table mutation with fixed SID/epoch capture.
  // The mutex is recursive because the helpers below also use it; no blocking
  // network operation is performed while the guard is held. Logging, cookie
  // delivery, and persistence happen after releasing it.
  {
    WebSessionFenceGuard sessionGuard;
    if (!sessionGuard || !gSessions) return String();

  // Every successful login gets a fresh bearer SID. Reusing the previous SID
  // would let a browser holding the old cookie resolve the newly issued mode
  // ownership epoch and act as the new login. Keep the one-session-per-user
  // policy, but do not close the socket carrying this login response when the
  // same browser re-authenticates on its existing HTTP connection.
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (gSessions[i].sid.length() > 0 && gSessions[i].user == u) {
      // Found existing session for this user - only store logout reason if different IP
      if (gSessions[i].ip.length() > 0 && gSessions[i].ip != currentIp) {
        storeLogoutReason(gSessions[i].ip, "You were signed out because you logged in from another device.");
      }
      BROADCAST_PRINTF("[auth] Clearing existing session for user: %s (session limit enforcement)", u.c_str());
      if (gSessions[i].sockfd >= 0 &&
          gSessions[i].sockfd != currentSockfd &&
          socketsToCloseCount < MAX_SESSIONS) {
        socketsToClose[socketsToCloseCount++] = gSessions[i].sockfd;
      }
      webInvalidateSessionSlot(i);
      gSessions[i] = SessionEntry();  // Clear immediately
    }
  }

  int idx = findFreeSessionIndex();
  if (idx < 0) idx = 0;  // fallback
  if (gSessions[idx].sid.length() > 0) {
    // Table full: this login ends the session that expires first, like any
    // other sign-out (reason for its browser, logout event, socket closed).
    // A revoked session already got its reason and only waits for delivery.
    if (!gSessions[idx].revoked) {
      if (gSessions[idx].ip.length() > 0 && gSessions[idx].ip != currentIp) {
        storeLogoutReason(gSessions[idx].ip, "You were signed out because the session limit was reached by another login.");
      }
      systemEventPost(SYSEVT_LOGOUT, gSessions[idx].user.c_str(), "evicted");
      BROADCAST_PRINTF("[auth] Session table full: signing out %s for the new login", gSessions[idx].user.c_str());
    }
    if (gSessions[idx].sockfd >= 0 &&
        gSessions[idx].sockfd != currentSockfd &&
        socketsToCloseCount < MAX_SESSIONS) {
      socketsToClose[socketsToCloseCount++] = gSessions[idx].sockfd;
    }
  }
  SessionEntry s;
  s.sid = makeSessToken();
  s.user = u;
  s.bootId = gBootId;  // Store current boot ID for version checking
  s.createdAt = millis();
  s.lastSeen = s.createdAt;
  s.expiresAt = deadlineAfter(s.createdAt, SESSION_TTL_MS);  // never 0: 0 reads as "no expiry"
  s.lastInteractionMs = sessionStampNow();  // login counts as a real interaction

  // Debug: Log session creation with boot ID
  DEBUG_AUTHF("Creating session for user '%s' with bootId '%s' (current: '%s')",
              u.c_str(), s.bootId.c_str(), gBootId.c_str());
  String ip;
  getClientIp(req, ip);
  s.ip = ip;
  s.sockfd = currentSockfd;  // Store socket descriptor for force disconnect
  webInvalidateSessionSlot(idx);  // free-slot eviction may replace a live entry
  gSessions[idx] = s;
  if (!webPublishSessionSlot(idx)) {
    gSessions[idx] = SessionEntry();
    createdSid = String();
  } else {
    // New session should reconcile UI immediately on next SSE ping
    gSessions[idx].needsStatusUpdate = true;
    gSessions[idx].lastSensorSeqSent = 0;
    createdSid = s.sid;
  }
  }

  for (size_t i = 0; i < socketsToCloseCount; ++i) {
    if (server) httpd_sess_trigger_close(server, socketsToClose[i]);
  }

  if (!createdSid.length()) {
    writeSessionCookie(req, String());
    return String();
  }
  updateUserLastSeen(u);
  DEBUG_AUTHF("New session created user=%s sid=%.8s... | needsStatusUpdate=1", u.c_str(), createdSid.c_str());

  // Set new session cookie via writeSessionCookie — HttpOnly + SameSite=Strict
  // (+ Secure on HTTPS) applied uniformly. See helper comment for rationale.
  esp_err_t sc = writeSessionCookie(req, createdSid);
  DEBUG_AUTHF("Setting session cookie for sid=%.8s...", createdSid.c_str());
  DEBUG_AUTHF("Set-Cookie rc=%d", (int)sc);

  // The SID is a bearer credential. Never put it on the shared web-mirror lane;
  // the DEBUG_AUTH lane above emits only a short diagnostic prefix.
  BROADCAST_PRINTF("[auth] setSession user=%s", u.c_str());
  return createdSid;
}

// Session destruction
void clearSession(httpd_req_t* req, const char* logoutReason) {
  // Store logout reason for user's IP before clearing session
  if (logoutReason && logoutReason[0] != '\0') {
    char ipBuf[64];
    getClientIp(req, ipBuf, sizeof(ipBuf));
    if (ipBuf[0] != '-' && ipBuf[0] != '\0') {
      storeLogoutReason(ipBuf, logoutReason);
    }
  }

  // Revoke current session by cookie value
  String sid = getCookieSid(req);
  WebSessionFenceGuard sessionGuard;
  int idx = findSessionIndexBySid(sid);
  if (sessionGuard && idx >= 0) {
    systemEventPost(SYSEVT_LOGOUT, gSessions[idx].user.c_str(), "manual");
    webInvalidateSessionSlot(idx);
    gSessions[idx] = SessionEntry();
  }
  // Clear session cookie client-side
  writeSessionCookie(req, String());  // empty sid → Max-Age=0
  broadcastOutput("[auth] clearSession (revoked current if present)");
}

// Forward declarations for Basic Auth fallback
bool decodeBasicAuth(httpd_req_t* req, String& userOut, String& passOut, bool& headerPresent);

static void zeroizeString(String& value) {
  if (value.length() > 0) {
    mbedtls_platform_zeroize(value.begin(), value.length());
  }
  value.clear();
}

class ScopedStringZeroize {
 public:
  explicit ScopedStringZeroize(String& value) : value_(value) {}
  ~ScopedStringZeroize() { zeroizeString(value_); }

  ScopedStringZeroize(const ScopedStringZeroize&) = delete;
  ScopedStringZeroize& operator=(const ScopedStringZeroize&) = delete;

 private:
  String& value_;
};

class ScopedBufferZeroize {
 public:
  ScopedBufferZeroize(void* data, size_t size) : data_(data), size_(size) {}
  ~ScopedBufferZeroize() { mbedtls_platform_zeroize(data_, size_); }

  ScopedBufferZeroize(const ScopedBufferZeroize&) = delete;
  ScopedBufferZeroize& operator=(const ScopedBufferZeroize&) = delete;

 private:
  void* data_;
  size_t size_;
};

// Classify a request as a REAL user interaction vs. automatic/passive chatter.
// Only real interactions stamp SessionEntry::lastInteractionMs and thus keep an
// authenticated session alive under the shared idle-logout policy. The web UI
// fires a lot of background traffic (SSE stream, status/sensor polls, CLI log
// tail) that must NOT be treated as the user "doing something".
//
//   * Any POST is a deliberate action (form submit, command, setting change)
//     EXCEPT /api/cli/batch — that endpoint is dual-use: the CLI page batches
//     passive background polls through it, so a POST there is not necessarily
//     a user action. (Real CLI commands go through /api/cli, which is never
//     timer-polled — verified against WebPage_CLI.h.)
//   * A GET counts only when it is NOT under /api/ — i.e. an actual page
//     navigation. Every /api/ GET is some poll/stream (SSE, status, logs).
//
// Anything else (GET /api/*, POST /api/cli/batch) is passive and ignored.
static bool requestIsInteraction(httpd_req_t* req, const char* uri) {
  if (!req || !uri) return false;
  if (req->method == HTTP_POST) {
    // Automatic transcript receipts are passive polling, not human activity.
    const size_t pathLength = strcspn(uri, "?");
    if (pathLength == sizeof("/api/transcription/ack") - 1 &&
        strncmp(uri, "/api/transcription/ack", pathLength) == 0) return false;
    return strncmp(uri, "/api/cli/batch", 14) != 0;
  }
  if (req->method == HTTP_GET) {
    return strncmp(uri, "/api/", 5) != 0;
  }
  return false;
}

// Authentication check
bool isAuthed(httpd_req_t* req, String& outUser) {
  return isAuthed(req, getCookieSid(req), outUser);
}

// sid is getCookieSid(req), read by the caller.
bool isAuthed(httpd_req_t* req, const String& sid, String& outUser) {
  // httpd_req_t::uri is a fixed-size char array and never NULL; only guard req itself.
  const char* uri = req ? req->uri : "(null)";
  pruneExpiredSessions();
  char ipBuf[64];
  getClientIp(req, ipBuf, sizeof(ipBuf));

  // Permanent IP ban — denied unconditionally before any auth processing
  if (isIpBanned(ipBuf)) {
    DEBUG_AUTHF("[auth] banned IP %s denied uri=%s", ipBuf, uri);
    return false;
  }

  if (sid.length() == 0) {
    // No session cookie — try Basic Auth fallback (for API clients like Migration Tool)
    String baUser, baPass;
    ScopedStringZeroize baPassZeroize(baPass);
    bool hdrPresent = false;
    if (decodeBasicAuth(req, baUser, baPass, hdrPresent) && hdrPresent) {
      // Check lockout before attempting credential validation. API clients
      // retry stale credentials on a timer, so only a lock's first refusal
      // is logged and the rest are counted (recordLockedOutAttempt).
      if (!credentialAttemptAllowed(SOURCE_WEB, ipBuf)) {
        if (recordLockedOutAttempt(SOURCE_WEB, ipBuf, baUser, String(ipBuf))) {
          DEBUG_AUTHF("[auth] Basic Auth blocked — IP %s is locked out", ipBuf);
          BROADCAST_PRINTF("[auth] basicauth blocked locked ip=%s uri=%.*s", ipBuf, 120, uri);
        }
        return false;
      }
      if (isValidUser(baUser, baPass)) {
        credentialAttemptRecord(SOURCE_WEB, ipBuf, baUser.c_str(), true);
        outUser = baUser;
        DEBUG_AUTHF("[auth] Basic Auth OK for user=%s uri=%.*s",
                    LogSafeText(baUser).c_str(), 120, uri);
        return true;
      }
      credentialAttemptRecord(SOURCE_WEB, ipBuf, baUser.c_str(), false);
      recordLoginAttempt(SOURCE_WEB, baUser, String(ipBuf), false, "Invalid credentials");
      systemEventPost(SYSEVT_LOGIN_FAIL, baUser.c_str(), "web");
      DEBUG_AUTHF("[auth] Basic Auth FAILED for user=%s uri=%.*s",
                  LogSafeText(baUser).c_str(), 120, uri);
    }
    BROADCAST_PRINTF("[auth] no session cookie for uri=%.*s", 120, uri);
    return false;
  }

  // Cookie-backed sessions are shared with cmd_exec revocation paths. Keep
  // the String table and its authoritative SID/epoch sidecar coherent for the
  // remainder of this validation/update operation. Basic Auth above remains
  // stateless and intentionally does not acquire the session-table lock.
  WebSessionFenceGuard sessionGuard;
  if (!sessionGuard || !gSessions) return false;

  int idx = findSessionIndexBySid(sid);
  if (idx < 0) {
    // Rate limit session debug/broadcast messages per IP
    static char lastDebugIp[64] = "";
    static unsigned long lastDebugTime = 0;
    unsigned long now = millis();

    if (strcmp(ipBuf, lastDebugIp) != 0 || (now - lastDebugTime) > 5000) {
      BROADCAST_PRINTF("[auth] unknown SID for uri=%.*s", 120, uri);
      DEBUG_AUTHF("No session found for SID from IP %s (stale cookie after reboot)", ipBuf);

      strlcpy(lastDebugIp, ipBuf, sizeof(lastDebugIp));
      lastDebugTime = now;
    }

    // On a normal reboot (not fresh flash/setup), inform the user their session expired
    if (!gFirstTimeSetupPerformed && !hasLogoutReason(ipBuf)) {
      storeLogoutReason(ipBuf, "Your session expired due to a system restart. Please log in again.");
    }

    return false;
  }

  // Check if session was cleared (sockfd = -1 indicates cleared session)
  if (gSessions[idx].sid.length() == 0) {
    BROADCAST_PRINTF("[auth] cleared session for uri=%.*s", 120, uri);
    return false;
  }

  // Check if session is from a previous boot (boot ID mismatch)
  // Rate limit boot validation debug messages per IP
  static char lastBootDebugIp[64] = "";
  static unsigned long lastBootDebugTime = 0;
  unsigned long bootNow = millis();

  if (strcmp(ipBuf, lastBootDebugIp) != 0 || (bootNow - lastBootDebugTime) > 5000) {
    DEBUG_AUTHF("Validating session: user='%s', sessionBootId='%s', currentBootId='%s'",
                gSessions[idx].user.c_str(), gSessions[idx].bootId.c_str(), gBootId.c_str());
    strlcpy(lastBootDebugIp, ipBuf, sizeof(lastBootDebugIp));
    lastBootDebugTime = bootNow;
  }

  if (gSessions[idx].bootId != gBootId) {
    if (strcmp(ipBuf, lastBootDebugIp) == 0 && (bootNow - lastBootDebugTime) < 1000) {
      DEBUG_AUTHF("BOOT ID MISMATCH! Session from previous boot. Storing restart message.");
    }
    BROADCAST_PRINTF("[auth] session from previous boot for uri=%.*s", 120, uri);
    // Don't overwrite an existing logout reason (e.g., from intentional logout)
    if (!hasLogoutReason(ipBuf)) {
      storeLogoutReason(ipBuf, "Your session expired due to a system restart. Please log in again.");
    }
    // Clear the stale session
    webInvalidateSessionSlot(idx);
    gSessions[idx] = SessionEntry();
    return false;
  } else {
    if (strcmp(ipBuf, lastBootDebugIp) == 0 && (bootNow - lastBootDebugTime) < 1000) {
      DEBUG_AUTHF("Boot ID matches - session is valid for current boot");
    }
  }

  // Check if session was revoked
  if (gSessions[idx].revoked) {
    BROADCAST_PRINTF("[auth] revoked session for uri=%.*s", 120, uri);
    return false;
  }

  unsigned long now = millis();
  if (gSessions[idx].expiresAt > 0 && (long)(now - gSessions[idx].expiresAt) >= 0) {
    // expired
    webInvalidateSessionSlot(idx);
    gSessions[idx] = SessionEntry();
    BROADCAST_PRINTF("[auth] expired SID for uri=%.*s", 120, uri);
    return false;
  }

  // Idle-logout: separate from the 24h sliding TTL above. If the last REAL
  // interaction is older than the configured idle window, sign the session
  // out even though the TTL hasn't lapsed (passive SSE/polls keep TTL fresh
  // forever, which is exactly what idle-logout must defeat). Disabled when
  // sessionIdleWeb == 0. See sessionIdleExpired() in System_User.cpp.
  if (sessionIdleExpired(SOURCE_WEB, gSessions[idx].lastInteractionMs, now)) {
    BROADCAST_PRINTF("[auth] idle-logout SID for uri=%.*s", 120, uri);
    if (!hasLogoutReason(ipBuf)) {
      storeLogoutReason(ipBuf, "You were signed out due to inactivity.");
    }
    webInvalidateSessionSlot(idx);
    gSessions[idx] = SessionEntry();
    return false;
  }

  // refresh
  gSessions[idx].lastSeen = now;
  gSessions[idx].expiresAt = deadlineAfter(now, SESSION_TTL_MS);  // never 0: 0 reads as "no expiry"
  // Stamp the idle clock ONLY on genuine user actions, never on passive
  // background traffic, so the session goes idle when the user walks away.
  if (requestIsInteraction(req, uri)) {
    gSessions[idx].lastInteractionMs = sessionStampNow();
  }
  outUser = gSessions[idx].user;
  return true;
}

// isAdminUser moved to user_system.cpp

static void appendNamedTransportSession(JsonArray& sessions,
                                        const String& user,
                                        const char* transport) {
  if (!user.length()) return;
  JsonObject session = sessions.add<JsonObject>();
  session["user"] = user;
  session["transport"] = transport;
}

// Build JSON for every authenticated user session (admin view). Web sessions
// own rich cookie/IP/timestamp metadata; the other transports expose a
// synchronized username snapshot plus their transport identifier.
void buildAllSessionsJson(const String& currentSid, JsonArray& sessions) {
  // A session's three stamps are millis() values. Each is sent twice, and a
  // key never changes its meaning with the state of the clock:
  //   <what>EpochMs   UTC epoch ms, null while the clock is not set
  //   <what>UptimeMs  the millis() stamp itself
  // (Until 2026-11-22 one key held epoch ms when the clock was set and uptime
  // ms when it was not.) The epoch is the clock now minus how long ago the
  // stamp is, as a signed 32-bit difference: right across the millis() wrap,
  // and for expiresAt, which lies ahead.
  const int64_t nowEpochMs = Clock::epochMillisOrZero();
  const uint32_t nowUptimeMs = (uint32_t)millis();
  const auto putStamp = [&](JsonObject session, const char* epochKey, const char* uptimeKey,
                            unsigned long stampMs) {
    if (nowEpochMs > 0) {
      session[epochKey] = nowEpochMs + (int64_t)(int32_t)((uint32_t)stampMs - nowUptimeMs);
    } else {
      session[epochKey] = nullptr;
    }
    session[uptimeKey] = (uint32_t)stampMs;
  };

  // Do not hold the web-session fence while taking any transport-owned
  // snapshot. Keeping the lock domains disjoint avoids creating a lock-order
  // dependency between HTTP, UART, display, and Bluetooth session state.
  {
    WebSessionFenceGuard sessionGuard;
    if (sessionGuard && gSessions) {
      for (int i = 0; i < MAX_SESSIONS; ++i) {
        const struct SessionEntry& s = gSessions[i];
        if (!s.sid.length()) continue;

        JsonObject session = sessions.add<JsonObject>();
        // A SID is the live bearer cookie, not an administrative identifier.
        // Keep only the diagnostic hint used elsewhere by auth logs.
        session["sid"] = s.sid.substring(0, 8) + "...";
        session["user"] = s.user;
        session["transport"] = "web";
        putStamp(session, "createdAtEpochMs", "createdAtUptimeMs", s.createdAt);
        putStamp(session, "lastSeenEpochMs", "lastSeenUptimeMs", s.lastSeen);
        putStamp(session, "expiresAtEpochMs", "expiresAtUptimeMs", s.expiresAt);
        session["ip"] = s.ip.length() ? s.ip : "-";
        session["current"] = (s.sid == currentSid);
      }
    }
  }

  appendNamedTransportSession(
      sessions, getTransportUser(SOURCE_SERIAL), "serial");
  appendNamedTransportSession(
      sessions, getTransportUser(SOURCE_UART), "uart");
  appendNamedTransportSession(
      sessions, getTransportUser(SOURCE_LOCAL_DISPLAY), "oled");
  appendNamedTransportSession(
      sessions, getTransportUser(SOURCE_G2_GLASSES), "g2");

#if ENABLE_BLUETOOTH
  for (int i = 0;; ++i) {
    uint16_t connId = 0;
    String user;
    if (!bleGetAuthenticatedSessionInfo(i, connId, user)) break;
    JsonObject session = sessions.add<JsonObject>();
    session["user"] = user;
    session["transport"] = "bluetooth";
    session["sid"] = String(connId);
  }
#endif
}

// Store logout reason for IP address (with rate limiting)
void storeLogoutReason(const String& ip, const String& reason) {
  if (ip.length() == 0 || reason.length() == 0) return;

  // The reason table is written from command tasks and read on httpd; the
  // recursive session fence serializes all four accessors.
  WebSessionFenceGuard reasonGuard;
  unsigned long now = millis();
  int idx = -1;

  // Find existing entry for this IP
  for (int i = 0; i < MAX_LOGOUT_REASONS; i++) {
    if (gLogoutReasons[i].ip == ip) {
      idx = i;
      // Rate limiting: don't store same reason within 5 seconds
      if (gLogoutReasons[i].reason == reason && (now - gLogoutReasons[i].timestamp) < 5000) {
        return;  // Skip storing duplicate reason too soon
      }
      break;
    }
  }

  // Find empty slot if no existing entry
  if (idx == -1) {
    for (int i = 0; i < MAX_LOGOUT_REASONS; i++) {
      if (gLogoutReasons[i].ip.length() == 0) {
        idx = i;
        break;
      }
    }
  }

  // If no slot found, use the oldest entry. Age is the 32-bit distance back
  // from `now`, so the choice holds across the millis() wrap, and the search
  // starts at slot 0, so idx always names a slot.
  if (idx == -1) {
    idx = 0;
    for (int i = 1; i < MAX_LOGOUT_REASONS; i++) {
      if ((uint32_t)(now - gLogoutReasons[i].timestamp) >
          (uint32_t)(now - gLogoutReasons[idx].timestamp)) {
        idx = i;
      }
    }
  }

  // Store the logout reason
  gLogoutReasons[idx].ip = ip;
  gLogoutReasons[idx].reason = reason;
  gLogoutReasons[idx].timestamp = now;

  // Debug: Log logout reason storage
  DEBUG_AUTHF("Stored logout reason for IP '%s': '%s'", ip.c_str(), reason.c_str());
}

// Check if a logout reason already exists for this IP (without clearing it)
bool hasLogoutReason(const char* ip) {
  if (!ip) return false;
  WebSessionFenceGuard reasonGuard;
  unsigned long now = millis();
  for (int i = 0; i < MAX_LOGOUT_REASONS; ++i) {
    if (gLogoutReasons[i].ip.length() > 0 && gLogoutReasons[i].ip.equals(ip)) {
      // Check if reason has expired (30 seconds)
      if (now - gLogoutReasons[i].timestamp > 30000) {
        continue;  // Expired, doesn't count
      }
      return true;  // Valid logout reason exists
    }
  }
  return false;
}

// ============================================================================
// Brute-Force / Login Rate Limiting
// ============================================================================

// The table lives in System_User (credentialAttempt*); the web keys it by
// client IP. These adapters serve callers that have no account name.
bool isLoginLocked(const char* ip, unsigned long* remainingMs) {
  return !credentialAttemptAllowed(SOURCE_WEB, ip, remainingMs);
}

void recordFailedLogin(const char* ip) {
  credentialAttemptRecord(SOURCE_WEB, ip, "", false);
}

void clearLoginAttempts(const char* ip) {
  credentialAttemptForget(SOURCE_WEB, ip);
}

// ============================================================================
// IP Ban List
// ============================================================================

EXT_RAM_BSS_ATTR static IpBanEntry sIpBans[MAX_IP_BANS];
static std::atomic<bool> sIpBansLoaded{false};
// What the last read of ip_bans.json found (System_ConfigLoad.h). saveIpBans
// replaces the file only when this says the list in memory may stand for it.
// Changed and read under IpBanLock.
static ConfigLoad::Status sIpBansLoad = ConfigLoad::Status::NotLoaded;
// True while the in-memory list holds a change ip_bans.json does not; a
// repeated ban of an already banned IP retries the save.
static bool sIpBansUnsaved = false;
// sIpBans is read on the httpd task (isIpBanned) and changed from cmd_exec.
// The lock covers only the in-memory table. File I/O, encryption, session
// revocation and output run outside it, so it never nests with other locks.
static StaticSemaphore_t sIpBanMutexStorage;
static SemaphoreHandle_t sIpBanMutex = xSemaphoreCreateRecursiveMutexStatic(&sIpBanMutexStorage);

class IpBanLock {
 public:
  IpBanLock()
      : locked_(sIpBanMutex && xSemaphoreTakeRecursive(sIpBanMutex, portMAX_DELAY) == pdTRUE) {}
  ~IpBanLock() {
    if (locked_) xSemaphoreGiveRecursive(sIpBanMutex);
  }
  IpBanLock(const IpBanLock&) = delete;
  IpBanLock& operator=(const IpBanLock&) = delete;

 private:
  bool locked_;
};

static IpBanEntry* allocIpBanTable() {
  return (IpBanEntry*)ps_calloc(MAX_IP_BANS, sizeof(IpBanEntry), AllocPref::PreferPsram, "ipbans.stage");
}

// Forward declaration — defined below after session helpers
void enqueueTargetedRevokeForSessionIdx(int idx, const String& reasonMsg);

// Reads ip_bans.json and installs it. With replace=false the list is
// installed only if no list is loaded yet (first use on any task), so a lazy
// load never overwrites a ban added in the meantime.
//
// What the read found goes to sIpBansLoad. A damaged file is moved aside and
// the list starts empty. A file that is there but was not read (no filesystem,
// open failed, out of memory) leaves the list unloaded, rather than install an
// empty list that would lift every ban: the next use retries, and until a read
// succeeds no save replaces the file.
static void loadIpBansFromFile(bool replace) {
  auto notRead = [](ConfigLoad::Status status) {
    DEBUG_AUTHF("[ipban] load: %s not read (%s)", IP_BANS_FILE, ConfigLoad::statusName(status));
    IpBanLock lock;
    if (!sIpBansLoaded.load()) sIpBansLoad = status;
  };
  if (!filesystemReady) {
    notRead(ConfigLoad::Status::NotMounted);
    return;
  }
  IpBanEntry* staged = allocIpBanTable();
  if (!staged) {
    notRead(ConfigLoad::Status::NoMemory);
    return;
  }
  int count = 0;
  ConfigLoad::Status status = ConfigLoad::Status::AbsentOk;
  PSRAM_JSON_DOC(doc);
  {
    const AuthContext auth = VFS::systemAuth(VFS::Scopes::USERS, "ipbans.load");
    FsLockGuard guard("ipbans.load");
    if (VFS::existsGuarded(IP_BANS_FILE, auth)) {
      File f = VFS::openGuarded(IP_BANS_FILE, "r", auth);
      if (!f) {
        status = ConfigLoad::Status::OpenFailed;
      } else {
        status = ConfigLoad::classifyDocument(deserializeJson(doc, f), doc);
        f.close();
      }
      if (ConfigLoad::damaged(status)) {
        String movedTo;
        const char* found = ConfigLoad::statusName(status);
        if (quarantineCorruptFile(IP_BANS_FILE, auth, movedTo)) {
          status = ConfigLoad::Status::AbsentOk;
          BROADCAST_PRINTF("[auth] %s is unreadable (%s): moved to %s, the ban list starts empty",
                           IP_BANS_FILE, found, movedTo.c_str());
          systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, IP_BANS_FILE, "unparseable - quarantined, ban list empty");
        } else {
          BROADCAST_PRINTF("[auth] %s is unreadable (%s) and could not be moved aside: "
                           "the ban list is empty and changes to it are not saved",
                           IP_BANS_FILE, found);
          systemEventPost(SYSEVT_CONFIG_FILE_CORRUPT, IP_BANS_FILE, "unparseable - quarantine failed");
        }
      }
    }
  }
  if (status == ConfigLoad::Status::OpenFailed || status == ConfigLoad::Status::NoMemory) {
    free(staged);
    notRead(status);
    return;
  }

  // A newer firmware's list is read for the bans this one understands, so they
  // stay in force, and is never rewritten this boot (saves are refused).
  const bool newer = status == ConfigLoad::Status::Newer;
  if (newer) ConfigLoad::reportNewer(IP_BANS_FILE, ConfigLoad::storedSchema(doc));
  if (status == ConfigLoad::Status::Ok || newer) {
    JsonArray bans = doc["bans"];
    for (JsonObject ban : bans) {
      const char* ipRaw = ban["ip"] | "";
      if (ipRaw[0] == '\0') continue;
      if (count >= MAX_IP_BANS) {
        status = ConfigLoad::Status::Partial;  // more bans on file than the table holds
        break;
      }

      // Decrypt IP — all entries on disk are AES-encrypted
      String ipStr;
      if (isDeviceCipherText(ipRaw)) {
        ipStr = decryptString(String(ipRaw));
        if (ipStr.length() == 0) {
          DEBUG_AUTHF("[ipban] load: decryption failed for entry %d, skipping", count);
          status = ConfigLoad::Status::Partial;
          continue;
        }
      } else {
        // Plain-text entry (written before encryption was added) — accept but
        // it will be re-encrypted on the next saveIpBans()
        DEBUG_AUTHF("[ipban] load: plain-text IP found (will re-encrypt on next save)");
        ipStr = String(ipRaw);
      }

      strncpy(staged[count].ip, ipStr.c_str(), sizeof(staged[count].ip) - 1);
      const char* reason = ban["reason"] | "";
      strncpy(staged[count].reason, reason, sizeof(staged[count].reason) - 1);
      staged[count].bannedAtEpochMs = ban["bannedAtEpochMs"] | int64_t(0);
      count++;
    }
    if (newer) status = ConfigLoad::Status::Newer;  // a Partial above must not make it savable
  }

  bool installed = false;
  int carried = 0;
  {
    IpBanLock lock;
    if (replace || !sIpBansLoaded.load()) {
      if (!sIpBansLoaded.load()) {
        // Bans made while no list could be read stay in force.
        for (int i = 0; i < MAX_IP_BANS; i++) {
          if (sIpBans[i].ip[0] == '\0') continue;
          int freeSlot = -1;
          bool known = false;
          for (int j = 0; j < MAX_IP_BANS && !known; j++) {
            if (staged[j].ip[0] == '\0') {
              if (freeSlot < 0) freeSlot = j;
            } else {
              known = strcmp(staged[j].ip, sIpBans[i].ip) == 0;
            }
          }
          if (known || freeSlot < 0) continue;
          staged[freeSlot] = sIpBans[i];
          carried++;
        }
      }
      memcpy(sIpBans, staged, sizeof(sIpBans));
      sIpBansUnsaved = carried > 0;
      sIpBansLoad = status;
      sIpBansLoaded.store(true);
      installed = true;
    }
  }
  free(staged);
  if (!installed) return;
  DEBUG_AUTHF("[ipban] loaded %d ban(s), %d kept from before the load (%s)", count, carried,
              ConfigLoad::statusName(status));
  if (count > 0) { BROADCAST_PRINTF("[auth] loaded %d IP ban(s) from flash", count); }
  if (status == ConfigLoad::Status::Partial) {
    BROADCAST_PRINTF("[auth] %s holds bans this device could not read; "
                     "the next change keeps a copy of it before saving", IP_BANS_FILE);
  }
}

void loadIpBans() { loadIpBansFromFile(true); }

static void ensureIpBansLoaded() {
  if (!sIpBansLoaded.load()) loadIpBansFromFile(false);
}

// Replaces ip_bans.json through the checked atomic writer. False means the
// file was not replaced and still holds the previous list. Refused while the
// list in memory cannot stand for the file (sIpBansLoad): the file was never
// read this boot. After a load that skipped unreadable entries the file is
// first copied aside (keepPartialOriginal).
static bool saveIpBans() {
  if (!filesystemReady) return false;

  IpBanEntry* snapshot = allocIpBanTable();
  if (!snapshot) return false;
  ConfigLoad::Status load;
  {
    IpBanLock lock;
    memcpy(snapshot, sIpBans, sizeof(sIpBans));
    load = sIpBansLoad;
  }
  if (load == ConfigLoad::Status::Partial) {
    // The file holds bans that are not in memory. Keep it before replacing it.
    String keptAs;
    bool kept;
    {
      FsLockGuard guard("ipbans.keep");
      kept = keepPartialOriginal(IP_BANS_FILE, VFS::systemAuth(VFS::Scopes::USERS, "ipbans.keep"), keptAs);
    }
    if (kept) {
      BROADCAST_PRINTF("[auth] kept the previous %s as %s", IP_BANS_FILE, keptAs.c_str());
      IpBanLock lock;
      sIpBansLoad = load = ConfigLoad::Status::Ok;
    }
  }
  if (!ConfigLoad::savable(load)) {
    free(snapshot);
    DEBUG_AUTHF("[ipban] save refused: %s was not read (%s)", IP_BANS_FILE, ConfigLoad::statusName(load));
    return false;
  }

  PSRAM_JSON_DOC(doc);
  doc["schema"] = ConfigLoad::kStateSchema;
  JsonArray bans = doc["bans"].to<JsonArray>();
  bool encrypted = true;
  for (int i = 0; i < MAX_IP_BANS && encrypted; i++) {
    if (snapshot[i].ip[0] == '\0') continue;
    // Encrypt IP before writing to disk — never store plain-text
    String encryptedIp = encryptString(String(snapshot[i].ip));
    if (encryptedIp.length() == 0) {
      DEBUG_AUTHF("[ipban] save: encryption failed for entry %d", i);
      encrypted = false;
      break;
    }
    JsonObject ban = bans.add<JsonObject>();
    ban["ip"]       = encryptedIp;
    ban["reason"]   = snapshot[i].reason;
    // Epoch ms, null while unknown (banned before the clock was set).
    if (snapshot[i].bannedAtEpochMs > 0) ban["bannedAtEpochMs"] = snapshot[i].bannedAtEpochMs;
    else ban["bannedAtEpochMs"] = nullptr;
  }
  free(snapshot);
  if (!encrypted || doc.overflowed()) return false;

  const size_t expected = measureJson(doc);
  String json;
  serializeJson(doc, json);
  if (json.length() != expected) return false;
  return writeTextAtomic(IP_BANS_FILE, json, VFS::systemAuth(VFS::Scopes::USERS, "ipbans.save"));
}

// Saves the list; on failure the in-memory list stays as it is and is marked
// unsaved. Returns the save result.
static bool persistIpBans(const char* ip, const char* change) {
  const bool saved = saveIpBans();
  {
    IpBanLock lock;
    sIpBansUnsaved = !saved;
  }
  if (!saved) {
    BROADCAST_PRINTF("[auth] %s %s is in effect but was not saved to %s", change, ip, IP_BANS_FILE);
  }
  return saved;
}

bool isIpBanned(const char* ip) {
  if (!ip || ip[0] == '\0') return false;
  ensureIpBansLoaded();
  IpBanLock lock;
  for (int i = 0; i < MAX_IP_BANS; i++) {
    if (sIpBans[i].ip[0] != '\0' && strcmp(sIpBans[i].ip, ip) == 0) return true;
  }
  return false;
}

bool banIp(const char* ip, const char* reason) {
  if (!ip || ip[0] == '\0') return false;
  ensureIpBansLoaded();

  bool alreadyBanned = false;
  bool retrySave = false;
  bool added = false;
  {
    IpBanLock lock;
    int freeSlot = -1;
    for (int i = 0; i < MAX_IP_BANS; i++) {
      if (sIpBans[i].ip[0] != '\0' && strcmp(sIpBans[i].ip, ip) == 0) {
        alreadyBanned = true;
        retrySave = sIpBansUnsaved;
        break;
      }
      if (freeSlot < 0 && sIpBans[i].ip[0] == '\0') freeSlot = i;
    }
    if (!alreadyBanned && freeSlot >= 0) {
      IpBanEntry& entry = sIpBans[freeSlot];
      memset(&entry, 0, sizeof(entry));
      strncpy(entry.ip, ip, sizeof(entry.ip) - 1);
      if (reason && reason[0]) {
        strncpy(entry.reason, reason, sizeof(entry.reason) - 1);
      }
      entry.bannedAtEpochMs = Clock::epochMillisOrZero();
      added = true;
    }
  }

  // Already banned — treat as success (idempotent); retry an earlier failed save.
  if (alreadyBanned) return retrySave ? persistIpBans(ip, "ban on") : true;

  if (!added) {
    DEBUG_AUTHF("[ipban] ban list full, could not ban %s", ip);
    return false;
  }

  // Kick any active sessions from this IP. The session table is read under
  // its fence (the revoke helper takes the same recursive mutex).
  {
    WebSessionFenceGuard sessionGuard;
    if (sessionGuard && gSessions) {
      for (int j = 0; j < MAX_SESSIONS; j++) {
        if (gSessions[j].sid.length() > 0 && gSessions[j].ip == ip) {
          enqueueTargetedRevokeForSessionIdx(j, "Your access has been revoked by an administrator.");
        }
      }
    }
  }
  // Also clear any brute-force tracking for this IP (no longer needed)
  clearLoginAttempts(ip);

  DEBUG_AUTHF("[ipban] banned %s reason='%s'", ip, reason ? reason : "");
  systemEventPost(SYSEVT_IP_BANNED, ip, reason);
  // A failed save keeps the ban in force (fail closed) until reboot.
  return persistIpBans(ip, "ban on");
}

bool unbanIp(const char* ip) {
  if (!ip || ip[0] == '\0') return false;
  ensureIpBansLoaded();

  IpBanEntry removed{};
  int slot = -1;
  {
    IpBanLock lock;
    for (int i = 0; i < MAX_IP_BANS; i++) {
      if (sIpBans[i].ip[0] != '\0' && strcmp(sIpBans[i].ip, ip) == 0) {
        removed = sIpBans[i];
        memset(&sIpBans[i], 0, sizeof(sIpBans[i]));
        slot = i;
        break;
      }
    }
  }
  if (slot < 0) return false;  // not found

  DEBUG_AUTHF("[ipban] unbanned %s", ip);
  if (saveIpBans()) {
    IpBanLock lock;
    sIpBansUnsaved = false;
    return true;
  }

  // The saved list still holds the ban; keep it in force so memory matches
  // the file (fail closed).
  {
    IpBanLock lock;
    if (sIpBans[slot].ip[0] == '\0') sIpBans[slot] = removed;
  }
  BROADCAST_PRINTF("[auth] unban of %s was not saved to %s; the ban stays", ip, IP_BANS_FILE);
  return false;
}

void broadcastBanList() {
  ensureIpBansLoaded();
  broadcastOutput("IP Ban List:");
  broadcastOutput("  IP                                     Reason");
  broadcastOutput("  -------------------------------------  ------------------------------------------------");
  int count = 0;
  for (int i = 0; i < MAX_IP_BANS; i++) {
    char line[140];
    {
      IpBanLock lock;
      if (sIpBans[i].ip[0] == '\0') continue;
      snprintf(line, sizeof(line), "  %-37s  %s",
               sIpBans[i].ip,
               sIpBans[i].reason[0] ? sIpBans[i].reason : "(no reason)");
    }
    broadcastOutput(line);
    count++;
  }
  if (count == 0) broadcastOutput("  (no banned IPs)");
  else {
    char summary[32];
    snprintf(summary, sizeof(summary), "Total: %d ban(s)", count);
    broadcastOutput(summary);
  }
}

// JSON form of the ban list, built where the data lives (sIpBans is static to
// this file). Returned to the caller via getDebugBuffer; called by cmd_banlist
// when `json` is requested.
const char* banListJson() {
  ensureIpBansLoaded();
  PSRAM_JSON_DOC(doc);
  doc["schema"] = 1;
  JsonArray arr = doc["bans"].to<JsonArray>();
  {
    IpBanLock lock;
    for (int i = 0; i < MAX_IP_BANS; i++) {
      if (sIpBans[i].ip[0] == '\0') continue;
      JsonObject o = arr.add<JsonObject>();
      o["ip"]     = sIpBans[i].ip;
      o["reason"] = sIpBans[i].reason[0] ? sIpBans[i].reason : "";
    }
  }
  doc["count"] = (int)arr.size();
  if (doc.overflowed()) return kCommandReplyOutOfMemory;
  if (!ensureDebugBuffer()) return kCommandReplyOutOfMemory;
  // Whole document or an explicit error; never a truncated one.
  if (measureJson(doc) >= GLOBAL_DEBUG_BUFFER_SIZE) {
    return "Error: Ban list too large for one reply. Remove entries with unban.";
  }
  serializeJson(doc, getDebugBuffer(), GLOBAL_DEBUG_BUFFER_SIZE);
  return getDebugBuffer();
}

// ============================================================================

// Revoke the session in slot idx. isAuthed refuses a revoked slot from now
// on; the slot is held as revoked for 30 s and then expires like any other.
// The reason reaches the browser only as the stored logout reason
// (storeLogoutReason, shown on the login page), which the callers that have
// one record before calling this.
void enqueueTargetedRevokeForSessionIdx(int idx, const String& reasonMsg) {
  (void)reasonMsg;
  if (idx < 0 || idx >= MAX_SESSIONS) return;
  WebSessionFenceGuard sessionGuard;
  if (!sessionGuard || !gSessions) return;
  if (gSessions[idx].sid.length() == 0) return;
  webInvalidateSessionSlot(idx);
  gSessions[idx].revoked = true;
  gSessions[idx].expiresAt = deadlineAfter(millis(), 30000UL);  // never 0: 0 reads as "no expiry"
}

int webRevokeSessionsForUser(const String& username,
                             const String& reason,
                             const String& exceptSid) {
  if (!username.length()) return 0;
  WebSessionFenceGuard sessionGuard;
  if (!sessionGuard || !gSessions) return 0;
  int revoked = 0;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    if (!gSessions[i].sid.length() ||
        !gSessions[i].user.equalsIgnoreCase(username) ||
        (exceptSid.length() && gSessions[i].sid == exceptSid)) {
      continue;
    }
    if (gSessions[i].ip.length()) {
      storeLogoutReason(gSessions[i].ip, reason);
    }
    enqueueTargetedRevokeForSessionIdx(i, reason);
    ++revoked;
  }
  return revoked;
}

bool webRevokeSessionBySid(const String& sid,
                           const String& reason,
                           String* outUser) {
  WebSessionFenceGuard sessionGuard;
  if (!sessionGuard || !gSessions) return false;
  int idx = findSessionIndexBySid(sid);
  // Session listings expose only an eight-character, non-bearer hint. Accept
  // that hint when it identifies exactly one live session so `sessionrevoke
  // sid <listed-value>` remains useful without disclosing the cookie itself.
  if (idx < 0 && sid.length() == 11 && sid.endsWith("...")) {
    const String prefix = sid.substring(0, 8);
    for (int i = 0; i < MAX_SESSIONS; ++i) {
      if (!gSessions[i].sid.length() || !gSessions[i].sid.startsWith(prefix)) continue;
      if (idx >= 0) return false;
      idx = i;
    }
  }
  if (idx < 0) return false;
  if (outUser) *outUser = gSessions[idx].user;
  if (gSessions[idx].ip.length()) {
    storeLogoutReason(gSessions[idx].ip, reason);
  }
  enqueueTargetedRevokeForSessionIdx(idx, reason);
  return true;
}

int webBroadcastSessionsHuman() {
  WebSessionFenceGuard sessionGuard;
  if (!sessionGuard || !gSessions) return 0;
  int count = 0;
  for (int i = 0; i < MAX_SESSIONS; ++i) {
    const SessionEntry& s = gSessions[i];
    if (!s.user.length() || !s.sid.length() || s.revoked) continue;
    BROADCAST_PRINTF("  %s from %s (last: %lu)", s.user.c_str(),
                     s.ip.c_str(), s.lastSeen);
    ++count;
  }
  return count;
}

// ============================================================================
// HTTP Page Handlers (moved from .ino to fix Arduino preprocessor issues)
// ============================================================================

// Page rendering and authentication dependencies.
void streamDashboardContent(httpd_req_t* req, const String& username);
void streamSettingsContent(httpd_req_t* req, const String& username);

// Auth handler dependencies
String getLogoutReason(const String& ip);

// Command dispatch historically echoed the full line for an unknown verb.
// Preserve that useful diagnostic while applying the command redactor to the
// echoed portion (important for typo'd credential commands such as `logni`).
static String redactWebCommandResult(const String& output,
                                      bool directLiveOwnerReply = false) {
  // sttText/transcriptPath are reserved producer tags. The STT broker already fences it to
  // its source/session/token; only the direct, live cookie-session response
  // may retain it. Shared mirrors always use the default redacted form.
  // An unknown-command echo containing this word is not a structured result.
  if (directLiveOwnerReply && output.startsWith("{") &&
      (output.indexOf("\"sttText\"") >= 0 ||
       output.indexOf("\"transcriptPath\"") >= 0)) return output;
  String safe = redactOutputForLog(output);
  static const char kUnknownPrefix[] = "Unknown command: ";
  if (!safe.startsWith(kUnknownPrefix)) return safe;
  const int lineEnd = safe.indexOf('\n');
  const int commandStart = strlen(kUnknownPrefix);
  const String echoed = lineEnd >= 0
                            ? safe.substring(commandStart, lineEnd)
                            : safe.substring(commandStart);
  String rebuilt = String(kUnknownPrefix) + redactCmdForAudit(echoed);
  if (lineEnd >= 0) rebuilt += safe.substring(lineEnd);
  return rebuilt;
}

// The copy of a web command's result that goes to the shared mirror. A
// non-admin may clear their own screen but not the screens of those reading
// the mirror. Their copy turns every control byte but tab and newline (and
// DEL) into '?', as appendCommandToFeed does: removing only the exact
// clear-screen sequence in one pass let a nested one re-form.
static String webSharedCommandResult(const String& result, const AuthContext& ctx) {
  if (isAdminUser(ctx.user)) return result;
  String shared;
  for (unsigned int i = 0; i < result.length(); ++i) {
    const unsigned char c = static_cast<unsigned char>(result[i]);
    if ((c < 0x20 && c != '\t' && c != '\n') || c == 0x7F) {
      if (!shared.length()) shared = result;  // copy only when something changes
      shared.setCharAt(i, '?');
    }
  }
  return shared.length() ? shared : result;
}

void streamCliContent(httpd_req_t* req, const String& username);
void streamAutomationsContent(httpd_req_t* req, const String& username);
void streamFilesContent(httpd_req_t* req, const String& username);
void streamLoggingContent(httpd_req_t* req, const String& username);

// Universal page streaming function (moved from .ino)
void streamPageWithContent(httpd_req_t* req, const String& activePage, const String& username, void (*contentStreamer)(httpd_req_t*, const String&)) {
  httpd_resp_set_type(req, "text/html");

  // Enforce one-time password change (admin-created accounts, etc.) before other app pages
  if (username.length() > 0 && userMustChangePassword(username)) {
    if (activePage != "password-change") {
      httpd_resp_set_status(req, "303 See Other");
      httpd_resp_set_hdr(req, "Location", "/account/password-change");
      httpd_resp_send(req, "", 0);
      return;
    }
  } else if (activePage == "password-change" && username.length() > 0) {
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/dashboard");
    httpd_resp_send(req, "", 0);
    return;
  }

  // Streaming debug: reset per-request counters
  streamDebugReset(activePage.c_str());

  // HTTP debug: page route entry
  DEBUG_HTTPF("page_enter tag=%s user=%s", activePage.c_str(), username.c_str());

  // Stream page-specific content only - no navigation wrapper. The streamer
  // ends the chunked response itself (streamEndHtml), so the final empty chunk
  // is sent here only when there is no streamer.
  if (contentStreamer) {
    contentStreamer(req, username);
  } else {
    httpd_resp_send_chunk(req, NULL, 0);
  }

  // Streaming debug: print summary for this response
  streamDebugFlush();

  // HTTP debug: page route exit (totals captured by streamDebugFlush)
  DEBUG_HTTPF("page_exit tag=%s", activePage.c_str());
}

// ============================================================================
// Basic Auth Helper Functions
// ============================================================================

// Decode basic auth header and extract user/pass
bool decodeBasicAuth(httpd_req_t* req, String& userOut, String& passOut, bool& headerPresent) {
  static constexpr size_t kMaxDecodedBytes = 256;
  static constexpr size_t kMaxEncodedBytes = 4 * ((kMaxDecodedBytes + 2) / 3);
  static constexpr char kBasicPrefix[] = "Basic ";
  static constexpr size_t kBasicPrefixLen = sizeof(kBasicPrefix) - 1;
  static constexpr size_t kMaxHeaderBytes = kBasicPrefixLen + kMaxEncodedBytes;

  headerPresent = false;
  userOut.clear();
  zeroizeString(passOut);

  const size_t headerLen = httpd_req_get_hdr_value_len(req, "Authorization");
  if (headerLen == 0 || headerLen > kMaxHeaderBytes) return false;

  // The HTTP server caps all request headers at 1024 bytes, but Basic Auth has
  // a much smaller protocol bound: at most 256 decoded bytes. Keeping the raw
  // header in this bounded stack buffer avoids an attacker-sized heap request
  // and avoids a second credential-bearing heap copy.
  char headerBuf[kMaxHeaderBytes + 1] = {};
  ScopedBufferZeroize headerZeroize(headerBuf, sizeof(headerBuf));
  if (httpd_req_get_hdr_value_str(req, "Authorization", headerBuf,
                                  headerLen + 1) != ESP_OK ||
      strlen(headerBuf) != headerLen) {
    return false;
  }
  headerPresent = true;

  if (headerLen < kBasicPrefixLen ||
      memcmp(headerBuf, kBasicPrefix, kBasicPrefixLen) != 0) {
    return false;
  }

  // Decode the base64 payload to (user, pass). The caller validates via
  // isValidUser() — this function is just a parser.
  const char* encodedBegin = headerBuf + kBasicPrefixLen;
  const char* encodedEnd = headerBuf + headerLen;
  while (encodedBegin < encodedEnd &&
         isspace(static_cast<unsigned char>(*encodedBegin))) {
    encodedBegin++;
  }
  while (encodedEnd > encodedBegin &&
         isspace(static_cast<unsigned char>(encodedEnd[-1]))) {
    encodedEnd--;
  }
  const size_t encodedLen = (size_t)(encodedEnd - encodedBegin);
  if (encodedLen == 0 || encodedLen > kMaxEncodedBytes) return false;
  
  // Decode base64. mbedtls_base64_decode's bound test is `dlen < *olen`
  // (mbedtls/library/base64.c), so it ACCEPTS a decode that exactly fills the
  // buffer and reserves no room for a terminator. Passing sizeof(out_buf) let a
  // 344-char base64 header decode to exactly 256 bytes and pushed the NUL onto
  // out_buf[256] — which is where -fstack-protector places this frame's canary
  // (out_buf at frame offset 92, canary at 348; 92 + 256 == 348). That aborted
  // the device with "Stack smashing protect failure!" on a path that runs BEFORE
  // isLoginLocked and BEFORE isValidUser, i.e. an unauthenticated, unthrottled
  // remote reboot. Hand mbedtls one less than the array size so the terminator
  // always has a home; the accepted credential ceiling stays exactly 256 bytes.
  size_t out_len = 0;
  unsigned char out_buf[kMaxDecodedBytes + 1] = {};
  ScopedBufferZeroize decodedZeroize(out_buf, sizeof(out_buf));
  int ret = mbedtls_base64_decode(out_buf, kMaxDecodedBytes, &out_len,
                                  (const unsigned char*)encodedBegin, encodedLen);
  if (ret != 0 || out_len == 0 || out_len >= sizeof(out_buf)) return false;
  // Credentials are textual. Reject embedded NUL rather than silently
  // truncating one of the fields through a String constructor.
  if (memchr(out_buf, '\0', out_len) != nullptr) return false;

  const unsigned char* colon =
      (const unsigned char*)memchr(out_buf, ':', out_len);
  if (!colon || colon == out_buf) return false;

  const size_t userLen = (size_t)(colon - out_buf);
  const size_t passLen = out_len - userLen - 1;
  if (!userOut.concat((const char*)out_buf, (unsigned int)userLen) ||
      !passOut.concat((const char*)colon + 1, (unsigned int)passLen)) {
    userOut.clear();
    zeroizeString(passOut);
    return false;
  }
  return true;
}

// rebuildExpectedAuthHeader() deleted (was the producer for the Basic-Auth
// fast-path cache). decodeBasicAuth now always uses the base64 slow path.

// ============================================================================
// Logout Reason Helpers
// ============================================================================

// Get and clear logout reason for IP address
String getLogoutReason(const String& ip) {
  WebSessionFenceGuard reasonGuard;
  unsigned long now = millis();
  for (int i = 0; i < MAX_LOGOUT_REASONS; ++i) {
    if (gLogoutReasons[i].ip == ip && gLogoutReasons[i].ip.length() > 0) {
      // Check if reason has expired (30 seconds)
      if (now - gLogoutReasons[i].timestamp > 30000) {
        gLogoutReasons[i] = LogoutReason();  // Clear expired reason
        continue;
      }

      String reason = gLogoutReasons[i].reason;
      DEBUG_AUTHF("Retrieved logout reason for IP '%s': '%s'", ip.c_str(), reason.c_str());
      return reason;
    }
  }

  DEBUG_AUTHF("No logout reason found for IP '%s'", ip.c_str());
  return String();
}

// Clear any stored logout reason for an IP (e.g. after successful login)
void clearLogoutReason(const String& ip) {
  if (ip.length() == 0) return;
  WebSessionFenceGuard reasonGuard;
  for (int i = 0; i < MAX_LOGOUT_REASONS; ++i) {
    if (gLogoutReasons[i].ip == ip) {
      gLogoutReasons[i] = LogoutReason();
      return;
    }
  }
}

// NOTE: logAuthAttempt() and recordLoginAttempt() moved to System_Debug.cpp
// (declared in System_User.h). They have no httpd dependency, and keeping them
// here meant the whole security audit trail compiled away with the web server.

// Streaming content for Dashboard page (moved from .ino)
void streamDashboardContent(httpd_req_t* req, const String& username) {
  streamCardPage(req, "HardwareOne - Minimal", username, "dashboard", [&] { streamDashboardInner(req, username); });
}

// Streaming content for Settings page (moved from .ino)
void streamSettingsContent(httpd_req_t* req, const String& username) {
  streamBeginHtml(req, "Settings", false, username, "settings");
  // Tell the page who it is serving, plus the shared rank constants so JS
  // never hardcodes 0/1/2/3. The Add-User role picker needs the viewer's own
  // rank to avoid offering a role the firmware will refuse ("cannot grant a
  // role above your own"). Advisory only — cmd_user_add re-checks.
  {
    String s = "<script>window.__hwRoleRank={guest:";
    s += kRoleRankGuest;
    s += ",user:";
    s += kRoleRankUser;
    s += ",admin:";
    s += kRoleRankAdmin;
    s += ",superadmin:";
    s += kRoleRankSuperAdmin;
    s += "};window.__hwRank=";
    s += userAccountRank(username);
    s += ";</script>";
    httpd_resp_send_chunk(req, s.c_str(), HTTPD_RESP_USE_STRLEN);
  }
  httpd_resp_send_chunk(req, "<div class='card'>", HTTPD_RESP_USE_STRLEN);
  streamSettingsInner(req);
  httpd_resp_send_chunk(req, "</div>", HTTPD_RESP_USE_STRLEN);
  streamEndHtml(req);
}

void streamFilesContent(httpd_req_t* req, const String& username) {
  streamCardPage(req, "Files", username, "files", [&] { streamFilesInner(req); });
}

void streamLoggingContent(httpd_req_t* req, const String& username) {
  streamCardPage(req, "Logging", username, "logging", [&] { streamLoggingInner(req); });
}

void streamAutomationsContent(httpd_req_t* req, const String& username) {
  streamCardPage(req, "Automations", username, "automations", [&] { streamAutomationsInner(req); });
}

void streamCliContent(httpd_req_t* req, const String& username) {
  streamCardPage(req, "CLI", username, "cli", [&] { streamCliInner(req, username); });
}

static void streamPasswordChangeInner(httpd_req_t* req, const String& username, const String& errorMsg) {
  streamBeginHtml(req, "Change Password", false, username, "settings");
  httpd_resp_send_chunk(req, "<div class='card'><div class='container-narrow'>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "<h2 style='margin-top:0'>Choose a new password</h2>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "<p class='text-muted' style='margin:0 0 1rem 0'>Your administrator requires you to set a new password before continuing.</p>", HTTPD_RESP_USE_STRLEN);
  if (errorMsg.length() > 0) {
    httpd_resp_send_chunk(req, "<div class='form-error' style='color:#f66;margin-bottom:0.75rem'>", HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, errorMsg.c_str(), HTTPD_RESP_USE_STRLEN);
    httpd_resp_send_chunk(req, "</div>", HTTPD_RESP_USE_STRLEN);
  }
  httpd_resp_send_chunk(req,
                        "<form method='POST' action='/account/password-change' style='display:grid;gap:0.75rem'>"
                        "<div class='form-field'><label>Current password</label>"
                        "<input class='form-input' type='password' name='currentPassword' required autocomplete='current-password'></div>"
                        "<div class='form-field'><label>New password</label>"
                        "<input class='form-input' type='password' name='newPassword' required minlength='6' autocomplete='new-password'></div>"
                        "<div class='form-field'><label>Confirm new password</label>"
                        "<input class='form-input' type='password' name='confirmPassword' required minlength='6' autocomplete='new-password'></div>"
                        "<div class='btn-row'><button class='btn' type='submit'>Update password</button></div>"
                        "</form></div></div>",
                        HTTPD_RESP_USE_STRLEN);
  streamEndHtml(req);
}

void streamPasswordChangeContent(httpd_req_t* req, const String& username) {
  streamPasswordChangeInner(req, username, String());
}

// User-controlled files must never become trusted same-origin documents (SVG
// can contain scripts and HTML). Enforce this on the response, including direct
// navigation and mode=raw, rather than relying on how the UI embeds the file.
// SVG gets an opaque origin as well as disabled scripts/forms. Escaped text and
// inert media retain their origin so viewer links with SameSite=Strict cookies
// and the browser's native audio player remain usable. Never grant allow-scripts
// or apply these headers to firmware UI pages.
static esp_err_t setFileResponsePolicy(httpd_req_t* req, bool isolateOrigin) {
  const char* policy = isolateOrigin
      ? "sandbox allow-downloads; default-src 'none'; script-src 'none'; "
        "style-src 'unsafe-inline'; img-src data:; media-src 'self'; "
        "base-uri 'none'; form-action 'none'"
      : "sandbox allow-downloads allow-same-origin; default-src 'none'; script-src 'none'; "
        "style-src 'unsafe-inline'; img-src data:; media-src 'self'; "
        "base-uri 'none'; form-action 'none'";
  esp_err_t err = httpd_resp_set_hdr(req, "Content-Security-Policy", policy);
  if (err != ESP_OK) return err;
  err = httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
  if (err != ESP_OK) return err;
  return httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

// Streams the rest of an open file to the client, bufSize bytes per read, then
// closes it. The filesystem mutex is held only around each read and the close,
// never across a socket write: a client that stops reading (paused download,
// phone asleep) costs one send timeout per chunk, and with the mutex held for
// that long every other filesystem user (logins, logging, FS commands) would
// wait with it. The loop ends at the first failed send and returns that error;
// the caller sends its terminating chunk or page tail only on ESP_OK. With
// htmlEscape the bytes go out through streamHtmlEscapedChecked, which keeps
// the same stop-on-error rule. Sensor polling is not paused here: the caller
// resumes it once the file is open, so a stalled transfer does not idle the
// sensors either.
static esp_err_t streamFileChunks(httpd_req_t* req, File& f, char* buf, size_t bufSize,
                                  bool htmlEscape, const char* lockOwner,
                                  size_t* totalSent, int* chunkCount) {
  esp_err_t err = ESP_OK;
  size_t total = 0;
  int chunks = 0;
  while (true) {
    size_t n = 0;
    {
      FsLockGuard fsGuard(lockOwner);
      n = f.readBytes(buf, bufSize);
    }
    if (n == 0) break;
    err = htmlEscape ? streamHtmlEscapedChecked(req, buf, n)
                     : httpd_resp_send_chunk(req, buf, n);
    if (err != ESP_OK) break;
    chunks++;
    total += n;
    if ((chunks % 8) == 0) delay(0);  // avoid WDT while streaming
  }
  {
    FsLockGuard fsGuard(lockOwner);
    f.close();
  }
  if (totalSent) *totalSent = total;
  if (chunkCount) *chunkCount = chunks;
  return err;
}

// Read raw file contents as text/plain
esp_err_t handleFileRead(httpd_req_t* req) {
  // Fail closed before polling is paused or any response/file bytes are sent.
  const esp_err_t policyErr = setFileResponsePolicy(req, false);
  if (policyErr != ESP_OK) return policyErr;
  DEBUG_STORAGEF("[handleFileRead] START");
  
  // Pause sensor polling during file streaming to prevent I2C contention
  pollPause();
  
  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_STORAGEF("[handleFileRead] Auth check for user from IP: %s", ctx.ip.c_str());
  if (!tgRequireAuth(ctx)) {
    pollResume();
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) {
    pollResume();
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileRead] Auth SUCCESS for user: %s", ctx.user.c_str());

  if (!filesystemReady) {
    ERROR_STORAGEF("Filesystem not ready");
    pollResume();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Filesystem not initialized", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  char query[256];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    WARN_WEBF("No query string in file read request");
    pollResume();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "No filename specified", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileRead] Query string: %s", query);

  char name[160];
  if (httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
    WARN_WEBF("No 'name' parameter in file read query");
    pollResume();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Invalid filename", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileRead] Raw name parameter: %s", LogSafeText(name).c_str());

  // Decode the complete URL-encoding alphabet.  The migration backup client
  // must be able to round-trip names containing '+', '#', '%' and UTF-8, not
  // just the two sequences the old hand-written decoder recognized.
  String path = urlDecode(String(name));
  const String pathLog = logSafeField(path, 128);
  DEBUG_STORAGEF("[handleFileRead] Decoded path: %s", pathLog.c_str());

  // Keep the 403 response for "admin-only path, non-admin caller" so users
  // get a clear message rather than an ambiguous "not found". The
  // openGuarded call below would also deny (userPerms=0 on those rules),
  // but the 403 is better UX. Non-admin paths fall through to openGuarded
  // which handles canRead, sensitive-extension blocks, and path traversal
  // in one place.
  if (isAdminOnlyPath(path) && !isAdminUser(ctx.user)) {
    pollResume();
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Forbidden: admin required", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  // The filesystem lock covers the open only; streamFileChunks takes it again
  // around each read so no socket write happens while it is held.
  File f;
  size_t fileSize = 0;
  {
    FsLockGuard fsGuard("handleFileRead");

    // Phase 3: openGuarded enforces canRead (the previous code skipped this
    // check, so non-admin-only sensitive-extension files were readable),
    // path normalization (".." traversal rejection), and the rule-table
    // permission lookup against the caller's actual identity.
    f = VFS::openGuarded(path, "r", ctx);
    if (f) fileSize = f.size();
  }
  // Polling stays paused while the file is located and opened, not for the
  // transfer: a stalled client must not keep the sensors idle.
  pollResume();
  if (!f) {
    WARN_STORAGEF("File not found or access denied: %s", pathLog.c_str());
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "File not found", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileRead] File opened successfully, size: %d bytes", fileSize);

  httpd_resp_set_type(req, "text/plain; charset=utf-8");
  // 4 KB like the view and upload paths: 512 B sent a 16 MB file as 32,768 chunks.
  // PSRAM-preferred; the httpd task stack (7.5-11 KB) cannot hold it.
  constexpr size_t kReadBufSize = 4096;
  std::unique_ptr<char[], void (*)(void*)> readBuf(
      (char*)ps_alloc(kReadBufSize, AllocPref::PreferPsram, "http.file.read.chunk"), free);
  char* buf = readBuf.get();
  if (!buf) {
    {
      FsLockGuard fsGuard("handleFileRead");
      f.close();
    }
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Memory allocation failed", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  size_t totalSent = 0;
  int chunkCount = 0;
  esp_err_t sendErr = streamFileChunks(req, f, buf, kReadBufSize, false, "handleFileRead",
                                       &totalSent, &chunkCount);
  if (sendErr == ESP_OK) sendErr = httpd_resp_send_chunk(req, NULL, 0);
  DEBUG_STORAGEF("[handleFileRead] COMPLETE: Sent %d bytes in %d chunks, err=%d",
                 totalSent, chunkCount, (int)sendErr);
  // A failed send leaves the chunked body unterminated; ESP_FAIL makes httpd
  // close the socket instead of reusing the keep-alive session for the next
  // request on that connection.
  return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
}

// Write file via x-www-form-urlencoded: name=<path>&content=<urlencoded text>
esp_err_t handleFileWrite(httpd_req_t* req) {
  DEBUG_STORAGEF("[handleFileWrite] START");
  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_STORAGEF("[handleFileWrite] Auth check for user from IP: %s", ctx.ip.c_str());
  if (!tgRequireAuth(ctx)) {
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) return ESP_OK;
  DEBUG_STORAGEF("[handleFileWrite] Auth SUCCESS for user: %s", ctx.user.c_str());

  if (!filesystemReady) {
    ERROR_STORAGEF("Filesystem not ready");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Filesystem not initialized\"}");
    return ESP_OK;
  }

  // Read body (form-urlencoded)
  WebBodyBuffer body = webReadRequestBody(req, 150 * 1024, "http.upload.body");
  if (!body.ok()) {
    ERROR_WEBF("File write body not read: status=%d content_len=%u", (int)body.status, (unsigned)req->content_len);
    const char* reply = "{\"success\":false, \"error\":\"Error receiving data\"}";
    if (body.status == WebBodyStatus::Empty || body.status == WebBodyStatus::TooLarge) {
      reply = "{\"success\":false, \"error\":\"Invalid content length\"}";
    } else if (body.status == WebBodyStatus::NoMemory) {
      reply = "{\"success\":false, \"error\":\"OOM\"}";
    }
    sendJsonResponse(req, reply);
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileWrite] Received complete body: %u bytes", (unsigned)body.len);

  // The Files editor posts both fields through hw.postForm, which applies
  // encodeURIComponent to every value: decode the complete alphabet with the
  // shared form parser, as /login and /api/files/read do.
  String name;
  String content;
  {
    String s = String(body.c_str());
    body.data.reset();
    name = urlDecode(extractFormField(s, "name"));
    content = urlDecode(extractFormField(s, "content"));
  }
  const String nameLog = logSafeField(name, 128);
  DEBUG_STORAGEF("[handleFileWrite] Parsed params - name: '%s', content length: %d", nameLog.c_str(), content.length());

  if (name.length() == 0) {
    ERROR_WEBF("No name parameter in file write");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Name required\"}");
    return ESP_OK;
  }

  // Keep the 403-style "Admin required" message for admin-only paths so
  // the UX stays informative. The write check below would also deny
  // for non-admin attempts on those rules but with a less specific
  // response.
  if (isAdminOnlyPath(name) && !isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin required\"}");
    return ESP_OK;
  }

  DEBUG_STORAGEF("[handleFileWrite] Opening file for write: %s", nameLog.c_str());

  FsLockGuard fsGuard("handleFileWrite");

  // canWriteGuarded is the decision a write-mode openGuarded makes, taken on
  // the destination itself before anything is staged: canEdit (which
  // suffix-blocks .bin/.hex/.elf/.crt/.cert/.cer/.key/.pem/.credentials and
  // rejects images for editing) for an existing file, canCreate for a new
  // one, with the path normalised and role-based perms run against the
  // caller's identity. The bytes then go to a staged sibling that replaces
  // the destination only after a complete, checked write, so a failed save
  // leaves the previous file intact.
  VFS::StagedWrite save("web.filewrite");
  if (!VFS::canWriteGuarded(name, ctx)) {
    ERROR_STORAGEF("Write denied: %s", nameLog.c_str());
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Writes to this path are not allowed\"}");
    return ESP_OK;
  }
  if (!save.begin(name, ctx)) {
    // The destination is untouched; the staged copy could not be opened
    // (storage full or unavailable).
    ERROR_STORAGEF("[handleFileWrite] Could not open the staged copy for %s", name.c_str());
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Could not save: storage full or unavailable\"}");
    return ESP_OK;
  }

  size_t left = content.length();
  size_t pos = 0;
  int writeChunks = 0;
  bool writeError = false;
  while (left > 0) {
    size_t chunk = left > 512 ? 512 : left;
    size_t written = save.file().write((const uint8_t*)content.c_str() + pos, chunk);
    writeChunks++;
    if (written != chunk) {
      ERROR_STORAGEF("[handleFileWrite] Short write: got %d, expected %d", written, chunk);
      writeError = true;
      break;
    }
    pos += chunk;
    left -= chunk;
  }

  if (writeError) {
    save.discard(ctx);
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Write failed (short write)\"}");
    return ESP_OK;
  }
  if (!save.commit(ctx)) {
    ERROR_STORAGEF("[handleFileWrite] Could not promote %s over %s", save.path().c_str(), name.c_str());
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Could not replace destination\"}");
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileWrite] File closed, wrote %d bytes in %d chunks", content.length(), writeChunks);

  // Post-save hooks — shared with the web upload path and the BLE filewrite
  // command (the automations part no-ops unless this is automations.json; the
  // hook also marks the internal storage reading stale).
  runFileWritePostSaveHooks(name);

  sendJsonResponse(req, "{\"success\":true}");
  DEBUG_STORAGEF("[handleFileWrite] COMPLETE: Success");
  return ESP_OK;
}

// Upload a file, streamed. Two body formats:
//  - raw (Content-Type: application/octet-stream): the body is the file's bytes,
//    the destination is ?path=. The web file manager and maps upload use this.
//  - form (x-www-form-urlencoded): path=<fullpath>&binary=<0|1>&content=<urlencoded
//    or base64-urlencoded>. Kept for the settings import and the model upload.
// Raw is about 5x faster for SD uploads (no base64/URL decode per character, 27 %
// fewer bytes on the wire); measured on the P4X-EYE 2026-11-18.
esp_err_t handleFileUpload(httpd_req_t* req) {
  DEBUG_STORAGEF("[handleFileUpload] START (streaming)");
  uint32_t tStart = millis();
  uint32_t heapStart = ESP.getFreeHeap();
  
  // Pause sensor polling during file upload to prevent I2C timeouts
  PollPauseGuard pollGuard;
  DEBUG_STORAGEF("[handleFileUpload] Sensor polling paused for upload");

  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_STORAGEF("[handleFileUpload] Auth check for user from IP: %s", ctx.ip.c_str());
  if (!tgRequireAuth(ctx)) {
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) {
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileUpload] Auth SUCCESS for user: %s", ctx.user.c_str());

  if (!filesystemReady) {
    DEBUG_STORAGEF("[handleFileUpload] ERROR: Filesystem not ready");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Filesystem not initialized\"}");
    return ESP_OK;
  }

  size_t contentLen = req->content_len;

  // Determine destination storage from ?path= query param (added by hwUploadFile).
  // Falls back to LittleFS if no query param is present (backward-compatible).
  // httpd_query_key_value does NOT percent-decode, so urlDecode() is required.
  VFS::StorageType uploadStorage = VFS::INTERNAL;
  String queryPath;
  {
    char uploadQuery[256];
    if (httpd_req_get_url_query_str(req, uploadQuery, sizeof(uploadQuery)) == ESP_OK) {
      char pathVal[128];
      if (httpd_query_key_value(uploadQuery, "path", pathVal, sizeof(pathVal)) == ESP_OK) {
        queryPath = urlDecode(String(pathVal));
        uploadStorage = VFS::getStorageType(queryPath);
      }
    }
  }
  bool rawBody = false;
  {
    char ctype[48] = { 0 };
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype)) == ESP_OK) {
      rawBody = strncmp(ctype, "application/octet-stream", 24) == 0;
    }
  }
  if (rawBody && queryPath.length() == 0) {
    sendJsonResponse(req, "{\"success\":false,\"error\":\"Missing ?path= for a raw upload\"}");
    return ESP_OK;
  }

  // If the destination is SD but it isn't mounted, reject early with a clear message.
  if (uploadStorage == VFS::SDCARD && !VFS::isSdAvailable()) {
    sendJsonResponse(req, "{\"success\":false,\"error\":\"SD card not available\"}");
    return ESP_OK;
  }

  // Check available storage space for the destination storage
  uint64_t totalBytes64 = 0, usedBytes64 = 0, freeBytes64 = 0;
  {
    FsLockGuard fsGuard("handleFileUpload.stats");
    VFS::getStats(uploadStorage, totalBytes64, usedBytes64, freeBytes64);
  }
  // Sizes stay in 64 bits: size_t is 32 bits on the device, where a narrowed
  // free-space figure wraps above 4 GiB and "free * 9" wraps above ~477 MiB.
  // Estimate actual file size from content length (remove ~33% base64 + URL-encoding overhead)
  const uint64_t estimatedFileSize = rawBody ? (uint64_t)contentLen : ((uint64_t)contentLen * 3) / 4;
  // FILE-3: on LittleFS an upload may use only what is free above the shared
  // reserve (VFS::logReserveBytes, 100 KB) that settings, accounts and
  // automations are saved in. A card keeps no reserve: its whole free figure.
  const uint64_t reserve64 = uploadStorage == VFS::SDCARD ? 0 : (uint64_t)VFS::logReserveBytes();
  const uint64_t maxFileSize = freeBytes64 > reserve64 ? freeBytes64 - reserve64 : 0;

  DEBUG_STORAGEF("[handleFileUpload] Content-Length: %u bytes (est file: %llu), free space: %llu, max: %llu, heap=%u",
                 (unsigned)contentLen, (unsigned long long)estimatedFileSize, (unsigned long long)freeBytes64,
                 (unsigned long long)maxFileSize, (unsigned)ESP.getFreeHeap());

  // Check if estimated file size exceeds available space
  if (estimatedFileSize > maxFileSize) {
    DEBUG_STORAGEF("[handleFileUpload] ERROR: File too large for available space");
    httpd_resp_set_type(req, "application/json");
    char errBuf[128];
    snprintf(errBuf, sizeof(errBuf),
             "{\"success\":false,\"error\":\"File too large (~%.1fMB). Free: %.1fMB\"}",
             estimatedFileSize / (1024.0 * 1024.0), maxFileSize / (1024.0 * 1024.0));  // usable: above the reserve
    httpd_resp_send(req, errBuf, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  enum Field { F_PATH,
               F_BINARY,
               F_CONTENT };
  Field field = F_PATH;

  // URL decode state
  int urlState = 0;  // 0=none, 1=after '%', waiting hex1
  char hexBuf[3] = { 0, 0, 0 };

  String path;
  path.reserve(64);
  bool isBinary = false;
  bool binaryKnown = false;

  // Base64 streaming decode state
  int b64val = 0;
  int b64valb = -8;
  bool b64pad = false;

  // Output buffer for writes - use PSRAM for larger buffer (better throughput)
  const size_t OUT_BUF_SIZE = 4096;  // 4KB instead of 256 bytes
  std::unique_ptr<uint8_t[], void (*)(void*)> uploadOutBuf(
      (uint8_t*)ps_alloc(OUT_BUF_SIZE, AllocPref::PreferPsram), free);
  if (!uploadOutBuf) {
    DEBUG_STORAGEF("[handleFileUpload] ERROR: Failed to allocate output buffer");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Memory allocation failed\"}");
    return ESP_OK;
  }
  size_t outLen = 0;
  size_t totalWritten = 0;

  // Abort once the body passes what the admission allowed (above the reserve).
  const uint64_t freeLimit = maxFileSize;
  bool outOfSpace = false;

  // No filesystem lock is held across the network receive: a slow or stalled
  // client must not stop every other FS user (logs, transcripts, QuickNotes,
  // the Files page) for the length of the transfer. The staged temporary is
  // this request's own file (handlers run one at a time on httpd's worker),
  // so the lock is taken only around each filesystem call: the staged open,
  // each buffered write, and the commit or discard.
  // Staged replacement: the body streams into a sibling temporary that is
  // promoted over the destination only after a complete, checked upload.
  VFS::StagedWrite save("web.upload");
  bool fileOpen = false;
  // Without the transfer-long lock, an SD destination registers as an SD user
  // (the video recorder's mechanism) from the staged open to the finish, so
  // sdunmount, a remount or a format refuses instead of tearing the card down
  // under the open staged file.
  static const char kUploadSdOwner[] = "web.upload";
  bool sdHeld = false;
  bool sdBusy = false;

  bool shortWrite = false;
  auto flushWrite = [&]() {
    if (outLen && fileOpen) {
      size_t w;
      {
        FsLockGuard writeLock("handleFileUpload.write");
        w = save.file().write(uploadOutBuf.get(), outLen);
      }
      if (w != outLen) {
        shortWrite = true;
      }
      totalWritten += w;
      outLen = 0;
      if (totalWritten > freeLimit) {
        outOfSpace = true;
      }
    }
  };

  auto putByte = [&](uint8_t ch) {
    uploadOutBuf[outLen++] = ch;
    if (outLen >= OUT_BUF_SIZE) flushWrite();
  };

  auto urlEmit = [&](char ch) {
    if (field == F_PATH) {
      path += (char)ch;
    } else if (field == F_CONTENT) {
      // content emission depends on isBinary
      if (binaryKnown && !isBinary) {
        putByte((uint8_t)ch);
      }
    }
  };

  auto urlConsume = [&](char c) {
    if (urlState == 0) {
      if (c == '+') {
        urlEmit(' ');
      } else if (c == '%') {
        urlState = 1;
      } else {
        urlEmit(c);
      }
    } else if (urlState == 1) {
      hexBuf[0] = c;
      urlState = 2;
    } else {  // urlState == 2
      hexBuf[1] = c;
      hexBuf[2] = 0;
      char dc = (char)strtol(hexBuf, NULL, 16);
      urlEmit(dc);
      urlState = 0;
    }
  };

  auto openFileIfNeeded = [&]() -> bool {
    if (fileOpen) return true;
    // Validate path
    if (path.length() == 0) {
      DEBUG_STORAGEF("[handleFileUpload] ERROR: Empty path");
      return false;
    }

    // From here on the path is the spelling the guarded VFS acts on, so the
    // rule canImport looks up is the rule of the file that gets written.
    // canImport is the role's import permission alone; the staged open below
    // applies the write rules.
    String normalizedPath;
    if (!normalizeFsPath(path, normalizedPath)) {
      WARN_SYSTEMF("[handleFileUpload] BLOCKED: Invalid path: %s", logSafeField(path, 128).c_str());
      return false;
    }
    path = normalizedPath;
    if (path.length() != normalizedPath.length()) return false;
    if (!canImport(path, ctx)) {
      WARN_SYSTEMF("[handleFileUpload] BLOCKED: Import not allowed: %s", path.c_str());
      return false;
    }
    // Keep the explicit admin-only check for the warning log clarity —
    // canImport already denied for non-admins, but logging the specific
    // reason ("admin-only path") helps diagnose user reports.
    if (isAdminOnlyPath(path) && !isAdminUser(ctx.user)) {
      WARN_SYSTEMF("[handleFileUpload] BLOCKED: Admin-only path: %s", path.c_str());
      return false;
    }
    // Auto-create parent directory if it doesn't exist
    int lastSlash = path.lastIndexOf('/');
    if (lastSlash > 0) {
      String parentDir = path.substring(0, lastSlash);
      {
        FsLockGuard fsGuard("handleFileUpload.mkdir");
        if (!VFS::existsGuarded(parentDir, ctx)) {
          DEBUG_STORAGEF("[handleFileUpload] Creating parent directory: %s", parentDir.c_str());
          VFS::mkdirGuarded(parentDir, ctx);
        }
      }
    }
    DEBUG_STORAGEF("[handleFileUpload] Opening file for write: %s", path.c_str());

    // Write to a staged sibling and promote it after a complete, checked
    // upload (VFS::StagedWrite), so an existing destination survives a
    // dropped connection or a failed write. The temporary sits in the
    // destination's directory, so the same permission and admin-only rules
    // apply to it; a refused temporary fails the upload and leaves the
    // destination untouched.
    bool begun;
    {
      FsLockGuard openLock("handleFileUpload.open");
      begun = save.begin(path, ctx);
      if (begun && VFS::getStorageType(path) == VFS::SDCARD) {
        sdHeld = VFS::sdInUseBegin(kUploadSdOwner);
        if (!sdHeld) {
          save.discard(ctx);
          begun = false;
          sdBusy = true;
        }
      }
    }
    if (!begun) {
      ERROR_STORAGEF("Failed to open file for write or denied: %s", path.c_str());
      return false;
    }
    fileOpen = true;
    return true;
  };

  // Stream receive and parse - use PSRAM for larger buffer (better throughput)
  // A raw upload writes the buffer to storage as it fills; on the SD card 16 KB
  // writes measured 760 KB/s against 560 KB/s for 4 KB (P4X-EYE, 2026-11-18).
  // The 16 KB comes from PSRAM only; boards without PSRAM keep 4 KB of
  // internal RAM. The form path decodes per character and stays at 4 KB.
  const size_t RECV_BUF_SIZE = (rawBody && psramFound()) ? 16384 : 4096;
  std::unique_ptr<char[], void (*)(void*)> uploadRecvBuf(
      (char*)ps_alloc(RECV_BUF_SIZE, AllocPref::PreferPsram), free);
  if (!uploadRecvBuf) {
    DEBUG_STORAGEF("[handleFileUpload] ERROR: Failed to allocate recv buffer");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Memory allocation failed\"}");
    return ESP_OK;
  }
  char* buf = uploadRecvBuf.get();
  size_t received = 0;
  int attempts = 0;
  int idleTimeouts = 0;  // consecutive recv_wait_timeout results
  const WebRecvPace pace;
  size_t chunkIndex = 0;

  // Helper to consume literal prefix like "path=" / "binary=" / "content="
  const char* expect = "path=";
  size_t expectPos = 0;

  // All receive/write exits return here, so finalization has one owner.
  const char* uploadError = [&]() -> const char* {
    if (rawBody) {
      path = queryPath;
      if (!openFileIfNeeded()) return sdBusy ? "SD card busy" : "Invalid path";
      while (received < contentLen) {
        // Fill the whole buffer before each write: one receive returns only
        // what the socket holds (often one or two packets).
        size_t have = 0;
        while (have < RECV_BUF_SIZE && received < contentLen) {
          int toRead = (int)min((size_t)(contentLen - received), RECV_BUF_SIZE - have);
          int ret = httpd_req_recv(req, buf + have, toRead);
          if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
              if (++idleTimeouts >= 2 || pace.tooSlow(received)) return "Recv timeout";
              continue;
            }
            return "Recv error";
          }
          idleTimeouts = 0;
          have += (size_t)ret;
          received += (size_t)ret;
          if (received < contentLen && pace.tooSlow(received)) return "Upload too slow";
        }
        size_t w;
        {
          FsLockGuard writeLock("handleFileUpload.write");
          w = save.file().write((const uint8_t*)buf, have);
        }
        totalWritten += w;
        if (w != have) return "Write failed (short write)";
        if (totalWritten > freeLimit) return "Insufficient storage space";
        delay(0);
      }
      return nullptr;
    }
    while (received < contentLen) {
      attempts++;
      int toRead = (int)min((size_t)(contentLen - received), RECV_BUF_SIZE);
      int ret = httpd_req_recv(req, buf, toRead);
      if (ret <= 0) {
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
          // One idle recv_wait_timeout is a slow client. Two in a row (60 s
          // HTTP / 40 s HTTPS of silence) is a half-open socket: give up so
          // finalization releases the file lock, the polling pause and this
          // httpd worker instead of holding them until the socket dies.
          if (++idleTimeouts >= 2 || pace.tooSlow(received)) {
            DEBUG_STORAGEF("[handleFileUpload] Recv timeout after %d attempts", attempts);
            return "Recv timeout";
          }
          continue;
        }
        DEBUG_STORAGEF("[handleFileUpload] Recv error %d", ret);
        return "Recv error";
      }
      idleTimeouts = 0;
      received += ret;
      if (received < contentLen && pace.tooSlow(received)) return "Upload too slow";
      chunkIndex++;
      DEBUG_STORAGEF("[handleFileUpload] Chunk %d: %d bytes (total %d/%d)", (int)chunkIndex, ret, (int)received, (int)contentLen);

      for (int i = 0; i < ret; i++) {
        // Yield every 64 bytes during base64 decoding. delay(0) is
        // vTaskDelay(0): it lets tasks of the same or a higher priority run,
        // not lower ones. The main loop, cmd_exec and the idle task (the task
        // watchdog's feeder) run while this handler blocks in httpd_req_recv
        // or in the filesystem, once per chunk.
        if ((i & 0x3F) == 0) {
          delay(0);
        }

        char c = buf[i];
        if (field != F_CONTENT) {
          // Matching expected literal until '=' consumed
          if (expect && expect[expectPos] != 0) {
            if (c == expect[expectPos]) {
              expectPos++;
              continue;
            }
          }
        }

        if (field == F_PATH) {
          if (c == '&' && urlState == 0) {
            DEBUG_STORAGEF("[handleFileUpload] PATH parsed: %s", logSafeField(path, 128).c_str());
            field = F_BINARY;
            expect = "binary=";
            expectPos = 0;
            continue;
          }
          urlConsume(c);
        } else if (field == F_BINARY) {
          if (c == '=') { continue; }
          if (c == '&') {
            binaryKnown = true;
            DEBUG_STORAGEF("[handleFileUpload] BINARY parsed: %d", (int)isBinary);
            field = F_CONTENT;
            expect = "content=";
            expectPos = 0;
            continue;
          }
          if (c == '1') isBinary = true;
          else if (c == '0') isBinary = false;   // single digit expected
        } else {                                 // F_CONTENT
          if (!binaryKnown) binaryKnown = true;  // fallback
          if (!fileOpen) {
            if (!openFileIfNeeded()) return sdBusy ? "SD card busy" : "Invalid path";
          }
          if (expect && expect[expectPos] != 0) {
            if (c == expect[expectPos]) {
              expectPos++;
              continue;
            }
            // If mismatch, assume content starts immediately after '=' in rare cases
            expect = nullptr;
          }

          if (!isBinary) {
            // URL-decode to bytes and write
            if (c == '&' && urlState == 0) {
              // End of content (unlikely, content is last). Flush and ignore rest
              flushWrite();
            } else {
              // Stream URL decoding for text
              if (urlState == 0 && c == '%') {
                urlState = 1;
              } else if (urlState == 1) {
                hexBuf[0] = c;
                urlState = 2;
              } else if (urlState == 2) {
                hexBuf[1] = c;
                hexBuf[2] = 0;
                putByte((uint8_t)strtol(hexBuf, NULL, 16));
                urlState = 0;
              } else if (c == '+') {
                putByte(' ');
              } else {
                putByte((uint8_t)c);
              }
            }
          } else {
            // URL-decode to base64 chars, then base64-decode to bytes
            char emitB64 = 0;
            bool haveEmit = false;
            if (urlState == 0) {
              if (c == '%') {
                urlState = 1;
              } else if (c == '+') {
                emitB64 = ' ';
                haveEmit = true;
              } else {
                emitB64 = c;
                haveEmit = true;
              }
            } else if (urlState == 1) {
              hexBuf[0] = c;
              urlState = 2;
            } else {  // urlState==2
              hexBuf[1] = c;
              hexBuf[2] = 0;
              emitB64 = (char)strtol(hexBuf, NULL, 16);
              haveEmit = true;
              urlState = 0;
            }
            if (haveEmit) {
              char ch = emitB64;
              if (ch == '=') { b64pad = true; }
              const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
              const char* p = strchr(table, ch);
              if (p || ch == '=') {
                if (ch != '=') {
                  b64val = (b64val << 6) + (p - table);
                  b64valb += 6;
                  if (b64valb >= 0) {
                    putByte((uint8_t)((b64val >> b64valb) & 0xFF));
                    b64valb -= 8;
                  }
                }
              }
            }
          }
        }
      }
      if ((chunkIndex % 8) == 0) {
        flushWrite();
        if (outOfSpace || shortWrite) break;
        delay(0);
      }
    }
    // No destination means the request never reached its content field.
    if (!fileOpen) return "Missing content";
    // Preserve the streaming decoder's handling of a trailing partial '%'.
    flushWrite();
    if (outOfSpace) return "Insufficient storage space";
    if (shortWrite) return "Write failed (short write)";
    return nullptr;
  }();

  if (fileOpen) {
    // Every exit of the receive loop lands here, so the staged file is always
    // closed and finished under one short lock: a failed upload removes only
    // what it wrote, the staged temporary; a complete one promotes the staged
    // copy over the destination.
    FsLockGuard finishLock("handleFileUpload.finish");
    if (uploadError) {
      save.discard(ctx);
    } else if (!save.commit(ctx)) {
      // The previous destination is still in place; only the staged copy went.
      ERROR_STORAGEF("[handleFileUpload] Could not promote %s over %s", save.path().c_str(), path.c_str());
      uploadError = "Could not replace destination";
    } else if (VFS::getStorageType(path) != VFS::SDCARD) {
      // Status polls show the newest internal capacity reading at any age, and
      // the admission check above took one from before this file. Mark it
      // stale so the next reader (the Files page's own stats request,
      // the log writer, or a status poll) takes one fresh reading. No walk
      // here: the Files page already re-reads storage after an upload.
      VFS::invalidateStatsSnapshot(VFS::INTERNAL);
    }
    if (sdHeld) {
      VFS::sdInUseEnd(kUploadSdOwner);
      sdHeld = false;
    }
  }
  uploadOutBuf.reset();
  uploadRecvBuf.reset();

  if (uploadError) {
    DEBUG_STORAGEF("[handleFileUpload] ERROR: %s (wrote %u / free %llu)", uploadError, (unsigned)totalWritten, (unsigned long long)freeLimit);
    char errBuf[128];
    snprintf(errBuf, sizeof(errBuf), "{\"success\":false,\"error\":\"%s\"}", uploadError);
    sendJsonResponse(req, errBuf);
    return ESP_OK;
  }

  DEBUG_STORAGEF("[handleFileUpload] COMPLETE: wrote %d bytes to '%s' (binary=%s), heap delta=%d, dur=%u ms",
                 (int)totalWritten, path.c_str(), isBinary ? "true" : "false", (int)ESP.getFreeHeap() - (int)heapStart, (unsigned)(millis() - tStart));
  INFO_WEBF("[UPLOAD] %s: %d bytes written in %u ms", path.c_str(), (int)totalWritten, (unsigned)(millis() - tStart));

  // Post-save hook: automations.json sanitize — shared with the web write path
  // and the BLE filewrite command (the automations part no-ops unless this is
  // automations.json; the hook also marks the internal storage reading stale).
  runFileWritePostSaveHooks(path);

 #if ENABLE_WEB_MAPS
  // Post-save hook: auto-organize maps uploaded ANYWHERE on the filesystem
  // Detect maps by extension OR magic bytes (HWMP), move to /maps/<base>/<base>.hwmap
  // (stubs return false when ENABLE_MAPS=0)
  {
    bool isMapByExt = path.endsWith(".hwmap");
    bool isMapByMagic = false;
    if (!isMapByExt && !path.endsWith(".json")) {
      isMapByMagic = isMapFileByMagic(path);
    }
    if (isMapByExt || isMapByMagic) {
      String err;
      bool ok = organizeMapFromAnyPath(path, err);
      if (!ok) {
        DEBUG_STORAGEF("[handleFileUpload] Map organize failed for %s: %s", path.c_str(), err.c_str());
      } else {
        DEBUG_STORAGEF("[handleFileUpload] Map organized from %s", path.c_str());
      }
    }
  }

  // Post-save hook: if legacy waypoint JSON uploaded into /maps root, place it into the map folder if possible.
  // Expected legacy name: /maps/waypoints_<mapFileName>.json
  if (path.startsWith("/maps/waypoints_") && path.endsWith(".json")) {
    String fn = path;
    if (fn.startsWith("/maps/")) fn = fn.substring(6);
    if (fn.startsWith("/")) fn = fn.substring(1);
    if (fn.indexOf('/') == -1) {
      String err;
      bool ok = tryOrganizeLegacyWaypointsAtRoot(fn, err);
      if (!ok) {
        DEBUG_STORAGEF("[handleFileUpload] Waypoints organize skipped/failed for %s: %s", fn.c_str(), err.c_str());
      } else {
        DEBUG_STORAGEF("[handleFileUpload] Waypoints organized: %s", fn.c_str());
      }
    }
  }
 #endif

  sendJsonResponse(req, "{\"success\":true}");
  return ESP_OK;
}

#if !ENABLE_WEB_SENSORS
// Stub: sensors not compiled — return 200 so the dashboard doesn't get a red console error
static esp_err_t handleSensorsStatusStub(httpd_req_t* req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, "{\"sensorsDisabled\":true}", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}
#endif

esp_err_t handleDashboard(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  DEBUG_HTTPF("handler enter uri=%s user=%s page=%s", ctx.path.c_str(), ctx.user.c_str(), "dashboard");
  streamPageWithContent(req, "dashboard", ctx.user, streamDashboardContent);
  return ESP_OK;
}

esp_err_t handleSettingsPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  DEBUG_HTTPF("handler enter uri=%s user=%s page=%s", ctx.path.c_str(), ctx.user.c_str(), "settings");
  streamPageWithContent(req, "settings", ctx.user, streamSettingsContent);
  return ESP_OK;
}

// GET/POST: required password change (session must exist; see streamPageWithContent redirect)
esp_err_t handlePasswordChangePage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  if (req->method == HTTP_POST) {
    WebBodyBuffer bodyBuf = webReadRequestBody(req, 4096, "http.pwchg");
    if (!bodyBuf.ok()) {
      const char* problem = "Read error";
      if (bodyBuf.status == WebBodyStatus::Empty || bodyBuf.status == WebBodyStatus::TooLarge) problem = "Invalid request";
      else if (bodyBuf.status == WebBodyStatus::NoMemory) problem = "Out of memory";
      httpd_resp_set_type(req, "text/html");
      streamPasswordChangeInner(req, ctx.user, String(problem));
      streamDebugFlush();
      return ESP_OK;
    }
    String body(bodyBuf.c_str());
    ScopedStringZeroize bodyZeroize(body);  // the copies of the passwords leave no trace in freed heap
    bodyBuf.data.reset();
    String current = urlDecode(extractFormField(body, "currentPassword"));
    ScopedStringZeroize currentZeroize(current);
    String newp = urlDecode(extractFormField(body, "newPassword"));
    ScopedStringZeroize newpZeroize(newp);
    String conf = urlDecode(extractFormField(body, "confirmPassword"));
    ScopedStringZeroize confZeroize(conf);

    // Delegate to the shared userChangePasswordCore() helper (System_User.cpp)
    // so this surface stays in lockstep with the CLI/OLED/BLE path. The helper
    // resolves the user via currentExecUser() and calls revokeUserSessions()
    // to log out every web session of the user, this one included, and every
    // other transport's session.
    //
    // Identity install: ExecIdentityGuard puts ctx (the WEB_AUTH_OR_RETURN-
    // resolved AuthContext for this request) into the calling task's TLS
    // slot. currentExecUser() then returns ctx.user, and currentAuthContext()
    // returns ctx. The revoke ends this browser's session too, so success
    // sends the user to /login, where the stored reason says why. RAII
    // restores any prior identity on return.
    //
    // This still runs on httpd (not the executor): the helper writes its
    // message into this local buffer and reports success as its return
    // value, so nothing here reads the shared debug buffer.
    ExecIdentityGuard identity(ctx);
    char result[USER_CHANGE_PASSWORD_MESSAGE_MAX];
    const bool ok = userChangePasswordCore(current, newp, conf,
                                           result, sizeof(result));

    if (!ok) {
      // Strip "Error: " prefix for display — the page template expects just
      // the human-readable message. Fall back to the full string if the
      // prefix is absent (defensive, shouldn't happen).
      String err = result[0] ? String(commandReplyReason(result)) : String("Unknown error");
      httpd_resp_set_type(req, "text/html");
      streamPasswordChangeInner(req, ctx.user, err);
      streamDebugFlush();
      return ESP_OK;
    }

    // This session was revoked with the rest; log in with the new password.
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", "/login");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_send(req, "", 0);
    return ESP_OK;
  }

  streamPageWithContent(req, "password-change", ctx.user, streamPasswordChangeContent);
  return ESP_OK;
}

// Settings API (GET): return current settings as JSON
// OPTIMIZED: Uses static buffer with snprintf to eliminate String allocations
esp_err_t handleSettingsGet(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // Lock shared JSON response buffer
  JsonBufferGuard jsonGuard("handleSettingsGet");
  if (!jsonGuard.held) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  // Build response using ArduinoJson
  // Size hint: ~3584 for settings + 512 for wrapper
  PSRAM_JSON_DOC(response);

  // Build settings object using unified builder (passwords excluded for security)
  JsonObject settings = response["settings"].to<JsonObject>();
  PSRAM_JSON_DOC(settingsDoc);
  if (!buildSettingsJsonDoc(settingsDoc, true)) {  // exclude passwords from web API
    DEBUG_STORAGEF("[Settings API] Could not snapshot saved WiFi networks");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  settings.set(settingsDoc.as<JsonObject>());
  
  // Add response envelope
  response["success"] = true;
  
  // Add user info
  JsonObject user = response["user"].to<JsonObject>();
  user["username"] = ctx.user;
  // Resolved once: this handler asked isAdminUser(ctx.user) twice, four lines
  // apart, for the same answer — two full roster reads. The web request path
  // does not install a TLS identity, so currentExecIsAdmin()'s memo does not
  // apply here; hoisting is the equivalent fix.
  const bool ctxIsAdmin = isAdminUser(ctx.user);
  user["isAdmin"] = ctxIsAdmin;
  // isGuestUser(who) IS `who.length() > 0 && userAccountRank(who) == kRoleRankGuest`
  // (System_User.cpp), so these two lines called the same function twice for the
  // same user — a second full roster read for an integer already in hand.
  const int ctxRank = userAccountRank(ctx.user);
  const bool ctxIsGuest = (ctx.user.length() > 0 && ctxRank == kRoleRankGuest);
  user["isGuest"] = ctxIsGuest;
  user["roleRank"] = ctxRank;
  // The guest's reduced view (owner, guest privacy 4): no saved Wi-Fi
  // networks, MQTT broker host or user name, or LLM gateway address
  // (WebServer_GuestSettingsView.h).
  if (ctxIsGuest) guestview::reduceSettingsForGuest(settings);
  
  // Add features
  JsonObject features = response["features"].to<JsonObject>();
  features["adminSessions"] = ctxIsAdmin;
  features["userApprovals"] = true;
  features["adminControls"] = true;
  features["sensorConfig"] = true;
  features["bluetooth"] = (bool)(ENABLE_BLUETOOTH);
  features["espnow"] = (bool)(ENABLE_ESPNOW);

  // Serialize to buffer
  size_t len = serializeJson(response, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
  
  if (len == 0 || len >= JSON_RESPONSE_SIZE) {
    // Serialization failed or buffer too small
    DEBUG_STORAGEF("[Settings API] JSON serialization failed or buffer overflow");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  // DEBUG: Log buffer usage
  int usagePct = (len * 100) / JSON_RESPONSE_SIZE;
  DEBUG_MEMORY_BUFFERSF("[JSON_RESP_BUF] Settings JSON: %zu/%u bytes (%d%%)",
                len, (unsigned)JSON_RESPONSE_SIZE, usagePct);

  sendJsonResponse(req, gJsonResponseBuffer, len);
  return ESP_OK;
}

// Settings Schema API (GET): return settings metadata for dynamic UI rendering
esp_err_t handleSettingsSchema(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // Check buffer is allocated
  if (!gJsonResponseBuffer) {
    WARN_WEBF("[handleSettingsSchema] JSON response buffer not allocated");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  // Lock shared JSON response buffer (longer timeout since this may race with settings fetch)
  JsonBufferGuard jsonGuard("handleSettingsSchema");
  if (!jsonGuard.held) {
    WARN_WEBF("[handleSettingsSchema] JSON buffer lock could not be acquired by this task");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  // Build schema from registered settings modules via the shared helper that
  // sendBondSchema (the worker-side bond schema transfer) also calls.
  PSRAM_JSON_DOC(doc);
  buildSettingsSchemaJson(doc);

  DEBUG_HTTPF("[Schema] Serializing schema JSON (%u modules)...", (unsigned)(doc["count"] | 0));

  // Serialize to buffer
  size_t len = serializeJson(doc, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
  
  DEBUG_HTTPF("[Schema] Serialized %zu bytes (buffer size: %u)", len, (unsigned)JSON_RESPONSE_SIZE);
  
  if (len == 0 || len >= JSON_RESPONSE_SIZE) {
    WARN_WEBF("[Schema] Serialization failed or buffer overflow: %zu >= %u", len, (unsigned)JSON_RESPONSE_SIZE);
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  DEBUG_HTTPF("[Schema] Sending schema response (%zu bytes)", len);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  httpd_resp_send(req, gJsonResponseBuffer, len);

  DEBUG_HTTPF("[Schema] Schema response sent successfully");
  return ESP_OK;
}

esp_err_t handleUserSettingsGet(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  DEBUG_HTTPF("[UserSettings] GET enter user=%s ip=%s", ctx.user.c_str(), ctx.ip.c_str());

  JsonBufferGuard jsonGuard("handleUserSettingsGet");
  if (!jsonGuard.held) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  uint32_t userId = 0;
  if (!getUserIdByUsername(ctx.user, userId)) {
    DEBUG_HTTPF("[UserSettings] GET userId not found user=%s", ctx.user.c_str());
    PSRAM_JSON_DOC(response);
    response["success"] = false;
    response["error"] = "user_not_found";
    size_t len = serializeJson(response, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
    sendJsonResponse(req, gJsonResponseBuffer, len);
    return ESP_OK;
  }

  PSRAM_JSON_DOC(settingsDoc);
  if (!loadUserSettings(userId, settingsDoc)) {
    DEBUG_HTTPF("[UserSettings] GET load failed user=%s userId=%u", ctx.user.c_str(), (unsigned)userId);
    PSRAM_JSON_DOC(response);
    response["success"] = false;
    response["error"] = "read_failed";
    size_t len = serializeJson(response, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
    sendJsonResponse(req, gJsonResponseBuffer, len);
    return ESP_OK;
  }

  PSRAM_JSON_DOC(response);
  response["success"] = true;
  response["userId"] = userId;
  response["mustChangePassword"] = (settingsDoc["mustChangePassword"] == true);
  JsonObject settings = response["settings"].to<JsonObject>();
  settings.set(settingsDoc.as<JsonObject>());
  
  // Remove sensitive fields from response (passwords should never be exposed via API)
  settings.remove("password");
  settings.remove("gamepadPassword");
  settings.remove("mustChangePassword");
  // And never a password record under any other key: one left behind by an
  // older image, or a key added later, is dropped by its form
  // "pbkdf2-sha256$..." (hashUserPassword in System_User.h), not by its name.
  {
    static const char kPasswordRecordForm[] = "pbkdf2-sha256$";
    bool removedOne = true;
    while (removedOne) {
      removedOne = false;
      for (JsonObject::iterator it = settings.begin(); it != settings.end(); ++it) {
        const char* text = it->value().as<const char*>();
        if (text && strncmp(text, kPasswordRecordForm, sizeof(kPasswordRecordForm) - 1) == 0) {
          settings.remove(it);
          removedOne = true;
          break;
        }
      }
    }
  }

  {
    const char* theme = settingsDoc["theme"] | "";
    DEBUG_HTTPF("[UserSettings] GET ok user=%s userId=%u theme=%s", ctx.user.c_str(), (unsigned)userId, theme);
  }

  size_t len = serializeJson(response, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  httpd_resp_send(req, gJsonResponseBuffer, len);

  return ESP_OK;
}

esp_err_t handleUserSettingsSet(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  DEBUG_HTTPF("[UserSettings] POST enter user=%s ip=%s content_len=%d", ctx.user.c_str(), ctx.ip.c_str(), (int)req->content_len);

  uint32_t userId = 0;
  if (!getUserIdByUsername(ctx.user, userId)) {
    DEBUG_HTTPF("[UserSettings] POST userId not found user=%s", ctx.user.c_str());
    sendJsonResponse(req, "{\"success\":false, \"error\":\"user_not_found\"}");
    return ESP_OK;
  }

  WebBodyBuffer body = webReadRequestBody(req, 4096, "http.user.settings");
  if (!body.ok()) {
    const char* reply = "{\"success\":false, \"error\":\"recv_failed\"}";
    if (body.status == WebBodyStatus::Empty || body.status == WebBodyStatus::TooLarge) {
      reply = "{\"success\":false, \"error\":\"invalid_content_length\"}";
    } else if (body.status == WebBodyStatus::NoMemory) {
      reply = "{\"success\":false, \"error\":\"oom\"}";
    }
    DEBUG_HTTPF("[UserSettings] POST body not read status=%d content_len=%d user=%s userId=%u",
                (int)body.status, (int)req->content_len, ctx.user.c_str(), (unsigned)userId);
    sendJsonResponse(req, reply);
    return ESP_OK;
  }

  PSRAM_JSON_DOC(patch);
  DeserializationError err = deserializeJson(patch, body.c_str());
  if (err) {
    DEBUG_HTTPF("[UserSettings] POST invalid_json user=%s userId=%u err=%s", ctx.user.c_str(), (unsigned)userId, err.c_str());
    httpd_resp_set_status(req, "400 Bad Request");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"invalid_json\"}");
    return ESP_OK;
  }
  
  // The settings owner accepts preference keys only; credentials and the
  // forced-password-change flag are refused whatever their value.
  if (const char* refused = userSettingsPatchRefusedKey(patch)) {
    DEBUG_HTTPF("[UserSettings] POST refused key=%.40s user=%s userId=%u", refused, ctx.user.c_str(), (unsigned)userId);
    httpd_resp_set_status(req, "400 Bad Request");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"setting_not_allowed\"}");
    return ESP_OK;
  }

  // A theme is one of the three the pages and resolveUserThemePref know.
  {
    JsonVariantConst theme = patch.as<JsonObjectConst>()["theme"];
    const char* value = theme.is<const char*>() ? theme.as<const char*>() : nullptr;
    if (!theme.isUnbound() &&
        !(value && (strcmp(value, "light") == 0 || strcmp(value, "dark") == 0 ||
                    strcmp(value, "system") == 0))) {
      DEBUG_HTTPF("[UserSettings] POST invalid theme user=%s userId=%u", ctx.user.c_str(), (unsigned)userId);
      httpd_resp_set_status(req, "400 Bad Request");
      sendJsonResponse(req, "{\"success\":false, \"error\":\"invalid_theme\"}");
      return ESP_OK;
    }
  }

  {
    const char* theme = patch["theme"] | "";
    if (theme && theme[0]) {
      DEBUG_HTTPF("[UserSettings] POST patch theme=%s user=%s userId=%u", theme, ctx.user.c_str(), (unsigned)userId);
    } else {
      DEBUG_HTTPF("[UserSettings] POST patch keys=%u user=%s userId=%u", (unsigned)patch.as<JsonObject>().size(), ctx.user.c_str(), (unsigned)userId);
    }
  }

  if (!mergeAndSaveUserSettings(userId, patch)) {
    DEBUG_HTTPF("[UserSettings] POST write_failed user=%s userId=%u", ctx.user.c_str(), (unsigned)userId);
    sendJsonResponse(req, "{\"success\":false, \"error\":\"write_failed\"}");
    return ESP_OK;
  }

  DEBUG_HTTPF("[UserSettings] POST ok user=%s userId=%u", ctx.user.c_str(), (unsigned)userId);

  sendJsonResponse(req, "{\"success\":true}");
  return ESP_OK;
}

// Device Registry API (GET): return device registry as JSON (from in-memory connectedDevices[])
esp_err_t handleDeviceRegistryGet(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");

  // Single source of truth — same builder the `devicefile` CLI command uses,
  // so /api/devices and devicefile can never diverge. Byte-compatible schema.
  static char* buf = nullptr;
  static const size_t kBufSize = 4096;
  if (!buf) buf = (char*)ps_alloc(kBufSize, AllocPref::PreferPsram, "api.devices.json");
  if (!buf) { httpd_resp_send(req, "{}", HTTPD_RESP_USE_STRLEN); return ESP_OK; }
  PSRAM_JSON_DOC(doc);
  buildDeviceRegistryJson(doc);
  serializeJson(doc, buf, kBufSize);
  DEBUG_HTTPF("/api/devices len=%u", (unsigned)strlen(buf));
  httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// Build Configuration API (GET): return compile-time feature flags
esp_err_t handleBuildConfig(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600"); // Cache for 1 hour since build config doesn't change

  // Build JSON response with compile-time flags
  char json[512];
  snprintf(json, sizeof(json),
    "{\"camera\":%s,\"microphone\":%s,\"bluetooth\":%s,\"g2glasses\":%s,"
    "\"mqtt\":%s,\"espnow\":%s,\"edgeimpulse\":%s,\"espsr\":%s,"
    "\"automation\":%s,\"gps\":%s,\"imu\":%s,\"thermal\":%s,"
    "\"tof\":%s,\"gamepad\":%s,\"apds\":%s,\"fmradio\":%s,"
    "\"rtc\":%s,\"presence\":%s}",
    ENABLE_CAMERA_SENSOR    ? "true" : "false",
    ENABLE_MICROPHONE? "true" : "false",
    ENABLE_BLUETOOTH        ? "true" : "false",
    ENABLE_G2_GLASSES       ? "true" : "false",
    ENABLE_MQTT             ? "true" : "false",
    ENABLE_ESPNOW           ? "true" : "false",
    ENABLE_EDGE_IMPULSE     ? "true" : "false",
    ENABLE_ESP_SR           ? "true" : "false",
    ENABLE_AUTOMATION       ? "true" : "false",
    ENABLE_GPS_SENSOR       ? "true" : "false",
    ENABLE_IMU_SENSOR       ? "true" : "false",
    ENABLE_THERMAL_SENSOR   ? "true" : "false",
    ENABLE_TOF_SENSOR       ? "true" : "false",
    ENABLE_GAMEPAD_SENSOR   ? "true" : "false",
    ENABLE_APDS_SENSOR      ? "true" : "false",
    ENABLE_FM_RADIO         ? "true" : "false",
    ENABLE_RTC_SENSOR       ? "true" : "false",
    ENABLE_PRESENCE_SENSOR  ? "true" : "false");

  httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

esp_err_t handleSessionsList(httpd_req_t* req) {
  // Admin-only: list all active sessions
  WEB_AUTH_OR_RETURN(req, ctx);
  if (!isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin access required\"}");
    return ESP_OK;
  }
  
  // Build response using ArduinoJson (no String concatenation)
  PSRAM_JSON_DOC(doc);
  doc["success"] = true;
  JsonArray sessions = doc["sessions"].to<JsonArray>();
  
  buildAllSessionsJson(ctx.sid, sessions);
  
  const PsramJsonText response(doc, "web.sessions.json");
  
  sendJsonResponse(req, response.c_str());
  return ESP_OK;
}

// Auth-protected text log endpoint returning mirrored output
esp_err_t handleLogs(httpd_req_t* req) {
  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_HTTPF("[LOGS_DEBUG] Request from %s", ctx.ip.c_str());
  if (!tgRequireAuth(ctx)) {
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) return ESP_OK;
  // The mirror holds every account's commands: administrators only. The
  // route gate (webApiAdminOnly) says the same; this keeps it true however
  // the request-target was spelled.
  if (!isAdminUser(ctx.user)) {
    webSendAdminRequired(req);
    return ESP_OK;
  }
  DEBUG_HTTPF("[LOGS_DEBUG] Auth OK for user '%s'", ctx.user.c_str());
  const TransportSessionEpoch logsSessionEpoch =
      captureTransportSessionEpoch(ctx);
  httpd_resp_set_hdr(
      req, "X-HW1-CLI-Help",
      cliHelpModeOwnedBySession(ctx.transport, logsSessionEpoch)
          ? "active"
          : "inactive");
  httpd_resp_set_type(req, "text/plain");
  if (!gWebMirror.buf) {
    DEBUG_HTTPF("gWebMirror.buf is NULL, initializing...");
    gWebMirror.init(gWebMirrorCap);
    if (!gWebMirror.buf) {
      ERROR_WEBF("Failed to init gWebMirror!");
      httpd_resp_sendstr(req, "[ERROR] Web mirror buffer unavailable");
      return ESP_OK;
    }
  }
  // The page sends ?since=<seq> with the change counter of the text it shows
  // (the X-HW1-Log-Seq header of its last full reply). When the mirror has not
  // changed since, the reply is 204 with no body instead of the whole mirror.
  // The peek reads one aligned word without the lock: a change that lands
  // just after it is caught by the next poll.
  {
    char query[32];
    char sinceText[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "since", sinceText, sizeof(sinceText)) == ESP_OK) {
      const uint32_t since = (uint32_t)strtoul(sinceText, nullptr, 10);
      if (since != 0 && since == gWebMirror.seq) {
        httpd_resp_set_status(req, "204 No Content");
        httpd_resp_send(req, nullptr, 0);
        return ESP_OK;
      }
    }
  }
  // Use zero-copy snapshotTo() to avoid String allocation on every poll (500ms).
  // The response buffer is made once and kept for the next poll: every handler
  // runs on the one httpd task, so it has one user at a time, and
  // httpd_resp_send has copied it out before the handler returns. It is kept
  // only in PSRAM; when PSRAM refuses, the poll borrows a PreferPsram block
  // and frees it, as every poll did before.
  // The kept block remembers its own size, so a later change to gWebMirrorCap
  // can never make a poll write past it.
  static char* sLogsResponseBuf = nullptr;
  static size_t sLogsResponseCap = 0;
  if (!sLogsResponseBuf) {
    sLogsResponseBuf = (char*)ps_alloc(gWebMirrorCap, AllocPref::RequirePsram, "handleLogs.resp");
    sLogsResponseCap = sLogsResponseBuf ? gWebMirrorCap : 0;
  }
  char* responseBuf = sLogsResponseBuf;
  size_t responseCap = sLogsResponseCap;
  if (!responseBuf) {
    responseBuf = (char*)ps_alloc(gWebMirrorCap, AllocPref::PreferPsram, "handleLogs.resp");
    responseCap = gWebMirrorCap;
  }
  if (!responseBuf) {
    ERROR_WEBF("Failed to allocate response buffer for logs");
    httpd_resp_sendstr(req, "[ERROR] Memory allocation failed");
    return ESP_OK;
  }
  uint32_t sentSeq = 0;
  size_t copied = gWebMirror.snapshotTo(responseBuf, responseCap, &sentSeq);
  char seqText[12];
  if (sentSeq != 0) {
    snprintf(seqText, sizeof(seqText), "%lu", (unsigned long)sentSeq);
    httpd_resp_set_hdr(req, "X-HW1-Log-Seq", seqText);
  }
  DEBUG_HTTPF("[LOGS_DEBUG] Sending %zu bytes, seq=%lu", copied, (unsigned long)sentSeq);
  httpd_resp_send(req, responseBuf, copied);
  if (responseBuf != sLogsResponseBuf) free(responseBuf);
  DEBUG_HTTPF("[LOGS_DEBUG] Response sent");
  return ESP_OK;
}

// Sensors status endpoint: the one-shot fetch of the sensor-status snapshot
esp_err_t handleSensorsStatusWithUpdates(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // The session's needsStatusUpdate flag is not touched here: only the event
  // stream settles it, after it delivered the snapshot (webSessionMarkStatusSent).
  httpd_resp_set_type(req, "application/json");
  const char* baseJson = buildSensorStatusJson();

  size_t baseLen = strlen(baseJson);

  DEBUG_HTTPF("/api/sensors/status-updates by %s @ %s: json_len=%zu",
              ctx.user.c_str(), ctx.ip.c_str(), baseLen);
  httpd_resp_send(req, baseJson, baseLen);
  return ESP_OK;
}

// System status endpoint for dashboard one-shot fetch
esp_err_t handleSystemStatus(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  httpd_resp_set_type(req, "application/json");

  // Build system info using ArduinoJson (eliminates String concatenation)
  PSRAM_JSON_DOC(doc);
  buildSystemInfoJson(doc);
  
  // Serialize to static buffer. Must comfortably exceed the full system JSON:
  // base (~900 B) PLUS the connectivity.i2c deviceList (up to MAX_DEVICES=16
  // entries ~50 B each). serializeJson silently TRUNCATES to fit, producing
  // invalid JSON the dashboard can't parse — so keep generous headroom.
  EXT_RAM_BSS_ATTR static char sysJsonBuf[4096];
  // A full buffer holds a cut document with no terminator: answer 500 instead
  // of sending it.
  if (serializeJson(doc, sysJsonBuf, sizeof(sysJsonBuf)) >= sizeof(sysJsonBuf)) {
    WARN_WEBF("System JSON does not fit %u bytes", (unsigned)sizeof(sysJsonBuf));
    sendJsonStatus(req, "500 Internal Server Error", "{\"error\":\"system_json_too_large\"}");
    return ESP_OK;
  }

  httpd_resp_send(req, sysJsonBuf, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// GET /api/events/kinds — vocabulary for notif/automation editors (was CLI
// `events kinds json`). Guests may read it; mutation stays on CLI.
struct EventsKindsHttpSink {
  httpd_req_t* req;
  bool attempted;
};

static bool writeEventsKindsHttpChunk(void* context, const char* data,
                                      size_t length) {
  EventsKindsHttpSink* sink = static_cast<EventsKindsHttpSink*>(context);
  if (!sink || !sink->req || (!data && length != 0)) return false;
  sink->attempted = true;
  return httpd_resp_send_chunk(sink->req, data, length) == ESP_OK;
}

static esp_err_t handleEventsKinds(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // Preflight the immutable production view before the first response-body
  // chunk. HTTP is deliberately not constrained by the command result buffer.
  const size_t expectedBytes = systemEventCatalogJsonSize();
  httpd_resp_set_type(req, "application/json");

  if (expectedBytes == 0) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_send(req, "{\"error\":\"event-kind serialization failed\"}",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  EventsKindsHttpSink sink{req, false};
  size_t written = 0;
  const SystemEventCatalogJsonStatus status = systemEventCatalogWriteJson(
      writeEventsKindsHttpChunk, &sink, &written);
  if (status != SystemEventCatalogJsonStatus::Ok ||
      written != expectedBytes) {
    // An internal validation error can still receive a small 500 response if
    // no body attempt occurred. Once the first chunk is attempted, abort the
    // connection: never append an error object or a success terminator to a
    // partial JSON prefix.
    if (!sink.attempted) {
      httpd_resp_set_status(req, "500 Internal Server Error");
      httpd_resp_send(req, "{\"error\":\"event-kind serialization failed\"}",
                      HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }
    return ESP_FAIL;
  }

  return httpd_resp_send_chunk(req, nullptr, 0);
}

// GET /api/debug/flags — read-only reflection of the generated debug-flag
// taxonomy (System_DebugFlags.h, reached via System_Debug.h). Emits ONE JSON
// array of the whole debug vocabulary: every bit-bearing producer flag first
// (DbgFlagIdx order), then every bitless sub-flag (DbgSubIdx order). Lets the
// Logging-page flag pane and the Settings-page BitmaskField render from the
// single-source table instead of hand-maintained HTML / options strings.
// Admin-gated like the other config/admin surfaces; all mutation stays on the
// CLI (`log start flags=`, the `debug*` commands) — this endpoint only reads.
//
// The header already exposes bit / parentBit / bank / tag / label as parallel
// kDbg* columns keyed by DbgFlagIdx, but NOT the other settings-registry string
// columns (jsonKey / group / cmdIdent). Regenerate just those three here from
// the same DBG_FLAG_LIST / DBG_SUBBOOL_LIST rows so they stay in lockstep with
// the numeric columns. Only string literals are emitted and cmdIdent is
// #stringized at this first macro level — SYM/BANK (which collide with Arduino
// macros like INPUT) are consumed but never emitted or re-pasted here, per the
// X-macro paste rule.
#define DBG_WEB_FLAG_KEY(SYM, bit, BANK, parentBit, tag, settingsField, cmdIdent, group, jsonKey, label)   jsonKey,
#define DBG_WEB_FLAG_GROUP(SYM, bit, BANK, parentBit, tag, settingsField, cmdIdent, group, jsonKey, label) group,
#define DBG_WEB_FLAG_CMD(SYM, bit, BANK, parentBit, tag, settingsField, cmdIdent, group, jsonKey, label)   #cmdIdent,
static const char* const kDbgWebFlagKey[DBG_FLAG_COUNT]   = { DBG_FLAG_LIST(DBG_WEB_FLAG_KEY) };
static const char* const kDbgWebFlagGroup[DBG_FLAG_COUNT] = { DBG_FLAG_LIST(DBG_WEB_FLAG_GROUP) };
static const char* const kDbgWebFlagCmd[DBG_FLAG_COUNT]   = { DBG_FLAG_LIST(DBG_WEB_FLAG_CMD) };
#undef DBG_WEB_FLAG_KEY
#undef DBG_WEB_FLAG_GROUP
#undef DBG_WEB_FLAG_CMD

#define DBG_WEB_SUB_KEY(SYM, subField, settingsField, PARENT_SYM, cmdIdent, group, jsonKey, label)   jsonKey,
#define DBG_WEB_SUB_GROUP(SYM, subField, settingsField, PARENT_SYM, cmdIdent, group, jsonKey, label) group,
#define DBG_WEB_SUB_LABEL(SYM, subField, settingsField, PARENT_SYM, cmdIdent, group, jsonKey, label) label,
#define DBG_WEB_SUB_CMD(SYM, subField, settingsField, PARENT_SYM, cmdIdent, group, jsonKey, label)   #cmdIdent,
static const char* const kDbgWebSubKey[DBG_SUBBOOL_COUNT]   = { DBG_SUBBOOL_LIST(DBG_WEB_SUB_KEY) };
static const char* const kDbgWebSubGroup[DBG_SUBBOOL_COUNT] = { DBG_SUBBOOL_LIST(DBG_WEB_SUB_GROUP) };
static const char* const kDbgWebSubLabel[DBG_SUBBOOL_COUNT] = { DBG_SUBBOOL_LIST(DBG_WEB_SUB_LABEL) };
static const char* const kDbgWebSubCmd[DBG_SUBBOOL_COUNT]   = { DBG_SUBBOOL_LIST(DBG_WEB_SUB_CMD) };
#undef DBG_WEB_SUB_KEY
#undef DBG_WEB_SUB_GROUP
#undef DBG_WEB_SUB_LABEL
#undef DBG_WEB_SUB_CMD

static esp_err_t handleDebugFlags(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  if (!isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"error\":\"Admin access required\"}");
    return ESP_OK;
  }
  httpd_resp_set_type(req, "application/json");
  PSRAM_JSON_DOC(doc);
  JsonArray arr = doc.to<JsonArray>();

  // Bit-bearing producer flags (DbgFlagIdx order). Skip control/tagless rows
  // (the single ALWAYS row, bit 255) — they name no producer and carry no mask,
  // so the flag-checkbox pane never wants them.
  for (int i = 0; i < DBG_FLAG_COUNT; i++) {
    if (kDbgTag[i][0] == '\0') continue;   // control bit — never a producer
    JsonObject o = arr.add<JsonObject>();
    o["key"]       = kDbgWebFlagKey[i];
    o["group"]     = kDbgWebFlagGroup[i];
    o["label"]     = kDbgLabel[i];
    o["cmd"]       = kDbgWebFlagCmd[i];
    o["bit"]       = kDbgBit[i];
    o["bank"]      = kDbgBankLabel[kDbgBank[i]];
    o["parentBit"] = kDbgParentBit[i];     // 255 = root (no parent)
    o["tag"]       = kDbgTag[i];
  }

  // Bitless sub-flags (DbgSubIdx order). No bit/mask of their own; they OR up
  // into their parent's bit, so carry the parent's bit + bank (+ tag) for
  // grouping and a "sub":true marker so mask-checkbox consumers can skip them.
  for (int i = 0; i < DBG_SUBBOOL_COUNT; i++) {
    const int p = kDbgSubParentIdx[i];     // parent flag's DbgFlagIdx
    JsonObject o = arr.add<JsonObject>();
    o["key"]       = kDbgWebSubKey[i];
    o["group"]     = kDbgWebSubGroup[i];
    o["label"]     = kDbgWebSubLabel[i];
    o["cmd"]       = kDbgWebSubCmd[i];
    o["sub"]       = true;
    o["parentBit"] = kDbgBit[p];
    o["bank"]      = kDbgBankLabel[kDbgBank[p]];
    o["tag"]       = kDbgTag[p];
  }

  // Dedicated right-sized PSRAM buffer, off the shared 64 KB schema mutex.
  // 116 producer flags + 40 sub-flags serialize to ~20-23 KB (pathological
  // all-columns-maxed upper bound ~28.5 KB), so 32 KB clears it with headroom;
  // the overflow guard (copied verbatim from handleEventsKinds) is the backstop.
  EXT_RAM_BSS_ATTR static char buf[32768];
  size_t n = serializeJson(doc, buf, sizeof(buf));
  if (n == 0 || n >= sizeof(buf) - 1) {
    httpd_resp_send(req, "{\"error\":\"debug-flag vocabulary outgrew buffer\"}", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  httpd_resp_send(req, buf, n);
  return ESP_OK;
}

// GET /api/logging/status — page-load status formerly fetched via CLI batch.
static esp_err_t handleLoggingStatus(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  httpd_resp_set_type(req, "application/json");

  // Read-only status commands run on the executor as the internal system
  // identity (System_Utils executeInternalStatusCommand), so guests can load
  // the page without /api/cli and the handlers never run on httpd.
  // results[] holds one json reply per slot, and the page decides from the
  // parsed fields only: 0 'time json', 1 'sensorlog status json', 2 the system
  // log status json (the object 'log status json' prints).
  EXT_RAM_BSS_ATTR static char timeBuf[CMD_RESULT_MAX];
  EXT_RAM_BSS_ATTR static char sensorBuf[CMD_RESULT_MAX];
  executeInternalStatusCommand("time json", timeBuf, sizeof(timeBuf));
  executeInternalStatusCommand("sensorlog status json", sensorBuf, sizeof(sensorBuf));

  // `log status` is admin-gated on the CLI. Reuse its read-only formatter so
  // guests/users retain access to this page's status without executing it.
  // PSRAM, not the httpd stack; a reply that does not fit is an error object.
  EXT_RAM_BSS_ATTR static char logBuf[1024];
  formatSystemLogStatusJson(logBuf, sizeof(logBuf));

  PSRAM_JSON_DOC(doc);
  doc["success"] = true;
  JsonArray results = doc["results"].to<JsonArray>();
  results.add(timeBuf);
  results.add(sensorBuf);
  results.add(logBuf);
  // FILE-5: a card is in, so the Log Viewer offers its copy of the log
  // folders (logs move there when flash runs low).
  doc["sd"] = VFS::isSdAvailable();
  // The saved System Logging options, so the Configuration pane opens on
  // them: tags, and the categories the next plain `log start` uses. Admin
  // only, like /api/debug/flags that renders the category grid.
  if (isAdminUser(ctx.user)) {
    char flags[80];
    formatSystemLogFlags(systemLogConfiguredFlags(), flags, sizeof(flags));
    JsonObject systemLog = doc["systemLog"].to<JsonObject>();
    systemLog["tags"] = gSettings.systemLogCategoryTags;
    systemLog["flags"] = flags;  // mutable buffer: ArduinoJson copies it
  }
  String out;
  serializeJson(doc, out);
  httpd_resp_send(req, out.c_str(), out.length());
  return ESP_OK;
}

// The command line as the page may keep it (history, terminal echo,
// localStorage): the audit-redacted line, percent-encoded like
// encodeURIComponent so the header value is plain ASCII with no CR/LF and the
// page reads it back with decodeURIComponent. PSRAM-backed; the caller keeps
// it alive until the response is sent (httpd_resp_set_hdr stores the pointer).
static char* encodeCliDisplayHeader(const String& safeCmd) {
  static const char kHex[] = "0123456789ABCDEF";
  const size_t n = safeCmd.length();
  const char* in = safeCmd.c_str();
  char* out = (char*)ps_alloc(n * 3 + 1, AllocPref::PreferPsram, "http.cli.display");
  if (!out) return nullptr;
  size_t o = 0;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = (unsigned char)in[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' ||
        c == '\'' || c == '(' || c == ')') {
      out[o++] = (char)c;
    } else {
      out[o++] = '%';
      out[o++] = kHex[c >> 4];
      out[o++] = kHex[c & 15];
    }
  }
  out[o] = 0;
  return out;
}

esp_err_t handleCliCommand(httpd_req_t* req) {
  AuthContext ctx = makeWebAuthCtx(req);
  DEBUG_CMD_FLOWF("[web.cli] enter ip=%s content_len=%d", ctx.ip.c_str(), (int)req->content_len);
  if (!tgRequireAuth(ctx)) {
    // Security log: unauthorized CLI attempt
    logAuthAttempt(false, "/api/cli", String(), ctx.ip, "unauthorized");
    return ESP_OK;  // 401 already sent
  }
  if (!webGuestAccessAllowed(req, ctx)) return ESP_OK;

  // Rate limiting: prevent rapid command execution to avoid stack overflow
  static unsigned long lastCmdTime = 0;
  unsigned long now = millis();
  if (now - lastCmdTime < 50) {  // 50ms minimum between commands
    DEBUG_CMD_FLOWF("[web.cli] rate limited: %lums since last command", now - lastCmdTime);
    sendJsonStatus(req, "429 Too Many Requests", "{\"error\":\"Rate limited - commands too frequent\",\"retry_after_ms\":50}");
    return ESP_OK;
  }
  lastCmdTime = now;
  // Read the x-www-form-urlencoded body. The command line itself is bounded
  // by CMD_INPUT_MAX; %-encoding can triple it and the other form fields
  // (validate, capture, interactive) add a few dozen bytes. Anything larger
  // is refused before it is allocated or received.
  static constexpr size_t kCliBodyMax = CMD_INPUT_MAX * 3 + 128;
  String body;
  if (req->content_len > 0) {
    DEBUG_CMD_FLOWF("[web.cli] content_len=%d, starting recv loop", (int)req->content_len);
    WebBodyBuffer bodyBuf = webReadRequestBody(req, kCliBodyMax, "http.cli.exec");
    if (!bodyBuf.ok()) {
      DEBUG_CMD_FLOWF("[web.cli] body read failed status=%d content_len=%d", (int)bodyBuf.status, (int)req->content_len);
      return webSendBodyReadError(req, bodyBuf.status);
    }
    // The form body contains the command verbatim and may therefore contain
    // login/password material.  Log only structural metadata; the decoded
    // command is redacted below once we can parse it as a command line.
    DEBUG_CMD_FLOWF("[web.cli] received=%d bytes", (int)bodyBuf.len);
    body = String(bodyBuf.c_str());
    DEBUG_CMD_FLOWF("[web.cli] body.length()=%d after String conversion", body.length());
  }
  String cmdEncoded = extractFormField(body, "cmd");
  DEBUG_CMD_FLOWF("[web.cli] cmdEncoded.length()=%d after extractFormField", cmdEncoded.length());
  String cmd = urlDecode(cmdEncoded);
  const String safeCmd = redactCmdForAudit(cmd);
  // Sent as X-Cmd-Display on every reply below, so the page keeps only the
  // redacted line (passwords, PSKs, tokens masked) in its history and
  // localStorage. Lives until this handler returns, past httpd_resp_send.
  std::unique_ptr<char, void (*)(void*)> cmdDisplay(encodeCliDisplayHeader(safeCmd), free);
  DEBUG_CMD_FLOWF("[web.cli] cmd.length()=%d after urlDecode", cmd.length());
  String validateStr = extractFormField(body, "validate");
  bool doValidate = (validateStr == "1" || validateStr == "true");
  String captureStr = extractFormField(body, "capture");
  bool doCapture = (captureStr == "1");
  String interactiveStr = extractFormField(body, "interactive");
  const bool doInteractive =
      (interactiveStr == "1" || interactiveStr == "true") && !doValidate;
  DEBUG_CMD_FLOWF("[web.cli] authed user=%s cmd_len=%d validate=%d capture=%d interactive=%d", ctx.user.c_str(), cmd.length(), doValidate ? 1 : 0, doCapture ? 1 : 0, doInteractive ? 1 : 0);
  DEBUG_CMD_FLOWF("[web.cli] cmd_first_80='%.80s'", safeCmd.c_str());

  // Record the command in the unified feed (skip if validation-only), then execute centrally
  if (!doValidate) {
    appendCommandToFeed("web", safeCmd, ctx.user, ctx.ip);
  }

  DEBUG_CMD_FLOWF("[web.cli] build ctx user=%s", ctx.user.c_str());

  // Prepare the web context, then bind this request's session and interaction.
  Command uc;
  uc.line = cmd;
  DEBUG_CMD_FLOWF("[web.cli] uc.line.length()=%d after assignment", uc.line.length());
  uc.ctx = makeWebCommandContext(req, ctx);
  uc.ctx.transportSessionEpoch = captureTransportSessionEpoch(ctx);
  // /api/cli is also used by background page controls. Treat it as a machine
  // request unless the human CLI explicitly opts in. Capture controls reply
  // delivery only; it does not by itself imply either interaction or machine
  // traffic. Validation is always side-effect-free and mode-independent.
  if (!doInteractive || doValidate) {
    uc.ctx.behaviorFlags |= COMMAND_CONTEXT_MODE_INDEPENDENT;
  }
  uc.ctx.validateOnly = doValidate;
  uc.ctx.captureOutput = doCapture;

  String out;
  bool ok = submitAndExecuteSync(uc, out);

  // The command result belongs to the exact cookie-session generation that
  // submitted it. A concurrent logout/revoke/re-login may let an already
  // admitted handler finish, but it must not release that result to the stale
  // HTTP request or shared web mirror.
  bool webSessionStillLive =
      !ctx.sid.length() ||
      transportSessionEpochIsLive(SOURCE_WEB,
                                  uc.ctx.transportSessionEpoch);
  if (!webSessionStillLive) {
    ok = false;
    out = "Error: web session changed before command result delivery.";
  }

  // Redact sensitive data from output (passwords, session IDs)
  // This applies to CLI history, logs, and all broadcast sinks
  String redactedOut = redactWebCommandResult(out);

  DEBUG_CMD_FLOWF("[web.cli] executed ok=%d out_len=%d", ok ? 1 : 0, out.length());
  DEBUG_CLIF("Command result: %s", redactedOut.c_str());
  webSessionStillLive =
      webSessionStillLive &&
      (!ctx.sid.length() ||
       transportSessionEpochIsLive(SOURCE_WEB,
                                   uc.ctx.transportSessionEpoch));
  const bool ownsInteractiveResult =
      webSessionStillLive && cliModeOwnedBySession(
          ctx.transport, uc.ctx.transportSessionEpoch);
  if (webSessionStillLive && !doValidate && !ownsInteractiveResult) {
    // Route output to configured sinks (web + log). HTTP response is sent below.
    DEBUG_CMD_FLOWF("[web.cli] routing output len=%d", redactedOut.length());
    broadcastOutput(webSharedCommandResult(redactedOut, ctx), uc.ctx);
  }

  // Guard: if the command killed the HTTP server (e.g. closewifi), req is
  // now a dangling pointer — skip the response to avoid a crash.
  if (server == NULL) {
    DEBUG_CMD_FLOWF("[web.cli] server destroyed by command, skipping response");
    return ESP_OK;
  }

  const String directOut = redactWebCommandResult(
      out, webSessionStillLive && ctx.sid.length() != 0);

  // Response admission is a separate boundary from shared-mirror admission.
  // If revocation won since the earlier check, return only a fixed error body.
  if (ctx.sid.length() &&
      !transportSessionEpochIsLive(SOURCE_WEB,
                                   uc.ctx.transportSessionEpoch)) {
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "text/plain");
    if (cmdDisplay) httpd_resp_set_hdr(req, "X-Cmd-Display", cmdDisplay.get());
    httpd_resp_sendstr(req, "Error: web session changed.");
    return ESP_OK;
  }

  // Set HTTP status based on command result so API consumers can distinguish
  // success from permission/input errors without parsing the body.
  httpd_resp_set_hdr(
      req, "X-HW1-CLI-Help",
      cliHelpModeOwnedBySession(ctx.transport,
                                uc.ctx.transportSessionEpoch)
          ? "active"
          : "inactive");
  if (cmdDisplay) httpd_resp_set_hdr(req, "X-Cmd-Display", cmdDisplay.get());
  httpd_resp_set_type(req, "text/plain");
  if (!webSessionStillLive) {
    httpd_resp_set_status(req, "401 Unauthorized");
  } else if (!ok && (commandReplyIsAdminRefusal(redactedOut.c_str()) ||
                     commandReplyIsGuestRefusal(redactedOut.c_str()))) {
    // A role refusal is a 403, which the page helpers show as the refusal
    // popup (hw._cliRefusal in WebServer_Utils.cpp).
    httpd_resp_set_status(req, "403 Forbidden");
  } else if (!ok) {
    httpd_resp_set_status(req, "400 Bad Request");
  }
  httpd_resp_send(req, directOut.c_str(), HTTPD_RESP_USE_STRLEN);
  DEBUG_CMD_FLOWF("[web.cli] exit");
  return ESP_OK;
}

esp_err_t handleCliPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // Guests are view-only — the free CLI page is not part of that surface.
  if (isGuestUser(ctx.user)) {
    streamBeginHtml(req, "Command Line", false, ctx.user, "cli");
    httpd_resp_send_chunk(req,
      "<div class='card'><div class='panel' style='padding:1.5rem'>"
      "<h2 style='margin-top:0'>View only</h2>"
      "<p>Guest accounts cannot use the command line. "
      "Ask an administrator if you need a full user account.</p>"
      "<a class='btn' href='/dashboard'>Back to Dashboard</a>"
      "</div></div>",
      HTTPD_RESP_USE_STRLEN);
    streamEndHtml(req);
    return ESP_OK;
  }

  DEBUG_HTTPF("handler enter uri=%s user=%s page=%s", ctx.path.c_str(), ctx.user.c_str(), "cli");
  streamPageWithContent(req, "cli", ctx.user, streamCliContent);
  return ESP_OK;
}

#if ENABLE_AUTOMATION
// Automations page handler (authenticated for all users)
esp_err_t handleAutomationsPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  DEBUG_HTTPF("handler enter uri=%s user=%s page=%s", ctx.path.c_str(), ctx.user.c_str(), "automations");
  streamPageWithContent(req, "automations", ctx.user, streamAutomationsContent);
  return ESP_OK;
}

// The text for a failed automations.json read. A file from newer firmware
// (refused by readAutomationsJson) names its format; nothing in it is listed
// or exported, and it is left unchanged.
static void automationsWebReadError(char* out, size_t outSize, uint32_t newerVersion) {
  if (newerVersion) {
    snprintf(out, outSize,
             "automations.json is format %lu, newer than this firmware reads (%lu). "
             "Not loaded and left unchanged; update the firmware to use it.",
             (unsigned long)newerVersion, (unsigned long)kAutomationsFileVersion);
  } else {
    snprintf(out, outSize, "Failed to read automations.json");
  }
}

// GET /api/automations: automations.json plus `systemEnabled`, whether the
// scheduler runs now (folded in so the page no longer needs CLI
// `automation system status` on load).
esp_err_t handleAutomationsGet(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  httpd_resp_set_type(req, "application/json");
  String body;
  uint32_t newerVersion = 0;
  if (!readAutomationsJson(body, &newerVersion)) {
    char error[192];
    automationsWebReadError(error, sizeof(error), newerVersion);
    char reply[320];
    if (newerVersion) {
      snprintf(reply, sizeof(reply),
               "{\"success\":false,\"systemEnabled\":%s,\"formatVersion\":%lu,\"supported\":%lu,"
               "\"error\":\"%s\"}",
               automationSchedulerRunning() ? "true" : "false", (unsigned long)newerVersion,
               (unsigned long)kAutomationsFileVersion, error);
    } else {
      snprintf(reply, sizeof(reply), "{\"success\":false,\"systemEnabled\":false,\"error\":\"%s\"}",
               error);
    }
    httpd_resp_send(req, reply, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  // Sanitize duplicate IDs if any and persist back
  if (sanitizeAutomationsJson(body)) {
    writeAutomationsJsonAtomic(body);  // best-effort writeback
  }

  const String safeBody = redactAutomationsJsonForResponse(body);
  if (!safeBody.length()) {
    httpd_resp_send(req,
      "{\"success\":false,\"systemEnabled\":false,\"error\":\"Malformed automations.json\"}",
      HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  PSRAM_JSON_DOC(doc);
  DeserializationError err = deserializeJson(doc, safeBody);
  if (err) return sendJsonResponse(req, "{\"success\":false,\"error\":\"Automation response encoding failed\"}");
  doc["systemEnabled"] = automationSchedulerRunning();  // the scheduler runs now
  String out;
  serializeJson(doc, out);
  httpd_resp_send(req, out.c_str(), out.length());
  return ESP_OK;
}
#endif

esp_err_t handleFilesPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  streamPageWithContent(req, "files", ctx.user, streamFilesContent);
  return ESP_OK;
}

esp_err_t handleLoggingPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  streamPageWithContent(req, "logging", ctx.user, streamLoggingContent);
  return ESP_OK;
}

// ============================================================================
// Simple Handlers (Batch 1 - migrated from .ino)
// ============================================================================

// Root handler: redirect to dashboard
esp_err_t handleRoot(httpd_req_t* req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/dashboard");
  httpd_resp_send(req, "", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// Simple unauthenticated health check (CORS-enabled for migration tool)
esp_err_t handlePing(httpd_req_t* req) {
  // CORS headers for migration tool access
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type, Authorization");

  httpd_resp_set_type(req, "application/json");

  // No device fingerprint (it is what a backup claims to prove "this device")
  // and no MAC: any page on the network can read this reply.
  char json[512];
#if ENABLE_MIGRATION_TOOL
  const char* pendingConfirm = migrationRestoreAwaitingConfirm() ? "true" : "false";
#else
  const char* pendingConfirm = "false";
#endif
#if ENABLE_HTTPS
  snprintf(json, sizeof(json),
    "{\"ok\":true,\"hostname\":\"%s\",\"firmwareVersion\":\"%s\",\"acceptingRestore\":%s,\"pendingConfirm\":%s,\"https\":%s}",
    netHostname(),
    SelfDevice::firmwareVersion(),
    gAcceptingRestore ? "true" : "false",
    pendingConfirm,
    gSettings.httpsEnabled ? "true" : "false");
#else
  snprintf(json, sizeof(json),
    "{\"ok\":true,\"hostname\":\"%s\",\"firmwareVersion\":\"%s\",\"acceptingRestore\":%s,\"pendingConfirm\":%s}",
    netHostname(),
    SelfDevice::firmwareVersion(),
    gAcceptingRestore ? "true" : "false",
    pendingConfirm);
#endif
  httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// Logout: clear session and redirect to login
esp_err_t handleLogout(httpd_req_t* req) {
  clearSession(req, "You have been logged out successfully.");
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/login");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, "Logged out", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// ============================================================================
// Auth Handlers (Batch 2 - migrated from .ino)
// ============================================================================

// Full-page Login: GET shows form, POST validates and sets cookie session
// A browser sends Origin on every form POST. A page on another site that
// submits a sign-in (login CSRF, or spending this client's lockout budget with
// wrong passwords) carries its own origin, or "null" from a sandbox. The UI is
// reached directly, so the Origin must name the Host the request went to. No
// Origin at all (curl, scripts) is allowed.
static bool webCredentialPostOriginAllowed(httpd_req_t* req) {
  const size_t originLen = httpd_req_get_hdr_value_len(req, "Origin");
  if (originLen == 0) return true;
  char origin[160];
  char host[128];
  if (originLen >= sizeof(origin) ||
      httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
      httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
    return false;
  }
  const char* originHost = nullptr;
  if (strncasecmp(origin, "http://", 7) == 0) originHost = origin + 7;
  else if (strncasecmp(origin, "https://", 8) == 0) originHost = origin + 8;
  return originHost && strcasecmp(originHost, host) == 0;  // "null" has no scheme
}

static esp_err_t webSendCrossSiteRefused(httpd_req_t* req) {
  httpd_resp_set_status(req, "403 Forbidden");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, "403 Forbidden: cross-site sign-in refused", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

esp_err_t handleLogin(httpd_req_t* req) {
  // Permanent IP ban — return 403 before rendering any page
  {
    char banIpBuf[64];
    getClientIp(req, banIpBuf, sizeof(banIpBuf));
    if (isIpBanned(banIpBuf)) {
      DEBUG_AUTHF("[login] banned IP %s blocked", banIpBuf);
      httpd_resp_set_status(req, "403 Forbidden");
      httpd_resp_set_type(req, "text/plain");
      httpd_resp_send(req, "403 Forbidden", HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }
  }

  if (req->method == HTTP_GET) {
    // If already authed, redirect directly to dashboard
    String u;
    if (isAuthed(req, u)) {
      // Redirect to dashboard; streamPageWithContent will enforce password-change if needed
      httpd_resp_set_status(req, "303 See Other");
      httpd_resp_set_hdr(req, "Location", "/dashboard");
      httpd_resp_send(req, "", 0);
      return ESP_OK;
    }
    // Render login form
    httpd_resp_set_type(req, "text/html");
    streamBeginHtml(req, "Sign In", /*isPublic=*/true, "", "login");
    String logoutReason = "";
    String clientIp;
    getClientIp(req, clientIp);
    if (clientIp.length() > 0) {
      logoutReason = getLogoutReason(clientIp);
    }
    streamLoginInner(req, "", "", logoutReason);
    streamEndHtml(req);
    return ESP_OK;
  }
  // POST — cap body so a giant payload cannot pin PSRAM / stall the HTTP task.
  if (req->content_len == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No body");
    return ESP_FAIL;
  }
  // Before the body is read and before any attempt counts toward the lockout.
  if (!webCredentialPostOriginAllowed(req)) return webSendCrossSiteRefused(req);
  WebBodyBuffer bodyBuf = webReadRequestBody(req, 2048, "http.login");
  if (!bodyBuf.ok()) {
    webSendBodyReadError(req, bodyBuf.status);
    return ESP_FAIL;
  }
  String body(bodyBuf.c_str());
  ScopedStringZeroize bodyZeroize(body);  // the password copies leave no trace in freed heap
  String u = urlDecode(extractFormField(body, "username"));
  String p = urlDecode(extractFormField(body, "password"));
  ScopedStringZeroize passwordZeroize(p);
  u.trim();
  // Echo-safe copy for the form; auth still uses the full submitted username
  // so pre-allowlist accounts are not locked out. Register intake is capped
  // separately at kPublicUsernameMaxLen / kPublicPasswordMaxLen.
  String uEcho = (u.length() > kPublicUsernameMaxLen) ? String() : u;
  BROADCAST_PRINTF("[login] POST attempt: username='%s', password_len=%u",
                   LogSafeText(u).c_str(), (unsigned)p.length());

  // --- Brute-force lockout check ---
  String ip;
  getClientIp(req, ip);
  {
    unsigned long remainingMs = 0;
    if (!credentialAttemptAllowed(SOURCE_WEB, ip.c_str(), &remainingMs)) {
      unsigned long remainingSec = (remainingMs + 999UL) / 1000UL;  // round up
      char lockMsg[80];
      snprintf(lockMsg, sizeof(lockMsg),
               "Too many failed attempts. Try again in %lu second%s.",
               remainingSec, remainingSec == 1 ? "" : "s");
      recordLockedOutAttempt(SOURCE_WEB, ip.c_str(), u, ip);
      httpd_resp_set_type(req, "text/html");
      streamBeginHtml(req, "Sign In", /*isPublic=*/true, "", "login");
      String logoutReason = getLogoutReason(ip);
      streamLoginInner(req, uEcho, lockMsg, logoutReason);
      streamEndHtml(req);
      return ESP_OK;
    }
  }

  bool validUser = isValidUser(u, p);
  broadcastOutput(validUser ? "[login] isValidUser result: true" : "[login] isValidUser result: false");

  if (u.length() == 0 || p.length() == 0 || !validUser) {
    // Every refused submission counts toward the lock, a blank user name or
    // password included: each one also writes an audit line.
    credentialAttemptRecord(SOURCE_WEB, ip.c_str(), u.c_str(), false);
    if (u.length() > 0 && p.length() > 0) {
      // Audit log: failed login attempt (password redacted by redactCmdForAudit)
      AuthContext auditCtx;
      auditCtx.transport = SOURCE_WEB;
      auditCtx.user = u;
      auditCtx.ip = ip;
      auditCtx.path = "/login";
      String fakeCmd = "login " + u + " ****";
      logCommandExecution(auditCtx, fakeCmd.c_str(), false, "Invalid credentials");
    }
    recordLoginAttempt(SOURCE_WEB, u, ip, false, "Invalid credentials");
    // Web previously skipped login events entirely — every failure posts,
    // the renderer applies the toast cooldown downstream.
    systemEventPost(SYSEVT_LOGIN_FAIL, u.c_str(), "web");

    // Show login form with error — include remaining attempts before first lockout
    const uint8_t failCount = credentialAttemptFailures(SOURCE_WEB, ip.c_str());
    String errorMsg = "Invalid username or password";
    if (failCount > 0) {
      int attemptsUntilLock = LOGIN_LOCKOUT_TIER1_COUNT - (int)failCount;
      if (attemptsUntilLock > 0 && attemptsUntilLock <= 2) {
        char warnBuf[80];
        snprintf(warnBuf, sizeof(warnBuf),
                 "Invalid username or password. %d attempt%s remaining before lockout.",
                 attemptsUntilLock, attemptsUntilLock == 1 ? "" : "s");
        errorMsg = warnBuf;
      }
    }

    httpd_resp_set_type(req, "text/html");
    streamBeginHtml(req, "Sign In", /*isPublic=*/true, "", "login");
    String logoutReason = getLogoutReason(ip);
    streamLoginInner(req, uEcho, errorMsg, logoutReason);
    streamEndHtml(req);
    return ESP_OK;
  }
  // Success -> create session immediately and set cookie in this response
  BROADCAST_PRINTF("[login] Login successful for user: %s", LogSafeText(u).c_str());

  // Clear this account's brute-force record and any logout reason for this IP
  credentialAttemptRecord(SOURCE_WEB, ip.c_str(), u.c_str(), true);
  recordLoginAttempt(SOURCE_WEB, u, ip, true, "Login successful");
  systemEventPost(SYSEVT_LOGIN_OK, u.c_str(), "web");

  // Audit log: successful login (password redacted)
  {
    AuthContext auditCtx;
    auditCtx.transport = SOURCE_WEB;
    auditCtx.user = u;
    auditCtx.ip = ip;
    auditCtx.path = "/login";
    String fakeCmd = "login " + u + " ****";
    logCommandExecution(auditCtx, fakeCmd.c_str(), true, "Login successful");
  }
  clearLogoutReason(ip);

  // Determine redirect destination BEFORE setting session cookie,
  // so no work happens between setSession and httpd_resp_send
  const char* redirectTo = userMustChangePassword(u) ? "/account/password-change" : "/dashboard";

  // Create session (sets Set-Cookie header via static buffer)
  setSession(req, u);

  // 303 redirect — browser saves cookie then follows Location
  httpd_resp_set_status(req, "303 See Other");
  httpd_resp_set_hdr(req, "Location", redirectTo);
  httpd_resp_send(req, "", 0);
  BROADCAST_PRINTF("[login] Login successful for user: %s -> %s", u.c_str(), redirectTo);
  return ESP_OK;
}

// Auth required handler - redirects to login or returns JSON for API/AJAX
esp_err_t sendAuthRequiredResponse(httpd_req_t* req) {
  // API endpoints: return JSON 401.
  // httpd_req_t::uri is a fixed-size char array and never NULL (see isAuthed).
  if (strncmp(req->uri, "/api/", 5) == 0) {
    httpd_resp_set_status(req, "401 Unauthorized");
    sendJsonResponse(req, "{\"error\":\"auth_required\", \"message\":\"Authentication required\"}");
    return ESP_OK;
  }

  // AJAX/fetch requests: return JSON 401
  char acceptBuf[128] = {0};
  if (httpd_req_get_hdr_value_str(req, "Accept", acceptBuf, sizeof(acceptBuf)) == ESP_OK) {
    String accept = String(acceptBuf);
    accept.toLowerCase();
    if (accept.indexOf("application/json") >= 0) {
      httpd_resp_set_status(req, "401 Unauthorized");
      sendJsonResponse(req, "{\"error\":\"auth_required\", \"reload\":true}");
      return ESP_OK;
    }
  }

  // HTML pages: simple redirect to /login (no heavy chunked 401 page)
  // Store logout reason so the login page can display it
  httpd_resp_set_status(req, "303 See Other");
  httpd_resp_set_hdr(req, "Location", "/login");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
  httpd_resp_send(req, "", 0);
  return ESP_OK;
}

// Registration page (guest)
esp_err_t handleRegisterPage(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  streamBeginHtml(req, "Request Account", /*isPublic=*/true, "", "register");
  httpd_resp_send_chunk(req, "<div class='card'>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, R"REGISTER(
<div class='panel container-narrow space-top-md'>
  <div class='text-center space-bottom-sm'>
    <h2>Request Account</h2>
    <p class='text-muted' style='margin:0'>Submit your credentials for admin approval</p>
  </div>
  <form method='POST' action='/register/submit'>
    <div class='form-field'>
      <label for='username'>Username</label>
      <input type='text' id='username' name='username' class='form-input' required autofocus maxlength='64' pattern='[A-Za-z0-9._-]{1,64}' title='Letters, numbers, ".", "_" or "-" (max 64)' autocomplete='username'>
    </div>
    <div class='form-field'>
      <label for='password'>Password</label>
      <input type='password' id='password' name='password' class='form-input' required minlength='6' maxlength='64' autocomplete='new-password'>
    </div>
    <div class='form-field'>
      <label for='confirm_password'>Confirm Password</label>
      <input type='password' id='confirm_password' name='confirm_password' class='form-input' required minlength='6' maxlength='64' autocomplete='new-password'>
    </div>
    <div class='btn-row space-top-md'>
      <button class='btn btn-primary' type='submit'>Submit Request</button>
      <a class='btn btn-secondary' href='/login'>Back to Sign In</a>
    </div>
  </form>
</div>
)REGISTER",
                        HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "</div>", HTTPD_RESP_USE_STRLEN);
  streamEndHtml(req);
  return ESP_OK;
}

// Fixed register failure page — never splice command output / usernames into HTML.
static esp_err_t sendRegisterFailPage(httpd_req_t* req, const char* message) {
  httpd_resp_set_type(req, "text/html");
  streamBeginHtml(req, "Registration Failed", /*isPublic=*/true, "", "register");
  httpd_resp_send_chunk(req, "<div class='card'>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, R"REGERR(
<div class='panel container-narrow text-center pad-xl'>
  <h2 style='color:#dc3545'>Registration Failed</h2>
  <div class='form-error' style='background:#f8d7da;border:1px solid #f5c6cb;color:#721c24;padding:1rem;border-radius:8px;margin:1rem 0'>
    <p style='margin:0'>)REGERR",
                        HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, message, HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, R"REGERR2(</p>
  </div>
  <div class='btn-row' style='justify-content:center'>
    <a class='btn' href='/register'>Try Again</a>
  </div>
</div>
)REGERR2",
                        HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "</div>", HTTPD_RESP_USE_STRLEN);
  streamEndHtml(req);
  return ESP_OK;
}

// Registration submit: validates the form and files the request with the
// account owner (submitAccountRequest); no command line is built.
esp_err_t handleRegisterSubmit(httpd_req_t* req) {
  if (!webCredentialPostOriginAllowed(req)) return webSendCrossSiteRefused(req);
  String ip;
  getClientIp(req, ip);
  {
    char banIpBuf[64];
    getClientIp(req, banIpBuf, sizeof(banIpBuf));
    if (isIpBanned(banIpBuf)) {
      httpd_resp_set_status(req, "403 Forbidden");
      httpd_resp_set_type(req, "text/plain");
      httpd_resp_send(req, "403 Forbidden", HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }
  }
  {
    unsigned long remainingMs = 0;
    if (isLoginLocked(ip.c_str(), &remainingMs)) {
      unsigned long remainingSec = (remainingMs + 999UL) / 1000UL;
      char lockMsg[96];
      snprintf(lockMsg, sizeof(lockMsg),
               "Too many attempts. Try again in %lu second%s.",
               remainingSec, remainingSec == 1 ? "" : "s");
      return sendRegisterFailPage(req, lockMsg);
    }
  }

  String body;
  ScopedStringZeroize bodyZeroize(body);  // the password copies leave no trace in freed heap
  {
    WebBodyBuffer bodyBuf = webReadRequestBody(req, 2048, "http.reg.post");
    if (!bodyBuf.ok()) {
      recordFailedLogin(ip.c_str());
      if (bodyBuf.status == WebBodyStatus::Empty) return sendRegisterFailPage(req, "All fields are required.");
      if (bodyBuf.status == WebBodyStatus::NoMemory) return sendRegisterFailPage(req, "Unable to process request.");
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          bodyBuf.status == WebBodyStatus::TooLarge ? "Body too large" : "Request body incomplete");
      return ESP_FAIL;
    }
    body = String(bodyBuf.c_str());
  }

  String username = urlDecode(extractFormField(body, "username"));
  String password = urlDecode(extractFormField(body, "password"));
  ScopedStringZeroize passwordZeroize(password);
  String confirmPassword = urlDecode(extractFormField(body, "confirm_password"));
  ScopedStringZeroize confirmZeroize(confirmPassword);
  username.trim();

  if (username.length() == 0 || password.length() == 0 || confirmPassword.length() == 0) {
    recordFailedLogin(ip.c_str());
    return sendRegisterFailPage(req, "All fields are required.");
  }
  if (password != confirmPassword) {
    recordFailedLogin(ip.c_str());
    return sendRegisterFailPage(req, "Passwords do not match. Please try again.");
  }
  if (!isValidPublicUsername(username, nullptr)) {
    recordFailedLogin(ip.c_str());
    return sendRegisterFailPage(req, "Invalid username. Use 1–64 letters, numbers, '.', '_' or '-'.");
  }
  if (!isValidPublicPassword(password, nullptr)) {
    recordFailedLogin(ip.c_str());
    return sendRegisterFailPage(
        req, (password.length() < kPublicPasswordMinLen)
                 ? "Password must be at least 6 characters."
                 : "Password is too long (max 64 characters).");
  }

  // The account owner takes the decoded password as typed. Field failures
  // retain the web login-audit behavior; hash attempts have their own caller
  // and device-wide limiter. Duplicates, a full queue and storage faults are
  // refused by the preflight without consuming a hash attempt.
  unsigned long retryMs = 0;
  const AccountRequestResult result = submitAccountRequest(username, password, ip.c_str(), &retryMs);
  if (result != AccountRequestResult::Submitted) {
    const char* msg = "Unable to submit request. Please try again later.";
    char retryMsg[96];
    switch (result) {
      case AccountRequestResult::InvalidUsername:
      case AccountRequestResult::PasswordTooShort:
      case AccountRequestResult::PasswordTooLong:
        recordFailedLogin(ip.c_str());
        msg = "Invalid username or password.";
        break;
      case AccountRequestResult::AlreadyExists:
        msg = "That username already has an account.";
        break;
      case AccountRequestResult::AlreadyPending:
        msg = "That username is already pending approval.";
        break;
      case AccountRequestResult::QueueFull:
        msg = "Too many pending requests. Please try again later.";
        break;
      case AccountRequestResult::RateLimited:
        snprintf(retryMsg, sizeof(retryMsg),
                 "Too many account requests. Try again in %lu seconds.",
                 (retryMs + 999UL) / 1000UL);
        msg = retryMsg;
        break;
      default:
        break;
    }
    return sendRegisterFailPage(req, msg);
  }

  httpd_resp_set_type(req, "text/html");
  streamBeginHtml(req, "Request Submitted", /*isPublic=*/true, "", "register");
  httpd_resp_send_chunk(req, "<div class='card'>", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, R"REGSUCCESS(
<div class='panel container-narrow text-center pad-xl'>
  <h2 style='color:#28a745'>Request Submitted</h2>
  <div style='background:#d4edda;border:1px solid #c3e6cb;border-radius:8px;padding:1.5rem;margin:1rem 0'>
    <p style='color:#155724;margin-bottom:1rem;font-weight:500'>Your account request has been submitted successfully!</p>
    <p style='color:#155724;font-size:0.9rem;margin:0'>An administrator will review your request and approve access to the system.</p>
  </div>
  <div class='btn-row' style='justify-content:center'>
    <a class='btn btn-primary' href='/login'>Return to Sign In</a>
  </div>
</div>
)REGSUCCESS",
                        HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "</div>", HTTPD_RESP_USE_STRLEN);
  streamEndHtml(req);
  return ESP_OK;
}

// ============================================================================
// File Handlers (Batch 3 - migrated from .ino)
// ============================================================================

esp_err_t handleFilesList(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  // Check if filesystem is ready
  if (!filesystemReady) {
    broadcastOutput("[files] ERROR: Filesystem not ready");
    String json = "{\"success\":false,\"error\":\"Filesystem not initialized\"}";
    sendJsonResponse(req, json.c_str());
    return ESP_OK;
  }

  // Get path parameter
  char pathParam[256];
  String dirPath = "/";
  if (httpd_req_get_url_query_str(req, pathParam, sizeof(pathParam)) == ESP_OK) {
    char pathValue[256];
    if (httpd_query_key_value(pathParam, "path", pathValue, sizeof(pathValue)) == ESP_OK) {
      // Use the shared decoder so recursive backup can traverse every legal
      // filename, including punctuation and UTF-8 percent sequences.
      dirPath = urlDecode(String(pathValue));
      DEBUG_HTTPF("[files] Listing directory: %s", logSafeField(dirPath, 128).c_str());
    }
  }
  if (isAdminOnlyPath(dirPath) && !isAdminUser(ctx.user)) {
    httpd_resp_set_status(req, "403 Forbidden");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin required\"}");
    return ESP_OK;
  }

  // Shared with the `files json` CLI/BLE command — single source of truth for the
  // {success,dirPerms,files[]} envelope so web and app never drift. dirPerms
  // reflects what THIS user can do in the directory (admin gets more, etc.).
  bool userIsAdmin = isAdminUser(ctx.user);
  PsramBuffer json(SIZE_MAX, "files.http");
  buildFilesListJson(dirPath, ctx, /*hideAdminPaths=*/!userIsAdmin, json);
  if (!json.ok()) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    sendJsonResponse(req, "{\"success\":false,\"error\":\"Out of memory building file listing\"}");
  } else {
    sendJsonResponse(req, json.c_str());
  }
  return ESP_OK;
}

esp_err_t handleFilesStats(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  if (!filesystemReady) {
    String json = "{\"success\":false,\"error\":\"Filesystem not initialized\"}";
    sendJsonResponse(req, json.c_str());
    return ESP_OK;
  }

  // Optional ?path= query param — use SD stats when path is under /sd/
  // httpd_query_key_value does NOT percent-decode, so urlDecode() is required.
  // buildFilesStatsJson() maps the path to its tier, handles the SD-not-mounted
  // case, and shares its reply shape with `files stats` (the command reads
  // fresh; this handler shows the shared reading).
  String statsPath = "/";
  char query[256];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char pathVal[128];
    if (httpd_query_key_value(query, "path", pathVal, sizeof(pathVal)) == ESP_OK && pathVal[0]) {
      statsPath = urlDecode(String(pathVal));
    }
  }
  // Gate the spelling VFS acts on, as handleFileUpload does, so "//system"
  // or "system" cannot step around the rule lookup.
  {
    String normalizedPath;
    if (!normalizeFsPath(statsPath, normalizedPath)) {
      httpd_resp_set_status(req, "400 Bad Request");
      sendJsonResponse(req, "{\"success\":false, \"error\":\"Invalid path\"}");
      return ESP_OK;
    }
    statsPath = normalizedPath;
  }
  // Same gate as the sibling file handlers (ARTEX 4114): a user asks nothing
  // about an admin-only folder, even whole-tier figures.
  if (isAdminOnlyPath(statsPath) && !isAdminUser(ctx.user)) {
    httpd_resp_set_status(req, "403 Forbidden");
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin required\"}");
    return ESP_OK;
  }

  char json[160];
  buildFilesStatsJson(statsPath, json, sizeof(json));
  sendJsonResponse(req, json);
  return ESP_OK;
}

esp_err_t handleFilesCreate(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  char buf[256];
  if (webRecvRequestBody(req, buf, sizeof(buf)) != WebBodyStatus::Ok) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"No data received\"}");
    return ESP_OK;
  }

  String body = String(buf);
  String name = "";
  String type = "";

  // Parse form data
  int nameStart = body.indexOf("name=");
  int typeStart = body.indexOf("type=");

  if (nameStart >= 0) {
    nameStart += 5;
    int nameEnd = body.indexOf("&", nameStart);
    if (nameEnd < 0) nameEnd = body.length();
    name = urlDecode(body.substring(nameStart, nameEnd));
  }

  if (typeStart >= 0) {
    typeStart += 5;
    int typeEnd = body.indexOf("&", typeStart);
    if (typeEnd < 0) typeEnd = body.length();
    type = urlDecode(body.substring(typeStart, typeEnd));
  }

  if (name.length() == 0) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Name required\"}");
    return ESP_OK;
  }
  // Normalize: strip leading '/' if present to prevent double slashes
  if (name.startsWith("/")) {
    name = name.substring(1);
  }
  String path = "/" + name;

  if (isAdminOnlyPath(path) && !isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin required\"}");
    return ESP_OK;
  }

  if (type == "folder") {
    // Use CLI command for consistent validation and error handling.
    // Paths cross the command line as quoted tokens (uniform quoted-path rule).
    String cmd = "mkdir " + quotePath(path);
    String resultStr;
    bool success = executeUnifiedWebCommand(req, ctx, cmd, resultStr);
    httpd_resp_set_type(req, "application/json");
    // Rely on the dispatcher's success bool rather than the (now status-stamped) prose.
    if (success) {
      httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
      sendJsonError(req, resultStr);
    }
  } else {
    // Normalize extension in path
    if (!name.endsWith("." + type)) {
      path = "/" + name + "." + type;
    }
    // Route through unified executor using CLI-equivalent command
    // (path is a quoted token — uniform quoted-path rule).
    String cmd = "filecreate " + quotePath(path);
    String out;
    bool ok = executeUnifiedWebCommand(req, ctx, cmd, out);
    httpd_resp_set_type(req, "application/json");
    if (ok) {
      httpd_resp_send(req, "{\"success\":true}", HTTPD_RESP_USE_STRLEN);
    } else {
      sendJsonError(req, out);
    }
  }

  return ESP_OK;
}

// ---------------------------------------------------------------------------
// Standalone file-viewer shell (used by handleFileView)
//
// This page opens in its own tab, so it carries none of streamBeginHtml()'s
// nav/CSS/JS — including hw.initTheme(). That leaves the server as the only
// thing that can pick the colours, so it stamps the user's saved preference
// into data-theme and the CSS keys off that. prefers-color-scheme is consulted
// for data-theme=system only, i.e. only when the user asked to follow the OS.
// ---------------------------------------------------------------------------
#define FILE_VIEWER_DARK_VARS \
  "--v-bg:#1a1a2e;--v-fg:#f0f0f0;--v-pre-bg:#16213e;--v-pre-border:#374151;" \
  "--v-btn-bg:#374151;--v-btn-border:#4b5563;--v-btn-active:#4b5563"

// Resolves the theme itself so the settings read is paid only when a shell is
// actually emitted — the image/audio/.hwmap branches never reach here. Safe
// under the caller's FsLockGuard: loadUserSettings takes the same lock and
// FsLockGuard is reentrant per task.
static void streamViewerHead(httpd_req_t* req, const String& displayName,
                             const AuthContext& ctx) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  streamChunkC(req, "<!DOCTYPE html><html data-theme=\"");
  streamChunkC(req, resolveUserThemePref(ctx.user));
  streamChunkC(req, "\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>");
  streamHtmlEscaped(req, displayName.c_str(), displayName.length());
  streamChunkC(req,
    "</title><style>"
    ":root{--v-bg:#f5f5f5;--v-fg:#333;--v-pre-bg:#fff;--v-pre-border:#ddd;"
    "--v-btn-bg:#fff;--v-btn-border:#ccc;--v-btn-active:#e9ecef}"
    "html[data-theme=dark]{" FILE_VIEWER_DARK_VARS "}"
    "@media(prefers-color-scheme:dark){html[data-theme=system]{" FILE_VIEWER_DARK_VARS "}}"
    "body{font-family:monospace;margin:20px;background:var(--v-bg);color:var(--v-fg);font-size:14px}"
    "h2{font-size:1.15rem;margin:0;word-break:break-all}"
    "pre{background:var(--v-pre-bg);color:var(--v-fg);padding:15px;border-radius:5px;"
    "border:1px solid var(--v-pre-border);overflow-x:auto;font-size:14px;line-height:1.4;"
    "white-space:pre-wrap;word-break:break-word}"
    "pre:empty::after{content:'(empty file)';opacity:.6}"
    ".bar{margin:8px 0 12px 0}"
    ".btn{display:inline-block;padding:4px 8px;border:1px solid var(--v-btn-border);"
    "border-radius:4px;background:var(--v-btn-bg);color:var(--v-fg);text-decoration:none;margin-right:6px}"
    ".btn.active{background:var(--v-btn-active)}"
    "</style></head><body><h2>");
  streamHtmlEscaped(req, displayName.c_str(), displayName.length());
  streamChunkC(req, "</h2><div class='bar'>");
}

// Toolbar link to the unstyled bytes. `filename` is the still-encoded query
// value, so it goes into the href as-is apart from HTML-escaping — which also
// keeps a hand-crafted ?name=..." from breaking out of the attribute.
static void streamViewerRawLink(httpd_req_t* req, const String& filename) {
  streamChunkC(req, "<a class='btn' href=\"/api/files/view?name=");
  streamHtmlEscaped(req, filename.c_str(), filename.length());
  streamChunkC(req, "&amp;mode=raw\">Raw</a>");
}

static esp_err_t streamViewerTail(httpd_req_t* req) {
  esp_err_t err = streamChunkC(req, "</pre></body></html>");
  if (err != ESP_OK) return err;
  return httpd_resp_send_chunk(req, NULL, 0);
}

esp_err_t handleFileView(httpd_req_t* req) {
  DEBUG_STORAGEF("[handleFileView] ENTER heap=%u", (unsigned)ESP.getFreeHeap());

  // Pause sensor polling during file streaming to prevent I2C contention
  pollPause();

  AuthContext ctx = makeWebAuthCtx(req);
  if (!tgRequireAuth(ctx)) {
    pollResume();
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) {
    pollResume();
    return ESP_OK;
  }
  DEBUG_STORAGEF("[handleFileView] After auth heap=%u", (unsigned)ESP.getFreeHeap());

  char query[256];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    pollResume();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "No filename specified", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  char name[128];
  if (httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
    pollResume();
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Invalid filename", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  String path = String(name);
  // Full URL decode the path
  String decoded = "";
  decoded.reserve(path.length());
  for (unsigned int i = 0; i < path.length(); i++) {
    if (path[i] == '%' && i + 2 < path.length()) {
      char hex[3] = { path[i + 1], path[i + 2], 0 };
      decoded += (char)strtol(hex, NULL, 16);
      i += 2;
    } else if (path[i] == '+') {
      decoded += ' ';
    } else {
      decoded += path[i];
    }
  }
  path = decoded;
  const String pathLog = logSafeField(path, 128);

  // Use the same decoded extension as the image MIME branch below. Install the
  // policy before opening a file or choosing any raw/pretty streaming branch.
  const esp_err_t policyErr = setFileResponsePolicy(req, path.endsWith(".svg"));
  if (policyErr != ESP_OK) {
    pollResume();
    return policyErr;
  }

  if (isAdminOnlyPath(path) && !isAdminUser(ctx.user)) {
    pollResume();
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Forbidden: admin required", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  BROADCAST_PRINTF("[files] Viewing file: %s", pathLog.c_str());

  DEBUG_STORAGEF("[handleFileView] File='%s' decoded='%s' heap=%u", LogSafeText(name).c_str(), pathLog.c_str(), (unsigned)ESP.getFreeHeap());

  // View mode. "raw" means "the bytes, unstyled" and applies to every text
  // type, not just JSON: the battery and logging pages fetch this endpoint
  // with mode=raw and parse the response as text. Everything else gets the
  // themed viewer shell.
  char mode[16];
  bool raw = false;
  if (httpd_query_key_value(query, "mode", mode, sizeof(mode)) == ESP_OK) {
    if (strcmp(mode, "raw") == 0) raw = true;
  }
  // dec=1: reveal a sealed capture even in raw mode (the logging page parses
  // raw text client-side). The themed viewer reveals unconditionally — it is
  // a presentation surface behind this handler's auth; plain mode=raw stays
  // byte-true so downloads of sealed files ship ciphertext.
  bool wantDec = false;
  char decParam[8];
  if (httpd_query_key_value(query, "dec", decParam, sizeof(decParam)) == ESP_OK) {
    if (strcmp(decParam, "1") == 0) wantDec = true;
  }

  // Prefer special handling for JSON: pretty or raw streaming
  String filename = String(name);
  String displayName = filename;  // for titles
  displayName.replace("%2F", "/");
  displayName.replace("%20", " ");
  bool isJson = filename.endsWith(".json");
  if (isJson) {
    // Allocate and open *before* emitting any markup: once a chunked response
    // has started, the httpd_resp_send() error paths below can't take it back
    // and the client gets a second set of headers spliced into the body.
    if (!ensureFileViewBuffers()) {
      pollResume();
      httpd_resp_set_status(req, "500 Internal Server Error");
      httpd_resp_set_type(req, "text/plain");
      httpd_resp_send(req, "Allocation failed", HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }

    // Open file via guarded VFS — enforces canRead, blocks sensitive
    // extensions (.bin/.crt/.key/etc.), normalises path (rejects "..").
    // Phase 3: previous code skipped canRead which let admins read any
    // .bin/.crt the rule table didn't explicitly admin-only.
    File file = VFS::openGuarded(path, "r", ctx);
    pollResume();  // sensor polling stays paused for the open only, not the transfer
    if (!file) {
      httpd_resp_set_type(req, "text/plain");
      httpd_resp_send(req, "File not found", HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }

    if (raw) {
      httpd_resp_set_type(req, "text/plain; charset=utf-8");
    } else {
      streamViewerHead(req, displayName, ctx);
      streamChunkC(req, "<span class='btn active'>Pretty</span>");
      streamViewerRawLink(req, filename);
      streamChunkC(req, "</div><pre>\n");  // parser eats one LF after <pre>; feed it this one so the file keeps its own
    }

    fsLock("file.view.json.open");

    // Set by the first failed send: the transfer stops, no terminator follows
    // and ESP_FAIL makes httpd close the socket behind the unterminated body.
    esp_err_t sendErr = ESP_OK;

    if (raw) {
      // Stream raw JSON: lock only during reads
      while (true) {
        int bytesRead = file.readBytes(gFileReadBuf, kFileReadBufSize);
        if (bytesRead <= 0) break;
        fsUnlock();
        sendErr = httpd_resp_send_chunk(req, gFileReadBuf, bytesRead);
        fsLock("file.view.json.loop");
        if (sendErr != ESP_OK) break;
      }
      file.close();
      fsUnlock();
      if (sendErr == ESP_OK) sendErr = httpd_resp_send_chunk(req, NULL, 0);  // end chunked response
      return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
    }

    // Pretty-print streaming through the formatter every file viewer shares;
    // its state carries across the read buffers.
    JsonPrettyFormatter pretty;
    size_t outLen = 0;
    // Escape on the way out: the pretty-printer passes file content through
    // verbatim, so an unescaped "</pre><script>" inside the JSON would run
    // against the viewing user's session. Escaping per flush is safe because
    // each byte maps to a self-contained entity — splitting the input at any
    // boundary can't split an entity.
    auto flushOut = [&](bool force) {
      if (outLen && (force || outLen > (kFileOutBufSize - 64))) {
        if (sendErr == ESP_OK) sendErr = streamHtmlEscapedChecked(req, gFileOutBuf, outLen);
        outLen = 0;  // dropped after a failed send, so the buffer never overruns
      }
    };
    auto emit = [&](char ch) {
      if (outLen >= kFileOutBufSize - 1) flushOut(false);
      gFileOutBuf[outLen++] = ch;
    };
    while (true) {
      int bytesRead = file.readBytes(gFileReadBuf, kFileReadBufSize);
      if (bytesRead <= 0) break;
      fsUnlock();
      for (int i = 0; i < bytesRead; i++) {
        pretty.put(gFileReadBuf[i], emit);
        if (outLen >= kFileOutBufSize - 4) flushOut(false);
        if (sendErr != ESP_OK) break;
      }
      flushOut(false);
      fsLock("file.view.json.loop2");
      if (sendErr != ESP_OK) break;
    }
    file.close();
    fsUnlock();
    flushOut(true);
    if (sendErr == ESP_OK) sendErr = streamViewerTail(req);
    return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
  }

  // Default: non-JSON simple read-then-send
  uint32_t tVStart = millis();
  DEBUG_STORAGEF("[handleFileView] Non-JSON path=%s, heap=%u", pathLog.c_str(), (unsigned)ESP.getFreeHeap());

  // The filesystem lock covers the lookup and open only. Every later read
  // takes it again for just that read (streamFileChunks, or the scoped
  // guards below), so no socket write happens while it is held.
  File file;
  size_t fileSize = 0;
  bool exists = false;
  {
    FsLockGuard fsGuard("handleFileView");

    // Phase 3: existsGuarded gates by canRead (no information leak about
    // files the caller can't read), normalises path, and runs the same
    // sensitive-extension / role-based checks as openGuarded below.
    exists = VFS::existsGuarded(path, ctx);
    if (exists) {
      DEBUG_STORAGEF("[handleFileView] File exists, opening: %s (heap=%u)", pathLog.c_str(), (unsigned)ESP.getFreeHeap());
      file = VFS::openGuarded(path, "r", ctx);
      if (file) fileSize = file.size();
    }
  }
  // Polling stays paused while the file is located and opened, not for the
  // transfer: a stalled client must not keep the sensors idle.
  pollResume();
  if (!exists) {
    DEBUG_STORAGEF("[handleFileView] ERROR: File does not exist or access denied: %s", pathLog.c_str());
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "File not found", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }
  if (!file) {
    ERROR_STORAGEF("Failed to open file: %s", pathLog.c_str());
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Failed to open file", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  DEBUG_STORAGEF("[handleFileView] File opened, size: %d bytes, heap=%u", fileSize, (unsigned)ESP.getFreeHeap());

  // Extract filename from path for Content-Disposition header
  String dispFilename = path;
  int lastSlash = path.lastIndexOf('/');
  if (lastSlash >= 0) dispFilename = path.substring(lastSlash + 1);
  
  // Check if it's an image file
  bool isImage = path.endsWith(".jpg") || path.endsWith(".jpeg") || path.endsWith(".png") || path.endsWith(".gif") || path.endsWith(".bmp") || path.endsWith(".webp") || path.endsWith(".ico") || path.endsWith(".svg");

  // Check if it's an audio file. Browser <audio> tag needs Content-Length
  // for seekable playback, so we do a single-shot read-from-PSRAM send
  // (same pattern as handleMicRecordingFile in WebPage_Sensors.cpp).
  bool isAudio = path.endsWith(".wav") || path.endsWith(".mp3");

  // Check if it's a binary download file (e.g., .hwmap)
  bool isBinaryDownload = path.endsWith(".hwmap");

  // Allocate streaming buffer from PSRAM for better throughput
  const size_t VIEW_BUF_SIZE = 4096;  // 4KB instead of 512 bytes
  char* viewBuf = (char*)ps_alloc(
      VIEW_BUF_SIZE, AllocPref::PreferPsram, "http.file.view.chunk");
  if (!viewBuf) {
    {
      FsLockGuard fsGuard("handleFileView");
      file.close();
    }
    DEBUG_STORAGEF("[handleFileView] ERROR: Failed to allocate view buffer");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "Memory allocation failed", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  if (isImage) {
    DEBUG_STORAGEF("[handleFileView] Image file detected, setting content type");
    // Set appropriate content type for images
    if (path.endsWith(".jpg") || path.endsWith(".jpeg")) {
      httpd_resp_set_type(req, "image/jpeg");
    } else if (path.endsWith(".png")) {
      httpd_resp_set_type(req, "image/png");
    } else if (path.endsWith(".gif")) {
      httpd_resp_set_type(req, "image/gif");
    } else if (path.endsWith(".bmp")) {
      httpd_resp_set_type(req, "image/bmp");
    } else if (path.endsWith(".webp")) {
      httpd_resp_set_type(req, "image/webp");
    } else if (path.endsWith(".ico")) {
      httpd_resp_set_type(req, "image/x-icon");
    } else if (path.endsWith(".svg")) {
      httpd_resp_set_type(req, "image/svg+xml");
    }

    size_t totalSent = 0;
    int chunkCount = 0;
    esp_err_t sendErr = streamFileChunks(req, file, viewBuf, VIEW_BUF_SIZE, false,
                                         "handleFileView", &totalSent, &chunkCount);
    free(viewBuf);
    if (sendErr == ESP_OK) sendErr = httpd_resp_send_chunk(req, NULL, 0);
    DEBUG_STORAGEF("[handleFileView] Image sent: %d bytes in %d chunks, err=%d dur=%u ms",
                   totalSent, chunkCount, (int)sendErr, (unsigned)(millis() - tVStart));
    // After a failed send the body is unterminated: ESP_FAIL closes the socket.
    return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
  }

  // Audio files (.wav / .mp3). Send with Content-Length + Accept-Ranges so
  // the browser's <audio> player can seek. Read whole file into PSRAM and
  // emit one response — same approach as the sensors page mic recording
  // viewer (handleMicRecordingFile in WebPage_Sensors.cpp). Files larger
  // than ~5 MB fall back to chunked streaming (still plays, no seek).
  if (isAudio) {
    DEBUG_STORAGEF("[handleFileView] Audio file detected: %s (%d B)",
                   dispFilename.c_str(), fileSize);
    const char* mime = path.endsWith(".mp3") ? "audio/mpeg" : "audio/wav";
    httpd_resp_set_type(req, mime);
    String disposition = "inline; filename=\"" + dispFilename + "\"";
    httpd_resp_set_hdr(req, "Content-Disposition", disposition.c_str());

    const size_t kSinglePassMax = 5u * 1024u * 1024u;  // 5 MB
    if (fileSize == 0) {
      {
        FsLockGuard fsGuard("handleFileView");
        file.close();
      }
      free(viewBuf);
      esp_err_t sendErr = httpd_resp_send(req, "", 0);
      DEBUG_STORAGEF("[handleFileView] Empty audio send: err=%d", (int)sendErr);
      return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
    }

    if (fileSize <= kSinglePassMax) {
      char* buf = (char*)ps_alloc(fileSize, AllocPref::RequirePsram,
                                  "http.file.audio.whole");
      if (buf) {
        size_t bytesRead = 0;
        {
          FsLockGuard fsGuard("handleFileView");
          bytesRead = file.read((uint8_t*)buf, fileSize);
          file.close();
        }
        free(viewBuf);
        if (bytesRead != fileSize) {
          ps_free(buf);
          ERROR_STORAGEF("[handleFileView] Audio short read: got=%u expected=%u",
                         (unsigned)bytesRead, (unsigned)fileSize);
          httpd_resp_set_status(req, "500 Internal Server Error");
          httpd_resp_set_type(req, "text/plain");
          httpd_resp_send(req, "Failed to read complete audio file",
                          HTTPD_RESP_USE_STRLEN);
          return ESP_OK;
        }

        // httpd_resp_send emits the matching Content-Length itself. Advertise
        // seekability only for this complete, single-response path.
        httpd_resp_set_hdr(req, "Accept-Ranges", "bytes");
        esp_err_t sendErr = httpd_resp_send(req, buf, fileSize);
        ps_free(buf);
        DEBUG_STORAGEF("[handleFileView] Audio sent: %d B in single shot, "
                       "err=%d dur=%u ms", (int)fileSize, (int)sendErr,
                       (unsigned)(millis() - tVStart));
        return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
      }
      DEBUG_STORAGEF("[handleFileView] Strict PSRAM audio alloc failed (%u B); "
                     "using chunked fallback", (unsigned)fileSize);
    } else {
      DEBUG_STORAGEF("[handleFileView] Audio file >5 MB; using chunked fallback");
    }

    // Large files and PSRAM pressure both use bounded chunked streaming. Do
    // not attach Content-Length/Accept-Ranges to this transfer-encoding path.
    size_t totalSent = 0;
    int chunkCount = 0;
    esp_err_t sendErr = streamFileChunks(req, file, viewBuf, VIEW_BUF_SIZE, false,
                                         "handleFileView", &totalSent, &chunkCount);
    free(viewBuf);
    if (sendErr == ESP_OK) sendErr = httpd_resp_send_chunk(req, NULL, 0);
    DEBUG_STORAGEF("[handleFileView] Audio (chunked) sent: %d B in %d chunks, "
                   "err=%d dur=%u ms", (int)totalSent, chunkCount,
                   (int)sendErr, (unsigned)(millis() - tVStart));
    return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
  }

  // Binary download files (e.g., .hwmap) - serve with Content-Disposition for proper filename
  if (isBinaryDownload) {
    DEBUG_STORAGEF("[handleFileView] Binary download file detected: %s", dispFilename.c_str());
    httpd_resp_set_type(req, "application/octet-stream");
    String disposition = "attachment; filename=\"" + dispFilename + "\"";
    httpd_resp_set_hdr(req, "Content-Disposition", disposition.c_str());

    size_t totalSent = 0;
    int chunkCount = 0;
    esp_err_t sendErr = streamFileChunks(req, file, viewBuf, VIEW_BUF_SIZE, false,
                                         "handleFileView", &totalSent, &chunkCount);
    free(viewBuf);
    if (sendErr == ESP_OK) sendErr = httpd_resp_send_chunk(req, NULL, 0);
    DEBUG_STORAGEF("[handleFileView] Binary file sent: %d bytes in %d chunks, err=%d dur=%u ms",
                   totalSent, chunkCount, (int)sendErr, (unsigned)(millis() - tVStart));
    return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
  }

  // Text file - stream it in chunks like images.
  // Without mode=raw this goes inside the same themed shell the JSON viewer
  // uses. Handing the browser a bare text/plain body meant .txt/.csv/.rtf were
  // rendered with the browser's own defaults, which follow the OS rather than
  // the theme the user picked in the app.
  DEBUG_STORAGEF("[handleFileView] Text file path='%s' size=%d heap=%u raw=%d", path.c_str(), fileSize, (unsigned)ESP.getFreeHeap(), raw ? 1 : 0);
  if (raw) {
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
  } else {
    streamViewerHead(req, displayName, ctx);
    streamChunkC(req, "<span class='btn active'>View</span>");
    streamViewerRawLink(req, filename);
    streamChunkC(req, "</div><pre>\n");  // parser eats one LF after <pre>; feed it this one so the file keeps its own
  }
  DEBUG_STORAGEF("[handleFileView] Starting streaming loop...");

  size_t totalSent = 0;
  int chunkCount = 0;
  esp_err_t sendErr = ESP_OK;
  // Sealed capture (magic first line) + a mode that reveals: stream line by
  // line — the fixed-size chunk pump below would split sealed lines across
  // reads. The '#HW1ENC' line passes through as the on-screen mark, and rows
  // this device can't open render as the undecryptable marker.
  bool revealSealed = false;
  {
    FsLockGuard fsGuard("handleFileView");
    revealSealed = (!raw || wantDec) && captureCryptoLooksSealed(file);
  }
  if (revealSealed) {
    // Same lock discipline as streamFileChunks: read a line under the lock,
    // send it without, stop at the first failed send.
    bool firstLine = true, foreign = false, newer = false;
    unsigned skippedRows = 0;
    // Rows open only with the class of the path they are read at (a sealed
    // file copied to a place another account may read stays closed), and a
    // plain line where only sealed rows belong is shown as "[unsealed line]",
    // never as if the device had written it.
    String classPath;
    if (!normalizeFsPath(path, classPath)) classPath = "";
    sealedlog::LineState lineKinds = sealedlog::stateFor(classPath.c_str());
    while (true) {
      String lineStr;
      {
        FsLockGuard fsGuard("handleFileView");
        if (!file.available()) break;
        lineStr = file.readStringUntil('\n');
      }
      if (firstLine) {
        // B11: the mark names the key that sealed the file. Another device's
        // file gets one line saying so in place of a column of rows that
        // cannot be opened here.
        firstLine = false;
        String head = lineStr;
        head += '\n';
        char keyId[17];
        const CaptureMarkOwner owner = captureCryptoMarkOwner(head.c_str(), head.length(), keyId);
        if (owner == CaptureMarkOwner::Other) {
          char notice[CAPCRYPT_FOREIGN_NOTICE_MAX];
          if (captureCryptoForeignNotice(keyId, notice, sizeof(notice))) {
            lineStr += '\n';
            lineStr += notice;
            foreign = true;
          }
        } else if (owner == CaptureMarkOwner::Newer) {
          // A newer release's file: one notice, and none of its lines.
          lineStr += '\n';
          lineStr += CAPCRYPT_NEWER_NOTICE;
          newer = true;
        }
      } else if (newer) {
        if ((++skippedRows % 64) == 0) delay(0);  // said once, above
        continue;
      } else if (foreign) {
        if (captureCryptoIsSealedRow(lineStr.c_str())) {  // said once, above
          if ((++skippedRows % 64) == 0) delay(0);
          continue;
        }
      }
      (void)captureCryptoRevealFileLine(classPath.c_str(), lineKinds, lineStr);
      lineStr += '\n';
      sendErr = raw ? httpd_resp_send_chunk(req, lineStr.c_str(), lineStr.length())
                    : streamHtmlEscapedChecked(req, lineStr.c_str(), lineStr.length());
      if (sendErr != ESP_OK) break;
      chunkCount++;
      totalSent += lineStr.length();
      if ((chunkCount % 32) == 0) delay(0);  // avoid WDT while streaming
    }
    FsLockGuard fsGuard("handleFileView");
    file.close();
  } else {
    sendErr = streamFileChunks(req, file, viewBuf, VIEW_BUF_SIZE, !raw,
                               "handleFileView", &totalSent, &chunkCount);
  }
  free(viewBuf);
  if (sendErr == ESP_OK) {
    sendErr = raw ? httpd_resp_send_chunk(req, NULL, 0) : streamViewerTail(req);
  }
  DEBUG_STORAGEF("[handleFileView] COMPLETE: Text file sent %d bytes in %d chunks (err=%d dur=%u ms)",
                 totalSent, chunkCount, (int)sendErr, (unsigned)(millis() - tVStart));
  // After a failed send the body is unterminated: ESP_FAIL closes the socket.
  return sendErr == ESP_OK ? ESP_OK : ESP_FAIL;
}

esp_err_t handleIconGet(httpd_req_t* req) {
  char query[128];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    httpd_resp_set_status(req, "400");
    httpd_resp_send(req, "No icon name", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  char name[64];
  if (httpd_query_key_value(query, "name", name, sizeof(name)) != ESP_OK) {
    httpd_resp_set_status(req, "400");
    httpd_resp_send(req, "Invalid icon name", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  bool debug = false;
  {
    char dbg[8];
    if (httpd_query_key_value(query, "debug", dbg, sizeof(dbg)) == ESP_OK) {
      debug = (dbg[0] == '1' || dbg[0] == 't' || dbg[0] == 'T' || dbg[0] == 'y' || dbg[0] == 'Y');
    }
  }

  DEBUG_HTTPF("[Icon] GET name='%s' debug=%d", name, debug ? 1 : 0);

  const EmbeddedIcon* icon = findEmbeddedIcon(name);
  
  if (!icon) {
    if (debug) {
      httpd_resp_set_hdr(req, "X-Icon-Name", name);
      httpd_resp_set_hdr(req, "X-Icon-Status", "not_found");
    }
    DEBUG_HTTPF("[Icon] NOT FOUND name='%s'", name);
    httpd_resp_set_status(req, "404");
    httpd_resp_send(req, "Icon not found", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
  }

  httpd_resp_set_type(req, "image/png");
  httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
  
  const uint8_t* pngPtr = (const uint8_t*)pgm_read_ptr(&icon->pngData);
  size_t pngSize = (size_t)pgm_read_dword(&icon->pngSize);

  // Header values are read at httpd_resp_send, so sz lives at function scope.
  char sz[16];
  if (debug) {
    snprintf(sz, sizeof(sz), "%u", (unsigned)pngSize);
    httpd_resp_set_hdr(req, "X-Icon-Name", name);
    httpd_resp_set_hdr(req, "X-Icon-Size", sz);
    httpd_resp_set_hdr(req, "X-Icon-Status", "ok");
  }

  DEBUG_HTTPF("[Icon] SEND name='%s' pngSize=%u", name, (unsigned)pngSize);

  // On ESP32 PROGMEM is directly addressable, and httpd_resp_send consumes
  // the complete body synchronously before returning. No staging copy needed.
  esp_err_t r = httpd_resp_send(req, (const char*)pngPtr, pngSize);
  if (r != ESP_OK) {
    DEBUG_HTTPF("[Icon] SEND FAIL name='%s' err=%d", name, (int)r);
    return ESP_OK;
  }

  DEBUG_HTTPF("[Icon] COMPLETE name='%s' sent=%u", name, (unsigned)pngSize);
  return ESP_OK;
}

esp_err_t handleIconTestPage(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><title>Icon Test</title>";
  html += "<style>body{font-family:sans-serif;max-width:1200px;margin:20px auto;padding:20px;background:#fafafa;}";
  html += ".controls{background:#fff;padding:12px;border-radius:8px;margin:16px 0;display:flex;gap:12px;align-items:center;box-shadow:0 1px 3px rgba(0,0,0,0.1);}";
  html += ".controls input{padding:6px 10px;border:1px solid #ccc;border-radius:4px;font-size:14px;flex:1;max-width:300px;}";
  html += ".controls button{padding:6px 14px;border:1px solid #ccc;border-radius:4px;cursor:pointer;background:#fff;font-size:13px;}";
  html += ".controls button.active{background:#333;color:#fff;border-color:#333;}";
  html += ".icon-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(120px,1fr));gap:12px;margin:20px 0;}";
  html += ".icon-item{border:1px solid #e0e0e0;padding:12px;text-align:center;border-radius:8px;background:#fff;transition:transform 0.1s;}";
  html += ".icon-item:hover{transform:scale(1.05);box-shadow:0 2px 8px rgba(0,0,0,0.12);}";
  html += ".icon-item img{image-rendering:pixelated;image-rendering:crisp-edges;background:#1a1a2e;border-radius:6px;padding:6px;box-sizing:border-box;display:block;margin:0 auto;}";
  html += ".icon-name{font-size:0.8em;color:#555;margin-top:8px;word-break:break-all;font-family:monospace;}";
  html += ".icon-info{font-size:0.7em;color:#999;margin-top:2px;}";
  html += "h1{color:#222;margin-bottom:4px;}";
  html += ".stats{color:#666;font-size:0.9em;}";
  html += "</style></head><body>";
  html += "<h1>Embedded Icons</h1>";
  { char statsBuf[80]; snprintf(statsBuf, sizeof(statsBuf), "<div class='stats'>%d icons &middot; 32&times;32 native</div>", (int)EMBEDDED_ICONS_COUNT); html += statsBuf; }
  html += "<div class='controls'>";
  html += "<input type='text' id='filter' placeholder='Filter icons...' oninput='filterIcons()'>";
  html += "<button onclick='setSize(32)' id='b32'>32px</button>";
  html += "<button onclick='setSize(64)' id='b64' class='active'>64px</button>";
  html += "<button onclick='setSize(128)' id='b128'>128px</button>";
  html += "</div>";
  html += "<div class='icon-grid' id='grid'>";
  
  for (size_t i = 0; i < EMBEDDED_ICONS_COUNT; i++) {
    char iconName[32];
    strcpy_P(iconName, (PGM_P)pgm_read_ptr(&EMBEDDED_ICONS[i].name));
    size_t pngSize = (size_t)pgm_read_dword(&EMBEDDED_ICONS[i].pngSize);
    uint8_t width = pgm_read_byte(&EMBEDDED_ICONS[i].width);
    uint8_t height = pgm_read_byte(&EMBEDDED_ICONS[i].height);
    
    char iconBuf[256];
    snprintf(iconBuf, sizeof(iconBuf),
      "<div class='icon-item'>"
      "<img src='/api/icon?name=%s' width='64' height='64'>"
      "<div class='icon-name'>%s</div>"
      "<div class='icon-info'>%dx%d (%uB)</div>"
      "</div>",
      iconName, iconName, width, height, (unsigned)pngSize);
    html += iconBuf;
  }
  
  html += "</div>";
  html += "<script>";
  html += "function setSize(s){document.querySelectorAll('.icon-item img').forEach(i=>{i.width=s;i.height=s;});";
  html += "document.querySelectorAll('.controls button').forEach(b=>b.classList.remove('active'));";
  html += "document.getElementById('b'+s).classList.add('active');}";
  html += "function filterIcons(){var f=document.getElementById('filter').value.toLowerCase();";
  html += "document.querySelectorAll('.icon-item').forEach(i=>{var n=i.querySelector('.icon-name').textContent;";
  html += "i.style.display=n.includes(f)?'':'none';});}";
  html += "</script>";
  html += "</body></html>";
  
  httpd_resp_send(req, html.c_str(), HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

// ============================================================================
// Admin Handlers (Batch 4 - migrated from .ino)
// ============================================================================

esp_err_t handleAdminPending(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);
  // Preserve JSON error contract for this endpoint
  if (!isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin access required\"}");
    return ESP_OK;
  }

  PSRAM_JSON_DOC(response);
  response["success"] = true;
  JsonArray pendingArray = response["pending"].to<JsonArray>();

  // The file holds password hashes, which an admin below super may not read
  // (path rules); the caller is checked as an admin above and the reply leaves
  // the hashes out, so the read runs as the system.
  {
    // Held from the open to the close, so the parse reads one whole file and
    // not one that an approve or deny is replacing.
    FsLockGuard fsGuard("admin.pending");
    const AuthContext pendingAuth = VFS::systemAuth(VFS::Scopes::USERS, "admin.pending");
    if (VFS::existsGuarded(HW1_PENDING_USERS_JSON_PATH, pendingAuth)) {
      File file = VFS::openGuarded(HW1_PENDING_USERS_JSON_PATH, "r", pendingAuth);
      if (file) {
        PSRAM_JSON_DOC(doc);
        DeserializationError err = deserializeJson(doc, file);
        file.close();
        if (!err) {
          JsonArray pending = doc["pending"].as<JsonArray>();  // {"schema":1,"pending":[...]}
          for (JsonObject user : pending) {
            JsonObject sanitizedUser = pendingArray.add<JsonObject>();
            sanitizedUser["username"] = user["username"];
            // When the request was made, UTC epoch ms; null when the clock was
            // not set then. (Was "timestamp", the uptime in ms.)
            sanitizedUser["requestedAtEpochMs"] = user["requestedAtEpochMs"];
            // Explicitly exclude password field for security
          }
        }
      }
    }
  }

  // Serialize to response buffer
  {
    JsonBufferGuard jsonGuard("handlePendingApprovals");
    if (jsonGuard.held) {
      size_t len = serializeJson(response, gJsonResponseBuffer, JSON_RESPONSE_SIZE);
      sendJsonResponse(req, gJsonResponseBuffer, len);
    } else {
      sendJsonResponse(req, "{\"success\":true, \"pending\":[]}");
    }
  }
  return ESP_OK;
}

// Approve and reject share everything except the account operation.
static esp_err_t handleAdminPendingAction(httpd_req_t* req, bool (*op)(const String&, String&)) {
  WEB_AUTH_OR_RETURN(req, ctx);
  if (!isAdminUser(ctx.user)) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Admin access required\"}");
    return ESP_OK;
  }

  // The form carries one username; cap the body well above that.
  static constexpr size_t kAdminFormBodyMax = 1024;
  String body;
  if (req->content_len > 0) {
    WebBodyBuffer bodyBuf = webReadRequestBody(req, kAdminFormBodyMax, "http.admin");
    if (!bodyBuf.ok()) return webSendBodyReadError(req, bodyBuf.status, /*json=*/true);
    body = String(bodyBuf.c_str());
  }
  String username = urlDecode(extractFormField(body, "username"));
  if (username.length() == 0) {
    sendJsonResponse(req, "{\"success\":false, \"error\":\"Username required\"}");
    return ESP_OK;
  }

  String err;
  if (!op(username, err)) {
    sendJsonError(req, err);
    return ESP_OK;
  }
  sendJsonResponse(req, "{\"success\":true}");
  return ESP_OK;
}

esp_err_t handleAdminApproveUser(httpd_req_t* req) {
  return handleAdminPendingAction(req, approvePendingUserInternal);
}

esp_err_t handleAdminDenyUser(httpd_req_t* req) {
  return handleAdminPendingAction(req, denyPendingUserInternal);
}

#if ENABLE_AUTOMATION
// ============================================================================
// Automation Export Handler (Batch 5 - migrated from .ino)
// ============================================================================

// Content-Disposition value for one exported automation. The name keeps only
// letters, digits, '-', '_' and '.' (anything else becomes '_') and at most 48
// characters, so it can neither end the quoted filename nor name a path.
static void automationExportDisposition(const String& name, char* out, size_t outSize) {
  char safe[49];
  size_t n = 0;
  for (size_t i = 0; i < name.length() && n < sizeof(safe) - 1; ++i) {
    const char c = name[i];
    const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    safe[n++] = keep ? c : '_';
  }
  safe[n] = '\0';
  snprintf(out, outSize, "attachment; filename=\"%s.json\"", n ? safe : "automation");
}

// An export whose read failed. A refused newer file is a 409 naming its
// format, so the browser does not save the error as a backup.
static esp_err_t sendAutomationsExportReadError(httpd_req_t* req, uint32_t newerVersion) {
  if (!newerVersion) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read automations");
    return ESP_OK;
  }
  char error[192];
  automationsWebReadError(error, sizeof(error), newerVersion);
  httpd_resp_set_status(req, "409 Conflict");
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, error, HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

esp_err_t handleAutomationsExport(httpd_req_t* req) {
  WEB_AUTH_OR_RETURN(req, ctx);

  // Parse query parameters
  char query[512] = { 0 };
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char idParam[32] = { 0 };
    if (httpd_query_key_value(query, "id", idParam, sizeof(idParam)) == ESP_OK) {
      // Export single automation
      String json;
      uint32_t newerVersion = 0;
      if (!readAutomationsJson(json, &newerVersion)) {
        return sendAutomationsExportReadError(req, newerVersion);
      }

      // Find the automation with this id; keep its JSON and its name.
      const long targetId = atol(idParam);
      String targetAuto;
      String name;
      {
        PSRAM_JSON_DOC(doc);
        if (deserializeJson(doc, json) || !doc["automations"].is<JsonArray>()) {
          httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No automations array found");
          return ESP_OK;
        }
        for (JsonObject item : doc["automations"].as<JsonArray>()) {
          if (!item["id"].is<long>() || item["id"].as<long>() != targetId) continue;
          serializeJson(item, targetAuto);
          name = item["name"] | "";
          break;
        }
      }

      if (targetAuto.length() == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Automation not found");
        return ESP_OK;
      }

      // The download is named after the automation.
      if (name.length() == 0) name = "automation";
      // httpd_resp_set_hdr keeps the pointer until httpd_resp_send, so the
      // value lives in this block, which ends after the send.
      char disposition[96];
      automationExportDisposition(name, disposition, sizeof(disposition));

      // Set download headers
      httpd_resp_set_type(req, "application/json");
      httpd_resp_set_hdr(req, "Content-Disposition", disposition);

      // Export is an authenticated response, not a secret-backup channel:
      // stored command credentials must remain server-side.
      const String safeTargetAuto = redactAutomationsJsonForResponse(targetAuto);
      if (!safeTargetAuto.length()) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Malformed automation");
        return ESP_OK;
      }
      httpd_resp_send(req, safeTargetAuto.c_str(), HTTPD_RESP_USE_STRLEN);
      return ESP_OK;
    }
  }

  // Export all automations (bulk export)
  String json;
  uint32_t newerVersion = 0;
  if (!readAutomationsJson(json, &newerVersion)) {
    return sendAutomationsExportReadError(req, newerVersion);
  }

  // Generate timestamp for filename
  time_t now;
  time(&now);
  struct tm* timeinfo = localtime(&now);
  char timestamp[32];
  strftime(timestamp, sizeof(timestamp), "%Y-%m-%d_%H-%M-%S", timeinfo);
  char filename[64];
  snprintf(filename, sizeof(filename), "automations-backup-%s.json", timestamp);

  // Set download headers
  httpd_resp_set_type(req, "application/json");
  char dispBuf[96];
  snprintf(dispBuf, sizeof(dispBuf), "attachment; filename=\"%s\"", filename);
  httpd_resp_set_hdr(req, "Content-Disposition", dispBuf);

  const String safeJson = redactAutomationsJsonForResponse(json);
  if (!safeJson.length()) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Malformed automations");
    return ESP_OK;
  }
  httpd_resp_send(req, safeJson.c_str(), HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}
#endif // ENABLE_AUTOMATION

// ============================================================================
// Sensor Status Broadcast (moved from HardwareOne.ino)
// ============================================================================

void broadcastSensorStatusToAllSessions() {
  DEBUG_SSEF("broadcastSensorStatusToAllSessions called - seq: %lu", (unsigned long)gSensorStatusSeq);
  // Runs on the main loop while httpd replaces and clears slots: read the
  // table under the session fence (in-memory work and queued debug only).
  WebSessionFenceGuard guard;
  if (!guard || !gSessions) return;
  int flagged = 0;

  // Flag all active sessions as needing status updates
  // They will receive the update when their background SSE connects
  // Pre-pass: dump session table for diagnostics
  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (gSessions[i].sid.length() > 0) {
      // Dumps EVERY live session, not just one — full sids here leaked the whole
      // table at once. DEBUG_SSE is on by boot default (kBootDefaultDebugFlags).
      DEBUG_SSEF("session[%d] sid=%.8s... user=%s needsStatusUpdate=%d lastSeqSent=%lu",
                 i, gSessions[i].sid.c_str(), gSessions[i].user.c_str(),
                 gSessions[i].needsStatusUpdate ? 1 : 0,
                 (unsigned long)gSessions[i].lastSensorSeqSent);
    }
  }

  for (int i = 0; i < MAX_SESSIONS; i++) {
    if (gSessions[i].sid.length() > 0) {
      // Do not skip originator; client-side seq handling de-duplicates UI work
      gSessions[i].needsStatusUpdate = true;
      flagged++;
      DEBUG_SSEF("Flagged session %d (SID: %.8s...) for status update", i, gSessions[i].sid.c_str());
    }
  }

  DEBUG_SSEF("Flagging done; total flagged=%d, cause=%s", flagged, gLastStatusCause);
  DEBUG_SSEF("All active sessions flagged for status updates - the next event request will deliver them");
}

// ============================================================================
// HTTP Server Management
// ============================================================================

// Handler for browser icon requests (favicon, apple-touch-icon) - returns 204 No Content
static esp_err_t handleBrowserIcon(httpd_req_t* req) {
  httpd_resp_set_status(req, "204 No Content");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

static bool cliBatchCommandEquals(JsonVariantConst value,
                                  const char* expected) {
  String command = value.as<String>();
  command.trim();
  return command.equalsIgnoreCase(expected);
}

// A batch runs on the one httpd task and holds cmd_exec, so it starts no new
// command once this much time has passed.
static constexpr uint32_t kCliBatchBudgetMs = 60000;

// kCliBatchMaxCommands and CliBatchBodyReader (WebServer_Utils.h) are shared
// with /api/bond/cli/batch.
static_assert(static_cast<size_t>(SYSEVT_COUNT) + 2 <= kCliBatchMaxCommands,
              "a whole event-kind policy save must fit in one batch");

static bool cliBatchCommandIsWait(JsonVariantConst value) {
  String command = value.as<String>();
  command.trim();
  if (command.length() < 4 || !command.substring(0, 4).equalsIgnoreCase("wait")) {
    return false;
  }
  return command.length() == 4 || isspace((unsigned char)command[4]);
}

// The executor's own limit, checked up front so no command of an over-long
// batch runs.
static bool cliBatchCommandTooLong(JsonVariantConst value) {
  String command = value.as<String>();
  command.trim();
  return command.length() > CMD_INPUT_MAX;
}

static bool settingsSaveOutputConfirmed(const String& output) {
  // executeCommand() status-stamps successful human-facing results after the
  // handler returns. Accept the raw forms too, for the early/direct and test paths,
  // but match exact complete messages so an unrelated success cannot disarm
  // request cleanup.
  const char* body = commandReplyBody(output.c_str());
  return strcmp(body, kSettingsReplySaved) == 0 ||
         strcmp(body, kSettingsReplySavedNoChange) == 0;
}

// A local settings batch must be finalized even if the cookie generation is
// revoked, one command stops the server, or the handler returns early. Submit
// that finalizer through cmd_exec: submitAndExecuteSync may time out while
// its command remains queued/running, and only the shared FIFO can guarantee
// cleanup runs after every command already published by this request.
class SettingsBatchRequestCleanup {
 public:
  explicit SettingsBatchRequestCleanup(uint32_t batchId) : batchId_(batchId) {}
  ~SettingsBatchRequestCleanup() { (void)finish(); }

  void disarmAfterConfirmedTerminalSave() {
    finished_ = true;
    succeeded_ = true;
  }

  bool finish() {
    if (finished_ || batchId_ == 0) return succeeded_;
    finished_ = true;

    Command finalizer;
    finalizer.line = "savesettings";
    finalizer.ctx.origin = ORIGIN_SYSTEM;
    finalizer.ctx.auth = systemIdentity("settings.batch.finalizer");
    finalizer.ctx.id = static_cast<uint32_t>(millis());
    finalizer.ctx.timestampMs = static_cast<uint32_t>(millis());
    finalizer.ctx.outputMask = MSG_ROUTE_FILE;
    finalizer.ctx.settingsBatchId = batchId_;
    finalizer.ctx.behaviorFlags |= COMMAND_CONTEXT_MODE_INDEPENDENT;

    String output;
    bool completed = false;
    const bool commandSucceeded =
        submitAndExecuteSync(finalizer, output, &completed);
    succeeded_ = completed && commandSucceeded;
    if (!succeeded_) {
      // A submitted command may still complete after a synchronous timeout;
      // otherwise the settings-batch expiry tick is the bounded fallback.
      ERROR_WEBF("Settings batch %lu executor finalizer pending after failure",
                 static_cast<unsigned long>(batchId_));
    }
    return succeeded_;
  }

 private:
  uint32_t batchId_ = 0;
  bool finished_ = false;
  bool succeeded_ = true;
};

esp_err_t handleCliBatch(httpd_req_t* req) {
  AuthContext ctx = makeWebAuthCtx(req);
  if (!tgRequireAuth(ctx)) {
    logAuthAttempt(false, "/api/cli/batch", String(), ctx.ip, "unauthorized");
    return ESP_OK;
  }
  if (!webGuestAccessAllowed(req, ctx)) return ESP_OK;

  WebBodyBuffer body = webReadRequestBody(req, 32768, "http.batch");
  if (body.status == WebBodyStatus::Empty || body.status == WebBodyStatus::TooLarge) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"error\":\"Invalid content length\"}");
    return ESP_OK;
  }
  if (body.status == WebBodyStatus::NoMemory) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
    return ESP_FAIL;
  }
  if (!body.ok()) return webSendBodyReadError(req, body.status, /*json=*/true);

  PSRAM_JSON_DOC(doc);
  CliBatchBodyReader bodyReader{body.c_str(), body.len, 0};
  DeserializationError jerr = deserializeJson(doc, bodyReader);
  if (jerr || bodyReader.trailingData() || !doc["commands"].is<JsonArray>()) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"error\":\"Expected {\\\"commands\\\":[...]} JSON body\"}");
    return ESP_OK;
  }

  JsonArray commands = doc["commands"].as<JsonArray>();
  // Both limits refuse the whole batch before any command runs.
  if (commands.size() > kCliBatchMaxCommands) {
    char reply[80];
    snprintf(reply, sizeof(reply), "{\"error\":\"a batch holds at most %u commands\"}",
             static_cast<unsigned>(kCliBatchMaxCommands));
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, reply);
    return ESP_OK;
  }
  bool containsBeginWrite = false;
  bool containsWait = false;
  bool containsTooLong = false;
  for (JsonVariantConst value : commands) {
    containsBeginWrite =
        containsBeginWrite || cliBatchCommandEquals(value, "beginwrite");
    containsWait = containsWait || cliBatchCommandIsWait(value);
    containsTooLong = containsTooLong || cliBatchCommandTooLong(value);
  }
  if (containsTooLong) {
    char reply[80];
    snprintf(reply, sizeof(reply), "{\"error\":\"a command is longer than %u bytes\"}",
             static_cast<unsigned>(CMD_INPUT_MAX));
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, reply);
    return ESP_OK;
  }
  // `wait` only holds the web server and cmd_exec; /api/cli can still run it.
  if (containsWait) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"error\":\"wait is not allowed in a batch\"}");
    return ESP_OK;
  }
  const bool wrappedSettingsBatch =
      commands.size() >= 2 &&
      cliBatchCommandEquals(commands[0], "beginwrite") &&
      cliBatchCommandEquals(commands[commands.size() - 1], "savesettings");

  // An unbounded begin marker can escape the request lifetime, so require its
  // exact begin...save wrapper. A standalone/mid-array savesettings remains a
  // compatible explicit flush and does not create state that needs cleanup.
  if (containsBeginWrite && !wrappedSettingsBatch) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(
        req,
        "{\"error\":\"settings batch must start with beginwrite and end with savesettings\"}");
    return ESP_OK;
  }

  if (wrappedSettingsBatch) {
    for (size_t i = 1; i + 1 < commands.size(); ++i) {
      if (cliBatchCommandEquals(commands[i], "beginwrite") ||
          cliBatchCommandEquals(commands[i], "savesettings")) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req,
                           "{\"error\":\"nested settings batch marker\"}");
        return ESP_OK;
      }
    }
  }

  const TransportSessionEpoch batchSessionEpoch =
      captureTransportSessionEpoch(ctx);
  const bool interactiveBatch = doc["interactive"] | false;
  if (interactiveBatch) {
    String answer = commands.size() == 2 ? commands[1].as<String>() : String();
    answer.trim();
    answer.toLowerCase();
    if (commands.size() != 2 || answer != "yes") {
      httpd_resp_set_status(req, "400 Bad Request");
      httpd_resp_set_type(req, "application/json");
      httpd_resp_sendstr(
          req,
          "{\"error\":\"interactive batch must be [command, yes]\"}");
      return ESP_OK;
    }
    // /api/cli/batch is normally a passive machine endpoint. This narrowly
    // classified two-command form is a deliberate human interaction and must
    // refresh the exact cookie session's idle clock before the prompt begins.
    // Stateless Basic Auth cannot own an interactive CliMode.
    if (!ctx.sid.length() || batchSessionEpoch == 0 ||
        !webNoteSessionInteraction(ctx.sid, batchSessionEpoch)) {
      httpd_resp_set_status(req, "401 Unauthorized");
      httpd_resp_set_type(req, "application/json");
      httpd_resp_sendstr(
          req,
          "{\"ok\":false,\"error\":\"stateful_web_session_required\"}");
      return ESP_OK;
    }
  }

  // Install cleanup only after every pre-execution validation return. From
  // here onward the guard precedes the first queue publication.
  const uint32_t settingsBatchId =
      wrappedSettingsBatch ? allocateSettingsWriteBatchId() : 0;
  SettingsBatchRequestCleanup settingsBatchCleanup(settingsBatchId);

  // Retain replies directly in the PSRAM-backed response, not a second list
  // of ordinary-heap Strings. ArduinoJson owns each appended String's text.
  PSRAM_JSON_DOC(respDoc);
  respDoc["ok"] = false;
  respDoc["count"] = 0;
  JsonArray results = respDoc["results"].to<JsonArray>();
  // Indexes into results[] of the commands the executor reported as failed,
  // so that a page does not have to judge a reply by its text.
  JsonArray failed = respDoc["failed"].to<JsonArray>();
  bool resultsBuffered =
      !results.isNull() && !failed.isNull() && !respDoc.overflowed();
  bool batchCommandsCompleted = true;
  bool batchBudgetReached = false;
  bool terminalSettingsSaveConfirmed = false;
  bool batchSessionStillLive =
      !ctx.sid.length() ||
      transportSessionEpochIsLive(SOURCE_WEB, batchSessionEpoch);

  int count = 0;
  // The budget starts once the first command is done, so time spent queued
  // behind other work on cmd_exec does not count against a page's batch.
  uint32_t batchStartMs = 0;
  for (JsonVariant v : doc["commands"].as<JsonArray>()) {
    if (!batchSessionStillLive) break;
    if (count == 1 && batchStartMs == 0) batchStartMs = millis() | 1u;
    if (count > 1 && millis() - batchStartMs > kCliBatchBudgetMs) {
      batchCommandsCompleted = false;
      batchBudgetReached = true;
      if (resultsBuffered &&
          (!results.add("Error: batch time limit reached; the remaining commands were not run") ||
           !failed.add(static_cast<uint32_t>(results.size() - 1)))) {
        resultsBuffered = false;
      }
      break;
    }
    String cmd = v.as<String>();
    cmd.trim();
    if (cmd.length() == 0) {
      if (resultsBuffered && !results.add("")) resultsBuffered = false;
      continue;
    }

    appendCommandToFeed("web", redactCmdForAudit(cmd), ctx.user, ctx.ip);

    Command uc;
    uc.line = cmd;
    uc.ctx = makeWebCommandContext(req, ctx);
    uc.ctx.settingsBatchId = settingsBatchId;
    uc.ctx.transportSessionEpoch = batchSessionEpoch;
    if (!interactiveBatch) {
      uc.ctx.behaviorFlags |= COMMAND_CONTEXT_MODE_INDEPENDENT;
    }

    String out;
    bool commandCompleted = false;
    const bool commandSucceeded =
        submitAndExecuteSync(uc, out, &commandCompleted);
    if (!commandCompleted) {
      batchCommandsCompleted = false;
      if (out.length() == 0) {
        out = "Error: command was not accepted by the executor";
      }
    }
    if (wrappedSettingsBatch &&
        cliBatchCommandEquals(v, "savesettings") && commandCompleted &&
        commandSucceeded &&
        settingsSaveOutputConfirmed(out)) {
      terminalSettingsSaveConfirmed = true;
    }
    batchSessionStillLive =
        !ctx.sid.length() ||
        transportSessionEpochIsLive(SOURCE_WEB, batchSessionEpoch);
    if (!batchSessionStillLive) {
      // Do not retain earlier results after this cookie generation loses
      // authority; a later command in the batch may have revoked it.
      results.clear();
      failed.clear();
      if (resultsBuffered &&
          !results.add("Error: web session changed before command result delivery.")) {
        resultsBuffered = false;
      }
      break;
    }
    String redacted = redactWebCommandResult(out);
    if (!cliModeOwnedBySession(ctx.transport, batchSessionEpoch)) {
      broadcastOutput(webSharedCommandResult(redacted, ctx), uc.ctx);
    }
    // Preserve private STT only for this live cookie-session response; shared
    // broadcasts above keep the constant redaction. Other output retains the
    // existing credential/unknown-command redaction. Later revocation clears
    // every accumulated response before the HTTP send.
    const String directOut = redactWebCommandResult(
        out, batchSessionStillLive && ctx.sid.length() != 0);
    if (resultsBuffered && !results.add(directOut)) resultsBuffered = false;
    const bool commandFailed = !commandCompleted || !commandSucceeded;
    if (commandFailed && resultsBuffered &&
        !failed.add(static_cast<uint32_t>(results.size() - 1))) {
      resultsBuffered = false;
    }

    count++;

    // If the command killed the HTTP server (e.g. closewifi), bail out
    if (server == NULL) break;

    // An interactive pair whose command was refused, or did not open a
    // confirmation prompt, ends here: the answer is not run as a command of
    // its own, and its slot repeats the command's reply.
    if (interactiveBatch && count == 1 &&
        (!commandSucceeded ||
         !cliModeOwnedBySession(ctx.transport, batchSessionEpoch))) {
      if (resultsBuffered && !results.add(directOut)) resultsBuffered = false;
      if (commandFailed && resultsBuffered &&
          !failed.add(static_cast<uint32_t>(results.size() - 1))) {
        resultsBuffered = false;
      }
      break;
    }

    vTaskDelay(pdMS_TO_TICKS(2));
  }

  if (terminalSettingsSaveConfirmed) {
    // The user's last command already closed and durably flushed this exact
    // request token. Avoid turning the safety finalizer into a second ALL-file
    // write; abnormal/timeout paths remain armed and executor-ordered.
    settingsBatchCleanup.disarmAfterConfirmedTerminalSave();
  }
  const bool settingsBatchFinalized = settingsBatchCleanup.finish();

  // If server was destroyed by a command, req is dangling — skip response
  if (server == NULL) return ESP_OK;

  // Close the tiny window between the final command's check and response
  // serialization. Never send accumulated command data to an invalidated
  // cookie request.
  batchSessionStillLive =
      batchSessionStillLive &&
      (!ctx.sid.length() ||
       transportSessionEpochIsLive(SOURCE_WEB, batchSessionEpoch));
  if (!batchSessionStillLive) {
    webSendSessionChanged(req);
    return ESP_OK;
  }

  // Build response: {"ok":true,"count":N,"results":["out0","out1",...],"failed":[i,...]}
  // Use ArduinoJson to safely serialize the output strings (handles escaping)
  respDoc["ok"] = settingsBatchFinalized && batchCommandsCompleted;
  if (!settingsBatchFinalized) {
    // Be conservative at the HTTP boundary. The executor command or expiry
    // fallback may still complete, but the client must not be told durability
    // is confirmed while finalization is pending.
    respDoc["error"] = "settings_batch_finalize_pending";
  } else if (batchBudgetReached) {
    respDoc["error"] = "batch_time_limit";
  } else if (!batchCommandsCompleted) {
    // Preserve the established endpoint contract: an executor-completed
    // command-level error stays in its result slot while top-level `ok`
    // remains true. Only admission failure/timeout is batch-level uncertainty.
    respDoc["error"] = "batch_executor_unconfirmed";
  }
  respDoc["count"] = count;
  httpd_resp_set_type(req, "application/json");
  if (!resultsBuffered || respDoc.overflowed()) {
    // Commands may already have run. Report response failure only after the
    // existing cleanup and session checks; never send partial results as OK.
    httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"batch_response_oom\"}");
    return ESP_OK;
  }
  String respStr;
  serializeJson(respDoc, respStr);
  if (ctx.sid.length() &&
      !transportSessionEpochIsLive(SOURCE_WEB, batchSessionEpoch)) {
    respStr = String();
    webSendSessionChanged(req);
    return ESP_OK;
  }
  httpd_resp_sendstr(req, respStr.c_str());
  return ESP_OK;
}

// httpd_ssl_start copies both PEMs (IDF 5.5.5), so the key is wiped as soon as
// the server is up; the cert is kept for the expiry check.
#if ENABLE_HTTPS
static String sHttpsCertData;
static String sHttpsKeyData;
#endif

// Why the last startHttpServer() left the server off (a string literal), or
// null. openhttp reads it for its reply.
static const char* sWebStartFailure = nullptr;
const char* webServerStartFailure() { return sWebStartFailure; }

#if ENABLE_HTTPS
// HTTPS is on but cannot start: the server stays off (owner decision, ARTEX
// #16: no silent plain-HTTP fallback). Say so everywhere a user might look,
// with the fix that works without the web UI.
static void webHttpsStartFailed(const char* why, const char* code) {
  sWebStartFailure = why;
  logSystemEvent("HTTP", "HTTPS start failed (%s); web server left off", why);
  BROADCAST_PRINTF("Error: HTTPS is on but could not start (%s). The web UI is OFF. "
                   "Fix over serial or the OLED: 'certgen' then 'openhttp', "
                   "or 'httpsenabled 0' then 'openhttp' (or reboot).", why);
#if ENABLE_OLED_DISPLAY
  oledToastShow("Web UI off: HTTPS failed. Run certgen + openhttp, or httpsenabled 0",
                15000, OledUiIcon::ERROR);
#endif
  // Its own kind: http_server_stopped would fire automations for a server
  // that never started, on every WiFi join that retries it.
  systemEventPost(SYSEVT_HTTPS_START_FAILED, "https", code);
}

// --- Port 80 while HTTPS runs: redirect only --------------------------------
// A second, minimal httpd that answers every request with 308 to the same path
// on https://. It serves nothing else, starts only after the HTTPS server is up
// and stops with it (httpServerStopFinish).
static httpd_handle_t sHttpsRedirectServer = nullptr;
static char* sHttpsRedirectLocation = nullptr;  // only the redirect task writes it
// "https://" + host + URI (CONFIG_HTTPD_MAX_URI_LEN) + NUL.
static constexpr size_t kHttpsRedirectHostMax = 128;
static constexpr size_t kHttpsRedirectLocationSize = 8 + kHttpsRedirectHostMax + CONFIG_HTTPD_MAX_URI_LEN + 1;

static esp_err_t handleHttpsRedirect(httpd_req_t* req) {
  char host[kHttpsRedirectHostMax];
  host[0] = '\0';
  const size_t hostLen = httpd_req_get_hdr_value_len(req, "Host");
  if (hostLen > 0 && hostLen < sizeof(host) &&
      httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
    // A host name or IP only: anything else falls back to the device IP, so
    // the Location header carries nothing the client did not need.
    for (const char* c = host; *c; ++c) {
      if (!isalnum((unsigned char)*c) && !strchr(".-:[]", *c)) { host[0] = '\0'; break; }
    }
    // Drop a ":80" style port; HTTPS is on the default port 443.
    char* bracket = strchr(host, ']');
    char* colon = strchr(bracket ? bracket : host, ':');
    if (colon && (bracket || !strchr(colon + 1, ':'))) *colon = '\0';
  } else {
    host[0] = '\0';
  }
  if (!host[0]) snprintf(host, sizeof(host), "%s", netLocalIpText().c_str());
  const char* path = (req->uri[0] == '/') ? req->uri : "/";
  snprintf(sHttpsRedirectLocation, kHttpsRedirectLocationSize, "https://%s%s", host, path);
  httpd_resp_set_status(req, "308 Permanent Redirect");
  httpd_resp_set_hdr(req, "Location", sHttpsRedirectLocation);
  // Not cached: after 'httpsenabled 0' port 80 serves the UI again.
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, nullptr, 0);
}

static void httpsRedirectStart() {
  if (sHttpsRedirectServer) return;
  if (!sHttpsRedirectLocation) {
    sHttpsRedirectLocation = (char*)ps_alloc(kHttpsRedirectLocationSize, AllocPref::PreferPsram,
                                             "https.redirect.loc");
  }
  if (!sHttpsRedirectLocation) {
    WARN_WEBF("Port 80 redirect not started: %u-byte buffer allocation failed",
              (unsigned)kHttpsRedirectLocationSize);
    return;
  }
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  // The HTTPS server's control socket is on ESP_HTTPD_DEF_CTRL_PORT + 1
  // (HTTPD_SSL_CONFIG_DEFAULT), so this one keeps the plain default; sharing
  // a port made this start fail (seen on a XIAO S3, 2026-12-15).
  cfg.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT;
  cfg.max_uri_handlers = 6;  // one wildcard URI per method below
  // One client socket (+3 internal): the 308 answer is immediate, and an LRU
  // purge only ends a connection that already has its answer.
  cfg.max_open_sockets = 1;
  cfg.lru_purge_enable = true;
  cfg.stack_size = 4096;
  cfg.core_id = PRO_CORE;
  cfg.task_priority = TASK_PRIORITY_NORMAL;
  cfg.recv_wait_timeout = 5;
  cfg.send_wait_timeout = 5;
  cfg.uri_match_fn = httpd_uri_match_wildcard;
  if (httpd_start(&sHttpsRedirectServer, &cfg) != ESP_OK) {
    sHttpsRedirectServer = nullptr;
    broadcastOutput("WARNING: port 80 redirect to HTTPS did not start (HTTPS on 443 still runs)");
    return;
  }
  // Per method rather than HTTP_ANY, whose INT_MAX does not fit the C++ enum.
  static const httpd_method_t kRedirectMethods[] = {HTTP_GET, HTTP_HEAD, HTTP_POST,
                                                    HTTP_PUT, HTTP_DELETE, HTTP_OPTIONS};
  for (const httpd_method_t method : kRedirectMethods) {
    // httpd_register_uri_handler copies the entry.
    const httpd_uri_t redirect = {.uri = "/*", .method = method,
                                  .handler = handleHttpsRedirect, .user_ctx = NULL};
    httpd_register_uri_handler(sHttpsRedirectServer, &redirect);
  }
  broadcastOutput("Port 80 redirects to HTTPS");
}

// The redirect handler never waits on cmd_exec, so this stop cannot deadlock.
static void httpsRedirectStop() {
  if (sHttpsRedirectServer) {
    httpd_stop(sHttpsRedirectServer);
    sHttpsRedirectServer = nullptr;
  }
}
#endif

bool webHttpsRedirectRunning() {
#if ENABLE_HTTPS
  return sHttpsRedirectServer != nullptr;
#else
  return false;
#endif
}

static bool ensureWebRuntimeBuffers() {
  if (!gJsonResponseMutex) {
    gJsonResponseMutex = xSemaphoreCreateMutex();
  }
  if (!gJsonResponseMutex) {
    ERROR_WEBF("Cannot start HTTP server: JSON response mutex allocation failed");
    return false;
  }

  if (!gJsonResponseBuffer) {
    gJsonResponseBuffer =
        (char*)ps_alloc(JSON_RESPONSE_SIZE, AllocPref::PreferPsram, "json.resp.buf");
  }
  if (!gJsonResponseBuffer) {
    ERROR_WEBF("Cannot start HTTP server: %u-byte JSON response buffer allocation failed",
               (unsigned)JSON_RESPONSE_SIZE);
    return false;
  }

  // The log mirror is optional: all pages and APIs except the live CLI history
  // remain useful if this smaller allocation fails.
  if (!gWebMirror.buf && gWebMirrorCap > 0) {
    gWebMirror.init(gWebMirrorCap);
    if (!gWebMirror.buf) {
      WARN_WEBF("Web CLI history disabled: %u-byte mirror allocation failed",
                (unsigned)gWebMirrorCap);
    }
  }
  return true;
}

void startHttpServer() {
  // First, so an earlier HTTPS reason is not reported for a later
  // out-of-memory failure below.
  sWebStartFailure = nullptr;

  // Claim the large shared response buffer only when the server is requested.
  // Compiled-but-disabled HTTP builds therefore keep the 64 KB available.
  if (!ensureWebRuntimeBuffers()) {
    return;
  }

  // Load persistent IP ban list before accepting any connections
  loadIpBans();

#if ENABLE_HTTPS
  // httpsEnabled means HTTPS or nothing: a start failure leaves the web server
  // off (webHttpsStartFailed) instead of serving the same UI in plain text.
  if (gSettings.httpsEnabled) {
    if (!filesystemReady) {
      webHttpsStartFailed("filesystem not ready, no certificate readable", "no_filesystem");
      return;
    }
    // A cross-device restore keeps httpsEnabled but not the certificate.
    // Generate one only when both files are missing, never over a pair that
    // failed to read.
    bool certFilesPresent = false;
    {
      const AuthContext certAuth = VFS::systemAuth(VFS::Scopes::CERTS, "web.https.cert.check");
      if (!VFS::existsGuarded(kHttpsCertPath, certAuth) &&
          !VFS::existsGuarded(kHttpsKeyPath, certAuth)) {
        broadcastOutput("HTTPS enabled but no certificate: generating one");
        const char* genReply = cmd_certgen(String());
        if (genReply && strncmp(genReply, "Error", 5) == 0) broadcastOutput(genReply);
      }
      certFilesPresent = VFS::existsGuarded(kHttpsCertPath, certAuth) &&
                         VFS::existsGuarded(kHttpsKeyPath, certAuth);
    }
    if (!certFilesPresent) {
      webHttpsStartFailed("certificate or key missing", "cert_missing");
      return;
    }
    const bool certsOk = webLoadHttpsCertPair(sHttpsCertData, sHttpsKeyData, "web.https.cert.load");

    if (certsOk) {
      httpd_ssl_config_t sslConfig = HTTPD_SSL_CONFIG_DEFAULT();
      // Full feature builds register ~110 URI handlers (pages + APIs + CORS
      // preflights). The default 100 silently drops later registrations —
      // historically that meant /api/backup OPTIONS never attached and the
      // migration tool's CORS preflight got 405 Method Not Allowed.
      sslConfig.httpd.max_uri_handlers = 160;
      sslConfig.httpd.lru_purge_enable = true;
      // Stack arg is in WORDS (see sizing notes on the plain HTTP
      // path below). 11059 words = 44 KB. Peak under HTTPS load
      // (HTTP request handling ~18 KB + mbedtls TLS handshake
      // ~8–12 KB) is ~30 KB → 44 KB leaves ~14 KB headroom.
      sslConfig.httpd.stack_size = 11059;
      // Placement: see the plain HTTP path below. The IDF defaults are
      // priority 5 with no affinity.
      sslConfig.httpd.core_id = PRO_CORE;
      sslConfig.httpd.task_priority = TASK_PRIORITY_NORMAL;
      sslConfig.httpd.recv_wait_timeout = 20;
      sslConfig.httpd.send_wait_timeout = 20;
      // 8 slots: browsers open up to 6 parallel connections per host, and a
      // page also holds 1 persistent SSE (/api/events) socket => 7 steady-state,
      // +1 headroom so a transient extra connection does not force an LRU purge
      // (lru_purge closes a not-yet-serviced connection => the browser sees a
      // reset, mbedtls -0x0050). Requires CONFIG_LWIP_MAX_SOCKETS >= 11
      // (esp_http_server needs max_open_sockets + 3 for listener + 2 control
      // sockets); sdkconfig.defaults sets 20 (port 80 redirect + clients). Raising this
      // without the LWIP bump makes httpd_ssl_start fail (web server left off).
      sslConfig.httpd.max_open_sockets = 8;
      // Enable TLS session tickets (RFC 5077): browser reconnects then resume
      // with a 1-RTT abbreviated handshake instead of a full ~250 ms software
      // ECDHE-ECDSA-P256 handshake (no HW ECC on this part), which is what
      // produced the back-to-back "performing session handshake" spam. mbedtls/
      // esp-tls support is already compiled in (CONFIG_ESP_TLS_SERVER_SESSION_TICKETS),
      // but HTTPD_SSL_CONFIG_DEFAULT() leaves this runtime flag false. Cost is a
      // one-time ~2 KB server-wide (stateless tickets => zero per-connection).
      sslConfig.session_tickets = true;
      sslConfig.servercert = (const uint8_t*)sHttpsCertData.c_str();
      sslConfig.servercert_len = sHttpsCertData.length() + 1;  // Include null terminator (PEM)
      sslConfig.prvtkey_pem = (const uint8_t*)sHttpsKeyData.c_str();
      sslConfig.prvtkey_len = sHttpsKeyData.length() + 1;
      sslConfig.port_secure = 443;

      if (httpd_ssl_start(&server, &sslConfig) == ESP_OK) {
        secureClearString(sHttpsKeyData);  // the server holds its own copy
        gServerIsHttps = true;
        broadcastOutput("HTTPS server started on port 443");

        // Check certificate expiry on boot
        {
          mbedtls_x509_crt crt;
          mbedtls_x509_crt_init(&crt);
          if (mbedtls_x509_crt_parse(&crt, (const unsigned char*)sHttpsCertData.c_str(), sHttpsCertData.length() + 1) == 0) {
            time_t now = time(NULL);
            if (Clock::isValidEpoch(now)) {  // Only check if time is set; System_Clock owns that question
              // An X.509 validity time is UTC (mktime read it as local time).
              const time_t expTime = (time_t)clockcore::epochFromCivilUtc(
                  crt.valid_to.year, crt.valid_to.mon, crt.valid_to.day,
                  crt.valid_to.hour, crt.valid_to.min, crt.valid_to.sec);
              if (expTime <= now) {
                broadcastOutput("WARNING: HTTPS certificate has EXPIRED!");
              } else {
                int daysLeft = (int)((expTime - now) / 86400);
                if (daysLeft <= 30) {
                  char warnBuf[80];
                  snprintf(warnBuf, sizeof(warnBuf), "WARNING: HTTPS certificate expires in %d days!", daysLeft);
                  broadcastOutput(warnBuf);
                }
              }
            }
          }
          mbedtls_x509_crt_free(&crt);
        }

        goto register_handlers;
      }
      sHttpsCertData = "";
      secureClearString(sHttpsKeyData);
      webHttpsStartFailed("TLS server did not start", "ssl_start_failed");
      return;
    }
    webHttpsStartFailed("certificate unreadable or key does not match it", "cert_mismatch");
    return;
  }
#endif

  // Plain HTTP (httpsEnabled off, or HTTPS not in this build)
  {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // See HTTPS path comment above — keep both servers at the same budget.
    config.max_uri_handlers = 160;
    config.lru_purge_enable = true;
    // Stack arg is in WORDS (4 bytes) — NOT bytes, despite what the
    // ESP-IDF docs imply. The historical "11059 ≈ 11KB" comment was
    // wrong: 11059 words = 44 KB.
    //
    // This is the plain HTTP path — only reached when httpsEnabled is
    // off (an HTTPS start failure leaves the server off instead). Plain
    // HTTP doesn't pay the mbedtls handshake cost, so we can be tighter
    // here than the HTTPS path above.
    //
    // Measured peak under live HTTP load (login + JSON APIs + settings
    // writes): ~18 KB. 7680 words = 30 KB leaves ~12 KB headroom (40%).
    // If you ever upload HTTPS certs and reboot, the HTTPS branch
    // runs with its own larger stack — this value is only in effect
    // when running unencrypted.
    config.stack_size = 7680;
    // Placement (both servers): core 0 with the radio and I/O paths it
    // serves, at priority 3, below the priority-5 real-time paths (ESP-NOW,
    // microphone capture, speech recognition) and the priority-4 ring owner.
    // The IDF defaults are priority 5 with no affinity, which let a handler
    // delay those paths whenever the scheduler put it on their core.
    // The main loop and cmd_exec run on core 0 at priority 1, so handler CPU
    // time still runs before them; a handler that blocks on a socket, a
    // semaphore or the filesystem lets them run.
    config.core_id = PRO_CORE;
    config.task_priority = TASK_PRIORITY_NORMAL;
    config.recv_wait_timeout = 30;  // 30 second timeout for large uploads
    config.send_wait_timeout = 30;  // 30 second timeout for large responses
    // Note: max header length is set via CONFIG_HTTPD_MAX_REQ_HDR_LEN in sdkconfig
    esp_err_t httpStartErr = httpd_start(&server, &config);
    if (httpStartErr != ESP_OK) {
      logSystemEvent("HTTP", "web server FAILED to start: %s (err=%d)", esp_err_to_name(httpStartErr), (int)httpStartErr);
      broadcastOutput("Error: Failed to start HTTP server");
      return;
    }
    gServerIsHttps = false;
    broadcastOutput("HTTP server started on port 80");
  }

#if ENABLE_HTTPS
register_handlers:
#endif

  // Define URIs
  static const httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = handleRoot, .user_ctx = NULL };
  static const httpd_uri_t loginGet = { .uri = "/login", .method = HTTP_GET, .handler = handleLogin, .user_ctx = NULL };
  static const httpd_uri_t loginPost = { .uri = "/login", .method = HTTP_POST, .handler = handleLogin, .user_ctx = NULL };
  static const httpd_uri_t logout = { .uri = "/logout", .method = HTTP_GET, .handler = handleLogout, .user_ctx = NULL };
  static const httpd_uri_t ping = { .uri = "/api/ping", .method = HTTP_GET, .handler = handlePing, .user_ctx = NULL };
  static const httpd_uri_t dash = { .uri = "/dashboard", .method = HTTP_GET, .handler = handleDashboard, .user_ctx = NULL };
  static const httpd_uri_t passwordChangeGet = { .uri = "/account/password-change", .method = HTTP_GET, .handler = handlePasswordChangePage, .user_ctx = NULL };
  static const httpd_uri_t passwordChangePost = { .uri = "/account/password-change", .method = HTTP_POST, .handler = handlePasswordChangePage, .user_ctx = NULL };
  static const httpd_uri_t settingsPage = { .uri = "/settings", .method = HTTP_GET, .handler = handleSettingsPage, .user_ctx = NULL };
  static const httpd_uri_t settingsGet = { .uri = "/api/settings", .method = HTTP_GET, .handler = handleSettingsGet, .user_ctx = NULL };
  static const httpd_uri_t settingsSchema = { .uri = "/api/settings/schema", .method = HTTP_GET, .handler = handleSettingsSchema, .user_ctx = NULL };
  static const httpd_uri_t userSettingsGet = { .uri = "/api/user/settings", .method = HTTP_GET, .handler = handleUserSettingsGet, .user_ctx = NULL };
  static const httpd_uri_t userSettingsSet = { .uri = "/api/user/settings", .method = HTTP_POST, .handler = handleUserSettingsSet, .user_ctx = NULL };
  static const httpd_uri_t devicesGet = { .uri = "/api/devices", .method = HTTP_GET, .handler = handleDeviceRegistryGet, .user_ctx = NULL };
  static const httpd_uri_t buildConfig = { .uri = "/api/buildconfig", .method = HTTP_GET, .handler = handleBuildConfig, .user_ctx = NULL };
  static const httpd_uri_t apiEvents = { .uri = "/api/events", .method = HTTP_GET, .handler = handleEvents, .user_ctx = NULL };
  static const httpd_uri_t apiEventsKinds = { .uri = "/api/events/kinds", .method = HTTP_GET, .handler = handleEventsKinds, .user_ctx = NULL };
  static const httpd_uri_t apiLoggingStatus = { .uri = "/api/logging/status", .method = HTTP_GET, .handler = handleLoggingStatus, .user_ctx = NULL };
  static const httpd_uri_t apiDebugFlags = { .uri = "/api/debug/flags", .method = HTTP_GET, .handler = handleDebugFlags, .user_ctx = NULL };
  static const httpd_uri_t filesPage = { .uri = "/files", .method = HTTP_GET, .handler = handleFilesPage, .user_ctx = NULL };
  static const httpd_uri_t filesList = { .uri = "/api/files/list", .method = HTTP_GET, .handler = handleFilesList, .user_ctx = NULL };
  static const httpd_uri_t filesStats = { .uri = "/api/files/stats", .method = HTTP_GET, .handler = handleFilesStats, .user_ctx = NULL };
  static const httpd_uri_t filesCreate = { .uri = "/api/files/create", .method = HTTP_POST, .handler = handleFilesCreate, .user_ctx = NULL };
  static const httpd_uri_t filesView = { .uri = "/api/files/view", .method = HTTP_GET, .handler = handleFileView, .user_ctx = NULL };
  static const httpd_uri_t filesRead = { .uri = "/api/files/read", .method = HTTP_GET, .handler = handleFileRead, .user_ctx = NULL };
  static const httpd_uri_t filesWrite = { .uri = "/api/files/write", .method = HTTP_POST, .handler = handleFileWrite, .user_ctx = NULL };
  static const httpd_uri_t filesUpload = { .uri = "/api/files/upload", .method = HTTP_POST, .handler = handleFileUpload, .user_ctx = NULL };
  static const httpd_uri_t iconGet = { .uri = "/api/icon", .method = HTTP_GET, .handler = handleIconGet, .user_ctx = NULL };
  static const httpd_uri_t iconTestPage = { .uri = "/icons/test", .method = HTTP_GET, .handler = handleIconTestPage, .user_ctx = NULL };
  static const httpd_uri_t loggingPage = { .uri = "/logging", .method = HTTP_GET, .handler = handleLoggingPage, .user_ctx = NULL };
  static const httpd_uri_t cliPage = { .uri = "/cli", .method = HTTP_GET, .handler = handleCliPage, .user_ctx = NULL };
  static const httpd_uri_t cliCmd = { .uri = "/api/cli", .method = HTTP_POST, .handler = handleCliCommand, .user_ctx = NULL };
  static const httpd_uri_t cliBatch = { .uri = "/api/cli/batch", .method = HTTP_POST, .handler = handleCliBatch, .user_ctx = NULL };
  static const httpd_uri_t logsGet = { .uri = "/api/cli/logs", .method = HTTP_GET, .handler = handleLogs, .user_ctx = NULL };
#if ENABLE_AUTOMATION
  static const httpd_uri_t automationsPage = { .uri = "/automations", .method = HTTP_GET, .handler = handleAutomationsPage, .user_ctx = NULL };
#endif
  static const httpd_uri_t systemStatus = { .uri = "/api/system", .method = HTTP_GET, .handler = handleSystemStatus, .user_ctx = NULL };
  // Sessions (admin)
  static const httpd_uri_t sessionsList = { .uri = "/api/sessions", .method = HTTP_GET, .handler = handleSessionsList, .user_ctx = NULL };
  static const httpd_uri_t adminSessionsList = { .uri = "/api/admin/sessions", .method = HTTP_GET, .handler = handleSessionsList, .user_ctx = NULL };
#if ENABLE_AUTOMATION
  static const httpd_uri_t automationsGet = { .uri = "/api/automations", .method = HTTP_GET, .handler = handleAutomationsGet, .user_ctx = NULL };
  static const httpd_uri_t automationsExport = { .uri = "/api/automations/export", .method = HTTP_GET, .handler = handleAutomationsExport, .user_ctx = NULL };
#endif
  static const httpd_uri_t regPage = { .uri = "/register", .method = HTTP_GET, .handler = handleRegisterPage, .user_ctx = NULL };
  static const httpd_uri_t regSubmit = { .uri = "/register/submit", .method = HTTP_POST, .handler = handleRegisterSubmit, .user_ctx = NULL };
  static const httpd_uri_t adminPending = { .uri = "/api/admin/pending", .method = HTTP_GET, .handler = handleAdminPending, .user_ctx = NULL };
  static const httpd_uri_t adminApprove = { .uri = "/api/admin/approve", .method = HTTP_POST, .handler = handleAdminApproveUser, .user_ctx = NULL };
  static const httpd_uri_t adminDeny = { .uri = "/api/admin/reject", .method = HTTP_POST, .handler = handleAdminDenyUser, .user_ctx = NULL };
  // Browser icon handlers (silence 404 warnings)
  static const httpd_uri_t favicon = { .uri = "/favicon.ico", .method = HTTP_GET, .handler = handleBrowserIcon, .user_ctx = NULL };
  static const httpd_uri_t appleTouchIcon = { .uri = "/apple-touch-icon.png", .method = HTTP_GET, .handler = handleBrowserIcon, .user_ctx = NULL };
  static const httpd_uri_t appleTouchIconPre = { .uri = "/apple-touch-icon-precomposed.png", .method = HTTP_GET, .handler = handleBrowserIcon, .user_ctx = NULL };

  // Register
  httpd_register_uri_handler(server, &favicon);
  httpd_register_uri_handler(server, &appleTouchIcon);
  httpd_register_uri_handler(server, &appleTouchIconPre);
  httpd_register_uri_handler(server, &root);
  httpd_register_uri_handler(server, &loginGet);
  httpd_register_uri_handler(server, &loginPost);
  httpd_register_uri_handler(server, &logout);
  httpd_register_uri_handler(server, &ping);
  // Migration CORS/backup early — these must not lose slots to later page
  // handlers, or the browser preflight (OPTIONS /api/backup) 405s and the
  // migration tool reports a CORS error.
#if ENABLE_MIGRATION_TOOL
  registerMigrationBackupHandler(server);
  registerPingOptionsHandler(server);
#endif
  httpd_register_uri_handler(server, &dash);
  httpd_register_uri_handler(server, &passwordChangeGet);
  httpd_register_uri_handler(server, &passwordChangePost);
  httpd_register_uri_handler(server, &settingsPage);
  httpd_register_uri_handler(server, &settingsGet);
  httpd_register_uri_handler(server, &settingsSchema);
  httpd_register_uri_handler(server, &userSettingsGet);
  httpd_register_uri_handler(server, &userSettingsSet);
  httpd_register_uri_handler(server, &devicesGet);
  httpd_register_uri_handler(server, &buildConfig);
  httpd_register_uri_handler(server, &filesPage);
  httpd_register_uri_handler(server, &filesList);
  httpd_register_uri_handler(server, &filesStats);
  httpd_register_uri_handler(server, &filesCreate);
  httpd_register_uri_handler(server, &filesView);
  httpd_register_uri_handler(server, &filesRead);
  httpd_register_uri_handler(server, &filesWrite);
  httpd_register_uri_handler(server, &filesUpload);
  httpd_register_uri_handler(server, &iconGet);
  registerWebAssetHandlers(server);
  httpd_register_uri_handler(server, &iconTestPage);
  httpd_register_uri_handler(server, &loggingPage);
 #if ENABLE_WEB_MAPS
  registerMapsHandlers(server);
 #endif
  registerEdgeImpulseHandlers(server);
  registerEspSrHandlers(server);
  httpd_register_uri_handler(server, &cliPage);
  httpd_register_uri_handler(server, &cliCmd);
  httpd_register_uri_handler(server, &logsGet);
  
  // Module registration functions (sensors, bluetooth, esp-now, games, speech)
 #if ENABLE_WEB_SENSORS
  registerSensorHandlers(server);
 #else
  // Sensors not compiled — register stub so dashboard gets 200 + sensorsDisabled:true instead of 404
  static const httpd_uri_t sensorsStatusStub = { .uri = "/api/sensors/status", .method = HTTP_GET, .handler = handleSensorsStatusStub, .user_ctx = NULL };
  httpd_register_uri_handler(server, &sensorsStatusStub);
 #endif
 #if ENABLE_WEB_BLUETOOTH
  registerBluetoothHandlers(server);
 #endif
 #if ENABLE_WEB_SPEECH
  registerSpeechPageHandlers(server);
 #endif
 #if ENABLE_WEB_ESPNOW
  registerEspNowHandlers(server);
 #endif
 #if ENABLE_WEB_BOND
  registerBondHandlers(server);
 #endif
 #if ENABLE_WEB_MQTT
  registerMqttHandlers(server);
 #endif
 #if ENABLE_WEB_BATTERY
  registerBatteryHandlers(server);
 #endif
 #if ENABLE_WEB_POWER
  registerPowerHandlers(server);
 #endif
 #if ENABLE_WEB_R1_HEALTH
  registerR1HealthHandlers(server);
 #endif
 #if ENABLE_WEB_GAME_DARKROOM
  registerDarkRoomHandlers(server);
 #endif
 #if ENABLE_LLM_BACKEND
  registerLlmHandlers(server);
 #endif
  
  // SSE events endpoint for server-driven notices
  httpd_register_uri_handler(server, &apiEvents);
  httpd_register_uri_handler(server, &apiEventsKinds);
  httpd_register_uri_handler(server, &apiLoggingStatus);
  httpd_register_uri_handler(server, &apiDebugFlags);
  httpd_register_uri_handler(server, &systemStatus);
  // Sessions endpoints
  httpd_register_uri_handler(server, &sessionsList);
  httpd_register_uri_handler(server, &adminSessionsList);
#if ENABLE_AUTOMATION
  httpd_register_uri_handler(server, &automationsPage);
  httpd_register_uri_handler(server, &automationsGet);
  httpd_register_uri_handler(server, &automationsExport);
#endif
  httpd_register_uri_handler(server, &regPage);
  httpd_register_uri_handler(server, &regSubmit);
  httpd_register_uri_handler(server, &adminPending);
  httpd_register_uri_handler(server, &adminApprove);
  httpd_register_uri_handler(server, &adminDeny);
  httpd_register_uri_handler(server, &cliBatch);

  // Migration tool endpoints are registered earlier (with /api/ping) so their
  // OPTIONS CORS preflights always get URI slots. /api/restore is still only
  // registered dynamically during FTS "Import from Backup".
  
  // Enable web output when server starts
  gOutputFlags |= MSG_ROUTE_WEB;
  // A real server restart is a new routing incarnation. Retained cookie
  // sessions receive fresh boot-local command generations; queued work from
  // the stopped server remains permanently fenced out.
  webRepublishLiveSessionEpochs();
  
#if ENABLE_HTTPS
  if (gServerIsHttps) httpsRedirectStart();
#endif

  broadcastOutput(gServerIsHttps ? "HTTPS server started" : "HTTP server started");
  // Positive counterpart to the start-failed events above: records the
  // security posture the server ACTUALLY came up with.
  logSystemEvent("HTTP", "web server started (%s on port %d)",
                 gServerIsHttps ? "HTTPS" : "plain HTTP", gServerIsHttps ? 443 : 80);
  systemEventPost(SYSEVT_HTTP_SERVER_STARTED, gServerIsHttps ? "https" : "http",
                  gServerIsHttps ? "443" : "80");
}

// Web Mirror Buffer moved to WebCore_Utils.cpp

#endif // ENABLE_HTTP_SERVER
