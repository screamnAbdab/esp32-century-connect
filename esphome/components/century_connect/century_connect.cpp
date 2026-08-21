#include "century_connect.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"

namespace esphome {
namespace century_connect {

static const char *const TAG = "century_connect";

void CenturyConnectComponent::setup() {
  // Nothing to do -- UARTDevice is already configured via the uart: block
  // the user declares in their own YAML (9600 8N1, matching the Atomic
  // RS485 Base's DE/RE auto-direction circuit, which needs no GPIO from us).
}

void CenturyConnectComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "Century Connect (Jandy ePump dialect)");
  ESP_LOGCONFIG(TAG, "  Pump address: 0x%02X", PUMP_ADDR);
}

size_t CenturyConnectComponent::build_frame_(uint8_t *out, uint8_t cmd, const uint8_t *data,
                                              size_t data_len) {
  size_t i = 0;
  out[i++] = 0x10;  // DLE
  out[i++] = 0x02;  // STX
  out[i++] = PUMP_ADDR;
  out[i++] = cmd;
  for (size_t d = 0; d < data_len; d++) out[i++] = data[d];
  uint8_t checksum = 0;
  for (size_t c = 0; c < i; c++) checksum += out[c];
  out[i++] = checksum;
  out[i++] = 0x10;  // DLE
  out[i++] = 0x03;  // ETX
  return i;
}

size_t CenturyConnectComponent::send_frame_and_receive_(uint8_t cmd, const uint8_t *data,
                                                          size_t data_len, uint8_t *rx_buf,
                                                          size_t rx_buf_size) {
  uint8_t frame[16];
  size_t frame_len = this->build_frame_(frame, cmd, data, data_len);

  while (this->available()) {
    uint8_t discard;
    this->read_byte(&discard);  // drain stale bytes
  }

  this->write_array(frame, frame_len);
  this->flush();

  ESP_LOGD(TAG, "TX: %s", format_hex_pretty(frame, frame_len).c_str());

  size_t rx_len = 0;
  uint32_t window_start = millis();
  while (millis() - window_start < RESPONSE_WINDOW_MS && rx_len < rx_buf_size) {
    if (this->available()) {
      this->read_byte(&rx_buf[rx_len]);
      rx_len++;
    }
  }

  if (rx_len > 0) {
    ESP_LOGD(TAG, "RX: %s", format_hex_pretty(rx_buf, rx_len).c_str());
  } else {
    ESP_LOGD(TAG, "RX: (no response)");
  }

  return rx_len;
}

bool CenturyConnectComponent::parse_reply_envelope_(const uint8_t *rx, size_t rx_len,
                                                      uint8_t &reply_cmd, const uint8_t *&data_out,
                                                      size_t &data_len_out) {
  if (rx_len < 7) return false;  // DLE STX DEST CMD CHECKSUM DLE ETX minimum
  if (rx[0] != 0x10 || rx[1] != 0x02) return false;
  if (rx[rx_len - 2] != 0x10 || rx[rx_len - 1] != 0x03) return false;

  uint8_t checksum = rx[rx_len - 3];
  uint8_t sum = 0;
  for (size_t i = 0; i < rx_len - 3; i++) sum += rx[i];
  if (sum != checksum) return false;

  reply_cmd = rx[3];
  data_out = &rx[4];
  data_len_out = rx_len - 7;
  return true;
}

void CenturyConnectComponent::send_go_() {
  uint8_t rx_buf[16];
  this->send_frame_and_receive_(0x41, nullptr, 0, rx_buf, sizeof(rx_buf));
}

void CenturyConnectComponent::poll_status_() {
  uint8_t rx_buf[32];
  size_t rx_len = this->send_frame_and_receive_(0x43, nullptr, 0, rx_buf, sizeof(rx_buf));

  uint8_t reply_cmd;
  const uint8_t *data;
  size_t data_len;
  if (!this->parse_reply_envelope_(rx_buf, rx_len, reply_cmd, data, data_len)) return;
  if (reply_cmd != 0x1F || data_len < 2 || data[0] != 0x43) return;

  bool running = (data[1] == 0x0B);
  if (this->running_binary_sensor_ != nullptr) {
    this->running_binary_sensor_->publish_state(running);
  }
}

// Byte layout (found 2026-08-21 against the Arduino build -- see CLAUDE.md):
// data[2] is just an echo of the 0x05 query sub-parameter we send, not part
// of the value. The real 16-bit watts value is data[3] (lo) / data[4] (hi).
void CenturyConnectComponent::poll_watts_() {
  static const uint8_t query_data[] = {0x00, 0x05};
  uint8_t rx_buf[32];
  size_t rx_len =
      this->send_frame_and_receive_(0x45, query_data, sizeof(query_data), rx_buf, sizeof(rx_buf));

  uint8_t reply_cmd;
  const uint8_t *data;
  size_t data_len;
  if (!this->parse_reply_envelope_(rx_buf, rx_len, reply_cmd, data, data_len)) return;
  if (reply_cmd != 0x1F || data_len < 5 || data[0] != 0x45) return;

  uint16_t watts = (uint16_t) data[4] * 256 + data[3];
  if (this->watts_sensor_ != nullptr) {
    this->watts_sensor_->publish_state(watts);
  }
}

void CenturyConnectComponent::update() {
  this->send_go_();
  this->poll_status_();
  this->poll_watts_();
}

}  // namespace century_connect
}  // namespace esphome
