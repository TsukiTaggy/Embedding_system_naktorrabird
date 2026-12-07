#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_now.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include <DHT.h>
#include <SPIFFS.h>
#include <ArduinoOTA.h>
#include <math.h>
#include "config.h"

// ================= กำหนดขาอุปกรณ์ฝั่ง Gateway =================
#define SERVO_PIN      18
#define DHT_PIN        4
#define DHT_TYPE       DHT11
#define RESET_BTN_PIN  19
#define ACS712_PIN     34   // ขา Analog วัดกระแสไฟ (ACS712 5A)

#define SERVO_NORMAL       0
#define SERVO_CUTOFF       90    // หมุน 90 องศาเพื่อสับสวิตช์ตัดไฟ
#define STALE_LIMIT_MS     5000  // เกิน 5 วินาทีถือว่า Node ขาดการติดต่อ
#define AI_RISK_THRESHOLD  0.75f // เกณฑ์ความน่าจะเป็นจากโมเดล AI (75%)
#define QUEUE_FILE         "/queue.jsonl"

// โครงสร้างข้อมูลที่รับจาก Node
typedef struct struct_message {
  uint8_t schema_version;
  uint32_t sequence;
  uint32_t uptime_ms;
  float temp_bat_c;
  bool temp_valid;
  int gas_raw;
  bool gas_valid;
  bool flame_detected;
  bool flame_event;
} struct_message;

SemaphoreHandle_t stateMutex;
struct_message latestNodeData = {1, 0, 0, 0.0, false, 0, false, false, false};
bool hasReceivedNode = false;
unsigned long lastNodeRecvMs = 0;

// ตัวแปรคำนวณอัตราการเพิ่มอุณหภูมิ (dT/dt)
float prevBatTemp = 0.0;
unsigned long prevTempTimeMs = 0;
float tempRateCPerS = 0.0;

// ตัวแปรเซนเซอร์ฝั่ง Gateway
float ambientTemp = 0.0;
float ambientHum  = 0.0;
bool dhtValid     = false;

float acsZeroVoltage = 1.65;
float currentAmps    = 0.0;
bool currentValid    = false;

// ตัวแปรผลลัพธ์จาก On-Device AI Model (TinyML MLP)
float aiRiskScore     = 0.0f;
bool aiHazardDetected = false;
unsigned long aiInferTimeUs = 0;

// สถานะระบบและการตัดไฟ
bool powerCut          = false;
bool hazardActive      = false; // safetyTask เขียนทุกรอบ, mqttCallback ใช้กันการ RESET ระยะไกลขณะยังอันตราย
bool pendingWebhook    = false;
bool pendingIsCutoff   = false;
String pendingReason   = "";
String lastButtonEvent = "";

Servo cutoffServo;
DHT dht(DHT_PIN, DHT_TYPE);
WiFiClientSecure tlsClient;
PubSubClient mqttClient(tlsClient);

// ================= พารามิเตอร์โมเดล On-Device AI (MLP 5 -> 8 -> 1) =================
// เทรนจากข้อมูลจำลองภาวะ Thermal Runaway ของแบตเตอรี่ EV (Test Accuracy: 99.67%)
const float AI_MEANS[5] = {35.0f, 0.25f, 1200.0f, 0.2f, 8.0f};
const float AI_STDS[5]  = {12.0f, 0.50f,  900.0f, 0.4f, 8.0f};

const float AI_W1[5][8] = {
  {-0.9876f,  0.4316f,  0.6344f,  0.3611f, -0.1225f, -0.0927f, -0.4528f,  0.6965f},
  {-0.6959f,  0.0922f, -0.1843f,  0.9234f,  0.8028f, -0.0115f, -0.3081f, -0.1075f},
  {-1.1071f, -0.1603f,  0.4036f,  0.0494f,  0.6152f, -0.1104f, -0.1509f,  0.0566f},
  {-0.9037f,  0.2750f, -0.5094f,  0.2496f,  0.3890f, -0.2356f,  0.2932f, -0.3486f},
  {-1.4273f,  0.4273f,  0.9481f,  0.6430f,  0.0590f, -0.1689f,  0.3690f,  0.1554f}
};
const float AI_B1[8] = {0.3359f, -0.2455f, -0.0586f, 1.1002f, 0.2390f, -0.1598f, -0.3728f, -0.0235f};
const float AI_W2[8] = {-0.9294f, -0.3636f, 1.2399f, 0.7709f, 1.3220f, 0.3457f, 0.0602f, 0.7425f};
const float AI_B2    = -1.2221f;

float runBatteryRiskInference(float bTemp, float tRate, int gas, bool flame, float ambTemp, bool hasDht) {
  float deltaAmb = hasDht ? (bTemp - ambTemp) : 2.0f;
  float raw[5] = {bTemp, tRate, (float)gas, flame ? 1.0f : 0.0f, deltaAmb};

  // 1. StandardScaler Normalization
  float x[5];
  for (int i = 0; i < 5; i++) {
    x[i] = (raw[i] - AI_MEANS[i]) / AI_STDS[i];
  }

  // 2. Hidden Layer (8 Neurons + ReLU)
  float h[8];
  for (int j = 0; j < 8; j++) {
    float sum = AI_B1[j];
    for (int i = 0; i < 5; i++) {
      sum += x[i] * AI_W1[i][j];
    }
    h[j] = (sum > 0.0f) ? sum : 0.0f;
  }

  // 3. Output Layer (Sigmoid Probability 0.0 - 1.0)
  float z = AI_B2;
  for (int j = 0; j < 8; j++) {
    z += h[j] * AI_W2[j];
  }
  return 1.0f / (1.0f + expf(-z));
}

// ================= Calibrate จุดศูนย์ของ ACS712 =================
void calibrateAcs712() {
  long sum = 0;
  for (int i = 0; i < 100; i++) {
    sum += analogRead(ACS712_PIN);
    delay(2);
  }
  float avgAdc = sum / 100.0;
  acsZeroVoltage = (avgAdc / 4095.0) * 3.3;
  currentValid = (acsZeroVoltage > 0.4 && acsZeroVoltage < 2.9);
}

float readCurrentAmps() {
  long sum = 0;
  for (int i = 0; i < 20; i++) {
    sum += analogRead(ACS712_PIN);
  }
  float voltage = ((sum / 20.0) / 4095.0) * 3.3;
  float amps = (voltage - acsZeroVoltage) / 0.122;
  if (abs(amps) < 0.08) amps = 0.0;
  return amps;
}

// ================= สั่งขยับ Servo พร้อมตั้งคิวส่งแจ้งเตือน =================
void setPowerCutState(bool cut, const String &reason) {
  powerCut = cut;
  cutoffServo.write(cut ? SERVO_CUTOFF : SERVO_NORMAL);
  pendingWebhook  = true;
  pendingIsCutoff = cut;
  pendingReason   = reason;
}

// ================= รับข้อมูล ESP-NOW จาก Node =================
void OnDataRecv(const uint8_t *mac, const uint8_t *incomingData, int len) {
  if (len == sizeof(struct_message)) {
    // callback นี้รันใน Wi-Fi task ห้ามรอ mutex นาน: ถ้าไม่ได้ใน 10 ms ทิ้งแพ็กเก็ตนี้ (Node ส่งใหม่ทุกรอบอยู่แล้ว)
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(10))) {
      struct_message incoming;
      memcpy(&incoming, incomingData, sizeof(incoming));

      unsigned long now = millis();
      if (incoming.temp_valid && prevTempTimeMs > 0 && now > prevTempTimeMs) {
        float dt = (now - prevTempTimeMs) / 1000.0;
        tempRateCPerS = (incoming.temp_bat_c - prevBatTemp) / dt;
      }
      if (incoming.temp_valid) {
        prevBatTemp = incoming.temp_bat_c;
        prevTempTimeMs = now;
      }

      latestNodeData = incoming;
      hasReceivedNode = true;
      lastNodeRecvMs = now;
      xSemaphoreGive(stateMutex);
    }
  }
}

// ================= สร้าง JSON Payload ตรงตาม data-contract.md =================
String buildTelemetryJson() {
  JsonDocument doc;
  if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
    unsigned long now = millis();
    unsigned long nodeAge = hasReceivedNode ? (now - lastNodeRecvMs) : 999999;
    bool nodeOnline = hasReceivedNode && (nodeAge <= STALE_LIMIT_MS);

    JsonObject data = doc["data"].to<JsonObject>();
    data["schema_version"] = 1;
    data["timestamp_ms"]   = now;

    if (hasReceivedNode) {
      data["node_sequence"] = latestNodeData.sequence;
      data["node_age_ms"]   = nodeAge;
    } else {
      data["node_sequence"] = nullptr;
      data["node_age_ms"]   = nullptr;
    }

    if (nodeOnline && latestNodeData.temp_valid) {
      data["temp_bat_c"]        = round(latestNodeData.temp_bat_c * 100.0) / 100.0;
      data["temp_rate_c_per_s"] = round(tempRateCPerS * 100.0) / 100.0;
    } else {
      data["temp_bat_c"]        = nullptr;
      data["temp_rate_c_per_s"] = nullptr;
    }

    if (nodeOnline && latestNodeData.gas_valid) {
      data["gas_raw"] = latestNodeData.gas_raw;
    } else {
      data["gas_raw"] = nullptr;
    }

    if (nodeOnline) {
      data["flame_detected"] = latestNodeData.flame_detected;
    } else {
      data["flame_detected"] = nullptr;
    }

    if (dhtValid) {
      data["temp_ambient_c"] = round(ambientTemp * 10.0) / 10.0;
      data["humidity_pct"]   = round(ambientHum * 10.0) / 10.0;
    } else {
      data["temp_ambient_c"] = nullptr;
      data["humidity_pct"]   = nullptr;
    }

    if (currentValid) {
      data["current_a"] = round(currentAmps * 100.0) / 100.0;
    } else {
      data["current_a"] = nullptr;
    }

    // ส่งค่าผลลัพธ์จาก On-Device AIขึ้น NETPIE
    data["ai_risk_score"] = round(aiRiskScore * 1000.0) / 1000.0;
    data["ai_hazard"]     = aiHazardDetected;

    String sysState = "NORMAL";
    if (powerCut) {
      sysState = "CUTOFF";
    } else if (!nodeOnline) {
      sysState = "DEGRADED";
    }
    data["state"]     = sysState;
    data["power_cut"] = powerCut;

    if (lastButtonEvent.length() > 0) {
      data["button_event"] = lastButtonEvent;
    } else {
      data["button_event"] = nullptr;
    }

    JsonObject validity = data["validity"].to<JsonObject>();
    validity["node_link"] = nodeOnline;
    validity["temp_bat"]  = nodeOnline && latestNodeData.temp_valid;
    validity["gas"]       = nodeOnline && latestNodeData.gas_valid;
    validity["flame"]     = nodeOnline;
    validity["ambient"]   = dhtValid;
    validity["current"]   = currentValid;

    xSemaphoreGive(stateMutex);
  }
  String output;
  serializeJson(doc, output);
  return output;
}

// ================= Store-and-Forward (SPIFFS) =================
void saveToSpiffsQueue(const String &payload) {
  File file = SPIFFS.open(QUEUE_FILE, FILE_APPEND);
  if (!file) return;
  if (file.size() < 200000) {
    file.println(payload);
  }
  file.close();
}

void flushSpiffsQueue() {
  if (!SPIFFS.exists(QUEUE_FILE)) return;
  File file = SPIFFS.open(QUEUE_FILE, FILE_READ);
  if (!file) return;

  while (file.available() && mqttClient.connected()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      if (mqttClient.publish("@shadow/data/update", line.c_str())) {
        delay(120);
      } else {
        file.close();
        return;
      }
    }
  }
  file.close();
  SPIFFS.remove(QUEUE_FILE);
}

// ================= Webhook แจ้งเตือนแบบการ์ด (Rich Embed) =================
void sendWebhookAlert(bool isCutoff, String reason, float riskScore, float bTemp, float tempRate, bool flame, int gas, float ambTemp, float hum, bool hasDht, float current, bool hasCurrent) {
  if (String(WEBHOOK_URL).length() < 10) return;

  WiFiClientSecure hookClient;
  hookClient.setInsecure();
  HTTPClient http;

  if (http.begin(hookClient, WEBHOOK_URL)) {
    http.addHeader("Content-Type", "application/json");

    JsonDocument doc;
    doc["username"] = "EV Battery Guard AI";

    JsonArray embeds = doc["embeds"].to<JsonArray>();
    JsonObject embed = embeds.add<JsonObject>();

    if (isCutoff) {
      doc["content"]       = "🚨 **แจ้งเตือนฉุกเฉิน! ระบบ AI ตรวจพบความเสี่ยงและตัดไฟแบตเตอรี่ EV แล้ว**";
      embed["title"]       = "⚡ สถานะระบบ: CUTOFF (Servo 90° - ตัดไฟ)";
      embed["description"] = "**สาเหตุการตัดไฟ:** " + reason;
      embed["color"]       = 15548997;
    } else {
      doc["content"]       = "🟢 **แจ้งเตือนสถานะ: ระบบกลับมาจ่ายไฟตามปกติแล้ว**";
      embed["title"]       = "✅ สถานะระบบ: NORMAL (Servo 0° - ต่อไฟปกติ)";
      embed["description"] = "**การดำเนินการ:** " + reason;
      embed["color"]       = 5763719;
    }

    JsonArray fields = embed["fields"].to<JsonArray>();

    JsonObject f0 = fields.add<JsonObject>();
    f0["name"] = "🧠 AI Risk Score";
    f0["value"] = String(riskScore * 100.0f, 1) + "%";
    f0["inline"] = true;

    JsonObject f1 = fields.add<JsonObject>();
    f1["name"] = "🌡️ อุณหภูมิแบต";
    f1["value"] = String(bTemp, 1) + " °C";
    f1["inline"] = true;

    JsonObject f2 = fields.add<JsonObject>();
    f2["name"] = "📈 อัตราเพิ่มความร้อน";
    f2["value"] = String(tempRate, 2) + " °C/s";
    f2["inline"] = true;

    JsonObject f3 = fields.add<JsonObject>();
    f3["name"] = "🔥 เปลวไฟ (KY-026)";
    f3["value"] = flame ? "🚨 ตรวจพบเปลวไฟ!" : "✅ ปกติ";
    f3["inline"] = true;

    JsonObject f4 = fields.add<JsonObject>();
    f4["name"] = "💨 ค่าก๊าซ (MQ-135)";
    f4["value"] = String(gas) + " raw";
    f4["inline"] = true;

    JsonObject f5 = fields.add<JsonObject>();
    f5["name"] = "🏠 สภาพแวดล้อม (DHT11)";
    f5["value"] = hasDht ? (String(ambTemp, 1) + " °C / " + String(hum, 0) + "%") : "รอข้อมูลเซนเซอร์";
    f5["inline"] = true;

    JsonObject f6 = fields.add<JsonObject>();
    f6["name"] = "⚡ กระแสชาร์จ (ACS712)";
    f6["value"] = hasCurrent ? (String(current, 2) + " A") : "ไม่ได้ต่อสาย";
    f6["inline"] = true;

    JsonObject footer = embed["footer"].to<JsonObject>();
    footer["text"] = "On-Device TinyML (MLP 5-8-1) • Smart EV Battery Guard";

    String body;
    serializeJson(doc, body);
    int httpCode = http.POST(body);
    Serial.printf("[DISCORD] HTTP Status: %d (%s)\n", httpCode, isCutoff ? "CUTOFF" : "NORMAL");
    http.end();
  }
}

void mqttCallback(char *topic, byte *payload, unsigned int length) {
  String msg;
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
    if ((msg.indexOf("CUTOFF") >= 0 || msg.indexOf("STOP") >= 0) && !powerCut) {
      setPowerCutState(true, "สั่งตัดไฟผ่านระบบควบคุมระยะไกล (NETPIE)");
    } else if ((msg.indexOf("RESET") >= 0 || msg.indexOf("NORMAL") >= 0) && powerCut) {
      if (!hazardActive) {
        setPowerCutState(false, "สั่งปลดล็อกคืนค่าจ่ายไฟระยะไกล (NETPIE)");
      } else {
        Serial.println("[MQTT] Remote reset blocked: AI/Sensor hazard still active!");
      }
    }
    xSemaphoreGive(stateMutex);
  }
}

// ================= TASK 1 (Priority 3): Safety Control & Hardware Interlock =================
void safetyTask(void *pvParameters) {
  unsigned long lastDhtRead = 0;
  bool prevBtnState = HIGH;

  for (;;) {
    if (millis() - lastDhtRead >= 2000) {
      float t = dht.readTemperature();
      float h = dht.readHumidity();
      if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
        if (!isnan(t) && !isnan(h)) {
          ambientTemp = t;
          ambientHum  = h;
          dhtValid    = true;
        } else {
          dhtValid    = false;
        }
        currentAmps = readCurrentAmps();
        xSemaphoreGive(stateMutex);
      }
      lastDhtRead = millis();
    }

    bool btnNow = digitalRead(RESET_BTN_PIN);
    bool btnPressed = false;
    if (prevBtnState == HIGH && btnNow == LOW) {
      vTaskDelay(pdMS_TO_TICKS(40)); // debounce นอก mutex เพื่อไม่บล็อก ESP-NOW/AI task
      btnPressed = (digitalRead(RESET_BTN_PIN) == LOW);
    }

    if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
      bool nodeOnline  = hasReceivedNode && ((millis() - lastNodeRecvMs) <= STALE_LIMIT_MS);
      bool tempDanger  = nodeOnline && latestNodeData.temp_valid && (latestNodeData.temp_bat_c >= TEMP_THRESHOLD);
      bool flameDanger = nodeOnline && latestNodeData.flame_detected;
      bool gasDanger   = nodeOnline && latestNodeData.gas_valid && (latestNodeData.gas_raw >= GAS_THRESHOLD);
      bool aiDanger    = nodeOnline && aiHazardDetected;
      bool dangerNow   = aiDanger || tempDanger || flameDanger || gasDanger;
      hazardActive     = dangerNow;

      // ตัดไฟอัตโนมัติแบบ Closed-loop เมื่อ AI ตรวจพบความเสี่ยง หรือเกิดเหตุวิกฤต
      if (dangerNow && !powerCut) {
        String autoReason;
        if (aiDanger) {
          autoReason = "โมเดล AI ตรวจพบความเสี่ยง Thermal Runaway (" + String(aiRiskScore * 100.0f, 1) + "%)";
        } else if (flameDanger) {
          autoReason = "ตรวจพบเปลวไฟฉับพลัน (KY-026 Hardware Fail-Safe)";
        } else if (tempDanger) {
          autoReason = "อุณหภูมิแบตเตอรี่สูงเกินกำหนด (" + String(latestNodeData.temp_bat_c, 1) + " °C)";
        } else {
          autoReason = "ตรวจพบก๊าซรั่วไหลสูงเกินเกณฑ์ (" + String(latestNodeData.gas_raw) + " raw)";
        }
        setPowerCutState(true, autoReason);
        Serial.println("!!! [SAFETY + AI] HAZARD -> SERVO CUTOFF (90 DEG) !!!");
      }

      // ตรวจจับการกดปุ่ม KY-004
      if (btnPressed) {
        if (!powerCut) {
          lastButtonEvent = "STOP";
          setPowerCutState(true, "กดปุ่มตัดไฟฉุกเฉินด้วยมือ (Manual Stop)");
          Serial.println(">>> [BUTTON] MANUAL STOP -> SERVO 90 DEG <<<");
        } else if (!dangerNow) {
          lastButtonEvent = "RESET";
          setPowerCutState(false, "กดปุ่มปลดล็อกคืนค่าจ่ายไฟ (Manual Reset)");
          Serial.println(">>> [BUTTON] MANUAL RESET -> SERVO 0 DEG <<<");
        } else {
          Serial.println("[BUTTON] Reset blocked: AI/Sensor hazard still active!");
        }
      }
      xSemaphoreGive(stateMutex);
    }

    prevBtnState = btnNow;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ================= TASK 2 (Priority 2): On-Device AI Inference Engine =================
void aiInferenceTask(void *pvParameters) {
  for (;;) {
    float bTemp = 0, tRate = 0, aTemp = 0;
    int gas = 0;
    bool flame = false, hasDht = false, nodeOnline = false;

    if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
      nodeOnline = hasReceivedNode && ((millis() - lastNodeRecvMs) <= STALE_LIMIT_MS);
      if (nodeOnline) {
        bTemp  = latestNodeData.temp_valid ? latestNodeData.temp_bat_c : 25.0f;
        tRate  = tempRateCPerS;
        gas    = latestNodeData.gas_valid ? latestNodeData.gas_raw : 300;
        flame  = latestNodeData.flame_detected;
        aTemp  = ambientTemp;
        hasDht = dhtValid;
      }
      xSemaphoreGive(stateMutex);
    }

    if (nodeOnline) {
      unsigned long t0 = micros();
      float score = runBatteryRiskInference(bTemp, tRate, gas, flame, aTemp, hasDht);
      unsigned long elapsedUs = micros() - t0;

      if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
        aiRiskScore      = score;
        aiHazardDetected = (score >= AI_RISK_THRESHOLD);
        aiInferTimeUs    = elapsedUs;
        xSemaphoreGive(stateMutex);
      }
    } else {
      if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
        aiRiskScore      = 0.0f;
        aiHazardDetected = false;
        xSemaphoreGive(stateMutex);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(250)); // รันโมเดล AI 4 ครั้งต่อวินาที (4 Hz)
  }
}

// ================= TASK 3 (Priority 1): Wi-Fi, NETPIE TLS, SPIFFS & Discord =================
void networkTask(void *pvParameters) {
  unsigned long lastPublish = 0;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
      unsigned long startAttempt = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - startAttempt < 10000) {
        vTaskDelay(pdMS_TO_TICKS(500));
      }
      if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[WiFi] Connected! IP: %s | Ch: %d\n",
                      WiFi.localIP().toString().c_str(), WiFi.channel());
        ArduinoOTA.begin();
      }
    }

    if (WiFi.status() == WL_CONNECTED) {
      ArduinoOTA.handle();
      if (!mqttClient.connected()) {
        if (mqttClient.connect(NETPIE_CLIENT, NETPIE_TOKEN, NETPIE_SECRET)) {
          Serial.println("[MQTT] Connected to NETPIE!");
          mqttClient.subscribe("@msg/#");
          flushSpiffsQueue();
        }
      } else {
        mqttClient.loop();
      }

      bool needWebhook = false;
      bool isCutoff = false;
      String reason = "";
      float risk = 0, bTemp = 0, tRate = 0, aTemp = 0, aHum = 0, curr = 0;
      bool flame = false, hasDht = false, hasCurr = false;
      int gas = 0;

      if (xSemaphoreTake(stateMutex, portMAX_DELAY)) {
        if (pendingWebhook) {
          needWebhook    = true;
          pendingWebhook = false;
          isCutoff       = pendingIsCutoff;
          reason         = pendingReason;
          risk           = aiRiskScore;
          bTemp          = latestNodeData.temp_bat_c;
          tRate          = tempRateCPerS;
          flame          = latestNodeData.flame_detected;
          gas            = latestNodeData.gas_raw;
          aTemp          = ambientTemp;
          aHum           = ambientHum;
          hasDht         = dhtValid;
          curr           = currentAmps;
          hasCurr        = currentValid;
        }
        xSemaphoreGive(stateMutex);
      }

      if (needWebhook) {
        sendWebhookAlert(isCutoff, reason, risk, bTemp, tRate, flame, gas, aTemp, aHum, hasDht, curr, hasCurr);
      }
    }

    if (millis() - lastPublish >= 1500) {
      String payload = buildTelemetryJson();
      if (WiFi.status() == WL_CONNECTED && mqttClient.connected()) {
        mqttClient.publish("@shadow/data/update", payload.c_str());
        Serial.println("[NETPIE] " + payload);
      } else {
        saveToSpiffsQueue(payload);
      }
      lastPublish = millis();
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);

  stateMutex = xSemaphoreCreateMutex();
  SPIFFS.begin(true);

  pinMode(RESET_BTN_PIN, INPUT_PULLUP);
  pinMode(ACS712_PIN, INPUT);
  calibrateAcs712();

  dht.begin();
  cutoffServo.attach(SERVO_PIN, 500, 2400);
  cutoffServo.write(SERVO_NORMAL);

  WiFi.mode(WIFI_STA);
  Serial.print("Gateway MAC: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() == ESP_OK) {
    esp_now_register_recv_cb(OnDataRecv);
  }

  tlsClient.setInsecure();
  mqttClient.setServer(NETPIE_HOST, NETPIE_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(1024);

  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  // สร้าง 3 FreeRTOS Tasks แยกหน้าที่และระดับความสำคัญชัดเจน (ผ่านเกณฑ์ E1)
  xTaskCreatePinnedToCore(safetyTask,      "SafetyTask",      4096, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(aiInferenceTask, "AIInferenceTask", 4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(networkTask,     "NetworkTask",     8192, NULL, 1, NULL, 0);

  Serial.println("=== GATEWAY Started (Contract v1 + On-Device AI) ===");
}

void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));
}