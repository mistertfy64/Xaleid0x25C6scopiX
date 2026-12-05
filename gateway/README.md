The gateway stores each completed session in `spool/gateway_queue.sqlite3`
before uploading it. Failed network requests, timeouts, HTTP 5xx responses, and
HTTP 429 responses are retried with exponential backoff (up to 5 minutes).
The queue is retained across restarts; set `VSM_SPOOL_DIR` to choose another
location with persistent storage.

Each upload attempt logs in again because gateway tokens are one-time use.
Each queued session carries a generated `session_id` idempotency key so retries
after a lost response do not create duplicate records on the cloud backend.

Install gateway dependencies with `python -m pip install -r requirements.txt`.
From the repository root, install test dependencies with
`python -m pip install -r gateway/requirements-dev.txt` and run
`python -m pytest gateway/tests`.
Copy `.env.example` to `.env` and set `VSM_URL`, `VSM_USER`, `VSM_PASS`, and
`MQTT_BROKER_URL` (plus `MQTT_BROKER_PORT`, `MQTT_USER`, `MQTT_PASSWORD`, and
`MQTT_TOPIC` if needed; defaults are port `1883` and topic `vsm/sensor/+`).
The URL must use HTTPS; certificate verification is always enabled. For a LAN
CA, set `REQUESTS_CA_BUNDLE` to its trusted certificate file.

By default (when neither `--fake` nor `--port` is supplied), the gateway
subscribes to the MQTT broker and batches `--n` readings per uploaded session
(matching the ESP32 sensor node topic `vsm/sensor/<node_id>`). Pass `--port` to
read from serial instead, or `--fake` to generate test readings.

Each incoming sensor reading must be a JSON object matching the ESP32 sensor
node payload (`null` when a sensor value is unavailable):

```json
{
  "node_id": "node-1",
  "seq": 12,
  "hr": 72,
  "spo2": 97,
  "body_temp": 36.45,
  "amb_temp": 28.10,
  "bus_v": 5.01,
  "current_ma": 123.4,
  "power_mw": 618.2,
  "finger": true,
  "uptime_ms": 123456
}
```

The gateway validates these fields (ignoring malformed or incomplete messages)
and enriches each reading with `machine_temp`, `dht_temp`, `dht_humidity`, and
`t` before queueing and uploading the session.

## Raspberry Pi Zero 2 W Hardware (`pi_hardware.py`)

The gateway also supports local peripherals connected directly to Raspberry Pi
Zero 2 W:

- **DHT11** (included in uploaded readings as `dht_temp` and `dht_humidity`;
  also used as fallback for `machine_temp` when LM35/ADS1115 is not attached):
  - Pin 1 (3.3V) → VCC
  - Pin 7 (`GPIO 4`) → DATA
  - Pin 9 (GND) → GND
- **HC-SR04 + 3.3V/5V Level Shifter** (local proximity trigger only; not
  included in uploaded JSON):
  - Pin 2 (5V) → VCC & HV
  - Pin 6 (GND) → GND
  - Pin 16 (`GPIO 23`) → TRIG
  - Pin 18 (`GPIO 24`) → ECHO (through level shifter)
  - Pin 17 (3.3V) → LV
- **Servo #1** (local actuator; rotates `0°` → `90°` when HC-SR04 detects an
  object within `20 cm`, holds `90°` for `3 s` after the object leaves, then
  returns to `0°`; configurable via `VSM_PROXIMITY_THRESHOLD_CM` and
  `VSM_SERVO_HOLD_SECONDS`):
  - Pin 32 (`GPIO 12` PWM) → Signal (use external 5V supply if the servo causes
    Pi brownouts, with common GND)

Install OS-level GPIO libraries on Raspberry Pi OS (Bookworm / Bullseye):

```sh
sudo apt update
sudo apt install -y libgpiod2 python3-lgpio
# Optional (recommended for jitter-free hardware DMA PWM on Servo):
# sudo apt install -y pigpio python3-pigpio && sudo systemctl enable --now pigpiod
```

If using `pigpiod`, set `GPIOZERO_PIN_FACTORY=pigpio` in `/etc/vsm/gateway.env`
(or export it before running). To bench-test DHT11, HC-SR04, and Servo directly
on the Pi without MQTT/Cloud:

```sh
python gateway/pi_hardware.py
```

Pass `--no-proximity-servo` to `gateway.py` to disable the HC-SR04/Servo thread.

The LM35 connects to ADS1115 A0; power the ADS1115 at 3.3 V and share ground
with the Pi. Keep the LM35 output within the ADC input range. The gateway
averages five voltage samples and converts at 10 mV/°C. If the ADS1115 or its
CircuitPython libraries are unavailable, `machine_temp` falls back to `dht_temp`
(or `None` if DHT11 is also unavailable).

## Discord Webhook Alerts

Set `DISCORD_WEBHOOK_URL` (must be an `https://` URL) in `gateway/.env` (or
`/etc/vsm/gateway.env`) to send automatic Discord embed alerts whenever a
sensor reading crosses warning or critical thresholds for heart rate, SpO₂,
body temperature, or machine temperature. Alerts are rate-limited per node and
severity using `DISCORD_ALERT_COOLDOWN_SECONDS` (default `60` seconds), and
network failures are logged without interrupting MQTT collection or upload.

## systemd on Raspberry Pi OS

From the repository root, install the files under `/opt/vsm`, create a service
user, and give it access to the serial, I2C, and GPIO devices. Enable I2C in
`raspi-config` first:

```sh
sudo useradd --system --create-home --home-dir /opt/vsm --shell /usr/sbin/nologin vsm
sudo usermod -aG dialout,i2c,gpio vsm
sudo install -d -o root -g root /opt/vsm/gateway
sudo cp gateway/gateway.py gateway/pi_hardware.py gateway/requirements.txt /opt/vsm/gateway/
sudo python3 -m venv --system-site-packages /opt/vsm/venv
sudo /opt/vsm/venv/bin/pip install -r /opt/vsm/gateway/requirements.txt
sudo install -d -m 0750 -o root -g vsm /etc/vsm
sudo install -m 0640 -o root -g vsm gateway/.env.example /etc/vsm/gateway.env
```

Edit `/etc/vsm/gateway.env`: set the HTTPS URL, Cloud credentials, MQTT broker
settings (`MQTT_BROKER_URL`, `MQTT_BROKER_PORT`, and optional `MQTT_USER`/
`MQTT_PASSWORD`), and `VSM_SPOOL_DIR=/var/lib/vsm`. Then install and enable the
unit:

```sh
sudo install -m 0644 gateway/vsm-gateway.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now vsm-gateway.service
sudo journalctl -u vsm-gateway.service -f
```

The current gateway collects one session and exits after upload; systemd starts
it with `--loop` to collect repeated sessions and restarts it on failure.
Manual runs remain one session unless `--loop` is supplied, for example
`python gateway.py --fake --loop --n 10`. While offline, continuous mode keeps
collecting sessions into SQLite and attempts to flush the backlog between
sessions.
