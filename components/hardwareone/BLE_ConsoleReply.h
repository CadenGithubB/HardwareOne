#pragma once
// Request ids and verdicts on the Bluetooth app console: the GATT command
// service (plaintext or Secure Channel) and the phone link's console stream
// (COMMAND in, TEXT/BLOB out). Pure and allocation-free (no BLE, OS or
// Arduino), so host tools can share it.
//
// The shape is the UART host link's (System_UartLinkFraming.h), so a client
// sees one form on every machine link:
//
//   request  ->  @<id> <command line>
//   reply    <-  @<id> ok <len>\n<len bytes of body>
//                @<id> err <code> <len>\n<len bytes of body>
//   output   <-  @<id> out <len>\n<len bytes>     (the command's own printed
//                lines and a binary body such as `fileread ... bin`, before its
//                reply; zero or more per request)
//
// <id> is 1-8 lowercase hex digits chosen by the client and echoed verbatim.
// <len> is plain decimal and equals the bytes after the header line: one
// Bluetooth message (a Secure Channel message, a plaintext notification, or a
// TEXT/BLOB chain) carries one header and its body, with no trailing newline.
// ok/err is the verdict the reply's producer reported (the executor's ok flag
// for a registry command), never a reading of the text. <code> is one word
// from the table below; the body is the human text. Exactly one ok/err reply
// answers every framed request.
//
// A line without the "@<id> " prefix keeps the unframed behaviour (a human
// with a generic BLE tool): the reply text alone. Unsolicited messages (#NOTIF
// cards, CARD and MIRROR records, the console mirror, session notices) never
// carry a header.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace hw1reply {

// The reply format above, as `versions` names it (console_reply_format). An
// addition (an err code, a header word a reader skips) never raises it.
constexpr unsigned kFormatVersion = 1;

// The machine codes an err reply carries: the UART link's words (snake_case,
// the mesh answer vocabulary) plus Bluetooth's own. A reader treats a code it
// does not know as "failed".
constexpr char kFailed[] = "failed";                    // the command ran and failed
constexpr char kBadRequest[] = "bad_request";           // the line could not be used (usage, too long)
constexpr char kUnknownCommand[] = "unknown_command";   // no such command in this build
constexpr char kDenied[] = "denied";                    // this account may not run it
constexpr char kAuthRequired[] = "auth_required";       // log in first (or again)
constexpr char kAuthFailed[] = "auth_failed";           // wrong user name or password
constexpr char kLockedOut[] = "locked_out";             // too many failed logins; wait
constexpr char kBusy[] = "busy";                        // not run (queue full, no memory); retry
constexpr char kReplyLost[] = "reply_lost";             // the command ran; its reply could not be
                                                        // delivered (no memory, or too long for one
                                                        // plaintext notification): never retry blindly
constexpr char kSecureChannelRequired[] = "secure_channel_required";  // send it over the Secure Channel

constexpr size_t kIdMax = 8, kIdStorage = kIdMax + 1;
constexpr size_t kCodeMax = 24;
// "@" + 8 id digits + " err " + code + " " + 10 length digits + "\n".
constexpr size_t kHeaderMax = 1 + kIdMax + 5 + kCodeMax + 1 + 10 + 1;
static_assert(sizeof(kSecureChannelRequired) - 1 <= kCodeMax, "every code fits the header");

// The length of the "@<id> " prefix that opens `line` (the '@', 1-8 digits of
// [0-9a-f] and one space), or 0 when the line is not a framed request. On
// success the id is copied, NUL-terminated, into idOut (kIdStorage bytes); on
// failure idOut is left empty. The command line is what follows the prefix.
inline size_t requestPrefix(const char* line, size_t len, char* idOut) {
  if (idOut) idOut[0] = '\0';
  if (!line || len < 3 || line[0] != '@') return 0;
  size_t digits = 0;
  while (1 + digits < len) {
    const char c = line[1 + digits];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) break;
    if (++digits > kIdMax) return 0;
  }
  if (digits == 0 || 1 + digits >= len || line[1 + digits] != ' ') return 0;
  if (idOut) {
    std::memcpy(idOut, line + 1, digits);
    idOut[digits] = '\0';
  }
  return digits + 2;
}

inline bool idValid(const char* id) {
  if (!id || !id[0]) return false;
  size_t n = 0;
  for (; id[n]; ++n) {
    const char c = id[n];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) || n + 1 > kIdMax) return false;
  }
  return true;
}

inline bool codeValid(const char* code) {
  if (!code || !(code[0] >= 'a' && code[0] <= 'z')) return false;
  size_t n = 0;
  for (; code[n]; ++n) {
    const char c = code[n];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') || n + 1 > kCodeMax) return false;
  }
  return true;
}

enum class Kind : uint8_t { Ok, Err, Out };

// The header line ("@<id> ok <len>\n", "@<id> err <code> <len>\n" or
// "@<id> out <len>\n") into dst. Returns its length, or 0 when the id or code
// is not valid or dst cannot hold it (plus a NUL, not part of the wire bytes).
// A null code on Err means "failed"; code is ignored otherwise.
inline size_t header(char* dst, size_t cap, const char* id, Kind kind, const char* code, size_t bodyLen) {
  if (!dst || !cap) return 0;
  dst[0] = '\0';
  if (!idValid(id)) return 0;
  int n = 0;
  const unsigned long len = static_cast<unsigned long>(bodyLen);
  if (kind == Kind::Err) {
    if (!code) code = kFailed;
    if (!codeValid(code)) return 0;
    n = std::snprintf(dst, cap, "@%s err %s %lu\n", id, code, len);
  } else {
    n = std::snprintf(dst, cap, "@%s %s %lu\n", id, kind == Kind::Ok ? "ok" : "out", len);
  }
  if (n <= 0 || static_cast<size_t>(n) >= cap) {
    dst[0] = '\0';
    return 0;
  }
  return static_cast<size_t>(n);
}

}  // namespace hw1reply
