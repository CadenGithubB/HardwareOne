// =============================================================================
// G2 glasses — "ESP-NOW App" page implementation
// =============================================================================
// See header for the contract. This page surfaces ESP-NOW actions on the
// lens (send / broadcast / ping / per-peer detail / stats). State-mutating
// taps route through g2SubmitHijackCommand so they run on cmd_exec
// with the glasses user's auth identity (same path the Network page uses).
// Ping is the one exception — it uses the espnowAppPing* API in
// System_ESPNow.h to time the HEARTBEAT+ACK round-trip directly.

#include "G2_Page_ESPNow.h"
#include "System_DeviceName.h"  // devicename::kMaxLen (the device name's 31 bytes)
#include "System_ESPNow_RemoteCmdCore.h"  // a remote command result that came late (Outcome::Late)

#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES

#include "G2_Glasses.h"
#include "G2_Page_Common.h"       // TextPager + paging ops (shared text viewer)
#include "G2_Page_Network.h"      // g2ShowNetworkMenu — used by "Radio Off" jump
#include "G2_Page_TextEntry.h"    // on-glasses keyboard for typed messages
#include "G2_HijackCmd.h"         // G2CmdCookie / g2SubmitHijackCommand / g2BumpMenuGen
#include "System_Debug.h"
#include <new>                    // std::nothrow — RedrawSpec / LensUiJob

#include "System_WiFi.h"
#if ENABLE_WIFI
#include <WiFi.h>
#endif

#if ENABLE_ESPNOW
#include "System_ESPNow.h"
#include "System_ESPNow_HistoryNames.h"  // per-build name cache for chat rows
#include "System_ESPNow_Sensors.h"   // remoteSensorInfoAt + formatRemoteSensorReadable (Bonded Device view)
#include "System_MemUtil.h"          // ps_alloc — chat head-record copy (PSRAM)
#endif

// -----------------------------------------------------------------------------
// Local sub-mode state
// -----------------------------------------------------------------------------

enum EspNowAppSub : uint8_t {
  ESPN_APP_SUB_MAIN        = 0,  // top-level chooser
  ESPN_APP_SUB_PEERS       = 1,  // peer list
  ESPN_APP_SUB_PEER_DETAIL = 2,  // per-peer actions (selected by sSelectedPeer)
  ESPN_APP_SUB_BCAST       = 3,  // broadcast menu (canned + typed)
  ESPN_APP_SUB_STATS       = 4,  // counters + radio info
  ESPN_APP_SUB_INBOX       = 5,  // merged global inbox (chronological)
  ESPN_APP_SUB_PEER_INBOX  = 6,  // per-peer history (uses sSelectedPeer)
  ESPN_APP_SUB_BOND_SENSORS = 7, // list of remote sensors across the bond/mesh
  ESPN_APP_SUB_BOND_DETAIL  = 8, // one remote sensor's live data (gSelSensor*)
};
static EspNowAppSub sSub = ESPN_APP_SUB_MAIN;

// Mirror Network's setNetSub — every transition bumps the menu generation
// so in-flight cmd_exec callbacks compare against this value and drop
// stale redraws. The cookie's targetNetSub slot carries our EspNowAppSub
// value for the same reason (round-tripped through g2SubmitHijackCommand).
static inline void setSub(EspNowAppSub s) {
  if (sSub == s) return;
  sSub = s;
  g2BumpMenuGen();
}

// The back row of a submenu: its label, or in the redraw after a refused
// action (Forget needs a super admin, the radio toggle an admin) the reason
// ("<- Needs a super admin"). One buffer: each render draws one back row and
// the list is deep-copied before the next render.
static const char* espnBackRow(const char* label) {
  EXT_RAM_BSS_ATTR static char row[48];  // PSRAM: deep-copied by g2ShowListPage
  g2LensNoticeBackRow(G2_HIJACK_PAGE_ESPNOW_APP, label, row, sizeof(row));
  return row;
}

// Peer-detail target. Index into gEspNow->devices[]. Set when the user taps
// a row in the peers list; consulted by showPeerDetail / handlers below.
// -1 means "no peer selected" (peer-detail not reachable).
static int sSelectedPeer = -1;

#if ENABLE_ESPNOW
// The Peers list's rows. gEspNow->devices[] also holds this device's own
// entry, which is not a peer and is not listed, so a row is not a devices[]
// index. showPeersMenu records the address each row was drawn for, once the
// lens accepted the list, and handlePeersTap finds that address in devices[]
// again: a tap selects the peer its row named, also when the registry changed
// between the draw and the tap.
// PSRAM .bss: written by the render and read by the tap, both on the lens
// page worker.
static EXT_RAM_BSS_ATTR uint8_t sPeerRowMac[16][6];
static uint8_t sPeerRowCount = 0;
#endif

// Row index of the tappable "Channel" row on the Stats page. Recorded when the
// page is built (its position varies with what's shown) so handleStatsTap can
// tell the channel row from the info-only rows. -1 = not present this render.
static int sStatsChannelRow = -1;

#if ENABLE_ESPNOW
// Bonded Device view — identity of the remote sensor the user drilled into.
// Stored as MAC+type (not a cache index) so the detail view re-finds the live
// entry even if the cache reshuffles or the entry expires between renders.
static uint8_t          sSelSensorMac[6] = {0};
static uint8_t          sSelSensorVia[6] = {0};   // the bond master that forwards it (sSelSensorForwarded)
static bool             sSelSensorForwarded = false;
static RemoteSensorType sSelSensorType   = REMOTE_SENSOR_THERMAL;
#endif

// Forward decls — handlers reference renderers across the file.
static void showMainMenu();
static void showPeersMenu();
static void showPeerDetail();
static void showBroadcastMenu();
static void showStatsMenu();
static void showInboxMenu();
static void showPeerInboxMenu();
static void showBondSensorsMenu();
static void showBondDetailMenu();

// -----------------------------------------------------------------------------
// Tri-state status helpers
// -----------------------------------------------------------------------------
// Three independent states the user cares about:
//   "Radio Off" — WiFi driver itself is down (esp_wifi_set_mode hasn't been
//                 called or was set to WIFI_OFF). ESP-NOW cannot operate.
//   "OFF"       — WiFi up, ESP-NOW subsystem not initialized. Tap to start.
//   "ON"        — gEspNow->initialized. All actions usable.

enum class EspNowAppPhase : uint8_t {
  RadioOff = 0,
  Off      = 1,
  On       = 2,
};

static EspNowAppPhase currentPhase() {
#if ENABLE_WIFI
  wifi_mode_t mode = WiFi.getMode();
  if (mode == WIFI_OFF) return EspNowAppPhase::RadioOff;
#endif
#if ENABLE_ESPNOW
  if (gEspNow && gEspNow->initialized) return EspNowAppPhase::On;
#endif
  return EspNowAppPhase::Off;
}

static const char* phaseLabel(EspNowAppPhase p) {
  switch (p) {
    case EspNowAppPhase::RadioOff: return "ESP-NOW: Radio Off";
    case EspNowAppPhase::Off:      return "ESP-NOW: OFF";
    case EspNowAppPhase::On:       return "ESP-NOW: ON";
  }
  return "ESP-NOW: ?";
}

// Convenience guard for action rows: when ESP-NOW isn't ON, we no-op + log.
// Returns true if the caller should bail.
static bool bailIfNotReady(const char* what) {
  if (currentPhase() != EspNowAppPhase::On) {
    DEBUG_G2F("[G2-ESP-NOW-APP] %s: not ready (phase=%d)",
              what, (int)currentPhase());
    return true;
  }
  return false;
}

#if ENABLE_ESPNOW
// -----------------------------------------------------------------------------
// Inbox helpers — message-count summaries + relative-time formatting
// -----------------------------------------------------------------------------

// Total received messages across every peer's history (the store counts them
// under its lock).
static int countInboxAll() {
  if (!gEspNow || !gEspNow->initialized) return 0;
  return espnowHistoryMessageCount(nullptr);
}

// Messages held for one peer. Returns 0 if no history slot exists yet.
static int countInboxForPeer(const uint8_t* mac) {
  if (!gEspNow || !gEspNow->initialized || !mac) return 0;
  return espnowHistoryMessageCount(mac);
}

// Column width for the chat view. The lens text grid is ~50 cols (G2_GEOM_LARGE);
// keep a small margin. Long messages are hard-wrapped to this width (never
// truncated) and the conversation is paged — see the chat helpers below.
static constexpr int kChatCols = 48;

// Reassembly scratch for chatLogicalLine — multi-fragment text is stitched by
// reqId (see espnowReassembleByReqId). PSRAM; DRAM is tight. Sized for the max
// reassembled message (ESPNOW_TEXT_MAX_LEN-ish) plus the label.
static EXT_RAM_BSS_ATTR char sChatReasm[1152];

// History records carry no name: received rows are labelled with
// espnowHistoryDisplayName (the peer's current name, or the MAC text for an
// unattributed record). One page build (chatBuildPages) resolves each distinct
// peer and kind once through this cache; it is cleared at the start of every
// build so renames show on the next one. Constant-initialised (all zero); used
// only by the page builder, like sInboxRefs.
static EXT_RAM_BSS_ATTR espnowhist::NameCache sChatNames;

// The label of a received row: never empty ("?" only if the resolver ever gave
// ""). Valid until the next chatWho call; callers copy or print it at once.
// Called with no store lock held (after espnowCopyCollapsedHead returned).
static const char* chatWho(const ReceivedTextMessage& head) {
  const char* who = sChatNames.get(head.peerMac, head.isSent, head.unattributed,
      [&head](char* out, size_t cap) { espnowHistoryDisplayName(head, out, cap); });
  return who[0] ? who : "?";
}

// Build the UNWRAPPED, labelled, sanitized text for one collapsed message:
//   sent     -> "me: <text>"
//   received -> "<name>: <text>"
// Multi-fragment messages are reassembled to their FULL text by reqId (parity
// with the web/BLE UIs, which stitch the same way); an incomplete one (missing
// fragments) gets a " ..." suffix. Printable ASCII only (control/non-ASCII would
// break the layout / the protobuf UTF-8 string). No truncation here — the caller
// wraps and pages. `head` is the ref's head record, copied out of the store by
// espnowCopyCollapsedHead.
static void chatLogicalLine(char* out, size_t cap, const CollapsedMsgRef& ref,
                            const ReceivedTextMessage& head) {
  if (!out || cap == 0) return;
  out[0] = '\0';

  const char* body   = head.message;   // single-frame: the record's own text
  const char* suffix = "";
  if (ref.partsTotal > 1) {
    bool complete = false;
    int n = espnowReassembleByReqId(head.peerMac, ref.reqId, ref.isSent,
                                    sChatReasm, sizeof(sChatReasm), &complete);
    if (n > 0) { body = sChatReasm; if (!complete) suffix = " ..."; }
    // else: fall back to the first fragment (body unchanged)
  }
  if (ref.isSent) {
    snprintf(out, cap, "me: %s%s", body, suffix);
  } else if (head.msgType == MSG_CMD_RESULT && head.sendState == (uint8_t)espnowcmd::Outcome::Late) {
    // A remote command result that came after "No result" (ESP-NOW 1.0 step 6).
    snprintf(out, cap, "%s: Result (late): %s%s", chatWho(head), body, suffix);
  } else {
    snprintf(out, cap, "%s: %s%s", chatWho(head), body, suffix);
  }
  for (char* c = out; *c; c++) {
    if ((unsigned char)*c < 0x20 || (unsigned char)*c > 0x7E) *c = ' ';
  }
}
#endif  // ENABLE_ESPNOW

// Build a cookie for a hijack command originating from this page. Centralised
// so every submit site stamps the same fields and a future schema change
// only touches one place.
static G2CmdCookie buildCookie() {
  G2CmdCookie cookie{};
  cookie.targetPage   = g2GetHijackPage();
  cookie.targetNetSub = (uint8_t)sSub;
  return cookie;
}

// -----------------------------------------------------------------------------
// CLI direct-invocation text (no hijack)
// -----------------------------------------------------------------------------
// One-screen status snapshot — same shape as other pages' buildText hooks.
// The page registry wires this as the CLI render for `g2espnowapp`.

void g2BuildEspNowAppInfo(char* out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';

  String s;
  s.reserve(256);
  s += "ESP-NOW App\n";
  s += phaseLabel(currentPhase());
  s += "\n";

#if ENABLE_ESPNOW
  if (gEspNow && gEspNow->initialized) {
    char line[64];
    snprintf(line, sizeof(line), "Mode: %s\n", getEspNowModeString());
    s += line;
    // Online / paired without this device, as the lens status line counts them.
    char peers[24];
    g2FormatPeerCounts(g2EspNowPeerCounts(), peers, sizeof(peers));
    snprintf(line, sizeof(line), "Peers: %s\n", peers);
    s += line;
    snprintf(line, sizeof(line), "TX %lu  RX %lu\n",
             (unsigned long)gEspNow->routerMetrics.messagesSent,
             (unsigned long)gEspNow->routerMetrics.messagesReceived);
    s += line;
    snprintf(line, sizeof(line), "Channel: %u\n", (unsigned)gEspNow->channel);
    s += line;
  }
#endif

#if ENABLE_WIFI
  s += "MAC: ";
  s += wifiStaMacText();
#endif

  strlcpy(out, s.c_str(), cap);
}

// -----------------------------------------------------------------------------
// Main menu
// -----------------------------------------------------------------------------
// Every renderer below makes its level (and what its rows mean) live only once
// the lens accepted the page: after a refused render the level still on the
// lens keeps routing its own rows. MAIN is the page's entry level, so its
// publish also claims the ESP-NOW hijack page (a no-op when already there).

static void showMainMenu() {
  EXT_RAM_BSS_ATTR static char stateLine[40];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char peersLine[32];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char inboxLine[32];  // PSRAM: deep-copied by g2ShowListPage

  snprintf(stateLine, sizeof(stateLine), "%s", phaseLabel(currentPhase()));

  // Peers online / paired without this device, the status line's rule (0/0
  // while ESP-NOW is off). Drawn once per render: it follows a session change
  // on the next redraw of this menu, not while it stays open.
  const EspNowPeerCounts peers = g2EspNowPeerCounts();
  char peersText[24];
  g2FormatPeerCounts(peers, peersText, sizeof(peersText));
#if ENABLE_ESPNOW
  int nInbox = countInboxAll();
#else
  int nInbox = 0;
#endif
  snprintf(peersLine, sizeof(peersLine), "Peers (%s) >>", peersText);
  snprintf(inboxLine, sizeof(inboxLine), "Inbox (%d) >>", nInbox);

  const char* items[] = {
    espnBackRow("<- Main Menu"),   // 0
    stateLine,        // 1 — tap = toggle ESP-NOW / jump to WiFi
    peersLine,        // 2
    inboxLine,        // 3 — merged chronological view of all peers' history
    "Broadcast >>",   // 4
    "Stats >>",       // 5
    "Bonded Device >>", // 6 — remote sensors streamed across the bond/mesh
  };
  g2ShowListPageAndPublish(items, sizeof(items) / sizeof(items[0]), [] {
    setSub(ESPN_APP_SUB_MAIN);
    g2SetHijackPage(G2_HIJACK_PAGE_ESPNOW_APP);
  });
  DEBUG_G2F("[G2-ESP-NOW-APP] main menu shown (phase=%d, peers=%d online/%d connecting/%d paired, inbox=%d)",
            (int)currentPhase(), peers.online, peers.connecting, peers.paired(), nInbox);
}

void g2ShowEspNowAppMenu() {
  showMainMenu();   // claims the ESP-NOW page only if the lens shows the menu
}

// -----------------------------------------------------------------------------
// Peers list
// -----------------------------------------------------------------------------

static void showPeersMenu() {
#if ENABLE_ESPNOW
  // 1 back row + up to 16 peers (gEspNow->devices[] is sized 16).
  // PSRAM .bss: g2ShowListPage deep-copies these rows before returning, so the
  // buffer never needs to be internal (frees ~680 B internal DRAM).
  static EXT_RAM_BSS_ATTR char rows[1 + 16][40];
  const char* ptrs[1 + 16];
  strlcpy(rows[0], espnBackRow("<- Back"), sizeof(rows[0]));  // or why Forget was refused
  ptrs[0] = rows[0];
  size_t n = 1;
  // The address of each row being drawn; the tap table takes them below.
  static EXT_RAM_BSS_ATTR uint8_t drawnMac[16][6];
  uint8_t drawn = 0;

  if (gEspNow && gEspNow->initialized) {
    int count = gEspNow->deviceCount;
    if (count > 16) count = 16;
    for (int i = 0; i < count; i++) {
      const EspNowDevice& d = gEspNow->devices[i];
      // This device's own entry is not a peer: no row (it used to open a
      // detail page with Ping, Send and Forget on this device itself), so the
      // list is as long as the "Peers" count says.
      if (isSelfMac(d.mac)) continue;
      // Prefer mesh-cached friendly name if available; fall back to local
      // name; final fallback shows the MAC tail.
      const char* label =
          (d.friendlyName.length() > 0) ? d.friendlyName.c_str() :
          (d.name.length()         > 0) ? d.name.c_str()         : nullptr;
      if (label) {
        snprintf(rows[n], sizeof(rows[n]), "%s", label);
      } else {
        macToDisplay(d.mac, rows[n], sizeof(rows[n]));
      }
      memcpy(drawnMac[drawn++], d.mac, 6);  // row n is this peer
      ptrs[n] = rows[n];
      n++;
    }
  }

  const char* empty[] = { rows[0], "(no paired peers)" };
  // The lens takes this list: its rows are the ones a tap means now. Refused
  // over an earlier Peers list, that list is still on the lens and its rows
  // keep the peers they showed.
  auto publish = [&] {
    setSub(ESPN_APP_SUB_PEERS);
    memcpy(sPeerRowMac, drawnMac, sizeof(sPeerRowMac));
    sPeerRowCount = drawn;
  };
  const bool accepted = (n == 1) ? g2ShowListPageAndPublish(empty, 2, publish)
                                 : g2ShowListPageAndPublish(ptrs, n, publish);
  DEBUG_G2F("[G2-ESP-NOW-APP] peers menu %s (%u rows)", accepted ? "shown" : "refused",
            (unsigned)(n - 1));
#else
  static const char* na[] = { "<- Back", "(ESP-NOW not compiled)" };
  g2ShowListPageAndPublish(na, 2, [] { setSub(ESPN_APP_SUB_PEERS); });
#endif
}

// -----------------------------------------------------------------------------
// Peer detail — drilled into by tapping a row in the peers list
// -----------------------------------------------------------------------------

#if ENABLE_ESPNOW
// True while the Ping row on the lens reads "pending...". Nothing redraws the
// row when the answer arrives, so the next tap on it shows where that ping
// stands instead of starting another one.
static bool sPingRowPending = false;

// Format the Ping row given the current ping slot state. Lives here so both
// the initial render and the live-tick refresh produce identical strings.
// Returns true when the row reads "pending...".
static bool formatPingRow(char* out, size_t cap, const uint8_t* selectedMac) {
  uint32_t rtt = 0;
  uint8_t  pingMac[6];
  EspNowAppPingState st = espnowAppPingPoll(&rtt, pingMac);

  // Only show RTT if the slot's peer matches the one we're looking at; an
  // earlier ping to a different peer would otherwise leak its result onto
  // the row of whoever the user happens to be viewing.
  bool sameTarget = (st != EspNowAppPingState::Idle) &&
                    selectedMac != nullptr &&
                    memcmp(pingMac, selectedMac, 6) == 0;

  if (!sameTarget) { snprintf(out, cap, "Ping"); return false; }
  switch (st) {
    case EspNowAppPingState::Pending:
      snprintf(out, cap, "Ping (pending...)"); return true;
    case EspNowAppPingState::Ok:
      snprintf(out, cap, "Ping (%lums)", (unsigned long)rtt); break;
    case EspNowAppPingState::Timeout:
      snprintf(out, cap, "Ping (timeout)"); break;
    default:
      snprintf(out, cap, "Ping"); break;
  }
  return false;
}
#endif

static void showPeerDetail() {
  auto publish = [] { setSub(ESPN_APP_SUB_PEER_DETAIL); };
#if ENABLE_ESPNOW
  if (!gEspNow || !gEspNow->initialized ||
      sSelectedPeer < 0 || sSelectedPeer >= gEspNow->deviceCount) {
    // Selected peer no longer valid (subsystem stopped, peer was unpaired,
    // index went stale). Bounce to the peers list — safer than rendering
    // garbage.
    showPeersMenu();
    return;
  }
  const EspNowDevice& d = gEspNow->devices[sSelectedPeer];

  EXT_RAM_BSS_ATTR static char nameLine[40];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char macLine[24];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char pingLine[32];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char msgsLine[32];  // PSRAM: deep-copied by g2ShowListPage

  const char* nm =
      (d.friendlyName.length() > 0) ? d.friendlyName.c_str() :
      (d.name.length()         > 0) ? d.name.c_str()         : "(no name)";
  snprintf(nameLine, sizeof(nameLine), "%s", nm);
  macToDisplay(d.mac, macLine, sizeof(macLine));
  const bool pingPending = formatPingRow(pingLine, sizeof(pingLine), d.mac);
  snprintf(msgsLine, sizeof(msgsLine), "Messages (%d) >>",
           countInboxForPeer(d.mac));

  const char* items[] = {
    espnBackRow("<- Peers"),     // 0
    nameLine,       // 1 — info, no action
    macLine,        // 2 — info, no action
    msgsLine,       // 3 — drills into per-peer inbox slice
    pingLine,       // 4 — Ping (tap to start; while it reads "pending...", tap again for the result)
    "Send: Hi",     // 5
    "Send: OK",     // 6
    "Send...",      // 7 — typed via TextEntry
    "Forget",       // 8
  };
  // The flag follows the row the lens shows: a refused render keeps both.
  g2ShowListPageAndPublish(items, sizeof(items) / sizeof(items[0]), [&] {
    publish();
    sPingRowPending = pingPending;
  });
  DEBUG_G2F("[G2-ESP-NOW-APP] peer detail shown (idx=%d, name='%s')",
            sSelectedPeer, nm);
#else
  static const char* na[] = { "<- Back", "(ESP-NOW not compiled)" };
  g2ShowListPageAndPublish(na, 2, publish);
#endif
}

// -----------------------------------------------------------------------------
// Broadcast menu
// -----------------------------------------------------------------------------

static void showBroadcastMenu() {
  const char* items[] = {
    espnBackRow("<- Back"),          // 0
    "Send: Here",       // 1 — canned
    "Send: OK",         // 2 — canned
    "Send: Help",       // 3 — canned
    "Type message...",  // 4 — opens TextEntry
  };
  g2ShowListPageAndPublish(items, sizeof(items) / sizeof(items[0]),
                           [] { setSub(ESPN_APP_SUB_BCAST); });
  DEBUG_G2F("[G2-ESP-NOW-APP] broadcast menu shown");
}

// -----------------------------------------------------------------------------
// Stats menu (info-only — all rows act like back)
// -----------------------------------------------------------------------------

static void showStatsMenu() {
  int channelRow = -1;   // where the Channel row lands in the rows built here
  auto publish = [&channelRow] {
    setSub(ESPN_APP_SUB_STATS);
    sStatsChannelRow = channelRow;
  };

#if ENABLE_ESPNOW
  static EXT_RAM_BSS_ATTR char rows[10][40];  // PSRAM: deep-copied by g2ShowListPage
  const char* ptrs[10];
  size_t n = 0;
  strlcpy(rows[n], espnBackRow("<- Back"), sizeof(rows[n])); ptrs[n] = rows[n]; n++;

  snprintf(rows[n], sizeof(rows[n]), "%s", phaseLabel(currentPhase()));
  ptrs[n] = rows[n]; n++;

  if (gEspNow && gEspNow->initialized) {
    snprintf(rows[n], sizeof(rows[n]), "Mode: %s", getEspNowModeString());
    ptrs[n] = rows[n]; n++;
    // Online / paired without this device, as the lens status line counts them.
    char peers[24];
    g2FormatPeerCounts(g2EspNowPeerCounts(), peers, sizeof(peers));
    snprintf(rows[n], sizeof(rows[n]), "Peers: %s", peers);
    ptrs[n] = rows[n]; n++;
    snprintf(rows[n], sizeof(rows[n]), "TX: %lu",
             (unsigned long)gEspNow->routerMetrics.messagesSent);
    ptrs[n] = rows[n]; n++;
    snprintf(rows[n], sizeof(rows[n]), "RX: %lu",
             (unsigned long)gEspNow->routerMetrics.messagesReceived);
    ptrs[n] = rows[n]; n++;
    snprintf(rows[n], sizeof(rows[n]), "Failed: %lu",
             (unsigned long)gEspNow->routerMetrics.messagesFailed);
    ptrs[n] = rows[n]; n++;
    // Tappable: cycles the preferred channel (Auto/1/6/11). Show the pinned
    // preference alongside the live radio channel when they differ.
    channelRow = (int)n;
    if (gSettings.espnowChannel == 0) {
      snprintf(rows[n], sizeof(rows[n]), "Channel: %u (Auto) *",
               (unsigned)gEspNow->channel);
    } else {
      snprintf(rows[n], sizeof(rows[n]), "Channel: %u (pin %u) *",
               (unsigned)gEspNow->channel, (unsigned)gSettings.espnowChannel);
    }
    ptrs[n] = rows[n]; n++;
  }

#if ENABLE_WIFI
  String mac = wifiStaMacText();
  // Show last 6 hex chars as a compact identity anchor.
  if (mac.length() >= 17) {
    snprintf(rows[n], sizeof(rows[n]), "MAC: ..%s", mac.substring(9).c_str());
    ptrs[n] = rows[n]; n++;
  }
#endif

  g2ShowListPageAndPublish(ptrs, n, publish);
#else
  static const char* na[] = { "<- Back", "(ESP-NOW not compiled)" };
  g2ShowListPageAndPublish(na, 2, publish);
#endif
}

// -----------------------------------------------------------------------------
// Bonded Device — remote sensors streamed across the bond/mesh
// -----------------------------------------------------------------------------
// Reads the table of received readings through its accessors (copies taken
// under the table's lock; the espnow RX path fills it whenever a worker
// streams sensor data). The sensor list mirrors the OLED Remote-Sensors page;
// the detail view reuses the shared formatRemoteSensorReadable() so any sensor
// renders without per-type code on the lens.

#if ENABLE_ESPNOW
// Cap on rows the list widget shows without awkward scrolling on the lens.
static constexpr size_t kBondSensorDisplayMax = 15;

// Collect valid cache indices in a stable order shared by renderer + tap
// handler, so row N maps to the same entry in both. Returns count collected.
static size_t collectBondSensorIdx(uint8_t* out, size_t maxN) {
  if (!out) return 0;
  size_t n = 0;
  const int slots = remoteSensorSlotCount();
  for (int i = 0; i < slots && n < maxN; i++) {
    // Full mirror: list every CONNECTED (present) remote sensor, streaming or
    // not. A sensor not heard from for the presence time is left out; this
    // page does not change the table.
    RemoteSensorInfo e;
    if (!remoteSensorInfoAt(i, &e)) continue;
    out[n++] = (uint8_t)i;
  }
  return n;
}
#endif  // ENABLE_ESPNOW

static void showBondSensorsMenu() {
  auto publish = [] { setSub(ESPN_APP_SUB_BOND_SENSORS); };
#if ENABLE_ESPNOW
  static EXT_RAM_BSS_ATTR char rows[1 + kBondSensorDisplayMax][40];  // PSRAM: deep-copied by g2ShowListPage
  const char* ptrs[1 + kBondSensorDisplayMax];
  strlcpy(rows[0], "<- Back", sizeof(rows[0]));
  ptrs[0] = rows[0];
  size_t n = 1;

  uint8_t idx[REMOTE_SENSOR_SLOTS_MAX];
  size_t got = collectBondSensorIdx(idx, sizeof(idx) / sizeof(idx[0]));
  for (size_t i = 0; i < got && (n - 1) < kBondSensorDisplayMax; i++) {
    RemoteSensorInfo e;
    if (!remoteSensorInfoAt(idx[i], &e)) continue;  // gone since it was listed
    const char* dn = (e.deviceName[0]) ? e.deviceName : "?";
    // " (off)" marks a connected-but-not-streaming sensor (enabled = streaming);
    // a forwarded one names the bond master it came through.
    const String via = remoteSensorInfoVia(e) ? getEspNowDeviceName(e.viaMac) : String("");
    snprintf(rows[n], sizeof(rows[n]), "%s%s%s - %s%s", dn, remoteSensorInfoVia(e) ? " via " : "",
             remoteSensorInfoVia(e) ? (via.length() ? via.c_str() : "?") : "", sensorTypeToString(e.sensorType),
             e.enabled ? "" : " (off)");
    ptrs[n] = rows[n];
    n++;
  }

  if (n == 1) {
    static const char* empty[] = { "<- Back", "(no bonded sensors yet)" };
    g2ShowListPageAndPublish(empty, 2, publish);
  } else {
    g2ShowListPageAndPublish(ptrs, n, publish);
  }
  DEBUG_G2F("[G2-ESP-NOW-APP] bonded sensors shown (%u)", (unsigned)(n - 1));
#else
  static const char* na[] = { "<- Back", "(ESP-NOW not compiled)" };
  g2ShowListPageAndPublish(na, 2, publish);
#endif
}

static void showBondDetailMenu() {
  auto publish = [] { setSub(ESPN_APP_SUB_BOND_DETAIL); };
#if ENABLE_ESPNOW
  // A copy of the slot (the detail view's stored identity is MAC + type) and,
  // below, of its text: the table can change while this page is built.
  RemoteSensorInfo info;
  if (!remoteSensorInfoFor(sSelSensorMac, sSelSensorForwarded ? sSelSensorVia : nullptr, sSelSensorType,
                           &info)) {  // expired / peer gone: back to the list
    showBondSensorsMenu();
    return;
  }
  const RemoteSensorInfo* e = &info;

  EXT_RAM_BSS_ATTR static char hdr[40];  // PSRAM: deep-copied by g2ShowListPage
  EXT_RAM_BSS_ATTR static char body[200];
  const char* dn = (e->deviceName[0]) ? e->deviceName : "?";
  snprintf(hdr, sizeof(hdr), "%s - %s", dn, sensorTypeToString(e->sensorType));

  // Only render live data when fresh; otherwise label the sensor's state so a
  // present-but-not-streaming sensor reads "Disabled" instead of a stale frame.
  bool freshData = e->fresh;
  int nLines;
  if (!freshData) {
    snprintf(body, sizeof(body), "%s", e->enabled ? "Streaming starting..." : "Disabled (not streaming)");
    nLines = 1;
  } else {
    EXT_RAM_BSS_ATTR static char text[espnowsensor::kReadingMaxBytes + 1];  // PSRAM: this page's task only
    remoteSensorCopyText(e->deviceMac, remoteSensorInfoVia(*e), e->sensorType, text, sizeof(text));
    nLines = formatRemoteSensorReadable(text, body, sizeof(body), 8);
  }

  // Split `body` (newline-separated "key: value" lines) into row pointers in
  // place — replace each '\n' with a NUL and point a row at each segment.
  static constexpr size_t kMaxFieldRows = 8;
  static char backRow[] = "<- Sensors";
  const char* ptrs[2 + kMaxFieldRows];
  ptrs[0] = backRow;
  ptrs[1] = hdr;
  size_t n = 2;
  char* p = body;
  while (*p && n < 2 + kMaxFieldRows) {
    ptrs[n++] = p;
    char* nl = strchr(p, '\n');
    if (!nl) break;
    *nl = '\0';
    p = nl + 1;
  }

  g2ShowListPageAndPublish(ptrs, n, publish);
  DEBUG_G2F("[G2-ESP-NOW-APP] bonded sensor detail: %s (%d field lines)", hdr, nLines);
#else
  static const char* na[] = { "<- Back", "(ESP-NOW not compiled)" };
  g2ShowListPageAndPublish(na, 2, publish);
#endif
}

// -----------------------------------------------------------------------------
// Inbox views — merged chronological + per-peer slice
// -----------------------------------------------------------------------------
// Both views read the SHARED message store via the collapsed/direction-aware API
// (espnowCollapsedAllMessages for the global inbox, espnowGetConversation for the
// per-peer inbox) — the same reads the OLED uses, so every interface shows one
// merged sent+received timeline with multi-fragment messages collapsed to a
// single logical row. Each row's head record is copied out of the store
// (espnowCopyCollapsedHead); espnow_task populates the rings in its
// textQueue drain (System_ESPNow.cpp processMeshHeartbeats).

// Conversation rendering — PAGED TextContainer (scroll up/down through pages,
// exactly like the Files/Settings JSON viewer).
//
// The firmware's reliable single-CREATE text body is small (~180 B; see the JSON
// viewer's FILES_JSON_PAGE_BODY_BUDGET) and the List widget rejects long rows
// outright. So we render the chat as a TextContainer, hard-wrap each message
// across lines (never truncated), and split the whole conversation into
// CHAT_PAGE_BUDGET-sized pages. Scroll-up pages older, scroll-down/tap pages
// newer, double-tap exits. This is the G2-side chunking; the base ESP-NOW store
// is untouched.
#define CHAT_PAGE_BUDGET 176          // < 180 proven-safe text body; header is extra
#define CHAT_MAX_PAGES   32
#define CHAT_BUF_SIZE    4096

#if ENABLE_ESPNOW
// Shared collapse buffer for both inbox views (they never render simultaneously).
// Holds the NEWEST ESPNOW_HISTORY_VIEW_MAX logical messages (the collapse drops
// older ones when a history holds more).
static EXT_RAM_BSS_ATTR CollapsedMsgRef sInboxRefs[ESPNOW_HISTORY_VIEW_MAX];
// Full wrapped conversation (PSRAM — DRAM is tight); paged for display.
static EXT_RAM_BSS_ATTR char     sChatBuf[CHAT_BUF_SIZE];              // wrapped conversation
static EXT_RAM_BSS_ATTR char     sChatPageBuf[CHAT_PAGE_BUDGET + 96];  // header + slice + marker
static EXT_RAM_BSS_ATTR char     sChatLogical[1184];                   // one labelled (reassembled) line, pre-wrap
// Copy of one ref's head record (espnowCopyCollapsedHead); allocated in PSRAM on
// first use and kept.
static ReceivedTextMessage* sChatHead = nullptr;
static uint16_t sChatPageOff[CHAT_MAX_PAGES + 1];  // page start offsets + end sentinel
static char     sChatTitle[20] = {0};
static void   (*gChatExitFn)() = nullptr;
// Shared paged-text engine (see G2_Page_Common.h) — this chat view pioneered
// the flat-buffer + offset-table + wrap model; Files + Settings JSON now share
// it too. sChatBuf is the body; sChatPageOff the offsets.
static TextPager sChatPager = {
    sChatBuf, sChatPageOff, CHAT_MAX_PAGES, CHAT_PAGE_BUDGET,
    /*pageCount=*/0, /*curPage=*/0, /*truncated=*/false };
#endif  // ENABLE_ESPNOW

// Text-view exit handlers — the inbox is a TextContainer, so a double-tap routes
// through gTextViewExitFn (armed by g2ShowTextPage) to run the back-navigation.
static void exitInboxToMain()       { showMainMenu(); }
static void exitPeerInboxToDetail() { showPeerDetail(); }

#if ENABLE_ESPNOW
// Rough wrapped-byte estimate for one message — used to pick the newest tail
// that fits sChatBuf.
static size_t chatEstBytes(const CollapsedMsgRef& ref, const ReceivedTextMessage& head) {
  size_t lbl     = ref.isSent ? 4 : (strlen(chatWho(head)) + 2);
  // Multi-fragment messages reassemble to ~partsTotal*200 B; estimate that so the
  // newest-tail fit below doesn't overflow sChatBuf mid-build.
  size_t textLen = (ref.partsTotal > 1) ? ((size_t)ref.partsTotal * 200)
                                        : strlen(head.message);
  size_t total   = lbl + textLen;
  size_t w       = (size_t)kChatCols > 2 ? (size_t)kChatCols - 2 : 1;
  return total + (total / w + 1) * 3;   // + per-line newline/indent overhead
}

// Build sChatBuf from the newest messages that fit, then page it. Leaves the
// current page on the newest (last) page. Each ref is resolved by
// espnowCopyCollapsedHead by its seq number, never by a raw ring offset; a ref
// whose record the peer's own newer messages evicted since the collapse is
// refused and skipped.
static void chatBuildPages(int rc) {
  sChatNames.clear();
  // Remote command output is for admins only, here as in `espnowmessages`.
  const bool showCmdResults = isAdminUser(g2HijackAuthContext().user);
  if (!sChatHead) {
    void* mem = ps_alloc(sizeof(ReceivedTextMessage), AllocPref::PreferPsram, "g2.espnow.chatHead");
    if (mem) sChatHead = new (mem) ReceivedTextMessage();
  }
  size_t budget = CHAT_BUF_SIZE - 256, acc = 0;
  int start = rc;
  for (int i = rc - 1; i >= 0; i--) {
    if (!sChatHead || !espnowCopyCollapsedHead(sInboxRefs[i], sChatHead)) continue;
    if (sChatHead->msgType == MSG_CMD_RESULT && !showCmdResults) continue;
    size_t e = chatEstBytes(sInboxRefs[i], *sChatHead);
    if (acc + e > budget) break;
    acc += e;
    start = i;
  }
  size_t pos = 0;
  sChatBuf[0] = '\0';
  bool wrapTrunc = false;
  for (int i = start; i < rc; i++) {
    if (!sChatHead || !espnowCopyCollapsedHead(sInboxRefs[i], sChatHead)) continue;
    if (sChatHead->msgType == MSG_CMD_RESULT && !showCmdResults) continue;
    chatLogicalLine(sChatLogical, sizeof(sChatLogical), sInboxRefs[i], *sChatHead);
    // Wrap the labelled line into sChatBuf (continuation indent 2), then a
    // separating newline between messages — matches the pre-refactor layout.
    textWrapAppend(sChatBuf, CHAT_BUF_SIZE, pos, sChatLogical, kChatCols,
                     /*contIndent=*/2, /*stripCtrl=*/true, &wrapTrunc);
    if (pos + 1 < CHAT_BUF_SIZE) sChatBuf[pos++] = '\n';
  }
  sChatBuf[(pos < CHAT_BUF_SIZE) ? pos : (CHAT_BUF_SIZE - 1)] = '\0';
  sChatPager.curPage   = 0;
  sChatPager.truncated = wrapTrunc;
  textSplitPages(sChatPager, pos);
  // Leave the view on the newest (last) page.
  sChatPager.curPage = (sChatPager.pageCount > 0) ? (sChatPager.pageCount - 1) : 0;
}

// (Re)render the current page through the shared engine. With >1 page,
// scroll/tap pages (navFn); with one page, a tap exits. Chrome preserves the
// chat-specific hints + empty text (no separator rule).
static bool chatRenderPage(G2TapFn navFn) {
  static const G2TextPageChrome chrome = {
      sChatTitle,               // title (mutated in place before render)
      "scroll=page 2x=exit",    // multi-page hint
      "(tap=back)",             // single-page hint
      "",                       // no separator rule
      "(no messages yet)" };    // empty-slice text
  return g2TextPagerRender(sChatPager, sChatPageBuf, sizeof(sChatPageBuf),
                           chrome, G2_GEOM_LARGE, gChatExitFn, navFn);
}

// Scroll/tap page navigation: scroll-up (PREV) = older, scroll-down/tap (NEXT) =
// newer. Wraps around, matching the JSON viewer.
static void chatNavPage(G2TapKind kind) {
  const int oldPage = sChatPager.curPage;
  textNavPage(sChatPager, kind != G2_TAP_PAGE_PREV);
  if (!chatRenderPage(chatNavPage)) sChatPager.curPage = oldPage;
}
#endif  // ENABLE_ESPNOW

// Inbox views — paged one-pane chat. received = "<name>: ...", sent = "me: ...";
// long messages wrap; scroll/tap pages through history, double-tap exits.
static void showInboxMenu() {
#if ENABLE_ESPNOW
  int rc = espnowCollapsedAllMessages(sInboxRefs, ESPNOW_HISTORY_VIEW_MAX);
  snprintf(sChatTitle, sizeof(sChatTitle), "Inbox");
  gChatExitFn = exitInboxToMain;
  chatBuildPages(rc);
  if (chatRenderPage(chatNavPage)) setSub(ESPN_APP_SUB_INBOX);
  DEBUG_G2F("[G2-ESP-NOW-APP] inbox (text) rc=%d pages=%d", rc, sChatPager.pageCount);
#else
  if (g2ShowTextPage("ESP-NOW not compiled", G2_GEOM_LARGE, exitInboxToMain, nullptr))
    setSub(ESPN_APP_SUB_INBOX);
#endif
}

static void showPeerInboxMenu() {
#if ENABLE_ESPNOW
  if (!gEspNow || !gEspNow->initialized ||
      sSelectedPeer < 0 || sSelectedPeer >= gEspNow->deviceCount) {
    showPeersMenu();
    return;
  }
  EspNowDevice& d = gEspNow->devices[sSelectedPeer];
  int rc = espnowGetConversation(d.mac, sInboxRefs, ESPNOW_HISTORY_VIEW_MAX);
  snprintf(sChatTitle, sizeof(sChatTitle), "%s",
           (d.friendlyName.length() > 0) ? d.friendlyName.c_str() :
           (d.name.length()         > 0) ? d.name.c_str()         : "peer");
  gChatExitFn = exitPeerInboxToDetail;
  chatBuildPages(rc);
  if (chatRenderPage(chatNavPage)) setSub(ESPN_APP_SUB_PEER_INBOX);
  DEBUG_G2F("[G2-ESP-NOW-APP] peer-inbox (text) peer=%d rc=%d pages=%d",
            sSelectedPeer, rc, sChatPager.pageCount);
#else
  if (g2ShowTextPage("ESP-NOW not compiled", G2_GEOM_LARGE, exitPeerInboxToDetail, nullptr))
    setSub(ESPN_APP_SUB_PEER_INBOX);
#endif
}

// -----------------------------------------------------------------------------
// cmd_exec completion callbacks
// -----------------------------------------------------------------------------

static void onMainRedrawDone(bool ok,
                             const char* result,
                             const G2CmdCookie& cookie,
                             void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] main redraw cmd done: ok=%d seq=%llu menuGen=%u result='%s'",
            (int)ok, (unsigned long long)cookie.seq,
            (unsigned)cookie.menuGen, result ? result : "");
  (void)g2EnqueueRedraw(cookie, &showMainMenu, "main redraw");
}

#if ENABLE_ESPNOW
EXT_RAM_BSS_ATTR static char sAppOpenMsg[128];
static void showAppOpenMsg() { g2ShowText(sAppOpenMsg); }

// First-time enable: name was just persisted; now start the radio. If the
// user already left this page, still open ESP-NOW but skip the lens redraw.
static void onNameThenOpenDone(bool ok,
                               const char* result,
                               const G2CmdCookie& cookie,
                               void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] name-then-open: setname ok=%d result='%s' name='%s'",
            (int)ok, result ? result : "",
            gSettings.espnowDeviceName.c_str());
  if (gSettings.espnowDeviceName.length() == 0) {
    (void)g2LensNoticeTake(cookie.targetPage, nullptr, 0);  // shown in full below
    strncpy(sAppOpenMsg,
            (result && result[0]) ? result : "ESP-NOW needs a device name",
            sizeof(sAppOpenMsg) - 1);
    sAppOpenMsg[sizeof(sAppOpenMsg) - 1] = '\0';
    (void)g2EnqueueRedraw(cookie, &showAppOpenMsg, "setname failed");
    return;
  }
  const bool stillHere =
      (g2GetHijackPage() == cookie.targetPage &&
       sSub == ESPN_APP_SUB_MAIN);
  G2HijackCmdCallback cb = stillHere ? onMainRedrawDone : nullptr;
  if (!g2SubmitHijackCommand("openespnow", cookie, cb, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] name-then-open: openespnow submit FAILED");
    if (stillHere) {
      (void)g2EnqueueRedraw(cookie, &showMainMenu, "open submit failed");
    }
  }
}
#endif

static void onPeerDetailRedrawDone(bool ok,
                                   const char* result,
                                   const G2CmdCookie& cookie,
                                   void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] peer-detail redraw cmd done: ok=%d result='%s'",
            (int)ok, result ? result : "");
  (void)g2EnqueueRedraw(cookie, &showPeerDetail, "peer-detail redraw");
}

static void onPeersRedrawDone(bool ok,
                              const char* result,
                              const G2CmdCookie& cookie,
                              void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] peers redraw cmd done: ok=%d result='%s'",
            (int)ok, result ? result : "");
  (void)g2EnqueueRedraw(cookie, &showPeersMenu, "peers redraw");
}

static void onBroadcastRedrawDone(bool ok,
                                  const char* result,
                                  const G2CmdCookie& cookie,
                                  void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] broadcast redraw cmd done: ok=%d result='%s'",
            (int)ok, result ? result : "");
  (void)g2EnqueueRedraw(cookie, &showBroadcastMenu, "broadcast redraw");
}

static void onStatsRedrawDone(bool ok,
                              const char* result,
                              const G2CmdCookie& cookie,
                              void* /*userData*/) {
  DEBUG_G2F("[G2-ESP-NOW-APP] stats redraw cmd done: ok=%d result='%s'",
            (int)ok, result ? result : "");
  (void)g2EnqueueRedraw(cookie, &showStatsMenu, "stats redraw");
}

// -----------------------------------------------------------------------------
// Action helpers — send / broadcast / unpair via cmd_exec
// -----------------------------------------------------------------------------

#if ENABLE_ESPNOW
// Submit `espnowsend <MAC> <text>` for the currently-selected peer. On submit
// failure logs and re-renders Peer Detail inline so the user gets feedback.
static bool submitSendToSelectedPeer(const char* text) {
  if (sSelectedPeer < 0 || !gEspNow ||
      sSelectedPeer >= gEspNow->deviceCount) return false;
  if (!text || !text[0]) return false;
  const EspNowDevice& d = gEspNow->devices[sSelectedPeer];
  char line[16 + 18 + 200];   // "espnowsend " + MAC + space + text
  snprintf(line, sizeof(line),
           "espnowsend " MAC_FMT " %s",
           MAC_ARGS(d.mac),
           text);
  G2CmdCookie cookie = buildCookie();
  if (!g2SubmitHijackCommand(line, cookie, onPeerDetailRedrawDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] send submit FAILED — '%s'", line);
    showPeerDetail();
    return false;
  }
  BROADCAST_PRINTF("[G2-ESP-NOW-APP] send → %s: '%s'",
                   d.friendlyName.length() > 0 ? d.friendlyName.c_str() :
                   d.name.length()         > 0 ? d.name.c_str()         : "(peer)",
                   text);
  return true;
}

// Submit `espnowbroadcast <text>` and re-render the broadcast submenu.
static bool submitBroadcast(const char* text) {
  if (!text || !text[0]) return false;
  char line[16 + 200];   // "espnowbroadcast " + text
  snprintf(line, sizeof(line), "espnowbroadcast %s", text);
  G2CmdCookie cookie = buildCookie();
  if (!g2SubmitHijackCommand(line, cookie, onBroadcastRedrawDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] broadcast submit FAILED — '%s'", line);
    showBroadcastMenu();
    return false;
  }
  BROADCAST_PRINTF("[G2-ESP-NOW-APP] broadcast: '%s'", text);
  return true;
}

// Submit `espnowunpair <MAC>` for the currently-selected peer. On success the
// completion bounces back to the peers list — the detail view's target is
// gone after the unpair lands.
static bool submitForgetSelectedPeer() {
  if (sSelectedPeer < 0 || !gEspNow ||
      sSelectedPeer >= gEspNow->deviceCount) return false;
  const EspNowDevice& d = gEspNow->devices[sSelectedPeer];
  char line[16 + 18];   // "espnowunpair " + MAC
  snprintf(line, sizeof(line),
           "espnowunpair " MAC_FMT,
           MAC_ARGS(d.mac));
  // Named for the log now (the device list changes once the unpair lands);
  // the always-on line never carries the address.
  char who[40];
  snprintf(who, sizeof(who), "%s",
           d.friendlyName.length() > 0 ? d.friendlyName.c_str() :
           d.name.length()         > 0 ? d.name.c_str()         : "(peer)");
  G2CmdCookie cookie = buildCookie();
  // After unpair the selected index will point at a different (or removed)
  // peer, so the redraw target is the peers list, not peer-detail.
  cookie.targetNetSub = (uint8_t)ESPN_APP_SUB_PEERS;
  sSelectedPeer = -1;
  if (!g2SubmitHijackCommand(line, cookie, onPeersRedrawDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] forget submit FAILED — '%s'", line);
    showPeersMenu();
    return false;
  }
  BROADCAST_PRINTF("[G2-ESP-NOW-APP] forget peer: %s", who);
  return true;
}

// Toggle ESP-NOW on/off via the existing CLI commands (same path the Network
// page uses for the ESP-NOW state line).
static void submitToggleEspNow(bool running) {
  const char* line = running ? "closeespnow" : "openespnow";
  G2CmdCookie cookie = buildCookie();
  if (!g2SubmitHijackCommand(line, cookie, onMainRedrawDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] toggle submit FAILED — '%s'", line);
    showMainMenu();
    return;
  }
  BROADCAST_PRINTF("[G2-ESP-NOW-APP] toggle: %s", line);
}

// Cycle the preferred channel through the useful ladder Auto -> 1 -> 6 -> 11 via
// `espnowchannel`, then re-render Stats. The full 1-13 range is available from
// the web UI / CLI; off-ladder values snap forward into the ladder here.
static void submitCycleChannel() {
  uint8_t c = gSettings.espnowChannel;
  const char* next = (c == 0) ? "1" : (c < 6) ? "6" : (c < 11) ? "11" : "auto";
  char line[24];
  snprintf(line, sizeof(line), "espnowchannel %s", next);
  G2CmdCookie cookie = buildCookie();
  if (!g2SubmitHijackCommand(line, cookie, onStatsRedrawDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] channel submit FAILED — '%s'", line);
    showStatsMenu();
    return;
  }
  BROADCAST_PRINTF("[G2-ESP-NOW-APP] channel -> %s", next);
}
#endif  // ENABLE_ESPNOW

// -----------------------------------------------------------------------------
// TextEntry commit/cancel — typed message paths
// -----------------------------------------------------------------------------

#if ENABLE_ESPNOW
static void sendTypedToPeerCommit(const char* text) {
  if (text && text[0]) {
    submitSendToSelectedPeer(text);
  } else {
    showPeerDetail();   // empty input → just bounce back
  }
}
static void sendTypedToPeerCancel() { showPeerDetail(); }

static void broadcastTypedCommit(const char* text) {
  if (text && text[0]) {
    submitBroadcast(text);
  } else {
    showBroadcastMenu();
  }
}
static void broadcastTypedCancel() { showBroadcastMenu(); }

static void nameThenOpenCancel() { showMainMenu(); }

static void nameThenOpenCommit(const char* text) {
  if (!text || text[0] == '\0') {
    DEBUG_G2F("[G2-ESP-NOW-APP] name-then-open: empty input — not starting");
    showMainMenu();
    return;
  }
  String line = String("devicename \"") + text + "\"";
  G2CmdCookie cookie = buildCookie();
  if (!g2SubmitHijackCommand(line.c_str(), cookie, onNameThenOpenDone, nullptr)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] name-then-open: setname submit FAILED");
    showMainMenu();
  }
}

static bool beginNameThenOpenEntry() {
  TextEntryConfig cfg = {};
  cfg.prompt   = "ESPNow Name";
  cfg.initial  = gSettings.espnowDeviceName.c_str();
  cfg.maxLen   = devicename::kMaxLen;  // the device name (31 bytes; 32-byte wire field)
  cfg.onCommit = nameThenOpenCommit;
  cfg.onCancel = nameThenOpenCancel;
  if (!g2BeginTextEntry(cfg)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] name-then-open: text-entry start FAILED");
    return false;
  }
  return true;
}
#endif

// -----------------------------------------------------------------------------
// Tap dispatchers — one per submenu
// -----------------------------------------------------------------------------

static void handleMainTap(uint32_t idx) {
  // 0 — back to hijack root.
  // 1 — state line: tap behaviour depends on phase.
  // 2 — peers, 3 — inbox, 4 — broadcast, 5 — stats, 6 — bonded sensors.
  if (idx == 0) {
    // Same pattern as G2_Page_Files: pages with their own showMenu render
    // the back row themselves, so we explicitly hand the user back to the
    // main hijack list. setSub resets our sub-mode for next entry.
    sSelectedPeer = -1;
    setSub(ESPN_APP_SUB_MAIN);
    g2RedrawHijackMainMenu();
    return;
  }
  if (idx == 1) {
    EspNowAppPhase p = currentPhase();
    if (p == EspNowAppPhase::RadioOff) {
      // Wi-Fi radio itself is down — ESP-NOW can't start until it's up.
      // Send the user to the Network top-level so they can navigate
      // into WiFi and bring the radio up there.
      DEBUG_G2F("[G2-ESP-NOW-APP] state-tap: radio off, jumping to Network");
      g2ShowNetworkMenu();
      return;
    }
#if ENABLE_ESPNOW
    bool running = (p == EspNowAppPhase::On);
    if (!running && gSettings.espnowDeviceName.length() == 0) {
      DEBUG_G2F("[G2-ESP-NOW-APP] state-tap: name unset — opening keyboard");
      if (!beginNameThenOpenEntry()) showMainMenu();
      return;
    }
    submitToggleEspNow(running);
#endif
    return;
  }
  if (idx == 2) { showPeersMenu();      return; }
  if (idx == 3) { showInboxMenu();      return; }
  if (idx == 4) { showBroadcastMenu();  return; }
  if (idx == 5) { showStatsMenu();      return; }
  if (idx == 6) { showBondSensorsMenu(); return; }
  DEBUG_G2F("[G2-ESP-NOW-APP] main: unknown idx=%u", (unsigned)idx);
}

static void handlePeersTap(uint32_t idx) {
  if (idx == 0) { showMainMenu(); return; }
#if ENABLE_ESPNOW
  // Row 1..N is the peer showPeersMenu drew there (sPeerRowMac), not
  // devices[row - 1]: this device's own entry has no row. Find the row's
  // address in devices[] again, so sSelectedPeer stays a devices[] index and
  // names the peer the row showed.
  const int row = (int)idx - 1;
  int peerIdx = -1;
  if (gEspNow && gEspNow->initialized && row >= 0 && row < (int)sPeerRowCount) {
    const int count = gEspNow->deviceCount < 16 ? gEspNow->deviceCount : 16;
    for (int i = 0; i < count; i++) {
      if (memcmp(gEspNow->devices[i].mac, sPeerRowMac[row], 6) == 0) {
        peerIdx = i;
        break;
      }
    }
    // Never this device, whatever the table holds.
    if (peerIdx >= 0 && isSelfMac(gEspNow->devices[peerIdx].mac)) peerIdx = -1;
  }
  if (peerIdx < 0) {
    // ESP-NOW stopped, a tap past the rows drawn, or the peer was unpaired
    // since the draw: show the list as it is now instead of a stale target.
    DEBUG_G2F("[G2-ESP-NOW-APP] peers: row %u has no peer now (rows=%u, count=%d)",
              (unsigned)idx, (unsigned)sPeerRowCount,
              (gEspNow && gEspNow->initialized) ? gEspNow->deviceCount : -1);
    showPeersMenu();
    return;
  }
  sSelectedPeer = peerIdx;
  showPeerDetail();
#else
  (void)idx;
#endif
}

static void handlePeerDetailTap(uint32_t idx) {
  if (idx == 0) {
    sSelectedPeer = -1;
    showPeersMenu();
    return;
  }
  // 1, 2 are info rows — no action.
  if (idx == 1 || idx == 2) {
    DEBUG_G2F("[G2-ESP-NOW-APP] peer-detail: info row %u", (unsigned)idx);
    return;
  }

#if ENABLE_ESPNOW
  if (bailIfNotReady("peer-detail tap")) { showPeerDetail(); return; }
  if (sSelectedPeer < 0 || sSelectedPeer >= gEspNow->deviceCount) {
    showPeersMenu();
    return;
  }
  const EspNowDevice& d = gEspNow->devices[sSelectedPeer];

  switch (idx) {
    case 3:    // Messages (drill into per-peer inbox slice)
      showPeerInboxMenu();
      return;
    case 4: {  // Ping
      // A row drawn as "pending..." is only redrawn: that shows the round
      // trip time or the timeout once the ping has ended. Otherwise clear
      // any prior result and start a ping, so the redraw reads "pending...".
      if (!sPingRowPending) {
        espnowAppPingClear();
        bool ok = espnowAppPingStart(d.mac);
        DEBUG_G2F("[G2-ESP-NOW-APP] ping start ok=%d", (int)ok);
      }
      showPeerDetail();
      return;
    }
    case 5:    // Send: Hi
      submitSendToSelectedPeer("Hi");
      return;
    case 6:    // Send: OK
      submitSendToSelectedPeer("OK");
      return;
    case 7: {  // Send… (typed)
      TextEntryConfig cfg = {};
      cfg.prompt   = "Send to peer";
      cfg.initial  = "";
      cfg.maxLen   = 32;  // intentionally compact G2 message field
      cfg.onCommit = sendTypedToPeerCommit;
      cfg.onCancel = sendTypedToPeerCancel;
      if (!g2BeginTextEntry(cfg)) {
        DEBUG_G2F("[G2-ESP-NOW-APP] text-entry start FAILED");
      }
      return;
    }
    case 8:    // Forget
      submitForgetSelectedPeer();
      return;
    default:
      DEBUG_G2F("[G2-ESP-NOW-APP] peer-detail: unknown idx=%u", (unsigned)idx);
      return;
  }
#else
  (void)idx;
#endif
}

static void handleBroadcastTap(uint32_t idx) {
  if (idx == 0) { showMainMenu(); return; }
#if ENABLE_ESPNOW
  if (bailIfNotReady("broadcast tap")) { showBroadcastMenu(); return; }
  switch (idx) {
    case 1: submitBroadcast("Here"); return;
    case 2: submitBroadcast("OK");   return;
    case 3: submitBroadcast("Help"); return;
    case 4: {
      TextEntryConfig cfg = {};
      cfg.prompt   = "Broadcast";
      cfg.initial  = "";
      cfg.maxLen   = 32;  // intentionally compact G2 message field
      cfg.onCommit = broadcastTypedCommit;
      cfg.onCancel = broadcastTypedCancel;
      if (!g2BeginTextEntry(cfg)) {
        DEBUG_G2F("[G2-ESP-NOW-APP] broadcast text-entry start FAILED");
      }
      return;
    }
    default:
      DEBUG_G2F("[G2-ESP-NOW-APP] broadcast: unknown idx=%u", (unsigned)idx);
      return;
  }
#else
  (void)idx;
#endif
}

static void handleStatsTap(uint32_t idx) {
#if ENABLE_ESPNOW
  // The Channel row is tappable: cycle the preferred channel and re-render Stats.
  if (sStatsChannelRow >= 0 && idx == (uint32_t)sStatsChannelRow) {
    submitCycleChannel();
    return;
  }
#endif
  // All other rows are info-only — return to main.
  (void)idx;
  showMainMenu();
}

// Bonded Device sensor list — row 0 back to main; a sensor row drills into its
// detail. Re-collects the same valid-entry order the renderer used so row N
// resolves to the same cache entry (degrades gracefully if it expired since).
static void handleBondSensorsTap(uint32_t idx) {
  if (idx == 0) { showMainMenu(); return; }
#if ENABLE_ESPNOW
  int sel = (int)idx - 1;
  uint8_t list[REMOTE_SENSOR_SLOTS_MAX];
  size_t got = collectBondSensorIdx(list, sizeof(list) / sizeof(list[0]));
  if (sel < 0 || (size_t)sel >= got) {
    DEBUG_G2F("[G2-ESP-NOW-APP] bond-sensors: idx=%u out of range (got=%u)",
              (unsigned)idx, (unsigned)got);
    return;
  }
  RemoteSensorInfo e;
  if (!remoteSensorInfoAt(list[sel], &e)) return;  // gone since it was listed
  memcpy(sSelSensorMac, e.deviceMac, 6);
  memcpy(sSelSensorVia, e.viaMac, 6);
  sSelSensorForwarded = remoteSensorInfoVia(e) != nullptr;
  sSelSensorType = e.sensorType;
  showBondDetailMenu();
#else
  (void)idx;
#endif
}

// Bonded sensor detail — field rows are info-only; row 0 returns to the list.
static void handleBondDetailTap(uint32_t idx) {
  if (idx == 0) { showBondSensorsMenu(); return; }
  DEBUG_G2F("[G2-ESP-NOW-APP] bond-detail: info row %u", (unsigned)idx);
}

// Merged inbox tap dispatch.
// Row 0 returns to Main — and so does every other row. Message rows carry no
// per-row navigation here: the live inbox renders as a TextContainer chat view
// whose taps leave through the text-view exit path instead (see the body), so
// nothing in this dispatcher needs to resolve a sender or an index.
static void handleInboxTap(uint32_t idx) {
  if (idx == 0) { showMainMenu(); return; }

#if ENABLE_ESPNOW
  // The inbox now renders as a TextContainer chat view, so taps route through
  // the text-view exit path (gTextViewExitFn -> exitInboxToMain), not here.
  // This list-style dispatcher is only a defensive fallback (e.g. a stray tap
  // before the text page primes) — just go back to Main.
  (void)idx;
  showMainMenu();
#else
  (void)idx;
#endif
}

// Per-peer inbox tap — info-only beyond the back row. Tapping a row returns
// to the peer detail page (consistent navigation: back goes up one level).
static void handlePeerInboxTap(uint32_t idx) {
  if (idx == 0) { showPeerDetail(); return; }
  // Phase 2: rows are info-only. A future phase could open a per-message
  // detail overlay (full text + reply) — not needed for the walkie-talkie
  // use case.
  DEBUG_G2F("[G2-ESP-NOW-APP] peer-inbox: tap idx=%u (info-only)",
            (unsigned)idx);
}

// -----------------------------------------------------------------------------
// Public tap entry
// -----------------------------------------------------------------------------

void g2EspNowAppHandleTap(uint32_t idx) {
  switch (sSub) {
    case ESPN_APP_SUB_MAIN:        handleMainTap(idx);       break;
    case ESPN_APP_SUB_PEERS:       handlePeersTap(idx);      break;
    case ESPN_APP_SUB_PEER_DETAIL: handlePeerDetailTap(idx); break;
    case ESPN_APP_SUB_BCAST:       handleBroadcastTap(idx);  break;
    case ESPN_APP_SUB_STATS:       handleStatsTap(idx);      break;
    case ESPN_APP_SUB_INBOX:       handleInboxTap(idx);      break;
    case ESPN_APP_SUB_PEER_INBOX:  handlePeerInboxTap(idx);  break;
    case ESPN_APP_SUB_BOND_SENSORS: handleBondSensorsTap(idx); break;
    case ESPN_APP_SUB_BOND_DETAIL:  handleBondDetailTap(idx);  break;
  }
}

// -----------------------------------------------------------------------------
// Push-kick — called from espnow_task RX drain on new TEXT arrival
// -----------------------------------------------------------------------------
// Drops a Redraw onto the lens applier queue when the user is currently
// looking at a view that displays this message. Other sub-modes don't show
// message bodies (Main shows only a count, Peers/Peer Detail don't show
// history bodies, Stats doesn't either), so a redraw mid-ping or mid-typing
// would only churn the lens for no visible benefit — we explicitly filter
// to the two inbox views.
//
// The Main view's "Inbox (M)" counter also moves when a message lands; we
// could repaint Main here too, but the count update is cosmetic and the
// next tap-driven render will pick it up. Keeping the kick tight to the
// pages that actually change visually keeps redraw bandwidth honest.

void g2EspNowAppOnRxText(const uint8_t* fromMac) {
  if (g2GetHijackPage() != G2_HIJACK_PAGE_ESPNOW_APP) return;

  void (*renderFn)() = nullptr;
  if (sSub == ESPN_APP_SUB_INBOX) {
    renderFn = &showInboxMenu;
  } else if (sSub == ESPN_APP_SUB_PEER_INBOX) {
#if ENABLE_ESPNOW
    // Only repaint if the message is from the peer whose inbox we're viewing.
    if (!gEspNow || !gEspNow->initialized ||
        sSelectedPeer < 0 || sSelectedPeer >= gEspNow->deviceCount) return;
    if (!fromMac ||
        memcmp(fromMac, gEspNow->devices[sSelectedPeer].mac, 6) != 0) return;
    renderFn = &showPeerInboxMenu;
#else
    return;
#endif
  } else {
    return;  // not on a view that displays message bodies
  }

  RedrawSpec* spec = new (std::nothrow) RedrawSpec{};
  if (!spec) return;
  spec->render = renderFn;

  LensUiJob* job = new (std::nothrow) LensUiJob{};
  if (!job) { delete spec; return; }
  job->kind           = LensJobKind::Redraw;
  job->submitMenuGen  = g2CurrentMenuGen();
  job->cmdSeq         = 0;
  job->targetPage     = G2_HIJACK_PAGE_ESPNOW_APP;
  job->targetNetSub   = (uint8_t)sSub;
  job->payload.redraw = spec;

  // Called by espnow_task's RX drain. This cosmetic refresh must not stall
  // radio/message processing behind a saturated lens queue.
  if (!g2EnqueueLensJob(job, G2LensEnqueueWait::NoWait)) {
    DEBUG_G2F("[G2-ESP-NOW-APP] rx push-kick: enqueue FAILED");
    delete spec;
    delete job;
  }
}

#endif  // ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
