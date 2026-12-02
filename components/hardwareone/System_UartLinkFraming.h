// System_UartLinkFraming.h - the framed command channel of the UART host link
// (link 1, the 1.0 format; owner decision 2026-11-21: "Full framing now").
//
// A host frames every command line it writes and the link answers it with a
// header that names the request, carries the executor's verdict and says how
// long the reply is:
//
//   request  ->  @<id> <command line>\n
//   reply    <-  @<id> ok <len>\n<len bytes of body>\n
//                @<id> err <code> <len>\n<len bytes of body>\n
//
// <id> is 1-8 lowercase hex digits chosen by the host and echoed verbatim.
// <len> is the body's byte count in plain decimal (0 for an empty body); the
// body may contain newlines. ok/err is the verdict the reply's producer
// reported (the executor's ok flag for a registry command), never a reading of
// the text. <code> is one word from the table below; the body is the human
// text. A line without the "@<id> " prefix keeps the unframed behaviour (a
// human at a terminal): the reply text and its newline, nothing more.
//
// Login. Each side announces its link number and its capability word:
//   host     ->  @<id> login <user> <password> link=<n> caps=<hex>
//   firmware <-  @<id> ok <len>\nOK: logged in as <user>[ (admin)] link=<n> caps=<hex>\n
// Each side accepts a peer whose number is equal to or higher than its own and
// uses only the capabilities both announce. A peer with a lower number is
// refused with a plain reason (err link_too_old). Unknown key=value words in
// either line are ignored. A framed login without link= counts as number 0
// (refused); an unframed login (a human) may leave the words out.
//
// Events (EVT frames, System_UartLink.h) all have one form:
//   <name> <ver> <id>[ <field>...]
// <ver> is that event's own version (every event is 1 at 1.0), <id> the
// request or exchange the event belongs to (1-16 lowercase hex or decimal
// digits) or "-" when it belongs to none. A reader skips an event name it does
// not know and fields it does not know at the end.
//
// Out-of-band traffic (EVT pushes, voicefetch and live PCM frames) carries no
// request id. The Pi daemon (HardwareOne_RaspPi_CoProcessor,
// docs/ARCHITECTURE.md "Framed command channel") is the other half of this
// contract.
//
// Pure rules here (no heap, no Arduino, no lock) so the host suite tests the
// production code; System_UartLink.cpp owns the port, the lock and the writes.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The link number the login reply, `uartlink status` and `versions` report.
// 1 since the 1.0 cut. Additions (a capability bit, an event, a reply word, a
// field at the end) never raise it; only a change an older peer would misread
// does.
constexpr int kUartLinkProtocolVersion = 1;

// Capability bits: the optional features a build may lack. A side announces
// the bits it has; both use only the bits both announce. A bit this firmware
// does not know is ignored.
constexpr uint32_t kUartLinkCapPower = 1u << 0;      // cm5 power events + ack/report
constexpr uint32_t kUartLinkCapFan = 1u << 1;        // cm5 fan events + ack/report
constexpr uint32_t kUartLinkCapLlm = 1u << 2;        // llm_* events + cm5 llm lines
constexpr uint32_t kUartLinkCapDictation = 1u << 3;  // dictate_* events + dictate lines
constexpr uint32_t kUartLinkCapEvenAi = 1u << 4;     // evenai_* events + g2evenai lines

// The machine codes an err reply carries (snake_case, the same vocabulary as
// the mesh answer codes). A reader treats a code it does not know as "failed".
constexpr char kUartErrFailed[] = "failed";              // the command ran and failed
constexpr char kUartErrBadRequest[] = "bad_request";     // the line could not be used
constexpr char kUartErrUnknownCommand[] = "unknown_command";  // no such command in this build
constexpr char kUartErrDenied[] = "denied";              // this account may not run it
constexpr char kUartErrAuthRequired[] = "auth_required"; // log in first (or again)
constexpr char kUartErrAuthFailed[] = "auth_failed";     // wrong user name or password
constexpr char kUartErrLockedOut[] = "locked_out";       // too many failed logins; wait
constexpr char kUartErrLinkTooOld[] = "link_too_old";    // the peer's link number is lower
constexpr char kUartErrUnavailable[] = "unavailable";    // the feature is not in this build

// Longest err code (the reply header allows lowercase letters, digits and '_').
constexpr size_t kUartErrCodeMax = 24;

// Longest request id (hex digits) and the storage one needs with its NUL.
constexpr size_t kUartFrameIdMax = 8;
constexpr size_t kUartFrameIdStorage = kUartFrameIdMax + 1;

// Longest reply header:
// "@" + 8 id digits + " err " + code + " " + 10 length digits + "\n".
constexpr size_t kUartFrameHeaderMax =
    1 + kUartFrameIdMax + 5 + kUartErrCodeMax + 1 + 10 + 1;

// The length of the "@<id> " prefix that opens `line` (the id's digits plus
// the '@' and the one space), or 0 when the line is not a framed request: no
// '@' first, no digit, a digit outside [0-9a-f] (uppercase included), more
// than kUartFrameIdMax digits, or anything but one space after them. On
// success the id is copied, NUL-terminated, into idOut (kUartFrameIdStorage
// bytes); on failure idOut is left empty. The command line is what follows
// the prefix, byte for byte.
inline size_t uartFramedRequestPrefix(const char* line, size_t len,
                                      char* idOut) {
  if (idOut) idOut[0] = '\0';
  if (!line || len < 3 || line[0] != '@') return 0;
  size_t digits = 0;
  while (1 + digits < len) {
    const char c = line[1 + digits];
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!hex) break;
    if (++digits > kUartFrameIdMax) return 0;
  }
  if (digits == 0 || 1 + digits >= len || line[1 + digits] != ' ') return 0;
  if (idOut) {
    memcpy(idOut, line + 1, digits);
    idOut[digits] = '\0';
  }
  return digits + 2;
}

// True for a usable err code: 1-kUartErrCodeMax of [a-z0-9_], a letter first.
inline bool uartErrCodeValid(const char* code) {
  if (!code || !(code[0] >= 'a' && code[0] <= 'z')) return false;
  size_t n = 0;
  for (; code[n]; ++n) {
    const char c = code[n];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
      return false;
    if (n + 1 > kUartErrCodeMax) return false;
  }
  return true;
}

// Writes the reply header "@<id> ok <len>\n" or "@<id> err <code> <len>\n"
// into dst. Returns its length, or 0 when id is not a valid request id, an err
// header's code is not valid, or dst cannot hold the header (and its NUL,
// which is not part of the wire bytes). A null code on err means "failed".
inline size_t uartFrameHeader(char* dst, size_t cap, const char* id, bool ok,
                              const char* code, size_t bodyLen) {
  if (!dst || cap == 0) return 0;
  dst[0] = '\0';
  if (!id) return 0;
  const size_t idLen = strlen(id);
  if (idLen == 0 || idLen > kUartFrameIdMax) return 0;
  for (size_t i = 0; i < idLen; ++i) {
    const char c = id[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
  }
  int n = 0;
  if (ok) {
    n = snprintf(dst, cap, "@%s ok %lu\n", id,
                 static_cast<unsigned long>(bodyLen));
  } else {
    if (!code) code = kUartErrFailed;
    if (!uartErrCodeValid(code)) return 0;
    n = snprintf(dst, cap, "@%s err %s %lu\n", id, code,
                 static_cast<unsigned long>(bodyLen));
  }
  if (n <= 0 || static_cast<size_t>(n) >= cap) {
    dst[0] = '\0';
    return 0;
  }
  return static_cast<size_t>(n);
}

// One whole reply line for the link's small fixed-buffer replies (login,
// logout, whoami, the control-plane intrinsics, refusals): with a request id,
// the framed header + body + "\n"; without one (id null or empty), the
// unframed body + "\n". `code` is the err code (ignored when ok; null means
// "failed"). A body that does not fit is cut to fit, and <len> counts what was
// kept, so the header never promises bytes that do not follow. Returns the
// bytes to write (dst is NUL-terminated after them), or 0 when dst cannot hold
// even an empty reply or the id or code is invalid.
inline size_t uartFrameComposeLine(char* dst, size_t cap, const char* id,
                                   bool ok, const char* code,
                                   const char* body) {
  if (!dst || cap == 0) return 0;
  dst[0] = '\0';
  if (!body) body = "";
  const bool framed = id && id[0];
  size_t bodyLen = strlen(body);
  if (!framed) {
    if (cap < 2) return 0;
    if (bodyLen > cap - 2) bodyLen = cap - 2;
    memcpy(dst, body, bodyLen);
    dst[bodyLen] = '\n';
    dst[bodyLen + 1] = '\0';
    return bodyLen + 1;
  }
  // The header's own length depends on the body length it announces: size it
  // for the full body first, then for the cut body if the full one does not
  // fit (a shorter length never needs more digits).
  char header[kUartFrameHeaderMax + 1];
  size_t headerLen =
      uartFrameHeader(header, sizeof(header), id, ok, code, bodyLen);
  if (headerLen == 0) return 0;
  if (headerLen + bodyLen + 2 > cap) {
    if (headerLen + 2 > cap) return 0;
    bodyLen = cap - headerLen - 2;
    headerLen = uartFrameHeader(header, sizeof(header), id, ok, code, bodyLen);
    if (headerLen == 0 || headerLen + bodyLen + 2 > cap) return 0;
  }
  memcpy(dst, header, headerLen);
  memcpy(dst + headerLen, body, bodyLen);
  dst[headerLen + bodyLen] = '\n';
  dst[headerLen + bodyLen + 1] = '\0';
  return headerLen + bodyLen + 1;
}

// What a peer announced in its login words. `link` is 0 until a link= word is
// read; `caps` is 0 until a caps= word is read.
struct UartLinkPeerWords {
  int link;
  uint32_t caps;
  bool sawLink;
  bool sawCaps;
};

// True when `word` (not NUL-terminated, `len` bytes) is a key=value word: a
// non-empty key of [a-z0-9_] and a '='. Anything else is not an announcement.
inline bool uartLinkIsKeyValueWord(const char* word, size_t len) {
  if (!word || len < 2) return false;
  size_t i = 0;
  for (; i < len && word[i] != '='; ++i) {
    const char c = word[i];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
      return false;
  }
  return i > 0 && i < len;
}

// Reads one login word into `peer`. link=<decimal> and caps=<hex> are taken;
// any other key=value word is skipped (true: an addition this release does not
// know). Returns false only when the word is not key=value at all, or link= /
// caps= carries no number (a damaged announcement).
inline bool uartLinkReadPeerWord(const char* word, size_t len,
                                 UartLinkPeerWords& peer) {
  if (!uartLinkIsKeyValueWord(word, len)) return false;
  char buf[24];
  if (len >= 5 && memcmp(word, "link=", 5) == 0) {
    const size_t n = len - 5;
    if (n == 0 || n >= sizeof(buf)) return false;
    for (size_t i = 0; i < n; ++i)
      if (word[5 + i] < '0' || word[5 + i] > '9') return false;
    memcpy(buf, word + 5, n);
    buf[n] = '\0';
    const unsigned long v = strtoul(buf, nullptr, 10);
    peer.link = v > 1000000UL ? 1000000 : static_cast<int>(v);
    peer.sawLink = true;
    return true;
  }
  if (len >= 5 && memcmp(word, "caps=", 5) == 0) {
    const size_t n = len - 5;
    if (n == 0 || n > 8) return false;
    for (size_t i = 0; i < n; ++i) {
      const char c = word[5 + i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    memcpy(buf, word + 5, n);
    buf[n] = '\0';
    peer.caps = static_cast<uint32_t>(strtoul(buf, nullptr, 16));
    peer.sawCaps = true;
    return true;
  }
  return true;  // another key=value word: skipped
}

// The peer's number is one this side accepts: equal to or higher than its own.
inline bool uartLinkPeerAccepted(int peerLink) {
  return peerLink >= kUartLinkProtocolVersion;
}

// The capability bit an event needs, by its name (the word before the first
// space), or 0 for an event every peer takes. Only the five families above
// are optional.
inline uint32_t uartLinkEventCap(const char* text) {
  if (!text) return 0;
  auto starts = [text](const char* prefix) {
    return strncmp(text, prefix, strlen(prefix)) == 0;
  };
  if (starts("cm5_power_")) return kUartLinkCapPower;
  if (starts("cm5_fan_")) return kUartLinkCapFan;
  if (starts("llm_")) return kUartLinkCapLlm;
  if (starts("dictate_")) return kUartLinkCapDictation;
  if (starts("evenai_")) return kUartLinkCapEvenAi;
  return 0;
}
