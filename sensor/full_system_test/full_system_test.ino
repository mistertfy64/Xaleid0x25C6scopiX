#include <Wire.h>
#include <math.h>
#include <string.h>
#include "MAX30105.h"
#include "heartRate.h"
#include "spo2_algorithm.h"
#include <Adafruit_MLX90614.h>
#include <Adafruit_INA219.h>
#include <LiquidCrystal_I2C.h>

#define SDA_PIN 21
#define SCL_PIN 22

// RGB LED & Active Buzzer pins
#define RGB_R_PIN  25
#define RGB_G_PIN  26
#define RGB_B_PIN  27
#define BUZZER_PIN 33

// ถ้าโมดูลทำงานกลับด้าน (ไฟติดตอนสั่งปิด / Buzzer ดังค้างตอนเปิดเครื่อง) ให้เปลี่ยนเป็น true
#define RGB_COMMON_ANODE  false
#define BUZZER_ACTIVE_LOW false

// เกณฑ์แจ้งเตือน (ปรับแก้ได้ตามต้องการ)
const int HR_ALERT_LOW    = 50;
const int HR_WARN_LOW     = 60;
const int HR_WARN_HIGH    = 100;
const int HR_ALERT_HIGH   = 120;
const int SPO2_ALERT_LOW  = 92;
const int SPO2_WARN_LOW   = 95;
const float TEMP_WARN_C   = 37.5f;
const float TEMP_ALERT_C  = 38.5f;

const unsigned long SENSOR_RETRY_MS  = 3000;
const unsigned long READ_INTERVAL_MS = 500;
const unsigned long LCD_INTERVAL_MS  = 500;
const unsigned long BEAT_TIMEOUT_MS  = 3000;
const long FINGER_IR_THRESHOLD       = 50000;

// MAX30102 SpO2 window config
const byte SPO2_DECIMATION         = 4;
const int SPO2_STEP                = FreqS;
const unsigned long SPO2_HOLD_MS   = 5000;
const int32_t SPO2_MIN             = 70;
const int32_t SPO2_MAX             = 100;

MAX30105 pulseSensor;
Adafruit_MLX90614 mlx;
Adafruit_INA219 ina219;
LiquidCrystal_I2C *lcd = nullptr;

bool lcdOk = false;
bool maxOk = false;
bool mlxOk = false;
bool inaOk = false;

unsigned long lastMaxTry = 0;
unsigned long lastMlxTry = 0;
unsigned long lastInaTry = 0;
unsigned long lastRead   = 0;
unsigned long lastLcd    = 0;

// MAX30102 heart rate state
const byte RATE_SIZE = 4;
byte rates[RATE_SIZE];
byte rateCount = 0;
byte rateSpot  = 0;
unsigned long lastBeat = 0;
int bpmAvg = 0;
bool finger = false;

// MAX30102 SpO2 state
uint32_t irBuffer[BUFFER_SIZE];
uint32_t redBuffer[BUFFER_SIZE];
int spo2Filled = 0;
int spo2SinceCalc = 0;
uint32_t irAccum = 0, redAccum = 0;
byte accumCount = 0;
int32_t spo2Value = -1;
unsigned long lastSpo2 = 0;

// MLX90614 & INA219 values
float objTempC = NAN;
float ambTempC = NAN;
float busV     = NAN;
float curMa    = NAN;

// Alert state (non-blocking)
unsigned long shortBeepUntil = 0;
unsigned long lastBlinkMs    = 0;
bool alertPhaseOn            = false;

char prevLines[4][21] = {"", "", "", ""};

// ---------- RGB & Buzzer helpers ----------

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

void triggerShortBeep(unsigned long durationMs = 80) {
  shortBeepUntil = millis() + durationMs;
}

// ---------- I2C & LCD helpers ----------

bool i2cPresent(uint8_t addr) {
  Wire.beginTransmission(addr);
  return (Wire.endTransmission() == 0);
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

void startLcd() {
  uint8_t addr = 0;
  if (i2cPresent(0x27)) addr = 0x27;
  else if (i2cPresent(0x3F)) addr = 0x3F;
  else return;

  lcd = new LiquidCrystal_I2C(addr, 20, 4);
  lcd->begin();
  Wire.setClock(100000);
  lcd->backlight();
  lcd->clear();
  lcdOk = true;

  writeLcdLine(0, " Vital Sign Monitor ");
  writeLcdLine(1, "  Alert Test Mode   ");
  writeLcdLine(2, "");
  writeLcdLine(3, "   Initializing...  ");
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

void tryStartMax() {
  lastMaxTry = millis();
  if (!i2cPresent(0x57)) {
    maxOk = false;
    return;
  }
  maxOk = pulseSensor.begin(Wire, I2C_SPEED_STANDARD);
  if (maxOk) {
    pulseSensor.setup(0x1F, 4, 2, 400, 411, 4096);
    pulseSensor.setPulseAmplitudeGreen(0);
    resetHeartRate();
    resetSpo2();
    finger = false;
  }
}

void tryStartMlx() {
  lastMlxTry = millis();
  if (!i2cPresent(0x5A)) {
    mlxOk = false;
    return;
  }
  mlxOk = mlx.begin(0x5A, &Wire);
}

void tryStartIna() {
  lastInaTry = millis();
  if (!i2cPresent(0x40)) {
    inaOk = false;
    return;
  }
  inaOk = ina219.begin(&Wire);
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
    if (finger) {
      triggerShortBeep(80);  // ติ๊ดสั้น 1 ครั้งเมื่อเริ่มวางนิ้ว
    }
  }
  if (!finger) return;

  addSpo2Sample(ir, red);

  if (checkForBeat(ir)) {
    unsigned long t = millis();
    if (lastBeat != 0) {
      float bpm = 60.0f / ((t - lastBeat) / 1000.0f);
      if (bpm > 20 && bpm < 255) {
        rates[rateSpot] = (byte)bpm;
        rateSpot = (rateSpot + 1) % RATE_SIZE;
        if (rateCount < RATE_SIZE) rateCount++;
        int sum = 0;
        for (byte i = 0; i < rateCount; i++) sum += rates[i];
        bpmAvg = sum / rateCount;
      }
    }
    lastBeat = t;
  }
}

void updateMax() {
  unsigned long now = millis();
  if (!maxOk) {
    if (now - lastMaxTry >= SENSOR_RETRY_MS) tryStartMax();
    return;
  }
  pulseSensor.check();
  while (pulseSensor.available()) {
    uint32_t ir  = pulseSensor.getFIFOIR();
    uint32_t red = pulseSensor.getFIFORed();
    pulseSensor.nextSample();
    processSample(ir, red);
  }
}

void updateOtherSensors() {
  unsigned long now = millis();
  if (now - lastRead < READ_INTERVAL_MS) return;
  lastRead = now;

  if (maxOk && !i2cPresent(0x57)) {
    maxOk = false;
    finger = false;
    resetHeartRate();
    resetSpo2();
  }

  if (!mlxOk) {
    if (now - lastMlxTry >= SENSOR_RETRY_MS) tryStartMlx();
  } else if (!i2cPresent(0x5A)) {
    mlxOk = false;
    objTempC = ambTempC = NAN;
  } else {
    float obj = mlx.readObjectTempC();
    float amb = mlx.readAmbientTempC();
    if (!isnan(obj) && obj > -40.0f && obj < 125.0f) {
      objTempC = obj;
      ambTempC = amb;
    } else {
      objTempC = ambTempC = NAN;
    }
  }

  if (!inaOk) {
    if (now - lastInaTry >= SENSOR_RETRY_MS) tryStartIna();
  } else if (!i2cPresent(0x40)) {
    inaOk = false;
    busV = curMa = NAN;
  } else {
    busV  = ina219.getBusVoltage_V();
    curMa = ina219.getCurrent_mA();
  }
}

// ระดับสถานะ: 0 = Standby (น้ำเงิน), 1 = Normal (เขียว), 2 = Warning (เหลือง), 3 = Alert (แดง+เสียง)
void updateAlerts() {
  unsigned long now = millis();

  bool hrValid   = maxOk && finger && rateCount == RATE_SIZE &&
                   lastBeat != 0 && (now - lastBeat < BEAT_TIMEOUT_MS);
  bool spo2Valid = maxOk && finger && lastSpo2 != 0 &&
                   (now - lastSpo2 < SPO2_HOLD_MS);
  bool tempValid = mlxOk && !isnan(objTempC);

  int level = 0;  // Standby (Blue)

  if (hrValid || spo2Valid) {
    level = 1;  // Normal (Green)
  }

  // เช็ก Warning (Yellow)
  if ((hrValid   && (bpmAvg < HR_WARN_LOW || bpmAvg > HR_WARN_HIGH)) ||
      (spo2Valid && spo2Value < SPO2_WARN_LOW) ||
      (tempValid && objTempC >= TEMP_WARN_C)) {
    if (level < 2) level = 2;
  }

  // เช็ก Alert (Red + Buzzer)
  if ((hrValid   && (bpmAvg < HR_ALERT_LOW || bpmAvg > HR_ALERT_HIGH)) ||
      (spo2Valid && spo2Value < SPO2_ALERT_LOW) ||
      (tempValid && objTempC >= TEMP_ALERT_C)) {
    level = 3;
  }

  // อัปเดตไฟ RGB และเสียง Buzzer แบบไม่บล็อกโค้ด
  if (level == 3) {
    if (now - lastBlinkMs >= 300) {
      lastBlinkMs = now;
      alertPhaseOn = !alertPhaseOn;
    }
    setRgb(alertPhaseOn, false, false);  // แดงกระพริบ
    setBuzzer(alertPhaseOn);             // ร้องติ๊ดๆ เป็นจังหวะ
  } else {
    alertPhaseOn = false;
    if (level == 0)      setRgb(false, false, true);  // น้ำเงิน: รอวางนิ้ว / กำลังวัด
    else if (level == 1) setRgb(false, true, false);  // เขียว: ปกติ
    else if (level == 2) setRgb(true, true, false);   // เหลือง: เฝ้าระวัง

    setBuzzer(now < shortBeepUntil);  // ร้องเฉพาะตอนติ๊ดสั้นเริ่มวางนิ้ว
  }
}

void updateDisplay() {
  if (!lcdOk) return;
  unsigned long now = millis();
  if (now - lastLcd < LCD_INTERVAL_MS) return;
  lastLcd = now;

  bool hrValid = maxOk && finger && rateCount == RATE_SIZE &&
                 lastBeat != 0 && (now - lastBeat < BEAT_TIMEOUT_MS);
  bool spo2Ok  = maxOk && finger && lastSpo2 != 0 &&
                 (now - lastSpo2 < SPO2_HOLD_MS);

  char line0[21], line1[21], line3[21];

  if (!maxOk) {
    snprintf(line0, sizeof(line0), "MAX30102: NOT FOUND");
  } else {
    char hrStr[5], spo2Str[5];
    if (hrValid)      snprintf(hrStr, sizeof(hrStr), "%3d", bpmAvg);
    else if (finger)  snprintf(hrStr, sizeof(hrStr), " ..");
    else              snprintf(hrStr, sizeof(hrStr), " --");

    if (spo2Ok)       snprintf(spo2Str, sizeof(spo2Str), "%3ld", (long)spo2Value);
    else if (finger)  snprintf(spo2Str, sizeof(spo2Str), " ..");
    else              snprintf(spo2Str, sizeof(spo2Str), " --");

    snprintf(line0, sizeof(line0), "HR:%sbpm SpO2:%s%%", hrStr, spo2Str);
  }

  if (!mlxOk) {
    snprintf(line1, sizeof(line1), "MLX90614: NOT FOUND");
  } else if (isnan(objTempC)) {
    snprintf(line1, sizeof(line1), "Body: --.-C Amb:--.-");
  } else {
    snprintf(line1, sizeof(line1), "Body:%4.1fC Amb:%4.1fC", objTempC, ambTempC);
  }

  if (!inaOk) {
    snprintf(line3, sizeof(line3), "INA219: NOT FOUND");
  } else if (isnan(busV)) {
    snprintf(line3, sizeof(line3), "V: --.--V I: ---.-mA");
  } else {
    snprintf(line3, sizeof(line3), "V:%5.2fV I:%6.1fmA", busV, curMa);
  }

  writeLcdLine(0, line0);
  writeLcdLine(1, line1);
  writeLcdLine(2, "");
  writeLcdLine(3, line3);
}

void setup() {
  pinMode(RGB_R_PIN, OUTPUT);
  pinMode(RGB_G_PIN, OUTPUT);
  pinMode(RGB_B_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  setRgb(false, false, true);  // เปิดเครื่องติดสีน้ำเงิน
  setBuzzer(false);

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);

  startLcd();
  tryStartMax();
  tryStartMlx();
  tryStartIna();

  // ทดสอบเสียงสั้นๆ ตอนเปิดเครื่อง
  setBuzzer(true);
  delay(100);
  setBuzzer(false);
  delay(700);

  if (lcdOk && lcd) {
    lcd->clear();
    for (int i = 0; i < 4; i++) prevLines[i][0] = '\0';
  }
}

void loop() {
  updateMax();
  updateOtherSensors();
  updateAlerts();
  updateDisplay();
}