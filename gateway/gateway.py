"""Vital Sign Monitor gateway."""
import argparse
from collections import deque
from contextlib import closing
import json
import math
import os
from pathlib import Path
import random
import signal
import sqlite3
import time
from urllib.parse import urlsplit
import uuid

import requests
from dotenv import load_dotenv

try:
    from . import pi_hardware
except ImportError:
    import pi_hardware

load_dotenv(Path(__file__).with_name(".env"))

SPOOL_DIR = Path(os.environ.get(
    "VSM_SPOOL_DIR", str(Path(__file__).resolve().parent / "spool")))
QUEUE_DB = SPOOL_DIR / "gateway_queue.sqlite3"
RETRY_BASE_SECONDS = 1
RETRY_MAX_SECONDS = 300
LM35_SAMPLES = 5
LM35_MILLIVOLTS_PER_C = 10
_lm35_channel = None
_lm35_unavailable = False
_dht11_reader = None
_proximity_servo = None
DISCORD_ALERT_DEFAULT_COOLDOWN = 60
_discord_last_alert_at = {}


def queue_connection():
    SPOOL_DIR.mkdir(parents=True, exist_ok=True)
    connection = sqlite3.connect(QUEUE_DB, timeout=30)
    connection.execute("PRAGMA synchronous=FULL")
    return connection


def init_queue():
    with closing(queue_connection()) as connection, connection:
        connection.execute("""
            CREATE TABLE IF NOT EXISTS queued_sessions (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                measurements TEXT NOT NULL,
                attempts INTEGER NOT NULL DEFAULT 0,
                next_attempt_at REAL NOT NULL DEFAULT 0,
                session_id TEXT
            )
        """)
        columns = {
            row[1]
            for row in connection.execute("PRAGMA table_info(queued_sessions)").fetchall()
        }
        if "session_id" not in columns:
            connection.execute("ALTER TABLE queued_sessions ADD COLUMN session_id TEXT")


def enqueue(readings):
    session_id = uuid.uuid4().hex
    with closing(queue_connection()) as connection, connection:
        connection.execute(
            "INSERT INTO queued_sessions(measurements, session_id) VALUES(?, ?)",
            (json.dumps(readings), session_id),
        )


def oldest_queued():
    with closing(queue_connection()) as connection:
        return connection.execute(
            "SELECT id, measurements, attempts, next_attempt_at, session_id "
            "FROM queued_sessions ORDER BY id LIMIT 1"
        ).fetchone()


def remove_queued(session_id):
    with closing(queue_connection()) as connection, connection:
        connection.execute("DELETE FROM queued_sessions WHERE id=?", (session_id,))


def defer_queued(session_id, attempts):
    attempts += 1
    delay = min(RETRY_BASE_SECONDS * 2 ** min(attempts - 1, 20), RETRY_MAX_SECONDS)
    with closing(queue_connection()) as connection, connection:
        connection.execute(
            "UPDATE queued_sessions SET attempts=?, next_attempt_at=? WHERE id=?",
            (attempts, time.time() + delay, session_id),
        )
    return delay


MQTT_DEFAULT_PORT = 1883
MQTT_DEFAULT_TOPIC = "vsm/sensor/+"
MQTT_ACK_TOPIC_PREFIX = "vsm/ack"
MQTT_DEDUP_WINDOW = 256
SENSOR_READING_FIELDS = (
    "node_id",
    "seq",
    "hr",
    "spo2",
    "body_temp",
    "amb_temp",
    "bus_v",
    "current_ma",
    "power_mw",
    "finger",
    "uptime_ms",
)
_OPTIONAL_NUMERIC_FIELDS = (
    "hr",
    "spo2",
    "body_temp",
    "amb_temp",
    "bus_v",
    "current_ma",
    "power_mw",
)
_FAKE_START_MONOTONIC = time.monotonic()
_fake_seq = 0


def _is_non_negative_int(value):
    return isinstance(value, int) and not isinstance(value, bool) and value >= 0


def _is_optional_finite_number(value):
    if value is None:
        return True
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    return math.isfinite(value)


def parse_sensor_reading(raw):
    if not isinstance(raw, dict):
        raise ValueError("reading must be a JSON object")

    missing = [field for field in SENSOR_READING_FIELDS if field not in raw]
    if missing:
        raise ValueError(f"missing required fields: {', '.join(missing)}")

    node_id = raw["node_id"]
    if not isinstance(node_id, str) or not node_id.strip():
        raise ValueError("node_id must be a non-empty string")

    seq = raw["seq"]
    if not _is_non_negative_int(seq):
        raise ValueError("seq must be a non-negative integer")

    for field in _OPTIONAL_NUMERIC_FIELDS:
        if not _is_optional_finite_number(raw[field]):
            raise ValueError(f"{field} must be a finite number or null")

    finger = raw["finger"]
    if not isinstance(finger, bool):
        raise ValueError("finger must be a boolean")

    uptime_ms = raw["uptime_ms"]
    if not _is_non_negative_int(uptime_ms):
        raise ValueError("uptime_ms must be a non-negative integer")

    return {
        "node_id": node_id.strip(),
        "seq": seq,
        "hr": raw["hr"],
        "spo2": raw["spo2"],
        "body_temp": raw["body_temp"],
        "amb_temp": raw["amb_temp"],
        "bus_v": raw["bus_v"],
        "current_ma": raw["current_ma"],
        "power_mw": raw["power_mw"],
        "finger": finger,
        "uptime_ms": uptime_ms,
    }


def fake_reading(node_id="fake-node"):
    global _fake_seq
    seq = _fake_seq
    _fake_seq += 1
    bus_v = round(random.uniform(4.85, 5.15), 2)
    current_ma = round(random.uniform(80.0, 160.0), 1)
    return {
        "node_id": node_id,
        "seq": seq,
        "hr": random.randint(60, 90),
        "spo2": random.randint(95, 100),
        "body_temp": round(random.uniform(36.2, 37.2), 2),
        "amb_temp": round(random.uniform(24.0, 30.0), 2),
        "bus_v": bus_v,
        "current_ma": current_ma,
        "power_mw": round(bus_v * current_ma, 1),
        "finger": True,
        "uptime_ms": int((time.monotonic() - _FAKE_START_MONOTONIC) * 1000),
    }


def mqtt_config(broker_url=None, broker_port=None, username=None, password=None, topic=None):
    url = (broker_url or os.environ.get("MQTT_BROKER_URL", "")).strip()
    if not url:
        raise ValueError("missing mqtt broker url")
    raw_port = broker_port if broker_port is not None else os.environ.get("MQTT_BROKER_PORT", "")
    if raw_port == "" or raw_port is None:
        port = MQTT_DEFAULT_PORT
    else:
        try:
            port = int(raw_port)
        except (TypeError, ValueError) as error:
            raise ValueError(f"invalid mqtt broker port: {raw_port}") from error
    if not 1 <= port <= 65535:
        raise ValueError(f"invalid mqtt broker port: {port}")
    user = username if username is not None else os.environ.get("MQTT_USER", "")
    passwd = password if password is not None else os.environ.get("MQTT_PASSWORD", "")
    sub_topic = (topic or os.environ.get("MQTT_TOPIC", MQTT_DEFAULT_TOPIC)).strip() or MQTT_DEFAULT_TOPIC
    return url, port, user, passwd, sub_topic



def read_serial(ser):
    while True:
        line = ser.readline().decode(errors="ignore").strip()
        if line:
            try:
                return parse_sensor_reading(json.loads(line))
            except (json.JSONDecodeError, ValueError):
                continue


def read_machine_temp():
    global _lm35_channel, _lm35_unavailable
    if _lm35_unavailable:
        return None
    try:
        if _lm35_channel is None:
            import board
            import adafruit_ads1x15.ads1115 as ADS
            from adafruit_ads1x15.analog_in import AnalogIn

            if not hasattr(board, "I2C"):
                raise RuntimeError("board does not provide I2C")
            adc = ADS.ADS1115(board.I2C())
            _lm35_channel = AnalogIn(adc, ADS.P0)
        voltage = sum(_lm35_channel.voltage for _ in range(LM35_SAMPLES)) / LM35_SAMPLES
    except (ImportError, OSError, RuntimeError, NotImplementedError) as error:
        _lm35_unavailable = True
        print(f"LM35 unavailable; using None: {error}")
        return None
    return round(voltage * 1000 / LM35_MILLIVOLTS_PER_C, 1)


def read_dht11():
    global _dht11_reader
    if _dht11_reader is None:
        _dht11_reader = pi_hardware.DHT11Reader()
    return _dht11_reader.read()


def enrich_reading(reading):
    dht_temp, dht_humidity = read_dht11()
    """
    Apparently this makes the gateway not work, and I don't see it used
    for anything non-trivial, maybe it's an issue with the I2C wiring?
    - mistertfy64
    """
    # machine_temp = read_machine_temp()
    machine_temp = None
    if machine_temp is None and dht_temp is not None:
        machine_temp = dht_temp
    reading["machine_temp"] = machine_temp
    reading["dht_temp"] = dht_temp
    reading["dht_humidity"] = dht_humidity
    reading["t"] = time.time()
    return reading


def start_proximity_servo():
    global _proximity_servo
    if _proximity_servo is None:
        _proximity_servo = pi_hardware.ProximityServoController()
    return _proximity_servo.start()


def close_pi_hardware():
    global _dht11_reader, _proximity_servo
    if _proximity_servo is not None:
        _proximity_servo.stop()
        _proximity_servo = None
    if _dht11_reader is not None:
        _dht11_reader.close()
        _dht11_reader = None


def _discord_alert_cooldown():
    raw = os.environ.get("DISCORD_ALERT_COOLDOWN_SECONDS", "").strip()
    if not raw:
        return DISCORD_ALERT_DEFAULT_COOLDOWN
    try:
        value = float(raw)
    except ValueError:
        return DISCORD_ALERT_DEFAULT_COOLDOWN
    return max(0.0, value)


def evaluate_reading_alerts(reading):
    alerts = []
    severity = None

    def record(level, message):
        nonlocal severity
        alerts.append(message)
        if level == "alert" or severity is None:
            severity = level

    hr = reading.get("hr")
    if isinstance(hr, (int, float)) and not isinstance(hr, bool) and math.isfinite(hr):
        if hr < 50 or hr > 115:
            record("alert", f"Heart rate critical: {hr:.0f} bpm")
        elif hr < 60 or hr > 100:
            record("warn", f"Heart rate warning: {hr:.0f} bpm")

    spo2 = reading.get("spo2")
    if isinstance(spo2, (int, float)) and not isinstance(spo2, bool) and math.isfinite(spo2):
        if spo2 < 90:
            record("alert", f"SpO2 critical: {spo2:.0f}%")
        elif spo2 < 95:
            record("warn", f"SpO2 warning: {spo2:.0f}%")

    body_temp = reading.get("body_temp")
    if isinstance(body_temp, (int, float)) and not isinstance(body_temp, bool) and math.isfinite(body_temp):
        if body_temp < 35.0 or body_temp >= 38.5:
            record("alert", f"Body temp critical: {body_temp:.1f} C")
        elif body_temp < 36.0 or body_temp > 37.5:
            record("warn", f"Body temp warning: {body_temp:.1f} C")

    machine_temp = reading.get("machine_temp")
    if isinstance(machine_temp, (int, float)) and not isinstance(machine_temp, bool) and math.isfinite(machine_temp):
        if machine_temp > 55.0:
            record("alert", f"Machine temp critical: {machine_temp:.1f} C")
        elif machine_temp > 45.0:
            record("warn", f"Machine temp warning: {machine_temp:.1f} C")

    return severity, alerts


def _fmt_metric(value, unit, digits=0):
    if value is None or isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        return "—"
    formatted = f"{value:.{digits}f}"
    return f"{formatted}%" if unit == "%" else f"{formatted} {unit}"


def maybe_alert_discord(reading, webhook_url=None):
    url = (webhook_url if webhook_url is not None else os.environ.get("DISCORD_WEBHOOK_URL", "")).strip()
    if not url:
        return False

    parsed = urlsplit(url)
    if parsed.scheme != "https" or not parsed.hostname:
        print("Discord webhook ignored: DISCORD_WEBHOOK_URL must be an HTTPS URL")
        return False

    severity, alerts = evaluate_reading_alerts(reading)
    if not severity:
        return False

    node_id = str(reading.get("node_id") or "unknown")
    key = (node_id, severity)
    now = time.monotonic()
    cooldown = _discord_alert_cooldown()
    last_sent = _discord_last_alert_at.get(key)
    if last_sent is not None and now - last_sent < cooldown:
        return False

    is_critical = severity == "alert"
    embed = {
        "title": f"{'CRITICAL' if is_critical else 'WARNING'} Vital Sign Alert ({node_id})",
        "description": "\n".join(f"- {item}" for item in alerts),
        "color": 0xD93838 if is_critical else 0xE09B26,
        "fields": [
            {"name": "Heart Rate", "value": _fmt_metric(reading.get("hr"), "bpm", 0), "inline": True},
            {"name": "SpO2", "value": _fmt_metric(reading.get("spo2"), "%", 0), "inline": True},
            {"name": "Body Temp", "value": _fmt_metric(reading.get("body_temp"), "C", 1), "inline": True},
            {"name": "Machine Temp", "value": _fmt_metric(reading.get("machine_temp"), "C", 1), "inline": True},
        ],
        "footer": {"text": "Vital Sign Monitor Gateway · Non-clinical monitoring alert"},
    }
    try:
        response = requests.post(
            url,
            json={"embeds": [embed]},
            timeout=5,
            verify=True,
        )
        response.raise_for_status()
    except requests.exceptions.RequestException as error:
        print(f"Discord webhook alert failed: {error}")
        return False

    _discord_last_alert_at[key] = now
    return True


def maybe_alert_discord_ai(ai_decision, readings=None, webhook_url=None):
    if not isinstance(ai_decision, dict):
        return False
    action = ai_decision.get("action")
    if action not in ("alert", "monitor"):
        return False

    url = (webhook_url if webhook_url is not None else os.environ.get("DISCORD_WEBHOOK_URL", "")).strip()
    if not url:
        return False
    parsed = urlsplit(url)
    if parsed.scheme != "https" or not parsed.hostname:
        return False

    latest = readings[-1] if isinstance(readings, list) and readings else {}
    node_id = str(latest.get("node_id") or "all")
    key = (node_id, f"ai:{action}")
    now = time.monotonic()
    cooldown = _discord_alert_cooldown()
    last_sent = _discord_last_alert_at.get(key)
    if last_sent is not None and now - last_sent < cooldown:
        return False

    is_alert = action == "alert"
    source = ai_decision.get("source", "rule-based")
    embed = {
        "title": f"AI {'ALERT' if is_alert else 'MONITOR'} Decision ({node_id})",
        "description": str(ai_decision.get("summary") or "AI detected unusual vital-sign patterns."),
        "color": 0xD93838 if is_alert else 0xE09B26,
        "fields": [
            {"name": "Risk Level", "value": str(ai_decision.get("risk_label") or ai_decision.get("risk_level") or "—"), "inline": True},
            {"name": "Risk Score", "value": str(ai_decision.get("risk_score", "—")), "inline": True},
            {"name": "AI Source", "value": str(source), "inline": True},
        ],
        "footer": {"text": "Vital Sign Monitor Closed-Loop AI · Non-clinical monitoring alert"},
    }
    try:
        response = requests.post(
            url,
            json={"embeds": [embed]},
            timeout=5,
            verify=True,
        )
        response.raise_for_status()
    except requests.exceptions.RequestException as error:
        print(f"Discord AI webhook alert failed: {error}")
        return False

    _discord_last_alert_at[key] = now
    return True


def collect_session(read, n):
    readings = []
    for _ in range(n):
        reading = enrich_reading(read())
        maybe_alert_discord(reading)
        readings.append(reading)
        print("reading:", reading)
        time.sleep(1)
    return readings


def gateway_config():
    url = os.environ.get("VSM_URL")
    username = os.environ.get("VSM_USER")
    password = os.environ.get("VSM_PASS")
    missing = [
        name for name, value in (
            ("VSM_URL", url), ("VSM_USER", username), ("VSM_PASS", password)
        ) if not value
    ]
    if missing:
        raise RuntimeError(f"missing gateway settings: {', '.join(missing)}")
    parsed_url = urlsplit(url)
    if parsed_url.scheme != "https" or not parsed_url.hostname:
        raise ValueError("VSM_URL must be an HTTPS URL")
    if parsed_url.username or parsed_url.password:
        raise ValueError("do not include credentials in VSM_URL")
    return url.rstrip("/"), username, password


def upload(readings, session_id=None):
    url, username, password = gateway_config()
    response = requests.post(
        f"{url}/login",
        json={"username": username, "password": password, "client": "gateway"},
        timeout=10,
        verify=True,
    )
    response.raise_for_status()
    login = response.json()
    if not login.get("success"):
        raise RuntimeError("login failed; queued session was retained")
    body = {
        "userID": login["userID"],
        "token": login["token"],
        "measurements": readings,
    }
    if session_id:
        body["session_id"] = session_id
    response = requests.post(
        f"{url}/measurements",
        timeout=10,
        verify=True,
        json=body,
    )
    response.raise_for_status()
    try:
        return response.json()
    except ValueError:
        return {"success": True}


def flush_queue(wait_for_retry=True):
    while queued := oldest_queued():
        row_id, payload, attempts, next_attempt_at, session_id = queued
        delay = next_attempt_at - time.time()
        if delay > 0:
            if not wait_for_retry:
                return
            time.sleep(delay)
        readings = json.loads(payload)
        try:
            result = upload(readings, session_id=session_id)
        except requests.exceptions.RequestException as error:
            status = getattr(getattr(error, "response", None), "status_code", None)
            if status is not None and 400 <= status < 500 and status != 429:
                raise RuntimeError(
                    f"permanent upload failure (HTTP {status}); "
                    f"session {row_id} remains queued"
                ) from error
            delay = defer_queued(row_id, attempts)
            print(f"upload failed; retrying session {row_id} "
                  f"in {delay}s: {error}")
            if not wait_for_retry:
                return
            time.sleep(delay)
        else:
            remove_queued(row_id)
            print(f"uploaded queued session {row_id}")
            if isinstance(result, dict) and isinstance(result.get("ai_decision"), dict):
                maybe_alert_discord_ai(result["ai_decision"], readings=readings)


def run_sessions(read, n, loop=False):
    while True:
        enqueue(collect_session(read, n))
        flush_queue(wait_for_retry=not loop)
        if not loop:
            return

class MqttSessionCollector:
    def __init__(self, n, loop=False, topic=MQTT_DEFAULT_TOPIC, ack_prefix=MQTT_ACK_TOPIC_PREFIX):
        if n < 1:
            raise ValueError("n must be at least 1")
        self.n = n
        self.loop = loop
        self.topic = topic
        self.ack_prefix = ack_prefix.rstrip("/")
        self.buffer = []
        self._seen_order = {}
        self._seen_sets = {}

    def _is_duplicate(self, node_id, seq):
        seen_set = self._seen_sets.setdefault(node_id, set())
        if seq in seen_set:
            return True
        order = self._seen_order.setdefault(node_id, deque())
        order.append(seq)
        seen_set.add(seq)
        while len(order) > MQTT_DEDUP_WINDOW:
            evicted = order.popleft()
            seen_set.discard(evicted)
        return False

    def _publish_ack(self, client, node_id, seq):
        publish_fn = getattr(client, "publish", None)
        if not callable(publish_fn):
            return
        ack_topic = f"{self.ack_prefix}/{node_id}"
        ack_payload = json.dumps({"node_id": node_id, "seq": seq})
        try:
            publish_fn(ack_topic, ack_payload, qos=1)
        except TypeError:
            publish_fn(ack_topic, ack_payload)

    def on_connect(self, client, userdata, flags, reason_code, properties):
        if reason_code == 0:
            print(f"Connected to MQTT broker; subscribing to {self.topic}")
            try:
                client.subscribe(self.topic, qos=1)
            except TypeError:
                client.subscribe(self.topic)
        else:
            print(f"Failed to connect to MQTT broker, return code {reason_code}")

    def on_message(self, client, userdata, msg):
        payload = msg.payload.decode("utf-8", errors="ignore").strip()
        try:
            raw = json.loads(payload)
        except json.JSONDecodeError:
            print(f"Ignoring invalid JSON on {msg.topic}: {payload}")
            return
        try:
            reading = parse_sensor_reading(raw)
        except ValueError as error:
            print(f"Ignoring invalid sensor reading on {msg.topic} ({error}): {payload}")
            return

        node_id = reading["node_id"]
        seq = reading["seq"]
        if self._is_duplicate(node_id, seq):
            print(f"Duplicate reading from {node_id} seq={seq}; re-sending ACK")
            self._publish_ack(client, node_id, seq)
            return

        enrich_reading(reading)
        maybe_alert_discord(reading)
        self.buffer.append(reading)
        print("reading:", reading)
        self._publish_ack(client, node_id, seq)

        if len(self.buffer) >= self.n:
            batch = list(self.buffer)
            self.buffer.clear()
            enqueue(batch)
            flush_queue(wait_for_retry=not self.loop)
            if not self.loop:
                client.disconnect()


def run_mqtt(broker_url, broker_port, n, loop=False, username="", password="", topic=MQTT_DEFAULT_TOPIC):
    import paho.mqtt.client as mqtt

    collector = MqttSessionCollector(n=n, loop=loop, topic=topic)
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    client.on_connect = collector.on_connect
    client.on_message = collector.on_message
    if username:
        client.username_pw_set(username, password)
    client.connect(broker_url, broker_port, keepalive=60)
    client.loop_forever()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--fake", action="store_true")
    ap.add_argument("--loop", action="store_true",
                    help="collect sessions continuously")
    ap.add_argument("--port", help="serial device path (uses MQTT if omitted)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--n", type=int, default=10, help="readings per session")
    ap.add_argument("--mqtt-broker-url", type=str, default=None,
                    help="url of mqtt broker, supersedes environment variable if specified")
    ap.add_argument("--mqtt-broker-port", type=int, default=None,
                    help="port of mqtt broker, supersedes environment variable if specified")
    ap.add_argument("--mqtt-user", type=str, default=None,
                    help="mqtt username, supersedes environment variable if specified")
    ap.add_argument("--mqtt-password", type=str, default=None,
                    help="mqtt password, supersedes environment variable if specified")
    ap.add_argument("--mqtt-topic", type=str, default=None,
                    help="mqtt topic filter to subscribe to (default: vsm/sensor/+)")
    ap.add_argument("--no-proximity-servo", action="store_true",
                    help="disable HC-SR04 + servo proximity controller")
    args = ap.parse_args()

    def _handle_sigterm(signum, frame):
        raise SystemExit(0)

    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, _handle_sigterm)

    init_queue()
    flush_queue(wait_for_retry=False)
    if not args.no_proximity_servo:
        start_proximity_servo()
    try:
        if args.fake:
            run_sessions(fake_reading, args.n, loop=args.loop)
        elif args.port:
            import serial

            with serial.Serial(args.port, args.baud, timeout=2) as ser:
                run_sessions(lambda: read_serial(ser), args.n, loop=args.loop)
        else:
            broker_url, broker_port, mqtt_user, mqtt_password, mqtt_topic = mqtt_config(
                broker_url=args.mqtt_broker_url,
                broker_port=args.mqtt_broker_port,
                username=args.mqtt_user,
                password=args.mqtt_password,
                topic=args.mqtt_topic,
            )
            run_mqtt(
                broker_url,
                broker_port,
                args.n,
                loop=args.loop,
                username=mqtt_user,
                password=mqtt_password,
                topic=mqtt_topic,
            )
    except KeyboardInterrupt:
        pass
    finally:
        close_pi_hardware()

