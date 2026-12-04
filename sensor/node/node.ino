/*
  Vital Sign Monitor - sensor node (ESP32)

  Reads heart rate and SpO2 from a MAX30102, skin/ambient temperature from a
  GY-906 MLX90614 (optional), voltage/current/power from an INA219 (optional),
  displays live values on a 20x4 I2C LCD (optional), and publishes one JSON
  reading every PUBLISH_INTERVAL_MS to the gateway's MQTT broker on topic
  "vsm/sensor/<NODE_ID>".

  Heart rate: beat detection on the IR signal (SparkFun checkForBeat).
  SpO2: Maxim's red/IR ratio algorithm (SparkFun spo2_algorithm) over a
  4 s window, recalculated every second. Demo-grade only, not a medical device.

  Wiring (shared I2C bus at 100 kHz for MLX90614 compatibility):
    3V3    -> MAX30102 VIN, MLX90614 VCC, INA219 VCC
    5V/VIN -> LCD 2004 VCC (or 3V3 if readable)
    GND    -> GND (all modules)
    GPIO22 -> SCL (all modules)
    GPIO21 -> SDA (all modules)

  Libraries (Arduino Library Manager):
    - SparkFun MAX3010x Pulse and Proximity Sensor Library
    - Adafruit MLX90614 Library
    - Adafruit INA219
    - LiquidCrystal I2C (using begin())
    - c (by Nick O'Leary)

  Copy secrets.example.h to secrets.h and fill in Wi-Fi/MQTT settings.
  secrets.h is git-ignored; never commit it.

  Message format (one JSON object per publish; null = no valid value):
    {"node_id":"node-1","seq":12,"hr":72,"spo2":97,"body_temp":36.45,
     "amb_temp":28.10,"bus_v":5.01,"current_ma":123.4,"power_mw":618.2,
     "finger":true,"uptime_ms":123456}
*/
#include <WiFi.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <math.h>
#include <string.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "spo2_algorithm.h"
#include <Adafruit_MLX90614.h>
#include <Adafruit_INA219.h>
#include <LiquidCrystal_I2C.h>

#include "secrets.h"

#ifndef NODE_ID
#define NODE_ID "node-1"
#endif

#define SDA_PIN 21
#define SCL_PIN 22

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

const char *TOPIC = "vsm/sensor/" NODE_ID;
const char *ACK_TOPIC = "vsm/ack/" NODE_ID;

const int PENDING_QUEUE_SIZE = 32;
const unsigned long ACK_TIMEOUT_MS = 3000;
const uint8_t MAX_RETRY_ATTEMPTS = 20;

struct PendingReading {
  bool active;
  uint32_t seq;
  char payload[320];
  unsigned long lastSentMs;
  uint8_t attempts;
};

PendingReading pendingQueue[PENDING_QUEUE_SIZE];
int pendingCount = 0;

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
MAX30105 pulseSensor;
Adafruit_MLX90614 mlx;
Adafruit_INA219 ina219;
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
int spo2Filled = 0;          // samples currently in the window
int spo2SinceCalc = 0;       // new samples since the last calculation
uint32_t irAccum = 0, redAccum = 0;
byte accumCount = 0;
int32_t spo2Value = -1;
unsigned long lastSpo2 = 0;  // millis() of the last valid SpO2 result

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

// network state
unsigned long lastMqttTry = 0;
unsigned long lastPublish = 0;
uint32_t seq = 0;

bool i2cDevicePresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
}

void scanI2C() {
  Serial.println("--- I2C Bus Scan ---");
  int count = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    if (i2cDevicePresent(addr)) {
      Serial.printf("  Found 0x%02X", addr);
      if (addr == 0x57) Serial.print(" (MAX30102)");
      else if (addr == 0x5A) Serial.print(" (MLX90614)");
      else if (addr == 0x40) Serial.print(" (INA219)");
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
  if (i2cDevicePresent(0x27)) lcdAddr = 0x27;
  else if (i2cDevicePresent(0x3F)) lcdAddr = 0x3F;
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
  // Row 2 (3rd row on LCD) intentionally left blank
  lcd->setCursor(0, 3);
  lcd->print("   Initializing...  ");
}

void tryStartMax() {
  lastMaxTry = millis();
  if (!i2cDevicePresent(0x57)) {
    maxOk = false;
    Serial.println("MAX30102 not found (0x57); hr/spo2 will be null");
    return;
  }
  maxOk = pulseSensor.begin(Wire, I2C_SPEED_STANDARD);
  if (maxOk) {
    // brightness 0x1F, 4-sample average, red+IR, 400 Hz, 411 us, 4096 nA range
    // -> 100 samples/s out of the FIFO. Red LED stays at the same amplitude as
    // IR because SpO2 is computed from the red/IR ratio.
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

void tryStartMlx() {
  lastMlxTry = millis();
  mlxOk = mlx.begin(0x5A, &Wire);
  Serial.println(mlxOk ? "MLX90614 OK" : "MLX90614 not found; body_temp will be null");
}

void tryStartIna() {
  lastInaTry = millis();
  if (!i2cDevicePresent(0x40)) {
    inaOk = false;
    Serial.println("INA219 not found (0x40); power fields will be null");
    return;
  }
  inaOk = ina219.begin(&Wire);
  Serial.println(inaOk ? "INA219 OK" : "INA219 init failed; power fields will be null");
}

void setupWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("Connecting to Wi-Fi \"%s\" (non-blocking)\n", WIFI_SSID);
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
    // Buffer full: evict the oldest sequence to preserve the newest reading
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

  // Pick the oldest pending reading (lowest seq) for FIFO delivery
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

// Adds one 100 Hz red/IR sample to the SpO2 window (decimated to 25 Hz) and
// runs the Maxim algorithm once per second when the 4 s window is full.
void addSpo2Sample(uint32_t ir, uint32_t red) {
  irAccum += ir;
  redAccum += red;
  if (++accumCount < SPO2_DECIMATION) return;
  uint32_t irAvg = irAccum / SPO2_DECIMATION;
  uint32_t redAvg = redAccum / SPO2_DECIMATION;
  irAccum = redAccum = 0;
  accumCount = 0;

  if (spo2Filled == BUFFER_SIZE) {  // slide the window by one sample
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
    spo2Value = spo2;
    lastSpo2 = millis();
  }
}

void processSample(uint32_t ir, uint32_t red) {
  bool nowFinger = ir > FINGER_IR_THRESHOLD;
  if (nowFinger != finger) {
    finger = nowFinger;
    resetHeartRate();
    resetSpo2();
  }
  if (!finger) return;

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
        bpmAvg = sum / rateCount;
      }
    }
    lastBeat = now;
  }
}

// Reads every new sample from the MAX30102 FIFO: IR drives beat detection,
// red + IR feed the SpO2 window.
void samplePulseOximeter() {
  unsigned long now = millis();
  if (!maxOk) {
    if (now - lastMaxTry >= MAX_RETRY_MS) tryStartMax();
    return;
  }
  pulseSensor.check();
  while (pulseSensor.available()) {
    uint32_t ir = pulseSensor.getFIFOIR();
    uint32_t red = pulseSensor.getFIFORed();
    pulseSensor.nextSample();
    processSample(ir, red);
  }
}

void sampleTemperature() {
  unsigned long now = millis();
  if (!mlxOk) {
    if (now - lastMlxTry >= MLX_RETRY_MS) tryStartMlx();
    return;
  }
  if (now - lastTemp < TEMP_INTERVAL_MS) return;
  lastTemp = now;

  float obj = mlx.readObjectTempC();
  float amb = mlx.readAmbientTempC();
  if (!isnan(obj) && obj > -40.0f && obj < 125.0f) {
    skinTempC = obj;
    ambTempC  = amb;
  } else {
    skinTempC = NAN;
    ambTempC  = NAN;
  }
}

void samplePower() {
  unsigned long now = millis();
  if (!inaOk) {
    if (now - lastInaTry >= INA_RETRY_MS) tryStartIna();
    return;
  }
  if (now - lastPower < POWER_INTERVAL_MS) return;
  lastPower = now;

  busVoltageV = ina219.getBusVoltage_V();
  currentMa   = ina219.getCurrent_mA();
  powerMw     = ina219.getPower_mW();
}

void writeLcdLine(int row, const char *text) {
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

  bool hrValid = maxOk && finger && rateCount == RATE_SIZE && lastBeat != 0 &&
                 now - lastBeat < BEAT_TIMEOUT_MS;
  bool spo2Ok  = maxOk && finger && lastSpo2 != 0 && now - lastSpo2 < SPO2_HOLD_MS;

  char line0[21], line1[21], line3[21];

  // Row 0 (1st row): HR & SpO2
  if (!maxOk) {
    snprintf(line0, sizeof line0, "MAX30102: NOT FOUND");
  } else {
    char hrStr[5], spo2Str[5];
    if (hrValid)      snprintf(hrStr, sizeof hrStr, "%3d", bpmAvg);
    else if (finger)  snprintf(hrStr, sizeof hrStr, " ..");
    else              snprintf(hrStr, sizeof hrStr, " --");

    if (spo2Ok)       snprintf(spo2Str, sizeof spo2Str, "%3ld", (long)spo2Value);
    else if (finger)  snprintf(spo2Str, sizeof spo2Str, " ..");
    else              snprintf(spo2Str, sizeof spo2Str, " --");

    snprintf(line0, sizeof line0, "HR:%sbpm SpO2:%s%%", hrStr, spo2Str);
  }

  // Row 1 (2nd row): Body & Ambient Temperature (MLX90614)
  if (!mlxOk) {
    snprintf(line1, sizeof line1, "MLX90614: NOT FOUND");
  } else if (isnan(skinTempC)) {
    snprintf(line1, sizeof line1, "Body: --.-C Amb:--.-");
  } else {
    snprintf(line1, sizeof line1, "Body:%4.1fC Amb:%4.1fC", skinTempC, ambTempC);
  }

  // Row 2 (3rd row): intentionally left blank

  // Row 3 (4th row): INA219 Bus Voltage & Current
  if (!inaOk) {
    snprintf(line3, sizeof line3, "INA219: NOT FOUND");
  } else if (isnan(busVoltageV)) {
    snprintf(line3, sizeof line3, "V: --.--V I: ---.-mA");
  } else {
    snprintf(line3, sizeof line3, "V:%5.2fV I:%6.1fmA", busVoltageV, currentMa);
  }

  writeLcdLine(0, line0);
  writeLcdLine(1, line1);
  writeLcdLine(2, "");
  writeLcdLine(3, line3);
}

// Writes a number or the literal null into buf.
void jsonNumber(char *buf, size_t len, float value, int digits) {
  if (isnan(value)) snprintf(buf, len, "null");
  else snprintf(buf, len, "%.*f", digits, value);
}

void publishReading() {
  unsigned long now = millis();
  if (now - lastPublish < PUBLISH_INTERVAL_MS) return;
  lastPublish = now;

  bool hrValid = maxOk && finger && rateCount == RATE_SIZE && lastBeat != 0 &&
                 now - lastBeat < BEAT_TIMEOUT_MS;
  bool spo2Ok  = maxOk && finger && lastSpo2 != 0 && now - lastSpo2 < SPO2_HOLD_MS;

  char hr[12], spo2[12], temp[12], amb[12], busV[12], curMa[12], pwrMw[12];
  jsonNumber(hr, sizeof hr, hrValid ? (float)bpmAvg : NAN, 0);
  jsonNumber(spo2, sizeof spo2, spo2Ok ? (float)spo2Value : NAN, 0);
  jsonNumber(temp, sizeof temp, mlxOk ? skinTempC : NAN, 2);
  jsonNumber(amb, sizeof amb, mlxOk ? ambTempC : NAN, 2);
  jsonNumber(busV, sizeof busV, inaOk ? busVoltageV : NAN, 2);
  jsonNumber(curMa, sizeof curMa, inaOk ? currentMa : NAN, 1);
  jsonNumber(pwrMw, sizeof pwrMw, inaOk ? powerMw : NAN, 1);

  uint32_t currentSeq = seq++;
  char payload[320];
  snprintf(payload, sizeof payload,
           "{\"node_id\":\"%s\",\"seq\":%lu,\"hr\":%s,\"spo2\":%s,"
           "\"body_temp\":%s,\"amb_temp\":%s,\"bus_v\":%s,"
           "\"current_ma\":%s,\"power_mw\":%s,\"finger\":%s,\"uptime_ms\":%lu}",
           NODE_ID, (unsigned long)currentSeq, hr, spo2, temp, amb, busV, curMa, pwrMw,
           (maxOk && finger) ? "true" : "false", now);

  enqueuePending(currentSeq, payload);
  if (!mqtt.connected()) {
    Serial.printf("[buffered] seq=%lu pending=%d %s\n",
                  (unsigned long)currentSeq, pendingCount, payload);
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\n--- VSM sensor node %s ---\n", NODE_ID);

  for (int i = 0; i < PENDING_QUEUE_SIZE; i++) pendingQueue[i].active = false;

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);  // MLX90614 (SMBus) max 100 kHz

  scanI2C();

  tryStartLcd();
  tryStartMax();
  tryStartMlx();
  tryStartIna();

  setupWifi();
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(onMqttMessage);
  mqtt.setBufferSize(512);
  mqtt.setSocketTimeout(3);  // keep reconnect attempts short so sampling resumes quickly

  if (lcdOk && lcd) {
    delay(500);
    lcd->clear();
    for (int i = 0; i < 4; i++) prevLines[i][0] = '\0';
  }
}

void loop() {
  samplePulseOximeter();  // keep this fast: beat detection needs every sample
  sampleTemperature();
  samplePower();
  updateLcd();
  maintainMqtt();
  mqtt.loop();
  publishReading();
  processPendingPublishes();
}
