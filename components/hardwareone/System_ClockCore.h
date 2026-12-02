// System_ClockCore.h - the rules of time that need no device
//
// What System_Clock decides and formats, as pure functions on caller-owned
// values: no heap, no OS, no Arduino, no settings. System_Clock.cpp wraps
// these with the live clock and the configured timezone; a host test
// (test_clock_core.cpp, archived 2026-11-26) can run them as they are.
//
//   1. Validity: one vocabulary for "is this a real wall-clock time".
//   2. Sources and the rank table: which source may set a clock that another
//      source has already set (Clock::step).
//   3. Civil time: epoch <-> date and time fields, UTC or a fixed offset.
//   4. The formatter family: ISO UTC, compact UTC, local date and time, file
//      stamp, log prefix, durations and ages.
//   5. The time zone: the POSIX rule parser, the offset in effect at an
//      instant, and the zone names the setup wizard and the settings list offer.
//   6. The parser timeset and rtcset share.
//
// Times are seconds since 1970 UTC as int64_t unless a name says Ms. Offsets
// are minutes east of UTC: the offset in effect at the instant being shown
// (utcOffsetMinutesAt of the timeZone rule). Every formatter writes
// a NUL-terminated string, returns the number of characters written, and
// returns 0 with "" in `out` when the value cannot be shown or does not fit.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace clockcore {

// ---------------------------------------------------------------------------
// 1. Validity
// ---------------------------------------------------------------------------

// 2020-01-01 00:00:00 UTC. A clock that was never set counts up from 1970, so
// anything earlier is "not set". The one lower bound of the firmware.
constexpr int64_t kEpoch2020 = 1577836800LL;
// 2100-01-01 00:00:00 UTC. The upper bound for a time that comes from outside
// (a peer, a chip, a typed value), where garbage is as easily large as small.
constexpr int64_t kEpoch2100 = 4102444800LL;

// True from 2020 on: the device's own clock reads as set.
constexpr bool isValidEpoch(int64_t t) { return t >= kEpoch2020; }
// True within [2020, 2100): a time from outside may be taken.
constexpr bool isPlausibleEpoch(int64_t t) { return t >= kEpoch2020 && t < kEpoch2100; }

// ---------------------------------------------------------------------------
// 2. Sources and the rank table
// ---------------------------------------------------------------------------

// What set the clock. The values are those of Clock::SyncSource
// (System_Clock.h asserts it); None while set means the time was carried over
// a soft restart.
enum class Source : uint8_t {
  None = 0,
  Rtc,      // the DS3231 chip
  Ntp,      // this device's own SNTP client
  Manual,   // an operator command: timeset, rtcset
  Ring,     // the R1 ring
  Cm5,      // the CM5 carrier over the UART host link
  Mesh,     // the mesh master, whose own time is not from NTP
  MeshNtp,  // the mesh master, whose own time is from NTP
  Count
};

// The rank table (owner decision 2026-11-22), strongest first:
//
//   7  ntp       this device's own NTP
//   6  manual    timeset / rtcset
//   5  mesh+ntp  the mesh master, when the master's clock is NTP-backed
//   4  cm5
//   3  rtc       DS3231
//   2  ring
//   1  mesh      mesh time without an NTP source
//   0  none      not set this boot (a clock carried over a restart)
constexpr uint8_t sourceRank(Source s) {
  return s == Source::Ntp ? 7
       : s == Source::Manual ? 6
       : s == Source::MeshNtp ? 5
       : s == Source::Cm5 ? 4
       : s == Source::Rtc ? 3
       : s == Source::Ring ? 2
       : s == Source::Mesh ? 1 : 0;
}

inline const char* sourceName(Source s) {
  switch (s) {
    case Source::Rtc:     return "rtc";
    case Source::Ntp:     return "ntp";
    case Source::Manual:  return "manual";
    case Source::Ring:    return "ring";
    case Source::Cm5:     return "cm5";
    case Source::Mesh:    return "mesh";
    case Source::MeshNtp: return "mesh-ntp";
    default:              return "none";
  }
}

enum class StepVerdict : uint8_t {
  Allowed = 0,
  RefusedImplausible,  // the time offered is not within 2020-2099
  RefusedOutranked,    // the clock is set from a source that ranks higher
  RefusedNoSource,     // Source::None sets nothing
};

// May `candidate` set the clock to `candidateEpoch`?
//
//   - The time must be plausible, whoever offers it.
//   - A clock that is not set takes any source.
//   - A clock that is set takes a source that ranks equal or higher than the
//     one that set it (`current`): a lower source never corrects a higher one.
//     NTP therefore overrides a manual time at its next reply, and nothing
//     but NTP or another operator command replaces a manual time.
//   - Manual is one exception: an operator command always sets the clock.
//     It is a deliberate act, and it is how a clock that an NTP reply moved
//     wrongly is put right (System_ClockConfirmPolicy.h).
//   - Mesh time is the other: it corrects mesh time, with or without NTP
//     behind either, down to the device's own source. A follower follows the
//     master it names, and that master's own source may change (its NTP gone,
//     a timeset on it), so the two mesh ranks order mesh time against the
//     OTHER sources, not against each other. But the master's time never
//     ranks below what the device had itself: `floor` is the source that set
//     the clock before mesh time took it over (None when the clock was not
//     set, or only carried over a restart). A device whose RTC chip set its
//     clock follows an NTP-backed master (mesh-ntp outranks rtc) and stops
//     following when that master's time is no longer from NTP (plain mesh
//     does not outrank rtc); a device with nothing of its own follows either.
constexpr bool sourceIsMesh(Source s) { return s == Source::Mesh || s == Source::MeshNtp; }

// May `candidate` correct a clock that `current` set? (The question without
// a time; mesh time asks it before it looks at the frame's time.) `floor`
// matters only while both are mesh time: see above.
constexpr bool sourceMayCorrect(Source candidate, Source current, bool clockSet, Source floor = Source::None) {
  return candidate != Source::None && candidate < Source::Count &&
         (!clockSet || candidate == Source::Manual ||
          (sourceIsMesh(candidate) && sourceIsMesh(current)
               ? sourceRank(candidate) >= sourceRank(floor)
               : sourceRank(candidate) >= sourceRank(current)));
}

// The floor after `candidate` has set a clock that `current` had set with
// `floor` (clockSet: the clock was set before the step). Mesh time taking
// over from another source remembers it; mesh time following mesh time keeps
// what is remembered; any other source clears it.
constexpr Source floorAfterStep(Source candidate, Source current, bool clockSet, Source floor) {
  return !sourceIsMesh(candidate) ? Source::None
       : !clockSet ? Source::None
       : sourceIsMesh(current) ? floor
       : current;
}

constexpr StepVerdict stepVerdict(Source candidate, int64_t candidateEpoch,
                                  Source current, bool clockSet, Source floor = Source::None) {
  return candidate == Source::None || candidate >= Source::Count ? StepVerdict::RefusedNoSource
       : !isPlausibleEpoch(candidateEpoch) ? StepVerdict::RefusedImplausible
       : sourceMayCorrect(candidate, current, clockSet, floor) ? StepVerdict::Allowed
       : StepVerdict::RefusedOutranked;
}

// The ledger: which source the clock's time is from. System_Clock keeps one
// under its lock; the functions are the whole of its bookkeeping.
//
// lwIP's SNTP client sets the clock on its own task, and the main loop
// reports that step a little later. Between the two the clock already shows
// NTP's time: ledgerCurrent says Ntp from the callback on (sntpPending), so a
// source that comes in between is ranked against NTP and not against the
// stale `source`. An operator command is the one source that may still
// replace the time then (sntpSuperseded); the report then runs under that
// command's name instead of relabelling its time as NTP's.
struct Ledger {
  Source source = Source::None;   // the last source that set the clock this boot
  Source floor = Source::None;    // what the clock had before mesh time took it over
  bool sntpPending = false;       // lwIP set the clock; the report has not run
  bool sntpSuperseded = false;    // ... and another source has set it since
};

// The source the clock's time is from right now.
constexpr Source ledgerCurrent(const Ledger& l) {
  return (l.sntpPending && !l.sntpSuperseded) ? Source::Ntp : l.source;
}

// May `candidate` set the clock to `candidateEpoch` now?
constexpr StepVerdict ledgerVerdict(const Ledger& l, Source candidate, int64_t candidateEpoch, bool clockSet) {
  return stepVerdict(candidate, candidateEpoch, ledgerCurrent(l), clockSet, l.floor);
}

// `src` has set the clock (clockSet: it was set before). Also the bookkeeping
// of a reported SNTP step, with src = the name ledgerOnSntpReport returned.
inline void ledgerOnStep(Ledger& l, Source src, bool clockSet) {
  l.floor = floorAfterStep(src, ledgerCurrent(l), clockSet, l.floor);
  l.source = src;
}

// A source other than lwIP has set the clock (Clock::step, after
// ledgerOnStep): an SNTP step that still waits for its report is replaced.
inline void ledgerAfterOwnStep(Ledger& l) {
  if (l.sntpPending) l.sntpSuperseded = true;
}

// The SNTP callback: lwIP has just set the clock.
inline void ledgerOnSntpPending(Ledger& l) {
  l.sntpPending = true;
  l.sntpSuperseded = false;
}

// The main-loop report of an SNTP step: the name its chores run under. Ntp,
// or the source that replaced NTP's time since. The caller then runs the
// step's chores, which end in ledgerOnStep with that name.
inline Source ledgerOnSntpReport(Ledger& l) {
  const Source name = (l.sntpPending && l.sntpSuperseded) ? l.source : Source::Ntp;
  l.sntpPending = false;
  l.sntpSuperseded = false;
  return name;
}

// ---------------------------------------------------------------------------
// 3. Civil time
// ---------------------------------------------------------------------------

struct Civil {
  int year;     // e.g. 2026
  int month;    // 1..12
  int day;      // 1..31
  int hour;     // 0..23
  int minute;   // 0..59
  int second;   // 0..59
  int weekday;  // 0 = Sunday .. 6 = Saturday
};

constexpr bool isLeapYear(int year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

constexpr int daysInMonth(int month, int year) {
  return month == 2 ? (isLeapYear(year) ? 29 : 28)
       : (month == 4 || month == 6 || month == 9 || month == 11) ? 30
       : (month >= 1 && month <= 12) ? 31 : 0;
}

// Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's
// days_from_civil). No timegm(), no TZ: the process-wide TZ is never touched.
constexpr int64_t daysFromCivil(int year, int month, int day) {
  const int y = year - (month <= 2 ? 1 : 0);
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (unsigned)((153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1);
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

// True for a date and time that exist (31 February does not).
constexpr bool civilFieldsValid(int year, int month, int day, int hour, int minute, int second) {
  return year >= 1970 && year <= 9999 && month >= 1 && month <= 12 &&
         day >= 1 && day <= daysInMonth(month, year) &&
         hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 && second >= 0 && second <= 59;
}

// UTC fields -> epoch seconds. The fields are taken as given (check them with
// civilFieldsValid first when they come from outside).
constexpr int64_t epochFromCivilUtc(int year, int month, int day, int hour, int minute, int second) {
  return daysFromCivil(year, month, day) * 86400LL + (int64_t)hour * 3600 + (int64_t)minute * 60 + second;
}

// Epoch seconds -> UTC fields (civil_from_days). Any epoch from 1970 on.
inline Civil civilFromEpoch(int64_t epoch) {
  Civil c = {};
  if (epoch < 0) epoch = 0;
  const int64_t days = epoch / 86400;
  const int64_t rem = epoch % 86400;
  c.hour = (int)(rem / 3600);
  c.minute = (int)((rem % 3600) / 60);
  c.second = (int)(rem % 60);
  c.weekday = (int)((days + 4) % 7);  // 1970-01-01 was a Thursday
  const int64_t z = days + 719468;
  const int64_t era = z / 146097;
  const unsigned doe = (unsigned)(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  c.day = (int)(doy - (153 * mp + 2) / 5 + 1);
  c.month = (int)(mp < 10 ? mp + 3 : mp - 9);
  c.year = (int)(yoe + era * 400) + (c.month <= 2 ? 1 : 0);
  return c;
}

// Epoch seconds -> the fields a clock `offsetMinutes` east of UTC shows.
inline Civil civilFromEpochLocal(int64_t epoch, int offsetMinutes) {
  return civilFromEpoch(epoch + (int64_t)offsetMinutes * 60);
}

// ---------------------------------------------------------------------------
// 4. Formatters
// ---------------------------------------------------------------------------

namespace detail {
// snprintf's result as "characters written, or 0 when it did not fit".
inline size_t fitted(int n, char* out, size_t cap) {
  if (n > 0 && (size_t)n < cap) return (size_t)n;
  if (out && cap) out[0] = '\0';
  return 0;
}
inline bool usable(char* out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  return true;
}
}  // namespace detail

// "UTC", "UTC+1:00", "UTC-3:30": the label for a fixed offset.
inline size_t formatTzOffsetLabel(int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap)) return 0;
  if (offsetMinutes == 0) return detail::fitted(snprintf(out, cap, "UTC"), out, cap);
  const int a = offsetMinutes < 0 ? -offsetMinutes : offsetMinutes;
  return detail::fitted(snprintf(out, cap, "UTC%c%d:%02d", offsetMinutes < 0 ? '-' : '+', a / 60, a % 60),
                        out, cap);
}

// "+01:00", "-03:30", "+00:00": the numeric offset of ISO 8601, fixed width.
inline size_t formatTzOffsetNumeric(int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap)) return 0;
  const int a = offsetMinutes < 0 ? -offsetMinutes : offsetMinutes;
  return detail::fitted(snprintf(out, cap, "%c%02d:%02d", offsetMinutes < 0 ? '-' : '+', a / 60, a % 60),
                        out, cap);
}

// Stored and sent text: "2026-11-22T14:30:05Z" (20 characters). UTC.
inline size_t formatIso8601Utc(int64_t epoch, char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpoch(epoch);
  return detail::fitted(snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                                 c.year, c.month, c.day, c.hour, c.minute, c.second), out, cap);
}

// Reads exactly what formatIso8601Utc writes: "YYYY-MM-DDTHH:MM:SSZ", a date
// that exists, nothing before or after. False leaves *epochOut untouched.
inline bool parseIso8601Utc(const char* text, int64_t* epochOut) {
  static const char kShape[] = "dddd-dd-ddTdd:dd:ddZ";
  if (!text) return false;
  for (size_t i = 0; i < sizeof(kShape) - 1; ++i) {
    const char ch = text[i];
    if (kShape[i] == 'd' ? (ch < '0' || ch > '9') : ch != kShape[i]) return false;
  }
  if (text[sizeof(kShape) - 1] != '\0') return false;
  const auto two = [text](size_t at) { return (text[at] - '0') * 10 + (text[at + 1] - '0'); };
  const int year = two(0) * 100 + two(2);
  const int month = two(5), day = two(8), hour = two(11), minute = two(14), second = two(17);
  if (!civilFieldsValid(year, month, day, hour, minute, second)) return false;
  if (epochOut) *epochOut = epochFromCivilUtc(year, month, day, hour, minute, second);
  return true;
}

// Names and ids: "20261122T143005Z" (16 characters). UTC.
inline size_t formatCompactUtc(int64_t epoch, char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpoch(epoch);
  return detail::fitted(snprintf(out, cap, "%04d%02d%02dT%02d%02d%02dZ",
                                 c.year, c.month, c.day, c.hour, c.minute, c.second), out, cap);
}

// Shown text: "2026-11-22 14:30" or "2026-11-22 14:30:05", device-local,
// 24 hour; with `tzLabel` the offset follows: "2026-11-22 14:30:05 UTC+1:00".
inline size_t formatDateTimeLocal(int64_t epoch, int offsetMinutes, bool withSeconds, bool tzLabel,
                                  char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpochLocal(epoch, offsetMinutes);
  char label[12] = "";
  if (tzLabel) formatTzOffsetLabel(offsetMinutes, label, sizeof(label));
  const int n = withSeconds
      ? snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d%s%s", c.year, c.month, c.day,
                 c.hour, c.minute, c.second, tzLabel ? " " : "", label)
      : snprintf(out, cap, "%04d-%02d-%02d %02d:%02d%s%s", c.year, c.month, c.day,
                 c.hour, c.minute, tzLabel ? " " : "", label);
  return detail::fitted(n, out, cap);
}

// "2026-11-22": the local date, the name of a daily file (it rolls at local
// midnight, owner decision 2026-11-22).
inline size_t formatDateLocal(int64_t epoch, int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpochLocal(epoch, offsetMinutes);
  return detail::fitted(snprintf(out, cap, "%04d-%02d-%02d", c.year, c.month, c.day), out, cap);
}

// "14:30": a clock face, device-local.
inline size_t formatHHMMLocal(int64_t epoch, int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpochLocal(epoch, offsetMinutes);
  return detail::fitted(snprintf(out, cap, "%02d:%02d", c.hour, c.minute), out, cap);
}

// File names: "20261122_143005" (15 characters), device-local, no character
// a filesystem refuses.
inline size_t formatFileStampLocal(int64_t epoch, int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap) || !isValidEpoch(epoch)) return 0;
  const Civil c = civilFromEpochLocal(epoch, offsetMinutes);
  return detail::fitted(snprintf(out, cap, "%04d%02d%02d_%02d%02d%02d",
                                 c.year, c.month, c.day, c.hour, c.minute, c.second), out, cap);
}

// The prefix of a stored log line: "[2026-11-22 14:30:05.123 +01:00] | ".
// Device-local with the offset in the line (owner decision 2026-11-22), so a
// line still names one instant after the timezone setting has changed.
inline size_t formatLogPrefixLocal(int64_t epochMs, int offsetMinutes, char* out, size_t cap) {
  if (!detail::usable(out, cap) || epochMs < 0 || !isValidEpoch(epochMs / 1000)) return 0;
  const Civil c = civilFromEpochLocal(epochMs / 1000, offsetMinutes);
  char offset[8];
  formatTzOffsetNumeric(offsetMinutes, offset, sizeof(offset));
  return detail::fitted(snprintf(out, cap, "[%04d-%02d-%02d %02d:%02d:%02d.%03d %s] | ",
                                 c.year, c.month, c.day, c.hour, c.minute, c.second,
                                 (int)(epochMs % 1000), offset), out, cap);
}

// How a length of time is worded.
//   Compact: "45s", "3m 5s", "2h 15m", "3d 4h"       (lists, status lines)
//   Long:    "45 seconds", "3 minutes 5 seconds", "2 hours 15 minutes",
//            "1 day 4 hours"                           (sentences)
// The two largest units that are not zero-led: seconds are dropped from an
// hour on, minutes from a day on. Zero is "0s" / "0 seconds".
enum class DurationStyle : uint8_t { Compact = 0, Long };

inline size_t formatDuration(uint64_t seconds, DurationStyle style, char* out, size_t cap) {
  if (!detail::usable(out, cap)) return 0;
  const unsigned long long d = seconds / 86400, h = (seconds % 86400) / 3600,
                           m = (seconds % 3600) / 60, s = seconds % 60;
  unsigned long long major = s, minor = 0;
  const char* majorShort = "s";
  const char* minorShort = "";
  const char* majorLong = "second";
  const char* minorLong = "";
  bool two = false;
  if (d) { major = d; minor = h; majorShort = "d"; minorShort = "h"; majorLong = "day"; minorLong = "hour"; two = true; }
  else if (h) { major = h; minor = m; majorShort = "h"; minorShort = "m"; majorLong = "hour"; minorLong = "minute"; two = true; }
  else if (m) { major = m; minor = s; majorShort = "m"; minorShort = "s"; majorLong = "minute"; minorLong = "second"; two = true; }
  int n = 0;
  if (style == DurationStyle::Compact) {
    n = (two && minor) ? snprintf(out, cap, "%llu%s %llu%s", major, majorShort, minor, minorShort)
                       : snprintf(out, cap, "%llu%s", major, majorShort);
  } else {
    n = (two && minor) ? snprintf(out, cap, "%llu %s%s %llu %s%s", major, majorLong, major == 1 ? "" : "s",
                                  minor, minorLong, minor == 1 ? "" : "s")
                       : snprintf(out, cap, "%llu %s%s", major, majorLong, major == 1 ? "" : "s");
  }
  return detail::fitted(n, out, cap);
}

// How long ago: "just now" under kAgeJustNowSeconds, then the largest unit
// alone: "45s ago", "3m ago", "2h ago", "3d ago" (Compact) or "45 seconds
// ago", "1 minute ago" (Long).
constexpr uint64_t kAgeJustNowSeconds = 5;

inline size_t formatAge(uint64_t seconds, DurationStyle style, char* out, size_t cap) {
  if (!detail::usable(out, cap)) return 0;
  if (seconds < kAgeJustNowSeconds) return detail::fitted(snprintf(out, cap, "just now"), out, cap);
  unsigned long long value = seconds;
  const char* unitShort = "s";
  const char* unitLong = "second";
  if (seconds >= 86400) { value = seconds / 86400; unitShort = "d"; unitLong = "day"; }
  else if (seconds >= 3600) { value = seconds / 3600; unitShort = "h"; unitLong = "hour"; }
  else if (seconds >= 60) { value = seconds / 60; unitShort = "m"; unitLong = "minute"; }
  const int n = style == DurationStyle::Compact
      ? snprintf(out, cap, "%llu%s ago", value, unitShort)
      : snprintf(out, cap, "%llu %s%s ago", value, unitLong, value == 1 ? "" : "s");
  return detail::fitted(n, out, cap);
}

// ---------------------------------------------------------------------------
// 5. The time zone: a POSIX rule
// ---------------------------------------------------------------------------
//
// The device's zone is one POSIX TZ rule, stored as text (the timeZone
// setting):
//
//   std offset [dst [offset] ,start[/time],end[/time]]
//
//   "UTC0"                          UTC
//   "IST-5:30"                      a fixed offset (India)
//   "<+0545>-5:45"                  the same with a numeric name (Nepal)
//   "EST5EDT,M3.2.0,M11.1.0"        daylight time from the 2nd Sunday of
//                                   March to the 1st Sunday of November
//   "AEST-10AEDT,M10.1.0,M4.1.0/3"  southern hemisphere: daylight time spans
//                                   the new year
//
// A name is 3 to 10 letters, or <...> with 3 to 10 letters, digits, + and -.
// A POSIX offset counts hours WEST of UTC ("EST5" is UTC-5:00) as
// [+-]hh[:mm[:ss]]; the daylight offset is one hour east of standard when it
// is left out. A change is Mm.w.d (month 1-12, week 1-5 where 5 is the last,
// weekday 0 = Sunday) at /time, local time of day, 02:00 when left out, as
// hh[:mm[:ss]] from 0 to 167 hours without a sign. The day forms Jn and n are
// refused: every common zone's rule is written with Mm.w.d.
//
// The limits are the C library's (newlib's tzset, which System_Clock gives
// the same rule for localtime_r and mktime): it reads a name of 3 to 10
// characters and an unsigned change time, and misreads longer names and
// signed times. A rule taken here reads the same in both.
//
// Everything this section returns counts minutes EAST of UTC, as the rest of
// the firmware does. The rule is the stored form; a zone NAME
// (America/New_York) is only a way to type a rule (kTimeZoneNames).

// The longest rule text taken (without the NUL).
constexpr size_t kTzRuleMax = 63;
// The longest zone abbreviation (between the <>, for the bracket form):
// newlib's TZNAME_MAX.
constexpr size_t kTzNameMax = 10;

// The limits of an offset: UTC-12:00 to UTC+14:00, the offsets in use. Every
// wire format that carries an offset in minutes (the R1 ring, the G2 glasses)
// takes this range.
constexpr int kTzOffsetMinMinutes = -720;
constexpr int kTzOffsetMaxMinutes = 840;

// One change between standard and daylight time.
struct TzTransition {
  uint8_t month;    // 1..12
  uint8_t week;     // 1..5; 5 = the last one of the month
  uint8_t weekday;  // 0 = Sunday .. 6 = Saturday
  int32_t timeSec;  // local time of day of the change, 0 .. 167 h
};

// A parsed rule. Offsets are seconds EAST of UTC.
struct TzRule {
  int32_t stdOffsetSec;
  int32_t dstOffsetSec;  // == stdOffsetSec without daylight time
  bool hasDst;
  TzTransition start;    // into daylight time, in standard local time
  TzTransition end;      // back to standard time, in daylight local time
};

// The rule of "UTC0": no offset, no daylight time.
constexpr TzRule kTzRuleUtc = { 0, 0, false, { 1, 1, 0, 0 }, { 1, 1, 0, 0 } };

enum class TzRuleError : uint8_t {
  None = 0,
  Empty,       // nothing given
  TooLong,     // more than kTzRuleMax characters
  Name,        // a zone abbreviation that is missing or not 3-10 letters
  Offset,      // an offset missing, malformed, not whole minutes or outside UTC-12..UTC+14
  NeedsDates,  // a daylight-time name without ,start,end
  DayForm,     // a change written as Jn or n
  Transition,  // a change that is not Mm.w.d[/time]
  ChangeTime,  // a change's time of day with a sign
  Trailing,    // text after the rule
};

// The reply for an error (after "Error: "). nullptr for None.
inline const char* tzRuleErrorText(TzRuleError e) {
  switch (e) {
    case TzRuleError::None:       return nullptr;
    case TzRuleError::Empty:      return "no time zone given";
    case TzRuleError::TooLong:    return "a time zone rule is at most 63 characters";
    case TzRuleError::Name:       return "a zone abbreviation is 3 to 10 letters, or <...> with 3 to 10 letters, digits, + and - (for example EST, or <+0530>)";
    case TzRuleError::Offset:     return "an offset is hours west of UTC as [+-]hh[:mm], whole minutes, within UTC-12:00 and UTC+14:00 (EST5 is UTC-5:00)";
    case TzRuleError::NeedsDates: return "a daylight-time zone needs its change dates: ,Mm.w.d[/time],Mm.w.d[/time] (for example EST5EDT,M3.2.0,M11.1.0)";
    case TzRuleError::DayForm:    return "the Jn and n day forms are not taken; write the change as Mm.w.d (month, week 1-5, weekday 0 = Sunday)";
    case TzRuleError::Transition: return "a change is Mm.w.d[/time]: month 1-12, week 1-5 (5 = the last), weekday 0-6 (0 = Sunday), time hh[:mm[:ss]] from 0 to 167 hours";
    case TzRuleError::ChangeTime: return "a change's time of day has no sign: hh[:mm[:ss]] from 0 to 167 hours (for example M3.2.0/2)";
    case TzRuleError::Trailing:   return "unexpected text after the time zone rule";
  }
  return "not a time zone rule";
}

namespace tzdetail {

inline bool isLetter(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
inline bool isDigit(char c) { return c >= '0' && c <= '9'; }

// A zone abbreviation: 3 to kTzNameMax letters, or <...> with as many
// letters, digits, + and -. `p` moves past what was read, also on a refusal.
inline bool parseName(const char*& p) {
  size_t n = 0;
  if (*p == '<') {
    ++p;
    while (*p && *p != '>') {
      if (!isLetter(*p) && !isDigit(*p) && *p != '+' && *p != '-') return false;
      ++p;
      ++n;
    }
    if (*p != '>') return false;
    ++p;
  } else {
    while (isLetter(*p)) { ++p; ++n; }
  }
  return n >= 3 && n <= kTzNameMax;
}

// [+-]hh[:mm[:ss]] as signed seconds; hh at most `maxHours`, mm and ss 0-59.
inline bool parseClock(const char*& p, int maxHours, int32_t& out) {
  int sign = 1;
  if (*p == '+' || *p == '-') { if (*p == '-') sign = -1; ++p; }
  int fields[3] = { 0, 0, 0 };
  for (int i = 0; i < 3; ++i) {
    if (i > 0) {
      if (*p != ':') break;
      ++p;
    }
    int digits = 0, value = 0;
    while (isDigit(*p) && digits < 3) { value = value * 10 + (*p - '0'); ++p; ++digits; }
    if (digits == 0 || isDigit(*p) || (i > 0 && digits > 2)) return false;
    fields[i] = value;
  }
  if (fields[0] > maxHours || fields[1] > 59 || fields[2] > 59) return false;
  out = (int32_t)(sign * (fields[0] * 3600 + fields[1] * 60 + fields[2]));
  return true;
}

// A POSIX offset (hours west) as seconds east, whole minutes, in range.
inline bool parseOffset(const char*& p, int32_t& eastSec) {
  int32_t west = 0;
  if (!parseClock(p, 24, west)) return false;
  if (west % 60 != 0) return false;
  eastSec = -west;
  return eastSec >= kTzOffsetMinMinutes * 60 && eastSec <= kTzOffsetMaxMinutes * 60;
}

// Mm.w.d[/time].
inline TzRuleError parseTransition(const char*& p, TzTransition& t) {
  if (*p == 'J' || isDigit(*p)) return TzRuleError::DayForm;
  if (*p != 'M') return TzRuleError::Transition;
  ++p;
  int v[3] = { 0, 0, 0 };
  for (int i = 0; i < 3; ++i) {
    if (i > 0) {
      if (*p != '.') return TzRuleError::Transition;
      ++p;
    }
    int digits = 0;
    while (isDigit(*p) && digits < 2) { v[i] = v[i] * 10 + (*p - '0'); ++p; ++digits; }
    if (digits == 0 || isDigit(*p)) return TzRuleError::Transition;
  }
  if (v[0] < 1 || v[0] > 12 || v[1] < 1 || v[1] > 5 || v[2] > 6) return TzRuleError::Transition;
  t.month = (uint8_t)v[0];
  t.week = (uint8_t)v[1];
  t.weekday = (uint8_t)v[2];
  t.timeSec = 7200;
  if (*p == '/') {
    ++p;
    if (*p == '+' || *p == '-') return TzRuleError::ChangeTime;
    if (!parseClock(p, 167, t.timeSec)) return TzRuleError::Transition;
  }
  return TzRuleError::None;
}

}  // namespace tzdetail

// Reads a rule. Nothing is written to *out unless the whole text is a rule.
inline TzRuleError parseTzRule(const char* text, TzRule* out) {
  if (!text || !text[0]) return TzRuleError::Empty;
  size_t len = 0;
  while (text[len] && len <= kTzRuleMax) ++len;
  if (len > kTzRuleMax) return TzRuleError::TooLong;

  TzRule r = kTzRuleUtc;
  const char* p = text;
  if (!tzdetail::parseName(p)) return TzRuleError::Name;
  if (!tzdetail::parseOffset(p, r.stdOffsetSec)) return TzRuleError::Offset;
  r.dstOffsetSec = r.stdOffsetSec;
  if (*p) {
    // A daylight name that is there but too long, or cut, is a name error;
    // anything else after the offset is text that does not belong.
    const char* nameAt = p;
    if (!tzdetail::parseName(p)) return (p != nameAt || *p == ',') ? TzRuleError::Name : TzRuleError::Trailing;
    r.hasDst = true;
    r.dstOffsetSec = r.stdOffsetSec + 3600;
    if (*p && *p != ',') {
      if (!tzdetail::parseOffset(p, r.dstOffsetSec)) return TzRuleError::Offset;
    }
    if (*p != ',') return *p ? TzRuleError::Trailing : TzRuleError::NeedsDates;
    ++p;
    TzRuleError e = tzdetail::parseTransition(p, r.start);
    if (e != TzRuleError::None) return e;
    if (*p != ',') return TzRuleError::Transition;
    ++p;
    e = tzdetail::parseTransition(p, r.end);
    if (e != TzRuleError::None) return e;
    if (*p) return TzRuleError::Trailing;
  }
  if (out) *out = r;
  return TzRuleError::None;
}

// The local (wall-clock, as epoch seconds) instant of a change in `year`.
inline int64_t tzTransitionLocal(int year, const TzTransition& t) {
  const int64_t first = daysFromCivil(year, t.month, 1);
  const int firstWeekday = (int)(((first + 4) % 7 + 7) % 7);  // 1970-01-01 was a Thursday
  int day = 1 + (t.weekday - firstWeekday + 7) % 7 + (t.week - 1) * 7;
  const int dim = daysInMonth(t.month, year);
  while (day > dim) day -= 7;
  return (first + day - 1) * 86400LL + t.timeSec;
}

// True when daylight time is in effect at the UTC instant `utc`. A rule whose
// start comes after its end in the year (the southern hemisphere) is in
// daylight time across the new year.
inline bool tzIsDaylightAt(const TzRule& r, int64_t utc) {
  if (!r.hasDst) return false;
  const int year = civilFromEpoch(utc + r.stdOffsetSec).year;
  const int64_t start = tzTransitionLocal(year, r.start) - r.stdOffsetSec;
  const int64_t end = tzTransitionLocal(year, r.end) - r.dstOffsetSec;
  if (start < end) return utc >= start && utc < end;
  return utc < end || utc >= start;
}

// The offset in effect at the UTC instant `utc`, in minutes east of UTC.
inline int utcOffsetMinutesAt(const TzRule& r, int64_t utc) {
  return (tzIsDaylightAt(r, utc) ? r.dstOffsetSec : r.stdOffsetSec) / 60;
}

// A wall-clock time (local fields as epoch seconds) -> the UTC instant. A
// local time the spring change skips is read with the standard offset (it
// lands an hour later on the clock); one the autumn change repeats is the
// second, standard-time instance.
inline int64_t tzLocalToUtc(const TzRule& r, int64_t local) {
  const int64_t guess = local - r.stdOffsetSec;
  const int64_t moved = local - (int64_t)utcOffsetMinutesAt(r, guess) * 60;
  return (int64_t)utcOffsetMinutesAt(r, moved) * 60 == local - moved ? moved : guess;
}

// ----- Zone names ----------------------------------------------------------
//
// The names `timezone <name>`, the setup wizard and the settings lists offer,
// each with its rule (the rules of the IANA zones of that name as of 2026).
// Only the rule is stored: a name is a way to type it.

struct TimeZoneName {
  const char* name;  // IANA-style, "America/New_York"
  const char* rule;  // POSIX, "EST5EDT,M3.2.0,M11.1.0"
};

inline constexpr TimeZoneName kTimeZoneNames[] = {
  { "UTC",                 "UTC0" },
  // The Americas
  { "Pacific/Honolulu",    "HST10" },
  { "America/Anchorage",   "AKST9AKDT,M3.2.0,M11.1.0" },
  { "America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0" },
  { "America/Phoenix",     "MST7" },
  { "America/Denver",      "MST7MDT,M3.2.0,M11.1.0" },
  { "America/Chicago",     "CST6CDT,M3.2.0,M11.1.0" },
  { "America/Mexico_City", "CST6" },
  { "America/New_York",    "EST5EDT,M3.2.0,M11.1.0" },
  { "America/Bogota",      "<-05>5" },
  { "America/Halifax",     "AST4ADT,M3.2.0,M11.1.0" },
  { "America/St_Johns",    "NST3:30NDT,M3.2.0,M11.1.0" },
  { "America/Sao_Paulo",   "<-03>3" },
  { "America/Argentina/Buenos_Aires", "<-03>3" },
  // Europe, Africa
  { "Atlantic/Reykjavik",  "GMT0" },
  { "Europe/London",       "GMT0BST,M3.5.0/1,M10.5.0" },
  { "Europe/Dublin",       "GMT0IST,M3.5.0/1,M10.5.0" },
  { "Europe/Lisbon",       "WET0WEST,M3.5.0/1,M10.5.0" },
  { "Europe/Paris",        "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Berlin",       "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Madrid",       "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Rome",         "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Amsterdam",    "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Stockholm",    "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Warsaw",       "CET-1CEST,M3.5.0,M10.5.0/3" },
  { "Europe/Athens",       "EET-2EEST,M3.5.0/3,M10.5.0/4" },
  { "Europe/Helsinki",     "EET-2EEST,M3.5.0/3,M10.5.0/4" },
  { "Europe/Kyiv",         "EET-2EEST,M3.5.0/3,M10.5.0/4" },
  { "Europe/Istanbul",     "<+03>-3" },
  { "Europe/Moscow",       "MSK-3" },
  { "Africa/Lagos",        "WAT-1" },
  { "Africa/Cairo",        "EET-2EEST,M4.5.5/0,M10.5.4/24" },
  { "Africa/Johannesburg", "SAST-2" },
  { "Africa/Nairobi",      "EAT-3" },
  // Asia
  { "Asia/Dubai",          "<+04>-4" },
  { "Asia/Karachi",        "PKT-5" },
  { "Asia/Kolkata",        "IST-5:30" },
  { "Asia/Kathmandu",      "<+0545>-5:45" },
  { "Asia/Dhaka",          "<+06>-6" },
  { "Asia/Bangkok",        "<+07>-7" },
  { "Asia/Jakarta",        "WIB-7" },
  { "Asia/Shanghai",       "CST-8" },
  { "Asia/Hong_Kong",      "HKT-8" },
  { "Asia/Singapore",      "<+08>-8" },
  { "Asia/Tokyo",          "JST-9" },
  { "Asia/Seoul",          "KST-9" },
  // Australia, Pacific
  { "Australia/Perth",     "AWST-8" },
  { "Australia/Adelaide",  "ACST-9:30ACDT,M10.1.0,M4.1.0/3" },
  { "Australia/Brisbane",  "AEST-10" },
  { "Australia/Sydney",    "AEST-10AEDT,M10.1.0,M4.1.0/3" },
  { "Pacific/Auckland",    "NZST-12NZDT,M9.5.0,M4.1.0/3" },
};
inline constexpr size_t kTimeZoneNameCount = sizeof(kTimeZoneNames) / sizeof(kTimeZoneNames[0]);

// The entry with this name (letter case ignored), or -1.
inline int timeZoneNameIndex(const char* name) {
  if (!name) return -1;
  for (size_t i = 0; i < kTimeZoneNameCount; ++i) {
    const char* a = kTimeZoneNames[i].name;
    const char* b = name;
    while (*a && *b) {
      char ca = *a, cb = *b;
      if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
      if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
      if (ca != cb) break;
      ++a;
      ++b;
    }
    if (!*a && !*b) return (int)i;
  }
  return -1;
}

// The first entry whose rule is exactly `rule`, or -1 (a typed rule).
inline int timeZoneNameIndexForRule(const char* rule) {
  if (!rule) return -1;
  for (size_t i = 0; i < kTimeZoneNameCount; ++i) {
    if (strcmp(kTimeZoneNames[i].rule, rule) == 0) return (int)i;
  }
  return -1;
}

// The settings list: the names, comma-separated ("UTC,Pacific/Honolulu,...").
// A pick-list commits the name, which the timezone command turns into its
// rule. 0 with "" when `cap` is too small (kTimeZoneOptionsCap is enough).
constexpr size_t kTimeZoneOptionsCap = 1024;

inline size_t timeZoneOptionsText(char* out, size_t cap) {
  if (!detail::usable(out, cap)) return 0;
  size_t used = 0;
  for (size_t i = 0; i < kTimeZoneNameCount; ++i) {
    const int n = snprintf(out + used, cap - used, "%s%s", i ? "," : "", kTimeZoneNames[i].name);
    if (n < 0 || (size_t)n >= cap - used) { out[0] = '\0'; return 0; }
    used += (size_t)n;
  }
  return used;
}

// ---------------------------------------------------------------------------
// 6. The time an operator types (timeset, rtcset)
// ---------------------------------------------------------------------------
//
//   <unix seconds>                       always UTC
//   YYYY-MM-DD HH:MM:SS                  device-local time
//   YYYY-MM-DD HH:MM:SS local            the same, said out loud
//   YYYY-MM-DD HH:MM:SS utc              UTC
//
// One reading for both commands. (Before 2026-11-22 timeset read the text as
// local and rtcset read the same text as UTC.) The word is not case
// sensitive. The result must lie within 2020-2099.

enum class TypedTimeError : uint8_t {
  None = 0,
  Empty,        // nothing typed
  Format,       // not one of the four shapes
  NotADate,     // a month, day or time of day that does not exist
  UnixNotLocal, // "<unix seconds> local": a Unix time has no zone to shift
  Range,        // outside 2020-2099
};

struct TypedTime {
  int64_t epoch;   // UTC seconds
  bool    wasUtc;  // true: a Unix time or the word utc; false: read as local
};

// The reply for an error, the same for both commands. nullptr for None.
inline const char* typedTimeErrorText(TypedTimeError e) {
  switch (e) {
    case TypedTimeError::None:         return nullptr;
    case TypedTimeError::Empty:
      return "Error: no time given. Use YYYY-MM-DD HH:MM:SS [utc|local] (local when no word is given) or a Unix timestamp.";
    case TypedTimeError::Format:
      return "Error: not a time this command reads. Use YYYY-MM-DD HH:MM:SS [utc|local], for example 2026-11-17 14:30:00, or a Unix timestamp.";
    case TypedTimeError::NotADate:
      return "Error: that date or time of day does not exist. Use YYYY-MM-DD HH:MM:SS, for example 2026-11-17 14:30:00.";
    case TypedTimeError::UnixNotLocal:
      return "Error: a Unix timestamp is always UTC. Leave out the word local, or type the date and time.";
    case TypedTimeError::Range:
      return "Error: the time must be within the years 2020 to 2099.";
  }
  return "Error: not a time this command reads.";
}

// A date and time read as local takes the offset `zone` has at that wall
// clock time (tzLocalToUtc).
inline TypedTimeError parseTypedTime(const char* text, const TzRule& zone, TypedTime* out) {
  if (!text) return TypedTimeError::Empty;
  while (*text == ' ' || *text == '\t') ++text;
  size_t len = strlen(text);
  while (len && (text[len - 1] == ' ' || text[len - 1] == '\t' || text[len - 1] == '\r' || text[len - 1] == '\n')) --len;
  if (len == 0) return TypedTimeError::Empty;

  // An optional last word: utc or local.
  bool wordUtc = false, wordLocal = false;
  const auto endsWithWord = [&](const char* word) {
    const size_t w = strlen(word);
    if (len <= w) return false;
    const char before = text[len - w - 1];
    if (before != ' ' && before != '\t') return false;
    for (size_t i = 0; i < w; ++i) {
      char ch = text[len - w + i];
      if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
      if (ch != word[i]) return false;
    }
    return true;
  };
  if (endsWithWord("utc")) { wordUtc = true; len -= 3; }
  else if (endsWithWord("local")) { wordLocal = true; len -= 5; }
  while (len && (text[len - 1] == ' ' || text[len - 1] == '\t')) --len;
  if (len == 0) return TypedTimeError::Format;

  bool allDigits = true;
  for (size_t i = 0; i < len; ++i) {
    if (text[i] < '0' || text[i] > '9') { allDigits = false; break; }
  }

  TypedTime result = { 0, true };
  if (allDigits) {
    if (wordLocal) return TypedTimeError::UnixNotLocal;
    if (len > 11) return TypedTimeError::Range;  // more digits than any time before 2100 has
    int64_t value = 0;
    for (size_t i = 0; i < len; ++i) value = value * 10 + (text[i] - '0');
    result.epoch = value;
    result.wasUtc = true;
  } else {
    static const char kShape[] = "dddd-dd-dd dd:dd:dd";
    if (len != sizeof(kShape) - 1) return TypedTimeError::Format;
    for (size_t i = 0; i < len; ++i) {
      const char ch = text[i];
      if (kShape[i] == 'd' ? (ch < '0' || ch > '9') : ch != kShape[i]) return TypedTimeError::Format;
    }
    const auto two = [text](size_t at) { return (text[at] - '0') * 10 + (text[at + 1] - '0'); };
    const int year = two(0) * 100 + two(2);
    const int month = two(5), day = two(8), hour = two(11), minute = two(14), second = two(17);
    if (month < 1 || month > 12 || day < 1 || day > daysInMonth(month, year) ||
        hour > 23 || minute > 59 || second > 59) {
      return TypedTimeError::NotADate;
    }
    if (year < 1970) return TypedTimeError::Range;
    result.epoch = epochFromCivilUtc(year, month, day, hour, minute, second);
    result.wasUtc = wordUtc;
    if (!wordUtc) result.epoch = tzLocalToUtc(zone, result.epoch);
  }
  if (!isPlausibleEpoch(result.epoch)) return TypedTimeError::Range;
  if (out) *out = result;
  return TypedTimeError::None;
}

}  // namespace clockcore
