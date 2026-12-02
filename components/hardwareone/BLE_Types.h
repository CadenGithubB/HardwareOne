#ifndef BLE_TYPES_H
#define BLE_TYPES_H

// ============================================================================
// Shared BLE Type Definitions
// ============================================================================
// Single source of truth for BLE enums and constants shared by the BLE
// server (BLE_Server.h), the Secure Channel and the notification sink.

enum BleConnectionState {
  BLE_STATE_IDLE = 0,
  BLE_STATE_ADVERTISING,
  BLE_STATE_SCANNING,
  BLE_STATE_CONNECTING,
  BLE_STATE_CONNECTED,
  BLE_STATE_DISCONNECTING
};

enum BleDeviceType {
  BLE_DEVICE_UNKNOWN = 0,
  BLE_DEVICE_GLASSES_LEFT,
  BLE_DEVICE_GLASSES_RIGHT,
  BLE_DEVICE_RING,
  BLE_DEVICE_PHONE,
  BLE_DEVICE_CUSTOM
};

#define BLE_MAX_CONNECTIONS 4

#endif // BLE_TYPES_H
