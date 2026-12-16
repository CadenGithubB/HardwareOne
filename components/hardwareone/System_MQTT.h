/**
 * System_MQTT - Home Assistant MQTT Integration
 */

#ifndef SYSTEM_MQTT_H
#define SYSTEM_MQTT_H

#include "System_BuildConfig.h"

#include <stddef.h>
#include <string.h>

// One row of the external sensor table, copied out under its lock. Text is
// UTF-8, cut on a character boundary to fit; `valueCut` marks a value that
// arrived longer than `value` holds.
struct MqttExternalSensorInfo {
  char topic[128];
  char name[32];
  char value[128];
  bool valueCut;
  unsigned long lastUpdate;  // millis() of the last message
};

// Length of the first at most `max` bytes of the UTF-8 text `s`, never ending
// inside a character.
inline size_t mqttUtf8ShownLen(const char* s, size_t max) {
  size_t n = strnlen(s, max + 1);
  if (n <= max) return n;
  n = max;
  while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
  return n;
}

// Longest broker host: the longest DNS name.
constexpr size_t kMqttHostMaxLen = 253;

// Why `host` cannot be the broker host, or nullptr when it can. Allowed: a
// host name or IPv4 address (letters, digits, '.', '-', '_') or an IPv6
// address in brackets. Nothing that would reshape the broker URI (scheme,
// port, path, user@). Any address is fine, LAN included: only admins set it.
inline const char* mqttHostProblem(const char* host) {
  const size_t n = host ? strnlen(host, kMqttHostMaxLen + 1) : 0;
  if (n == 0) return "MQTT host is empty";
  if (n > kMqttHostMaxLen) return "MQTT host is longer than 253 characters";
  if (host[0] == '[') {
    if (n < 4 || host[n - 1] != ']') return "MQTT host: an IPv6 address needs both brackets, e.g. [fd00::10]";
    for (size_t i = 1; i + 1 < n; i++) {
      const char c = host[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
            c == ':' || c == '.')) {
        return "MQTT host: an IPv6 address in brackets holds only hex digits, ':' and '.'";
      }
    }
    return nullptr;
  }
  if (host[0] == '-' || host[0] == '.') return "MQTT host must start with a letter or digit";
  for (size_t i = 0; i < n; i++) {
    const char c = host[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          c == '.' || c == '-' || c == '_')) {
      return "MQTT host takes a host name or IP address only: letters, digits, '.', '-', '_' "
             "(no mqtt://, port, '/' or '@'; IPv6 goes in [brackets]; the port is mqttport)";
    }
  }
  return nullptr;
}

#if ENABLE_WIFI && ENABLE_MQTT

#include <Arduino.h>

// MQTT lifecycle functions
bool startMqtt();
// Requests main-loop-affine teardown. Returns false only when already stopped;
// true means shutdown is scheduled or already in progress.
bool stopMqtt();
void mqttTick();
bool isMqttConnected();

// Live "the MQTT client is started" state. Deliberately NOT isMqttConnected():
// that reports broker-connected, which is async and false during a handshake, so
// a started-but-connecting client would read as stopped. Callers asking "is MQTT
// on right now" want this; callers asking "can I publish" want isMqttConnected().
bool isMqttStarted();

// MQTT publishing
void publishMqttSensorData();

// External sensor access (for web page)
int getExternalSensorCount();
bool getExternalSensor(int index, MqttExternalSensorInfo& out);

// MQTT CLI commands
const char* cmd_openmqtt(const String& args);
const char* cmd_closemqtt(const String& args);
const char* cmd_mqttstatus(const String& args);

#else

#include <Arduino.h>

// Stubs when MQTT is disabled
inline bool startMqtt() { return false; }
inline bool stopMqtt() { return false; }
inline void mqttTick() {}
inline void publishMqttSensorData() {}
inline bool isMqttConnected() { return false; }
inline bool isMqttStarted() { return false; }
inline int getExternalSensorCount() { return 0; }
inline bool getExternalSensor(int, MqttExternalSensorInfo&) { return false; }

#endif // ENABLE_WIFI && ENABLE_MQTT

#endif // SYSTEM_MQTT_H
