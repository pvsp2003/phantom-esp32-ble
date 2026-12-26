#include "ble_broadcaster.h"

#include <Arduino.h>
#include <string.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_ble_api.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

BleBroadcaster Broadcaster;

// The Arduino core frees the BLE controller's memory at boot unless the sketch
// claims it via this weak hook (we bypass the Arduino BLE library, which is
// what normally claims it). Without this, btStartMode() refuses to start.
extern "C" bool bleInUse(void) { return true; }

#define LOGI(fmt, ...) Serial.printf("[ble] " fmt "\n", ##__VA_ARGS__)
#define LOGE(fmt, ...) Serial.printf("[ble] ERROR " fmt "\n", ##__VA_ARGS__)

// ------------------------------------------------------------- AdvPacket
bool AdvPacket::add(uint8_t type, const uint8_t *data, uint8_t dataLen) {
  // each AD structure = 1 length byte + 1 type byte + data
  if ((uint16_t)len + 2 + dataLen > ADV_MAX_LEN) return false;
  buf[len++] = dataLen + 1;
  buf[len++] = type;
  if (dataLen) memcpy(&buf[len], data, dataLen);
  len += dataLen;
  return true;
}

// ------------------------------------------------------------- GAP glue
static void gapCallback(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *p) {
  int status = 0;
  switch (event) {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
      status = p->adv_data_raw_cmpl.status; break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
      status = p->scan_rsp_data_raw_cmpl.status; break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
      status = p->adv_start_cmpl.status; break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
      status = p->adv_stop_cmpl.status; break;
    default:
      return;  // not interesting for a broadcaster
  }
  Broadcaster.onGapEvent((int)event, status);
}

void BleBroadcaster::onGapEvent(int event, int status) {
  lastEvent_ = event;
  lastStatus_ = status;
  if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT)
    state_ = status == ESP_BT_STATUS_SUCCESS ? AdvState::Advertising : AdvState::Error;
  else if (event == ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT && status == ESP_BT_STATUS_SUCCESS)
    state_ = AdvState::Idle;
  if (doneSem_) xSemaphoreGive((SemaphoreHandle_t)doneSem_);
}

bool BleBroadcaster::waitFor(int event, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (xSemaphoreTake((SemaphoreHandle_t)doneSem_, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) break;
    if (lastEvent_ == event) {
      if (lastStatus_ == ESP_BT_STATUS_SUCCESS) return true;
      LOGE("GAP event %d failed, status 0x%02x", event, lastStatus_);
      errors_++;
      return false;
    }
  }
  LOGE("timeout waiting for GAP event %d", event);
  errors_++;
  return false;
}

// ------------------------------------------------------------- lifecycle
bool BleBroadcaster::begin() {
  if (state_ != AdvState::Off) return true;
  doneSem_ = xSemaphoreCreateBinary();
  if (!doneSem_) { LOGE("no memory for semaphore"); return false; }

  // BLE-only controller mode: frees the Classic BT memory (~30 KB).
  if (!btStarted() && !btStartMode(BT_MODE_BLE)) {
    LOGE("BT controller failed to start");
    state_ = AdvState::Error;
    return false;
  }
  esp_err_t err;
  if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED &&
      (err = esp_bluedroid_init()) != ESP_OK) {
    LOGE("bluedroid init: %s", esp_err_to_name(err));
    state_ = AdvState::Error;
    return false;
  }
  if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED &&
      (err = esp_bluedroid_enable()) != ESP_OK) {
    LOGE("bluedroid enable: %s", esp_err_to_name(err));
    state_ = AdvState::Error;
    return false;
  }
  if ((err = esp_ble_gap_register_callback(gapCallback)) != ESP_OK) {
    LOGE("gap callback: %s", esp_err_to_name(err));
    state_ = AdvState::Error;
    return false;
  }
  state_ = AdvState::Idle;
  char mac[18];
  macString(mac);
  LOGI("ready, BLE 4.2 legacy advertising, address %s", mac);
  return true;
}

bool BleBroadcaster::setPayload(const AdvPacket &adv, const AdvPacket *scanRsp) {
  if (state_ == AdvState::Off || state_ == AdvState::Error) return false;
  if (adv.len == 0 || adv.len > ADV_MAX_LEN) { LOGE("bad adv length %u", adv.len); return false; }

  // Bluedroid copies the buffer, but takes a non-const pointer.
  if (esp_ble_gap_config_adv_data_raw((uint8_t *)adv.buf, adv.len) != ESP_OK ||
      !waitFor(ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT, 1000))
    return false;
  if (scanRsp) {
    if (scanRsp->len > ADV_MAX_LEN) { LOGE("bad scan rsp length"); return false; }
    if (esp_ble_gap_config_scan_rsp_data_raw((uint8_t *)scanRsp->buf, scanRsp->len) != ESP_OK ||
        !waitFor(ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT, 1000))
      return false;
  }
  updates_++;
  return true;
}

bool BleBroadcaster::setScanResponse(const AdvPacket &rsp) {
  if (state_ == AdvState::Off || state_ == AdvState::Error) return false;
  if (rsp.len > ADV_MAX_LEN) { LOGE("bad scan rsp length"); return false; }
  return esp_ble_gap_config_scan_rsp_data_raw((uint8_t *)rsp.buf, rsp.len) == ESP_OK &&
         waitFor(ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT, 1000);
}

bool BleBroadcaster::startRaw() {
  // units of 0.625 ms
  uint16_t units = (uint32_t)intervalMs_ * 1000 / 625;
  esp_ble_adv_params_t params = {};
  params.adv_int_min = units;
  params.adv_int_max = units;
  params.adv_type = ADV_TYPE_SCAN_IND;       // scannable, NOT connectable
  params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
  params.channel_map = ADV_CHNL_ALL;         // 37, 38, 39
  params.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;
  state_ = AdvState::Starting;
  if (esp_ble_gap_start_advertising(&params) != ESP_OK ||
      !waitFor(ESP_GAP_BLE_ADV_START_COMPLETE_EVT, 1000)) {
    state_ = AdvState::Error;
    return false;
  }
  LOGI("advertising ON, interval %u ms, tx %d dBm", intervalMs_, txPowerDbm());
  return true;
}

bool BleBroadcaster::start() {
  if (state_ == AdvState::Advertising) return true;
  if (state_ == AdvState::Off) return false;
  return startRaw();
}

bool BleBroadcaster::stop() {
  if (state_ != AdvState::Advertising) return true;
  state_ = AdvState::Stopping;
  if (esp_ble_gap_stop_advertising() != ESP_OK ||
      !waitFor(ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT, 1000)) {
    state_ = AdvState::Error;
    return false;
  }
  LOGI("advertising OFF");
  return true;
}

bool BleBroadcaster::setIntervalMs(uint16_t ms) {
  if (ms < 100 || ms > 10240) { LOGE("interval %u ms out of range 100..10240", ms); return false; }
  intervalMs_ = ms;
  if (state_ == AdvState::Advertising) return stop() && startRaw();
  return true;
}

static const int8_t kLevels[] = {-12, -9, -6, -3, 0, 3, 6, 9};

int8_t BleBroadcaster::setTxPowerDbm(int8_t dbm) {
  int best = 0;
  for (int i = 1; i < 8; i++)
    if (abs(kLevels[i] - dbm) < abs(kLevels[best] - dbm)) best = i;
  esp_err_t err = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, (esp_power_level_t)best);
  if (err != ESP_OK) { LOGE("tx power: %s", esp_err_to_name(err)); errors_++; }
  return kLevels[best];
}

int8_t BleBroadcaster::txPowerDbm() const {
  int lvl = esp_ble_tx_power_get(ESP_BLE_PWR_TYPE_ADV);
  return (lvl >= 0 && lvl < 8) ? kLevels[lvl] : 0;
}

const char *BleBroadcaster::stateName() const {
  switch (state_) {
    case AdvState::Off: return "OFF";
    case AdvState::Idle: return "IDLE";
    case AdvState::Starting: return "STARTING";
    case AdvState::Advertising: return "ADVERTISING";
    case AdvState::Stopping: return "STOPPING";
    default: return "ERROR";
  }
}

void BleBroadcaster::macString(char out[18]) const {
  const uint8_t *a = esp_bt_dev_get_address();
  if (!a) { strcpy(out, "??:??:??:??:??:??"); return; }
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[0], a[1], a[2], a[3], a[4], a[5]);
}
