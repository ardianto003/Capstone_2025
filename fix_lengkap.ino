#include <Arduino.h>
#include <Wire.h>
#include <DHT.h>
#include <LiquidCrystal_I2C.h>

/* ============== Konfigurasi Hardware ============== */
// DHT22
#define DHTPIN        PA0
#define DHTTYPE       DHT22
DHT dht(DHTPIN, DHTTYPE);

// LCD I2C (alamat umum: 0x27 atau 0x3F) — I2C1 STM32F411: PB7=SDA, PB6=SCL
LiquidCrystal_I2C lcd(0x27, 16, 2);

// Relay
#define RELAY_PIN     PB0
const bool RELAY_ACTIVE_LOW = false;  // set true jika modul relay aktif-LOW
bool relayOn = false;

/* ============== WiFi & MQTT (ESP8266 AT) ============== */
// UART ke ESP8266 (USART2): PA2 TX → ESP RX, PA3 RX ← ESP TX
HardwareSerial ESP(PA3, PA2);         
const uint32_t ESP_BAUD = 115200;     // jika modul lama, coba 9600

const char* WIFI_SSID      = "VASTA2024 5G";
const char* WIFI_PASS      = "P0nd0k4A";

const char* MQTT_HOST      = "broker.hivemq.com";
const int   MQTT_PORT      = 1883;
const char* MQTT_CLIENT_ID = "stm32_lcd_hivemq";
const char* MQTT_TOPIC     = "kampus/esp32/yourtopic123"; // GANTI unik

/* ============== Batas Histeresis ============== */
// Sesuai permintaan: >75% ON, <60% OFF
float batas_off  = 60.0f;  // turun di bawah ini → OFF
float batas_on   = 70.0f;  // naik di atas ini  → ON

/* ============== Utilitas ============== */
void applyRelay(bool on) {
  relayOn = on;
  pinMode(RELAY_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, RELAY_ACTIVE_LOW ? (on ? LOW : HIGH)
                                           : (on ? HIGH : LOW));
  Serial.printf("[RELAY] %s\r\n", on ? "ON" : "OFF");
}

String readESP(uint32_t ms) {
  String r; uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    while (ESP.available()) r += (char)ESP.read();
    delay(5);
  }
  if (r.length()) Serial.print(r);
  return r;
}

bool ATcmd(const String& cmd, uint32_t wait = 2000, const char* must = "OK") {
  Serial.print(">>> "); Serial.println(cmd);
  ESP.println(cmd);
  String resp = readESP(wait);
  if (must == nullptr) return true;
  return resp.indexOf(must) != -1;
}

/* ============== MQTT (RAW TCP, tanpa flash) ============== */
int encRemLen(uint32_t len, uint8_t *out) {
  int i = 0;
  do { uint8_t d = len % 128; len /= 128; if (len) d |= 0x80; out[i++] = d; } while (len && i < 4);
  return i;
}
uint8_t* putMQTTString(uint8_t* p, const char* s) {
  uint16_t L = strlen(s);
  *p++ = (L >> 8) & 0xFF; *p++ = (L) & 0xFF;
  memcpy(p, s, L); return p + L;
}
bool tcpConnect() {
  String cmd = "AT+CIPSTART=\"TCP\",\"" + String(MQTT_HOST) + "\"," + String(MQTT_PORT);
  if (!ATcmd(cmd, 8000, "CONNECT")) { Serial.println("[TCP] gagal connect"); return false; }
  return true;
}
bool tcpSend(const uint8_t* data, int len) {
  String cmd = "AT+CIPSEND=" + String(len);
  if (!ATcmd(cmd, 2000, ">")) { Serial.println("[TCP] '>' tidak muncul"); return false; }
  for (int i=0;i<len;i++) ESP.write(data[i]);
  String resp = readESP(3000);
  if (resp.indexOf("SEND OK") == -1) { Serial.println("[TCP] SEND gagal"); return false; }
  return true;
}
int buildConnect(uint8_t *buf, size_t maxlen, const char* clientId) {
  uint8_t vh[128]; uint8_t* q = vh;
  q = putMQTTString(q, "MQTT"); *q++ = 0x04; *q++ = 0x02; *q++ = 0x00; *q++ = 0x3C; // keepalive 60s
  q = putMQTTString(q, clientId);
  uint32_t rl = (uint32_t)(q - vh);
  uint8_t enc[4]; int elen = encRemLen(rl, enc);
  uint8_t* p = buf; *p++ = 0x10; for (int i=0;i<elen;i++) *p++ = enc[i];
  memcpy(p, vh, rl); p += rl;
  return (p - buf);
}
int buildPublish(uint8_t *buf, size_t maxlen, const char* topic, const char* payload) {
  uint8_t* p = buf; *p++ = 0x30;           // PUBLISH QoS0
  uint8_t vh[256]; uint8_t* q = vh;
  q = putMQTTString(q, topic);
  uint16_t payLen = strlen(payload);
  uint32_t rl = (uint32_t)(q - vh) + payLen;
  uint8_t enc[4]; int elen = encRemLen(rl, enc);
  for (int i=0;i<elen;i++) *p++ = enc[i];
  memcpy(p, vh, (q - vh)); p += (q - vh);
  memcpy(p, payload, payLen); p += payLen;
  return (p - buf);
}
bool mqttConnectRaw() {
  uint8_t pkt[256]; int n = buildConnect(pkt, sizeof(pkt), MQTT_CLIENT_ID);
  return tcpSend(pkt, n);
}
bool mqttPublishRaw(const char* topic, const char* payload) {
  uint8_t pkt[512]; int n = buildPublish(pkt, sizeof(pkt), topic, payload);
  return tcpSend(pkt, n);
}
bool ensureTcpMqtt() {
  if (!tcpConnect()) return false;
  if (!mqttConnectRaw()) { Serial.println("[MQTT] CONNECT send fail"); return false; }
  readESP(500);
  return true;
}

/* ============== Parser Perintah Serial (opsional) ============== */
// Perintah: SETON 76.5  |  SETOFF 59.0
String cmdLine;
void handleCmdLine() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      cmdLine.trim();
      if (cmdLine.startsWith("SETON ")) {
        batas_on = cmdLine.substring(6).toFloat();
        Serial.printf("batas_on = %.1f\r\n", batas_on);
      } else if (cmdLine.startsWith("SETOFF ")) {
        batas_off = cmdLine.substring(7).toFloat();
        Serial.printf("batas_off = %.1f\r\n", batas_off);
      } else if (cmdLine.length()) {
        Serial.println("Perintah: SETON <nilai> | SETOFF <nilai>");
      }
      cmdLine = "";
    } else cmdLine += c;
  }
}

/* ============== SETUP ============== */
void setup() {
  Serial.begin(115200);                 // USB CDC
  ESP.begin(ESP_BAUD);                  // UART ke ESP8266
  Wire.setSDA(PB7); Wire.setSCL(PB6);  // I2C1
  lcd.init(); lcd.backlight();
  dht.begin();
  applyRelay(false);
  delay(1500);

  lcd.clear(); lcd.setCursor(0,0); lcd.print("Init WiFi...");
  Serial.println("\n=== STM32 + DHT22 + LCD + Relay + HiveMQ (RAW AT/TCP) ===");

  // WiFi
  ATcmd("AT", 2000, "OK");
  ATcmd("AT+RST", 3000, "ready");
  ATcmd("AT+CWMODE=1", 2000, "OK");
  String j = "AT+CWJAP=\"" + String(WIFI_SSID) + "\",\"" + String(WIFI_PASS) + "\"";
  if (!ATcmd(j, 15000, "WIFI CONNECTED")) {
    lcd.clear(); lcd.print("WiFi gagal");
  } else { lcd.clear(); lcd.print("WiFi OK"); delay(800); }

  // TCP & MQTT CONNECT
  ensureTcpMqtt();
}

/* ============== LOOP ============== */
void loop() {
  handleCmdLine(); // opsional: ubah batas via Serial

  static uint32_t last = 0;
  if (millis() - last > 5000) {
    last = millis();

    // Baca DHT (interval minimal 2 detik)
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    if (isnan(t) || isnan(h)) {
      Serial.println("[DHT] read fail");
      lcd.clear(); lcd.print("DHT error");
      return;
    }

    // === Kontrol relay dgn histeresis: >75 ON, <60 OFF ===
    if (h > batas_on && !relayOn) {
      applyRelay(true);
    } else if (h < batas_off && relayOn) {
      applyRelay(false);
    }

    // LCD
    lcd.clear();
    lcd.setCursor(0,0); lcd.print("Temp: "); lcd.print(t,1); lcd.print((char)223); lcd.print("C");
    lcd.setCursor(0,1); lcd.print("Hum : "); lcd.print(h,1); lcd.print("% ");
    lcd.setCursor(12,1); lcd.print(relayOn ? "ON " : "OFF");

    // Payload JSON (pakai String → float pasti tercetak)
    String payload = String("{\"temperature\":") + String(t, 2) +
                     String(",\"humidity\":") + String(h, 2) +
                     String(",\"relay\":") + (relayOn ? "true" : "false") + "}";

    // Publish ke HiveMQ
    if (!mqttPublishRaw(MQTT_TOPIC, payload.c_str())) {
      Serial.println("[PUB] gagal — reconnect TCP/MQTT…");
      ATcmd("AT+CIPCLOSE", 800, nullptr);
      if (ensureTcpMqtt()) {
        if (mqttPublishRaw(MQTT_TOPIC, payload.c_str()))
          Serial.print("[PUB OK after reconnect] "), Serial.println(payload);
        else
          Serial.println("[PUB] masih gagal setelah reconnect");
      }
    } else {
      Serial.print("[PUB OK] "); Serial.println(payload);
    }
  }

  // Buang log async dari ESP
  while (ESP.available()) Serial.write(ESP.read());
}