#include "century_connect.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/components/json/json_util.h"
#include <algorithm>
#include <cstring>
#include <cstdio>

namespace esphome {
namespace century_connect {

static const char *const TAG = "century_connect";

namespace {
// Length-prefixed fixed-size buffer for storing the schedule JSON via
// global_preferences, which only accepts trivially-copyable (POD) types --
// same pattern as esphome/components/template/text/template_text.h's
// TextSaver<SZ>, just with a 2-byte length (SCHEDULE_JSON_MAX_LEN exceeds
// what a 1-byte prefix can address).
struct SchedulePrefBuffer {
  uint16_t len;
  char data[SCHEDULE_JSON_MAX_LEN];
} __attribute__((packed));
}  // namespace

void CenturyConnectComponent::setup() {
  this->schedule_pref_ =
      global_preferences->make_preference<SchedulePrefBuffer>(fnv1a_hash("century_connect_schedule"));
  this->priming_duration_pref_ =
      global_preferences->make_preference<uint32_t>(fnv1a_hash("century_connect_priming_s"));

  this->load_priming_duration_from_flash_();
  this->load_schedule_from_flash_();
  if (this->schedule_text_sensor_ != nullptr) {
    this->schedule_text_sensor_->publish_state(this->current_schedule_json_);
  }

  this->register_service(&CenturyConnectComponent::on_set_schedule, "set_schedule", {"schedule_json"});
  this->register_service(&CenturyConnectComponent::on_override, "override", {"rpm", "duration_s"});
  this->register_service(&CenturyConnectComponent::on_set_priming_duration, "set_priming_duration", {"seconds"});
}

void CenturyConnectComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "Century Connect (Jandy ePump dialect)");
  ESP_LOGCONFIG(TAG, "  Pump address: 0x%02X", PUMP_ADDR);
  ESP_LOGCONFIG(TAG, "  Schedule entries: %d", this->schedule_count_);
  ESP_LOGCONFIG(TAG, "  Priming duration: %lus", this->priming_duration_s_);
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
  this->pump_confirmed_running_ = running;  // only updated on a valid reply -- see header comment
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

// Commands the pump to a specific RPM. A real "set speed" command, resent
// every control cycle as a heartbeat -- see CLAUDE.md's 0x44-vs-0x45
// asymmetry note.
void CenturyConnectComponent::command_rpm_(uint16_t rpm) {
  uint16_t raw = rpm * 4;
  uint8_t data[3] = {0x00, (uint8_t) (raw & 0xFF), (uint8_t) ((raw >> 8) & 0xFF)};

  uint8_t rx_buf[32];
  size_t rx_len = this->send_frame_and_receive_(0x44, data, sizeof(data), rx_buf, sizeof(rx_buf));

  uint8_t reply_cmd;
  const uint8_t *reply_data;
  size_t data_len;
  if (!this->parse_reply_envelope_(rx_buf, rx_len, reply_cmd, reply_data, data_len)) return;
  if (reply_cmd != 0x1F || data_len < 4 || reply_data[0] != 0x44) return;

  uint16_t confirmed_rpm = ((uint16_t) reply_data[3] * 256 + reply_data[2]) / 4;
  if (this->rpm_sensor_ != nullptr) {
    this->rpm_sensor_->publish_state(confirmed_rpm);
  }
}

// Stop (0x42): the dedicated, unambiguous stop command -- never RPM=0 via
// 0x44, that path is unverified. Also overwrites watts to 0: confirmed
// 2026-08-21 against real hardware (motor power-cycled, and separately
// tested live under Go + 0x44 RPM=0) that the motor always returns a fixed
// ~1280 for the 0x45 query whenever real RPM is ~0, regardless of command
// sequence -- not a live reading.
void CenturyConnectComponent::command_stop_() {
  uint8_t rx_buf[32];
  this->send_frame_and_receive_(0x42, nullptr, 0, rx_buf, sizeof(rx_buf));
  if (this->rpm_sensor_ != nullptr) {
    this->rpm_sensor_->publish_state(0);
  }
  if (this->watts_sensor_ != nullptr) {
    this->watts_sensor_->publish_state(0);
  }
}

bool CenturyConnectComponent::parse_schedule_json_(const std::string &json_str) {
  JsonDocument doc = json::parse_json(json_str);
  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull() || arr.size() == 0 || arr.size() > MAX_SCHEDULE_ENTRIES) return false;

  ScheduleEntry parsed[MAX_SCHEDULE_ENTRIES];
  int count = 0;
  for (JsonObject entry : arr) {
    const char *time_str = entry["time"];
    long rpm = entry["rpm"] | -1;
    if (!time_str || rpm < 0 || rpm > RPM_MAX) return false;

    int hh = -1, mm = -1;
    if (sscanf(time_str, "%d:%d", &hh, &mm) != 2) return false;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;

    parsed[count].minute_of_day = (uint16_t) (hh * 60 + mm);
    parsed[count].rpm = (uint16_t) rpm;
    count++;
  }

  // Insertion sort ascending by minute_of_day (count is small, simplicity over speed).
  for (int i = 1; i < count; i++) {
    ScheduleEntry key = parsed[i];
    int j = i - 1;
    while (j >= 0 && parsed[j].minute_of_day > key.minute_of_day) {
      parsed[j + 1] = parsed[j];
      j--;
    }
    parsed[j + 1] = key;
  }

  for (int i = 0; i < count; i++) this->schedule_[i] = parsed[i];
  this->schedule_count_ = count;
  return true;
}

uint16_t CenturyConnectComponent::scheduled_rpm_for_minute_(int minute_of_day) const {
  if (this->schedule_count_ == 0) return 0;
  int best = this->schedule_count_ - 1;  // wraps from the last entry of the "previous day"
  for (int i = 0; i < this->schedule_count_; i++) {
    if (this->schedule_[i].minute_of_day <= minute_of_day) best = i;
    else break;  // sorted ascending, so nothing further can match
  }
  return this->schedule_[best].rpm;
}

void CenturyConnectComponent::save_schedule_to_flash_() {
  SchedulePrefBuffer buf{};
  size_t len = std::min(this->current_schedule_json_.size(), SCHEDULE_JSON_MAX_LEN);
  buf.len = (uint16_t) len;
  memcpy(buf.data, this->current_schedule_json_.data(), len);
  this->schedule_pref_.save(&buf);
  global_preferences->sync();
}

void CenturyConnectComponent::load_schedule_from_flash_() {
  SchedulePrefBuffer buf{};
  if (!this->schedule_pref_.load(&buf)) return;  // never saved before
  if (buf.len == 0 || buf.len > SCHEDULE_JSON_MAX_LEN) return;

  std::string json_str(buf.data, buf.len);
  if (this->parse_schedule_json_(json_str)) {
    this->current_schedule_json_ = json_str;
    ESP_LOGD(TAG, "Loaded schedule from flash");
  } else {
    ESP_LOGW(TAG, "Stored schedule was invalid, ignoring");
  }
}

void CenturyConnectComponent::save_priming_duration_to_flash_() {
  this->priming_duration_pref_.save(&this->priming_duration_s_);
  global_preferences->sync();
}

void CenturyConnectComponent::load_priming_duration_from_flash_() {
  uint32_t seconds = 0;
  if (this->priming_duration_pref_.load(&seconds) && seconds > 0) {
    this->priming_duration_s_ = seconds;
    ESP_LOGD(TAG, "Loaded priming duration from flash: %lus", seconds);
  }
}

// Prefers the real time source; if it hasn't synced yet, falls back to a
// synthetic "boot = 12:00 AM" clock derived from millis() so the schedule
// still runs instead of leaving the pump idle indefinitely -- same
// fallback src/main.cpp uses. real_time reports which source was used.
int CenturyConnectComponent::current_minute_of_day_(bool &real_time) const {
  if (this->time_ != nullptr) {
    ESPTime now = this->time_->now();
    if (now.is_valid()) {
      real_time = true;
      return now.hour * 60 + now.minute;
    }
  }
  real_time = false;
  uint32_t minutes_since_boot = millis() / 60000UL;
  return (int) (minutes_since_boot % 1440UL);
}

void CenturyConnectComponent::on_set_schedule(std::string schedule_json) {
  if (this->parse_schedule_json_(schedule_json)) {
    this->current_schedule_json_ = schedule_json;
    this->save_schedule_to_flash_();
    if (this->schedule_text_sensor_ != nullptr) {
      this->schedule_text_sensor_->publish_state(schedule_json);
    }
    ESP_LOGD(TAG, "Schedule updated and saved to flash");
  } else {
    ESP_LOGW(TAG, "Rejected invalid schedule JSON");
  }
}

void CenturyConnectComponent::on_override(int32_t rpm, int32_t duration_s) {
  if (duration_s <= 0) {
    this->override_active_ = false;
    ESP_LOGD(TAG, "Override cancelled");
    return;
  }
  if (rpm < 0) rpm = 0;
  if (rpm > RPM_MAX) rpm = RPM_MAX;
  this->override_active_ = true;
  this->override_rpm_ = (uint16_t) rpm;
  this->override_end_millis_ = millis() + (uint32_t) duration_s * 1000UL;
  ESP_LOGD(TAG, "Override active: %ld RPM for %lds", (long) rpm, (long) duration_s);
}

void CenturyConnectComponent::on_set_priming_duration(int32_t seconds) {
  if (seconds < 0) seconds = 0;
  if (seconds > (int32_t) PRIMING_DURATION_MAX_S) seconds = (int32_t) PRIMING_DURATION_MAX_S;
  this->priming_duration_s_ = (uint32_t) seconds;
  this->save_priming_duration_to_flash_();
  ESP_LOGD(TAG, "Priming duration set to %lds", (long) seconds);
}

void CenturyConnectComponent::update() {
  if (this->control_half_cycle_next_) {
    if (this->override_active_ && millis() >= this->override_end_millis_) {
      this->override_active_ = false;
      ESP_LOGD(TAG, "Override expired, resuming schedule");
    }

    uint16_t desired_rpm;  // what the schedule/override wants, before priming is applied
    if (this->override_active_) {
      desired_rpm = this->override_rpm_;
    } else {
      bool real_time;
      int minute_of_day = this->current_minute_of_day_(real_time);
      desired_rpm = this->scheduled_rpm_for_minute_(minute_of_day);
      if (!real_time) {
        ESP_LOGD(TAG, "(clock not yet synced -- using boot-relative fallback time)");
      }
    }

    // Start priming if we're about to go from confirmed-not-running to running.
    if (!this->priming_ && desired_rpm > 0 && !this->pump_confirmed_running_) {
      this->priming_ = true;
      this->priming_end_millis_ = millis() + this->priming_duration_s_ * 1000UL;
      ESP_LOGD(TAG, "Starting priming cycle (%lus @ max RPM)", this->priming_duration_s_);
    }
    // Finish priming once its timer elapses.
    if (this->priming_ && millis() >= this->priming_end_millis_) {
      this->priming_ = false;
    }
    // Abort priming early if the desired state changed back to stopped
    // (e.g. an override was cancelled mid-prime) -- no point priming a
    // pump we're about to stop anyway.
    if (this->priming_ && desired_rpm == 0) {
      this->priming_ = false;
    }

    uint16_t target_rpm = this->priming_ ? PRIMING_RPM : desired_rpm;

    if (target_rpm > 0) {
      // Order matches the real captured Jandy panel<->ePump traffic
      // (aqualinkd's epump.h): RPM setpoint first, then Go.
      this->command_rpm_(target_rpm);
      this->send_go_();
    } else {
      this->command_stop_();
    }
  } else {
    // Telemetry half-cycle: matches the real panel polling Status/Watts on
    // its own alternating cadence rather than every tick.
    this->poll_status_();
    this->poll_watts_();
  }
  this->control_half_cycle_next_ = !this->control_half_cycle_next_;

  if (this->priming_binary_sensor_ != nullptr) {
    this->priming_binary_sensor_->publish_state(this->priming_);
  }
  if (this->override_remaining_sensor_ != nullptr) {
    uint32_t remaining_s = 0;
    if (this->override_active_ && this->override_end_millis_ > millis()) {
      remaining_s = (this->override_end_millis_ - millis()) / 1000;
    }
    this->override_remaining_sensor_->publish_state(remaining_s);
  }
}

}  // namespace century_connect
}  // namespace esphome
