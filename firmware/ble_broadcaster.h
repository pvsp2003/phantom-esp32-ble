// PHANTOM — BLE legacy-advertising broadcaster for the classic ESP32 (BLE 4.2).
//
// Talks to Bluedroid's raw GAP API so every advertising byte is under our
// control. All buffers are fixed-size; nothing is heap-allocated after begin().
#pragma once
#include <stdint.h>
#include <stddef.h>

// Legacy advertising PDU payload limit (BLE 4.x). Same for scan response.
static const uint8_t ADV_MAX_LEN = 31;

// AD types we use (Bluetooth Assigned Numbers, "Common Data Types").
enum AdType : uint8_t {
  AD_FLAGS          = 0x01,
  AD_UUID16_LIST    = 0x03,  // complete list of 16-bit service UUIDs
  AD_UUID128_LIST   = 0x07,  // complete list of 128-bit service UUIDs
  AD_NAME_SHORT     = 0x08,
  AD_NAME_COMPLETE  = 0x09,
  AD_TX_POWER       = 0x0A,
  AD_SERVICE_DATA16 = 0x16,
  AD_MANUFACTURER   = 0xFF,
};

// Builds one advertising/scan-response payload as a sequence of
// [len][type][data...] structures. Refuses anything that would overflow,
// so a malformed packet can never reach the radio.
struct AdvPacket {
  uint8_t buf[ADV_MAX_LEN];
  uint8_t len = 0;

  void clear() { len = 0; }
  uint8_t freeBytes() const { return ADV_MAX_LEN - len; }
  bool add(uint8_t type, const uint8_t *data, uint8_t dataLen);
  bool addByte(uint8_t type, uint8_t v) { return add(type, &v, 1); }
};

enum class AdvState : uint8_t { Off, Idle, Starting, Advertising, Stopping, Error };

class BleBroadcaster {
 public:
  // Brings up the BLE controller + Bluedroid host. Returns false on failure.
  bool begin();

  // Push new payloads. Safe while advertising: the radio switches to the new
  // data on its next advertising event (no stop/start gap).
  bool setPayload(const AdvPacket &adv, const AdvPacket *scanRsp = nullptr);
  bool setScanResponse(const AdvPacket &scanRsp);

  bool start();
  bool stop();

  // Advertising interval in ms. Scannable/non-connectable adverts must be
  // >= 100 ms (BLE 4.2 spec); max 10240 ms. Restarts advertising if running.
  bool setIntervalMs(uint16_t ms);
  uint16_t intervalMs() const { return intervalMs_; }

  // Requested dBm is rounded to the nearest supported ESP32 level
  // (-12,-9,-6,-3,0,3,6,9). Returns the level actually applied.
  int8_t setTxPowerDbm(int8_t dbm);
  int8_t txPowerDbm() const;

  AdvState state() const { return state_; }
  const char *stateName() const;
  void macString(char out[18]) const;
  uint32_t payloadUpdates() const { return updates_; }
  uint32_t errors() const { return errors_; }

  // Internal: called from the GAP event callback.
  void onGapEvent(int event, int status);

 private:
  bool waitFor(int event, uint32_t timeoutMs);
  bool startRaw();

  volatile AdvState state_ = AdvState::Off;
  uint16_t intervalMs_ = 200;
  volatile int lastEvent_ = -1;
  volatile int lastStatus_ = 0;
  uint32_t updates_ = 0;
  uint32_t errors_ = 0;
  void *doneSem_ = nullptr;  // SemaphoreHandle_t, kept opaque in the header
};

extern BleBroadcaster Broadcaster;
