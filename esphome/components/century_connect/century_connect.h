#pragma once

#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/binary_sensor/binary_sensor.h"

namespace esphome {
namespace century_connect {

// Century VGreen Evo (Century Connect Automation Mode, DIP #3+#4 ON) speaking
// the Jandy ePump RS-485 dialect. Protocol details, checksum math, and the
// critical "Go" (0x41) finding are all ported from the verified Arduino
// implementation -- see src/main.cpp and CLAUDE.md in the repo root.
static const uint8_t PUMP_ADDR = 0x78;        // motor address 1
static const uint32_t RESPONSE_WINDOW_MS = 300;

// Phase 1: protocol bring-up only. Sends Go/Status/Watts every update() cycle
// and exposes what those three (side-effect-free) commands report. No RPM
// command, no schedule/priming/override yet -- those need real hardware
// verification of this layer first, same order of operations as the
// original Arduino bring-up.
class CenturyConnectComponent : public uart::UARTDevice, public PollingComponent {
 public:
  void setup() override;
  void update() override;
  void dump_config() override;

  void set_watts_sensor(sensor::Sensor *s) { watts_sensor_ = s; }
  void set_running_binary_sensor(binary_sensor::BinarySensor *s) { running_binary_sensor_ = s; }

 protected:
  // Build a Jandy-framed message: DLE STX DEST CMD [DATA...] CHECKSUM DLE ETX.
  // Checksum = sum of every byte from the leading DLE through the last data
  // byte, mod 256. Identical to buildFrame() in src/main.cpp.
  size_t build_frame_(uint8_t *out, uint8_t cmd, const uint8_t *data, size_t data_len);

  // Sends a frame and captures whatever comes back within RESPONSE_WINDOW_MS.
  // Identical in spirit to sendFrameAndReceive() in src/main.cpp, using
  // UARTDevice's write_array/available/read_byte instead of Serial2.
  size_t send_frame_and_receive_(uint8_t cmd, const uint8_t *data, size_t data_len,
                                  uint8_t *rx_buf, size_t rx_buf_size);

  // Validates a reply's envelope and points reply_cmd/data_out/data_len_out
  // at the payload between CMD and CHECKSUM. Identical to
  // parseReplyEnvelope() in src/main.cpp.
  bool parse_reply_envelope_(const uint8_t *rx, size_t rx_len, uint8_t &reply_cmd,
                              const uint8_t *&data_out, size_t &data_len_out);

  // Go (0x41): sent continuously and repeatedly throughout a real Jandy
  // panel<->ePump session (confirmed from captured traffic), not a one-time
  // ping. Its absence was the reason the pump would accept/echo RPM-set
  // commands but never physically run -- see CLAUDE.md's protocol section.
  void send_go_();

  // Status (0x43): no data, confirmed safe/side-effect-free.
  void poll_status_();

  // Watts (0x45): fixed query payload {0x00, 0x05}, confirmed read-only.
  void poll_watts_();

  sensor::Sensor *watts_sensor_{nullptr};
  binary_sensor::BinarySensor *running_binary_sensor_{nullptr};
};

}  // namespace century_connect
}  // namespace esphome
