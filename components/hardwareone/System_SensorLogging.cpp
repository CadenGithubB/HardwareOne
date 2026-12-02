/**
 * Sensor Logging System - Data logging for sensor readings
 * 
 * Provides configurable logging of sensor data to files with:
 * - Selectable sensors (thermal, tof, imu, gamepad, apds, gps)
 * - Configurable intervals and file sizes
 * - Text and CSV output formats
 * - Log rotation support
 */

#include "System_SensorLogging.h"
#include "System_CommandReply.h"  // the reply words and how to read them
#include "System_Clock.h"   // Clock::isSynced — session subfolder/timestamp shaping
#include "System_Utils.h"
#include "System_Command.h"
#include "System_Debug.h"
#include "System_Mutex.h"
#include "System_I2C.h"
#include "System_MemUtil.h"
#include "System_TaskUtils.h"
#include "System_Notifications.h"
#include "System_Settings.h"
#include "System_Filesystem.h"
#include "System_VFS.h"
#include "System_Mutex.h"         // FsLockGuard
#include "System_AuthIdentity.h"  // currentAuthContext
#include <FS.h>
#include "freertos/FreeRTOS.h"

// Conditional sensor includes (same approach as main .ino)
#include "System_BuildConfig.h"
#include "i2csensor_mlx90640.h"
#include "HAL_Motion.h"
#include "i2csensor_vl53l4cx.h"
#if ENABLE_OLED_INPUT
  #include "HAL_Input.h"   // readings, gInputRunning/Connected — populated by either driver
#endif
#include "i2csensor_apds9960.h"
#include "i2csensor_pa1010d.h"
#include "i2csensor_sths34pf80.h"
#include "G2_Ring.h"       // ring telemetry + g2RingWearName (stubs without BT/G2)
#include "G2_HealthPush.h" // g2HealthPushWantsRingData (stub without BT/G2/R1)
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
  #include "BLE_Peers.h"   // blePeerRequestReseek — Health logging mine when ring down
#endif
#if ENABLE_R1_HEALTH
  #include "G2_Health.h"   // g2HealthPageIsActive — don't race page poll bursts
  #include "BLE_Events.h"  // CompactJson for buildHealthStatusJson
#endif
#include "System_CaptureCrypto.h"  // at-rest sealing of capture files
#include "System_SealedLog.h"      // B11: a capture on the card is always sealed
#include "System_CommandRegistry.h"

// Modular sensor caches (conditionally available based on enabled sensors)

// ============================================================================
// Sensor Logging State Variables
// ============================================================================

bool gSensorLoggingRunning = false;
String gSensorLogPath = "";
unsigned long gSensorLogLastWrite = 0;
static uint32_t sSensorLogIntervalMs = 5000;
static size_t sSensorLogMaxSize = 250 * 1024;
static SensorLogFormat sSensorLogFormat = SENSOR_LOG_TEXT;
static uint8_t sSensorLogMaxRotations = 3;
static uint8_t sSensorLogMask = 0x00;

static portMUX_TYPE sSensorLogSessionMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t sSensorLogSessionId = 0;
// True while the active session is a transient capture (live map recording)
// whose format/mask were switched in RAM without touching the saved
// configuration. Cleared, with the saved values restored, by whichever stop
// ends that session.
static bool sSensorLogTransient = false;
static void sensorLogRestoreSettings();

static void sensorLogPublishStarted(bool transient = false) {
  portENTER_CRITICAL(&sSensorLogSessionMux);
  if (++sSensorLogSessionId == 0) ++sSensorLogSessionId;
  gSensorLoggingRunning = true;
  sSensorLogTransient = transient;
  portEXIT_CRITICAL(&sSensorLogSessionMux);
}

// expected=0 is the owner's unconditional stop; public consumers must supply
// their successful start's identity. Keep the comparison and stop indivisible.
static bool sensorLogMarkStopped(uint32_t expected = 0) {
  portENTER_CRITICAL(&sSensorLogSessionMux);
  const bool stopped = gSensorLoggingRunning &&
                       (!expected || expected == sSensorLogSessionId);
  if (stopped) gSensorLoggingRunning = false;
  const bool transientEnded = stopped && sSensorLogTransient;
  if (stopped) sSensorLogTransient = false;
  portEXIT_CRITICAL(&sSensorLogSessionMux);
  // The tick writes nothing once the running flag is clear, so the user's
  // saved format/mask/interval can come back before the file is closed.
  if (transientEnded) sensorLogRestoreSettings();
  return stopped;
}

uint32_t sensorLogCurrentSessionId() {
  portENTER_CRITICAL(&sSensorLogSessionMux);
  const uint32_t id = gSensorLoggingRunning ? sSensorLogSessionId : 0;
  portEXIT_CRITICAL(&sSensorLogSessionMux);
  return id;
}

bool sensorLogStopSession(uint32_t sessionId) {
  if (!sessionId || !sensorLogMarkStopped(sessionId)) return false;
  systemEventPost(SYSEVT_SENSOR_STOPPED, "Logging");
  broadcastOutput("Sensor logging stop requested; will stop safely");
  return true;
}

uint8_t sensorLogSelectedMask() {
  return sSensorLogMask;
}

SensorLogFormat sensorLogCurrentFormat() {
  return sSensorLogFormat;
}

uint32_t sensorLogIntervalMs() {
  return sSensorLogIntervalMs;
}

// ============================================================================
// Sensor Logging Tick (called from main loop — no dedicated task needed)
// ============================================================================

static volatile bool sForceSample = false;
static volatile bool sBypassR1Dedup = false;

void sensorLogRequestSample(bool bypassR1Dedup) {
  if (!gSensorLoggingRunning) return;
  if ((sSensorLogMask & LOG_R1) == 0 && !bypassR1Dedup) {
    // Still allow forced writes for mixed logs; bypass flag is mainly for R1.
  }
  sForceSample = true;
  sBypassR1Dedup = bypassR1Dedup;
}

// ============================================================================
// Per-day append support — see docs/SENSORLOG_PERDAY_APPEND_PLAN.md
// ============================================================================
// CSV capture sessions target ONE file per calendar day so a day of health
// data graphs as a single continuous series. The pieces below keep that safe:
// path-mode classification (day/boot/manual), a shared CSV-header builder
// used both to create files and to verify an existing day file is column-
// compatible before appending, and size seeding so rotation stays honest
// across restarts.

// Path-shape classification for the ACTIVE session, derived from the path
// cmd_sensorlog start accepted — so every entry point (autostart, healthlogging,
// manual CLI) lands in the right mode without threading flags around:
//   MANUAL      literal user path — never rolled, never re-pointed.
//   BOOT_SHAPED shaped dark-boot session (…/sensors/boot-N/…) — rolls onto
//               the day file the moment the clock syncs (CSV only). Without
//               this, an always-on device that boots before WiFi would write
//               one boot file forever and never produce a day file.
//   DAY         shaped dated session (…/sensors/YYYY-MM-DD/…) — rolls quietly
//               at midnight.
enum class SensorLogPathMode : uint8_t { MANUAL, BOOT_SHAPED, DAY };
static SensorLogPathMode sSensorLogPathMode = SensorLogPathMode::MANUAL;
static char sSensorLogDayStr[11] = {0};  // "YYYY-MM-DD" of a DAY session

// Rotation size accounting. File-scope (not tick-static) so session start and
// rollover can SEED it from the on-disk size of the target — otherwise
// appending to an already-large day file under-counts (rotation fires ~one
// full maxSize late per boot) and a same-boot restart onto a fresh file
// carries a stale count (rotates early). Written from the cmd_exec task at
// start and the main-loop tick; both are single-word writes.
//
// On the mis-order cost: "one slightly-early rotation" holds only because the
// two losing cases are both benign — when the start target IS the current day
// file the stale count already equals that file's size, and when it is a fresh
// variant (or a fresh SD mirror) there are no .1/.2/.3 generations for an
// early rotation to consume. It is NOT a general guarantee: a spurious
// rotation on a family that DOES have generations would evict the oldest.
// Seeding order (resolve size, then set the run flag) is what keeps it benign —
// don't reorder those without re-checking this.
static size_t sApproxSizeBytes = 0;

// At-rest sealing (docs/HEALTH_AT_REST_ENCRYPTION_PLAN.md). Derived from
// captureEncryptMode at session start and re-derived on rollover; sticky per
// FILE — one file is always all-sealed or all-plain (resolveSessionTarget
// forks a variant when an existing file's mode doesn't match the session's).
//
// B11: this is the answer for FLASH. A capture on the card is always sealed,
// whatever captureEncryptMode says (sensorLogSealedAt): the flash file and its
// card twin are two files, so each stays all-sealed or all-plain.
static bool sSensorLogSealed = false;
static char* sSealBuf = nullptr;  // PSRAM; sealed-line stage for the append path

static bool sessionWantsSealing(uint8_t mask) {
  switch (gSettings.captureEncryptMode) {
    case 2:  return true;                      // all captures
    case 1:  return (mask & LOG_R1) != 0;      // health: sessions carrying ring vitals
    default: return false;
  }
}

static const char* captureEncryptModeName(int m) {
  return (m == 2) ? "all" : (m == 1) ? "health" : "off";
}

// Whether the session's rows are sealed in the file at `resolvedPath` (the
// path a row is about to go to): always on the card, by the session's mode on
// flash.
static bool sensorLogSealedAt(const String& resolvedPath) {
  return SealedLog::appliesTo(resolvedPath) || sSensorLogSealed;
}

// For status displays: whether the running session's rows are being sealed
// now (its own path on the card, log lines going to the card, or the flash
// mode).
static bool sensorLogSessionSealedNow() {
  return sSensorLogSealed || SealedLog::appliesTo(gSensorLogPath) || VFS::logCardStatus().onCard;
}

static String shapeSessionPath(String path);      // shared shaper (defined below)
static String stripSessionShaping(String path);   // its inverse (defined below)

// CSV header for `mask` — the single source for file creation, the append-
// side header-on-create, and the day-file compatibility compare. NO trailing
// newline (callers append it). Must track buildCsvFromSnap's column order.
static String buildCsvHeader(uint8_t mask) {
  String h = "timestamp_ms";
  if (mask & LOG_THERMAL) h += ",thermal_min,thermal_max,thermal_avg";
  if (mask & LOG_TOF) {
    h += ",tof_obj0_dist,tof_obj0_valid,tof_obj0_status";
    h += ",tof_obj1_dist,tof_obj1_valid,tof_obj1_status";
    h += ",tof_obj2_dist,tof_obj2_valid,tof_obj2_status";
    h += ",tof_obj3_dist,tof_obj3_valid,tof_obj3_status";
  }
  if (mask & LOG_IMU) {
    h += ",imu_yaw,imu_pitch,imu_roll";
    h += ",imu_accel_x,imu_accel_y,imu_accel_z";
    h += ",imu_gyro_x,imu_gyro_y,imu_gyro_z";
    h += ",imu_temp";
  }
  if (mask & LOG_GAMEPAD) h += ",gamepad_x,gamepad_y,gamepad_buttons";
  if (mask & LOG_APDS) h += ",apds_red,apds_green,apds_blue,apds_clear,apds_proximity,apds_gesture";
  if (mask & LOG_GPS) h += ",gps_fix,gps_lat,gps_lon,gps_alt,gps_speed,gps_sats,gps_quality";
  if (mask & LOG_PRESENCE) h += ",presence_ambient,presence_value,presence_detected,motion_value,motion_detected";
  // Order must track the row builder in buildCsvFromSnap: connected, hr,
  // hrv, spo2, temp, battery, wear. r1_temp sits BETWEEN spo2 and battery
  // — appending the two missing names at the end would keep the count
  // right and silently mislabel the columns. r1_wear is the raw code
  // (0 unknown / 1 not worn / 2 worn), not the on/off words TEXT logs use.
  if (mask & LOG_R1) h += ",r1_connected,r1_hr,r1_hrv,r1_spo2,r1_temp,r1_battery,r1_wear";
  return h;
}

// TRACK static header (mask-independent; hoisted from the create block).
// The first column is the CSV rows' stamp: UTC epoch ms when the clock is
// set, uptime ms when it is not.
static const char kTrackHeader[] =
    "# GPS Track Log\n"
    "# timestamp_ms,lat,lon,alt_m,speed_kn,satellites\n"
    "# Signal loss: timestamp_ms,---,SIGNAL_LOST\n"
    "# Signal regained: timestamp_ms,~~~,SIGNAL_REGAINED (lost N intervals)\n";

// Write and check a complete header in an empty staging file. Only the caller
// may publish it as an append target; partial headers must remain unpublished.
static bool writeHeaderChecked(File& f, bool sealed) {
  size_t expected = 0;
  bool complete = true;
  if (sealed) {
    // Sealed files carry a plaintext magic first line — the at-rest mark every
    // viewer and probe keys off, with the id of the key that sealed the file
    // (B11). Data rows are sealed; the schema header below stays plaintext
    // (column names aren't data, and the append-compat compare must stay
    // readable without the key). No key, no mark: the header fails and no
    // file is published.
    char mark[CAPCRYPT_MARK_LINE_MAX + 1];
    const size_t markLen = captureCryptoMarkLine(mark, CAPCRYPT_MARK_LINE_MAX);
    complete = markLen != 0;
    if (complete) {
      mark[markLen] = '\n';
      expected += markLen + 1;
      complete = f.write((const uint8_t*)mark, markLen + 1) == markLen + 1;
    }
  }
  if (complete && sSensorLogFormat == SENSOR_LOG_CSV) {
    String h = buildCsvHeader(sSensorLogMask);
    complete = h.concat('\n');
    expected += h.length();
    if (complete) complete = f.write((const uint8_t*)h.c_str(), h.length()) == h.length();
  }
  if (complete && sSensorLogFormat == SENSOR_LOG_TRACK) {
    expected += strlen(kTrackHeader);
    complete = f.write((const uint8_t*)kTrackHeader, strlen(kTrackHeader)) == strlen(kTrackHeader);
  }
  f.flush();
  return complete && !f.getWriteError() && f.size() == expected;
}

// Caller holds the filesystem guard and owns the returned append handle.
// Existing nonempty files retain their current compatibility policy. A new or
// empty file gets a complete staged header before it can receive any rows.
// The destination is never created by the probe: a new file comes into being
// only when its staged header is promoted, which is then a plain rename on
// every backend (an existing destination on SD would make replaceFileGuarded
// keep a .bak of it), and a failed header leaves no empty file behind.
//
// B11: on the card the file must be this device's sealed file. One that is
// not (no mark, another device's key id) is moved aside first, so the staged
// header below starts a new sealed file under the name; nothing plain is ever
// appended to the card and no row of ours lands in another device's file.
// SealedLog::prepare judges nothing without the device key (it loads it
// itself and fails when it cannot), and gives a file of ours whose last row
// was torn its line end, so the next row is not lost with it.
static File openSensorLogForAppend(const String& path, const AuthContext& ctx) {
  // Confined to the capture root of the tier `path` resolved to. The caller
  // passes the auth it already built for this file.
  const bool sealed = sensorLogSealedAt(path);
  if (SealedLog::appliesTo(path)) {
    bool ours = false;
    if (!SealedLog::prepare(path, ctx, ours)) return File();
  }
  const bool headerless = !sealed && sSensorLogFormat == SENSOR_LOG_TEXT;
  if (VFS::existsGuarded(path, ctx)) {
    File file = VFS::openGuarded(path, "a", ctx, true);
    if (!file || file.isDirectory()) {
      if (file) file.close();
      return File();
    }
    if (file.size() != 0 || headerless) return file;
    file.close();
    // Empty: remove it so promotion below is a plain rename rather than SD's
    // backup sequence over a file that holds nothing.
    if (!VFS::removeGuarded(path, ctx)) return File();
  } else if (headerless) {
    return VFS::openGuarded(path, "a", ctx, true);
  }

  String temporary;
  if (!temporary.concat(path) || !temporary.concat(".header.tmp")) return File();
  // The destination is absent (checked above), so a sibling left here is an
  // unpublished staging file from an interrupted attempt, never data. The
  // "w" open replaces it and the header is staged again.
  File header = VFS::openGuarded(temporary, "w", ctx, true);
  const bool complete = header && !header.isDirectory() && writeHeaderChecked(header, sealed);
  if (header) header.close();
  if (!complete || !VFS::replaceFileGuarded(temporary, path, ctx)) {
    // Remove the staging file so the next attempt starts clean; no
    // destination exists yet, so nothing was published.
    VFS::removeGuarded(temporary, ctx);
    return File();
  }
  return VFS::openGuarded(path, "a", ctx, true);
}

// Classify the accepted session path into sSensorLogPathMode (+ capture the
// day string for DAY sessions). Called at session start and after a rollover.
static void sensorLogClassifyActivePath(const char* path) {
  sSensorLogPathMode = SensorLogPathMode::MANUAL;
  sSensorLogDayStr[0] = '\0';
  static const char kPrefix[] = CAPTURE_DIR_SENSORS "/";
  const size_t prefixLen = sizeof(kPrefix) - 1;
  if (!path || strncmp(path, kPrefix, prefixLen) != 0) return;
  const char* comp = path + prefixLen;
  const char* slash = strchr(comp, '/');
  if (!slash) return;  // flat file directly in sensors/ → manual
  const size_t n = (size_t)(slash - comp);
  if (n == 10 && comp[4] == '-' && comp[7] == '-' &&
      isdigit((unsigned char)comp[0]) && isdigit((unsigned char)comp[1]) &&
      isdigit((unsigned char)comp[2]) && isdigit((unsigned char)comp[3])) {
    sSensorLogPathMode = SensorLogPathMode::DAY;
    memcpy(sSensorLogDayStr, comp, 10);
    sSensorLogDayStr[10] = '\0';
  } else if (n > 5 && strncmp(comp, "boot-", 5) == 0) {
    sSensorLogPathMode = SensorLogPathMode::BOOT_SHAPED;
  }
}

// On-disk size of the overflow-resolved tier for `path` (0 if absent).
// Used to seed sApproxSizeBytes when (re)pointing at a day file.
static size_t sensorLogResolvedSize(const String& path) {
  char resolved[128];
  VFS::resolveOverflowPath(path.c_str(), (size_t)sSensorLogMaxSize,
                           resolved, sizeof(resolved));
  File f = VFS::openGuarded(String(resolved), "r",
                            VFS::systemAuth(VFS::captureScopeFor(String(resolved)), "senlog.sizeseed"));
  if (!f) return 0;
  size_t sz = f.size();
  f.close();
  return sz;
}

// Pick the actual target for a shaped session path. CSV day files append
// across sessions, so an existing file is only reused when its first line
// matches the header the CURRENT mask would write; a mismatch (mask changed
// since the file was created) probes -2..-9 variants, and if all are taken we
// fall back to a per-session timestamped name — capture must never refuse to
// start. Probes run on the OVERFLOW-RESOLVED tier (appends go there; probing
// the LittleFS path while writes land on /sd would validate the wrong file).
// Missing or EMPTY candidate = fresh and adopted (a failed/interrupted header
// write never burns a variant; the header lands via header-on-create in the
// append path or the start-time create). Returns the UNRESOLVED path — the
// append path re-resolves per write.
static String resolveSessionTarget(const String& shaped) {
  const bool flashSealed = sessionWantsSealing(sSensorLogMask);

  const String expect = (sSensorLogFormat == SENSOR_LOG_CSV)
                            ? buildCsvHeader(sSensorLogMask) : String();
  int lastDot = shaped.lastIndexOf('.');
  int lastSlash = shaped.lastIndexOf('/');
  String stem = (lastDot > lastSlash) ? shaped.substring(0, lastDot) : shaped;
  String ext  = (lastDot > lastSlash) ? shaped.substring(lastDot) : String("");

  for (int v = 1; v <= 9; v++) {
    String candidate = (v == 1) ? shaped : (stem + "-" + String(v) + ext);
    char resolved[128];
    VFS::resolveOverflowPath(candidate.c_str(), (size_t)sSensorLogMaxSize,
                             resolved, sizeof(resolved));
    const bool onCard = SealedLog::appliesTo(String(resolved));
    // B11: a file on the card is always sealed; on flash the session's mode
    // decides.
    const bool wantSealed = onCard || flashSealed;
    // TEXT/TRACK are per-session files and append-safe — but a sealed/plain
    // mismatch on a name collision (same-second restart) must still fork, so
    // they only skip the probe when sealing is off (the pre-sealing behavior).
    if (sSensorLogFormat != SENSOR_LOG_CSV && !wantSealed) return candidate;
    File f = VFS::openGuarded(String(resolved), "r",
                              VFS::systemAuth(VFS::captureScopeFor(String(resolved)), "senlog.compat"));
    if (!f) return candidate;                       // missing → fresh
    if (f.size() == 0) { f.close(); return candidate; }  // empty → adopt
    // Read the first line. 1024-byte buffer: the worst-case header with
    // every mask bit set is ~640 B — a smaller buffer would silently
    // truncate and mis-compare.
    char first[1024];
    size_t fl = 0;
    while (f.available() && fl + 1 < sizeof(first)) {
      int c = f.read();
      if (c < 0 || c == '\n') break;
      first[fl++] = (char)c;
    }
    first[fl] = '\0';
    // Judged for a card file, and for a marked flash file only (a plain one
    // needs no key).
    CaptureMarkOwner owner = CaptureMarkOwner::None;
    if (onCard || captureCryptoIsMagicLine(first)) {
      first[fl] = '\n';  // the mark is judged with its line end; fl + 1 fits
      owner = captureCryptoMarkOwner(first, fl + 1);
      first[fl] = '\0';
    }
    if (onCard) {
      // A card file that is not this device's sealed file (no mark, another
      // device's key id, a newer release's) takes no row of ours: the append
      // path moves it aside and starts a new sealed file under this name, so
      // the name is free.
      if (owner != CaptureMarkOwner::Ours) { f.close(); return candidate; }
    }
    // A newer release's file on flash takes no row of this one: next name.
    if (owner == CaptureMarkOwner::Newer) { f.close(); continue; }
    // Sealed files put the magic on line 1 and the schema header on line 2.
    // A mode mismatch (sealed file vs plain session, or vice versa) forks a
    // variant exactly like a mask mismatch — one file is never mixed-mode.
    const bool fileSealed = captureCryptoIsMagicLine(first);
    if (fileSealed != wantSealed) { f.close(); continue; }
    if (sSensorLogFormat != SENSOR_LOG_CSV) { f.close(); return candidate; }
    if (fileSealed) {
      fl = 0;
      while (f.available() && fl + 1 < sizeof(first)) {
        int c = f.read();
        if (c < 0 || c == '\n') break;
        first[fl++] = (char)c;
      }
      first[fl] = '\0';
    }
    f.close();
    // Strip trailing CR/LF/whitespace so a file that round-tripped through a
    // CRLF editor still matches.
    while (fl > 0 && (first[fl - 1] == '\r' || first[fl - 1] == ' ' ||
                      first[fl - 1] == '\t')) fl--;
    first[fl] = '\0';
    if (expect == first) return candidate;          // header matches → append
    // else: column set differs — try the next variant
  }

  // All variants taken by incompatible masks — per-session timestamped
  // fallback in the same folder (never refuse to capture).
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  char stamp[24];
  strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H-%M-%S", &lt);
  return stem + "-" + stamp + ext;
}

// ---------------------------------------------------------------------------
// The append: one row to the active file, with rollover, tier routing, sealing
// and rotation. Its own function so a row the loop could not write (filesystem
// lock busy) can be kept and tried again on a later lap.
// ---------------------------------------------------------------------------
// Diagnostics counters of the append path (logger debug summary).
static uint32_t sLogWrites = 0;
static uint32_t sLogOpenFail = 0;
static uint32_t sLogTrunc = 0;
// Size accounting lives at file scope (sApproxSizeBytes) so start/rollover
// can seed it from the existing day file's on-disk size.
static unsigned long sLastTruncateMs = 0;
static const unsigned long kTruncateCooldownMs = 5000;

enum class SensorLogAppend : uint8_t {
  Done,  // written, or dropped for a reason of its own (reserve, seal, open failure)
  Busy,  // another task holds the filesystem lock: nothing was touched
};

// One path String and one system auth for the file a row is writing. A row
// whose path did not change does not build either again. The auth is the
// append identity; the size probe and rotation of that same file reuse it.
// Callers hold the filesystem lock, so the cache is not shared across tasks.
struct SensorLogFileCache {
  char path[128];
  String pathStr;
  bool ready;
  decltype(VFS::systemAuth(static_cast<const char*>(nullptr),
                           static_cast<const char*>(nullptr))) auth;
  String from;
  String to;
};

static SensorLogFileCache& sensorLogFile(const char* path) {
  static SensorLogFileCache cached{};
  if (!path) path = "";
  if (!cached.ready || strcmp(cached.path, path) != 0) {
    snprintf(cached.path, sizeof(cached.path), "%s", path);
    cached.pathStr.reserve(sizeof(cached.path));
    cached.pathStr = cached.path;
    cached.auth = VFS::systemAuth(VFS::captureScopeFor(cached.pathStr), "senlog.append");
    cached.ready = true;
  }
  return cached;
}

static String& sensorLogNumbered(String& slot, const char* base, int generation) {
  char buf[160];
  snprintf(buf, sizeof(buf), "%s.%d", base, generation);
  slot.reserve(sizeof(buf));
  slot = buf;
  return slot;
}

// `cardFailed` is set when the row was meant for the card twin of a flash
// path and the card did not take it (the file could not be opened, or the
// write came up short): the caller reports the card and tries the row again,
// which then resolves to flash.
static SensorLogAppend sensorLogAppendRowOnce(const char* line, bool& cardFailed) {
  cardFailed = false;
  // RAII lock: later branches in this section (rollover, header-on-create)
  // return/skip early — a manual fsLock/fsUnlock pair here would leak the
  // FS mutex on any early exit and deadlock all filesystem access. The
  // nested VFS::*Guarded calls are reentrancy-safe under this guard.
  // Helpers called inside this scope must never call raw fsUnlock().
  //
  // The main loop does not wait for the filesystem here: a try-lock, and when
  // another task holds the lock the row is handed back (Busy) for the caller
  // to keep and retry on a later lap. `held` is also false on this task's own
  // reentry and before the mutex exists; neither is "busy".
  FsLockGuard appendGuard("sensorlog.append", 0);
  if (!appendGuard.held && !isFsLockedByCurrentTask() && gFsMutex != nullptr) {
    return SensorLogAppend::Busy;
  }

  // Quiet rollover — re-point BEFORE this sample lands so no row is ever
  // written into the wrong day (or into the boot file after the clock
  // synced). MANUAL (literal-path) sessions never roll. DAY sessions roll
  // at midnight; BOOT_SHAPED sessions roll the moment the clock syncs —
  // pre-sync rows stay behind in the boot file (no longer active, so the
  // time-anchor sweep retro-dates it) and day files stay pure epoch-ms.
  // One events.log line for auditability; deliberately NO SYSEVT, no
  // notification, no settings write — a nightly SYSEVT_SENSOR_STARTED
  // would spam the notification/automation pipeline.
  if (sSensorLogFormat == SENSOR_LOG_CSV && Clock::isSynced() &&
      sSensorLogPathMode != SensorLogPathMode::MANUAL) {
    char today[11];
    time_t nowT = time(nullptr);
    struct tm lt;
    localtime_r(&nowT, &lt);
    strftime(today, sizeof(today), "%Y-%m-%d", &lt);
    const bool roll =
        (sSensorLogPathMode == SensorLogPathMode::BOOT_SHAPED) ||
        (strcmp(today, sSensorLogDayStr) != 0);
    if (roll) {
      String target =
          resolveSessionTarget(shapeSessionPath(stripSessionShaping(gSensorLogPath)));
      gSensorLogPath = target;
      sensorLogClassifyActivePath(target.c_str());
      sApproxSizeBytes = sensorLogResolvedSize(target);
      // Sealing tracks the mode at each file boundary: a capturecrypt
      // change mid-session takes effect here (or at the next start),
      // never inside a file. resolveSessionTarget above already probed
      // with the same sessionWantsSealing() answer.
      sSensorLogSealed = sessionWantsSealing(sSensorLogMask);
      logSystemEvent("SENSOR", "sensor-log rolled to %s", target.c_str());
    }
  }

  // Route to LittleFS primary, or /sd overflow mirror if flash is full.
  // The active path for this write cycle is resolved per-write so a hot
  // card plug-in can start working immediately; the overflow latch holds
  // until free space recovers past its re-arm level (see
  // VFS::resolveLogPath).
  char activePath[128];
  const VFS::LogTier tier = VFS::resolveLogPath(gSensorLogPath.c_str(),
                                                (size_t)sSensorLogMaxSize,
                                                activePath, sizeof(activePath));
  if (tier == VFS::LogTier::Refused) {
    // G-39: LittleFS is below the 100 KB floor and no card takes the
    // overflow. Appending would spend the reserve settings and user
    // saves depend on, so the row is dropped and counted; the session
    // keeps running and resumes writing once space or a card returns.
    VFS::noteLogReserveDrop();
    if (isDebugFlagSet(DEBUG_LOGGER)) {
      DEBUG_LOGGERF("logger: LittleFS below reserve, no SD — row dropped");
    }
    return SensorLogAppend::Done;
  }
  const bool onSd = tier == VFS::LogTier::Overflow;
  // The card twin of a flash-named session: a failure there falls back to
  // flash. A session whose own path is on the card has no flash twin.
  const bool cardTwin = onSd && VFS::getStorageType(gSensorLogPath) != VFS::SDCARD;
  SensorLogFileCache& file = sensorLogFile(activePath);
  const bool rowSealed = sensorLogSealedAt(file.pathStr);
  File f = openSensorLogForAppend(file.pathStr, file.auth);
  if (f) {
    size_t len = strlen(line);
    const uint8_t* rowBytes = (const uint8_t*)line;
    if (rowSealed) {
      // Never write plaintext into a file that carries the magic. A seal
      // failure (key unavailable, oversize row) drops this one row —
      // fail closed, matching the session-start key check.
      if (!sSealBuf)
        sSealBuf = (char*)ps_alloc(CAPCRYPT_MAX_SEALED,
                                   AllocPref::PreferPsram, "sensor.log.seal");
      // Sealed for the class of the file it goes into (the capture tree).
      int sl = sSealBuf ? captureCryptoSealLine(activePath, line, len, sSealBuf,
                                                CAPCRYPT_MAX_SEALED)
                        : -1;
      if (sl < 0) {
        f.close();
        if (isDebugFlagSet(DEBUG_LOGGER)) {
          DEBUG_LOGGERF("logger: seal failed, row dropped");
        }
        return SensorLogAppend::Done;
      }
      rowBytes = (const uint8_t*)sSealBuf;
      len = (size_t)sl;
    }
    size_t written = 0;
    // B11: a row is on the card only when the file, flushed, has grown by it.
    // The file layer buffers and a pulled card fails neither write() nor
    // flush(); the size after the flush tells.
    const bool cardFile = SealedLog::appliesTo(file.pathStr);  // the twin, or a session put on the card
    const size_t sizeBefore = cardFile ? f.size() : 0;
    bool complete = writeLineChecked(f, rowBytes, len, written);
    if (cardFile) {
      f.flush();
      if (complete && f.size() != sizeBefore + written) complete = false;
      SealedLog::noteTail(file.pathStr, complete);
    }
    f.close();
    if (complete) {
      gSensorLogLastWrite = millis();
      sLogWrites++;
    }
    // Partial rows still consume space and must not prevent rotation.
    // On failure, refresh from the exact tier we wrote; a failed reopen
    // keeps the estimate rather than resetting it or resolving a new tier.
    sApproxSizeBytes += written;
    if (!complete && cardTwin) cardFailed = true;
    if (!complete) {
      File sizeFile = VFS::openGuarded(file.pathStr, "r", file.auth);
      if (sizeFile) {
        sApproxSizeBytes = sizeFile.size();
        sizeFile.close();
      }
      if (isDebugFlagSet(DEBUG_STORAGE)) {
        DEBUGF_QUEUE(DEBUG_STORAGE, "Sensor log: row write failed (%u/%u bytes)",
                         (unsigned)written, (unsigned)(len + 1));
      }
      if (isDebugFlagSet(DEBUG_LOGGER)) {
        DEBUG_LOGGERF("logger: row write failed (%u/%u bytes), approxSize=%uB",
                      (unsigned)written, (unsigned)(len + 1), (unsigned)sApproxSizeBytes);
      }
    }

    // Handle log rotation. Rotation runs on whichever tier we're writing
    // to. When overflow is active we rotate inside `/sd/...` and the
    // LittleFS copies are preserved (never touched again).
    if (sApproxSizeBytes > sSensorLogMaxSize && (sLastTruncateMs == 0 || (uint32_t)(millis() - sLastTruncateMs) >= kTruncateCooldownMs)) {
      sLastTruncateMs = millis();

      if (sSensorLogMaxRotations > 0) {
        // Remove the oldest generation first, including .1 when it is the
        // only one: every rename below must land on a free name, because
        // FAT (the SD tier) refuses to rename over an existing file.
        {
          if (VFS::existsGuarded(sensorLogNumbered(file.from, activePath, sSensorLogMaxRotations), file.auth)) {
            VFS::removeGuarded(file.from, file.auth);
          }
        }

        // Shift existing rotations up: .i -> .(i+1) for i = N-1..1. The base
        // file is moved to .1 separately AFTER this loop, so the loop must
        // operate on the numbered files only — never on the base path.
        for (int i = sSensorLogMaxRotations - 1; i >= 1; i--) {
          if (VFS::existsGuarded(sensorLogNumbered(file.from, activePath, i), file.auth)) {
            VFS::renameGuarded(file.from, sensorLogNumbered(file.to, activePath, i + 1), file.auth);
          }
        }

        if (VFS::existsGuarded(file.pathStr, file.auth)) {
          VFS::renameGuarded(file.pathStr, sensorLogNumbered(file.to, activePath, 1), file.auth);
        }
      } else {
        VFS::removeGuarded(file.pathStr, file.auth);
      }

      sApproxSizeBytes = 0;
      sLogTrunc++;
      if (isDebugFlagSet(DEBUG_STORAGE)) {
        DEBUGF_QUEUE(DEBUG_STORAGE, "Sensor log: rotated file on %s (max size=%u bytes)",
                         onSd ? "SD" : "LittleFS", (unsigned)sSensorLogMaxSize);
      }
      if (isDebugFlagSet(DEBUG_LOGGER)) {
        DEBUG_LOGGERF("logger: rotated at approxSize=%u tier=%s",
                      (unsigned)sSensorLogMaxSize, onSd ? "sd" : "little");
      }
    }

    if (complete && isDebugFlagSet(DEBUG_STORAGE)) {
      DEBUGF_QUEUE(DEBUG_STORAGE, "Sensor log: wrote %d bytes", (int)len);
    }
    if (complete && isDebugFlagSet(DEBUG_LOGGER)) {
      DEBUG_LOGGERF("logger: wrote %dB, approxSize=%uB, writes=%u", (int)len, (unsigned)sApproxSizeBytes, (unsigned)sLogWrites);
    }
  } else {
    if (cardTwin) cardFailed = true;
    if (isDebugFlagSet(DEBUG_STORAGE)) {
      DEBUGF_QUEUE(DEBUG_STORAGE, "Sensor log: failed to open file");
    }
    sLogOpenFail++;
    if (isDebugFlagSet(DEBUG_LOGGER)) {
      DEBUG_LOGGERF("logger: open fail #%u", (unsigned)sLogOpenFail);
    }
  }
  return SensorLogAppend::Done;
}

// One row to the active file. B11: when the card twin did not take it (a card
// pulled mid-run, or a file there that cannot be written), that is reported,
// which keeps this log (or, with a failed card, every log) off the card for a
// while, and the row is written once more: on flash.
static SensorLogAppend sensorLogAppendRow(const char* line) {
  bool cardFailed = false;
  SensorLogAppend result = sensorLogAppendRowOnce(line, cardFailed);
  if (result == SensorLogAppend::Done && cardFailed) {
    VFS::noteLogCardFileFailure(gSensorLogPath.c_str(), "sensorlog.append");
    result = sensorLogAppendRowOnce(line, cardFailed);
  }
  return result;
}

// One row waiting for the filesystem lock. The row text comes from the
// builders' shared buffer, which the next sample overwrites, so the waiting
// row has its own copy (PSRAM, allocated on the first miss and kept). It is
// retried at the top of every tick. The slot holds one row: when the next
// sample is ready and the lock is still busy, the older row is dropped and
// counted, so at most one sample interval of rows waits. A row belongs to the
// session it was sampled in and is never written into a later one.
static constexpr size_t kSensorLogPendingRowMax = 1024;  // the largest builder buffer (CSV)
static char* sPendingRow = nullptr;        // PSRAM
static bool sPendingRowHeld = false;
static uint32_t sPendingRowSession = 0;
static uint32_t sAppendLockMisses = 0;     // rows that found the lock busy (once a row, however many laps it waits)
static uint32_t sPendingRowsDropped = 0;   // rows given up: replaced by a newer one, too long, no memory, session ended

static void sensorLogKeepPendingRow(const char* line) {
  if (sPendingRowHeld) ++sPendingRowsDropped;  // the older row gives way to this one
  sPendingRowHeld = false;
  const size_t len = strlen(line);
  if (!sPendingRow) {
    sPendingRow = (char*)ps_alloc(kSensorLogPendingRowMax, AllocPref::PreferPsram, "sensor.log.pending");
  }
  if (!sPendingRow || len >= kSensorLogPendingRowMax) {
    ++sPendingRowsDropped;
    return;
  }
  memcpy(sPendingRow, line, len + 1);
  sPendingRowSession = sensorLogCurrentSessionId();
  sPendingRowHeld = true;
}

// Tries the waiting row, if there is one. True when no row is waiting any more.
static bool sensorLogFlushPendingRow() {
  if (!sPendingRowHeld) return true;
  if (sPendingRowSession != sensorLogCurrentSessionId()) {
    // Its session stopped (or another started) while it waited.
    sPendingRowHeld = false;
    ++sPendingRowsDropped;
    return true;
  }
  if (sensorLogAppendRow(sPendingRow) == SensorLogAppend::Busy) return false;  // counted when it was kept
  sPendingRowHeld = false;
  return true;
}

void sensorLogTick() {
#if ENABLE_R1_HEALTH
  // Main-task half of typed history persistence. Ring notifications only
  // update fixed-capacity RAM and mark a generation dirty.
  g2HealthHistoryCommitTick();
#endif
  // Health logging mine runs even between sensorlog intervals (and while logging
  // is on). Must be called before the early-return below.
  healthLoggingTick();

  // A row that waited for the filesystem lock is tried on every lap, before
  // the cadence check; one whose session has ended is dropped here.
  (void)sensorLogFlushPendingRow();

  if (!gSensorLoggingRunning) return;

  static unsigned long lastTickMs = 0;
  unsigned long nowMs = millis();
  const bool forced = sForceSample;

  // Health logging owns R1-only sessions: samples come only from the mine
  // interval / Poll Now / page refresh (forced). Suppress the normal
  // sensorlog cadence and the 5 s "ring down" timestamp heartbeats that
  // were filling health-*.csv with empty lines.
  const bool healthOwnedR1Only =
      gSettings.healthLoggingEnabled &&
      (sSensorLogMask & LOG_R1) != 0 &&
      (sSensorLogMask & (uint8_t)~LOG_R1) == 0;

  if (healthOwnedR1Only) {
    if (!forced) return;
  } else {
    // Elapsed time is unsigned: a stamp left from a logging pause of more than
    // 24.9 days must read as old, not as a negative number (no sample at all).
    if (!forced && lastTickMs != 0 && (uint32_t)(nowMs - lastTickMs) < sSensorLogIntervalMs) return;
  }

  if (forced) sForceSample = false;
  lastTickMs = nowMs;
  const bool bypassR1Dedup = sBypassR1Dedup;
  sBypassR1Dedup = false;

  // Diagnostics counters (the append path's own are at file scope, with
  // sensorLogAppendRow).
  static uint32_t log_idle_skips = 0;
  static unsigned long lastSummaryMs = 0;

  // Local builder - respects sensor selection mask
  auto buildFromSnap = [](const SensorCacheSnapshot& s) -> const char* {
    static char* buf = nullptr;
    if (!buf) {
      buf = (char*)ps_alloc(512, AllocPref::PreferPsram, "sensor.log.buf.snap");
      if (!buf) return "";
    }
    char* pos = buf;
    int remaining = 512;
    int written = 0;
    char tsPrefix[kTimestampPrefixCap];
    getTimestampPrefixMsCached(tsPrefix, sizeof(tsPrefix));
    if (tsPrefix[0]) written = snprintf(pos, remaining, "%s", tsPrefix);
    else written = snprintf(pos, remaining, "[BOOT ms=%lu] | ", millis());
    pos += written;
    remaining -= written;

    // Thermal (only if enabled in mask)
    if ((sSensorLogMask & LOG_THERMAL) && s.gThermalRunning && s.gThermalConnected && s.thermalValid && remaining > 0) {
      written = snprintf(pos, remaining, "thermal: min=%dC avg=%dC max=%dC | ",
                         (int)s.thermalMin, (int)s.thermalAvg, (int)s.thermalMax);
      pos += written;
      remaining -= written;
    }

    // ToF (only if enabled in mask)
    if ((sSensorLogMask & LOG_TOF) && s.gTofRunning && s.gTofConnected && s.tofValid && remaining > 0) {
      written = snprintf(pos, remaining, "tof: ");
      pos += written;
      remaining -= written;
      for (int i = 0; i < s.tofTotal && i < 4 && remaining > 0; i++) {
        if (s.tof[i].valid) {
          written = snprintf(pos, remaining, "obj%d=%dmm(st=%d) ", i, s.tof[i].distance_mm, s.tof[i].status);
          pos += written;
          remaining -= written;
        }
      }
      if (remaining > 0) {
        written = snprintf(pos, remaining, "| ");
        pos += written;
        remaining -= written;
      }
    }

    // IMU (only if enabled in mask)
    if ((sSensorLogMask & LOG_IMU) && s.gImuRunning && s.gImuConnected && s.imuValid && remaining > 0) {
      written = snprintf(pos, remaining, "imu: yaw=%.1f pitch=%.1f roll=%.1f accel=(%.2f,%.2f,%.2f) temp=%.1fC | ",
                         s.yaw, s.pitch, s.roll, s.ax, s.ay, s.az, s.imuTemp);
      pos += written;
      remaining -= written;
    }

    // Input device (only if enabled in mask). The "input:" prefix is generic
    // because the source could be either a gamepad joystick or the ANO encoder's
    // synthesized state — the format is the same shape either way.
    if ((sSensorLogMask & LOG_GAMEPAD) && s.gInputRunning && s.gInputConnected && s.inputValid && remaining > 0) {
      written = snprintf(pos, remaining, "input: x=%d y=%d btns=0x%lX | ",
                         s.joyX, s.joyY, (unsigned long)s.buttons);
      pos += written;
      remaining -= written;
    }

    // APDS (only if enabled in mask)
    if ((sSensorLogMask & LOG_APDS) && s.gApdsConnected && s.apdsValid && remaining > 0) {
      written = snprintf(pos, remaining, "apds: r=%u g=%u b=%u c=%u prox=%u gest=%u | ",
                         s.apdsRed, s.apdsGreen, s.apdsBlue, s.apdsClear, s.apdsProximity, s.apdsGesture);
      pos += written;
      remaining -= written;
    }

    // GPS (only if enabled in mask)
    if ((sSensorLogMask & LOG_GPS) && s.gGpsRunning && s.gGpsConnected && remaining > 0) {
      if (s.gpsFix) {
        written = snprintf(pos, remaining, "gps: lat=%.6f lon=%.6f alt=%.1fm speed=%.1fkn sats=%d q=%d | ",
                           s.gpsLatitude, s.gpsLongitude, s.gpsAltitude, s.gpsSpeed,
                           (int)s.gpsSatellites, (int)s.gpsFixQuality);
      } else {
        written = snprintf(pos, remaining, "gps: no_fix sats=%d q=%d | ",
                           (int)s.gpsSatellites, (int)s.gpsFixQuality);
      }
      pos += written;
      remaining -= written;
    }

    // Presence (only if enabled in mask)
    if ((sSensorLogMask & LOG_PRESENCE) && s.gPresenceRunning && s.gPresenceConnected && remaining > 0) {
      written = snprintf(pos, remaining, "presence: amb=%.1fC pres=%d%s mot=%d%s | ",
                         s.presenceAmbientTemp, (int)s.presenceValue,
                         s.presenceDetected ? "[DET]" : "",
                         (int)s.motionValue,
                         s.motionDetected ? "[DET]" : "");
      pos += written;
      remaining -= written;
    }

    // R1 ring vitals
    if ((sSensorLogMask & LOG_R1) && s.r1Connected && remaining > 0) {
      char hr[12], hrv[12], spo2[12], temp[12], bat[12], wear[8];
      if (s.r1HrValid)      snprintf(hr, sizeof(hr), "%u", (unsigned)s.r1Hr); else strlcpy(hr, "--", sizeof(hr));
      if (s.r1HrvValid)     snprintf(hrv, sizeof(hrv), "%d", (int)s.r1Hrv); else strlcpy(hrv, "--", sizeof(hrv));
      if (s.r1Spo2Valid)    snprintf(spo2, sizeof(spo2), "%u", (unsigned)s.r1Spo2); else strlcpy(spo2, "--", sizeof(spo2));
      if (s.r1TempValid)    snprintf(temp, sizeof(temp), "%d.%d",
                                    (int)(s.r1TempTenths / 10),
                                    (int)(s.r1TempTenths < 0 ? -(s.r1TempTenths % 10)
                                                             : (s.r1TempTenths % 10)));
      else strlcpy(temp, "--", sizeof(temp));
      if (s.r1BatteryValid) snprintf(bat, sizeof(bat), "%u", (unsigned)s.r1Battery); else strlcpy(bat, "--", sizeof(bat));
      snprintf(wear, sizeof(wear), "%s", g2RingWearName(s.r1WearValid, s.r1Wear));
      written = snprintf(pos, remaining,
                         "r1: hr=%s hrv=%s spo2=%s temp=%s bat=%s wear=%s | ",
                         hr, hrv, spo2, temp, bat, wear);
      pos += written;
      remaining -= written;
    }

    int len = strlen(buf);
    bool hasSensorData = (len >= 3 && strcmp(buf + len - 3, " | ") == 0);
    if (hasSensorData) buf[len - 3] = '\0';
    else if (remaining > 0) snprintf(pos, remaining, "(no data from selected sensors)");
    return buf;
  };

  // CSV builder for structured data logging
  auto buildCsvFromSnap = [](const SensorCacheSnapshot& s) -> const char* {
    static char* buf = nullptr;
    if (!buf) {
      buf = (char*)ps_alloc(1024, AllocPref::PreferPsram, "sensor.log.csv");
      if (!buf) return "";
    }

    // Dual-range stamp, one column (the track rows carry the same one):
    // wall-clock epoch-ms when the clock is synced (13+ digits),
    // millis-since-boot otherwise (≤10 digits — the ranges can't collide).
    // Epoch stamps make rows from different sessions/boots continuous inside
    // a per-day file; dark-boot rows stay boot-relative and are retro-dated at
    // file level by System_TimeAnchors. int64 is mandatory — epoch-ms
    // truncates silently in 32-bit.
    const int64_t timestamp =
        Clock::isSynced() ? Clock::epochMillis() : (int64_t)millis();
    char* pos = buf;
    int remaining = 1024;

    int written = snprintf(pos, remaining, "%lld", (long long)timestamp);
    pos += written;
    remaining -= written;

    // A selected sensor always fills its columns: buildCsvHeader lists them
    // whether or not the sensor has a reading, so a row without one writes the
    // same number of empty fields and the later columns stay under their names.
    if ((sSensorLogMask & LOG_THERMAL) && remaining > 0) {
      written = s.thermalValid
                    ? snprintf(pos, remaining, ",%d,%d,%d",
                               (int)s.thermalMin, (int)s.thermalMax, (int)s.thermalAvg)
                    : snprintf(pos, remaining, ",,,");
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_TOF) && remaining > 0) {
      written = s.tofValid
                    ? snprintf(pos, remaining, ",%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
                               s.tof[0].distance_mm, s.tof[0].valid ? 1 : 0, s.tof[0].status,
                               s.tof[1].distance_mm, s.tof[1].valid ? 1 : 0, s.tof[1].status,
                               s.tof[2].distance_mm, s.tof[2].valid ? 1 : 0, s.tof[2].status,
                               s.tof[3].distance_mm, s.tof[3].valid ? 1 : 0, s.tof[3].status)
                    : snprintf(pos, remaining, ",,,,,,,,,,,,");
      pos += written;
      remaining -= written;
    }

    // The same ten columns for every IMU chip. Without a calibrated
    // magnetometer (the Adafruit 4517 for now) imu_yaw counts from the IMU's
    // start; 'imustatus' says which.
    if ((sSensorLogMask & LOG_IMU) && remaining > 0) {
      written = s.imuValid
                    ? snprintf(pos, remaining, ",%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.1f",
                               s.yaw, s.pitch, s.roll,
                               s.ax, s.ay, s.az,
                               s.gx, s.gy, s.gz,
                               s.imuTemp)
                    : snprintf(pos, remaining, ",,,,,,,,,,");
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_GAMEPAD) && remaining > 0) {
      written = s.inputValid
                    ? snprintf(pos, remaining, ",%d,%d,%lu",
                               s.joyX, s.joyY, (unsigned long)s.buttons)
                    : snprintf(pos, remaining, ",,,");
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_APDS) && remaining > 0) {
      written = s.apdsValid
                    ? snprintf(pos, remaining, ",%u,%u,%u,%u,%u,%u",
                               s.apdsRed, s.apdsGreen, s.apdsBlue, s.apdsClear,
                               s.apdsProximity, s.apdsGesture)
                    : snprintf(pos, remaining, ",,,,,,");
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_GPS) && remaining > 0) {
      written = snprintf(pos, remaining, ",%d,%.6f,%.6f,%.1f,%.1f,%d,%d",
                         s.gpsFix ? 1 : 0, s.gpsLatitude, s.gpsLongitude,
                         s.gpsAltitude, s.gpsSpeed,
                         (int)s.gpsSatellites, (int)s.gpsFixQuality);
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_PRESENCE) && remaining > 0) {
      written = snprintf(pos, remaining, ",%.1f,%d,%d,%d,%d",
                         s.presenceAmbientTemp, (int)s.presenceValue,
                         s.presenceDetected ? 1 : 0,
                         (int)s.motionValue, s.motionDetected ? 1 : 0);
      pos += written;
      remaining -= written;
    }

    if ((sSensorLogMask & LOG_R1) && remaining > 0) {
      // Empty fields when invalid so CSV stays column-aligned.
      char hr[8] = "", hrv[8] = "", spo2[8] = "", temp[8] = "", bat[8] = "", wear[4] = "";
      if (s.r1HrValid) snprintf(hr, sizeof(hr), "%u", (unsigned)s.r1Hr);
      if (s.r1HrvValid) snprintf(hrv, sizeof(hrv), "%d", (int)s.r1Hrv);
      if (s.r1Spo2Valid) snprintf(spo2, sizeof(spo2), "%u", (unsigned)s.r1Spo2);
      if (s.r1TempValid) snprintf(temp, sizeof(temp), "%d.%d",
                                  (int)(s.r1TempTenths / 10),
                                  (int)(s.r1TempTenths < 0 ? -(s.r1TempTenths % 10)
                                                           : (s.r1TempTenths % 10)));
      if (s.r1BatteryValid) snprintf(bat, sizeof(bat), "%u", (unsigned)s.r1Battery);
      if (s.r1WearValid) snprintf(wear, sizeof(wear), "%u", (unsigned)s.r1Wear);
      written = snprintf(pos, remaining, ",%d,%s,%s,%s,%s,%s,%s",
                         s.r1Connected ? 1 : 0, hr, hrv, spo2, temp, bat, wear);
      pos += written;
      remaining -= written;
    }

    return buf;
  };

  // Track format state (signal loss dedup) — must be static to persist across ticks
  static uint32_t trackSignalLostCount = 0;
  static bool trackWasConnected = false;
  // Each session starts clean: a count left by the last one would open this
  // track with its lost intervals.
  static uint32_t trackStateSessionId = 0;
  if (trackStateSessionId != sSensorLogSessionId) {
    trackStateSessionId = sSensorLogSessionId;
    trackSignalLostCount = 0;
    trackWasConnected = false;
  }

  // Track format builder — GPS-only compact: timestamp_ms,lat,lon,alt,speed,sats
  auto buildTrackFromSnap = [](const SensorCacheSnapshot& s) -> const char* {
    EXT_RAM_BSS_ATTR static char buf[128];

    // The same stamp as a CSV row. (Until 2026-11-22 a track row carried a
    // time of day without a date: GPS UTC when the receiver had the time,
    // else the uptime folded into 24 hours, both under one column.)
    char ts[24];
    snprintf(ts, sizeof(ts), "%lld",
             (long long)(Clock::isSynced() ? Clock::epochMillis() : (int64_t)millis()));

    if (!s.gpsFix) {
      trackSignalLostCount++;
      if (trackSignalLostCount == 1 && trackWasConnected) {
        snprintf(buf, sizeof(buf), "%s,---,SIGNAL_LOST", ts);
        trackWasConnected = false;
        return buf;
      }
      trackWasConnected = false;
      return nullptr;  // suppress duplicate signal-loss lines
    }

    // Signal regained after loss
    if (trackSignalLostCount > 0) {
      if (trackSignalLostCount > 1) {
        // Emit regained line first — caller will write this, then the data line on next tick
        snprintf(buf, sizeof(buf), "%s,~~~,SIGNAL_REGAINED (lost %lu intervals)",
                 ts, (unsigned long)trackSignalLostCount);
        trackSignalLostCount = 0;
        trackWasConnected = true;
        return buf;
      }
      trackSignalLostCount = 0;
    }
    trackWasConnected = true;

    // NOTE: Live track (GpsTrackManager::appendPoint) is fed directly by
    // gpsTask in i2csensor_pa1010d.cpp, independent of sensor logging.

    snprintf(buf, sizeof(buf), "%s,%.6f,%.6f,%.1f,%.1f,%d",
             ts, s.gpsLatitude, s.gpsLongitude, s.gpsAltitude, s.gpsSpeed, (int)s.gpsSatellites);
    return buf;
  };

    SensorCacheSnapshot snap = {};
    const uint8_t mask = sSensorLogMask;
    
    // Read snapshots only for sensors selected in the mask
    if (mask & LOG_THERMAL) {
      ThermalCache thermal{};
      if (thermalCacheSnapshot(thermal)) {
        snap.gThermalRunning = gThermalRunning;
        snap.gThermalConnected = gThermalConnected;
        snap.thermalValid = thermal.thermalDataValid;
        snap.thermalMin = thermal.thermalMinTemp;
        snap.thermalAvg = thermal.thermalAvgTemp;
        snap.thermalMax = thermal.thermalMaxTemp;
      }
    }
    
#if ENABLE_TOF_SENSOR
    if (mask & LOG_TOF) {
      TofCache tof{};
      if (tofCacheSnapshot(tof, 10)) {
        snap.gTofRunning = gTofRunning;
        snap.gTofConnected = gTofConnected;
        snap.tofValid = tof.tofDataValid;
        snap.tofTotal = tof.tofTotalObjects;
        for (int i = 0; i < 4; i++) {
          snap.tof[i].valid = tof.tofObjects[i].valid;
          snap.tof[i].detected = tof.tofObjects[i].detected;
          snap.tof[i].distance_mm = tof.tofObjects[i].distance_mm;
          snap.tof[i].status = tof.tofObjects[i].status;
        }
      }
    }
#endif

#if ENABLE_IMU_SENSOR
    if (mask & LOG_IMU) {
      ImuCache imu{};
      if (imuCacheSnapshot(imu, 10)) {
        snap.gImuRunning = gImuRunning;
        snap.gImuConnected = gImuConnected;
        snap.imuValid = imu.imuDataValid;
        snap.yaw = imu.oriYaw;
        snap.pitch = imu.oriPitch;
        snap.roll = imu.oriRoll;
        snap.ax = imu.accelX;
        snap.ay = imu.accelY;
        snap.az = imu.accelZ;
        snap.gx = imu.gyroX;
        snap.gy = imu.gyroY;
        snap.gz = imu.gyroZ;
        snap.imuTemp = imu.imuTemp;
      }
    }
#endif

#if ENABLE_OLED_INPUT  // readings populated by either gamepad or ANO driver
    if (mask & LOG_GAMEPAD) {
      InputCache input{};
      if (inputCacheSnapshot(input, 10)) {
        snap.gInputRunning = gInputRunning;
        snap.gInputConnected = gInputConnected;
        snap.inputValid = input.dataValid;
        // Stored in the cache's native bit layout (per-device, active-low).
        // Replay code that crosses devices should pass this through
        // inputButtonsToLogical() — buttons field is the device-native form.
        snap.buttons = input.buttons;
        snap.joyX = input.joyX;
        snap.joyY = input.joyY;
      }
    }
#endif

#if ENABLE_APDS_SENSOR
    if (mask & LOG_APDS) {
      ApdsCache apds{};
      if (apdsCacheSnapshot(apds, 10)) {
        snap.gApdsColorRunning = gApdsColorRunning;
        snap.gApdsProximityRunning = gApdsProximityRunning;
        snap.gApdsGestureRunning = gApdsGestureRunning;
        snap.gApdsConnected = gApdsConnected;
        snap.apdsValid = apds.apdsDataValid;
        snap.apdsRed = apds.apdsRed;
        snap.apdsGreen = apds.apdsGreen;
        snap.apdsBlue = apds.apdsBlue;
        snap.apdsClear = apds.apdsClear;
        snap.apdsProximity = apds.apdsProximity;
        snap.apdsGesture = apds.apdsGesture;
      }
    }
#endif

#if ENABLE_GPS_SENSOR
    if (mask & LOG_GPS) {
      snap.gGpsRunning = gGpsRunning;
      snap.gGpsConnected = gGpsConnected;
      GpsCache gps{};
      if (gpsCacheSnapshot(gps)) {
        // Satellites and fix quality are reported without a fix too (the
        // no-fix log row prints them); position, speed and time need a fix.
        if (gps.dataValid) {
          snap.gpsSatellites = gps.satellites;
          snap.gpsFixQuality = gps.fixQuality;
        }
        if (gps.dataValid && gps.hasFix) {
          snap.gpsFix = true;
          snap.gpsLatitude = gps.latitude;
          snap.gpsLongitude = gps.longitude;
          snap.gpsAltitude = gps.altitude;
          snap.gpsSpeed = gps.speed;
          snap.gpsHour = gps.hour;
          snap.gpsMinute = gps.minute;
          snap.gpsSecond = gps.second;
          snap.gpsHasTime = true;
        } else {
          snap.gpsFix = false;
          snap.gpsHasTime = false;
        }
      }
    }
#endif

#if ENABLE_PRESENCE_SENSOR
    if (mask & LOG_PRESENCE) {
      snap.gPresenceRunning = gPresenceRunning;
      snap.gPresenceConnected = gPresenceConnected;
      PresenceCache presence{};
      if (presenceCacheSnapshot(presence)) {
        snap.presenceAmbientTemp = presence.ambientTemp;
        snap.presenceValue = presence.presenceValue;
        snap.motionValue = presence.motionValue;
        snap.presenceDetected = presence.presenceDetected;
        snap.motionDetected = presence.motionDetected;
      }
    }
#endif

#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
    if (mask & LOG_R1) {
      // Keep the ring cache warm while logging even if Health page is closed.
      // Skip while Health page owns a poll burst — racing two cursors doubles
      // TX and makes Poll Now look flaky.
#if ENABLE_R1_HEALTH
      if (!g2HealthPageIsActive())
#endif
        g2RingPollVitalForLogging();
      G2RingTelemetry t;
      g2RingGetTelemetry(t);
      snap.r1Connected    = t.connected;
      snap.r1HrValid      = t.hrValid;
      snap.r1HrvValid     = t.hrvValid;
      snap.r1Spo2Valid    = t.spo2Valid;
      snap.r1TempValid    = t.tempValid;
      snap.r1BatteryValid = t.batteryValid;
      snap.r1WearValid    = t.wearValid;
      snap.r1Hr           = t.hr;
      snap.r1Hrv          = t.hrv;
      snap.r1Spo2         = t.spo2;
      snap.r1TempTenths   = t.tempTenths;
      snap.r1Battery      = t.battery;
      snap.r1Wear         = t.wear;
    }
#endif

    // Check if any selected sensor has active data
    bool hasSelectedData = false;
    if ((sSensorLogMask & LOG_THERMAL) && snap.gThermalRunning && snap.gThermalConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_TOF) && snap.gTofRunning && snap.gTofConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_IMU) && snap.gImuRunning && snap.gImuConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_GAMEPAD) && snap.gInputRunning && snap.gInputConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_APDS) && snap.gApdsConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_GPS) && snap.gGpsRunning && snap.gGpsConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_PRESENCE) && snap.gPresenceRunning && snap.gPresenceConnected) hasSelectedData = true;
    if ((sSensorLogMask & LOG_R1) && snap.r1Connected) hasSelectedData = true;

    // Health logging R1-only: never write empty timestamp rows (ring down /
    // no cache yet). Forced mine/Poll samples only land when connected.
    if (healthOwnedR1Only && !hasSelectedData) return;

    // R1-only change-dedup: ring points update on minute scale — skip identical
    // rows when LOG_R1 is the sole selected sensor (or the only one with data).
    // Forced samples from Health logging mines / page refresh bypass this.
    static uint8_t  lastR1Hr = 0, lastR1Spo2 = 0, lastR1Bat = 0, lastR1Wear = 0;
    static int16_t  lastR1Hrv = 0, lastR1Temp = 0;
    static uint8_t  lastR1Flags = 0;
    // A new session remembers no row: with the flags cleared, its first ring
    // row that carries a value is written even when it matches the last run's.
    static uint32_t lastR1SessionId = 0;
    if (lastR1SessionId != sSensorLogSessionId) {
      lastR1SessionId = sSensorLogSessionId;
      lastR1Flags = 0;
    }
    if ((sSensorLogMask & LOG_R1) && snap.r1Connected) {
      const uint8_t flags = (snap.r1HrValid ? 1 : 0) | (snap.r1HrvValid ? 2 : 0) |
                            (snap.r1Spo2Valid ? 4 : 0) | (snap.r1BatteryValid ? 8 : 0) |
                            (snap.r1TempValid ? 16 : 0) | (snap.r1WearValid ? 32 : 0);
      const bool r1Changed = (flags != lastR1Flags) ||
                             (snap.r1HrValid && snap.r1Hr != lastR1Hr) ||
                             (snap.r1HrvValid && snap.r1Hrv != lastR1Hrv) ||
                             (snap.r1Spo2Valid && snap.r1Spo2 != lastR1Spo2) ||
                             (snap.r1TempValid && snap.r1TempTenths != lastR1Temp) ||
                             (snap.r1BatteryValid && snap.r1Battery != lastR1Bat) ||
                             (snap.r1WearValid && snap.r1Wear != lastR1Wear);
      const uint8_t others = (uint8_t)(sSensorLogMask & (uint8_t)~LOG_R1);
      if (!bypassR1Dedup && !r1Changed && others == 0) {
        return;  // nothing new to write
      }
      if (r1Changed || bypassR1Dedup) {
        lastR1Flags = flags;
        lastR1Hr = snap.r1Hr; lastR1Hrv = snap.r1Hrv;
        lastR1Spo2 = snap.r1Spo2; lastR1Temp = snap.r1TempTenths;
        lastR1Bat = snap.r1Battery; lastR1Wear = snap.r1Wear;
      }
    }

    // CSV never writes no-data heartbeat rows: a bare-timestamp row is junk
    // to any grapher and would accumulate at 5 s cadence across a whole
    // per-day file; epoch-ms stamps make real gaps self-describing. TEXT
    // keeps its heartbeat lines, and TRACK MUST keep them — the one-shot
    // SIGNAL_LOST marker is emitted via this path when GPS disconnects
    // (hasSelectedData goes false, so buildTrackFromSnap is only reached
    // through the heartbeat allowance).
    if (!hasSelectedData && sSensorLogFormat == SENSOR_LOG_CSV) {
      log_idle_skips++;
      return;
    }

    // Suppress idle lines when no selected sensor has data
    static unsigned long lastHeartbeatMs = 0;
    const unsigned long heartbeatMs = 5000;
    if (!hasSelectedData) {
      if (lastHeartbeatMs != 0 && (uint32_t)(nowMs - lastHeartbeatMs) < heartbeatMs) {
        log_idle_skips++;
        if (isDebugFlagSet(DEBUG_LOGGER)) {
          DEBUG_LOGGERF("logger: idle skip #%u (dt=%lums)", (unsigned)log_idle_skips, (nowMs - lastHeartbeatMs));
        }
        return;
      }
      lastHeartbeatMs = nowMs;
      if (isDebugFlagSet(DEBUG_LOGGER)) {
        DEBUG_LOGGERF("logger: heartbeat at %lu ms", nowMs);
      }
    } else {
      lastHeartbeatMs = nowMs;
    }

    // Choose format
    const char* line = nullptr;
    if (sSensorLogFormat == SENSOR_LOG_TRACK) {
      line = buildTrackFromSnap(snap);
    } else if (sSensorLogFormat == SENSOR_LOG_CSV) {
      line = buildCsvFromSnap(snap);
    } else {
      line = buildFromSnap(snap);
    }
    if (line && line[0] != '\0') {
      // A row still waiting from an earlier lap goes first, so rows stay in
      // order; if the lock is still busy the new row takes the slot.
      if (!sensorLogFlushPendingRow() || sensorLogAppendRow(line) == SensorLogAppend::Busy) {
        ++sAppendLockMisses;  // this row has to wait: counted once, not on every lap it waits
        sensorLogKeepPendingRow(line);
      }
    }

    // Periodic summary
    unsigned long now2 = millis();
    if (isDebugFlagSet(DEBUG_LOGGER) && (lastSummaryMs == 0 || (uint32_t)(now2 - lastSummaryMs) >= 5000)) {
      lastSummaryMs = now2;
      DEBUG_LOGGERF("logger: summary | writes=%u open_fail=%u idle_skips=%u trunc=%u",
                    (unsigned)sLogWrites, (unsigned)sLogOpenFail,
                    (unsigned)log_idle_skips, (unsigned)sLogTrunc);
    }
}

// ============================================================================
// Command Handler
// ============================================================================

static uint8_t sensorLogSensorBit(const String& name) {
  for (const auto& sensor : kSensorLogSensors) {
    if (name == sensor.name) return sensor.bit;
  }
  // Retain the established CLI aliases without duplicating display entries.
  if (name == "input") return LOG_GAMEPAD;
  if (name == "health" || name == "ring") return LOG_R1;
  return 0;
}

static String sensorLogSensorNames(uint8_t mask) {
  String names;
  for (const auto& sensor : kSensorLogSensors) {
    if (mask & sensor.bit) {
      names += sensor.name;
      names += " ";
    }
  }
  return names;
}

// Reads the status once for both output forms.
static void sensorLogReadStatus(SensorLogStatus& st) {
  st.running = gSensorLoggingRunning;
  st.file = gSensorLogPath.c_str();
  st.intervalMs = sSensorLogIntervalMs;
  st.format = sSensorLogFormat;
  st.maxSizeBytes = (uint32_t)sSensorLogMaxSize;
  st.rotations = sSensorLogMaxRotations;
  st.sensorMask = sensorLogSelectedMask();
  st.autoStart = gSettings.sensorLogAutoStart;
  st.lastWriteAgoSec = st.running ? (millis() - gSensorLogLastWrite) / 1000 : 0;
  st.approxSizeBytes = st.running ? (uint32_t)sApproxSizeBytes : 0;
  st.lockMisses = sAppendLockMisses;
  st.rowsDropped = sPendingRowsDropped;
}

// 'sensorlog status' as text. The wording is read by people, shown as-is by
// the bond remote panel and pinned by the host tests; programs read the json.
static void sensorLogFormatStatusText(const SensorLogStatus& st, char* buf, size_t cap) {
  String sensors = sensorLogSensorNames(st.sensorMask);
  if (sensors.length() == 0) sensors = "(none)";

  const char* fmtName = (st.format == SENSOR_LOG_CSV) ? "CSV" :
                         (st.format == SENSOR_LOG_TRACK) ? "TRACK" : "TEXT";
  if (st.running) {
    snprintf(buf, cap,
      "Sensor logging ACTIVE\n"
      "  File: %s\n"
      "  Interval: %lums\n"
      "  Format: %s\n"
      "  Max size: %u bytes\n"
      "  Rotations: %u\n"
      "  Sensors: %s\n"
      "  Auto-start: %s\n"
      "  Last write: %lus ago",
      st.file,
      (unsigned long)st.intervalMs,
      fmtName,
      (unsigned)st.maxSizeBytes,
      (unsigned)st.rotations,
      sensors.c_str(),
      st.autoStart ? "ON" : "OFF",
      st.lastWriteAgoSec);
  } else {
    snprintf(buf, cap,
      "Sensor logging is INACTIVE\n"
      "  Format: %s\n"
      "  Max size: %u bytes\n"
      "  Rotations: %u\n"
      "  Sensors: %s\n"
      "  Auto-start: %s",
      fmtName,
      (unsigned)st.maxSizeBytes,
      (unsigned)st.rotations,
      sensors.c_str(),
      st.autoStart ? "ON" : "OFF");
  }
  // Only when it happened this boot: rows that had to wait for the filesystem
  // (written on a later lap; each row counts once, however long it waited)
  // and rows given up while waiting. The text is otherwise unchanged; the
  // json form does not carry these.
  if (st.lockMisses != 0 || st.rowsDropped != 0) {
    const size_t used = strnlen(buf, cap);
    if (used < cap) {
      snprintf(buf + used, cap - used, "\n  Filesystem busy: %lu deferred write(s), %lu row(s) dropped",
               (unsigned long)st.lockMisses, (unsigned long)st.rowsDropped);
    }
  }
}

// 'sensorlog status json': one object.
//   {"schema":1,"running":bool,"file":"..."?,"intervalMs":n,"format":"text|csv|track",
//    "maxSizeBytes":n,"rotations":n,"sensors":["thermal",...],"autoStart":bool,
//    "lastWriteAgoSec":n?,"approxSizeBytes":n?}
// file, lastWriteAgoSec and approxSizeBytes are present only while running.
// format uses the words the 'sensorlog format' argument takes. A reply that
// does not fit `cap` is replaced whole by a short error object (returns
// false): a cut document cannot be parsed.
static bool sensorLogFormatStatusJson(const SensorLogStatus& st, char* buf, size_t cap) {
  if (!buf || cap == 0) return false;
  const char* fmtKey = (st.format == SENSOR_LOG_CSV) ? "csv" :
                        (st.format == SENSOR_LOG_TRACK) ? "track" : "text";
  size_t pos = 0;
  bool fits = true;
  // Accounts one snprintf result; a write that does not fit ends the document.
  auto wrote = [&](int n) {
    if (!fits) return;
    if (n < 0 || (size_t)n >= cap - pos) fits = false;
    else pos += (size_t)n;
  };
  wrote(snprintf(buf + pos, cap - pos, "{\"schema\":1,\"running\":%s", st.running ? "true" : "false"));
  if (fits && st.running) {
    wrote(snprintf(buf + pos, cap - pos, ",\"file\":\""));
    if (fits) {
      // jsonEscapeInto stops at what fits; a shortened path is refused here.
      if (jsonEscapedLength(st.file, strlen(st.file)) >= cap - pos) fits = false;
      else pos += jsonEscapeInto(buf + pos, cap - pos, st.file);
    }
    if (fits) wrote(snprintf(buf + pos, cap - pos, "\""));
  }
  if (fits) {
    wrote(snprintf(buf + pos, cap - pos,
                   ",\"intervalMs\":%lu,\"format\":\"%s\",\"maxSizeBytes\":%lu,\"rotations\":%u,\"sensors\":[",
                   (unsigned long)st.intervalMs, fmtKey, (unsigned long)st.maxSizeBytes,
                   (unsigned)st.rotations));
  }
  bool first = true;
  for (const auto& sensor : kSensorLogSensors) {
    if (!fits || !(st.sensorMask & sensor.bit)) continue;
    wrote(snprintf(buf + pos, cap - pos, "%s\"%s\"", first ? "" : ",", sensor.name));
    first = false;
  }
  if (fits) wrote(snprintf(buf + pos, cap - pos, "],\"autoStart\":%s", st.autoStart ? "true" : "false"));
  if (fits && st.running) {
    wrote(snprintf(buf + pos, cap - pos, ",\"lastWriteAgoSec\":%lu,\"approxSizeBytes\":%lu",
                   st.lastWriteAgoSec, (unsigned long)st.approxSizeBytes));
  }
  if (fits) wrote(snprintf(buf + pos, cap - pos, "}"));
  if (!fits) snprintf(buf, cap, "{\"schema\":1,\"ok\":false,\"error\":\"response too large\"}");
  return fits;
}

static const char* sensorLogSelectionChangeError() {
  // Selection edits cannot change a running CSV file's column set. Health
  // logging manages its own schema transition by restarting the session.
  if (gSensorLoggingRunning && sSensorLogFormat == SENSOR_LOG_CSV) {
    cliHint("run 'sensorlog stop' first, then reselect sensors and restart — or use 'healthlogging' which restarts the session itself");
    return "Error: can't change the sensor selection while a CSV session is running (rows would stop matching the file's header)";
  }
  return nullptr;
}

static void sensorLogApplyFormat(SensorLogFormat format) {
  sSensorLogFormat = format;
  // Publish TRACK's coupled live values before settings persistence can run.
  if (format == SENSOR_LOG_TRACK) sSensorLogMask = LOG_GPS;
  setSetting(gSettings.sensorLogFormat, (int)format);
  if (format == SENSOR_LOG_TRACK) {
    setSetting(gSettings.sensorLogMask, (int)sSensorLogMask);
  }
}

// These remain admin-only settings-editor commands. The generic editor owns
// numeric parsing, range errors, persistence and setting-change output. Only
// an accepted mutation may update live logger state; queries and errors cannot.
const char* cmd_sensorlogmask(const String& args) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const SettingEntry* entry = findSettingByCmdKey("sensorlogmask");
  if (!entry) return "Error: setting not found for this command";
  String value = args;
  value.trim();
  if (value.length() == 0) return handleSettingCommand(entry, args);
  if (const char* error = sensorLogSelectionChangeError()) return error;
  const char* result = handleSettingCommand(entry, args);
  if (result && !commandReplyIsFailure(result)) {
    sSensorLogMask = (uint8_t)gSettings.sensorLogMask;
  }
  return result;
}

const char* cmd_sensorlogformat(const String& args) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  const SettingEntry* entry = findSettingByCmdKey("sensorlogformat");
  if (!entry) return "Error: setting not found for this command";
  String value = args;
  value.trim();
  if (value.length() == 0) return handleSettingCommand(entry, args);
  const char* result = handleSettingCommand(entry, args);
  if (result && !commandReplyIsFailure(result)) {
    sensorLogApplyFormat((SensorLogFormat)gSettings.sensorLogFormat);
  }
  return result;
}

static const char* sensorLogSelectSensors(const CommandArgs& a) {
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  if (!a.has(1)) {
    String listing = "Selected sensors:\n";
    const uint8_t mask = sensorLogSelectedMask();
    for (const auto& sensor : kSensorLogSensors) {
      listing += "  ";
      listing += (mask & sensor.bit) ? "☑" : "☐";
      listing += " ";
      listing += sensor.label;
      listing += "\n";
    }
    snprintf(getDebugBuffer(), 1024,
             "%s\nUsage: sensorlog sensors <thermal|tof|imu|gamepad|apds|gps|presence|r1|all|none>\n"
             "       sensorlog sensors toggle <sensor>", listing.c_str());
    return getDebugBuffer();
  }

  if (const char* error = sensorLogSelectionChangeError()) return error;

  String sensorList = a.remaining(0);
  sensorList.toLowerCase();
  String action = a.arg(1);
  action.toLowerCase();
  uint8_t selected = 0;
  if (action == "toggle") {
    if (a.count() != 3 || a.unterminatedQuote()) {
      return "Error: Usage: sensorlog sensors toggle <sensor>";
    }
    String sensor = a.arg(2);
    sensor.toLowerCase();
    const uint8_t bit = sensorLogSensorBit(sensor);
    if (!bit) {
      snprintf(getDebugBuffer(), 1024, "Error: Unknown sensor '%s'", sensor.c_str());
      return getDebugBuffer();
    }
    // Resolve the intent when the authorized command executes. A screen's
    // earlier read must not overwrite changes from other queued commands.
    selected = sSensorLogMask ^ bit;
  } else if (sensorList == "all") {
    for (const auto& sensor : kSensorLogSensors) selected |= sensor.bit;
  } else if (sensorList != "none") {
    int start = 0;
    while (start < (int)sensorList.length()) {
      int comma = sensorList.indexOf(',', start);
      String sensor = (comma >= 0) ? sensorList.substring(start, comma) : sensorList.substring(start);
      sensor.trim();
      const uint8_t bit = sensorLogSensorBit(sensor);
      if (!bit) {
        snprintf(getDebugBuffer(), 1024, "Error: Unknown sensor '%s'", sensor.c_str());
        return getDebugBuffer();
      }
      selected |= bit;
      if (comma < 0) break;
      start = comma + 1;
    }
  }

  // Publish only after the entire request validates, including every token in
  // a replacement list. Invalid input leaves live and saved selections alone.
  sSensorLogMask = selected;
  setSetting(gSettings.sensorLogMask, (int)selected);
  if (sensorList == "all") return "All sensors enabled for logging";
  if (sensorList == "none") return "All sensors disabled for logging";
  snprintf(getDebugBuffer(), 1024, "Logging enabled for: %s",
           sensorLogSensorNames(selected).c_str());
  return getDebugBuffer();
}

static uint32_t sensorLogClampInterval(uint32_t interval) {
  if (interval < 100) interval = 100;
  if (interval > 3600000) interval = 3600000;
  return interval;
}

static const char* sensorLogStartError() {
  if (gSensorLoggingRunning) {
    return "Error: Sensor logging already running. Use 'sensorlog stop' first.";
  }
  return nullptr;
}

// persist=false starts a transient session: the four last-used parameters are
// not saved, and the session restores the saved format/mask/interval when it
// stops. Every other start keeps persisting as before.
static const char* sensorLogStart(String filepath, uint32_t interval, bool persist = true) {
  if (const char* error = sensorLogStartError()) return error;

  if (filepath.length() == 0 || filepath.charAt(0) != '/') {
    return "Error: Filepath must start with / (e.g., /logging_captures/sensors/sensors.txt)";
  }
  // Sensor logs live in the capture tree on either tier and nowhere else. The
  // writes below run as the system identity, so without this gate a caller
  // could append sensor rows to any file on the device (settings, roster).
  // The scoped contexts below refuse an out-of-tree path too, but only after
  // a directory walk; refuse it here, before anything is touched.
  if (!VFS::pathInCaptureTree(filepath)) {
    return "Error: Filepath must be inside " CAPTURE_DIR " or /sd" CAPTURE_DIR
           " (e.g., " CAPTURE_SENSORLOG_DEFAULT ")";
  }

  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  // Ensure directory exists (mkdir is non-recursive, create parents first)
  int lastSlash = filepath.lastIndexOf('/');
  if (lastSlash > 0) {
    String dir = filepath.substring(0, lastSlash);
    if (!VFS::existsGuarded(dir, VFS::systemAuth(VFS::captureScopeFor(filepath), "senlog.setup_mkdir"))) {
      // Create parent directories iteratively via VFS so the sensor log's
      // write path and directory creation use the same dispatcher.
      for (int i = 1; i <= (int)dir.length(); i++) {
        if (i == (int)dir.length() || dir.charAt(i) == '/') {
          String parent = dir.substring(0, i);
          if (parent.length() > 0 && !VFS::existsGuarded(parent, VFS::systemAuth(VFS::captureScopeFor(filepath), "senlog.setup_mkdir"))) {
            VFS::mkdirGuarded(parent, VFS::systemAuth(VFS::captureScopeFor(filepath), "senlog.setup_mkdir"));
          }
        }
      }
      if (!VFS::existsGuarded(dir, VFS::systemAuth(VFS::captureScopeFor(filepath), "senlog.setup_mkdir"))) {
        snprintf(getDebugBuffer(), 1024, "Error: Failed to create directory: %s", dir.c_str());
        return getDebugBuffer();
      }
      broadcastOutput("Created directory: " + dir);
    }
  }

  // Per-day append: pick the compatible target. Reuses an existing day
  // file only when its header matches the current mask; a mismatch mints a
  // -2..-9 variant (timestamped fallback on exhaustion). No-op for
  // TEXT/TRACK and for non-day paths. See docs/SENSORLOG_PERDAY_APPEND_PLAN.md.
  filepath = resolveSessionTarget(filepath);

  // Sealing decision for this session — sticky until the next start or day
  // rollover so a file is never mixed-mode. Fail CLOSED when the key can't
  // be loaded: a session that promised sealing must not quietly fall back
  // to plaintext vitals on disk.
  sSensorLogSealed = sessionWantsSealing(sSensorLogMask);
  if (sSensorLogSealed && !captureCryptoEnsureKey()) {
    return "Error: capture encryption key unavailable (NVS) — retry, or 'capturecrypt off' to log unsealed";
  }

  // Start and append share header preparation, including empty existing files
  // and the next base created after rotation or an overflow-tier change.
  // B11: the file that is prepared is the one the first row will go to, the
  // card twin while a card takes log lines (sealed there), else the flash path.
  String startFile = filepath;
  {
    FsLockGuard fsGuard("sensorlog.setup_create");
    char resolved[128];
    (void)VFS::resolveLogPath(filepath.c_str(), (size_t)sSensorLogMaxSize, resolved, sizeof(resolved));
    startFile = resolved;
    const bool created = !VFS::existsGuarded(startFile, VFS::systemAuth(VFS::captureScopeFor(startFile), "senlog.setup_create"));
    SensorLogFileCache& prepared = sensorLogFile(startFile.c_str());
    File f = openSensorLogForAppend(prepared.pathStr, prepared.auth);
    if (!f) {
      snprintf(getDebugBuffer(), 1024, "Error: Failed to prepare log file: %s", startFile.c_str());
      return getDebugBuffer();
    }
    f.close();
    if (created) broadcastOutput("Created log file: " + startFile);
  }

  if (ESP.getFreeHeap() < 8192) {
    return "Error: Insufficient memory (need 8KB free)";
  }

  // Check filesystem space — need at least sSensorLogMaxSize free on
  // LittleFS OR SD card (if mounted) to allow start. Writes will route
  // transparently to whichever tier has room via the overflow system.
  {
    // Same accessor as the SD branch below. It takes the FS lock itself and
    // resolves total+used in a single filesystem traverse; the old
    // totalBytes()/usedBytes() pair walked the whole volume twice.
    uint64_t lfsTotal = 0, lfsUsed = 0, freeBytes = 0;
    (void)VFS::getStats(VFS::INTERNAL, lfsTotal, lfsUsed, freeBytes);
    bool littleFsOk = (freeBytes >= (uint64_t)sSensorLogMaxSize);
    bool sdOk = false;
    if (!littleFsOk && VFS::isSdAvailable()) {
      uint64_t sdTotal = 0, sdUsed = 0, sdFree = 0;
      if (VFS::getStats(VFS::SDCARD, sdTotal, sdUsed, sdFree)) {
        sdOk = (sdFree >= (uint64_t)sSensorLogMaxSize);
      }
    }
    if (!littleFsOk && !sdOk) {
      char errMsg[120];
      snprintf(errMsg, sizeof(errMsg),
               "Not enough space for log (need %uKB, flash has %uKB, no usable SD card tier)",
               (unsigned)(sSensorLogMaxSize / 1024), (unsigned)(freeBytes / 1024));
      systemEventPost(SYSEVT_SENSOR_START_FAILED, "Logging");
      logSystemEvent("SENSOR", "Logging start FAILED");
      snprintf(getDebugBuffer(), 1024, "Error: %s", errMsg);
      return getDebugBuffer();
    }
  }

  gSensorLogPath = filepath;
  sSensorLogIntervalMs = interval;
  gSensorLogLastWrite = millis();
  // Day/boot/manual mode + honest rotation accounting for the (possibly
  // pre-existing, already-large) day file we're appending to.
  sensorLogClassifyActivePath(filepath.c_str());
  sApproxSizeBytes = sensorLogResolvedSize(filepath);
  // Publish last: the main-loop tick may write as soon as the flag is set.
  sensorLogPublishStarted(/*transient=*/!persist);

  // Persist last-used parameters for auto-start. The path persists as the
  // UN-shaped base (strip the session subfolder/stamp/variant): autostart
  // and healthlogging re-shape fresh each session, and persisting a shaped
  // path would compound variants / nest day folders. For manual literal
  // paths the strip is a no-op, so they persist exactly as typed.
  // A transient session (live map recording) leaves all four untouched so a
  // later boot auto-start resumes the user's own session, not the track.
  if (persist) {
    setSetting(gSettings.sensorLogPath, stripSessionShaping(filepath));
    setSetting(gSettings.sensorLogIntervalMs, (int)interval);
    setSetting(gSettings.sensorLogMask, (int)sSensorLogMask);
    setSetting(gSettings.sensorLogFormat, (int)sSensorLogFormat);
  }

  systemEventPost(SYSEVT_SENSOR_STARTED, "Logging");
  logSystemEvent("SENSOR", "Logging online");
  snprintf(getDebugBuffer(), 1024, "SUCCESS: Sensor logging started\n  File: %s%s\n  Interval: %lums",
           startFile.c_str(), SealedLog::appliesTo(startFile) ? " (on the card, sealed)" : "",
           (unsigned long)interval);
  broadcastOutput(getDebugBuffer());
  cliHintf("readings are written to the file, not to this output - read them back with 'fileview \"%s\"', and stop logging with 'sensorlog stop'", startFile.c_str());
  return getDebugBuffer();
}

const char* sensorLogStartLiveTrack(const char* path, uint32_t intervalMs) {
  if (const char* error = sensorLogStartError()) return error;
  if (!path || path[0] != '/') return "Error: Live track path must start with /";
  // TRACK selects GPS. Switch only the live values; the saved selection is
  // untouched and comes back when the session stops. A refused start puts the
  // live values straight back so nothing changes for the next typed start.
  const SensorLogFormat previousFormat = sSensorLogFormat;
  const uint8_t previousMask = sSensorLogMask;
  sSensorLogFormat = SENSOR_LOG_TRACK;
  sSensorLogMask = LOG_GPS;
  const char* result = sensorLogStart(String(path), sensorLogClampInterval(intervalMs),
                                      /*persist=*/false);
  if (!commandReplyConfirms(result)) {
    sSensorLogFormat = previousFormat;
    sSensorLogMask = previousMask;
  }
  return result;
}

// The saved boot autostart: no argument toggles it, otherwise on/off.
static const char* sensorLogAutoStartSet(bool hasValue, const String& value) {
  bool enable = !gSettings.sensorLogAutoStart;
  if (hasValue) {
    const int v = parseBoolArg(value);
    if (v < 0) return kCommandReplyNotOnOff;
    enable = (v == 1);
  }
  setSetting(gSettings.sensorLogAutoStart, enable);
  return enable ? "Sensor logging auto-start ENABLED" : "Sensor logging auto-start DISABLED";
}

// `sensorlog autostart` has its own admin row: a saved autostart is admin-only
// (CONTRIBUTING.md, "Command names"), the rest of sensorlog stays open. This
// handler is the only command path that writes the setting: cmd_sensorlog's
// `autostart` branch only answers with an error, because a line the admin row
// does not match byte for byte (two spaces, a tab, a quoted word) resolves to
// the open `sensorlog` row. gpslog calls this handler directly.
const char* cmd_sensorlog_autostart(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  CommandArgs a(argsInput);
  return sensorLogAutoStartSet(a.has(0), a.arg(0));
}

const char* cmd_sensorlog(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();

  CommandArgs a(argsInput);
  if (a.count() == 0) {
    return "Error: invalid arguments — Usage: sensorlog <start|stop|status|format|maxsize|rotations|sensors|interval|autostart> [args...]\n"
           "  start <filepath> [interval_ms]: Begin logging (default 5000ms)\n"
           "  stop: Stop logging\n"
           "  status [json]: Show current logging status (json: one JSON object)\n"
           "  format <text|csv|track>: Set log format (default: text)\n"
           "    track = GPS-only compact format with signal loss dedup;\n"
           "            NOTE: also OVERWRITES the sensor mask to GPS-only and persists it\n"
           "  maxsize <bytes>: Set max file size before rotation (default: 256000)\n"
           "  rotations <count>: Old generations to keep (1-9). 0 = DELETE the active\n"
           "                     file at the size cap, losing the current day (default: 3)\n"
           "  sensors <thermal|tof|imu|gamepad|apds|gps|presence|r1|all|none>: Select sensors to log\n"
           "  sensors toggle <sensor>: Toggle one sensor in the current selection\n"
           "  interval <ms>: Set poll interval 100-3600000 (default 5000)\n"
           "  autostart [on|off]: Auto-start logging on boot with last-used parameters";
  }
  String subCmd = a.arg(0);
  subCmd.toLowerCase();
  if (subCmd != "status" && !currentExecIsAdmin()) return kCommandReplyLoggingAdminRequired;

  // Handle 'status' subcommand: the text, or one JSON object with
  // 'status json'. Both print from one SensorLogStatus reading.
  if (subCmd == "status") {
    String form = a.arg(1);
    form.toLowerCase();
    const bool wantJson = (form == "json");
    if (!ensureDebugBuffer()) {
      return wantJson ? "{\"schema\":1,\"ok\":false,\"error\":\"buffer\"}"
                      : "Error: Debug buffer unavailable";
    }
    SensorLogStatus st;
    sensorLogReadStatus(st);
    char* buf = getDebugBuffer();
    if (wantJson) (void)sensorLogFormatStatusJson(st, buf, 1024);
    else sensorLogFormatStatusText(st, buf, 1024);
    return buf;
  }

  // Handle 'stop' subcommand
  if (subCmd == "stop") {
    if (!sensorLogMarkStopped()) {
      return "Error: Sensor logging is not running. Start it with 'sensorlog start <filepath>'.";
    }
    systemEventPost(SYSEVT_SENSOR_STOPPED, "Logging");
    broadcastOutput("Sensor logging stop requested; will stop safely");
    return "SUCCESS: Sensor logging stop requested; will stop safely";
  }

  // Handle 'start' subcommand
  if (subCmd == "start") {
    // Keep the existing disabled/running errors ahead of argument errors.
    if (const char* error = sensorLogStartError()) return error;

    if (!a.has(1)) {
      return "Error: invalid arguments — Usage: sensorlog start <filepath> [interval_ms]\n"
             "Example: sensorlog start /logging_captures/sensors/sensors.txt 1000";
    }

    // A path with a space that is not quoted arrives split: its second half
    // sits where the interval belongs, or pushes the interval to a fourth
    // place. Those two get the reason that fits them, not the interval's.
    if (a.count() > 3) {
      return "Error: Too many arguments. Put a file path that contains spaces in double quotes: "
             "sensorlog start \"<filepath>\" [interval_ms].";
    }
    uint32_t interval = sSensorLogIntervalMs;
    if (a.has(2) && !parseIntArg(a.arg(2), 100, 3600000, interval)) {
      long long anyNumber = 0;
      if (!a.argWasQuoted(1) && !parseIntArg(a.arg(2), anyNumber)) {
        return "Error: The text after the file path is not an interval in milliseconds. "
               "If the path contains a space, put it in double quotes: "
               "sensorlog start \"<filepath>\" [interval_ms].";
      }
      return "Error: Interval is not a whole number from 100 to 3600000. "
             "Give the poll interval in milliseconds, for example 5000.";
    }
    return sensorLogStart(a.arg(1), interval);
  }

  // Handle 'format' subcommand
  if (subCmd == "format") {
    if (!a.has(1)) {
      const char* fmtName = (sSensorLogFormat == SENSOR_LOG_CSV) ? "csv" :
                             (sSensorLogFormat == SENSOR_LOG_TRACK) ? "track" : "text";
      snprintf(getDebugBuffer(), 1024, "Current format: %s\nUsage: sensorlog format <text|csv|track>\n"
               "  text: Human-readable sensor data\n"
               "  csv: Structured CSV data\n"
               "  track: GPS-only compact track (timestamp_ms,lat,lon,alt,speed,sats) with signal loss dedup\n"
               "  WARNING: 'track' also OVERWRITES the sensor mask to GPS-only and persists\n"
               "           it — your previous sensor selection is not recoverable.",
               fmtName);
      return getDebugBuffer();
    }

    String formatType = a.arg(1);
    formatType.toLowerCase();

    if (formatType == "csv") {
      sensorLogApplyFormat(SENSOR_LOG_CSV);
      return "Log format set to CSV (applies to next 'sensorlog start')";
    } else if (formatType == "text") {
      sensorLogApplyFormat(SENSOR_LOG_TEXT);
      return "Log format set to TEXT (applies to next 'sensorlog start')";
    } else if (formatType == "track") {
      sensorLogApplyFormat(SENSOR_LOG_TRACK);
      return "Log format set to TRACK — sensor mask REPLACED with GPS-only and persisted "
             "(prior selection not recoverable). Takes effect immediately, including on a "
             "session already running.";
    } else {
      return "Error: Format must be 'text', 'csv', or 'track'";
    }
  }

  // Handle 'maxsize' subcommand
  if (subCmd == "maxsize") {
    if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
    if (!a.has(1)) {
      snprintf(getDebugBuffer(), 1024, "Current max size: %u bytes\nUsage: sensorlog maxsize <bytes>",
               (unsigned)sSensorLogMaxSize);
      return getDebugBuffer();
    }

    size_t newSize = 0;
    if (!parseIntArg(a.arg(1), 10240, 10485760, newSize)) {
      return "Error: Max size is not a whole number from 10240 to 10485760. Give the size in bytes.";
    }

    sSensorLogMaxSize = newSize;
    setSetting(gSettings.sensorLogMaxSize, (int)newSize);
    snprintf(getDebugBuffer(), 1024, "Max log size set to %u bytes (applies to active logging)",
             (unsigned)sSensorLogMaxSize);
    return getDebugBuffer();
  }

  // Handle 'rotations' subcommand
  if (subCmd == "rotations") {
    if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
    if (!a.has(1)) {
      snprintf(getDebugBuffer(), 1024, "Current rotations: %u\nUsage: sensorlog rotations <count>\n"
                                   "Set to 0 to disable rotation (delete old logs)",
               (unsigned)sSensorLogMaxRotations);
      return getDebugBuffer();
    }

    // 0 deletes the active file at the size cap, so text that is not a number
    // must never be read as 0.
    int count = 0;
    if (!parseIntArg(a.arg(1), 0, 9, count)) {
      return "Error: Rotation count is not a whole number from 0 to 9. "
             "Use 1-9 to keep old logs, 0 to keep none.";
    }

    sSensorLogMaxRotations = (uint8_t)count;
    setSetting(gSettings.sensorLogMaxRotations, count);
    if (count == 0) {
      return "Rotation disabled - old logs will be deleted";
    } else {
      snprintf(getDebugBuffer(), 1024, "Will keep up to %u old log file%s (.1, .2, etc.)",
               count, count > 1 ? "s" : "");
      return getDebugBuffer();
    }
  }

  // Selection policy and persistence stay with the logger for every UI.
  if (subCmd == "sensors") return sensorLogSelectSensors(a);

  // Handle 'interval' subcommand
  if (subCmd == "interval") {
    if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
    if (!a.has(1)) {
      snprintf(getDebugBuffer(), 1024, "Current interval: %lums\nUsage: sensorlog interval <ms> (100-3600000)",
               (unsigned long)sSensorLogIntervalMs);
      return getDebugBuffer();
    }
    uint32_t ms = 0;
    if (!parseIntArg(a.arg(1), 100, 3600000, ms)) {
      return "Error: Interval is not a whole number from 100 to 3600000. "
             "Give the poll interval in milliseconds, for example 5000.";
    }
    sSensorLogIntervalMs = ms;
    setSetting(gSettings.sensorLogIntervalMs, (int)ms);
    snprintf(getDebugBuffer(), 1024, "Sensor log interval set to %lums", (unsigned long)ms);
    return getDebugBuffer();
  }

  // The saved autostart is its own admin row, `sensorlog autostart`; this open
  // row never writes it (see cmd_sensorlog_autostart).
  if (subCmd == "autostart") {
    return "Error: The boot autostart has its own command: sensorlog autostart [on|off] (admin). "
           "Type it with one space between the words.";
  }

  return "Error: Unknown subcommand. Use: start, stop, status, format, maxsize, rotations, sensors, interval, or autostart";
}

// ============================================================================
// R1 Health logging (HardwareOne-local durable vitals capture)
// ============================================================================

#ifndef CAPTURE_HEALTHLOG_DEFAULT
#define CAPTURE_HEALTHLOG_DEFAULT CAPTURE_DIR_SENSORS "/health.csv"
#endif

bool healthLoggingIsActive() {
  return gSettings.healthLoggingEnabled &&
         (sSensorLogMask & LOG_R1) != 0 &&
         gSensorLoggingRunning;
}

// Health logging mine state — polls all four vitals, waits for notifies, logs.
enum : uint8_t { HT_MINE_IDLE = 0, HT_MINE_POLLING, HT_MINE_SETTLE };
static uint8_t  sHtMineState = HT_MINE_IDLE;
static uint8_t  sHtMineCursor = 0;
static uint32_t sHtMineLastMs = 0;
static uint32_t sHtMineLastBurstMs = 0;
static uint32_t sHtMineLastReseekMs = 0;  // ring-down BLE nudge only — not the sample clock
static bool     sHtPageRefreshPending = false;
static uint32_t sHtPageRefreshDueMs = 0;

static uint32_t healthLoggingIntervalMs() {
  int sec = gSettings.healthLoggingPollIntervalSec;
  if (sec < 60) sec = 60;
  if (sec > 86400) sec = 86400;
  return (uint32_t)sec * 1000u;
}

void healthLoggingNotePageRefresh() {
  // Give notify replies ~1.5 s to land, then force a log line.
  sHtPageRefreshPending = true;
  sHtPageRefreshDueMs = millis() + 1500;
}

#if ENABLE_R1_HEALTH
// On-demand refresh (ring poll / web / OLED Poll Now), independent of
// Track. This public action is for the exact DAILY-history profiles (2.2.9,
// 2.3.2.0007/0008) and uses the correlated DAILY+deviceStatus composite. Legacy POINT remains internal to legacy timed
// mining; it is not a fallback for the new Poll Now contract.
enum : uint8_t { HT_OD_IDLE = 0, HT_OD_PROFILE_REFRESH };
static uint8_t  sHtOdState = HT_OD_IDLE;
static G2RingHealthRefreshHandle sHtOdRefresh{};
#endif

bool healthStartPollBurst(void) {
#if ENABLE_R1_HEALTH
  if (!g2RingIsConnected()) return false;
  G2RingHealthRefreshHandle refresh{};
  if (g2RingStartHealthPageRefresh(refresh)) {
    sHtOdRefresh = refresh;
    sHtOdState = HT_OD_PROFILE_REFRESH;
    return true;
  }
  return false;
#else
  return false;
#endif
}

bool healthPollBurstActive(void) {
#if ENABLE_R1_HEALTH
  return sHtOdState != HT_OD_IDLE;
#else
  return false;
#endif
}

const char* buildHealthStatusJson(char* buf, size_t cap, bool* complete) {
  if (complete) *complete = false;
  if (!buf || cap < 3) return "{}";
#if ENABLE_R1_HEALTH
  G2RingTelemetry t = {};
  g2RingGetTelemetry(t);
  G2RingControlStatus control = {};
  g2RingGetControlStatus(control);
  G2RingTransactionStatus healthTx = {};
  G2RingTransactionStatus lowPowerTx = {};
  const bool haveHealthTx = control.healthTransaction.id != 0 &&
      g2RingGetTransactionStatus(control.healthTransaction, healthTx);
  const bool haveLowPowerTx = control.lowPowerTransaction.id != 0 &&
      g2RingGetTransactionStatus(control.lowPowerTransaction, lowPowerTx);
  G2HealthHistorySummary history = {};
  g2HealthHistoryGetSummary(history);
  R1HealthHistoryStoreStatus store = {};
  r1HealthHistoryStoreGetStatus(store);
  const uint32_t nowMs = millis();
  auto observedAgeSec = [nowMs](uint32_t observedAtMs) -> int {
    return observedAtMs == 0 ? -1 : static_cast<int>((nowMs - observedAtMs) / 1000u);
  };
  const char* sleep = history.sleepState == R1_HISTORY_SLEEP_EMPTY ? "empty" :
      (history.sleepState == R1_HISTORY_SLEEP_PRESENT ? "present" : "unknown");
  CompactJson j(buf, cap);
  j.kv("schema", 1)
   .kv("ringConnected", (bool)t.connected)
   .kv("protocolProfile", g2RingProtocolProfileName(control.protocolProfile))
   .kv("protocolProfileKnown", (bool)control.protocolProfileKnown)
   .kv("healthRefreshSupported", g2RingHealthPageRefreshSupported())
   .kv("setupState", g2RingSetupStateName(control.setupState))
   .kv("setupError", g2RingTransactionErrorName(control.setupLastError))
   .kv("hrValid", (bool)t.hrValid)
   .kv("hr", (unsigned)t.hr)
   .kv("hrAgeSec", (int)t.hrAgeSec)
   .kv("hrvValid", (bool)t.hrvValid)
   .kv("hrv", (int)t.hrv)
   .kv("hrvAgeSec", (int)t.hrvAgeSec)
   .kv("spo2Valid", (bool)t.spo2Valid)
   .kv("spo2", (unsigned)t.spo2)
   .kv("spo2AgeSec", (int)t.spo2AgeSec)
   .kv("tempValid", (bool)t.tempValid)
   .kv("tempTenths", (int)t.tempTenths)
   .kv("tempAgeSec", (int)t.tempAgeSec)
   .kv("batteryValid", (bool)t.batteryValid)
   .kv("battery", (unsigned)t.battery)
   .kv("batteryAgeSec", (int)t.batteryAgeSec)
   .kv("wearValid", (bool)t.wearValid)
   .kv("wear", (unsigned)t.wear)
   .kv("wearName", g2RingWearName(t.wearValid, t.wear))
   .kv("wearAgeSec", (int)t.wearAgeSec)
   .kv("chargeValid", (bool)t.chargeValid)
   .kv("charge", g2RingChargeStatusName(t.chargeValid, t.charge))
   .kv("healthCollectionDesired", g2RingDesiredStateName(control.healthDesired))
   .kv("healthCollectionObserved", g2RingObservedStateName(control.healthObserved))
   .kv("healthCollectionPending", (bool)control.healthPending)
   .kv("healthCollectionError", g2RingTransactionErrorName(control.healthLastError))
   .kv("healthCollectionObservedAgeSec", observedAgeSec(control.healthObservedAtMs))
   .kv("healthCollectionTransaction", haveHealthTx
       ? g2RingTransactionStateName(healthTx.state) : "invalid")
   .kv("lowPowerDesired", g2RingDesiredStateName(control.lowPowerDesired))
   .kv("lowPowerObserved", g2RingObservedStateName(control.lowPowerObserved))
   .kv("lowPowerPending", (bool)control.lowPowerPending)
   .kv("lowPowerError", g2RingTransactionErrorName(control.lowPowerLastError))
   .kv("lowPowerObservedAgeSec", observedAgeSec(control.lowPowerObservedAtMs))
   .kv("lowPowerTransaction", haveLowPowerTx
       ? g2RingTransactionStateName(lowPowerTx.state) : "invalid")
   .kv("healthLoggingEnabled", (bool)gSettings.healthLoggingEnabled)
   .kv("healthLoggingActive", healthLoggingIsActive())
   .kv("healthLoggingPollIntervalSec", (unsigned)gSettings.healthLoggingPollIntervalSec)
   .kv("healthLoggingTimedPollSupported", g2RingPointPollingSupported())
   .kv("healthLoggingR1Selected", (bool)((sSensorLogMask & LOG_R1) != 0))
   .kv("healthLoggingWorkerRunning", (bool)gSensorLoggingRunning)
   .kv("healthLoggingAtRest", captureEncryptModeName(gSettings.captureEncryptMode))
   .kv("healthLoggingSessionSealed", (bool)(gSensorLoggingRunning && sensorLogSessionSealedNow()))
   .kv("historyAvailable", (bool)history.available)
   .kv("historyState", r1HealthHistoryFetchStateName(history.fetchState))
   .kv("historyDayStart", (unsigned long)history.dayStart)
   .kv("historyTimezoneMinutes", (int)history.timezoneMinutes)
   .kv("historyLastSuccessEpoch", (unsigned long)history.lastSuccessEpoch)
   .kv("historyLastPartialEpoch", (unsigned long)history.lastPartialEpoch)
   .kv("historyError", (unsigned)history.fetchError)
   .kv("sleepState", sleep)
   .kv("sleepRecordsSupported", g2RingSleepRecordsSupported())
   .kv("sleepRecordCount", (unsigned)history.sleep.count)
   .kv("sleepAsleepSec", (unsigned long)history.sleep.asleepSeconds)
   .kv("sleepFirstStartEpoch", (unsigned long)history.sleep.firstStartEpoch)
   .kv("sleepLastEndEpoch", (unsigned long)history.sleep.lastEndEpoch)
   .kv("sleepAwakeSec", (unsigned long)history.sleep.stageSeconds[R1_SLEEP_STAGE_AWAKE])
   .kv("sleepRemSec", (unsigned long)history.sleep.stageSeconds[R1_SLEEP_STAGE_REM])
   .kv("sleepLightSec", (unsigned long)history.sleep.stageSeconds[R1_SLEEP_STAGE_LIGHT])
   .kv("sleepDeepSec", (unsigned long)history.sleep.stageSeconds[R1_SLEEP_STAGE_DEEP])
   .kv("activityAvailable", (bool)history.activity.available)
   .kv("activityFullDayVerified", (bool)history.activity.fullDayVerified)
   .kv("activityBucketCount", (unsigned)history.activity.bucketCount)
   .kv("activitySteps", (unsigned long)history.activity.steps)
   .kv("activityActiveKcal", (unsigned long)history.activity.activeKcal)
   .kv("activityRestingKcal", (unsigned long)history.activity.restingKcal)
   .kv("activityTotalKcal", (unsigned long)history.activity.totalKcal)
   .kv("historyStoreAvailable", (bool)store.available)
   .kv("historyStorePending", (bool)store.commitPending)
   .kv("historyStoreEncryptionRequired", (bool)store.encryptionRequired)
   .kv("historyStoreEncrypted", (bool)store.lastCommitEncrypted)
   .kv("historyStoreStagedGeneration", (unsigned long)store.stagedGeneration)
   .kv("historyStoreCommittedGeneration", (unsigned long)store.committedGeneration)
   .kv("historyStoreError", r1HealthHistoryStoreErrorName(store.error))
   // Laps on which the store put its file work off because another task held
   // the filesystem lock (this boot). A count, not an error.
   .kv("historyStoreDeferrals", (unsigned long)store.fsBusyDeferrals)
   // Lines a newer firmware added to stored days, skipped (kept on a rewrite).
   .kv("historyStoreUnknownLines", (unsigned long)store.unknownLines);
  if (!j.ok()) {
    snprintf(buf, cap, "{\"schema\":1,\"error\":\"status_overflow\"}");
    return buf;
  }
  if (complete) *complete = true;
  return j.c_str();
#else
  snprintf(buf, cap, "{\"schema\":1,\"featureEnabled\":false}");
  if (complete) *complete = true;
  return buf;
#endif
}

void healthLoggingTick() {
#if ENABLE_R1_HEALTH
  const uint32_t now = millis();
  // The glasses' Health panel feed schedules its ring history refreshes here,
  // beside the timed vitals read below, so ring work is planned in one place.
  g2HealthPushMainTick(sHtMineState != HT_MINE_IDLE);

  // On-demand Health-page refresh → log whenever R1 sensorlog is running
  // (Track or manual `sensorlog sensors r1`), not only on the timed mine.
  if (sHtPageRefreshPending && (long)(now - sHtPageRefreshDueMs) >= 0) {
    sHtPageRefreshPending = false;
    if (gSensorLoggingRunning && (sSensorLogMask & LOG_R1)) {
      sensorLogRequestSample(/*bypassR1Dedup*/ true);
      if (isDebugFlagSet(DEBUG_LOGGER)) {
        DEBUG_LOGGERF("healthlogging: page refresh → sensorlog sample");
      }
    }
  }

  // On-demand exact-profile refresh uses the same generation-bound composite
  // as the lens page.
  if (sHtOdState == HT_OD_PROFILE_REFRESH) {
    G2RingHealthRefreshStatus status{};
    if (!g2RingGetHealthPageRefreshStatus(sHtOdRefresh, status)) {
      sHtOdState = HT_OD_IDLE;
      sHtOdRefresh = G2RingHealthRefreshHandle{};
    } else if (status.completed) {
      sHtOdState = HT_OD_IDLE;
      sHtOdRefresh = G2RingHealthRefreshHandle{};
      if (status.successful || status.partial) {
        healthLoggingNotePageRefresh();
      }
    }
  }

  // The glasses' Health panel feed reuses this timed vitals read while it runs
  // and the right temple is connected, so the panel stays fresh with health
  // logging off; the sample-to-file step below still needs logging on.
  if (!gSettings.healthLoggingEnabled && !g2HealthPushWantsRingData()) {
    sHtMineState = HT_MINE_IDLE;
    return;
  }

  // Mine cadence gate — used both when connected (poll vitals) and when
  // down (nudge BLE once per interval instead of spinning every loop).
  // Elapsed time is unsigned, so a stamp older than 24.9 days still reads as
  // old. `healthlogging interval` renews this stamp from the command task; it
  // is read before the clock, so it can never be ahead of it.
  const uint32_t lastBurstMs = sHtMineLastBurstMs;
  const bool mineDue = (lastBurstMs == 0 ||
      (uint32_t)(millis() - lastBurstMs) >= healthLoggingIntervalMs());

  if (!g2RingIsConnected()) {
    sHtMineState = HT_MINE_IDLE;
    if (mineDue) {
      // Rate-limit the BLE nudge on its OWN clock. Do NOT advance
      // sHtMineLastBurstMs here — logging always starts before the ring
      // connects at boot, and burning the sample clock left a full poll
      // interval of empty sealed stubs (14-byte #HW1ENC files) on every
      // short reboot. When the ring comes up, mineDue must still be true
      // so the first real sample lands within seconds, not +15 min.
      if (sHtMineLastReseekMs == 0 ||
          (uint32_t)(now - sHtMineLastReseekMs) >= healthLoggingIntervalMs()) {
        sHtMineLastReseekMs = now;
        // Non-blocking: schedules connectSaved on the next bleAutoReconnectTick.
        // Respects user ring disconnect; works even if bleautoreconnect is off
        // (one-shot). With autoReconnect on, drop recovery continues via backoff.
        // Only health logging asks for this: when the glasses' Health panel
        // feed is the only reason this read runs, the ring's own reconnect
        // settings decide.
        if (gSettings.healthLoggingEnabled) blePeerRequestReseek(BLE_PEER_R1_RING);
        if (isDebugFlagSet(DEBUG_LOGGER)) {
          DEBUG_LOGGERF("healthlogging: mine due but ring down — %s",
                        gSettings.healthLoggingEnabled ? "requested BLE reseek"
                                                       : "panel feed only, no reseek");
        }
      }
    }
    return;
  }

  if (!g2RingPointPollingSupported()) {
    // Health logging must not manufacture a successful point-poll cycle on a
    // profile whose point query/ingestion contract is unproven.
    sHtMineState = HT_MINE_IDLE;
    return;
  }

  if (g2HealthPageIsActive()) {
    // Don't start/continue timed mine over the lens poller.
    return;
  }

  if (sHtMineState == HT_MINE_IDLE) {
    if (mineDue) {
      sHtMineState = HT_MINE_POLLING;
      sHtMineCursor = 0;
      sHtMineLastMs = 0;
      if (isDebugFlagSet(DEBUG_LOGGER)) {
        DEBUG_LOGGERF("healthlogging: timed mine start (interval=%us)",
                      (unsigned)gSettings.healthLoggingPollIntervalSec);
      }
    }
    return;
  }

  if (sHtMineState == HT_MINE_POLLING) {
    if (sHtMineLastMs == 0 || (uint32_t)(now - sHtMineLastMs) >= 700) {
      (void)g2RingPollVital(sHtMineCursor);
      sHtMineCursor++;
      sHtMineLastMs = now;
      if (sHtMineCursor >= 4) {
        sHtMineState = HT_MINE_SETTLE;
        sHtMineLastMs = now;
      }
    }
    return;
  }

  if (sHtMineState == HT_MINE_SETTLE) {
    if ((uint32_t)(now - sHtMineLastMs) >= 1500) {
      sHtMineLastBurstMs = now;
      sHtMineState = HT_MINE_IDLE;
      if (gSensorLoggingRunning && (sSensorLogMask & LOG_R1)) {
        sensorLogRequestSample(/*bypassR1Dedup*/ true);
        if (isDebugFlagSet(DEBUG_LOGGER)) {
          DEBUG_LOGGERF("healthlogging: timed mine → sensorlog sample");
        }
      }
    }
  }
#else
  (void)0;
#endif
}

// Inverse of shapeSessionPath: recover the configured BASE path from a
// shaped one. Strips the session subfolder (YYYY-MM-DD/ or boot-N/) from the
// dir and the session stamp (-YYYY-…, -bootN-…, and any -V variant digit —
// variants always follow the date, so the date strip swallows them) from the
// basename. A no-op for manual literal paths. Used to persist the base into
// settings and by the tick rollover to re-shape from scratch.
static String stripSessionShaping(String path) {
  // Split dir / basename / extension.
  int lastSlash = path.lastIndexOf('/');
  int lastDot = path.lastIndexOf('.');
  String dir = (lastSlash >= 0) ? path.substring(0, lastSlash + 1) : CAPTURE_DIR_SENSORS "/";
  String baseName = (lastSlash >= 0) ? path.substring(lastSlash + 1) : path;
  String ext = "";
  if (lastDot > lastSlash && lastDot > 0) {
    ext = path.substring(lastDot);
    baseName = baseName.substring(0, baseName.lastIndexOf('.'));
  }

  // Strip a prior session subfolder from the dir (idempotency: a shaped
  // path fed back in must not nest date-in-date). dir always ends with '/';
  // look at its last component.
  if (dir.length() > 1) {
    int tailStart = dir.lastIndexOf('/', dir.length() - 2);
    if (tailStart >= 0) {
      String comp = dir.substring(tailStart + 1, dir.length() - 1);
      bool isDate = comp.length() == 10 && comp.charAt(4) == '-' &&
                    comp.charAt(7) == '-' && isdigit(comp.charAt(0)) &&
                    isdigit(comp.charAt(1)) && isdigit(comp.charAt(2)) &&
                    isdigit(comp.charAt(3));
      bool isBoot = comp.startsWith("boot-") && comp.length() > 5;
      if (isDate || isBoot) dir = dir.substring(0, tailStart + 1);
    }
  }

  // Strip any existing timestamp suffixes from baseName to prevent double-timestamping.
  // Timestamps start with "-YYYY-" (e.g. "-2026-04-04T...") or "-boot".
  // Scan forward for the first such pattern rather than looking at the last segment,
  // because the last segment is often just the seconds ("02") which has no T or boot.
  {
    int stripAt = -1;
    for (int i = 0; i < (int)baseName.length() - 5; i++) {
      if (baseName.charAt(i) == '-') {
        // Check for "-YYYY-" (4 digits followed by another dash)
        if (isdigit(baseName.charAt(i+1)) && isdigit(baseName.charAt(i+2)) &&
            isdigit(baseName.charAt(i+3)) && isdigit(baseName.charAt(i+4)) &&
            baseName.charAt(i+5) == '-') {
          stripAt = i;
          break;
        }
        // Check for "-boot"
        if (baseName.length() > (size_t)(i + 4) &&
            baseName.charAt(i+1) == 'b' && baseName.charAt(i+2) == 'o' &&
            baseName.charAt(i+3) == 'o' && baseName.charAt(i+4) == 't') {
          stripAt = i;
          break;
        }
      }
    }
    if (stripAt > 0) baseName = baseName.substring(0, stripAt);
  }

  return dir + baseName + ext;
}

// Shape a configured capture path into this session's on-disk path:
//   1. split dir / basename / extension
//   2. strip any prior session-timestamp suffix from the basename AND any
//      prior session subfolder (YYYY-MM-DD/ or boot-N/) from the dir, so a
//      previously shaped path fed back through settings can't nest
//   3. pick this session's subfolder under the capture dir: YYYY-MM-DD/
//      when the clock is synced, boot-NNNNNN/ otherwise (zero-padded so
//      lexical order = boot order in every file browser)
//   4. append the per-session stamp: -YYYY-MM-DDTHH-MM-SS, or -bootN-ms —
//      the (bootN, ms) form is exactly what System_TimeAnchors retro-dates
//      into a YYYY-MM-DD/ folder once this boot (or a later one) learns
//      real time.
// Keeps big capture folders G2-browsable: the lens list pages per folder,
// and one day (or one dark boot) is one folder instead of one flat pile.
static String shapeSessionPath(String path) {
  // Normalize to the base first so shaping is idempotent for any input.
  path = stripSessionShaping(path);
  int lastSlash = path.lastIndexOf('/');
  int lastDot = path.lastIndexOf('.');
  String dir = (lastSlash >= 0) ? path.substring(0, lastSlash + 1) : CAPTURE_DIR_SENSORS "/";
  String baseName = (lastSlash >= 0) ? path.substring(lastSlash + 1) : path;
  String ext = "";
  if (lastDot > lastSlash && lastDot > 0) {
    ext = path.substring(lastDot);
    baseName = baseName.substring(0, baseName.lastIndexOf('.'));
  }

  // Session subfolder + filename. Clock::isSynced replaces the old raw
  // "now > 1609459200" epoch compare (same year>=2020 heuristic, one home).
  char sub[20];
  char stamp[32];
  if (Clock::isSynced()) {
    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    strftime(sub, sizeof(sub), "%Y-%m-%d", &timeinfo);
    if (sSensorLogFormat == SENSOR_LOG_CSV) {
      // Per-day file: every CSV session that day appends to the same file so
      // the day graphs as one continuous series (rows carry epoch-ms).
      // Header compatibility across sessions is resolveSessionTarget's job.
      snprintf(stamp, sizeof(stamp), "%s", sub);
    } else {
      // TEXT/TRACK stay one-file-per-session: TEXT rows are prose logs and
      // a TRACK is one GPS journey — day-merging them buys nothing.
      strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H-%M-%S", &timeinfo);
    }
  } else {
    // No valid time — boot counter + ms keep sessions ordered across power
    // cycles; System_TimeAnchors promotes these once time is learned, and a
    // running CSV session rolls onto the day file the moment the clock syncs.
    snprintf(sub, sizeof(sub), "boot-%06lu", (unsigned long)gBootCounter);
    snprintf(stamp, sizeof(stamp), "boot%lu-%lu",
             (unsigned long)gBootCounter, millis());
  }

  // e.g. /logging_captures/sensors/2026-07-27/health-2026-07-27.csv   (CSV day file)
  //      /logging_captures/sensors/2026-07-27/sensors-2026-07-27T14-30-00.txt
  //  or  /logging_captures/sensors/boot-000123/health-boot123-45678.csv
  char pathBuf[256];
  snprintf(pathBuf, sizeof(pathBuf), "%s%s/%s-%s%s", dir.c_str(), sub,
           baseName.c_str(), stamp, ext.c_str());
  return String(pathBuf);
}

#if ENABLE_R1_HEALTH
static const char* healthLoggingRestartWithCurrentMask() {
  // Stop then start so CSV headers match the new mask.
  if (gSensorLoggingRunning) {
    sensorLogMarkStopped();
  }
  String path = gSettings.sensorLogPath;
  if (path.length() == 0 || path.charAt(0) != '/') path = CAPTURE_HEALTHLOG_DEFAULT;
  // Same per-session subfolder + timestamp shaping as sensorLogAutoStart —
  // previously this start path wrote the bare configured file (health.csv)
  // with no timestamp at all, diverging from boot-time sessions.
  path = shapeSessionPath(path);
  uint32_t interval = sSensorLogIntervalMs;
  if (interval < 100) interval = 5000;
  return sensorLogStart(path, sensorLogClampInterval(interval));
}

static const char* healthLoggingSet(bool on) {
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";

  // A refused restart leaves the change made here in place and the previous
  // session stopped; the reply says so and carries the logger's reason. The
  // reason is copied first because it can sit in the debug buffer itself.
  auto restartRefused = [](const char* state, const char* result, const char* next) -> const char* {
    char reason[200];
    snprintf(reason, sizeof(reason), "%s", result ? commandReplyReason(result) : "no reason given");
    const size_t length = strlen(reason);
    if (length > 0 && reason[length - 1] == '.') reason[length - 1] = '\0';
    snprintf(getDebugBuffer(), 1024, "Error: %s (%s). %s", state, reason, next);
    return getDebugBuffer();
  };

  if (on) {
    setSetting(gSettings.healthLoggingEnabled, true);
    // Capture BEFORE the OR: the "already logging" shortcut below must only
    // fire when R1 was ALREADY in the mask. Otherwise `healthlogging on` during
    // a running non-R1 CSV session mutates the mask live and every later row
    // gains 7 R1 columns under the old header — permanent misalignment inside
    // a long-lived day file. Newly-added R1 → fall through to the restart.
    const bool hadR1 = (sSensorLogMask & LOG_R1) != 0;
    sSensorLogMask = (uint8_t)(sSensorLogMask | LOG_R1);
    setSetting(gSettings.sensorLogMask, (int)sSensorLogMask);

    // Health logging owns the per-day CSV shape (midnight roll, sync-flip roll,
    // one continuous file). TEXT is one-file-per-session; TRACK is GPS-only.
    // Coerce both so Track can't leave a pile of sealed stubs.
    const bool coercedFormat = (sSensorLogFormat != SENSOR_LOG_CSV);
    if (coercedFormat) {
      sSensorLogFormat = SENSOR_LOG_CSV;
      setSetting(gSettings.sensorLogFormat, (int)SENSOR_LOG_CSV);
    }

    // Prefer the health capture path when starting a health-owned session.
    if (gSettings.sensorLogPath.length() == 0 ||
        gSettings.sensorLogPath.indexOf("health") < 0) {
      setSetting(gSettings.sensorLogPath, String(CAPTURE_HEALTHLOG_DEFAULT));
    }

    // Resume after reboot.
    setSetting(gSettings.sensorLogAutoStart, true);

    // Kick an immediate mine burst (don't wait a full poll interval).
    sHtMineLastBurstMs = 0;
    sHtMineLastReseekMs = 0;
    sHtMineState = HT_MINE_IDLE;

    if (gSensorLoggingRunning && hadR1 && !coercedFormat) {
      // Already logging WITH R1 already in the mask and already CSV — nothing
      // more to do. (If R1 was just added, or format was coerced from TEXT/
      // TRACK, fall through to the restart so the day-file header matches.)
      snprintf(getDebugBuffer(), 1024,
               "SUCCESS: Health logging ON (already logging → %s)",
               gSensorLogPath.c_str());
      return getDebugBuffer();
    }

    const char* result = healthLoggingRestartWithCurrentMask();
    if (commandReplyConfirms(result)) {
      snprintf(getDebugBuffer(), 1024,
               "SUCCESS: Health logging ON — logging R1 vitals to %s",
               gSensorLogPath.c_str());
      return getDebugBuffer();
    }
    return restartRefused("Health logging is switched on, but the log did not start", result,
                          "Fix that, then run 'healthlogging on' again.");
  }

  // Off
  setSetting(gSettings.healthLoggingEnabled, false);
  sSensorLogMask = (uint8_t)(sSensorLogMask & (uint8_t)~LOG_R1);
  setSetting(gSettings.sensorLogMask, (int)sSensorLogMask);
  sHtMineState = HT_MINE_IDLE;
  sHtPageRefreshPending = false;

  if (!gSensorLoggingRunning) {
    return "SUCCESS: Health logging OFF";
  }

  if (sSensorLogMask == 0) {
    sensorLogMarkStopped();
    setSetting(gSettings.sensorLogAutoStart, false);
    systemEventPost(SYSEVT_SENSOR_STOPPED, "Logging");
    return "SUCCESS: Health logging OFF — sensor logging stopped";
  }

  // Other sensors still selected — restart so CSV headers drop R1 columns.
  const char* result = healthLoggingRestartWithCurrentMask();
  if (commandReplyConfirms(result)) {
    return "SUCCESS: Health logging OFF — R1 removed; other sensors still logging";
  }
  return restartRefused("Health logging is off, but sensor logging did not restart for the other sensors",
                        result, "Run 'sensorlog start <file>' again.");
}

const char* cmd_healthlogging(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  CommandArgs a(argsInput);
  if (!a.has(0)) {
    snprintf(getDebugBuffer(), 1024,
             "Health logging: %s\n"
             "  logging=%s  mask_r1=%s  setting=%s  poll=%us\n"
             "Usage: healthlogging <on|off|toggle|status|interval [sec]>",
             healthLoggingIsActive() ? "ACTIVE" : "inactive",
             gSensorLoggingRunning ? "running" : "stopped",
             (sSensorLogMask & LOG_R1) ? "yes" : "no",
             gSettings.healthLoggingEnabled ? "on" : "off",
             (unsigned)gSettings.healthLoggingPollIntervalSec);
    return getDebugBuffer();
  }
  String sub = a.arg(0); sub.toLowerCase();
  if (sub != "status" && !currentExecIsAdmin()) return kCommandReplyLoggingAdminRequired;
  if (sub == "status") {
    snprintf(getDebugBuffer(), 1024,
             "Health logging: %s (setting=%s, r1_mask=%s, logging=%s, poll=%us, path=%s)",
             healthLoggingIsActive() ? "ACTIVE" : "inactive",
             gSettings.healthLoggingEnabled ? "on" : "off",
             (sSensorLogMask & LOG_R1) ? "yes" : "no",
             gSensorLoggingRunning ? "running" : "stopped",
             (unsigned)gSettings.healthLoggingPollIntervalSec,
             gSensorLogPath.length() ? gSensorLogPath.c_str() : "(none)");
    return getDebugBuffer();
  }
  if (sub == "interval") {
    if (!a.has(1)) {
      snprintf(getDebugBuffer(), 1024,
               "Health logging poll interval: %u sec (min 60, max 86400)\n"
               "Usage: healthlogging interval <seconds>",
               (unsigned)gSettings.healthLoggingPollIntervalSec);
      return getDebugBuffer();
    }
    int sec = 0;
    if (!parseIntArg(a.arg(1), 60, 86400, sec)) {
      return "Error: Interval is not a whole number from 60 to 86400. Give the poll interval in seconds.";
    }
    setSetting(gSettings.healthLoggingPollIntervalSec, sec);
    // Reschedule next mine from now so a shorter interval takes effect promptly.
    sHtMineLastBurstMs = millis();
    snprintf(getDebugBuffer(), 1024,
             "SUCCESS: Health logging poll interval set to %d sec (%d min)",
             sec, sec / 60);
    return getDebugBuffer();
  }
  if (argIsOn(sub))  return healthLoggingSet(true);
  if (argIsOff(sub)) return healthLoggingSet(false);
  if (sub == "toggle") return healthLoggingSet(!gSettings.healthLoggingEnabled);
  return "Error: Usage: healthlogging <on|off|toggle|status|interval [sec]>";
}

// Stitch several health/sensor TEXT captures into one file (gpstrackmerge twin).
// Args: "<output>" "<in1>" "<in2>" ... — bare output names land under
// /logging_captures/sensors/. Newline boundary after each input.
const char* cmd_healthlogmerge(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  if (a.count() < 2) {
    return "Error: invalid arguments — Usage: healthlogmerge \"<output>\" \"<in1>\" \"<in2>\" [...] "
           "(output first, then inputs in stitch order; max 9 inputs)";
  }
  // The parser stops at ten tokens (1 output + 9 inputs); text left after the
  // tenth is an input that would be dropped without a word.
  if (a.count() == 10 && a.remaining(9).length() > 0) {
    return "Error: Too many inputs. Merge at most 9 files per call.";
  }

  String outName;
  const char* qerr = requireQuotedToken(a, 0, outName);
  if (qerr) return qerr;
  String outPath = outName;
  if (!outPath.startsWith("/")) outPath = String(CAPTURE_DIR_SENSORS) + "/" + outPath;
  if (!(outPath.endsWith(".csv") || outPath.endsWith(".log") || outPath.endsWith(".txt")))
    outPath += ".csv";

  String normalizedOutput;
  if (!normalizeFsPath(outPath, normalizedOutput)) return "Error: invalid output path";
  outPath = normalizedOutput;
  if (outPath != normalizedOutput) return "Error: output path allocation failed";
  String temporary = outPath;
  String backup = outPath;
  if (temporary.length() != outPath.length() || !temporary.concat(".tmp") ||
      backup.length() != outPath.length() || !backup.concat(".bak"))
    return "Error: output path allocation failed";

  const AuthContext& ctx    = currentAuthContext();
  // SCOPED: the unscoped overload leaves ctx.scope empty, pathWithinScope then
  // returns true unconditionally, and permsForRole hands back rule.systemPerms
  // — PERM_ALL on /system/sys_logs/ where admins are PERM_READ. This command is
  // requiresAdmin and coerces .log through untouched, so unscoped it let an
  // admin truncate command-audit.log and report success.
  const AuthContext  sysCtx = VFS::systemAuth(VFS::captureScopeFor(outPath), "health.stitch");
  FsLockGuard fsGuard("healthlogmerge");

  for (int i = 1; i < a.count(); i++) {
    String requested, in;
    const char* e = requireQuotedPath(a, i, requested);
    if (e) return e;
    if (!normalizeFsPath(requested, in)) return "Error: input not found (invalid path)";
    if (in == outPath) return "Error: an input file is the same as the output";
    if (in == temporary || in == backup) return "Error: input conflicts with output staging paths";
    if (!VFS::existsGuarded(in, ctx)) {
      snprintf(buf, 1024, "Error: input not found: %s", in.c_str());
      return buf;
    }
  }

  // Keep output and its staging files inside the authorized capture tree.
  if (!VFS::pathInCaptureTree(outPath)) {
    snprintf(buf, 1024,
             "Error: output must be inside %s (or its /sd mirror) — got %s",
             VFS::Scopes::CAPTURES, outPath.c_str());
    return buf;
  }

  VFS::mkdirGuarded("/logging_captures", sysCtx);
  VFS::mkdirGuarded(CAPTURE_DIR_SENSORS, sysCtx);

  // A temporary already at this name is the leftover of an interrupted run:
  // this command owns the name and holds the filesystem lock for its whole
  // run, so "w" simply truncates it. The previous output stays until promotion.
  File out = VFS::openGuarded(temporary, "w", sysCtx, true);
  if (!out || out.isDirectory()) {
    if (out) out.close();
    VFS::removeGuarded(temporary, sysCtx);
    snprintf(buf, 1024,
             "Error: cannot create output: %s (parent missing, filesystem full, "
             "or path not writable)", outPath.c_str());
    return buf;
  }

  unsigned long totalBytes = 0;
  int filesDone = 0;
  int sealedState = -1;  // -1 unset; else 0/1 — all inputs must match
  for (int i = 1; i < a.count(); i++) {
    String requested, in;
    requireQuotedPath(a, i, requested);
    if (!normalizeFsPath(requested, in)) {
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      return "Error: input path unavailable";
    }
    File f = VFS::openGuarded(in, "r", ctx);
    if (!f || f.isDirectory()) {
      if (f) f.close();
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024, "Error: cannot open input: %s", in.c_str());
      return buf;
    }
    // Byte-concatenation of SEALED captures is still a valid sealed stream
    // (rows are independently sealed; viewers tolerate mid-file magic/header
    // lines). Mixing sealed and plaintext inputs, however, yields a file
    // whose first line lies about the rest — refuse it.
    const bool fSealed = captureCryptoLooksSealed(f);
    if (sealedState < 0) {
      sealedState = fSealed ? 1 : 0;
    } else if ((int)fSealed != sealedState) {
      f.close();
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024,
               "Error: cannot stitch sealed and plaintext captures together — "
               "decrypt the sealed input first with capturecrypt export (%s)",
               in.c_str());
      return buf;
    }
    uint8_t lastByte = (uint8_t)'\n';
    const size_t expectedInputBytes = f.size() - f.position();
    const unsigned long beforeCopy = totalBytes;
    bool copied = copyFileContents(f, out, totalBytes, lastByte) &&
                  totalBytes - beforeCopy == expectedInputBytes;
    f.close();
    if (copied && lastByte != (uint8_t)'\n') {
      copied = out.write((uint8_t)'\n') == 1;
      if (copied) totalBytes++;
    }
    if (!copied) {
      out.close();
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024, "Error: write failed (filesystem full?) after %lu bytes to %s",
               totalBytes, outPath.c_str());
      return buf;
    }
    filesDone++;
  }
  out.flush();
  const bool complete = !out.getWriteError() && out.size() == totalBytes;
  out.close();
  if (!complete || !VFS::replaceFileGuarded(temporary, outPath, sysCtx)) {
    VFS::removeGuarded(temporary, sysCtx);
    snprintf(buf, 1024, "Error: could not complete output: %s (check .bak on SD after a failed restore)", outPath.c_str());
    return buf;
  }

  snprintf(buf, 1024,
           "Stitched %d files into %s (%lu bytes)",
           filesDone, outPath.c_str(), totalBytes);
  return buf;
}
#endif  // ENABLE_R1_HEALTH — cmd_healthlogging + cmd_healthlogmerge

// ============================================================================
// capturecrypt — at-rest sealing mode, status, and plaintext export
// (docs/HEALTH_AT_REST_ENCRYPTION_PLAN.md). Deliberately NOT gated on
// ENABLE_R1_HEALTH: mode "all" seals non-ring captures too.
// ============================================================================
const char* cmd_capturecrypt(const String& argsInput) {
  RETURN_VALID_IF_VALIDATE_CSTR();
  if (!ensureDebugBuffer()) return "Error: Debug buffer unavailable";
  char* buf = getDebugBuffer();

  CommandArgs a(argsInput);
  String sub = a.has(0) ? a.arg(0) : String();
  sub.toLowerCase();

  if (sub.length() == 0 || sub == "status") {
    snprintf(buf, 1024,
             "Capture at-rest encryption on flash: %s\n"
             "  On the card every capture is sealed, whatever this mode says\n"
             "  Key: %s\n"
             "  Active session: %s\n"
             "  Sealed files keep their names — '#HW1ENC' on line 1 is the mark",
             captureEncryptModeName(gSettings.captureEncryptMode),
             captureCryptoKeyReady()
                 ? "present (NVS)"
                 : "not yet minted (created on first sealed session)",
             !gSensorLoggingRunning ? "none"
                                    : (sensorLogSessionSealedNow() ? "sealed" : "plaintext"));
    return buf;
  }

  // Word forms for humans; bare 0/1/2 is what the OLED/G2/web settings
  // editors dispatch ("<cmdKey> <int>").
  if (sub == "off" || sub == "health" || sub == "all" ||
      sub == "0" || sub == "1" || sub == "2") {
    const int mode = (sub == "all" || sub == "2")      ? 2
                     : (sub == "health" || sub == "1") ? 1
                                                       : 0;
    setSetting(gSettings.captureEncryptMode, mode);
    snprintf(buf, 1024, "SUCCESS: capture encryption mode = %s%s",
             captureEncryptModeName(mode),
             gSensorLoggingRunning
                 ? " (applies at the next session or day rollover — the active file keeps its mode)"
                 : "");
    return buf;
  }

  if (sub == "export") {
    // Decrypt a sealed capture into a plaintext copy — the deliberate escape
    // hatch for off-device use. Downloads, fileread and ESP-NOW transfers
    // ship sealed bytes, and a peer device cannot open them (the key never
    // leaves this device's NVS), so sharing plaintext is an explicit act.
    if (a.count() < 3)
      return "Error: Usage: capturecrypt export \"<sealed-in>\" \"<plain-out>\"";
    String requestedInput, inPath, outName;
    const char* e1 = requireQuotedPath(a, 1, requestedInput);
    if (e1) return e1;
    if (!normalizeFsPath(requestedInput, inPath)) return "Error: invalid input path";
    const char* e2 = requireQuotedToken(a, 2, outName);
    if (e2) return e2;
    String outPath = outName;
    if (!outPath.startsWith("/")) outPath = String(CAPTURE_DIR_SENSORS) + "/" + outPath;
    String normalizedOutput;
    if (!normalizeFsPath(outPath, normalizedOutput)) return "Error: invalid output path";
    outPath = normalizedOutput;
    if (outPath != normalizedOutput) return "Error: output path allocation failed";
    String temporary = outPath;
    String backup = outPath;
    if (temporary.length() != outPath.length() || !temporary.concat(".tmp") ||
        backup.length() != outPath.length() || !backup.concat(".bak"))
      return "Error: output path allocation failed";

    if (inPath == outPath) return "Error: output is the same as the input";
    if (inPath == temporary || inPath == backup) return "Error: input conflicts with output staging paths";
    if (!VFS::pathInCaptureTree(outPath)) {
      snprintf(buf, 1024,
               "Error: output must be inside %s (or its /sd mirror) — got %s",
               VFS::Scopes::CAPTURES, outPath.c_str());
      return buf;
    }

    const AuthContext& ctx = currentAuthContext();
    const AuthContext sysCtx =
        VFS::systemAuth(VFS::captureScopeFor(outPath), "capcrypt.export");
    FsLockGuard fsGuard("capturecrypt.export");

    File in = VFS::openGuarded(inPath, "r", ctx);
    if (!in || in.isDirectory()) {
      if (in) in.close();
      snprintf(buf, 1024, "Error: cannot open input: %s", inPath.c_str());
      return buf;
    }
    if (!captureCryptoLooksSealed(in)) {
      in.close();
      return "Error: input is not a sealed capture (no #HW1ENC magic on line 1)";
    }
    {
      // A newer release's file is not opened here (its rows are not failures).
      char head[CAPCRYPT_MARK_LINE_MAX];
      const size_t got = in.read(reinterpret_cast<uint8_t*>(head), sizeof(head));
      in.seek(0);
      if (captureCryptoMarkOwner(head, got) == CaptureMarkOwner::Newer) {
        in.close();
        return "Error: input was sealed by a newer firmware; export it there. It is left as it is.";
      }
    }
    // Without this device's key every sealed row would come out as the
    // undecryptable marker, and the reply below would blame another key.
    if (!captureCryptoEnsureKey()) {
      in.close();
      return "Error: This device could not load its capture encryption key (NVS). Retry the export.";
    }
    // A temporary already at this name is the leftover of an interrupted
    // export; this command owns the name under the lock, so "w" truncates it.
    File out = VFS::openGuarded(temporary, "w", sysCtx, true);
    if (!out || out.isDirectory()) {
      if (out) out.close();
      VFS::removeGuarded(temporary, sysCtx);
      in.close();
      snprintf(buf, 1024, "Error: cannot create output: %s", outPath.c_str());
      return buf;
    }

    unsigned long rows = 0, failedRows = 0, lineNo = 0;
    size_t expectedBytes = 0;
    const size_t expectedInputBytes = in.size();
    sealedlog::LineState lineKinds = sealedlog::stateFor(inPath.c_str());
    while (in.available()) {
      const size_t beforeRead = in.position();
      String lineStr = in.readStringUntil('\n');
      if (in.position() == beforeRead) {
        in.close();
        out.close();
        VFS::removeGuarded(temporary, sysCtx);
        return "Error: input read failed during capture export";
      }
      lineNo++;
      // The exported copy is PLAINTEXT — dropping the magic line keeps every
      // probe/viewer from mistaking it for a sealed file.
      // Rows open with the class of the path they are read at, so a sealed
      // file copied from another class (a transcript, a system log) does not
      // export; a plain line where only rows belong comes out as its marker.
      const sealedlog::Line kind = captureCryptoRevealFileLine(inPath.c_str(), lineKinds, lineStr);
      if (kind == sealedlog::Line::Mark) continue;
      if (kind == sealedlog::Line::Row) {
        rows++;
        if (lineStr == CAPCRYPT_UNDECRYPTABLE) failedRows++;
      }
      size_t written = 0;
      expectedBytes += lineStr.length() + 1;
      if (!writeLineChecked(out, (const uint8_t*)lineStr.c_str(), lineStr.length(), written)) {
        in.close();
        out.close();
        VFS::removeGuarded(temporary, sysCtx);
        snprintf(buf, 1024,
                 "Error: write failed (filesystem full?) at line %lu of %s",
                 lineNo, outPath.c_str());
        return buf;
      }
    }
    const bool inputComplete = in.position() == expectedInputBytes;
    in.close();
    out.flush();
    const bool complete = inputComplete && !out.getWriteError() && out.size() == expectedBytes;
    out.close();
    // Nothing readable came out: keep the previous export instead of replacing
    // it with a file of markers.
    if (complete && rows > 0 && failedRows == rows) {
      VFS::removeGuarded(temporary, sysCtx);
      return "Error: No row could be decrypted: the file was sealed with another key, or it was moved "
             "(rows open only where the kind of file they were sealed for lives). "
             "Export it on the device that recorded it, from where it was written.";
    }
    if (!complete || !VFS::replaceFileGuarded(temporary, outPath, sysCtx)) {
      VFS::removeGuarded(temporary, sysCtx);
      snprintf(buf, 1024, "Error: could not complete output: %s (check .bak on SD after a failed restore)", outPath.c_str());
      return buf;
    }
    snprintf(buf, 1024,
             "SUCCESS: exported %s -> %s (%lu rows decrypted, %lu undecryptable)",
             inPath.c_str(), outPath.c_str(), rows - failedRows, failedRows);
    return buf;
  }

  return "Error: unknown subcommand — Usage: capturecrypt [status|off|health|all|export \"<in>\" \"<out>\"]";
}

// ============================================================================
// Command Registry
// ============================================================================

// Columns: name, help, requiresAdmin, handler, usage[, requiresSuperAdmin]
const CommandEntry sensorLoggingCommands[] = {
  { "sensorlog", "Sensor data logging: start, stop, status, format, maxsize, rotations, sensors", false, cmd_sensorlog,
    "Usage: sensorlog <start|stop|status|format|maxsize|rotations|sensors|interval|autostart> [args...]\n"
    "  start <filepath> [interval_ms]: Begin logging (default 5000ms)\n"
    "  stop: Stop logging\n"
    "  status [json]: Show current logging status (json: one JSON object)\n"
    "  format <text|csv|track>: Set log format (default: text)\n"
    "    track = GPS-only compact format with signal loss dedup;\n"
    "            NOTE: also OVERWRITES the sensor mask to GPS-only and persists it\n"
    "  maxsize <bytes>: Set max file size before rotation (default: 256000)\n"
    "  rotations <count>: Old generations to keep (1-9). 0 = DELETE the active\n"
    "                     file at the size cap, losing the current day (default: 3)\n"
    "  sensors <thermal|tof|imu|gamepad|apds|gps|presence|r1|all|none>: Select sensors to log\n"
    "  sensors toggle <sensor>: Toggle one sensor in the current selection\n"
    "  interval <ms>: Set poll interval 100-3600000 (default 5000)\n"
    "  autostart [on|off]: Auto-start logging on boot (bare = toggle; admin)" },
  { "sensorlog autostart", "Auto-start sensor logging on boot with the last-used parameters (saved).", true,
    cmd_sensorlog_autostart, "Usage: sensorlog autostart [on|off]  (bare = toggle)" },
  { "capturecrypt", "Capture at-rest encryption: status, mode (off/health/all), plaintext export", true, cmd_capturecrypt,
    "Usage: capturecrypt [status|off|health|all|export \"<in>\" \"<out>\"]\n"
    "  Sealed sessions write '#HW1ENC' on line 1 + per-row ciphertext; filenames\n"
    "  don't change. The mode is for captures on flash: health seals sessions\n"
    "  that include the R1 ring (default), all seals every session. A capture\n"
    "  on the SD card is always sealed. Mode changes apply at the next session\n"
    "  or day rollover — a single file is never mixed-mode.\n"
    "  Viewers (fileview, web view, G2/OLED) decrypt for authorized users; raw\n"
    "  downloads, fileread and ESP-NOW transfers ship sealed bytes.\n"
    "  export: write a decrypted copy (inside /logging_captures) for sharing." },
};

const size_t sensorLoggingCommandsCount = sizeof(sensorLoggingCommands) / sizeof(sensorLoggingCommands[0]);

// HardwareOne's local R1 health logging — its own gated command module, so the
// family is absent on a build without the feature. Lives here because the
// handlers are built on this file's sensor-logging machinery. The ring's own
// data (vitals, poll, history) is the `ring` module in G2_Ring.cpp. Clients
// learn the feature is missing from the FeatureRegistry `r1health` row.
#if ENABLE_R1_HEALTH
const CommandEntry healthCommands[] = {
  { "healthlogging", "Start/stop local R1 health logging (independent of ring collection)", false, cmd_healthlogging,
    "Usage: healthlogging <on|off|toggle|status|interval [sec]>\n"
    "  on: enable LOG_R1, force format=CSV, start under /logging_captures/sensors/, persist for boot\n"
    "      (one dated per-day file when the clock is set, boot-<N>/ until sync then roll)\n"
    "  off: remove LOG_R1; stop logging if no other sensors remain\n"
    "  interval <sec>: timed POINT poll interval for ring firmware 2.2.7 (default 900 = 15 min)\n"
    "  On 2.2.9 and 2.3.2, logging is passive/on-demand and records Poll Now refreshes; it sends no timed POINT query\n"
    "  R1-only sessions write only after an accepted poll or refresh\n"
    "  This does not change the ring's health-collection privacy setting." },
  { "healthlogmerge", "Byte-concatenate sensor logs in the given order: \"<out>\" \"<in1>\" \"<in2>\" ...", true, cmd_healthlogmerge,
    "Usage: healthlogmerge \"<output>\" \"<in1>\" \"<in2>\" [...]\n"
    "  OUTPUT FIRST — arg 0 is TRUNCATED. Inputs follow, in the order you want them.\n"
    "  Bare output name → /logging_captures/sensors/; INPUTS need a full path.\n"
    "  Extensionless output gets .csv appended even for TEXT inputs.\n"
    "  Concatenation is byte-exact: CSV inputs keep their header lines mid-file,\n"
    "  rows are NOT time-ordered, and mixing formats/sensor masks yields\n"
    "  an unparseable result. Max 9 inputs (argument limit)." },
};

const size_t healthCommandsCount = sizeof(healthCommands) / sizeof(healthCommands[0]);
#endif  // ENABLE_R1_HEALTH

// Registration handled by kCommandModules[] in System_Utils.cpp

// ============================================================================
// Settings Module Registration
// ============================================================================

// Columns: jsonKey, type, valuePtr, intDefault, floatDefault, stringDefault, minVal, maxVal, label, options[, isSecret[, group, cmdKey]]
static const SettingEntry kSensorLogSettingEntries[] = {
  { "sensorLogAutoStart",    SETTING_BOOL,   &gSettings.sensorLogAutoStart,    0, 0, nullptr, 0, 1,       "Auto-start logging after boot", nullptr, false, nullptr, "sensorlog autostart" },
#if ENABLE_R1_HEALTH
  { "healthLoggingEnabled", SETTING_BOOL, &gSettings.healthLoggingEnabled, 0, 0, nullptr, 0, 1, "Health logging", nullptr, false, nullptr, "healthlogging" },
  { "healthLoggingPollIntervalSec", SETTING_INT, &gSettings.healthLoggingPollIntervalSec, 900, 0, nullptr, 60, 86400, "Health logging poll interval (sec)", nullptr, false, nullptr, "healthlogging interval" },
#endif
#if ENABLE_BLUETOOTH && ENABLE_G2_GLASSES
#if ENABLE_R1_HEALTH
  // Stock G2 Health panel feed (G2_HealthPush.cpp); the commands are the only writers.
  { "g2HealthPanelFeed", SETTING_BOOL, &gSettings.g2HealthPanelFeed, 1, 0, nullptr, 0, 1, "Glasses Health panel feed", nullptr, false, nullptr, "ring panel feed" },
  { "g2HealthPanelHistoryMin", SETTING_INT, &gSettings.g2HealthPanelHistoryMin, 30, 0, nullptr, 10, 1440, "Glasses Health panel history refresh (min)", nullptr, false, nullptr, "ring panel history" },
  // Its insights page (G2_HealthInsights.cpp); the commands are the only writers.
  { "g2HealthInsightsFeed", SETTING_BOOL, &gSettings.g2HealthInsightsFeed, 1, 0, nullptr, 0, 1, "Glasses Health insights page", nullptr, false, nullptr, "ring insights feed" },
  { "g2HealthInsightsDays", SETTING_INT, &gSettings.g2HealthInsightsDays, 3, 0, nullptr, 1, 7, "Glasses Health insights window (days)", nullptr, false, nullptr, "ring insights days" },
#endif
  // Stock G2 stock widget fed with system metrics (G2_StockFeed.cpp); the
  // commands are the only writers. Off by default in every build for now.
  { "g2StockFeed", SETTING_BOOL, &gSettings.g2StockFeed, 0, 0, nullptr, 0, 1, "Glasses stock widget feed (system metrics)", nullptr, false, nullptr, "g2 stats feed" },
  { "g2StockIntervalSec", SETTING_INT, &gSettings.g2StockIntervalSec, 60, 0, nullptr, 30, 3600, "Glasses stock widget feed interval (sec)", nullptr, false, nullptr, "g2 stats interval" },
  { "g2StockMetrics", SETTING_STRING, &gSettings.g2StockMetrics, 0, 0, "CPU,HEAP,PSRM,SD,LFS,CLK,LINK,MESH,RING", 0, 0, "Glasses stock widget metrics (in order)", nullptr, false, nullptr, "g2 stats metrics" },
  { "g2StockPad", SETTING_INT, &gSettings.g2StockPad, 0, 0, nullptr, 0, 1, "Glasses stock widget chart padding", "0|Gap,1|Flat", false, nullptr, "g2 stats pad" },
  { "g2StockStepSec", SETTING_INT, &gSettings.g2StockStepSec, 20, 0, nullptr, 10, 60, "Glasses stock widget chart step (sec)", "10|10 s (31 min),20|20 s (1 h 2 min),60|60 s (3 h 5 min)", false, nullptr, "g2 stats step" },
#if ENABLE_G2_QUICKLIST
  // G2 QuickList control rows (G2_QuickList.cpp); the command is the only writer.
  { "g2QuickListFeed", SETTING_BOOL, &gSettings.g2QuickListFeed, 1, 0, nullptr, 0, 1, "Glasses QuickList control rows", nullptr, false, nullptr, "g2 list feed" },
#endif
#endif
#if ENABLE_R1_HEALTH
  // These persisted desires are intentionally read-only in the generic
  // settings UI. Mutations must use G2_Ring's dedicated async setters so a
  // flash write is never mistaken for a ring ACK/readback.
  { "ringHealthCollectionDesired", SETTING_INT, &gSettings.ringHealthCollectionDesired, 0, 0, nullptr, 0, 2, "Ring health collection desired", "0|Preserve,1|Off,2|On", false, nullptr, nullptr, true },
  { "ringLowPowerDesired", SETTING_INT, &gSettings.ringLowPowerDesired, 0, 0, nullptr, 0, 2, "Ring low power desired", "0|Preserve,1|Off,2|On", false, nullptr, nullptr, true },
#endif
  // In every build, like capturecrypt: mode All seals captures without the ring too.
  { "captureEncryptMode", SETTING_INT, &gSettings.captureEncryptMode, 1, 0, nullptr, 0, 2, "Flash capture encryption", "0|Off,1|Health,2|All", false, nullptr, "capturecrypt" },
  { "sensorLogPath", SETTING_STRING, &gSettings.sensorLogPath, 0, 0, CAPTURE_SENSORLOG_DEFAULT, 0, 0, "Log file path", nullptr, false, nullptr, "sensorlogpath" },
  { "sensorLogIntervalMs", SETTING_INT, &gSettings.sensorLogIntervalMs, 5000, 0, nullptr, 100, 3600000, "Poll interval (ms)", nullptr, false, nullptr, "sensorlog interval" },
  { "sensorLogMask", SETTING_INT, &gSettings.sensorLogMask, 0, 0, nullptr, 0, 255, "Sensors to log",
    "bitmask:1|Thermal,2|ToF,4|IMU,8|Gamepad,16|APDS,32|GPS,64|Presence,128|R1 Health", false, nullptr, "sensorlogmask" },
  { "sensorLogFormat", SETTING_INT, &gSettings.sensorLogFormat, 0, 0, nullptr, 0, 2, "Format", "0|Text,1|CSV,2|Track", false, nullptr, "sensorlogformat" },
  { "sensorLogMaxSize", SETTING_INT, &gSettings.sensorLogMaxSize, 256000, 0, nullptr, 10240, 10485760, "Max file size (bytes)", nullptr, false, nullptr, "sensorlog maxsize" },
  { "sensorLogMaxRotations", SETTING_INT, &gSettings.sensorLogMaxRotations, 3, 0, nullptr, 0, 9, "Rotations (old logs to keep)", nullptr, false, nullptr, "sensorlog rotations" }
};

// Columns: name, jsonSection, entries, count, isConnected, description
extern const SettingsModule sensorLogSettingsModule = {
  "sensorlog",
  "logging.sensorlog",
  kSensorLogSettingEntries,
  sizeof(kSensorLogSettingEntries) / sizeof(kSensorLogSettingEntries[0]),
  nullptr,
  "Sensor data logging auto-start and parameters"
};

// ============================================================================
// Auto-Start (called from boot after sensors are initialized)
// ============================================================================

static void sensorLogRestoreSettings() {
  // Restore persisted parameters
  if (gSettings.sensorLogMask > 0) sSensorLogMask = (uint8_t)gSettings.sensorLogMask;
  if (gSettings.sensorLogFormat >= 0 && gSettings.sensorLogFormat <= 2) sSensorLogFormat = (SensorLogFormat)gSettings.sensorLogFormat;
  if (gSettings.sensorLogIntervalMs >= 100) sSensorLogIntervalMs = gSettings.sensorLogIntervalMs;
  if (gSettings.sensorLogMaxSize >= 10240 && gSettings.sensorLogMaxSize <= 10485760)
    sSensorLogMaxSize = (size_t)gSettings.sensorLogMaxSize;
  if (gSettings.sensorLogMaxRotations >= 0 && gSettings.sensorLogMaxRotations <= 9)
    sSensorLogMaxRotations = (uint8_t)gSettings.sensorLogMaxRotations;
}

const char* sensorLogStartConfiguredSession() {
  // Manual setup must fail without overwriting a live or disabled session.
  if (const char* error = sensorLogStartError()) return error;
  sensorLogRestoreSettings();

  String path = gSettings.sensorLogPath;
  if (path.length() == 0 || path.charAt(0) != '/') {
    path = CAPTURE_SENSORLOG_DEFAULT;
  }
  return sensorLogStart(shapeSessionPath(path), sensorLogClampInterval(sSensorLogIntervalMs));
}

void sensorLogAutoStart() {
  // Boot decides whether to call this (the autostart setting, or a session a
  // RAM flush interrupted), so the autostart setting is not tested here.
  if (gSensorLoggingRunning) return;  // Already running

  sensorLogRestoreSettings();

  if (gSettings.healthLoggingEnabled) {
    sSensorLogMask = (uint8_t)(sSensorLogMask | LOG_R1);
    // Match healthLoggingSet: health logging always resumes as CSV so dark-boot /
    // sync-flip / midnight roll produce one day file instead of TEXT stubs.
    if (sSensorLogFormat != SENSOR_LOG_CSV) {
      sSensorLogFormat = SENSOR_LOG_CSV;
      setSetting(gSettings.sensorLogFormat, (int)SENSOR_LOG_CSV);
    }
    if (gSettings.sensorLogPath.length() == 0 || gSettings.sensorLogPath.indexOf("health") < 0) {
      // Keep a stable health path for resumed sessions (timestamp appended below).
      // This is a boot-time settings repair, not just a local path fallback:
      // persist it so every later reboot starts from the same canonical base.
      setSetting(gSettings.sensorLogPath, String(CAPTURE_HEALTHLOG_DEFAULT));
    }
  }

  if (sSensorLogMask == 0) {
    broadcastOutput("[sensorlog] Auto-start skipped: no sensors selected");
    return;
  }

  String path = gSettings.sensorLogPath;
  if (path.length() == 0 || path.charAt(0) != '/') {
    path = CAPTURE_SENSORLOG_DEFAULT;
  }

  // Session subfolder + timestamp shaping (shared with healthlogging starts).
  path = shapeSessionPath(path);

  // Share the command's start operation directly: paths stay literal even
  // when they contain spaces or quotes, and all validation/space checks run.
  BROADCAST_PRINTF("[sensorlog] Auto-start: sensorlog start %s %d", path.c_str(), (int)sSensorLogIntervalMs);
  const char* result = sensorLogStart(path, sensorLogClampInterval(sSensorLogIntervalMs));
  if (result && !commandReplyConfirms(result)) {
    // Command failed - broadcast the error
    BROADCAST_PRINTF("[sensorlog] Auto-start failed: %s", result);
    logSystemEvent("LOG", "sensor-log autostart FAILED: %s", result);
  } else {
    logSystemEvent("LOG", "sensor-log autostart OK → %s", path.c_str());
  }
}
