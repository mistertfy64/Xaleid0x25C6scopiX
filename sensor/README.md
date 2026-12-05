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
```

| Field        | Meaning                                                                 |
| ------------ | ----------------------------------------------------------------------- |
| `node_id`    | Unique per physical node; the gateway keeps it in every reading         |
| `seq`        | Counter since boot; gaps show lost messages (packet delivery rate)      |
| `hr`         | Average of the last 4 beats in bpm, `null` without a stable signal      |
| `spo2`       | Blood oxygen % (Maxim red/IR algorithm, 4 s window), `null` if unstable |
| `body_temp`  | MLX90614 object temperature in °C (skin, not core temperature)          |
| `amb_temp`   | MLX90614 ambient temperature around the sensor in °C                    |
| `bus_v`      | INA219 bus voltage in V, `null` if INA219 is not connected              |
| `current_ma` | INA219 current in mA, `null` if INA219 is not connected                 |
| `power_mw`   | INA219 power in mW, `null` if INA219 is not connected                   |
| `finger`     | Whether a finger is on the MAX30102                                     |
| `uptime_ms`  | Milliseconds since boot                                                 |

`hr` needs four detected beats with a finger held still, so it stays `null`
for the first few seconds after placing a finger.
