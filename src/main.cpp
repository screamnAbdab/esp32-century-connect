#include <Arduino.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include "secrets.h"

// RS-485 link to the Century VGreen Evo motor (Jandy ePump framing, see CLAUDE.md).
// Atomic RS485 Base: RX = G5, TX = G6, 9600 8N1. DE/RE is handled on-board by the
// base's transistor auto-direction circuit -- no GPIO needed on our side.
static const int RS485_RX_PIN = 5;
static const int RS485_TX_PIN = 6;
static const uint32_t RS485_BAUD = 9600;
static const uint8_t PUMP_ADDR = 0x78; // motor address 1

static const uint32_t PING_INTERVAL_MS = 3000;
static const uint32_t RESPONSE_WINDOW_MS = 300;

static const char *MQTT_TOPIC_TX = "century-connect/debug/tx";
static const char *MQTT_TOPIC_RX = "century-connect/debug/rx";
static const char *MQTT_TOPIC_STATUS = "century-connect/status"; // retained "online"/"offline" (LWT)

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

uint32_t lastPingAt = 0;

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

void connectMQTT() {
  if (mqtt.connected()) return;
  Serial.print("Connecting to MQTT...");
  String clientId = "century-connect-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  // Empty user/pass strings must become NULL for PubSubClient to attempt an
  // anonymous connect instead of sending an empty username to the broker.
  const char *mqttUser = strlen(MQTT_USER) > 0 ? MQTT_USER : nullptr;
  const char *mqttPass = strlen(MQTT_PASSWORD) > 0 ? MQTT_PASSWORD : nullptr;
  bool ok = mqtt.connect(clientId.c_str(), mqttUser, mqttPass,
                          MQTT_TOPIC_STATUS, 0, true, "offline");
  if (ok) {
    Serial.println("connected");
    mqtt.publish(MQTT_TOPIC_STATUS, "online", true);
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

void sendPingAndReport() {
  uint8_t frame[8];
  size_t frameLen = buildFrame(frame, PUMP_ADDR, 0x41, nullptr, 0);

  while (Serial2.available()) Serial2.read(); // drain stale bytes

  Serial2.write(frame, frameLen);
  Serial2.flush();

  String txHex = toHex(frame, frameLen);
  Serial.print("TX: ");
  Serial.println(txHex);

  uint8_t rxBuf[64];
  size_t rxLen = 0;
  uint32_t windowStart = millis();
  while (millis() - windowStart < RESPONSE_WINDOW_MS && rxLen < sizeof(rxBuf)) {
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
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\ncentury-connect: ping-test bring-up");

  Serial2.begin(RS485_BAUD, SERIAL_8N1, RS485_RX_PIN, RS485_TX_PIN);

  connectWiFi();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  connectMQTT();
}

void loop() {
  connectWiFi();
  if (!mqtt.connected()) connectMQTT();
  mqtt.loop();

  if (millis() - lastPingAt >= PING_INTERVAL_MS) {
    lastPingAt = millis();
    sendPingAndReport();
  }
}
