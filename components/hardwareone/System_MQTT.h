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
