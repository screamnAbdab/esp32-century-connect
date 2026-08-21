#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include <time.h>
#include "secrets.h"

// RS-485 link to the Century VGreen Evo motor (Jandy ePump framing, see CLAUDE.md).
// Atomic RS485 Base: RX = G5, TX = G6, 9600 8N1. DE/RE is handled on-board by the
// base's transistor auto-direction circuit -- no GPIO needed on our side.
static const int RS485_RX_PIN = 5;
static const int RS485_TX_PIN = 6;
static const uint32_t RS485_BAUD = 9600;
static const uint8_t PUMP_ADDR = 0x78; // motor address 1

// The real captured Jandy panel<->ePump traffic (aqualinkd's epump.h) doesn't
// send everything every cycle -- it alternates between two bursts roughly
// this far apart (a "control" burst: RPM+Go, and a "telemetry" burst:
// Status+Watts), giving each message type an effective ~11s period. See
// loop() for the alternation.
static const uint32_t HALF_CYCLE_INTERVAL_MS = 5500;
static const uint32_t RESPONSE_WINDOW_MS = 300;

static const uint16_t RPM_MAX = 3450;
static const int MAX_SCHEDULE_ENTRIES = 16;

// Priming: whenever the pump transitions from stopped to running, the motor's
// own native schedules always run 3 minutes @ 3450 RPM first to clear air from
// the pump basket/suction line before settling to the real target speed. We
// replicate that here (default shortened to 1 minute, per user decision) since
// Century Connect Automation Mode has no built-in priming of its own -- the
// automation system (us) is fully responsible for commanded RPM. Duration is
// configurable and persisted in NVS (see primingDurationMs below); this is
// just the default used until a value has ever been set.
static const uint16_t PRIMING_RPM = 3450;
static const uint32_t PRIMING_DURATION_DEFAULT_MS = 60000UL; // 1 minute
static const uint32_t PRIMING_DURATION_MAX_MS = 600000UL;    // 10 minute sanity cap

static const char *NTP_SERVER1 = "pool.ntp.org";
static const char *NTP_SERVER2 = "time.nist.gov";
static const char *TIMEZONE_POSIX = "EST5EDT,M3.2.0/2,M11.1.0/2"; // America/New_York

// OTA hostname -- advertised via mDNS as century-connect.local, so PlatformIO
// can find the device on the network without a hardcoded IP:
//   pio run -t upload --upload-port century-connect.local
static const char *OTA_HOSTNAME = "century-connect";

static const char *MQTT_TOPIC_TX = "century-connect/debug/tx";
static const char *MQTT_TOPIC_RX = "century-connect/debug/rx";
static const char *MQTT_TOPIC_ONLINE = "century-connect/status"; // retained "online"/"offline" (LWT)

static const char *MQTT_TOPIC_PUMP_STATUS = "century-connect/pump/status"; // "running" / "stopped"
static const char *MQTT_TOPIC_PUMP_RPM = "century-connect/pump/rpm";       // confirmed RPM (state)
static const char *MQTT_TOPIC_PUMP_WATTS = "century-connect/pump/watts";

static const char *MQTT_TOPIC_SCHEDULE_SET = "century-connect/pump/schedule/set";  // command (subscribe)
static const char *MQTT_TOPIC_SCHEDULE_STATE = "century-connect/pump/schedule";    // retained state

static const char *MQTT_TOPIC_OVERRIDE_SET = "century-connect/pump/override/set"; // command (subscribe)
static const char *MQTT_TOPIC_OVERRIDE_STATE = "century-connect/pump/override";   // state

static const char *MQTT_TOPIC_PRIMING_STATE = "century-connect/pump/priming"; // state

static const char *MQTT_TOPIC_PRIMING_DURATION_SET = "century-connect/pump/priming/duration/set"; // command (subscribe), plain seconds
static const char *MQTT_TOPIC_PRIMING_DURATION_STATE = "century-connect/pump/priming/duration";    // retained state, plain seconds

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
Preferences prefs;

uint32_t lastPollAt = 0;
bool controlHalfCycleNext = true; // alternates control (RPM/Go or Stop) vs. telemetry (Status/Watts) bursts

// --- Persistent schedule (survives reboot/power loss, lives in NVS flash) ---
// "From this time-of-day until the next entry, run at this RPM." Sorted
// ascending by minuteOfDay; the last entry wraps around through midnight.
struct ScheduleEntry {
  uint16_t minuteOfDay; // 0-1439
  uint16_t rpm;
};
ScheduleEntry schedule[MAX_SCHEDULE_ENTRIES];
int scheduleCount = 0;
String currentScheduleJson = ""; // raw JSON, kept around to republish as MQTT state

// --- Ephemeral override (NOT persisted -- a reboot/power cycle clears it) ---
bool overrideActive = false;
uint16_t overrideRpm = 0;
uint32_t overrideEndMillis = 0;

// --- Priming state (also ephemeral -- not persisted) ---
// pumpConfirmedRunning reflects the motor's own real status replies (from
// pollStatus()), not just our last-commanded intent -- so a reboot, a missed
// poll, or the motor being stopped some other way all correctly re-trigger
// priming next time we command a nonzero RPM. Defaults to false (safe: at
// worst we prime an already-running pump, which is harmless).
bool pumpConfirmedRunning = false;
bool priming = false;
uint32_t primingEndMillis = 0;

// Priming duration itself IS persisted (unlike the priming-in-progress state
// above) -- it's a configuration value, not a transient runtime condition.
uint32_t primingDurationMs = PRIMING_DURATION_DEFAULT_MS;

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi connected, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("WiFi connect failed, will retry");
  }
}

// Parses a schedule JSON array like [{"time":"06:00","rpm":1750}, ...] into the
// in-memory `schedule` array (sorted ascending by time-of-day). Leaves the
// existing schedule untouched and returns false if the JSON is malformed,
// empty, has an out-of-range RPM, or exceeds MAX_SCHEDULE_ENTRIES.
bool parseScheduleJson(const String &json) {
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return false;

  JsonArray arr = doc.as<JsonArray>();
  if (arr.isNull() || arr.size() == 0 || arr.size() > MAX_SCHEDULE_ENTRIES) return false;

  ScheduleEntry parsed[MAX_SCHEDULE_ENTRIES];
  int count = 0;
  for (JsonObject entry : arr) {
    const char *timeStr = entry["time"];
    long rpm = entry["rpm"] | -1;
    if (!timeStr || rpm < 0 || rpm > RPM_MAX) return false;

    int hh = -1, mm = -1;
    if (sscanf(timeStr, "%d:%d", &hh, &mm) != 2) return false;
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return false;

    parsed[count].minuteOfDay = (uint16_t)(hh * 60 + mm);
    parsed[count].rpm = (uint16_t)rpm;
    count++;
  }

  // Insertion sort ascending by minuteOfDay (count is small, simplicity over speed).
  for (int i = 1; i < count; i++) {
    ScheduleEntry key = parsed[i];
    int j = i - 1;
    while (j >= 0 && parsed[j].minuteOfDay > key.minuteOfDay) {
      parsed[j + 1] = parsed[j];
      j--;
    }
    parsed[j + 1] = key;
  }

  for (int i = 0; i < count; i++) schedule[i] = parsed[i];
  scheduleCount = count;
  return true;
}

void saveScheduleToNVS(const String &json) {
  prefs.begin("century", false);
  prefs.putString("schedule", json);
  prefs.end();
}

void loadScheduleFromNVS() {
  prefs.begin("century", true);
  String json = prefs.getString("schedule", "");
  prefs.end();

  if (json.length() == 0) return;
  if (parseScheduleJson(json)) {
    currentScheduleJson = json;
    Serial.println("Loaded schedule from NVS");
  } else {
    Serial.println("Stored schedule was invalid, ignoring");
  }
}

void savePrimingDurationToNVS(uint32_t seconds) {
  prefs.begin("century", false);
  prefs.putUInt("priming_s", seconds);
  prefs.end();
}

void loadPrimingDurationFromNVS() {
  prefs.begin("century", true);
  uint32_t seconds = prefs.getUInt("priming_s", 0);
  prefs.end();

  if (seconds == 0) return; // never set -- keep the compiled-in default
  primingDurationMs = seconds * 1000UL;
  Serial.print("Loaded priming duration from NVS: ");
  Serial.print(seconds);
  Serial.println("s");
}

// Returns the current time-of-day in minutes (0-1439). Prefers real NTP-synced
// wall-clock time; if the clock hasn't synced yet (still reading the Unix epoch,
// year 1970), falls back to a synthetic "boot = 12:00 AM" clock derived from
// millis() so the schedule still runs instead of leaving the pump idle
// indefinitely. realTime reports which source was used.
int currentMinuteOfDay(bool &realTime) {
  struct tm timeinfo;
  if (getLocalTime(&timeinfo, 100) && (timeinfo.tm_year + 1900) >= 2024) {
    realTime = true;
    return timeinfo.tm_hour * 60 + timeinfo.tm_min;
  }
  realTime = false;
  uint32_t minutesSinceBoot = millis() / 60000UL;
  return (int)(minutesSinceBoot % 1440UL);
}

// Looks up the scheduled RPM for a given minute-of-day. 0 (stopped) if no
// schedule has ever been loaded.
uint16_t scheduledRpmForMinute(int minuteOfDay) {
  if (scheduleCount == 0) return 0;
  int best = scheduleCount - 1; // wraps from the last entry of the "previous day"
  for (int i = 0; i < scheduleCount; i++) {
    if (schedule[i].minuteOfDay <= minuteOfDay) best = i;
    else break; // sorted ascending, so nothing further can match
  }
  return schedule[best].rpm;
}

void onMqttMessage(char *topic, byte *payloadBytes, unsigned int length) {
  String payload;
  payload.reserve(length);
  for (unsigned int i = 0; i < length; i++) payload += (char)payloadBytes[i];

  if (strcmp(topic, MQTT_TOPIC_SCHEDULE_SET) == 0) {
    if (parseScheduleJson(payload)) {
      currentScheduleJson = payload;
      saveScheduleToNVS(payload);
      Serial.println("Schedule updated and saved to NVS");
      if (mqtt.connected()) mqtt.publish(MQTT_TOPIC_SCHEDULE_STATE, payload.c_str(), true);
    } else {
      Serial.println("Rejected invalid schedule JSON");
    }
    return;
  }

  if (strcmp(topic, MQTT_TOPIC_OVERRIDE_SET) == 0) {
    JsonDocument doc;
    if (deserializeJson(doc, payload) != DeserializationError::Ok) {
      Serial.println("Rejected invalid override JSON");
      return;
    }
    long rpm = doc["rpm"] | 0;
    long durationS = doc["duration_s"] | 0;

    if (durationS <= 0) {
      overrideActive = false;
      Serial.println("Override cancelled");
      return;
    }

    if (rpm < 0) rpm = 0;
    if (rpm > RPM_MAX) rpm = RPM_MAX;
    overrideActive = true;
    overrideRpm = (uint16_t)rpm;
    overrideEndMillis = millis() + (uint32_t)durationS * 1000UL;
    Serial.print("Override active: ");
    Serial.print(overrideRpm);
    Serial.print(" RPM for ");
    Serial.print(durationS);
    Serial.println("s");
    return;
  }

  if (strcmp(topic, MQTT_TOPIC_PRIMING_DURATION_SET) == 0) {
    long seconds = payload.toInt();
    if (seconds < 0) seconds = 0;
    if (seconds > (long)(PRIMING_DURATION_MAX_MS / 1000UL)) seconds = PRIMING_DURATION_MAX_MS / 1000UL;

    primingDurationMs = (uint32_t)seconds * 1000UL;
    savePrimingDurationToNVS((uint32_t)seconds);
    Serial.print("Priming duration set to ");
    Serial.print(seconds);
    Serial.println("s");
    if (mqtt.connected()) {
      mqtt.publish(MQTT_TOPIC_PRIMING_DURATION_STATE, String(seconds).c_str(), true);
    }
    return;
  }
}

void connectMQTT() {
  if (mqtt.connected()) return;
  Serial.print("Connecting to MQTT...");
  String clientId = "century-connect-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  // Empty user/pass strings must become NULL for PubSubClient to attempt an
  // anonymous connect instead of sending an empty username to the broker.
  const char *mqttUser = strlen(MQTT_USER) > 0 ? MQTT_USER : nullptr;
  const char *mqttPass = strlen(MQTT_PASSWORD) > 0 ? MQTT_PASSWORD : nullptr;
  bool ok = mqtt.connect(clientId.c_str(), mqttUser, mqttPass,
                          MQTT_TOPIC_ONLINE, 0, true, "offline");
  if (ok) {
    Serial.println("connected");
    mqtt.publish(MQTT_TOPIC_ONLINE, "online", true);
    mqtt.subscribe(MQTT_TOPIC_SCHEDULE_SET);
    mqtt.subscribe(MQTT_TOPIC_OVERRIDE_SET);
    mqtt.subscribe(MQTT_TOPIC_PRIMING_DURATION_SET);
    if (currentScheduleJson.length() > 0) {
      mqtt.publish(MQTT_TOPIC_SCHEDULE_STATE, currentScheduleJson.c_str(), true);
    }
    mqtt.publish(MQTT_TOPIC_PRIMING_DURATION_STATE, String(primingDurationMs / 1000UL).c_str(), true);
  } else {
    Serial.print("failed, rc=");
    Serial.println(mqtt.state());
  }
}

// Hex-encode a byte buffer as a space-separated string, e.g. "10 02 78 41".
String toHex(const uint8_t *buf, size_t len) {
  String s;
  s.reserve(len * 3);
  for (size_t i = 0; i < len; i++) {
    if (buf[i] < 0x10) s += '0';
    s += String(buf[i], HEX);
    if (i + 1 < len) s += ' ';
  }
  s.toUpperCase();
  return s;
}

// Build a Jandy-framed message: DLE STX DEST CMD [DATA...] CHECKSUM DLE ETX
// Checksum = sum of every byte from the leading DLE through the last data byte, mod 256.
size_t buildFrame(uint8_t *out, uint8_t dest, uint8_t cmd, const uint8_t *data, size_t dataLen) {
  size_t i = 0;
  out[i++] = 0x10; // DLE
  out[i++] = 0x02; // STX
  out[i++] = dest;
  out[i++] = cmd;
  for (size_t d = 0; d < dataLen; d++) out[i++] = data[d];
  uint8_t checksum = 0;
  for (size_t c = 0; c < i; c++) checksum += out[c];
  out[i++] = checksum;
  out[i++] = 0x10; // DLE
  out[i++] = 0x03; // ETX
  return i;
}

// Sends a Jandy frame and captures whatever comes back within the response window.
// Publishes raw TX/RX hex for debugging regardless of which command this is.
size_t sendFrameAndReceive(uint8_t cmd, const uint8_t *data, size_t dataLen,
                            uint8_t *rxBuf, size_t rxBufSize) {
  uint8_t frame[16];
  size_t frameLen = buildFrame(frame, PUMP_ADDR, cmd, data, dataLen);

  while (Serial2.available()) Serial2.read(); // drain stale bytes

  Serial2.write(frame, frameLen);
  Serial2.flush();

  String txHex = toHex(frame, frameLen);
  Serial.print("TX: ");
  Serial.println(txHex);

  size_t rxLen = 0;
  uint32_t windowStart = millis();
  while (millis() - windowStart < RESPONSE_WINDOW_MS && rxLen < rxBufSize) {
    if (Serial2.available()) {
      rxBuf[rxLen++] = Serial2.read();
    }
  }

  String rxHex = rxLen > 0 ? toHex(rxBuf, rxLen) : String("(no response)");
  Serial.print("RX: ");
  Serial.println(rxHex);

  if (mqtt.connected()) {
    mqtt.publish(MQTT_TOPIC_TX, txHex.c_str());
    mqtt.publish(MQTT_TOPIC_RX, rxHex.c_str());
  }

  return rxLen;
}

// Validates a reply's envelope (DLE/STX/checksum/DLE/ETX) and, if valid, points
// replyCmd/dataOut/dataLenOut at the payload between CMD and CHECKSUM.
bool parseReplyEnvelope(const uint8_t *rx, size_t rxLen, uint8_t &replyCmd,
                         const uint8_t *&dataOut, size_t &dataLenOut) {
  if (rxLen < 7) return false; // DLE STX DEST CMD CHECKSUM DLE ETX minimum
  if (rx[0] != 0x10 || rx[1] != 0x02) return false;
  if (rx[rxLen - 2] != 0x10 || rx[rxLen - 1] != 0x03) return false;

  uint8_t checksum = rx[rxLen - 3];
  uint8_t sum = 0;
  for (size_t i = 0; i < rxLen - 3; i++) sum += rx[i];
  if (sum != checksum) return false;

  replyCmd = rx[3];
  dataOut = &rx[4];
  dataLenOut = rxLen - 7;
  return true;
}

// Go (0x41): originally assumed to be just a ping/keepalive -- that's what the
// very first bring-up sketch used it for, and how CLAUDE.md's protocol table
// described it. Found 2026-08-20: real captured traffic (aqualinkd's epump.h)
// shows it sent continuously and repeatedly throughout an entire real Jandy
// panel <-> ePump session, interleaved with status/RPM/watts on the same
// rotating cadence -- not a one-time hello. Hypothesis: this may be required,
// alongside the continuously-resent RPM setpoint, to actually keep the pump
// running -- not confirmed yet. Discovered after the schedule-engine rewrite
// (which dropped 0x41 entirely in favor of just 0x43/0x44/0x45/0x42) got
// clean RPM-set ACKs from the real motor with the pump never physically
// running.
//
// IMPORTANT (found 2026-08-21): only call this when the pump is meant to be
// running. Calling it unconditionally every poll cycle -- including cycles
// where commandStop() is about to be sent -- kept the motor confirmed
// "running" (status 0x0B) and drawing real power (~1280W) continuously,
// audibly restarting every ~3s, regardless of the trailing Stop command.
// commandStop() alone does not need Go paired with it.
void sendGo() {
  uint8_t rxBuf[16];
  sendFrameAndReceive(0x41, nullptr, 0, rxBuf, sizeof(rxBuf));
}

// Status (0x43): sent with no data, confirmed safe/side-effect-free by extensive
// real captured traffic (aqualinkd's epump.h logs the real panel polling this
// every ~10s indefinitely with no state change).
void pollStatus() {
  uint8_t rxBuf[32];
  size_t rxLen = sendFrameAndReceive(0x43, nullptr, 0, rxBuf, sizeof(rxBuf));

  uint8_t replyCmd;
  const uint8_t *data;
  size_t dataLen;
  if (!parseReplyEnvelope(rxBuf, rxLen, replyCmd, data, dataLen)) return;
  if (replyCmd != 0x1F || dataLen < 2 || data[0] != 0x43) return;

  bool running = (data[1] == 0x0B);
  pumpConfirmedRunning = running; // only updated on a valid reply -- see comment above
  if (mqtt.connected()) {
    mqtt.publish(MQTT_TOPIC_PUMP_STATUS, running ? "running" : "stopped");
  }
}

// Watts (0x45): the query data bytes {0x00, 0x05} are a fixed parameter, not a
// settable value -- confirmed by real captures where the real panel sends this
// exact same request repeatedly while only the reply's watts value changes.
// Safe to poll freely, no control side effect.
//
// Byte layout (found 2026-08-21, by cross-checking aqualinkd's epump.h raw
// bytes against its own logged PDA "WATTS: nnn" display lines): data[2] is
// just an echo of the query sub-parameter we sent (0x05), NOT part of the
// value -- the real 16-bit watts value is data[3] (lo) / data[4] (hi). The
// original "hand-verified" data[2]/data[3] formula only ever matched one
// coincidental example frame where data[2] and data[4] both happened to be
// 0x05; every other real capture (and our own real hardware) disagreed with
// it once cross-checked against an independent reference (the PDA display).
void pollWatts() {
  static const uint8_t queryData[] = {0x00, 0x05};
  uint8_t rxBuf[32];
  size_t rxLen = sendFrameAndReceive(0x45, queryData, sizeof(queryData), rxBuf, sizeof(rxBuf));

  uint8_t replyCmd;
  const uint8_t *data;
  size_t dataLen;
  if (!parseReplyEnvelope(rxBuf, rxLen, replyCmd, data, dataLen)) return;
  if (replyCmd != 0x1F || dataLen < 5 || data[0] != 0x45) return;

  uint16_t watts = (uint16_t)data[4] * 256 + data[3];
  if (mqtt.connected()) {
    mqtt.publish(MQTT_TOPIC_PUMP_WATTS, String(watts).c_str());
  }
}

// Commands the pump to a specific RPM. This is a real "set speed" command, not a
// passive read -- confirmed against aqualinkd's devices_jandy.c, which logs a
// real Jandy panel sending this as "ControlPanel request Pump ID 0x.. set RPM to
// %d". Real panels repeatedly resend the same target as a heartbeat, which is why
// this is called every poll cycle (driven by the schedule/override below), not
// just once.
void commandRpm(uint16_t rpm) {
  uint16_t raw = rpm * 4;
  uint8_t data[3] = {0x00, (uint8_t)(raw & 0xFF), (uint8_t)((raw >> 8) & 0xFF)};

  uint8_t rxBuf[32];
  size_t rxLen = sendFrameAndReceive(0x44, data, sizeof(data), rxBuf, sizeof(rxBuf));

  uint8_t replyCmd;
  const uint8_t *replyData;
  size_t dataLen;
  if (!parseReplyEnvelope(rxBuf, rxLen, replyCmd, replyData, dataLen)) return;
  if (replyCmd != 0x1F || dataLen < 4 || replyData[0] != 0x44) return;

  uint16_t confirmedRpm = ((uint16_t)replyData[3] * 256 + replyData[2]) / 4;
  if (mqtt.connected()) {
    mqtt.publish(MQTT_TOPIC_PUMP_RPM, String(confirmedRpm).c_str());
  }
}

// Stop (0x42): the dedicated, unambiguous stop command -- used instead of
// commanding RPM=0 via 0x44, since a zero target there is unverified.
void commandStop() {
  uint8_t rxBuf[32];
  sendFrameAndReceive(0x42, nullptr, 0, rxBuf, sizeof(rxBuf));
  if (mqtt.connected()) {
    mqtt.publish(MQTT_TOPIC_PUMP_RPM, "0");
    // pollWatts() just published whatever the motor's 0x45 reply said, but
    // confirmed 2026-08-21 (motor power-cycled, and separately tested live
    // under Go + 0x44 RPM=0) that the motor always returns a fixed ~1280W
    // for that query whenever real RPM is ~0, regardless of command
    // sequence -- not a live reading. Overwrite it with the true value here.
    mqtt.publish(MQTT_TOPIC_PUMP_WATTS, "0");
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\ncentury-connect: scheduled pump control");

  Serial2.begin(RS485_BAUD, SERIAL_8N1, RS485_RX_PIN, RS485_TX_PIN);

  loadScheduleFromNVS(); // independent of WiFi/MQTT -- available immediately
  loadPrimingDurationFromNVS();

  connectWiFi();
  configTzTime(TIMEZONE_POSIX, NTP_SERVER1, NTP_SERVER2);

  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.begin();

  mqtt.setBufferSize(1024); // default 256 is too small for schedule JSON payloads
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  connectMQTT();
}

void loop() {
  connectWiFi();
  ArduinoOTA.handle();
  if (!mqtt.connected()) connectMQTT();
  mqtt.loop();

  if (millis() - lastPollAt >= HALF_CYCLE_INTERVAL_MS) {
    lastPollAt = millis();

    if (controlHalfCycleNext) {
      if (overrideActive && millis() >= overrideEndMillis) {
        overrideActive = false;
        Serial.println("Override expired, resuming schedule");
      }

      uint16_t desiredRpm; // what the schedule/override wants, before priming is applied
      if (overrideActive) {
        desiredRpm = overrideRpm;
      } else {
        bool realTime;
        int minuteOfDay = currentMinuteOfDay(realTime);
        desiredRpm = scheduledRpmForMinute(minuteOfDay);
        if (!realTime) {
          Serial.println("(clock not yet synced -- using boot-relative fallback time)");
        }
      }

      // Start priming if we're about to go from confirmed-not-running to running.
      // pumpConfirmedRunning is only refreshed on the telemetry half-cycle (see
      // below), so this reads a value up to one half-cycle (~5-6s) old -- fine,
      // same order of staleness the real panel itself operates under.
      if (!priming && desiredRpm > 0 && !pumpConfirmedRunning) {
        priming = true;
        primingEndMillis = millis() + primingDurationMs;
        Serial.println("Starting priming cycle (1 min @ max RPM)");
      }
      // Finish priming once its timer elapses.
      if (priming && millis() >= primingEndMillis) {
        priming = false;
      }
      // Abort priming early if the desired state changed back to stopped
      // (e.g. an override was cancelled mid-prime) -- no point priming a pump
      // we're about to stop anyway.
      if (priming && desiredRpm == 0) {
        priming = false;
      }

      uint16_t targetRpm = priming ? PRIMING_RPM : desiredRpm;

      if (targetRpm > 0) {
        // Order matches the real captured Jandy panel<->ePump traffic
        // (aqualinkd's epump.h): RPM setpoint first, then Go.
        commandRpm(targetRpm);
        sendGo();
      } else {
        commandStop();
      }
    } else {
      // Telemetry half-cycle: matches the real panel polling Status/Watts on
      // its own alternating ~5-6s cadence rather than every tick.
      pollStatus();
      pollWatts();
    }
    controlHalfCycleNext = !controlHalfCycleNext;

    if (mqtt.connected()) {
      JsonDocument overrideDoc;
      overrideDoc["active"] = overrideActive;
      if (overrideActive) {
        overrideDoc["rpm"] = overrideRpm;
        uint32_t remainingMs = (overrideEndMillis > millis()) ? (overrideEndMillis - millis()) : 0;
        overrideDoc["remaining_s"] = remainingMs / 1000;
      }
      String overrideJson;
      serializeJson(overrideDoc, overrideJson);
      mqtt.publish(MQTT_TOPIC_OVERRIDE_STATE, overrideJson.c_str());

      JsonDocument primingDoc;
      primingDoc["active"] = priming;
      if (priming) {
        uint32_t remainingMs = (primingEndMillis > millis()) ? (primingEndMillis - millis()) : 0;
        primingDoc["remaining_s"] = remainingMs / 1000;
      }
      String primingJson;
      serializeJson(primingDoc, primingJson);
      mqtt.publish(MQTT_TOPIC_PRIMING_STATE, primingJson.c_str());
    }
  }
}
