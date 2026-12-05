/*
  Vital Sign Monitor - sensor node (ESP32)

  Embedded Engineering Depth features implemented:
    - E1 (RTOS multitasking): 3 FreeRTOS tasks with reasoned priorities
      communicating through FreeRTOS Queue (xReadingQueue) & Mutexes
      (xI2cMutex, xStateMutex):
        * taskPulseOximeter (prio 3, Core 1): fast 100 Hz MAX30102 FIFO sampling
        * taskAuxSensorsLcd (prio 2, Core 1): MLX90614/INA219 polling, LCD 20x4,
          and periodic snapshot enqueue to xReadingQueue
        * taskNetworkOta    (prio 1, Core 0): Wi-Fi, MQTT ACK/retry queue,
          and ArduinoOTA handler
    - E4 (Reliable communication): application-level MQTT ACK on
      "vsm/ack/<NODE_ID>" with 32-slot pending retry queue on the ESP32
    - E6 (OTA update): ArduinoOTA enabled once Wi-Fi connects
    - E8 (Low-level I2C drivers): custom register-level SMBus/I2C drivers for
      MLX90614 (mlx90614_driver.h with CRC-8 PEC) and INA219 (ina219_driver.h)

  Wiring (shared I2C bus at 100 kHz for MLX90614 compatibility):
    3V3    -> MAX30102 VIN, MLX90614 VCC, INA219 VCC
    5V/VIN -> LCD 2004 VCC (or 3V3 if readable)
    GND    -> GND (all modules)
    GPIO22 -> SCL (all modules)
    GPIO21 -> SDA (all modules)
    GPIO25 -> RGB LED Red
    GPIO26 -> RGB LED Green
    GPIO27 -> RGB LED Blue
    GPIO33 -> Active Buzzer

  Libraries (Arduino Library Manager):
    - SparkFun MAX3010x Pulse and Proximity Sensor Library
    - LiquidCrystal I2C (using begin())
    - PubSubClient (by Nick O'Leary)
    (MLX90614 and INA219 use our own register-level I2C drivers; no Adafruit libs.)

  Copy secrets.example.h to secrets.h and fill in Wi-Fi/MQTT settings.
  secrets.h is git-ignored; never commit it.

  Message format (one JSON object per publish; null = no valid value):
    {"node_id":"node-1","seq":12,"hr":72,"spo2":97,"body_temp":36.45,
     "amb_temp":28.10,"bus_v":5.01,"current_ma":123.4,"power_mw":618.2,
     "finger":true,"uptime_ms":123456}
*/
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "spo2_algorithm.h"
#include <LiquidCrystal_I2C.h>

#include "mlx90614_driver.h"
#include "ina219_driver.h"
#include "secrets.h"

#ifndef NODE_ID
#define NODE_ID "node-1"
#endif

#define SDA_PIN 21
#define SCL_PIN 22

// RGB LED & Active Buzzer pins
#define RGB_R_PIN  25
#define RGB_G_PIN  26
#define RGB_B_PIN  27
#define BUZZER_PIN 33

// Change to true if the module is active-low / common-anode
#define RGB_COMMON_ANODE  false
#define BUZZER_ACTIVE_LOW false

// Local RGB LED / Buzzer alert thresholds
const int HR_ALERT_LOW    = 50;
const int HR_WARN_LOW     = 60;
const int HR_WARN_HIGH    = 100;
const int HR_ALERT_HIGH   = 120;
const int SPO2_ALERT_LOW  = 92;
const int SPO2_WARN_LOW   = 95;
const float TEMP_WARN_C   = 37.5f;
const float TEMP_ALERT_C  = 38.5f;

const unsigned long PUBLISH_INTERVAL_MS = 2000;
const unsigned long TEMP_INTERVAL_MS    = 500;
const unsigned long POWER_INTERVAL_MS   = 500;
const unsigned long LCD_INTERVAL_MS     = 500;
const unsigned long MAX_RETRY_MS        = 5000;
const unsigned long MLX_RETRY_MS        = 10000;
const unsigned long INA_RETRY_MS        = 10000;
const unsigned long MQTT_RETRY_MS       = 5000;
const unsigned long BEAT_TIMEOUT_MS     = 3000;  // no beat for this long -> hr = null
const long FINGER_IR_THRESHOLD          = 50000;

// The sensor delivers 100 samples/s (400 Hz with 4-sample averaging).
// The SpO2 algorithm expects FreqS (25) samples/s, so average every 4 samples.
const byte SPO2_DECIMATION         = 4;
const int SPO2_STEP                = FreqS;       // recalculate once per second
const unsigned long SPO2_HOLD_MS   = 5000;        // no valid result for this long -> spo2 = null
const int32_t SPO2_MIN             = 70;
const int32_t SPO2_MAX             = 100;         // discard physiologically implausible results

const char *TOPIC     = "vsm/sensor/" NODE_ID;
const char *ACK_TOPIC = "vsm/ack/" NODE_ID;

const int PENDING_QUEUE_SIZE       = 32;
const unsigned long ACK_TIMEOUT_MS = 3000;
const uint8_t MAX_RETRY_ATTEMPTS   = 20;

struct ReadingMessage {
  uint32_t seq;
  char payload[320];
};

struct PendingReading {
  bool active;
  uint32_t seq;
  char payload[320];
  unsigned long lastSentMs;
  uint8_t attempts;
};

PendingReading pendingQueue[PENDING_QUEUE_SIZE];
int pendingCount = 0;

// FreeRTOS primitives (E1)
SemaphoreHandle_t xI2cMutex   = nullptr;
SemaphoreHandle_t xStateMutex = nullptr;
QueueHandle_t xReadingQueue   = nullptr;

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
MAX30105 pulseSensor;
Mlx90614Driver mlx;
Ina219Driver ina219;
LiquidCrystal_I2C *lcd = nullptr;

// heart rate state
bool maxOk = false;
unsigned long lastMaxTry = 0;
const byte RATE_SIZE = 4;
byte rates[RATE_SIZE];
byte rateCount = 0;
byte rateSpot = 0;
unsigned long lastBeat = 0;
int bpmAvg = 0;
bool finger = false;

// SpO2 state: sliding window of BUFFER_SIZE (100) decimated samples = 4 s
uint32_t irBuffer[BUFFER_SIZE];
uint32_t redBuffer[BUFFER_SIZE];
int spo2Filled = 0;
int spo2SinceCalc = 0;
uint32_t irAccum = 0, redAccum = 0;
byte accumCount = 0;
int32_t spo2Value = -1;
unsigned long lastSpo2 = 0;

// temperature state
bool mlxOk = false;
unsigned long lastMlxTry = 0;
unsigned long lastTemp = 0;
float skinTempC = NAN;
float ambTempC  = NAN;

// INA219 power state
bool inaOk = false;
unsigned long lastInaTry = 0;
unsigned long lastPower = 0;
float busVoltageV = NAN;
float currentMa   = NAN;
float powerMw     = NAN;

// LCD state (20x4 I2C)
bool lcdOk = false;
uint8_t lcdAddr = 0;
unsigned long lastLcd = 0;
char prevLines[4][21] = {"", "", "", ""};

// network & OTA state
unsigned long lastMqttTry = 0;
unsigned long lastPublish = 0;
uint32_t seq = 0;
bool otaStarted = false;

// Local RGB & Buzzer alert state (non-blocking)
unsigned long shortBeepUntil = 0;
unsigned long lastBlinkMs    = 0;
bool alertPhaseOn            = false;
unsigned long lastMaxCheck   = 0;

void setRgb(bool r, bool g, bool b) {
  if (RGB_COMMON_ANODE) {
    digitalWrite(RGB_R_PIN, r ? LOW : HIGH);
    digitalWrite(RGB_G_PIN, g ? LOW : HIGH);
    digitalWrite(RGB_B_PIN, b ? LOW : HIGH);
  } else {
    digitalWrite(RGB_R_PIN, r ? HIGH : LOW);
    digitalWrite(RGB_G_PIN, g ? HIGH : LOW);
    digitalWrite(RGB_B_PIN, b ? HIGH : LOW);
  }
}

void setBuzzer(bool on) {
  if (BUZZER_ACTIVE_LOW) {
    digitalWrite(BUZZER_PIN, on ? LOW : HIGH);
  } else {
    digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
  }
}

void triggerShortBeepLocked(unsigned long durationMs = 80) {
  shortBeepUntil = millis() + durationMs;
}

bool i2cDevicePresentLocked(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

void scanI2C() {
  Serial.println("--- I2C Bus Scan ---");
  int count = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    if (i2cDevicePresentLocked(addr)) {
      Serial.printf("  Found 0x%02X", addr);
      if (addr == 0x57) Serial.print(" (MAX30102)");
      else if (addr == 0x5A) Serial.print(" (MLX90614 - custom I2C driver)");
      else if (addr == 0x40) Serial.print(" (INA219 - custom I2C driver)");
      else if (addr == 0x27 || addr == 0x3F) Serial.print(" (LCD 2004 I2C)");
      Serial.println();
      count++;
    }
  }
  if (count == 0) {
    Serial.println("  No I2C devices found! Check wiring/power.");
  }
  Serial.println("--------------------");
}

void resetHeartRate() {
  rateCount = 0;
  rateSpot = 0;
  bpmAvg = 0;
  lastBeat = 0;
}

void resetSpo2() {
  spo2Filled = 0;
  spo2SinceCalc = 0;
  irAccum = redAccum = 0;
  accumCount = 0;
  spo2Value = -1;
  lastSpo2 = 0;
}

void tryStartLcd() {
  if (i2cDevicePresentLocked(0x27)) lcdAddr = 0x27;
  else if (i2cDevicePresentLocked(0x3F)) lcdAddr = 0x3F;
  else {
    lcdOk = false;
    Serial.println("LCD 2004 not found at 0x27 or 0x3F");
    return;
  }

  lcd = new LiquidCrystal_I2C(lcdAddr, 20, 4);
  lcd->begin();
  Wire.setClock(100000);  // keep 100 kHz for MLX90614
  lcd->backlight();
  lcd->clear();
  lcdOk = true;
  Serial.printf("LCD 2004 OK (0x%02X)\n", lcdAddr);

  lcd->setCursor(0, 0);
  lcd->print(" Vital Sign Monitor ");
  lcd->setCursor(0, 1);
  lcd->print("   Node: " NODE_ID);
  lcd->setCursor(0, 3);
  lcd->print("   Initializing...  ");
}

void tryStartMaxLocked() {
  lastMaxTry = millis();
  if (!i2cDevicePresentLocked(0x57)) {
    maxOk = false;
    Serial.println("MAX30102 not found (0x57); hr/spo2 will be null");
    return;
  }
  maxOk = pulseSensor.begin(Wire, I2C_SPEED_STANDARD);
  if (maxOk) {
    pulseSensor.setup(0x1F, 4, 2, 400, 411, 4096);
    pulseSensor.setPulseAmplitudeGreen(0);
    resetHeartRate();
    resetSpo2();
    finger = false;
    Serial.println("MAX30102 OK");
  } else {
    Serial.println("MAX30102 init failed; hr/spo2 will be null");
  }
}

void tryStartMlxLocked() {
  lastMlxTry = millis();
  mlxOk = mlx.begin(Mlx90614Driver::DEFAULT_ADDR, &Wire);
  Serial.println(mlxOk ? "MLX90614 OK (custom I2C driver)" : "MLX90614 not found; body_temp will be null");
}

void tryStartInaLocked() {
  lastInaTry = millis();
  if (!i2cDevicePresentLocked(Ina219Driver::DEFAULT_ADDR)) {
    inaOk = false;
    Serial.println("INA219 not found (0x40); power fields will be null");
    return;
  }
  inaOk = ina219.begin(Ina219Driver::DEFAULT_ADDR, &Wire);
  Serial.println(inaOk ? "INA219 OK (custom I2C driver)" : "INA219 init failed; power fields will be null");
}

void setupWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi \"%s\" (non-blocking)\n", WIFI_SSID);
}

void maintainOta() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (!otaStarted) {
    String hostname = String("vsm-") + NODE_ID;
    ArduinoOTA.setHostname(hostname.c_str());
    ArduinoOTA.onStart([]() {
      Serial.println("[OTA] Start updating firmware");
    });
    ArduinoOTA.onEnd([]() {
      Serial.println("\n[OTA] Update complete");
    });
    ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
      Serial.printf("[OTA] Progress: %u%%\r", (progress * 100U) / total);
    });
    ArduinoOTA.onError([](ota_error_t error) {
      Serial.printf("[OTA] Error[%u]\n", error);
    });
    ArduinoOTA.begin();
    otaStarted = true;
    Serial.printf("[OTA] Ready as %s.local (%s)\n",
                  hostname.c_str(), WiFi.localIP().toString().c_str());
  }
  ArduinoOTA.handle();
}

void enqueuePending(uint32_t readingSeq, const char *payload) {
  int slot = -1;
  for (int i = 0; i < PENDING_QUEUE_SIZE; i++) {
    if (!pendingQueue[i].active) {
      slot = i;
      break;
    }
  }
  if (slot == -1) {
    slot = 0;
    for (int i = 1; i < PENDING_QUEUE_SIZE; i++) {
      if (pendingQueue[i].seq < pendingQueue[slot].seq) {
        slot = i;
      }
    }
    Serial.printf("[queue full] evicting unacked seq=%lu\n",
                  (unsigned long)pendingQueue[slot].seq);
    pendingCount--;
  }
  pendingQueue[slot].active = true;
  pendingQueue[slot].seq = readingSeq;
  strncpy(pendingQueue[slot].payload, payload, sizeof(pendingQueue[slot].payload) - 1);
  pendingQueue[slot].payload[sizeof(pendingQueue[slot].payload) - 1] = '\0';
  pendingQueue[slot].lastSentMs = 0;
  pendingQueue[slot].attempts = 0;
  pendingCount++;
}

void ackPending(uint32_t ackedSeq) {
  for (int i = 0; i < PENDING_QUEUE_SIZE; i++) {
    if (pendingQueue[i].active && pendingQueue[i].seq == ackedSeq) {
      pendingQueue[i].active = false;
      if (pendingCount > 0) pendingCount--;
      Serial.printf("[ack] seq=%lu (pending=%d)\n",
                    (unsigned long)ackedSeq, pendingCount);
      return;
    }
  }
}

void onMqttMessage(char *topic, byte *payload, unsigned int length) {
  if (strcmp(topic, ACK_TOPIC) != 0) return;
  char buf[128];
  unsigned int copyLen = length < (sizeof(buf) - 1) ? length : (sizeof(buf) - 1);
  memcpy(buf, payload, copyLen);
  buf[copyLen] = '\0';

  const char *seqPos = strstr(buf, "\"seq\"");
  if (!seqPos) return;
  const char *colon = strchr(seqPos, ':');
  if (!colon) return;
  uint32_t ackedSeq = (uint32_t)strtoul(colon + 1, nullptr, 10);
  ackPending(ackedSeq);
}

void processPendingPublishes() {
  if (!mqtt.connected() || pendingCount == 0) return;
  unsigned long now = millis();

  int oldestIdx = -1;
  for (int i = 0; i < PENDING_QUEUE_SIZE; i++) {
    if (!pendingQueue[i].active) continue;
    if (oldestIdx == -1 || pendingQueue[i].seq < pendingQueue[oldestIdx].seq) {
      oldestIdx = i;
    }
  }
  if (oldestIdx == -1) return;

  PendingReading &item = pendingQueue[oldestIdx];
  if (item.attempts > 0 && now - item.lastSentMs < ACK_TIMEOUT_MS) return;

  if (item.attempts >= MAX_RETRY_ATTEMPTS) {
    Serial.printf("[dropped] seq=%lu after %u attempts\n",
                  (unsigned long)item.seq, item.attempts);
    item.active = false;
    if (pendingCount > 0) pendingCount--;
    return;
  }

  if (mqtt.publish(TOPIC, item.payload)) {
    item.lastSentMs = now;
    item.attempts++;
    Serial.printf("%s seq=%lu attempt=%u %s\n",
                  item.attempts == 1 ? "[sent]" : "[retry]",
                  (unsigned long)item.seq, item.attempts, item.payload);
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  unsigned long now = millis();
  if (now - lastMqttTry < MQTT_RETRY_MS) return;
  lastMqttTry = now;

  Serial.printf("Wi-Fi OK (%s). Connecting to MQTT %s:%d ...\n",
                WiFi.localIP().toString().c_str(), MQTT_HOST, MQTT_PORT);
  String clientId = String("vsm-") + NODE_ID;
  bool ok = mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASSWORD);
  if (ok) {
    mqtt.subscribe(ACK_TOPIC);
    Serial.printf("MQTT connected; subscribed to %s (pending=%d)\n",
                  ACK_TOPIC, pendingCount);
  } else {
    Serial.printf("MQTT connect failed, state=%d (retry in %lus)\n",
                  mqtt.state(), MQTT_RETRY_MS / 1000);
  }
}

void addSpo2Sample(uint32_t ir, uint32_t red) {
  irAccum += ir;
  redAccum += red;
  if (++accumCount < SPO2_DECIMATION) return;
  uint32_t irAvg = irAccum / SPO2_DECIMATION;
  uint32_t redAvg = redAccum / SPO2_DECIMATION;
  irAccum = redAccum = 0;
  accumCount = 0;

  if (spo2Filled == BUFFER_SIZE) {
    memmove(irBuffer, irBuffer + 1, (BUFFER_SIZE - 1) * sizeof(uint32_t));
    memmove(redBuffer, redBuffer + 1, (BUFFER_SIZE - 1) * sizeof(uint32_t));
    spo2Filled--;
  }
  irBuffer[spo2Filled] = irAvg;
  redBuffer[spo2Filled] = redAvg;
  spo2Filled++;
  spo2SinceCalc++;

  if (spo2Filled < BUFFER_SIZE || spo2SinceCalc < SPO2_STEP) return;
  spo2SinceCalc = 0;

  int32_t spo2, algoHr;
  int8_t spo2Valid, algoHrValid;
  maxim_heart_rate_and_oxygen_saturation(irBuffer, BUFFER_SIZE, redBuffer,
                                         &spo2, &spo2Valid, &algoHr, &algoHrValid);
  if (spo2Valid && spo2 >= SPO2_MIN && spo2 <= SPO2_MAX) {
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      spo2Value = spo2;
      lastSpo2 = millis();
      xSemaphoreGive(xStateMutex);
    }
  }
}

void processSample(uint32_t ir, uint32_t red) {
  bool nowFinger = ir > FINGER_IR_THRESHOLD;
  if (nowFinger != finger) {
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      finger = nowFinger;
      resetHeartRate();
      resetSpo2();
      if (finger) {
        triggerShortBeepLocked(80);  // short confirmation beep when finger placed
      }
      xSemaphoreGive(xStateMutex);
    }
  }
  if (!nowFinger) return;

  addSpo2Sample(ir, red);

  if (checkForBeat(ir)) {
    unsigned long now = millis();
    if (lastBeat != 0) {
      float bpm = 60.0f / ((now - lastBeat) / 1000.0f);
      if (bpm > 20 && bpm < 255) {
        rates[rateSpot] = (byte)bpm;
        rateSpot = (rateSpot + 1) % RATE_SIZE;
        if (rateCount < RATE_SIZE) rateCount++;
        int sum = 0;
        for (byte i = 0; i < rateCount; i++) sum += rates[i];
        if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
          bpmAvg = sum / rateCount;
          lastBeat = now;
          xSemaphoreGive(xStateMutex);
        }
        return;
      }
    }
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      lastBeat = now;
      xSemaphoreGive(xStateMutex);
    }
  }
}

void samplePulseOximeter() {
  unsigned long now = millis();
  if (xSemaphoreTake(xI2cMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
  if (!maxOk) {
    if (now - lastMaxTry >= MAX_RETRY_MS) tryStartMaxLocked();
    xSemaphoreGive(xI2cMutex);
    return;
  }
  if (now - lastMaxCheck >= 500) {
    lastMaxCheck = now;
    if (!i2cDevicePresentLocked(0x57)) {
      xSemaphoreGive(xI2cMutex);
      if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        maxOk = false;
        finger = false;
        resetHeartRate();
        resetSpo2();
        xSemaphoreGive(xStateMutex);
      }
      return;
    }
  }
  pulseSensor.check();
  uint32_t irBatch[16];
  uint32_t redBatch[16];
  int count = 0;
  while (pulseSensor.available() && count < 16) {
    irBatch[count] = pulseSensor.getFIFOIR();
    redBatch[count] = pulseSensor.getFIFORed();
    pulseSensor.nextSample();
    count++;
  }
  xSemaphoreGive(xI2cMutex);

  for (int i = 0; i < count; i++) {
    processSample(irBatch[i], redBatch[i]);
  }
}

void sampleTemperature() {
  unsigned long now = millis();
  if (xSemaphoreTake(xI2cMutex, pdMS_TO_TICKS(30)) != pdTRUE) return;
  if (!mlxOk) {
    if (now - lastMlxTry >= MLX_RETRY_MS) tryStartMlxLocked();
    xSemaphoreGive(xI2cMutex);
    return;
  }
  if (now - lastTemp < TEMP_INTERVAL_MS) {
    xSemaphoreGive(xI2cMutex);
    return;
  }
  lastTemp = now;

  if (!i2cDevicePresentLocked(Mlx90614Driver::DEFAULT_ADDR)) {
    xSemaphoreGive(xI2cMutex);
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      mlxOk = false;
      skinTempC = NAN;
      ambTempC  = NAN;
      xSemaphoreGive(xStateMutex);
    }
    return;
  }

  float obj = mlx.readObjectTempC();
  float amb = mlx.readAmbientTempC();
  xSemaphoreGive(xI2cMutex);

  if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    if (!isnan(obj) && obj > -40.0f && obj < 125.0f) {
      skinTempC = obj;
      ambTempC  = amb;
    } else {
      skinTempC = NAN;
      ambTempC  = NAN;
    }
    xSemaphoreGive(xStateMutex);
  }
}

void samplePower() {
  unsigned long now = millis();
  if (xSemaphoreTake(xI2cMutex, pdMS_TO_TICKS(30)) != pdTRUE) return;
  if (!inaOk) {
    if (now - lastInaTry >= INA_RETRY_MS) tryStartInaLocked();
    xSemaphoreGive(xI2cMutex);
    return;
  }
  if (now - lastPower < POWER_INTERVAL_MS) {
    xSemaphoreGive(xI2cMutex);
    return;
  }
  lastPower = now;

  if (!i2cDevicePresentLocked(Ina219Driver::DEFAULT_ADDR)) {
    xSemaphoreGive(xI2cMutex);
    if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
      inaOk = false;
      busVoltageV = NAN;
      currentMa   = NAN;
      powerMw     = NAN;
      xSemaphoreGive(xStateMutex);
    }
    return;
  }

  float v = ina219.getBusVoltage_V();
  float i = ina219.getCurrent_mA();
  float p = ina219.getPower_mW();
  xSemaphoreGive(xI2cMutex);

  if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) == pdTRUE) {
    busVoltageV = v;
    currentMa   = i;
    powerMw     = p;
    xSemaphoreGive(xStateMutex);
  }
}

void writeLcdLineLocked(int row, const char *text) {
  if (!lcdOk || !lcd) return;
  char padded[21];
  int len = strlen(text);
  for (int i = 0; i < 20; i++) {
    padded[i] = (i < len) ? text[i] : ' ';
  }
  padded[20] = '\0';

  if (strcmp(padded, prevLines[row]) != 0) {
    lcd->setCursor(0, row);
    lcd->print(padded);
    strcpy(prevLines[row], padded);
  }
}

void updateLcd() {
  if (!lcdOk) return;
  unsigned long now = millis();
  if (now - lastLcd < LCD_INTERVAL_MS) return;
  lastLcd = now;

  bool sMaxOk, sFinger, sMlxOk, sInaOk;
  byte sRateCount;
  unsigned long sLastBeat, sLastSpo2;
  int sBpmAvg;
  int32_t sSpo2Value;
  float sSkinTemp, sAmbTemp, sBusV, sCurMa;

  if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  sMaxOk = maxOk; sFinger = finger; sRateCount = rateCount;
  sLastBeat = lastBeat; sLastSpo2 = lastSpo2;
  sBpmAvg = bpmAvg; sSpo2Value = spo2Value;
  sMlxOk = mlxOk; sSkinTemp = skinTempC; sAmbTemp = ambTempC;
  sInaOk = inaOk; sBusV = busVoltageV; sCurMa = currentMa;
  xSemaphoreGive(xStateMutex);

  bool hrValid = sMaxOk && sFinger && sRateCount == RATE_SIZE && sLastBeat != 0 &&
                 now - sLastBeat < BEAT_TIMEOUT_MS;
  bool spo2Ok  = sMaxOk && sFinger && sLastSpo2 != 0 && now - sLastSpo2 < SPO2_HOLD_MS;

  char line0[21], line1[21], line3[21];

  if (!sMaxOk) {
    snprintf(line0, sizeof line0, "MAX30102: NOT FOUND");
  } else {
    char hrStr[5], spo2Str[5];
    if (hrValid)      snprintf(hrStr, sizeof hrStr, "%3d", sBpmAvg);
    else if (sFinger) snprintf(hrStr, sizeof hrStr, " ..");
    else              snprintf(hrStr, sizeof hrStr, " --");

    if (spo2Ok)       snprintf(spo2Str, sizeof spo2Str, "%3ld", (long)sSpo2Value);
    else if (sFinger) snprintf(spo2Str, sizeof spo2Str, " ..");
    else              snprintf(spo2Str, sizeof spo2Str, " --");

    snprintf(line0, sizeof line0, "HR:%sbpm SpO2:%s%%", hrStr, spo2Str);
  }

  if (!sMlxOk) {
    snprintf(line1, sizeof line1, "MLX90614: NOT FOUND");
  } else if (isnan(sSkinTemp)) {
    snprintf(line1, sizeof line1, "Body: --.-C Amb:--.-");
  } else {
    snprintf(line1, sizeof line1, "Body:%4.1fC Amb:%4.1fC", sSkinTemp, sAmbTemp);
  }

  if (!sInaOk) {
    snprintf(line3, sizeof line3, "INA219: NOT FOUND");
  } else if (isnan(sBusV)) {
    snprintf(line3, sizeof line3, "V: --.--V I: ---.-mA");
  } else {
    snprintf(line3, sizeof line3, "V:%5.2fV I:%6.1fmA", sBusV, sCurMa);
  }

  if (xSemaphoreTake(xI2cMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    writeLcdLineLocked(0, line0);
    writeLcdLineLocked(1, line1);
    writeLcdLineLocked(2, "");
    writeLcdLineLocked(3, line3);
    xSemaphoreGive(xI2cMutex);
  }
}

void jsonNumber(char *buf, size_t len, float value, int digits) {
  if (isnan(value)) snprintf(buf, len, "null");
  else snprintf(buf, len, "%.*f", digits, value);
}

void enqueueSnapshotToComms() {
  unsigned long now = millis();
  if (now - lastPublish < PUBLISH_INTERVAL_MS) return;
  lastPublish = now;

  bool sMaxOk, sFinger, sMlxOk, sInaOk;
  byte sRateCount;
  unsigned long sLastBeat, sLastSpo2;
  int sBpmAvg;
  int32_t sSpo2Value;
  float sSkinTemp, sAmbTemp, sBusV, sCurMa, sPwrMw;

  if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  sMaxOk = maxOk; sFinger = finger; sRateCount = rateCount;
  sLastBeat = lastBeat; sLastSpo2 = lastSpo2;
  sBpmAvg = bpmAvg; sSpo2Value = spo2Value;
  sMlxOk = mlxOk; sSkinTemp = skinTempC; sAmbTemp = ambTempC;
  sInaOk = inaOk; sBusV = busVoltageV; sCurMa = currentMa; sPwrMw = powerMw;
  xSemaphoreGive(xStateMutex);

  bool hrValid = sMaxOk && sFinger && sRateCount == RATE_SIZE && sLastBeat != 0 &&
                 now - sLastBeat < BEAT_TIMEOUT_MS;
  bool spo2Ok  = sMaxOk && sFinger && sLastSpo2 != 0 && now - sLastSpo2 < SPO2_HOLD_MS;

  char hr[12], spo2[12], temp[12], amb[12], busV[12], curMa[12], pwrMw[12];
  jsonNumber(hr, sizeof hr, hrValid ? (float)sBpmAvg : NAN, 0);
  jsonNumber(spo2, sizeof spo2, spo2Ok ? (float)sSpo2Value : NAN, 0);
  jsonNumber(temp, sizeof temp, sMlxOk ? sSkinTemp : NAN, 2);
  jsonNumber(amb, sizeof amb, sMlxOk ? sAmbTemp : NAN, 2);
  jsonNumber(busV, sizeof busV, sInaOk ? sBusV : NAN, 2);
  jsonNumber(curMa, sizeof curMa, sInaOk ? sCurMa : NAN, 1);
  jsonNumber(pwrMw, sizeof pwrMw, sInaOk ? sPwrMw : NAN, 1);

  ReadingMessage msg;
  msg.seq = seq++;
  snprintf(msg.payload, sizeof msg.payload,
           "{\"node_id\":\"%s\",\"seq\":%lu,\"hr\":%s,\"spo2\":%s,"
           "\"body_temp\":%s,\"amb_temp\":%s,\"bus_v\":%s,"
           "\"current_ma\":%s,\"power_mw\":%s,\"finger\":%s,\"uptime_ms\":%lu}",
           NODE_ID, (unsigned long)msg.seq, hr, spo2, temp, amb, busV, curMa, pwrMw,
           (sMaxOk && sFinger) ? "true" : "false", now);

  xQueueSend(xReadingQueue, &msg, 0);
}

// --- FreeRTOS Tasks (E1) ---

// Priority 3 (highest): 100 Hz MAX30102 FIFO sampling & beat/SpO2 processing
void taskPulseOximeter(void *pvParameters) {
  (void)pvParameters;
  for (;;) {
    samplePulseOximeter();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// Local RGB LED & Buzzer status:
// 0 = Standby (Blue), 1 = Normal (Green), 2 = Warning (Yellow), 3 = Alert (Blinking Red + Buzzer)
void updateAlerts() {
  unsigned long now = millis();

  bool sMaxOk, sFinger, sMlxOk;
  byte sRateCount;
  unsigned long sLastBeat, sLastSpo2, sShortBeepUntil;
  int sBpmAvg;
  int32_t sSpo2Value;
  float sSkinTemp;

  if (xSemaphoreTake(xStateMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  sMaxOk = maxOk; sFinger = finger; sRateCount = rateCount;
  sLastBeat = lastBeat; sLastSpo2 = lastSpo2;
  sBpmAvg = bpmAvg; sSpo2Value = spo2Value;
  sMlxOk = mlxOk; sSkinTemp = skinTempC;
  sShortBeepUntil = shortBeepUntil;
  xSemaphoreGive(xStateMutex);

  bool hrValid   = sMaxOk && sFinger && sRateCount == RATE_SIZE &&
                   sLastBeat != 0 && (now - sLastBeat < BEAT_TIMEOUT_MS);
  bool spo2Valid = sMaxOk && sFinger && sLastSpo2 != 0 &&
                   (now - sLastSpo2 < SPO2_HOLD_MS);
  bool tempValid = sMlxOk && !isnan(sSkinTemp);

  int level = 0;  // Standby (Blue)
  if (hrValid || spo2Valid) {
    level = 1;    // Normal (Green)
  }

  // Warning (Yellow)
  if ((hrValid   && (sBpmAvg < HR_WARN_LOW || sBpmAvg > HR_WARN_HIGH)) ||
      (spo2Valid && sSpo2Value < SPO2_WARN_LOW) ||
      (tempValid && sSkinTemp >= TEMP_WARN_C)) {
    if (level < 2) level = 2;
  }

  // Alert (Blinking Red + Buzzer)
  if ((hrValid   && (sBpmAvg < HR_ALERT_LOW || sBpmAvg > HR_ALERT_HIGH)) ||
      (spo2Valid && sSpo2Value < SPO2_ALERT_LOW) ||
      (tempValid && sSkinTemp >= TEMP_ALERT_C)) {
    level = 3;
  }

  if (level == 3) {
    if (now - lastBlinkMs >= 300) {
      lastBlinkMs = now;
      alertPhaseOn = !alertPhaseOn;
    }
    setRgb(alertPhaseOn, false, false);
    setBuzzer(alertPhaseOn);
  } else {
    alertPhaseOn = false;
    if (level == 0)      setRgb(false, false, true);  // Blue: standby / measuring
    else if (level == 1) setRgb(false, true, false);  // Green: normal
    else if (level == 2) setRgb(true, true, false);   // Yellow: warning

    setBuzzer(now < sShortBeepUntil);                 // short beep on finger placed
  }
}

// Priority 2 (medium): MLX90614 + INA219 custom I2C drivers, RGB/Buzzer alerts, LCD, snapshot producer
void taskAuxSensorsLcd(void *pvParameters) {
  (void)pvParameters;
  for (;;) {
    sampleTemperature();
    samplePower();
    updateAlerts();
    updateLcd();
    enqueueSnapshotToComms();
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// Priority 1 (low, Core 0): Wi-Fi, ArduinoOTA (E6), MQTT ACK/retry queue (E4)
void taskNetworkOta(void *pvParameters) {
  (void)pvParameters;
  ReadingMessage msg;
  for (;;) {
    maintainOta();
    maintainMqtt();
    mqtt.loop();

    while (xQueueReceive(xReadingQueue, &msg, 0) == pdTRUE) {
      enqueuePending(msg.seq, msg.payload);
      if (!mqtt.connected()) {
        Serial.printf("[buffered] seq=%lu pending=%d %s\n",
                      (unsigned long)msg.seq, pendingCount, msg.payload);
      }
    }
    processPendingPublishes();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\n--- VSM sensor node %s (FreeRTOS + Custom I2C + OTA + ACK + Alerts) ---\n", NODE_ID);

  pinMode(RGB_R_PIN, OUTPUT);
  pinMode(RGB_G_PIN, OUTPUT);
  pinMode(RGB_B_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  setRgb(false, false, true);  // Blue on boot
  setBuzzer(false);

  for (int i = 0; i < PENDING_QUEUE_SIZE; i++) pendingQueue[i].active = false;

  xI2cMutex     = xSemaphoreCreateMutex();
  xStateMutex   = xSemaphoreCreateMutex();
  xReadingQueue = xQueueCreate(8, sizeof(ReadingMessage));

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);  // MLX90614 (SMBus) max 100 kHz

  scanI2C();

  tryStartLcd();
  tryStartMaxLocked();
  tryStartMlxLocked();
  tryStartInaLocked();

  // Short startup beep
  setBuzzer(true);
  delay(100);
  setBuzzer(false);

  setupWifi();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);
  mqtt.setSocketTimeout(3);

  if (lcdOk && lcd) {
    delay(500);
    lcd->clear();
    for (int i = 0; i < 4; i++) prevLines[i][0] = '\0';
  }

  // Launch 3 FreeRTOS tasks with reasoned priorities (E1)
  xTaskCreatePinnedToCore(taskPulseOximeter, "PulseOx",    4096, nullptr, 3, nullptr, 1);
  xTaskCreatePinnedToCore(taskAuxSensorsLcd, "AuxLcd",     4096, nullptr, 2, nullptr, 1);
  xTaskCreatePinnedToCore(taskNetworkOta,    "NetworkOta", 6144, nullptr, 1, nullptr, 0);
}

void loop() {
  // All work runs inside the 3 FreeRTOS tasks above.
  vTaskDelay(pdMS_TO_TICKS(1000));
}
