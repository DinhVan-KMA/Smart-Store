/*
 * ESP32 - Cua hang thong minh (ban gon)
 *  - Moi truong: DHT22 x2, BH1750, quat PID x2, HX711 x2 (chi hien thi)
 *  - RC522 o quay: gui UID len server
 *  - STM32: nhan STS / ALERT / RFID cong ra, gui CMD xuong
 *  - Den tiet kiem nang luong
 */
#include <Arduino.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <DHT.h>
#include <BH1750.h>
#include "HX711.h"
#include <Preferences.h>

// ===== WIFI & SERVER =====
const char* ssid = "Dinh Van";
const char* password = "29112004";
const char* serverHost = "192.168.90.107";
const uint16_t serverPort = 3000;

// ===== CHAN =====
#define I2C_SDA 23
#define I2C_SCL 22
#define RC_SS   21
#define RC_SCK  19
#define RC_MOSI 18
#define RC_MISO  5
#define RC_RST  17
#define STM_RX  16
#define STM_TX   4
const uint8_t LED_PIN[3] = {14, 12, 13};   // gian 1, gian 2, loi vao
const uint8_t LED_CH[3]  = {2, 3, 4};      // kenh PWM (0,1 danh cho quat)

// ===== THAM SO =====
#define IDLE_TIMEOUT_MS   30000
#define TOUCH_TIMEOUT_MS  20000
#define ALERT_LIGHT_MS    30000
#define DUTY_ECO          15
#define DUTY_NORMAL       60
#define LUX_BRIGHT        300
#define WEIGHT_DELTA      20.0f
#define FAN_MIN_PWM   130
#define FAN_KICK_PWM  255
#define FAN_KICK_MS   400
const int PWM_FREQ = 5000, PWM_RES = 8;
const float setpoint = 28.0f, Kp = 25.0f, Ki = 1.0f, Kd = 5.0f;

// ===== MOT GIAN HANG: cam bien + can + quat + PID =====
struct Zone {
  DHT dht;
  HX711 scale;
  bool fanOn = false;
  uint32_t kickUntil = 0;
  uint8_t fanPin;
  const char* offsetKey;
  float temp = 0, hum = 0, weight = 0, integral = 0, lastErr = 0;
  int pwm = 0;
  volatile bool tare = false;
  Zone(uint8_t dhtPin, uint8_t fan, const char* key)
    : dht(dhtPin, DHT22), fanPin(fan), offsetKey(key) {}
};
Zone zones[2] = { {26, 2, "off1"}, {27, 15, "off2"} };
const uint8_t DOUT[2] = {35, 33}, CLK[2] = {32, 25};

BH1750 lightMeter;
MFRC522 rfid(RC_SS, RC_RST);
Preferences prefs;
WebSocketsClient webSocket;
QueueHandle_t evtQueue;

float lightLevel = 0;
float ledDuty[3] = {0, 0, 0};
const char* lightState = "ECO";
String stmStatusJson = "{}";

volatile uint32_t alertLightUntil = 0;
volatile uint8_t pendingAlert = 0;          // 1 = xam nhap, 2 = khoi/gas
volatile int desiredNight = -1, stmNight = -1;
uint32_t lastNightSend = 0;
uint8_t nightRetry = 0;
char pendingItem[48] = "";
volatile bool pendingItemFlag = false;

// ===== TIEN ICH =====
void pushEvt(const char* json) {            // dua su kien vao hang doi gui server
  char buf[112];
  strlcpy(buf, json, sizeof(buf));
  xQueueSend(evtQueue, buf, 0);
}

int stsField(const String &s, const char *key, int def) {
  int i = s.indexOf(String(key) + "=");
  return (i < 0) ? def : s.substring(i + strlen(key) + 1).toInt();
}

void pidStep(Zone &z) {
  float e = z.temp - setpoint;
  uint32_t now = millis();

  // Hysteresis: bật khi > setpoint, tắt khi thấp hơn setpoint 0.5 độ
  if (!z.fanOn && e > 0)        z.fanOn = true;
  else if (z.fanOn && e < -0.5) z.fanOn = false;

  if (!z.fanOn) {
    z.integral = 0; z.pwm = 0; z.lastErr = e;
    ledcWrite(z.fanPin, 0);
    return;
  }

  float eP = max(e, 0.0f);
  z.integral = constrain(z.integral + eP, 0.0f, 100.0f);
  int u = constrain((int)(Kp * eP + Ki * z.integral + Kd * (e - z.lastErr)), 0, 255);
  z.lastErr = e;

  // Ánh xạ 0..255 -> FAN_MIN_PWM..255 để không bao giờ rơi dưới ngưỡng quay
  z.pwm = FAN_MIN_PWM + (255 - FAN_MIN_PWM) * u / 255;

  // Xung khởi động khi quạt vừa được bật
  if (z.kickUntil == 0) z.kickUntil = now + FAN_KICK_MS;
  if (now < z.kickUntil) ledcWrite(z.fanPin, FAN_KICK_PWM);
  else                   ledcWrite(z.fanPin, z.pwm);
}
// Dem khach tu bo dem tich luy cua STM32
void trackCustomers(const String &s) {
  static int lastIn = -1, lastOut = -1;
  int in = stsField(s, "TIN", -1), out = stsField(s, "TOUT", -1);
  if (in < 0 || out < 0) return;
  if (lastIn >= 0 && in >= lastIn && out >= lastOut) {
    for (int k = lastIn; k < in; k++)   pushEvt("{\"cust\":\"in\"}");
    for (int k = lastOut; k < out; k++) pushEvt("{\"cust\":\"out\"}");
  }
  lastIn = in; lastOut = out;
}

// The bi doc o CONG RA -> bao gian lan
void handleGateTag(const String &s) {
  int i = s.indexOf("RFID,");
  if (i < 0) return;
  int j = s.indexOf('*', i);
  String uid = s.substring(i + 5, j > i ? j : s.length());
  uid.trim();
  if (uid.length() == 0 || uid.length() > 14) return;

  static String lastUid = "";
  static uint32_t lastMs = 0;
  uint32_t now = millis();
  if (uid == lastUid && now - lastMs < 5000) return;   // cung the trong 5 s thi bo qua
  lastUid = uid; lastMs = now;

  char js[112];
  snprintf(js, sizeof(js), "{\"alert\":\"THEFT\",\"uid\":\"%s\"}", uid.c_str());
  pushEvt(js);
  alertLightUntil = now + ALERT_LIGHT_MS;
}

// ===== NHAN LENH TU SERVER =====
void webSocketEvent(WStype_t type, uint8_t *payload, size_t length) {
  if (type != WStype_TEXT) return;
  StaticJsonDocument<300> doc;
  if (deserializeJson(doc, payload)) return;

  if (doc.containsKey("nightMode")) {
    desiredNight = doc["nightMode"] ? 1 : 0;
    nightRetry = 0;
    lastNightSend = 0;
  }
  if (doc.containsKey("tare")) {                       // dashboard bam "Ve 0"
    int k = doc["tare"];
    if (k == 1 || k == 2) zones[k - 1].tare = true;
  }
  if (doc.containsKey("item")) {                       // ten san pham gian lan
    strlcpy(pendingItem, doc["item"] | "", sizeof(pendingItem));
    pendingItemFlag = true;
  }
}

// ===== TASK 1: cam bien, can, PID quat (1 s) =====
void TaskSensorAndPID(void *) {
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    for (Zone &z : zones) {
      float t = z.dht.readTemperature(), h = z.dht.readHumidity();
      if (!isnan(t)) z.temp = t;                       // loi doc DHT thi giu gia tri cu
      if (!isnan(h)) z.hum = h;

      if (z.tare) {
        z.scale.tare();
        prefs.putLong(z.offsetKey, z.scale.get_offset());
        z.weight = 0; z.tare = false;
      }
      if (z.scale.is_ready()) z.weight = z.scale.get_units(5);
      pidStep(z);
    }
    lightLevel = lightMeter.readLightLevel();
    vTaskDelayUntil(&last, pdMS_TO_TICKS(1000));
  }
}

// ===== TASK 2: giao tiep STM32 (20 ms) =====
void TaskStm32(void *) {
  for (;;) {
    while (Serial2.available()) {
      String s = Serial2.readStringUntil('\n');
      s.trim();
      if (s.indexOf("ALERT,INTRUSION") >= 0) { pendingAlert = 1; alertLightUntil = millis() + ALERT_LIGHT_MS; }
      else if (s.indexOf("ALERT,SMOKE") >= 0) pendingAlert = 2;
      else if (s.indexOf("RFID,") >= 0) handleGateTag(s);
      else if (s.indexOf("STS,") >= 0) {
        stmStatusJson = s;
        trackCustomers(s);
        int i = s.indexOf("NIGHT=");
        if (i >= 0) stmNight = s.charAt(i + 6) - '0';
      }
    }

    // Gui lai lenh NIGHT den khi STM32 xac nhan (toi da 5 lan)
    if (desiredNight != -1) {
      if (stmNight == desiredNight && nightRetry > 0 || nightRetry >= 5) desiredNight = -1;
      else if (millis() - lastNightSend >= 1500) {
        Serial2.println(desiredNight ? "CMD,NIGHT=1" : "CMD,NIGHT=0");
        lastNightSend = millis();
        nightRetry++;
      }
    }

    if (pendingItemFlag) {                             // chuyen ten san pham cho STM32
      pendingItemFlag = false;
      Serial2.print("CMD,ITEM=");
      Serial2.println(pendingItem);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// ===== TASK 3: duy tri WebSocket, nhan lenh, gui du lieu len server (gui moi 1 s) =====
void TaskWebSocket(void *) {
  uint32_t lastSend = 0;
  for (;;) {
    webSocket.loop();                                  // ket noi + nhan lenh (goi moi 10 ms)
    if (millis() - lastSend >= 1000 && webSocket.isConnected()) {
      lastSend = millis();
      if (pendingAlert) {
        webSocket.sendTXT(String("{\"alert\":\"") + (pendingAlert == 1 ? "INTRUSION" : "SMOKE") + "\"}");
        pendingAlert = 0;
      }
      char eb[112];
      while (xQueueReceive(evtQueue, eb, 0) == pdTRUE) webSocket.sendTXT(eb);

      StaticJsonDocument<768> doc;
      const char* names[2] = {"zone1", "zone2"};
      for (int i = 0; i < 2; i++) {
        JsonObject o = doc.createNestedObject(names[i]);
        o["temp"] = zones[i].temp;
        o["humidity"] = zones[i].hum;
        o["weight"] = zones[i].weight;
        o["fan_pwm"] = zones[i].pwm;
        o["fan_percent"] = zones[i].pwm * 100 / 255;
      }
      doc.createNestedObject("environment")["light"] = lightLevel;
      JsonObject lt = doc.createNestedObject("lighting");
      lt["z1"] = (int)ledDuty[0];
      lt["z2"] = (int)ledDuty[1];
      lt["lobby"] = (int)ledDuty[2];
      lt["state"] = lightState;
      doc["stm32_data"] = stmStatusJson;

      String json;
      serializeJson(doc, json);
      Serial.println("[WS Gui] " + json);
      webSocket.sendTXT(json);
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ===== TASK 4: den tiet kiem nang luong (100 ms) =====
void TaskLighting(void *) {
  uint32_t lastActivity = 0, touch[2] = {0, 0};
  float lastW[2] = {zones[0].weight, zones[1].weight};
  bool wasActive = false;
  int ceilingDuty = 100;

  for (;;) {
    String s = stmStatusJson;
    bool activity = stsField(s, "CNT", 0) > 0 || stsField(s, "DOOR", 0) == 1 || stsField(s, "PIR", 0) == 1;
    int night = stsField(s, "NIGHT", 0);
    uint32_t now = millis();

    for (int z = 0; z < 2; z++) {                      // ke bi cham = can doi > 5 g
      float w = zones[z].weight;
      if (fabsf(w - lastW[z]) > WEIGHT_DELTA) { touch[z] = now; activity = true; }
      lastW[z] = w;
    }
    if (activity) lastActivity = now;

    bool isAlert  = now < alertLightUntil;
    bool isNight  = !isAlert && night == 1;
    bool isActive = !isAlert && !isNight && (now - lastActivity < IDLE_TIMEOUT_MS);

    if (isActive && !wasActive) {                      // chot muc tran khi vua vao ACTIVE
      ceilingDuty = (lightLevel > LUX_BRIGHT) ? DUTY_NORMAL : 100;
    }
    wasActive = isActive;

    int tgt[3];
    if (isAlert) {                                     // su co
      tgt[0] = tgt[1] = tgt[2] = 100;
      lightState = "ALERT";
    } else if (isNight) {                                // ban dem
      tgt[0] =5; tgt[1] = 0; tgt[2] = 0;
      lightState = "NIGHT";
    } else if (isActive) {                               // co khach
      tgt[2] = ceilingDuty;
      for (int z = 0; z < 2; z++)
        tgt[z] = (now - touch[z] < TOUCH_TIMEOUT_MS) ? ceilingDuty : DUTY_NORMAL;
      lightState = "ACTIVE";
    } else {                                           // vang khach
      tgt[0] = 50; tgt[1] = tgt[2] = DUTY_ECO;
      lightState = "ECO";
    }

    for (int i = 0; i < 3; i++) {                      // sang nhanh, toi cham
      if (ledDuty[i] < tgt[i]) ledDuty[i] = min((float)tgt[i], ledDuty[i] + 5.0f);
      else                     ledDuty[i] = max((float)tgt[i], ledDuty[i] - 2.0f);
      ledcWrite(LED_PIN[i], (uint32_t)(ledDuty[i] * 255.0f / 100.0f));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ===== TASK 5: RFID quay (100 ms) =====
void TaskRfidCounter(void *) {
  String lastUid = "";
  uint32_t lastMs = 0;
  for (;;) {
    if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
      char uid[9];
      snprintf(uid, sizeof(uid), "%02X%02X%02X%02X",
               rfid.uid.uidByte[0], rfid.uid.uidByte[1], rfid.uid.uidByte[2], rfid.uid.uidByte[3]);
      uint32_t now = millis();
      if (lastUid != uid || now - lastMs > 1000) {     // chong gui lap
        char js[112];
        snprintf(js, sizeof(js), "{\"type\":\"tag_scan\",\"uid\":\"%s\"}", uid);
        pushEvt(js);
        Serial.printf("[RC522 quay] UID %s\n", uid);
      }
      lastUid = uid; lastMs = now;
      rfid.PICC_HaltA();
      rfid.PCD_StopCrypto1();
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ===== SETUP / LOOP =====
void setup() {
  Serial.begin(115200);
  Serial2.begin(115200, SERIAL_8N1, STM_RX, STM_TX);

  for (int i = 0; i < 2; i++) {                        // quat
    ledcAttachChannel(zones[i].fanPin, PWM_FREQ, PWM_RES, i);
    ledcWrite(zones[i].fanPin, 0);
    zones[i].dht.begin();
  }
  for (int i = 0; i < 3; i++) {                        // den
    ledcAttachChannel(LED_PIN[i], PWM_FREQ, PWM_RES, LED_CH[i]);
    ledcWrite(LED_PIN[i], 0);
  }

  Wire.begin(I2C_SDA, I2C_SCL);
  lightMeter.begin();
  SPI.begin(RC_SCK, RC_MISO, RC_MOSI, RC_SS);
  rfid.PCD_Init();
  Serial.printf("[RC522] version 0x%02X (0x91/0x92 la binh thuong)\n",
                rfid.PCD_ReadRegister(MFRC522::VersionReg));

  prefs.begin("shelf", false);
  evtQueue = xQueueCreate(16, 112);

  for (int i = 0; i < 2; i++) {                        // can: nap offset da luu, chi tare lan dau
    zones[i].scale.begin(DOUT[i], CLK[i]);
    zones[i].scale.set_scale(900.0);
    if (prefs.isKey(zones[i].offsetKey)) zones[i].scale.set_offset(prefs.getLong(zones[i].offsetKey));
    else { zones[i].scale.tare(); prefs.putLong(zones[i].offsetKey, zones[i].scale.get_offset()); }
  }

  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) delay(500);

  webSocket.begin(serverHost, serverPort, "/");
  webSocket.onEvent(webSocketEvent);
  webSocket.setReconnectInterval(5000);

  xTaskCreatePinnedToCore(TaskSensorAndPID,  "SensorPID", 4096, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(TaskWebSocket,     "WebSocket", 8192, NULL, 1, NULL, 0);
  xTaskCreatePinnedToCore(TaskStm32,         "Stm32",     4096, NULL, 2, NULL, 0);
  xTaskCreatePinnedToCore(TaskLighting,      "Lighting",  4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(TaskRfidCounter,   "Rfid",      4096, NULL, 1, NULL, 0);
}

void loop() {
  vTaskDelete(NULL);                                  
}
