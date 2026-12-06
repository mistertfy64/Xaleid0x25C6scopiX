# Sensor node (ESP32)

`node/node.ino` reads heart rate and SpO2 from a MAX30102, skin/ambient
temperature from a GY-906 MLX90614 (optional), and voltage/current/power from
an INA219 (optional). It displays live readings on a 20x4 I2C LCD (optional,
row 3 left blank) and publishes one JSON reading every 2 s over Wi-Fi to the
gateway's MQTT broker. Missing sensors report `null` and retry automatically.

## Wiring

All modules share the I2C bus:

| ESP32  | MAX30102 | GY-906 | INA219 | LCD 2004 I2C |
| ------ | -------- | ------ | ------ | ------------ |
| 3V3    | VIN      | VCC    | VCC    | —            |
| 5V/VIN | —        | —      | —      | VCC          |
| GND    | GND      | GND    | GND    | GND          |
| GPIO22 | SCL      | SCL    | SCL    | SCL          |
| GPIO21 | SDA      | SDA    | SDA    | SDA          |

I2C addresses: MAX30102 `0x57`, MLX90614 `0x5A`, INA219 `0x40`, LCD 2004
`0x27` or `0x3F` (auto-detected). The bus runs at 100 kHz because the MLX90614
does not support faster speeds.

Local alert outputs (optional):

| ESP32  | Module                     |
| ------ | -------------------------- |
| GPIO25 | RGB LED Red                |
| GPIO26 | RGB LED Green              |
| GPIO27 | RGB LED Blue               |
| GPIO33 | Active Buzzer (I/O or SIG) |

Alert states and thresholds (`updateAlerts()` in `node/node.ino`):

| State               | RGB LED               | Active Buzzer             | Condition                                                     |
| ------------------- | --------------------- | ------------------------- | ------------------------------------------------------------- |
| Standby / Measuring | Blue                  | Single short beep on finger detection | No finger detected, or waiting for HR/SpO2 to stabilize       |
| Normal              | Green                 | Silent                    | HR 60–100 bpm, SpO2 ≥ 95%, Temp < 37.5°C                      |
| Warning             | Yellow (Red + Green)  | Silent                    | HR 50–59 or 101–120 bpm, SpO2 92–94%, Temp 37.5–38.4°C        |
| Alert               | Blinking Red          | Rhythmic beeping          | HR < 50 or > 120 bpm, SpO2 < 92%, Temp ≥ 38.5°C               |

## Build

1. In the Arduino Library Manager install **SparkFun MAX3010x Pulse and
   Proximity Sensor Library**, **Adafruit MLX90614 Library**, **Adafruit
   INA219**, **LiquidCrystal I2C** and **PubSubClient**.
2. Copy `node/secrets.example.h` to `node/secrets.h` and fill in the Wi-Fi
   hotspot, the gateway's IP address, the MQTT user and a unique `NODE_ID`.
   `secrets.h` is git-ignored; never commit it.
3. Open `node/node.ino`, select **ESP32 Dev Module**, upload, and open the
   Serial Monitor at 115200 baud. Each publish prints `[sent]` or
   `[not sent]` followed by the JSON.

## Message format

Topic: `vsm/sensor/<node_id>`

```json
{"node_id":"node-1","seq":12,"hr":72,"spo2":97,"body_temp":36.45,"amb_temp":28.10,"bus_v":5.01,"current_ma":123.4,"power_mw":618.2,"finger":true,"uptime_ms":123456}
