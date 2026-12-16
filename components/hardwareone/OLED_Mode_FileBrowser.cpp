// OLED_Mode_FileBrowser.cpp - File browser display mode
// Extracted from OLED_Display.cpp for modularity

#include "OLED_Display.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include "System_Filesystem.h"    // kFileReplyMissingOrDenied
#include "OLED_Utils.h"             // oledAuthContext() — shared OLED identity builder
#include "OLED_UI.h"                // shared icon drawing and transfer confirmation toasts
#include "OLED_TextField.h"         // bounded list labels
#include "System_BuildConfig.h"

#if ENABLE_OLED_DISPLAY

#include <Adafruit_SSD1306.h>
#include <esp_attr.h>               // EXT_RAM_BSS_ATTR — PSRAM viewer buffer
#include <cstring>                  // strrchr — extension detection
#include "HAL_Input.h"
#include "System_FileManager.h"
#include "System_FileKind.h"   // file classifier shared with the G2 lens
#include "System_Icons.h"
#include "System_TextWrapStream.h"  // shared wrap/sanitize sink for the viewer body
#include "System_JsonPretty.h"      // JSON re-indenter shared with the lens and web viewers
#include "System_CaptureCrypto.h"   // reveal sealed captures in the OLED viewer
#include "System_AuthIdentity.h"    // CommandIdentityScope — composed identity + notif install
#include "System_User.h"            // AuthContext, SOURCE_LOCAL_DISPLAY
#include "System_Settings.h"        // gSettings (for displayRequireAuth via globals)
// ps_alloc/AllocPref are used UNGATED below (the gOledFileManager PSRAM
// allocation in initFileBrowser()), so this include must NOT sit inside the
// ENABLE_ESPNOW block — with ESP-NOW off the header vanished
// and those uses failed to compile. Same gated-include / ungated-use shape as
// the System_Utils.cpp G2_Glasses.h bug; found by tools/checks/build_coverage.sh pass 2.
#include "System_MemUtil.h"         // ps_alloc — PSRAM FileManager
#include <new>                      // placement-new: gOledFileManager lives in PSRAM
#if ENABLE_GPS_SENSOR && ENABLE_MAPS
#include "System_Maps.h"
#endif

#if ENABLE_ESPNOW
#include "System_ESPNow_Wire.h"     // V4PayloadFsListRespHeader, V4PayloadFsEntry, FsListStatus
#include "System_ESPNow_FsList.h"   // fsListSendRequest / fsGetSendRequest / fsListCancel
#include "System_BondedPeer.h"      // BondedPeer::isPaired, peerMacBytes
#include "System_CommandTypes.h"    // ExecReq::DeferredFn (submitDeferredToCmdExec)
#include "System_Utils.h"  // submitDeferredToCmdExec
#include "System_ESPNow.h"
#include "System_ESPNow_CredentialCore.h"  // espnowcred::wipe — the Send login's password copies
#endif

// Thin wrapper over the shared oledAuthContext() builder — names the file-
// browser-specific path so the OledFileBrowserCtxGuard below reads cleanly
// and audit lines / [PERM] denials show "/oled/files" rather than the
// generic "/oled". Identity body and AuthBypass behavior are the shared
// helper's job; see OLED_Utils.h::oledAuthContext for the rationale.
static AuthContext oledFileBrowserAuthContext() {
  return oledAuthContext("/oled/files");
}

// Sugar over CommandIdentityScope for the OLED file browser scope. Parallel
// to G2HijackCtxGuard — same composed-guard pattern, OLED identity instead
// of G2 paired-user identity. Drop one at the top of the file browser's
// data-prepare entry point to install identity + NOTIF_SOURCE_OLED in one
// move.
class OledFileBrowserCtxGuard {
 public:
  OledFileBrowserCtxGuard() : scope_(oledFileBrowserAuthContext()) {}
  ~OledFileBrowserCtxGuard() = default;
  OledFileBrowserCtxGuard(const OledFileBrowserCtxGuard&)            = delete;
  OledFileBrowserCtxGuard& operator=(const OledFileBrowserCtxGuard&) = delete;
  OledFileBrowserCtxGuard(OledFileBrowserCtxGuard&&)                 = delete;
  OledFileBrowserCtxGuard& operator=(OledFileBrowserCtxGuard&&)      = delete;
 private:
  CommandIdentityScope scope_;
};

// ============================================================================
// File Browser State
// ============================================================================

// Pending action enum for deferred filesystem operations. FS I/O and mutations
// may ONLY run in prepareFileBrowserData() (under OledFileBrowserCtxGuard);
// input/confirm callbacks set these flags and prepare executes them next frame.
enum class FileBrowserPendingAction {
  NONE,
  NAVIGATE_INTO,
  NAVIGATE_UP,
  NAVIGATE_BACK,
  LOAD_VIEW,        // read the selected file into the text viewer
  LOAD_PRETTY_VIEW, // the same, re-indented as JSON (Pretty View)
  DELETE_SELECTED   // delete the selected file (set only by the confirm dialog)
};
static FileBrowserPendingAction sFileBrowserPendingAction = FileBrowserPendingAction::NONE;

// ============================================================================
// Per-file action menu + text viewer (LOCAL source only)
// ============================================================================
// Pressing A on a regular file opens an action menu (View / Rename / Delete;
// JSON gets Pretty View / JSON View, as on the lens) instead of the old silent
// no-op. .hwmap still auto-loads into the map, and
// picker mode still fires its callback — both take precedence. PEER (remote)
// files never reach this code: the input handler and renderer branch on
// FsSource::PEER first, and the wire protocol has no read/rename opcode.
enum class FbLevel : uint8_t { LIST = 0, ACTION_MENU = 1, VIEW = 2 };
static FbLevel sFbLevel = FbLevel::LIST;

// Snapshot of the file the action menu / viewer is acting on. Read, rename and
// delete all resolve the CURRENT SELECTION's path through FileManager, and the
// selection can't move while a level/overlay owns input — so the snapshot is
// only for display + the file-kind check.
static char     sFbActionName[FILE_MANAGER_MAX_NAME] = {0};
static bool     sFbActionViewable = false;
static bool     sFbActionJson = false;            // Pretty View / JSON View rows
static bool     sFbRenameActive = false;         // keyboard open for a rename
static char     sFbDeletePrompt[40] = {0};       // outlives the confirm dialog (raw ptr)

// The per-file action menu (View/Rename/Delete/Back) renders through the shared
// OledScrollState scrolling system — the same primitive Power/Network/LED use —
// instead of the old fixed 4-row layout, whose last row ("< Back") spilled under
// the global footer with no way to reach it. The filename occupies one header
// line above the list, so this is the Power main menu's "status line + scrollable
// list" shape: the list window is offset one row (OLED_CONTENT_START_Y + 8) and
// visibleLines is sized to the remaining content height.
EXT_RAM_BSS_ATTR static OledScrollState sFbActionScroll;
static bool     sFbActionScrollInited = false;

static void fbInitActionScroll() {
  if (sFbActionScrollInited) return;
  // 8px single-line rows; reserve the top line for the filename header.
  const int vis = (OLED_CONTENT_HEIGHT - 8) / 8;
  oledScrollInit(&sFbActionScroll, nullptr, vis > 0 ? vis : 1);
  sFbActionScroll.wrapAround = true;   // preserve the action menu's wrap feel
  sFbActionScrollInited = true;
}

// Rebuild the action rows into the shared scroll state from the single-source
// fbBuildActionRows(), so display / navigation / dispatch can never disagree.
// KeepSelection preserves the cursor across the per-frame rebuild; the string
// literals stored by oledScrollAddItem() have program lifetime.
static constexpr int kFbActionRowsMax = 5;
static int fbBuildActionRows(const char* labels[kFbActionRowsMax]);  // defined below
static void fbPopulateActionScroll() {
  fbInitActionScroll();
  oledScrollClearKeepSelection(&sFbActionScroll);
  const char* rows[kFbActionRowsMax];
  const int n = fbBuildActionRows(rows);
  for (int i = 0; i < n; i++) oledScrollAddItem(&sFbActionScroll, rows[i]);
  oledScrollClampSelection(&sFbActionScroll);
}

// Text viewer: whole (capped) file wrapped at OLED width into a PSRAM buffer,
// scrolled a line at a time (the OLED_Mode_CLI cliScrollOffset model). Reads
// go through FileManager::readFile which pulls the WHOLE file byte-at-a-time
// into a String (hot-path fragmentation offender), so refuse large files and
// point the user at serial `fileview` (paged) instead.
static constexpr size_t   kFbViewMaxFile = 10240;   // refuse-above (entry.size)
static constexpr int      kFbViewCols     = 20;       // 21-char rows at textSize 1
// The columns a file is wrapped to when it is opened: kFbViewCols, 9 in portrait.
#define FB_VIEW_WRAP_COLS (kFbViewCols < oledCols() - 1 ? kFbViewCols : oledCols() - 1)
static EXT_RAM_BSS_ATTR char sFbViewBody[12288];       // wrapped body (grows vs raw)
EXT_RAM_BSS_ATTR static uint16_t           sFbViewLineOff[640];         // start offset per line
static int                sFbViewLineCount = 0;
static int                sFbViewScroll = 0;
static int                sFbViewWrapCols = 0;   // the columns the body was wrapped to
static bool               sFbViewTruncated = false;

// The file as read (PSRAM), so a turn of the screen (oledrotation) can wrap
// it again for the new row width.
EXT_RAM_BSS_ATTR static char sFbViewRaw[kFbViewMaxFile];
static size_t sFbViewRawLen = 0;
static bool sFbViewRawPretty = false;


// Exposed to the central footer-hint switch (OLED_Utils.cpp) so it can show the
// right hints per level without reaching into these statics.
int oledFileBrowserActiveLevel() { return (int)sFbLevel; }

static int fbViewVisibleLines() {
  const int v = (oledContentBottom() + 1 - OLED_CONTENT_START_Y) / 10;
  return v > 0 ? v : 1;
}

// Wrap `len` bytes of file text into the viewer body (re-indented through the
// shared JSON formatter when `pretty`) and index its line starts for the
// scroll window (CLI-viewer model). Truncation covers both the body filling
// up and the line table running out before the body ends.
static void fbFillView(const char* text, size_t len, bool pretty) {
  TextWrapStream body(sFbViewBody, sizeof(sFbViewBody), FB_VIEW_WRAP_COLS,
                      /*continuationIndent=*/0, /*stripControl=*/true);
  if (pretty) {
    JsonPrettyFormatter().write(text, len, [&](char c) {
      body.write(static_cast<uint8_t>(c));
    });
  } else {
    body.write(text, len);
  }
  const size_t bodyLen = body.size();
  constexpr int kMaxLines = (int)(sizeof(sFbViewLineOff) / sizeof(sFbViewLineOff[0]));
  bool linesFull = false;
  int lc = 0;
  sFbViewLineOff[lc++] = 0;
  for (size_t i = 0; i + 1 < bodyLen; i++) {
    if (sFbViewBody[i] != '\n') continue;
    if (lc == kMaxLines) { linesFull = true; break; }
    sFbViewLineOff[lc++] = (uint16_t)(i + 1);
  }
  sFbViewLineCount = lc;
  sFbViewScroll    = 0;
  sFbViewWrapCols  = FB_VIEW_WRAP_COLS;
  sFbViewTruncated = body.truncated() || linesFull;
}

static void fbOpenView(const String& content, bool pretty) {
  sFbViewRawLen = content.length() < sizeof(sFbViewRaw) ? content.length() : sizeof(sFbViewRaw);
  memcpy(sFbViewRaw, content.c_str(), sFbViewRawLen);
  sFbViewRawPretty = pretty;
  fbFillView(sFbViewRaw, sFbViewRawLen, pretty);
}

// Wrap the open file again when the row width changed since it was wrapped,
// keeping the reading position roughly where it was.
static void fbRewrapIfTurned() {
  if (sFbViewWrapCols == FB_VIEW_WRAP_COLS || sFbViewRawLen == 0) return;
  const int oldCols = sFbViewWrapCols > 0 ? sFbViewWrapCols : 1;
  const int oldScroll = sFbViewScroll;
  fbFillView(sFbViewRaw, sFbViewRawLen, sFbViewRawPretty);
  int scroll = oldScroll * oldCols / (FB_VIEW_WRAP_COLS > 0 ? FB_VIEW_WRAP_COLS : 1);
  if (scroll > sFbViewLineCount - 1) scroll = sFbViewLineCount - 1;
  sFbViewScroll = scroll > 0 ? scroll : 0;
}

// The action-menu rows, built in one place so render / count / dispatch agree.
// Returns the row count; fills labels[] (cap kFbActionRowsMax). JSON gets the
// lens' two views: re-indented first, then the file as stored.
static int fbBuildActionRows(const char* labels[kFbActionRowsMax]) {
  int n = 0;
  if (sFbActionJson) {
    labels[n++] = "Pretty View";
    labels[n++] = "JSON View";
  } else if (sFbActionViewable) {
    labels[n++] = "View";
  }
  labels[n++] = "Rename";
  labels[n++] = "Delete";
  labels[n++] = "< Back";
  return n;
}

// Rename and Delete submit the user-level `filerename` / `filedelete` commands
// through the shared executor as the OLED identity (authorization, guest and
// live-session checks, [CMD] audit), the same path the G2 lens uses; the
// handlers apply the per-path policy (System_Filesystem.cpp). The
// target is the selected entry's full path from FileManager (entry.name is a
// bounded display copy); resolving it walks the folder through the guarded
// VFS, so these run in the prepare pass under OledFileBrowserCtxGuard.
enum class FbMutateResult : uint8_t { Started, Done, Unresolved, QuoteInName, AdminOnly, NoAccess, Failed };

// The toasts of one action, passed to its done as context.
struct FbMutateTexts { const char* done; const char* failed; };
static const FbMutateTexts kFbRenameTexts = {"Renamed", "Rename failed"};
static const FbMutateTexts kFbDeleteTexts = {"Deleted", "Delete failed"};

// The reply of the last rename or delete, kept for the failure toast. Display
// task only.
static char sFbMutateReply[96] = {0};
// A rename or delete succeeded: the next prepare pass re-reads the folder,
// under the identity guard the read needs.
static bool sFbRescanWanted = false;

static void fbToastMutate(FbMutateResult result, const FbMutateTexts& texts) {
  switch (result) {
    case FbMutateResult::Started:     break;  // the command's done toasts
    case FbMutateResult::Done:        oledToastShow(texts.done, 2000); break;
    case FbMutateResult::Unresolved:  oledToastShow("Entry unavailable", oled_message::kErrorDurationMs, OledUiIcon::ERROR); break;
    case FbMutateResult::QuoteInName: oledToastShow("Quote in name", oled_message::kErrorDurationMs, OledUiIcon::ERROR); break;
    case FbMutateResult::AdminOnly: {
      // The shared short refusal: "Needs an admin" or "Needs a super admin".
      char text[oled_message::kMessageBytes];
      oledCommandReplyText(false, sFbMutateReply, nullptr, texts.failed, text, sizeof(text));
      oledToastShow(text, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      break;
    }
    case FbMutateResult::NoAccess:    oledToastShow("Not found or denied", oled_message::kErrorDurationMs, OledUiIcon::ERROR); break;
    case FbMutateResult::Failed: {
      // The handler's reason; the caller's text when the reply carries none.
      char text[oled_message::kMessageBytes];
      oledCommandReplyText(false, commandReplyIsError(sFbMutateReply) ? sFbMutateReply : "",
                           nullptr, texts.failed, text, sizeof(text));
      oledToastShow(text, oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      break;
    }
  }
}

// Display task, when the command ends. A reply for a replaced session shows nothing.
static void fbMutateDone(bool ok, const char* reply, const void* context) {
  if (!reply) return;
  strlcpy(sFbMutateReply, reply, sizeof(sFbMutateReply));
  // The executor stamps "OK" on a handler success; refusals and handler
  // errors start with "Error".
  FbMutateResult result = FbMutateResult::Failed;
  if (ok && commandReplyHasOkStamp(sFbMutateReply)) {
    sFbRescanWanted = true;  // refresh() is generation-gated
    result = FbMutateResult::Done;
  } else if (commandReplyIsAdminRefusal(sFbMutateReply)) {
    result = FbMutateResult::AdminOnly;
  } else if (strncmp(sFbMutateReply, kFileReplyMissingOrDenied,
                     sizeof(kFileReplyMissingOrDenied) - 1) == 0) {
    // The handlers' path-policy refusal: a path this identity may not read is
    // reported exactly like a missing one, so the toast names both.
    result = FbMutateResult::NoAccess;
  }
  fbToastMutate(result, *static_cast<const FbMutateTexts*>(context));
}

// Runs in the background; a press while another OLED command runs gets "Busy".
static FbMutateResult fbSubmitMutate(const String& line, const FbMutateTexts& texts) {
  (void)oledRunCommandAsync(line.c_str(), fbMutateDone, &texts, /*quietRefusal=*/true);
  return FbMutateResult::Started;
}

static FbMutateResult fbRenameSelected(const String& newName) {
  String path;
  if (!gOledFileManager->getSelectedPath(path)) return FbMutateResult::Unresolved;
  // CommandArgs has no escapes: a quote would break the quoted arguments.
  if (strchr(path.c_str(), '"') || strchr(newName.c_str(), '"')) return FbMutateResult::QuoteInName;
  return fbSubmitMutate(String("filerename \"") + path + "\" \"" + newName + "\"", kFbRenameTexts);
}

static FbMutateResult fbDeleteSelected() {
  String path;
  if (!gOledFileManager->getSelectedPath(path)) return FbMutateResult::Unresolved;
  if (strchr(path.c_str(), '"')) return FbMutateResult::QuoteInName;
  // One-shot form: the OLED already asked Yes/No; the bare form would arm an
  // interactive CLI confirm nothing here answers.
  return fbSubmitMutate(String("filedelete \"") + path + "\" confirm", kFbDeleteTexts);
}

// Pre-rendered file browser snapshot (struct defined in System_FileManager.h).
// Filled by prepareFileBrowserData() — the only place FS I/O runs — and read by
// displayFileBrowserRendered() + the OLED_Utils.cpp footer, all on the OLED
// owner task doing CPU-side framebuffer drawing (the I2C push is displayUpdate(),
// after the footer). Display metadata only: path + 4 FileEntry name/size/flags —
// never a write-path buffer, never secrets — so it lives in PSRAM (452 B).
EXT_RAM_BSS_ATTR FileBrowserRenderData fileBrowserRenderData = {0};  // Non-static so footer can access it

// ============================================================================
// File Picker State (modal callback layer — see OLED_Display.h)
// ============================================================================
// Stored as a single static request slot — only one picker can be active at
// a time. Push transitions: viewer (nothing pending) → push() → active until
// callback fires (file pick) OR cancel fires (back at root).
EXT_RAM_BSS_ATTR static FilePickerRequest sPickerReq;  // PSRAM: display/cmd task context (initializer dropped: .ext_ram.bss is zeroed)
static bool sPickerActive = false;

#if ENABLE_ESPNOW
static void sendLoginReset();  // ESP-NOW Send login prompts (defined below)
#endif

void oledFileBrowserResetSessionState() {
#if ENABLE_ESPNOW
  sendLoginReset();
#endif
  // A picker callback and file/action buffers belong to the identity that
  // opened them. Drop them silently at a session boundary; firing a cancel
  // callback would execute old-identity behavior under the replacement user.
  sPickerActive = false;
  sPickerReq = FilePickerRequest{};
  sFileBrowserPendingAction = FileBrowserPendingAction::NONE;
  sFbLevel = FbLevel::LIST;
  sFbRenameActive = false;
  memset(sFbActionName, 0, sizeof(sFbActionName));
  memset(sFbDeletePrompt, 0, sizeof(sFbDeletePrompt));
  memset(sFbMutateReply, 0, sizeof(sFbMutateReply));
  sFbRescanWanted = false;
  memset(sFbViewBody, 0, sizeof(sFbViewBody));
  memset(sFbViewRaw, 0, sizeof(sFbViewRaw));  // the file as read, kept for a re-wrap
  sFbViewRawLen = 0;
  memset(sFbViewLineOff, 0, sizeof(sFbViewLineOff));
  sFbViewLineCount = 0;
  sFbViewScroll = 0;
  sFbViewTruncated = false;
  fileBrowserRenderData.valid = false;
  oledFileBrowserNeedsInit = true;
}

bool oledFilePickerIsActive() { return sPickerActive; }

// Title accessor used by OLED_Utils.cpp's breadcrumb override.
const char* oledFilePickerTitle() {
  return sPickerActive ? sPickerReq.title : nullptr;
}

bool oledFilePickerPush(const FilePickerRequest& req) {
  if (sPickerActive) return false;  // already pending; caller must wait
  sPickerReq = req;
  sPickerActive = true;
  // Force the next prepareFileBrowserData to re-init under the new request:
  //   - navigate to startPath (instead of "/")
  //   - apply the visibility filter
  oledFileBrowserNeedsInit = true;
  return true;
}

// Resolve the picker — fire callback exactly once, clear state, pop mode.
// Called from inside prepareFileBrowserData's pending-action processing,
// which is the safe context (not inside an I2C transaction). After this
// returns, currentOledMode is the requester's mode (assuming oledMenuBack
// successfully popped) and the FileBrowser will not render again under
// the consumed picker.
static void firePickerCallback(const char* fullPath, bool cancelled) {
  // Snapshot before any mutation — the request slot gets cleared and
  // gOledFileManager's filter is released BEFORE we hand control back to
  // the requester, so the callback can freely re-push another picker.
  void (*onPicked)(const char*, bool) = sPickerReq.onPicked;
  OledMode requester = sPickerReq.requesterMode;

  sPickerActive = false;
  sPickerReq = FilePickerRequest{};
  if (gOledFileManager) gOledFileManager->setVisibilityFilter(nullptr);
  sFileBrowserPendingAction = FileBrowserPendingAction::NONE;
  fileBrowserRenderData.valid = false;

  // Pop back to the requester mode. After this currentOledMode == requester
  // (unless something funky happened to the stack — guarded below).
  oledMenuBack();

  // Lifecycle safety: if the user navigated AWAY from the requester mode
  // mid-picker (e.g. Home button took them elsewhere), don't fire — the
  // requester's locals may be invalidated. Drops the callback silently.
  if (onPicked && currentOledMode == requester) {
    onPicked(fullPath, cancelled);
  }
}

// ============================================================================
// Filesystem Source Switcher
// ============================================================================
// The browser supports multiple "sources" — places it can list files from.
//   LOCAL    — full VFS root, includes /sd as a virtual mount
//   SD_QUICK — jumps straight to /sd (saves the user a few presses)
//   PEER     — the bonded peer's filesystem, fetched via the FS_LIST_REQ /
//              FS_LIST_RESP ESP-NOW opcodes (see System_ESPNow_FsList.h)
//
// X button rotates through sources. Source indicator appears in the header.
//
// PEER source operates on its OWN state (sPeer*) and does NOT use FileManager
// — the existing FileManager is tightly coupled to local VFS access and the
// peer's listing comes pre-built over the wire. Navigation triggers fresh
// FS_LIST_REQ frames; replies populate sPeerEntries via a callback. The
// browser shows "Loading…" between request and reply, "(busy)" / "(not
// found)" / etc. on status errors, and the entries on success.

enum class FsSource : uint8_t {
  LOCAL    = 0,   // /  (VFS root — already includes /sd as virtual mount)
  SD_QUICK = 1,   // /sd (shortcut for users who live on SD)
  PEER     = 2,   // bonded peer's filesystem via FS_LIST_REQ
};

static FsSource sCurrentSource = FsSource::LOCAL;

// One-shot flag — set when X cycles the source, consumed by prepare to
// re-init the browser (navigate to the new source's root + clear filter).
static bool sSourceChangePending = false;

// Cycle to the next source. Picker mode is honored: cycling is suppressed
// while a picker is pending so callers don't get a different source than
// they asked for. Returns true if the source actually changed.
static bool cycleSourceForward() {
  if (sPickerActive) return false;  // picker scoped to its own startPath
  uint8_t next = (uint8_t)sCurrentSource + 1;
  if (next > (uint8_t)FsSource::PEER) next = 0;
  sCurrentSource = (FsSource)next;
  sSourceChangePending = true;
  oledFileBrowserNeedsInit = true;
  return true;
}

// Where each source roots its initial navigation. PEER returns nullptr —
// the peer-state handlers below take over and issue FS_LIST_REQs instead
// of touching FileManager.
static const char* sourceRootPath(FsSource s) {
  switch (s) {
    case FsSource::LOCAL:    return "/";
    case FsSource::SD_QUICK: return "/sd";
    case FsSource::PEER:     return nullptr;
  }
  return "/";
}

// ============================================================================
// PEER source state (only used while sCurrentSource == FsSource::PEER)
// ============================================================================
// Memory: sPeerEntries and the reply box are ps_alloc'd in PSRAM on first
// entry to the PEER source (2.4 KB each) and never freed for the device's
// lifetime — we'd just re-alloc them next time. DRAM cost is just the small
// pointers + state machine (~200 B).

#if ENABLE_ESPNOW

enum class PeerListStatus : uint8_t {
  IDLE        = 0,  // No peer connected, or just entered the source
  LOADING     = 1,  // Request in flight, waiting for reply / timeout
  READY       = 2,  // sPeerEntries holds a valid listing
  NOT_BONDED  = 3,  // No bonded peer is paired → show hint
  ERR_NOT_FOUND = 4,
  ERR_PERM    = 5,
  ERR_BUSY    = 6,  // Peer was already serving another request
  ERR_TIMEOUT = 7,  // No reply within FS_LIST_REQUEST_TIMEOUT_MS
  ERR_OTHER   = 8,
};

// Zero-init BSS in PSRAM. "/" is established at BOTH PEER-entry sites (the
// X-cycle in the input handler and oledFileBrowserStartEspNowReceive) before
// any PEER-gated reader can run; initFileBrowser() re-roots it per entry as
// before. Do NOT rely on init alone: the input pump runs every
// updateOledDisplay pass while prepare/init sits behind the render throttle.
// If a third `sCurrentSource = FsSource::PEER` site is ever added, it MUST
// also root this path.
EXT_RAM_BSS_ATTR static char sPeerPath[FILE_MANAGER_MAX_PATH];
static V4PayloadFsEntry* sPeerEntries = nullptr;  // ps_alloc on demand
static int            sPeerEntryCount = 0;
static int            sPeerSelectedIdx = 0;
static int            sPeerScrollOffset = 0;
static uint16_t       sPeerTotalEntries = 0;       // from reply (may exceed cached)
static bool           sPeerHasMore = false;
static PeerListStatus sPeerStatus = PeerListStatus::IDLE;
static uint32_t       sPeerCurrentReqId = 0;       // 0 = no request outstanding
static uint8_t        sPeerLastMac[6] = {0};       // remembered for callback validation

// A reply waits here for the display task. The reply callback runs on the
// ESP-NOW task and can fire before peerStartRequest has stored the id of the
// request it answers, so it only fills this box; peerDrainReply (display
// task) matches the id and is the one writer of the sPeer* state above.
struct PeerReplyBox {
  uint32_t reqId;
  uint8_t  status;        // FsListStatus
  uint8_t  entryCount;    // valid entries below
  uint8_t  hasMore;
  uint16_t totalEntries;
  V4PayloadFsEntry entries[FS_LIST_ENTRIES_PER_REPLY];
};
static PeerReplyBox* sPeerReplyBox = nullptr;      // ps_alloc with sPeerEntries
static volatile bool sPeerReplyReady = false;
static portMUX_TYPE  sPeerReplyMux = portMUX_INITIALIZER_UNLOCKED;

// ----------------------------------------------------------------------------
// Injected ESP-NOW file context. When the ESP-NOW device-detail view launches
// the browser via oledFileBrowserStartEspnow{Receive,Send}, it records WHICH
// peer and WHICH direction so the same OLED_FILE_BROWSER mode can:
//   RECEIVE — point the PEER source at this MAC (instead of the bonded peer)
//             and, on selecting a file, FS_GET it.
//   SEND    — drive the FilePickerRequest and, on pick, sendFileToMac to this MAC.
// NONE = ordinary local browsing (X-cycle), bond-mode PEER source uses BondedPeer.
// Cleared on browser reset / receive-exit / send-pick (see context lifecycle).
enum class EspNowFileCtx : uint8_t { NONE = 0, SEND = 1, RECEIVE = 2 };
static EspNowFileCtx sEspNowCtx = EspNowFileCtx::NONE;
static uint8_t       sEspNowCtxMac[6] = {0};
// Pending context set by the entry funcs and consumed once by initFileBrowser on
// the next (forward) entry. This makes a plain Tools->Files entry — which has NO
// pending — reliably reset the context to NONE, so a stale ESP-NOW target can't
// leak in if the user escaped a previous browse via the global Home button.
static EspNowFileCtx sEspNowCtxPending = EspNowFileCtx::NONE;
static uint8_t       sEspNowCtxPendingMac[6] = {0};

// Transient FS_GET (download) feedback shown in the PEER list view. Set on the
// render task (REQUESTING) and on BTC_TASK from the ack callback (terminal) —
// the callback only writes this enum, nothing heavier. Cleared on navigation.
enum class FsGetUi : uint8_t { NONE = 0, REQUESTING, OK, NOT_FOUND, DENIED, FAILED };
static volatile FsGetUi sGetUi = FsGetUi::NONE;

// Reply callback — runs on the ESP-NOW task. It only copies the reply into
// the box (the entries pointer is borrowed from the receive path); the display
// task applies it in peerDrainReply.
static void onPeerListReply(const uint8_t peerMac[6],
                            const V4PayloadFsListRespHeader* hdr,
                            const V4PayloadFsEntry* entries) {
  if (!hdr || !sPeerReplyBox) return;
  uint8_t n = hdr->entryCount;
  if (n > FS_LIST_ENTRIES_PER_REPLY) n = FS_LIST_ENTRIES_PER_REPLY;
  if (!entries) n = 0;
  portENTER_CRITICAL(&sPeerReplyMux);
  sPeerReplyBox->reqId        = hdr->reqId;
  sPeerReplyBox->status       = hdr->status;
  sPeerReplyBox->entryCount   = n;
  sPeerReplyBox->hasMore      = hdr->hasMore;
  sPeerReplyBox->totalEntries = hdr->totalEntries;
  if (n > 0) memcpy(sPeerReplyBox->entries, entries, n * sizeof(V4PayloadFsEntry));
  sPeerReplyReady = true;
  portEXIT_CRITICAL(&sPeerReplyMux);
}

// Display task: apply a waiting reply when it answers the request in flight.
// Any other reply (cancelled, or the user navigated since it was sent) is
// dropped.
static void peerDrainReply() {
  if (!sPeerReplyReady || !sPeerReplyBox) return;
  bool mine = false;
  uint8_t status = 0, n = 0, hasMore = 0;
  uint16_t totalEntries = 0;
  portENTER_CRITICAL(&sPeerReplyMux);
  if (sPeerReplyReady) {
    sPeerReplyReady = false;
    mine = sPeerCurrentReqId != 0 && sPeerReplyBox->reqId == sPeerCurrentReqId;
    if (mine) {
      status       = sPeerReplyBox->status;
      n            = sPeerReplyBox->entryCount;
      hasMore      = sPeerReplyBox->hasMore;
      totalEntries = sPeerReplyBox->totalEntries;
      if (status == FS_LIST_STATUS_OK && sPeerEntries && n > 0) {
        memcpy(sPeerEntries, sPeerReplyBox->entries, n * sizeof(V4PayloadFsEntry));
      }
    }
  }
  portEXIT_CRITICAL(&sPeerReplyMux);
  if (!mine) return;
  sPeerCurrentReqId = 0;

  switch ((FsListStatus)status) {
    case FS_LIST_STATUS_OK: {
      if (sPeerEntries) {
        sPeerEntryCount = n;
        sPeerTotalEntries = totalEntries;
        sPeerHasMore = hasMore != 0;
        sPeerSelectedIdx = 0;
        sPeerScrollOffset = 0;
        sPeerStatus = PeerListStatus::READY;
      } else {
        sPeerStatus = PeerListStatus::ERR_OTHER;
      }
      break;
    }
    case FS_LIST_STATUS_NOT_FOUND:   sPeerStatus = PeerListStatus::ERR_NOT_FOUND; break;
    case FS_LIST_STATUS_NOT_A_DIR:   sPeerStatus = PeerListStatus::ERR_NOT_FOUND; break;
    case FS_LIST_STATUS_PERM_DENIED: sPeerStatus = PeerListStatus::ERR_PERM;      break;
    case FS_LIST_STATUS_TOO_BUSY:    sPeerStatus = PeerListStatus::ERR_BUSY;      break;
    case FS_LIST_STATUS_NOT_READY:   sPeerStatus = PeerListStatus::ERR_OTHER;     break;
    case FS_LIST_STATUS_IO_ERROR:
    default:
      // The protocol module also synthesizes IO_ERROR on timeout. We can't
      // distinguish, so flag TIMEOUT when sCurrentReqId was the only thing
      // in flight (best guess).
      sPeerStatus = PeerListStatus::ERR_TIMEOUT;
      break;
  }
}

// Allocate the PSRAM entry cache and the reply box on first use. Idempotent —
// returns true if both are available (already allocated or just allocated).
static bool ensurePeerCache() {
  if (!sPeerEntries) {
    sPeerEntries = (V4PayloadFsEntry*)ps_alloc(
        FS_LIST_ENTRIES_PER_REPLY * sizeof(V4PayloadFsEntry),
        AllocPref::PreferPsram, "filebrowser.peer.entries");
  }
  if (!sPeerReplyBox) {
    sPeerReplyBox = (PeerReplyBox*)ps_alloc(
        sizeof(PeerReplyBox), AllocPref::PreferPsram, "filebrowser.peer.reply");
  }
  return sPeerEntries != nullptr && sPeerReplyBox != nullptr;
}

// Browsing or pulling a peer's files needs the same local authority as
// `remote:files`: an administrator at this display. The peer serves only its
// bonded partner; this is the human half of the gate. AuthBypass (display auth
// off) is not an administrator, exactly as for the remote command. The gate is
// the executor's (System_User.h hasAdminPrivilege).
static bool peerBrowseAuthorized() {
  return hasAdminPrivilege(oledFileBrowserAuthContext());
}

// Kick off a fresh FS_LIST_REQ for sPeerPath. Cancels any in-flight request
// first so a navigation-while-loading doesn't show stale entries.
static void peerStartRequest() {
  // Refuse before ensurePeerCache() so a refused user never allocates the
  // entry cache. ERR_PERM renders "Permission denied" and is not in the
  // A-button retry set; B exits as usual.
  if (!peerBrowseAuthorized()) {
    sPeerStatus = PeerListStatus::ERR_PERM;
    return;
  }
  if (!ensurePeerCache()) {
    sPeerStatus = PeerListStatus::ERR_OTHER;
    return;
  }
  uint8_t mac[6];
  if (sEspNowCtx != EspNowFileCtx::NONE) {
    // Driven by the ESP-NOW device-detail view: target the selected peer
    // directly (works without bond mode — FsList is base ESP-NOW now).
    memcpy(mac, sEspNowCtxMac, 6);
#if ENABLE_BONDED_MODE
  } else if (BondedPeer::isPaired() && BondedPeer::peerMacBytes(mac)) {
    // Legacy bond-mode PEER source reachable by X-cycling the sources.
#endif
  } else {
    sPeerStatus = PeerListStatus::NOT_BONDED;
    return;
  }
  memcpy(sPeerLastMac, mac, 6);

  // Cancel previous in-flight (no-op if already resolved).
  if (sPeerCurrentReqId != 0) {
    fsListCancel(sPeerCurrentReqId);
    sPeerCurrentReqId = 0;
  }

  uint32_t reqId = fsListSendRequest(mac, sPeerPath, /*startIndex=*/0, onPeerListReply);
  if (reqId == 0) {
    sPeerStatus = PeerListStatus::ERR_OTHER;
    return;
  }
  sPeerCurrentReqId = reqId;
  sPeerStatus = PeerListStatus::LOADING;
}

// Navigate the peer view to a new path. Trims trailing slashes, kicks request.
static void peerNavigateTo(const char* newPath) {
  strlcpy(sPeerPath, newPath, sizeof(sPeerPath));
  // Normalize: drop trailing slash unless path IS just "/"
  size_t n = strlen(sPeerPath);
  if (n > 1 && sPeerPath[n - 1] == '/') sPeerPath[n - 1] = '\0';
  if (sPeerPath[0] == '\0') strlcpy(sPeerPath, "/", sizeof(sPeerPath));
  sGetUi = FsGetUi::NONE;  // clear stale download feedback on fresh listing
  peerStartRequest();
}

// FS_GET ack — BTC_TASK context. Record terminal feedback only (no VFS/display).
// On OK the peer begins a FILE_* transfer that lands via the normal inbound path.
static void onEspNowGetAck(const uint8_t /*peerMac*/[6], const V4PayloadFsGetResp* ack) {
  // Toast the outcome (overlays any screen; the actual "Received" confirmation is
  // toasted from the inbound file-complete path once the bytes land). oledToastShow
  // is thread-safe + self-marks dirty, so it's safe from this BTC_TASK callback.
  if (!ack) { sGetUi = FsGetUi::FAILED; oledToastShow("Download failed", oled_message::kErrorDurationMs, OledUiIcon::ERROR); return; }
  switch ((FsListStatus)ack->status) {
    case FS_LIST_STATUS_OK:          sGetUi = FsGetUi::OK;        oledToastShow("Downloading file..."); break;
    case FS_LIST_STATUS_NOT_FOUND:   sGetUi = FsGetUi::NOT_FOUND; oledToastShow("File not found", oled_message::kErrorDurationMs, OledUiIcon::ERROR);      break;
    case FS_LIST_STATUS_PERM_DENIED: sGetUi = FsGetUi::DENIED;    oledToastShow("Permission denied", oled_message::kErrorDurationMs, OledUiIcon::ERROR);   break;
    default:                         sGetUi = FsGetUi::FAILED;    oledToastShow("Download failed", oled_message::kErrorDurationMs, OledUiIcon::ERROR);      break;
  }
}

// Go up one directory level in the peer view. At root, treats as exit (the
// input handler's NAVIGATE_BACK case handles the actual mode pop).
static bool peerNavigateUp() {
  if (strcmp(sPeerPath, "/") == 0) return false;  // already at root
  // Strip last segment
  char buf[FILE_MANAGER_MAX_PATH];
  strlcpy(buf, sPeerPath, sizeof(buf));
  char* lastSlash = strrchr(buf, '/');
  if (!lastSlash || lastSlash == buf) {
    strlcpy(sPeerPath, "/", sizeof(sPeerPath));
  } else {
    *lastSlash = '\0';
    strlcpy(sPeerPath, buf, sizeof(sPeerPath));
  }
  peerStartRequest();
  return true;
}

// Activate / A-button on the PEER list: enter folders; on a FILE, in RECEIVE
// context, FS_GET it (download to local VFS). Outside RECEIVE context a file
// is a no-op (the bond-mode browse source is list-only).
static void peerActivate() {
  if (sPeerStatus != PeerListStatus::READY) return;
  if (sPeerSelectedIdx < 0 || sPeerSelectedIdx >= sPeerEntryCount) return;
  const V4PayloadFsEntry& e = sPeerEntries[sPeerSelectedIdx];
  char joined[FILE_MANAGER_MAX_PATH];
  if (strcmp(sPeerPath, "/") == 0) {
    snprintf(joined, sizeof(joined), "/%s", e.name);
  } else {
    snprintf(joined, sizeof(joined), "%s/%s", sPeerPath, e.name);
  }
  if (e.isFolder) {
    peerNavigateTo(joined);
    return;
  }
  // File selected.
  if (sEspNowCtx == EspNowFileCtx::RECEIVE) {
    if (!peerBrowseAuthorized()) {
      sGetUi = FsGetUi::DENIED;
      oledToastShow("Permission denied", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      return;
    }
    sGetUi = FsGetUi::REQUESTING;
    if (fsGetSendRequest(sEspNowCtxMac, joined, onEspNowGetAck) == 0) {
      sGetUi = FsGetUi::FAILED;
    }
  }
}

// ----------------------------------------------------------------------------
// ESP-NOW Send: defer sendFileToMac onto cmd_exec so the multi-second
// FILE_START/DATA/END pump never blocks the OLED render/input task.
struct EspNowSendFileJob {
  uint8_t mac[6];
  char path[FILE_MANAGER_MAX_PATH];
  bool withLogin;                               // false: the bond partner, no login
  char user[kPublicUsernameMaxLen + 1];         // the receiving device's account
  char password[kPublicPasswordMaxLen + 1];     // wiped before the job is freed
};

// The receiver's login for the one firePickerCallback that hands the picked
// file to espnowSendOnPicked; null = send without one. Set and cleared by
// sendLoginPoll around that call only.
static const char* sSendLoginUserArg = nullptr;
static const char* sSendLoginPassArg = nullptr;

static void runEspNowSendFile(void* arg) {
  EspNowSendFileJob* j = (EspNowSendFileJob*)arg;
  if (!j) return;
  FileSendOutcome out;
  {
    SYSTEM_IDENTITY_SCOPE("oled.espnow.sendfile");  // read the local file at device level
    out = j->withLogin
        ? sendFileToMacResult(j->mac, String(j->path), kEspNowFileKindFile, j->user, j->password)
        : sendFileToMacResult(j->mac, String(j->path));
  }
  espnowcred::wipe(j->password, sizeof(j->password));
  // Completion confirmation (cmd_exec task), the receiver's answer (1.0 step
  // 7): Stored, Not stored (with the reason when it fits the toast), or
  // Unknown (no answer: check the peer's inbox). NoSession: nothing went out,
  // the encrypted session is still being opened — a retry in a few seconds
  // works.
  const bool stored = out.result == FileSendResult::Stored;
  char failText[48];
  snprintf(failText, sizeof(failText), "Not stored: %s", out.why && out.why[0] ? out.why : "failed");
  const char* text = stored                                       ? "File stored"
                   : out.result == FileSendResult::NoSession      ? "No session yet. Try again."
                   : out.result == FileSendResult::Unknown        ? "Sent, no answer. Check peer."
                                                                  : failText;
  oledToastShow(text,
                stored ? 2500 : oled_message::kErrorDurationMs,
                stored ? OledUiIcon::SUCCESS
                       : out.result == FileSendResult::Unknown ? OledUiIcon::WARNING : OledUiIcon::ERROR);
  free(j);
}

// Picker callback (fires after pop back to OLED_ESPNOW). Send the picked local
// file to the context peer; clear the context either way.
static void espnowSendOnPicked(const char* fullPath, bool cancelled) {
  EspNowFileCtx ctx = sEspNowCtx;
  uint8_t mac[6]; memcpy(mac, sEspNowCtxMac, 6);
  sEspNowCtx = EspNowFileCtx::NONE;
  if (cancelled || !fullPath || ctx != EspNowFileCtx::SEND) return;
  EspNowSendFileJob* j = (EspNowSendFileJob*)ps_alloc(
      sizeof(EspNowSendFileJob), AllocPref::DefaultHeap, "oled.espnow.sendfile.job");
  if (!j) { oledToastShow("Send failed", oled_message::kErrorDurationMs, OledUiIcon::ERROR); return; }
  memcpy(j->mac, mac, 6);
  strlcpy(j->path, fullPath, sizeof(j->path));
  j->withLogin = sSendLoginUserArg != nullptr;
  j->user[0] = '\0';
  j->password[0] = '\0';
  if (j->withLogin) {
    strlcpy(j->user, sSendLoginUserArg, sizeof(j->user));
    strlcpy(j->password, sSendLoginPassArg ? sSendLoginPassArg : "", sizeof(j->password));
  }
  if (!submitDeferredToCmdExec(runEspNowSendFile, j)) {
    espnowcred::wipe(j->password, sizeof(j->password));
    free(j);
    oledToastShow("Send failed", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
    return;
  }
  oledToastShow("Sending file...");  // instant feedback; the receiver's answer follows on completion
}

// ----------------------------------------------------------------------------
// ESP-NOW Send login (owner decision): a push is stored only with an account
// on the receiving device, so the picked file waits here while the keyboard
// asks for that device's user name, then its password (masked, no dictation).
// The bond partner takes a send without a login, so it is offered a skip
// first. Cancel at either keyboard returns to the picker list, nothing sent.
// Runs from the prepare pass (display task); confirm callbacks only move the
// stage, the prepare pass acts on it.
enum class SendLoginStage : uint8_t { NONE = 0, ASK_SKIP, SKIP_CHOSEN, LOGIN_CHOSEN, USER, PASSWORD };
static SendLoginStage sSendLoginStage = SendLoginStage::NONE;
EXT_RAM_BSS_ATTR static char sSendLoginPath[FILE_MANAGER_MAX_PATH];   // the picked file
EXT_RAM_BSS_ATTR static char sSendLoginUser[kPublicUsernameMaxLen + 1];  // public; the password is never kept here

static void sendLoginReset() {
  // A half-typed password lives in the shared keyboard buffer: clear it too.
  if ((sSendLoginStage == SendLoginStage::USER || sSendLoginStage == SendLoginStage::PASSWORD) &&
      (oledKeyboardIsActive() || oledKeyboardIsCompleted() || oledKeyboardIsCancelled())) {
    oledKeyboardReset();
  }
  sSendLoginStage = SendLoginStage::NONE;
  memset(sSendLoginPath, 0, sizeof(sSendLoginPath));
  memset(sSendLoginUser, 0, sizeof(sSendLoginUser));
}

static bool sendTargetIsBondPartner() {
#if ENABLE_BONDED_MODE
  uint8_t bond[6];
  return BondedPeer::isPaired() && BondedPeer::peerMacBytes(bond) && memcmp(bond, sEspNowCtxMac, 6) == 0;
#else
  return false;
#endif
}

static void sendLoginAskUser() {
  sSendLoginStage = SendLoginStage::USER;
  oledKeyboardInit("Peer user:", "", (int)kPublicUsernameMaxLen,
                   OledKeyboardDictationPolicy::ALLOW_PLAINTEXT);
}

// Guarded on the stage: a confirm answered after the user left is ignored.
static void sendLoginSkipYes(void*) {
  if (sSendLoginStage == SendLoginStage::ASK_SKIP) sSendLoginStage = SendLoginStage::SKIP_CHOSEN;
}
static void sendLoginSkipNo(void*) {
  if (sSendLoginStage == SendLoginStage::ASK_SKIP) sSendLoginStage = SendLoginStage::LOGIN_CHOSEN;
}

// The picker chose a file in SEND context: ask before handing it on.
static void sendLoginStart(const char* fullPath) {
  sendLoginReset();
  strlcpy(sSendLoginPath, fullPath, sizeof(sSendLoginPath));
  if (sendTargetIsBondPartner() &&
      oledConfirmRequest("Bond partner:", "Skip login?", sendLoginSkipYes, nullptr, true, sendLoginSkipNo)) {
    sSendLoginStage = SendLoginStage::ASK_SKIP;
    return;
  }
  sendLoginAskUser();
}

// Prepare-pass poll. True when the file was handed on (the picker popped
// back to OLED_ESPNOW): the caller ends this pass.
static bool sendLoginPoll() {
  switch (sSendLoginStage) {
    case SendLoginStage::SKIP_CHOSEN:
      sSendLoginStage = SendLoginStage::NONE;
      firePickerCallback(sSendLoginPath, false);  // no login args: a bond send
      sendLoginReset();
      return true;
    case SendLoginStage::LOGIN_CHOSEN:
      sendLoginAskUser();
      return false;
    case SendLoginStage::USER:
      if (oledKeyboardIsCompleted()) {
        strlcpy(sSendLoginUser, oledKeyboardGetText(), sizeof(sSendLoginUser));
        oledKeyboardReset();
        if (sSendLoginUser[0] == '\0') {
          oledToastShow("No user - not sent", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
          sendLoginReset();
          return false;
        }
        sSendLoginStage = SendLoginStage::PASSWORD;
        oledKeyboardInit("Peer password:", "", (int)kPublicPasswordMaxLen,
                         OledKeyboardDictationPolicy::DENY, /*masked=*/true);
      } else if (oledKeyboardIsCancelled()) {
        oledKeyboardReset();
        sendLoginReset();
      }
      return false;
    case SendLoginStage::PASSWORD:
      if (oledKeyboardIsCompleted()) {
        char password[kPublicPasswordMaxLen + 1];
        strlcpy(password, oledKeyboardGetText(), sizeof(password));
        oledKeyboardReset();  // clears the keyboard's copy
        sSendLoginStage = SendLoginStage::NONE;
        sSendLoginUserArg = sSendLoginUser;
        sSendLoginPassArg = password;
        firePickerCallback(sSendLoginPath, false);  // espnowSendOnPicked copies both into the job
        sSendLoginUserArg = nullptr;
        sSendLoginPassArg = nullptr;
        espnowcred::wipe(password, sizeof(password));
        sendLoginReset();
        return true;
      }
      if (oledKeyboardIsCancelled()) {
        oledKeyboardReset();
        sendLoginReset();
      }
      return false;
    default:
      return false;
  }
}

// ----------------------------------------------------------------------------
// Public entry points used by the ESP-NOW device-detail "Send / Receive" chooser.
void oledFileBrowserStartEspNowReceive(const uint8_t mac[6]) {
  memcpy(sEspNowCtxPendingMac, mac, 6);
  sEspNowCtxPending = EspNowFileCtx::RECEIVE;  // consumed by initFileBrowser
  sGetUi = FsGetUi::NONE;
  sCurrentSource = FsSource::PEER;     // browse the remote peer
  sSourceChangePending = true;         // make initFileBrowser issue the root FS_LIST_REQ
  strlcpy(sPeerPath, "/", sizeof(sPeerPath));  // zero-init BSS: root before any PEER-gated read
  oledFileBrowserNeedsInit = true;
  // Caller transitions: requestOledMode(OLED_FILE_BROWSER, "espnow.receive").
}

void oledFileBrowserStartEspNowSend(const uint8_t mac[6]) {
  memcpy(sEspNowCtxPendingMac, mac, 6);
  sEspNowCtxPending = EspNowFileCtx::SEND;  // consumed by initFileBrowser
  sCurrentSource = FsSource::LOCAL;         // pick from local FS (picker)
  FilePickerRequest req = {};
  strlcpy(req.title, "Send to peer", sizeof(req.title));
  strlcpy(req.startPath, "/", sizeof(req.startPath));
  req.filter = nullptr;
  req.onPicked = espnowSendOnPicked;
  req.requesterMode = OLED_ESPNOW;
  oledFilePickerPush(req);
  // Caller transitions: requestOledMode(OLED_FILE_BROWSER, "espnow.send").
}

#endif // ENABLE_ESPNOW

// ============================================================================
// File Browser Initialization
// ============================================================================

/**
 * Initialize file browser. Honors a pending picker request by jumping to
 * its startPath and applying its visibility filter; otherwise navigates
 * to the current source's root. PEER source short-circuits (no FileManager
 * navigation) — the placeholder render path takes over.
 */
static bool initFileBrowser() {
  if (gOledFileManager == nullptr) {
    // PSRAM placement-new: FileManager's ~5 KB is an inline cachedEntries[64] POD
    // array (FileEntry has no String), so the whole object moves off internal DRAM.
    // Allocated once and kept; release only with ps_delete, never `delete`.
    void* fmBuf = ps_alloc(sizeof(FileManager), AllocPref::PreferPsram, "oled.filemgr");
    if (fmBuf == nullptr) {
      return false;
    }
    gOledFileManager = new (fmBuf) FileManager();
  }

#if ENABLE_ESPNOW
  // Consume any pending ESP-NOW context exactly once. A normal Tools->Files
  // entry has no pending, so this reliably clears a stale context (and target
  // MAC) from a previous send/receive that the user may have escaped via Home.
  sEspNowCtx = sEspNowCtxPending;
  if (sEspNowCtxPending != EspNowFileCtx::NONE) memcpy(sEspNowCtxMac, sEspNowCtxPendingMac, 6);
  sEspNowCtxPending = EspNowFileCtx::NONE;
#endif

  if (sPickerActive) {
    // Picker mode: filter first (changes loadDirectory's compaction step
    // before the navigate), then navigate to the requested start dir.
    gOledFileManager->setVisibilityFilter(sPickerReq.filter);
    const char* startPath = sPickerReq.startPath[0] ? sPickerReq.startPath : "/";
    if (!gOledFileManager->navigate(startPath)) {
      // Bad startPath (deleted, no permission, doesn't exist) — fall back to
      // root rather than wedge. Filter still applies for consistency.
      gOledFileManager->navigate("/");
    }
  } else {
    // Viewer mode: clear any stale filter from a previous picker session.
    gOledFileManager->setVisibilityFilter(nullptr);

    const char* root = sourceRootPath(sCurrentSource);
    if (root) {
      // LOCAL / SD_QUICK: always navigate to the source's root on init.
      // navigate() unconditionally re-loads the directory cache, which is
      // critical because:
      //   (a) on the very first init, the FileManager is fresh — its
      //       constructor seeds currentPath="/" but does NOT run
      //       loadDirectory. Without navigate() here the cache stays
      //       empty and the browser shows zero files.
      //   (b) on subsequent mode entries (oledFileBrowserNeedsInit=true
      //       is set on every entry by OLED_Utils.cpp:5276), the legacy
      //       behavior was "land at root" — preserve that.
      //   (c) we're now inside the ExecIdentityGuard scope from
      //       prepareFileBrowserData above, so the cache loads under the
      //       LOCAL_DISPLAY identity — recovers from the G2-style "first
      //       load under ANON, stuck empty forever" failure mode.
      gOledFileManager->navigate(root);
    }
#if ENABLE_ESPNOW
    else if (sCurrentSource == FsSource::PEER && sSourceChangePending) {
      // PEER source: kick a fresh FS_LIST_REQ at root. The display path
      // shows LOADING / error / entries based on sPeerStatus.
      strlcpy(sPeerPath, "/", sizeof(sPeerPath));
      sPeerSelectedIdx = 0;
      sPeerScrollOffset = 0;
      sPeerEntryCount = 0;
      peerStartRequest();
    }
#endif
    sSourceChangePending = false;
  }
  oledFileBrowserNeedsInit = false;
  return true;
}

// ============================================================================
// File Browser Rendered (two-phase rendering)
// ============================================================================

/**
 * Render file browser to OLED display
 * Compact layout for 128x64 screen:
 * - Line 0-9: Path (truncated)
 * - Line 10-53: File list (5 items, 9px each)
 * - Line 54-63: Navigation hints
 */
// Gather file browser data (called OUTSIDE I2C transaction to avoid blocking gamepad)
void prepareFileBrowserData() {
  // INSTALL OLED LOCAL_DISPLAY IDENTITY FOR THIS RENDER PASS.
  //
  // The OLED render task runs on the main loop, which has NO sticky identity
  // install — its TLS slot defaults to ANON. Without this guard, FileManager
  // / VFS::*Guarded calls deny every read and the browser shows an empty
  // listing for the rest of the boot (the cache caches the empty result and
  // never re-loads under a fresh identity).
  //
  // The G2 file browser hit this same bug and solved it via G2HijackCtxGuard
  // — see G2_Page_Files.cpp g2ShowFilesMenu / g2FilesHandleTap. This is the
  // OLED counterpart. The earlier comment claiming "sticky SYSTEM install in
  // app_main" was stale — that pattern was removed when identity moved to
  // per-task TLS (see commit history on System_AuthIdentity).
  //
  // OledFileBrowserCtxGuard installs:
  //   * Identity = OLED owner's synchronized session mirror (or
  //     "AuthBypass" when displayRequireAuth is off)
  //   * Notification source = NOTIF_SOURCE_OLED with the same user as
  //     subsource — anything via notify*() from this pass attributes to
  //     "OLED / <user>" instead of whichever stale context this render
  //     task last held. (Rename/delete run as OLED commands on cmd_exec
  //     with their own identity; see fbSubmitMutate.)
  // Both via the composed CommandIdentityScope primitive — see G2HijackCtx-
  // Guard for the parallel construction on the G2 side.
  OledFileBrowserCtxGuard ctxGuard;

#if ENABLE_ESPNOW
  // A peer listing that arrived since the last pass.
  peerDrainReply();
#endif

  // Initialize or reinitialize if needed
  if (!gOledFileManager || oledFileBrowserNeedsInit) {
    if (!initFileBrowser()) {
      fileBrowserRenderData.valid = false;
      return;
    }
  }

  if (sFbRescanWanted) {
    sFbRescanWanted = false;
    gOledFileManager->forceRescan();
  }

  // Rename-keyboard completion poll. While the keyboard is up, all input is
  // centrally intercepted (the mode's inputFunc is never called); once the
  // user completes/cancels we land here on the next prepare pass — INSIDE the
  // identity guard, which resolving the selected path requires.
  if (sFbRenameActive) {
    if (oledKeyboardIsCompleted()) {
      String newName = oledKeyboardGetText();
      newName.trim();
      oledKeyboardReset();
      sFbRenameActive = false;
      if (newName.length() == 0) {
        oledToastShow("Empty name - kept", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
      } else {
        fbToastMutate(fbRenameSelected(newName), kFbRenameTexts);
      }
      sFbLevel = FbLevel::LIST;
    } else if (oledKeyboardIsCancelled()) {
      oledKeyboardReset();
      sFbRenameActive = false;
      sFbLevel = FbLevel::ACTION_MENU;   // back to the menu, nothing changed
    }
  }

#if ENABLE_ESPNOW
  // ESP-NOW Send login prompts; true = the file went on and the picker popped.
  if (sendLoginPoll()) return;
#endif

  // Process pending navigation actions (filesystem I/O happens here, OUTSIDE I2C transaction)
  if (sFileBrowserPendingAction != FileBrowserPendingAction::NONE) {
    switch (sFileBrowserPendingAction) {
      case FileBrowserPendingAction::NAVIGATE_INTO: {
        FileEntry entry;
        if (gOledFileManager->getCurrentItem(entry)) {
          if (entry.isFolder) {
            gOledFileManager->navigateInto();
          } else {
            // Resolve the full native path (used by both picker and the
            // .hwmap fallback); entry.name is a bounded display copy.
            String fullPath;
            if (!gOledFileManager->getSelectedPath(fullPath)) {
              oledToastShow("Entry unavailable", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
              break;
            }

            if (sPickerActive) {
#if ENABLE_ESPNOW
              // ESP-NOW Send: ask for the receiver's login first (sendLoginPoll
              // fires the callback once it has it).
              if (sEspNowCtx == EspNowFileCtx::SEND) {
                sendLoginStart(fullPath.c_str());
                break;
              }
#endif
              // Picker mode wins: fire callback and pop. firePickerCallback
              // clears sFileBrowserPendingAction itself, but we return early
              // here too so the post-switch `= NONE` below doesn't re-clobber
              // any pending state the callback might have set up.
              firePickerCallback(fullPath.c_str(), false);
              return;
            }

#if ENABLE_GPS_SENSOR && ENABLE_MAPS
            // Viewer-mode fallback: .hwmap files auto-load into the map.
            // Preserves the legacy "browse to find a map" workflow that
            // existed before the picker layer was added.
            if (fullPath.endsWith(".hwmap")) {
              if (MapCore::loadMapFile(fullPath.c_str())) {
                requestOledMode(OLED_GPS_MAP, "filebrowser.loadmap", false);
                gMapCenterSet = false;
                gMapManuallyPanned = false;
              }
              break;   // .hwmap handled — don't also open the action menu
            }
#endif
            // Regular file: open the per-file action menu (View/Rename/
            // Delete). Replaces the old silent no-op. Snapshot the name for
            // display; the actual ops act on the current selection, which
            // can't move while a menu/overlay owns input.
            strlcpy(sFbActionName, entry.name, sizeof(sFbActionName));
            // "View" for text, Pretty/JSON View for JSON, from the classifier
            // the G2 lens shares (images and binaries get Rename/Delete only).
            sFbActionViewable = fileKindIsReadableText(fileKindForName(entry.name));
            sFbActionJson = (fileKindForName(entry.name) == FileKind::Json);
            // Fresh entry: start the shared action menu at the top row.
            fbInitActionScroll();
            sFbActionScroll.selectedIndex = 0;
            sFbActionScroll.scrollOffset = 0;
            sFbLevel = FbLevel::ACTION_MENU;
          }
        }
        break;
      }
      case FileBrowserPendingAction::LOAD_VIEW:
      case FileBrowserPendingAction::LOAD_PRETTY_VIEW: {
        const bool pretty =
            (sFileBrowserPendingAction == FileBrowserPendingAction::LOAD_PRETTY_VIEW);
        FileEntry entry;
        if (gOledFileManager->getCurrentItem(entry) && !entry.isFolder) {
          if (entry.size > kFbViewMaxFile) {
            // FileManager::readFile pulls the whole file byte-at-a-time into
            // a String — refuse big files here; serial `fileview` pages them.
            oledToastShow("Too big - use fileview", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
            sFbLevel = FbLevel::LIST;
            break;
          }
          String content;
          if (gOledFileManager->readSelectedFile(content)) {
            // Sealed capture? Reveal for display — the read ran under the
            // OLED browser's guarded identity; the magic line stays visible.
            // Rows open only with the class of the path they are read at.
            String selected, classPath;
            if (!gOledFileManager->getSelectedPath(selected) || !normalizeFsPath(selected, classPath)) classPath = "";
            captureCryptoRevealText(classPath.c_str(), content);
            fbOpenView(content, pretty);
            sFbLevel = FbLevel::VIEW;
          } else {
            oledToastShow("Read failed", oled_message::kErrorDurationMs, OledUiIcon::ERROR);
            sFbLevel = FbLevel::LIST;
          }
        } else {
          sFbLevel = FbLevel::LIST;
        }
        break;
      }
      case FileBrowserPendingAction::DELETE_SELECTED: {
        // Set ONLY by the confirm dialog's Yes callback (which runs on the
        // input path with no identity guard — the path is resolved here,
        // under ctxGuard, and the delete runs as an OLED command).
        fbToastMutate(fbDeleteSelected(), kFbDeleteTexts);
        sFbLevel = FbLevel::LIST;
        break;
      }
      case FileBrowserPendingAction::NAVIGATE_UP:
        gOledFileManager->navigateUp();
        break;
      case FileBrowserPendingAction::NAVIGATE_BACK:
        if (strcmp(gOledFileManager->getCurrentPath(), "/") == 0) {
          // At root → exiting the browser. Picker mode treats this as
          // cancel; viewer mode just pops back to whoever opened Files.
          if (sPickerActive) {
            firePickerCallback(nullptr, true);
            return;
          }
          sFileBrowserPendingAction = FileBrowserPendingAction::NONE;
          fileBrowserRenderData.valid = false;
          oledMenuBack();
          return;
        } else {
          gOledFileManager->navigateUp();
        }
        break;
      default:
        break;
    }
    sFileBrowserPendingAction = FileBrowserPendingAction::NONE;
  }
  
  // Gather all data needed for rendering
  strncpy(fileBrowserRenderData.path, gOledFileManager->getCurrentPath(), FILE_MANAGER_MAX_PATH - 1);
  fileBrowserRenderData.path[FILE_MANAGER_MAX_PATH - 1] = '\0';
  fileBrowserRenderData.itemCount = gOledFileManager->getItemCount();
  fileBrowserRenderData.selectedIdx = gOledFileManager->getSelectedIndex();
  // Fetch the display viewport rather than the service's default four-row page.
  const int rows = min(oledVisibleRows(10, 1, 4), FILE_BROWSER_PAGE_CAPACITY);
  fileBrowserRenderData.pageStart = max(0, fileBrowserRenderData.selectedIdx - rows + 1);
  fileBrowserRenderData.pageEnd = min(fileBrowserRenderData.itemCount, fileBrowserRenderData.pageStart + rows);
  
  // Pre-fetch all visible items (filesystem I/O happens here)
  int itemsFetched = 0;
  for (int i = fileBrowserRenderData.pageStart; i < fileBrowserRenderData.pageEnd && i < fileBrowserRenderData.itemCount && itemsFetched < FILE_BROWSER_PAGE_CAPACITY; i++) {
    if (gOledFileManager->getItem(i, fileBrowserRenderData.items[itemsFetched])) {
      itemsFetched++;
    }
  }
  
  // Determine if selected item is a folder (for footer hints)
  fileBrowserRenderData.selectedIsFolder = false;
  if (fileBrowserRenderData.itemCount > 0) {
    int selectedItemIdx = fileBrowserRenderData.selectedIdx - fileBrowserRenderData.pageStart;
    if (selectedItemIdx >= 0 && selectedItemIdx < FILE_BROWSER_PAGE_CAPACITY && selectedItemIdx < itemsFetched) {
      fileBrowserRenderData.selectedIsFolder = fileBrowserRenderData.items[selectedItemIdx].isFolder;
    }
  }
  
  fileBrowserRenderData.valid = true;
}

// Render file browser from pre-gathered data (called INSIDE I2C transaction)
void displayFileBrowserRendered() {
  if (!oledDisplay || !oledConnected) return;

#if ENABLE_ESPNOW
  // PEER source — render from sPeerEntries (populated via FS_LIST_RESP).
  if (sCurrentSource == FsSource::PEER) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);

    // Status banner / error states
    const char* statusLine = nullptr;
    switch (sPeerStatus) {
      case PeerListStatus::NOT_BONDED:    statusLine = "No bonded peer"; break;
      case PeerListStatus::LOADING:       statusLine = "Loading..."; break;
      case PeerListStatus::ERR_NOT_FOUND: statusLine = "Path not found"; break;
      case PeerListStatus::ERR_PERM:      statusLine = "Permission denied"; break;
      case PeerListStatus::ERR_BUSY:      statusLine = "Peer busy - retry"; break;
      case PeerListStatus::ERR_TIMEOUT:   statusLine = "Peer not responding"; break;
      case PeerListStatus::ERR_OTHER:     statusLine = "Error"; break;
      case PeerListStatus::IDLE:          statusLine = "Press X to switch"; break;
      case PeerListStatus::READY:         statusLine = nullptr; break;
    }
    if (statusLine) {
      int y = OLED_CONTENT_START_Y;
      oledDisplay->setCursor(0, y); oledDisplay->print("Peer: ");
      // Show truncated peer mac last 2 octets so the user knows which peer
      char tail[8];
      snprintf(tail, sizeof(tail), "%02X:%02X", sPeerLastMac[4], sPeerLastMac[5]);
      oledDisplay->print(tail);
      y += 14;
      oledDisplay->setCursor(0, y); oledDisplay->println(statusLine);
      y += 10;
      oledDisplay->setCursor(0, y); oledDisplay->print("Path: ");
      oledDisplay->print(sPeerPath);
      return;
    }

    // READY — render entries
    const int itemHeight = 10;
    // The bottom content row carries the download state or "M/N": the list
    // gives it up while one shows.
    const bool bottomLine = sGetUi != FsGetUi::NONE || sPeerHasMore || sPeerTotalEntries > sPeerEntryCount;
    const int maxVisible = max(1, oledVisibleRows(10, 1, 4) - (bottomLine ? 1 : 0));
    int startY = OLED_CONTENT_START_Y + 1;

    // Clamp + scroll math
    if (sPeerEntryCount == 0) {
      oledDisplay->setCursor(20, OLED_CONTENT_START_Y + 20);
      oledDisplay->print("(empty)");
    } else {
      // Keep cursor visible
      if (sPeerSelectedIdx < sPeerScrollOffset) sPeerScrollOffset = sPeerSelectedIdx;
      if (sPeerSelectedIdx >= sPeerScrollOffset + maxVisible) {
        sPeerScrollOffset = sPeerSelectedIdx - maxVisible + 1;
      }
      for (int i = 0; i < maxVisible && (sPeerScrollOffset + i) < sPeerEntryCount; i++) {
        int idx = sPeerScrollOffset + i;
        const V4PayloadFsEntry& e = sPeerEntries[idx];
        int y = startY + i * itemHeight;
        bool selected = (idx == sPeerSelectedIdx);
        if (selected) {
          oledDisplay->fillRect(0, y, SCREEN_WIDTH, itemHeight - 1, DISPLAY_COLOR_WHITE);
          oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
        } else {
          oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
        }
        // Folder names keep their '/'; the field ends before the arrow column.
        char line[72];
        if (e.isFolder) snprintf(line, sizeof(line), "%s/", e.name);
        else            snprintf(line, sizeof(line), "%s", e.name);
        const uint16_t ink = selected ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
        oledTextFieldDraw(oledDisplay, 2, y + 1, SCREEN_WIDTH - 7 - 2 - 2, line, ink, ink, selected, &sPeerSelectedIdx);
      }
      oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      // Scroll arrows + "x of N"
      if (sPeerScrollOffset > 0) {
        oledDisplay->setCursor(SCREEN_WIDTH - 7, OLED_CONTENT_START_Y);
        oledDisplay->print("^");
      }
      if (sPeerScrollOffset + maxVisible < sPeerEntryCount) {
        oledDisplay->setCursor(SCREEN_WIDTH - 7, OLED_CONTENT_START_Y + (maxVisible - 1) * itemHeight);
        oledDisplay->print("v");
      }
      // Bottom content line: FS_GET download feedback takes priority over the
      // "M/N" pagination indicator while a download is in progress / just done.
      const char* getMsg = nullptr;
      switch (sGetUi) {
        case FsGetUi::REQUESTING: getMsg = "Requesting file..."; break;
        case FsGetUi::OK:         getMsg = "Downloading...";      break;
        case FsGetUi::NOT_FOUND:  getMsg = "File not found";      break;
        case FsGetUi::DENIED:     getMsg = "Permission denied";   break;
        case FsGetUi::FAILED:     getMsg = "Download failed";     break;
        case FsGetUi::NONE:       getMsg = nullptr;               break;
      }
      if (getMsg) {
        oledDisplay->setCursor(0, oledContentBottom() - 7);
        oledDisplay->print(getMsg);
      } else if (sPeerHasMore || sPeerTotalEntries > sPeerEntryCount) {
        char ftr[24];
        snprintf(ftr, sizeof(ftr), "%d/%u%s", sPeerEntryCount,
                 (unsigned)sPeerTotalEntries, sPeerHasMore ? "+" : "");
        oledDisplay->setCursor(0, oledContentBottom() - 7);
        oledDisplay->print(ftr);
      }
    }
    return;
  }
#endif // ENABLE_ESPNOW

  // Rename keyboard owns the whole content area while active.
  if (oledKeyboardDrawIfActive(oledDisplay)) return;

  // Per-file action menu (View(s) / Rename / Delete / Back) — shared scrolling list
  // (OledScrollState) with the filename on a one-line header above it, so the
  // options fit the content area and scroll instead of spilling under the footer.
  if (sFbLevel == FbLevel::ACTION_MENU) {
    fbPopulateActionScroll();
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    // Filename header on one bounded row.
    oledTextFieldDraw(oledDisplay, 0, OLED_CONTENT_START_Y, SCREEN_WIDTH, sFbActionName,
                      DISPLAY_COLOR_WHITE, DISPLAY_COLOR_WHITE, false, &sFbActionScroll);
    // List rendered one row below the header via the shared single-line renderer.
    oledScrollRenderSimple(oledDisplay, &sFbActionScroll, /*showSelection=*/true,
                           OLED_CONTENT_START_Y + 8);
    return;
  }

  // Text viewer: line-scrolled wrapped body (CLI-viewer window model).
  if (sFbLevel == FbLevel::VIEW) {
    fbRewrapIfTurned();
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    const int visible = fbViewVisibleLines();
    const int maxScroll = (sFbViewLineCount > visible) ? (sFbViewLineCount - visible) : 0;
    if (sFbViewScroll > maxScroll) sFbViewScroll = maxScroll;
    int y = OLED_CONTENT_START_Y;
    for (int i = 0; i < visible && (sFbViewScroll + i) < sFbViewLineCount; i++) {
      const uint16_t off = sFbViewLineOff[sFbViewScroll + i];
      char line[kFbViewCols + 2];
      size_t l = 0;
      for (const char* p = sFbViewBody + off;
           *p && *p != '\n' && l < (size_t)kFbViewCols + 1; ++p) {
        line[l++] = *p;
      }
      line[l] = '\0';
      oledDisplay->setCursor(0, y);
      oledDisplay->print(line);
      y += 10;
    }
    // Scroll indicators + truncation marker on the right edge.
    if (sFbViewScroll > 0) {
      oledDisplay->setCursor(SCREEN_WIDTH - 6, OLED_CONTENT_START_Y);
      oledDisplay->print("\x18");
    }
    if (sFbViewScroll < maxScroll) {
      oledDisplay->setCursor(SCREEN_WIDTH - 6, OLED_CONTENT_START_Y + (visible - 1) * 10);
      oledDisplay->print("\x19");
    } else if (sFbViewTruncated) {
      oledDisplay->setCursor(0, OLED_CONTENT_START_Y + (visible - 1) * 10);
      oledDisplay->print("[truncated]");
    }
    return;
  }

  if (!fileBrowserRenderData.valid) {
    oledDisplay->setTextSize(1);
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(0, OLED_CONTENT_START_Y);
    oledDisplay->println("Init failed!");
    return;
  }
  
  // Layout constants (matching menu style) - adjusted for global header
  // Portrait stacks the pane: the icon and its size on top, a rule on y55,
  // the list under it (10 px rows from y57), as the launcher does.
  namespace P = oled_layout::portrait;
  const bool tall = oledPortrait();
  const int listWidth = tall ? P::kListSelectW : 78;  // Width for text list area
  const int iconAreaX = tall ? 0 : 88;                 // X position for icon area
  const int iconSize = 32;        // Full size icon for selected item
  const int itemHeight = 10;      // Height per item
  const int startY = tall ? P::kPaneListY : OLED_CONTENT_START_Y + 1;  // Start 1px below header
  const int maxVisibleItems = min(tall ? (oledContentBottom() - startY + 2) / itemHeight
                                       : oledVisibleRows(10, 1, 4),
                                  FILE_BROWSER_PAGE_CAPACITY);
  
  // Header is now drawn globally
  oledDisplay->setTextSize(1);
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  
  // Draw the separator between the list and the icon area
  if (tall) oledDisplay->drawFastHLine(0, P::kPaneRuleY, SCREEN_WIDTH, DISPLAY_COLOR_WHITE);
  else oledDisplay->drawFastVLine(84, OLED_CONTENT_START_Y, OLED_CONTENT_HEIGHT, DISPLAY_COLOR_WHITE);
  
  // Calculate scroll offset to keep selected item visible
  int scrollOffset = 0;
  if (fileBrowserRenderData.selectedIdx >= maxVisibleItems) {
    scrollOffset = fileBrowserRenderData.selectedIdx - maxVisibleItems + 1;
  }
  
  // === File List (text list on left) ===
  int itemIdx = 0;
  for (int i = 0; i < maxVisibleItems && (scrollOffset + i) < fileBrowserRenderData.itemCount; i++) {
    int idx = scrollOffset + i;
    int y = startY + i * itemHeight;
    
    // Get the item from pre-fetched data
    if (idx >= fileBrowserRenderData.pageStart && idx < fileBrowserRenderData.pageEnd && itemIdx < FILE_BROWSER_PAGE_CAPACITY) {
      FileEntry& entry = fileBrowserRenderData.items[itemIdx];
      itemIdx++;
      
      bool isSelected = (idx == fileBrowserRenderData.selectedIdx);
      
      // Highlight selected item (1px shorter to create gap, no -1 offset)
      if (isSelected) {
        oledDisplay->fillRect(0, y, listWidth, itemHeight - 1, DISPLAY_COLOR_WHITE);
        oledDisplay->setTextColor(DISPLAY_COLOR_BLACK);
      } else {
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
      }
      
      // The whole name in a field inside the list pane: the selected row
      // scrolls a long name instead of cutting it (OLED_TextField.h).
      const uint16_t ink = isSelected ? DISPLAY_COLOR_BLACK : DISPLAY_COLOR_WHITE;
      oledTextFieldDraw(oledDisplay, 2, y + 1, listWidth - 3, entry.name, ink, ink, isSelected,
                        &fileBrowserRenderData);
    }
  }
  
  // Reset text color
  oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
  
  // === Draw selected item's icon and info on the right ===
  if (fileBrowserRenderData.itemCount > 0) {
    // Get selected item
    int selectedItemIdx = fileBrowserRenderData.selectedIdx - fileBrowserRenderData.pageStart;
    if (selectedItemIdx >= 0 && selectedItemIdx < FILE_BROWSER_PAGE_CAPACITY) {
      FileEntry& selectedEntry = fileBrowserRenderData.items[selectedItemIdx];
      
      // Center the icon and its one-line label together between header/footer.
      const int infoHeight = 8;
      const int infoGap = 2;
      const int groupHeight = iconSize + infoGap + infoHeight;
      int iconX = tall ? 1 : iconAreaX + (SCREEN_WIDTH - iconAreaX - iconSize) / 2;
      int iconY = tall ? P::kPaneIconY : OLED_CONTENT_START_Y + (OLED_CONTENT_HEIGHT - groupHeight) / 2;
      
      if (selectedEntry.isFolder) {
        oledDrawIcon(oledDisplay, "folder", iconX, iconY, DISPLAY_COLOR_WHITE);
      } else {
        const char* ext = strrchr(selectedEntry.name, '.');
        const char* iconName = getIconNameForExtension(ext ? ext + 1 : "");
        oledDrawIcon(oledDisplay, iconName, iconX, iconY, DISPLAY_COLOR_WHITE);
      }
      
      // Draw file info below icon (beside it in portrait)
      int textY = tall ? iconY + 12 : iconY + iconSize + infoGap;
      if (tall) {
        oledDisplay->setCursor(iconSize + 4, textY);
        if (selectedEntry.isFolder) oledDisplay->print("Dir");
        else {
          // The size beside the icon: the number, then its unit under it.
          const String sizeStr = formatFileSize(selectedEntry.size);
          const int space = sizeStr.indexOf(' ');
          oledDisplay->print(space < 0 ? sizeStr : sizeStr.substring(0, space));
          if (space >= 0) {
            oledDisplay->setCursor(iconSize + 4, textY + 9);
            oledDisplay->print(sizeStr.substring(space + 1));
          }
        }
      } else if (textY + infoHeight <= OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT) {
        oledDisplay->setTextSize(1);
        oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
        
        // Show file size or folder indicator
        if (selectedEntry.isFolder) {
          oledDisplay->setCursor(iconAreaX + 2, textY);
          oledDisplay->print("Folder");
        } else {
          String sizeStr = formatFileSize(selectedEntry.size);
          // Center the size text
          int sizeWidth = sizeStr.length() * 6;
          int sizeX = iconAreaX + (SCREEN_WIDTH - iconAreaX - sizeWidth) / 2;
          oledDisplay->setCursor(sizeX, textY);
          oledDisplay->print(sizeStr);
        }
      }
    }
  }
  
  // Show empty message if no items
  if (fileBrowserRenderData.itemCount == 0) {
    oledDisplay->setTextColor(DISPLAY_COLOR_WHITE);
    oledDisplay->setCursor(tall ? 1 : 20, tall ? startY : 30);
    oledDisplay->print("(empty)");
  }
  
  // Draw scroll indicators if needed (must stay within content area)
  const int markX = tall ? SCREEN_WIDTH - 6 : 78;
  if (scrollOffset > 0) {
    oledDisplay->setCursor(markX, tall ? startY : OLED_CONTENT_START_Y + 1);
    oledDisplay->print("^");
  }
  if (scrollOffset + maxVisibleItems < fileBrowserRenderData.itemCount) {
    int scrollDownY = tall ? startY + (maxVisibleItems - 1) * itemHeight : OLED_CONTENT_START_Y + OLED_CONTENT_HEIGHT - 9;
    oledDisplay->setCursor(markX, scrollDownY);
    oledDisplay->print("v");
  }
  
  // Note: Footer navigation hints now handled by global footer system
  // Don't call display() here - let updateOledDisplay() render footer and display in same frame
}

// ============================================================================
// File Browser Navigation Functions
// ============================================================================

/**
 * File browser navigation functions, called from fileBrowserInputHandler.
 * One step per nav event or button press: the input layer (gNavEvents) paces
 * joystick repeats and edge-detects buttons.
 */
void oledFileBrowserUp() {
  if (!gOledFileManager) return;

  gOledFileManager->moveUp();
  // Display will update on next updateOledDisplay() call
}

void oledFileBrowserDown() {
  if (!gOledFileManager) return;

  gOledFileManager->moveDown();
  // Display will update on next updateOledDisplay() call
}

void oledFileBrowserSelect() {
  if (!gOledFileManager) return;

  // Deferred: prepareFileBrowserData() does the filesystem work, outside the
  // I2C transaction.
  sFileBrowserPendingAction = FileBrowserPendingAction::NAVIGATE_INTO;
}

void oledFileBrowserBack() {
  if (!gOledFileManager) return;

  // Deferred: prepareFileBrowserData() does the filesystem work, outside the
  // I2C transaction.
  sFileBrowserPendingAction = FileBrowserPendingAction::NAVIGATE_BACK;
}

// ============================================================================
// File Browser Input Handler (registered via OledModeEntry)
// ============================================================================

static bool fileBrowserInputHandler(int deltaX, int deltaY, uint32_t newlyPressed) {
#if ENABLE_ESPNOW
  // PEER source operates on its own state (sPeer*) — input goes through the
  // peerNavigateUp/peerActivate helpers rather than oledFileBrowserUp/etc.
  if (sCurrentSource == FsSource::PEER) {
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X)) {
      // In an ESP-NOW receive context the user chose "Receive from peer X" —
      // don't let X yank them to a different source. Plain bond-mode browse
      // (ctx==NONE) keeps the source-cycle behavior.
      if (sEspNowCtx == EspNowFileCtx::NONE) cycleSourceForward();
      return true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      // Try to go up a directory first. If already at root, exit the browser.
      if (!peerNavigateUp()) {
        if (sPeerCurrentReqId != 0) {
          fsListCancel(sPeerCurrentReqId);
          sPeerCurrentReqId = 0;
        }
        // Leaving an ESP-NOW receive: restore LOCAL so the next plain Tools->Files
        // entry isn't stuck in the PEER source (X-cycle choices are preserved).
        if (sEspNowCtx == EspNowFileCtx::RECEIVE) sCurrentSource = FsSource::LOCAL;
        sEspNowCtx = EspNowFileCtx::NONE;
        oledMenuBack();
      }
      return true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
      // Retry on error states; enter folder on READY
      if (sPeerStatus == PeerListStatus::READY) {
        peerActivate();
      } else if (sPeerStatus == PeerListStatus::ERR_BUSY ||
                 sPeerStatus == PeerListStatus::ERR_TIMEOUT ||
                 sPeerStatus == PeerListStatus::NOT_BONDED) {
        peerStartRequest();  // retry
      }
      return true;
    }
    if (gNavEvents.up) {
      if (sPeerStatus == PeerListStatus::READY && sPeerSelectedIdx > 0) {
        sPeerSelectedIdx--;
      }
      return true;
    }
    if (gNavEvents.down) {
      if (sPeerStatus == PeerListStatus::READY &&
          sPeerSelectedIdx + 1 < sPeerEntryCount) {
        sPeerSelectedIdx++;
      }
      return true;
    }
    return true;  // swallow everything else
  }
#endif // ENABLE_ESPNOW

  // Per-file action menu level: joystick moves the selection, A dispatches,
  // B backs out to the list. No FS I/O here — every op defers to the guarded
  // prepare pass via pending flags / overlays.
  if (sFbLevel == FbLevel::ACTION_MENU) {
    // Rebuild first so itemCount/labels are current for nav-clamping + dispatch,
    // then let the shared scroll helper consume up/down (with wrap).
    fbPopulateActionScroll();
    const char* rows[kFbActionRowsMax];
    const int n = fbBuildActionRows(rows);
    if (oledScrollHandleNav(&sFbActionScroll)) return true;
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
      int sel = sFbActionScroll.selectedIndex;
      if (sel < 0 || sel >= n) sel = 0;
      const char* pick = rows[sel];
      if (strcmp(pick, "Pretty View") == 0) {
        sFileBrowserPendingAction = FileBrowserPendingAction::LOAD_PRETTY_VIEW;
      } else if (strcmp(pick, "View") == 0 || strcmp(pick, "JSON View") == 0) {
        sFileBrowserPendingAction = FileBrowserPendingAction::LOAD_VIEW;
      } else if (strcmp(pick, "Rename") == 0) {
        if (!oledGuestBlocksMutate()) {
          sFbRenameActive = true;
          oledKeyboardInit("Rename:", sFbActionName,
                           OLED_KEYBOARD_MAX_LENGTH,
                           OledKeyboardDictationPolicy::ALLOW_PLAINTEXT);
        }
      } else if (strcmp(pick, "Delete") == 0) {
        if (!oledGuestBlocksMutate()) {
          snprintf(sFbDeletePrompt, sizeof(sFbDeletePrompt), "Delete %.28s?", sFbActionName);
          // onYes runs on the input path with NO identity guard — it only
          // sets the pending flag; the delete itself executes in prepare.
          // defaultYes=false so a stray A can't destroy a file.
          oledConfirmRequest(sFbDeletePrompt, nullptr,
                             [](void*) {
                               sFileBrowserPendingAction = FileBrowserPendingAction::DELETE_SELECTED;
                             },
                             nullptr, /*defaultYes=*/false);
        }
      } else {  // "< Back"
        sFbLevel = FbLevel::LIST;
      }
      return true;
    }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      sFbLevel = FbLevel::LIST;
      return true;
    }
    return true;  // swallow everything else while the menu is up
  }

  // Viewer level: line scrolling only. B returns to the action menu.
  if (sFbLevel == FbLevel::VIEW) {
    const int visible = fbViewVisibleLines();
    const int maxScroll = (sFbViewLineCount > visible) ? (sFbViewLineCount - visible) : 0;
    if (gNavEvents.up)   { if (sFbViewScroll > 0)         sFbViewScroll--; return true; }
    if (gNavEvents.down) { if (sFbViewScroll < maxScroll) sFbViewScroll++; return true; }
    if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
      sFbLevel = FbLevel::ACTION_MENU;
      return true;
    }
    return true;  // swallow everything else while viewing
  }

  // X cycles the source (only when no picker is active — pickers are scoped
  // to their own startPath and shouldn't get yanked elsewhere).
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_X) && !sPickerActive) {
    cycleSourceForward();
#if ENABLE_ESPNOW
    // sPeerPath is zero-init BSS: root it the moment the source becomes PEER.
    // initFileBrowser()'s reset waits on the render throttle, so a fast
    // follow-up B/A press could otherwise read it before init runs.
    if (sCurrentSource == FsSource::PEER) strlcpy(sPeerPath, "/", sizeof(sPeerPath));
#endif
    return true;
  }

  if (gNavEvents.down) {
    oledFileBrowserDown();
    return true;
  } else if (gNavEvents.up) {
    oledFileBrowserUp();
    return true;
  }

  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_A)) {
    oledFileBrowserSelect();
    return true;
  }
  if (INPUT_CHECK(newlyPressed, INPUT_BUTTON_B)) {
    oledFileBrowserBack();
    return true;
  }
  return false;
}

// Entry hook. A forward entry sets the lazy oledFileBrowserNeedsInit flag
// (reinit happens on the next render); back-navigation keeps your folder/scroll
// position instead of snapping to root.
static void fileBrowserOnEnter(bool isForward) {
  if (isForward) {
    oledFileBrowserNeedsInit = true;
    // A Home-button escape mid-view/menu must not leak the level into the
    // next entry (same stale-context class the sEspNowCtxPending dance
    // guards against).
    sFbLevel = FbLevel::LIST;
    sFbRenameActive = false;
    sFbViewScroll = 0;
#if ENABLE_ESPNOW
    sendLoginReset();  // a Send login left via Home does not carry over
#endif
  }
}

// Columns: mode, name, iconName, displayFunc, availFunc, inputFunc, showInMenu, menuOrder, hints, onEnter
static const OledModeEntry kFileBrowserModes[] = {
  { OLED_FILE_BROWSER, "Files", "file_text", displayFileBrowserRendered, nullptr, fileBrowserInputHandler, false, -1, nullptr, fileBrowserOnEnter },
};

REGISTER_OLED_MODE_MODULE(kFileBrowserModes, sizeof(kFileBrowserModes) / sizeof(kFileBrowserModes[0]), "FileBrowser");

#endif // ENABLE_OLED_DISPLAY
