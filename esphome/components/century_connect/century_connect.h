#pragma once

#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/uart/uart.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/components/time/real_time_clock.h"
#include "esphome/components/api/custom_api_device.h"

namespace esphome {
namespace century_connect {

// Century VGreen Evo (Century Connect Automation Mode, DIP #3+#4 ON) speaking
// the Jandy ePump RS-485 dialect. Protocol details, checksum math, and the
// critical "Go" (0x41) finding are all ported from the verified Arduino
// implementation -- see src/main.cpp and CLAUDE.md in the repo root.
static const uint8_t PUMP_ADDR = 0x78;        // motor address 1
static const uint32_t RESPONSE_WINDOW_MS = 300;

static const uint16_t RPM_MAX = 3450;
static const int MAX_SCHEDULE_ENTRIES = 16;
// Worst case: 16 entries x {"time":"HH:MM","rpm":65535}, ~= 480 bytes; 512
// leaves margin. Length-prefixed uint8_t buffer, same pattern as
// esphome/components/template/text/template_text.h's TextSaver<SZ>, since
// ESPPreferenceObject only supports trivially-copyable (POD) types.
static const size_t SCHEDULE_JSON_MAX_LEN = 512;

// Priming: whenever the pump transitions from stopped to running, the
// motor's own native schedules always run 3 minutes @ 3450 RPM first to
// clear air from the pump basket/suction line before settling to the real
// target speed. Century Connect Automation Mode has no built-in priming of
// its own, so the automation system (us) replicates it -- see src/main.cpp
// and CLAUDE.md for the full rationale. Duration is configurable/persisted;
// this is just the default until a value has ever been saved.
static const uint16_t PRIMING_RPM = 3450;
static const uint32_t PRIMING_DURATION_DEFAULT_S = 60;
static const uint32_t PRIMING_DURATION_MAX_S = 600;

// "From this time-of-day until the next entry, run at this RPM." Sorted
// ascending by minute_of_day; the last entry wraps around through midnight.
struct ScheduleEntry {
  uint16_t minute_of_day;  // 0-1439
  uint16_t rpm;
};

class CenturyConnectComponent : public uart::UARTDevice,
                                 public PollingComponent,
                                 public api::CustomAPIDevice {
 public:
  void setup() override;
  void update() override;
  void dump_config() override;

  void set_watts_sensor(sensor::Sensor *s) { watts_sensor_ = s; }
  void set_rpm_sensor(sensor::Sensor *s) { rpm_sensor_ = s; }
  void set_override_remaining_sensor(sensor::Sensor *s) { override_remaining_sensor_ = s; }
  void set_running_binary_sensor(binary_sensor::BinarySensor *s) { running_binary_sensor_ = s; }
  void set_priming_binary_sensor(binary_sensor::BinarySensor *s) { priming_binary_sensor_ = s; }
  void set_schedule_text_sensor(text_sensor::TextSensor *s) { schedule_text_sensor_ = s; }
  void set_time(time::RealTimeClock *t) { time_ = t; }

  // Native HA services (api: {custom_services: true} required in YAML).
  // Registered in setup(); exposed to HA as esphome.<device>_set_schedule /
  // esphome.<device>_override.
  void on_set_schedule(std::string schedule_json);
  // Must be int32_t, not int -- esphome::api::UserServiceDynamic only has a
  // compiled get_execute_arg_value<T>()/to_service_arg_type<T>() template
  // specialization for int32_t, not plain int (distinct types on this
  // toolchain despite the same width; a plain `int` here fails at link
  // time with "undefined reference").
  void on_override(int32_t rpm, int32_t duration_s);
  void on_set_priming_duration(int32_t seconds);

 protected:
  // --- Protocol layer (unchanged from Phase 1) ---
  size_t build_frame_(uint8_t *out, uint8_t cmd, const uint8_t *data, size_t data_len);
  size_t send_frame_and_receive_(uint8_t cmd, const uint8_t *data, size_t data_len, uint8_t *rx_buf,
                                  size_t rx_buf_size);
  bool parse_reply_envelope_(const uint8_t *rx, size_t rx_len, uint8_t &reply_cmd, const uint8_t *&data_out,
                              size_t &data_len_out);
  void send_go_();
  void poll_status_();
  void poll_watts_();

  // Set RPM (0x44): a real "set speed" command, resent every control cycle
  // as a heartbeat -- see CLAUDE.md's 0x44-vs-0x45-asymmetry note. Publishes
  // the motor's confirmed RPM on a valid reply.
  void command_rpm_(uint16_t rpm);
  // Stop (0x42): the dedicated, unambiguous stop command -- never RPM=0 via
  // 0x44, that path is unverified. Also overwrites watts to 0, since the
  // motor's 0x45 reply is a fixed, meaningless ~1280 whenever real RPM is
  // ~0 (confirmed 2026-08-21 against real hardware -- see CLAUDE.md).
  void command_stop_();

  // --- Schedule persistence + lookup ---
  // Parses a schedule JSON array like [{"time":"06:00","rpm":1750}, ...]
  // into schedule_ (sorted ascending by minute_of_day). Leaves the existing
  // schedule untouched and returns false if malformed/empty/oversized/out
  // of range -- identical validation to src/main.cpp's parseScheduleJson().
  bool parse_schedule_json_(const std::string &json);
  // Looks up the scheduled RPM for a given minute-of-day. 0 (stopped) if no
  // schedule has ever been loaded.
  uint16_t scheduled_rpm_for_minute_(int minute_of_day) const;
  void save_schedule_to_flash_();
  void load_schedule_from_flash_();
  void save_priming_duration_to_flash_();
  void load_priming_duration_from_flash_();

  // Current time-of-day in minutes (0-1439). Prefers the real time source;
  // if it hasn't synced yet (ESPTime::is_valid() false), falls back to a
  // synthetic "boot = 12:00 AM" clock derived from millis(), same as
  // src/main.cpp, so the schedule still runs instead of leaving the pump
  // idle indefinitely. real_time reports which source was used.
  int current_minute_of_day_(bool &real_time) const;

  // --- Protocol layer state ---
  sensor::Sensor *watts_sensor_{nullptr};
  sensor::Sensor *rpm_sensor_{nullptr};
  sensor::Sensor *override_remaining_sensor_{nullptr};
  binary_sensor::BinarySensor *running_binary_sensor_{nullptr};
  binary_sensor::BinarySensor *priming_binary_sensor_{nullptr};
  text_sensor::TextSensor *schedule_text_sensor_{nullptr};
  time::RealTimeClock *time_{nullptr};

  bool control_half_cycle_next_{true};  // alternates control (RPM/Go or Stop) vs. telemetry (Status/Watts)

  // --- Persistent schedule (survives reboot/power loss, lives in flash) ---
  ScheduleEntry schedule_[MAX_SCHEDULE_ENTRIES];
  int schedule_count_{0};
  std::string current_schedule_json_;  // raw JSON, kept around for schedule_text_sensor_ + save_schedule_to_flash_
  ESPPreferenceObject schedule_pref_;

  // --- Ephemeral override (NOT persisted -- a reboot/power cycle clears it) ---
  bool override_active_{false};
  uint16_t override_rpm_{0};
  uint32_t override_end_millis_{0};

  // --- Priming state (also ephemeral -- not persisted) ---
  // pump_confirmed_running_ reflects the motor's own real status replies
  // (from poll_status_()), not just our last-commanded intent -- so a
  // reboot, a missed poll, or the motor being stopped some other way all
  // correctly re-trigger priming next time we command a nonzero RPM.
  // Defaults to false (safe: at worst we prime an already-running pump,
  // which is harmless).
  bool pump_confirmed_running_{false};
  bool priming_{false};
  uint32_t priming_end_millis_{0};

  // Priming duration itself IS persisted (unlike the priming-in-progress
  // state above) -- it's a configuration value, not a transient runtime
  // condition.
  uint32_t priming_duration_s_{PRIMING_DURATION_DEFAULT_S};
  ESPPreferenceObject priming_duration_pref_;
};

}  // namespace century_connect
}  // namespace esphome
