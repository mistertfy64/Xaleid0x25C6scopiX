import json
from types import SimpleNamespace

import pytest

from gateway import gateway as gateway_module
from gateway import pi_hardware


# ทดสอบโหมดปกติ (single session): เก็บ 1 รอบ, เข้าคิว และรอ flush แบบ blocking
def test_default_mode_runs_one_session_and_waits_for_upload(monkeypatch):
    events = []
    monkeypatch.setattr(
        gateway_module, "collect_session", lambda *_: events.append("collect") or []
    )
    monkeypatch.setattr(gateway_module, "enqueue", lambda *_: events.append("enqueue"))
    monkeypatch.setattr(
        gateway_module,
        "flush_queue",
        lambda wait_for_retry: events.append(("flush", wait_for_retry)),
    )

    gateway_module.run_sessions(lambda: {}, 10)

    assert events == ["collect", "enqueue", ("flush", True)]


# ทดสอบโหมด --loop: วนเก็บข้อมูลต่อเนื่องและ flush แบบ non-blocking จนกว่าจะหยุด
def test_loop_mode_keeps_collecting_and_flushes_without_blocking(monkeypatch):
    events = []

    class StopLoop(Exception):
        pass

    # จำลองการเก็บข้อมูลแล้วโยน StopLoop ในรอบที่ 3 เพื่อตัดลูปทดสอบ
    def collect(*_):
        events.append("collect")
        if events.count("collect") == 3:
            raise StopLoop
        return []

    monkeypatch.setattr(gateway_module, "collect_session", collect)
    monkeypatch.setattr(gateway_module, "enqueue", lambda *_: events.append("enqueue"))
    monkeypatch.setattr(
        gateway_module,
        "flush_queue",
        lambda wait_for_retry: events.append(("flush", wait_for_retry)),
    )

    with pytest.raises(StopLoop):
        gateway_module.run_sessions(lambda: {}, 10, loop=True)

    assert events == [
        "collect", "enqueue", ("flush", False),
        "collect", "enqueue", ("flush", False),
        "collect",
    ]


# ทดสอบการอ่านค่า config ของ MQTT จาก environment variables และการ override ด้วยพารามิเตอร์
def test_mqtt_config_reads_env_and_allows_cli_overrides(monkeypatch):
    monkeypatch.setenv("MQTT_BROKER_URL", "192.168.1.50")
    monkeypatch.setenv("MQTT_BROKER_PORT", "1884")
    monkeypatch.setenv("MQTT_USER", "gateway")
    monkeypatch.setenv("MQTT_PASSWORD", "secret")
    monkeypatch.delenv("MQTT_TOPIC", raising=False)

    assert gateway_module.mqtt_config() == (
        "192.168.1.50", 1884, "gateway", "secret", "vsm/sensor/+"
    )
    assert gateway_module.mqtt_config(
        broker_url="127.0.0.1", broker_port=8883, topic="vsm/sensor/node-1"
    ) == ("127.0.0.1", 8883, "gateway", "secret", "vsm/sensor/node-1")


# ทดสอบค่า default ของ port MQTT และกรณี validation เมื่อ URL หายหรือ port ไม่ถูกต้อง
def test_mqtt_config_defaults_port_and_validates(monkeypatch):
    monkeypatch.delenv("MQTT_BROKER_URL", raising=False)
    monkeypatch.delenv("MQTT_BROKER_PORT", raising=False)
    monkeypatch.delenv("MQTT_USER", raising=False)
    monkeypatch.delenv("MQTT_PASSWORD", raising=False)
    monkeypatch.delenv("MQTT_TOPIC", raising=False)

    with pytest.raises(ValueError, match="missing mqtt broker url"):
        gateway_module.mqtt_config()

    assert gateway_module.mqtt_config(broker_url="127.0.0.1") == (
        "127.0.0.1", 1883, "", "", "vsm/sensor/+"
    )

    with pytest.raises(ValueError, match="invalid mqtt broker port"):
        gateway_module.mqtt_config(broker_url="127.0.0.1", broker_port=70000)


# สร้าง payload ตัวอย่างของ sensor node พร้อมรองรับการ override ค่าบางฟิลด์
def _sensor_payload(**overrides):
    payload = {
        "node_id": "node-1",
        "seq": 1,
        "hr": 72,
        "spo2": 98,
        "body_temp": 36.45,
        "amb_temp": 28.10,
        "bus_v": 5.01,
        "current_ma": 123.4,
        "power_mw": 618.2,
        "finger": True,
        "uptime_ms": 123456,
    }
    payload.update(overrides)
    return payload


# ทดสอบการ parse payload ของเซ็นเซอร์ทั้งแบบมีค่าครบและแบบฟิลด์ที่ nullable เป็น None/false
def test_parse_sensor_reading_accepts_full_and_nullable_sensor_fields():
    full = _sensor_payload()
    assert gateway_module.parse_sensor_reading(full) == full

    nullable = _sensor_payload(
        seq=2,
        hr=None,
        spo2=None,
        body_temp=None,
        amb_temp=None,
        bus_v=None,
        current_ma=None,
        power_mw=None,
        finger=False,
        uptime_ms=125456,
    )
    assert gateway_module.parse_sensor_reading(nullable) == nullable


# ทดสอบการปฏิเสธ payload ที่ขาดฟิลด์ ชนิดข้อมูลผิด หรือเป็น NaN/Inf
@pytest.mark.parametrize(
    "mutator, match",
    [
        (lambda p: p.pop("power_mw"), "missing required fields"),
        (lambda p: p.update(node_id="  "), "node_id"),
        (lambda p: p.update(seq=-1), "seq"),
        (lambda p: p.update(seq=True), "seq"),
        (lambda p: p.update(hr="72"), "hr"),
        (lambda p: p.update(spo2=False), "spo2"),
        (lambda p: p.update(body_temp=float("nan")), "body_temp"),
        (lambda p: p.update(amb_temp=float("inf")), "amb_temp"),
        (lambda p: p.update(bus_v="5.01"), "bus_v"),
        (lambda p: p.update(current_ma=[]), "current_ma"),
        (lambda p: p.update(power_mw={}), "power_mw"),
        (lambda p: p.update(finger="true"), "finger"),
        (lambda p: p.update(uptime_ms=-5), "uptime_ms"),
    ],
)
def test_parse_sensor_reading_rejects_invalid_payloads(mutator, match):
    payload = _sensor_payload()
    mutator(payload)
    with pytest.raises(ValueError, match=match):
        gateway_module.parse_sensor_reading(payload)


# ทดสอบว่าข้อมูลจำลอง (--fake) มีรูปแบบตรงตาม schema และ seq เพิ่มทีละ 1
def test_fake_reading_matches_sensor_payload_format():
    first = gateway_module.fake_reading()
    second = gateway_module.fake_reading()

    assert gateway_module.parse_sensor_reading(first) == first
    assert gateway_module.parse_sensor_reading(second) == second
    assert second["seq"] == first["seq"] + 1


# ทดสอบ MqttSessionCollector ในโหมด single session: รวม batch ตาม n, เติมข้อมูลเสริม, flush แล้ว disconnect
def test_mqtt_collector_batches_enriches_and_disconnects_in_single_session(monkeypatch):
    enqueued = []
    flushes = []
    subscribed = []
    disconnected = []

    monkeypatch.setattr(gateway_module, "read_machine_temp", lambda: 31.5)
    monkeypatch.setattr(gateway_module, "read_dht11", lambda: (28.0, 62.0))
    monkeypatch.setattr(gateway_module.time, "time", lambda: 1700000000.0)
    monkeypatch.setattr(gateway_module, "enqueue", lambda batch: enqueued.append(batch))
    monkeypatch.setattr(
        gateway_module, "flush_queue", lambda wait_for_retry: flushes.append(wait_for_retry)
    )

    fake_client = SimpleNamespace(
        subscribe=lambda topic: subscribed.append(topic),
        disconnect=lambda: disconnected.append(True),
    )
    collector = gateway_module.MqttSessionCollector(n=2, loop=False)
    collector.on_connect(fake_client, None, None, 0, None)
    assert subscribed == ["vsm/sensor/+"]

    # Helper ส่งข้อความจำลองเข้า on_message ของ collector
    def send(payload, topic="vsm/sensor/node-1"):
        msg = SimpleNamespace(topic=topic, payload=payload.encode("utf-8"))
        collector.on_message(fake_client, None, msg)

    # Invalid or incomplete payloads are ignored without affecting the buffer
    send("not-json")
    send("[1, 2, 3]")
    send(json.dumps({"node_id": "node-1", "seq": 1, "hr": 72}))
    assert enqueued == []

    first_payload = _sensor_payload(seq=1, hr=72, spo2=98, body_temp=36.5)
    send(json.dumps(first_payload))
    assert enqueued == []
    assert disconnected == []

    second_payload = _sensor_payload(
        seq=2,
        hr=None,
        spo2=None,
        body_temp=36.6,
        amb_temp=27.9,
        bus_v=None,
        current_ma=None,
        power_mw=None,
        finger=False,
        uptime_ms=125456,
    )
    send(json.dumps(second_payload))
    assert len(enqueued) == 1
    assert enqueued[0] == [
        {
            **first_payload,
            "machine_temp": 31.5,
            "dht_temp": 28.0,
            "dht_humidity": 62.0,
            "t": 1700000000.0,
        },
        {
            **second_payload,
            "machine_temp": 31.5,
            "dht_temp": 28.0,
            "dht_humidity": 62.0,
            "t": 1700000000.0,
        },
    ]
    assert flushes == [True]
    assert disconnected == [True]


# ทดสอบ MqttSessionCollector ในโหมด loop: flush แบบ non-blocking หลายชุดโดยไม่ตัดการเชื่อมต่อ MQTT
def test_mqtt_collector_loop_mode_flushes_non_blocking_without_disconnect(monkeypatch):
    enqueued = []
    flushes = []
    disconnected = []

    monkeypatch.setattr(gateway_module, "read_machine_temp", lambda: None)
    monkeypatch.setattr(gateway_module, "read_dht11", lambda: (None, None))
    monkeypatch.setattr(gateway_module.time, "time", lambda: 1700000001.0)
    monkeypatch.setattr(gateway_module, "enqueue", lambda batch: enqueued.append(batch))
    monkeypatch.setattr(
        gateway_module, "flush_queue", lambda wait_for_retry: flushes.append(wait_for_retry)
    )

    fake_client = SimpleNamespace(disconnect=lambda: disconnected.append(True))
    collector = gateway_module.MqttSessionCollector(n=2, loop=True)

    for seq in range(4):
        msg = SimpleNamespace(
            topic="vsm/sensor/node-1",
            payload=json.dumps(_sensor_payload(seq=seq, hr=70)).encode("utf-8"),
        )
        collector.on_message(fake_client, None, msg)

    assert len(enqueued) == 2
    assert flushes == [False, False]
    assert disconnected == []


# ทดสอบคิว SQLite ว่าเก็บ session_id เดิมไว้ใช้ซ้ำทุกครั้งที่อัปโหลดล้มเหลวแล้วลองใหม่
def test_queued_session_preserves_session_id_across_retries(tmp_path, monkeypatch):
    monkeypatch.setattr(gateway_module, "SPOOL_DIR", tmp_path)
    monkeypatch.setattr(gateway_module, "QUEUE_DB", tmp_path / "queue.sqlite3")
    gateway_module.init_queue()

    gateway_module.enqueue([{"hr": 75, "spo2": 99}])
    row_id, payload, attempts, next_attempt_at, session_id = gateway_module.oldest_queued()
    assert row_id == 1
    assert json.loads(payload) == [{"hr": 75, "spo2": 99}]
    assert attempts == 0
    assert session_id

    seen_session_ids = []

    # จำลองการอัปโหลดที่ล้มเหลวในครั้งแรกแล้วสำเร็จในครั้งถัดไป พร้อมเก็บ session_id ที่ได้รับ
    def flaky_upload(readings, session_id=None):
        seen_session_ids.append(session_id)
        if len(seen_session_ids) == 1:
            raise gateway_module.requests.exceptions.ConnectionError("offline")

    monkeypatch.setattr(gateway_module, "upload", flaky_upload)
    gateway_module.flush_queue(wait_for_retry=False)
    deferred = gateway_module.oldest_queued()
    assert deferred is not None

    # Allow immediate retry on next flush
    monkeypatch.setattr(gateway_module.time, "time", lambda: deferred[3] + 10)
    gateway_module.flush_queue(wait_for_retry=False)
    assert gateway_module.oldest_queued() is None
    assert len(seen_session_ids) == 2
    assert seen_session_ids[0] == seen_session_ids[1] == session_id


# ทดสอบการเติมข้อมูลเสริมเมื่อไม่มี LM35 จะ fallback ไปใช้อุณหภูมิจาก DHT11 แทน
def test_enrich_reading_falls_back_to_dht11_temp_when_lm35_unavailable(monkeypatch):
    monkeypatch.setattr(gateway_module, "read_machine_temp", lambda: None)
    monkeypatch.setattr(gateway_module, "read_dht11", lambda: (29.0, 64.0))
    monkeypatch.setattr(gateway_module.time, "time", lambda: 1700000123.0)

    reading = gateway_module.enrich_reading(_sensor_payload())

    assert reading["machine_temp"] == 29.0
    assert reading["dht_temp"] == 29.0
    assert reading["dht_humidity"] == 64.0
    assert reading["t"] == 1700000123.0
    assert "distance_cm" not in reading
    assert "servo_angle" not in reading


# ทดสอบ DHT11Reader: retry เมื่ออ่านพลาด, rate-limit, stale cache และหมดอายุ cache
def test_dht11_reader_retries_rate_limits_and_handles_stale_cache():
    now = [100.0]

    # อุปกรณ์ DHT11 จำลองที่อ่านพลาดครั้งแรกหรือเมื่อเปิด fail และรองรับ exit()
    class FakeDHT:
        def __init__(self):
            self.calls = 0
            self.fail = False
            self.exited = False

        # จำลองการอ่านค่าอุณหภูมิจากเซ็นเซอร์
        @property
        def temperature(self):
            self.calls += 1
            if self.fail or self.calls == 1:
                raise RuntimeError("checksum error")
            return 27.4

        # จำลองการอ่านค่าความชื้นสัมพัทธ์
        @property
        def humidity(self):
            return 58.2

        # บันทึกว่าถูกเรียกปิดการทำงานของอุปกรณ์แล้ว
        def exit(self):
            self.exited = True

    fake_dht = FakeDHT()
    reader = pi_hardware.DHT11Reader(
        device=fake_dht,
        min_interval_seconds=2.0,
        max_stale_seconds=10.0,
        retries=3,
        retry_delay_seconds=0.0,
        clock=lambda: now[0],
        sleep=lambda _: None,
    )

    # First attempt fails transiently, second succeeds
    assert reader.read() == (27.4, 58.2)
    assert fake_dht.calls == 2

    # Within 2s rate-limit window, cached value is returned without re-reading hardware
    now[0] = 101.0
    assert reader.read() == (27.4, 58.2)
    assert fake_dht.calls == 2

    # After 2s if sensor fails temporarily, returns cached value within stale window
    fake_dht.fail = True
    now[0] = 105.0
    assert reader.read() == (27.4, 58.2)

    # Once past max_stale_seconds, returns (None, None)
    now[0] = 115.0
    assert reader.read() == (None, None)

    reader.close()
    assert fake_dht.exited is True


# ทดสอบ ProximityServoController: กางที่ <= 20 cm, ค้างไว้ 3 วินาทีหลังวัตถุออก, รีเซ็ตเวลาเมื่อกลับเข้ามา และพับเก็บ/detach
def test_proximity_servo_opens_at_20cm_holds_3s_and_returns_to_0():
    angles = []
    detached = []
    controller = pi_hardware.ProximityServoController(
        idle_angle=0.0,
        active_angle=90.0,
        hold_seconds=3.0,
        settle_seconds=0.4,
        detach_on_idle=True,
        read_distance_cm=lambda: 50.0,
        set_angle=angles.append,
        detach_servo=lambda: detached.append(True),
    )

    assert controller.threshold_cm == 20.0

    # Idle when distance > 20 cm or invalid
    assert controller.step(25.0, now=0.0) == 0.0
    assert controller.step(None, now=0.5) == 0.0
    assert controller.step(0.0, now=0.6) == 0.0
    assert angles == []

    # Object detected at exactly 20.0 cm -> move 0 -> 90 deg
    assert controller.step(20.0, now=1.0) == 90.0
    assert angles == [90.0]

    # Staying within 20 cm does not re-command servo
    assert controller.step(12.5, now=1.5) == 90.0
    assert angles == [90.0]

    # Object leaves (> 20 cm): must hold at 90 deg for 3.0 s before closing
    assert controller.step(40.0, now=2.5) == 90.0
    assert controller.step(40.0, now=4.4) == 90.0
    assert angles == [90.0]

    # Object briefly returns within 20 cm before 3.0 s elapses -> hold timer resets
    assert controller.step(18.0, now=4.45) == 90.0
    assert controller.step(40.0, now=6.0) == 90.0
    assert angles == [90.0]

    # 3.0 s after last detection (4.45 + 3.0 = 7.45) -> return to 0 deg
    assert controller.step(40.0, now=7.45) == 0.0
    assert angles == [90.0, 0.0]
    assert detached == []

    # After settle_seconds (0.4 s), servo detaches to avoid jitter
    assert controller.step(40.0, now=7.9) == 0.0
    assert detached == [True]


# ทดสอบการประเมินระดับความรุนแรงของการแจ้งเตือน (None, warn, alert) จากค่า reading
def test_evaluate_reading_alerts_levels():
    assert gateway_module.evaluate_reading_alerts(
        {"hr": 72, "spo2": 98, "body_temp": 36.6, "machine_temp": 32.0}
    ) == (None, [])

    severity, alerts = gateway_module.evaluate_reading_alerts(
        {"hr": 105, "spo2": 94, "body_temp": 36.8, "machine_temp": 35.0}
    )
    assert severity == "warn"
    assert len(alerts) == 2

    severity, alerts = gateway_module.evaluate_reading_alerts(
        {"hr": 128, "spo2": 88, "body_temp": 38.8, "machine_temp": 58.0}
    )
    assert severity == "alert"
    assert len(alerts) == 4


# ทดสอบการส่งแจ้งเตือนไป Discord: ส่งตามระดับ, เคารพ cooldown, ยกระดับทันที และไม่ล้มเมื่อ network error
def test_maybe_alert_discord_sends_respects_cooldown_and_handles_errors(monkeypatch):
    gateway_module._discord_last_alert_at.clear()
    monkeypatch.setenv("DISCORD_WEBHOOK_URL", "https://discord.com/api/webhooks/123/abc")
    monkeypatch.setenv("DISCORD_ALERT_COOLDOWN_SECONDS", "60")

    now = [1000.0]
    monkeypatch.setattr(gateway_module.time, "monotonic", lambda: now[0])

    posted = []

    # Response จำลองที่ผ่านการตรวจสอบสถานะ HTTP
    class FakeResponse:
        # จำลองว่า HTTP response ปกติไม่เกิด error
        def raise_for_status(self):
            return None

    # บันทึกพารามิเตอร์ที่ส่งไปยัง requests.post และคืนค่า FakeResponse
    def fake_post(url, json=None, timeout=None, verify=None):
        posted.append((url, json, timeout, verify))
        return FakeResponse()

    monkeypatch.setattr(gateway_module.requests, "post", fake_post)

    # Normal reading -> no alert
    assert gateway_module.maybe_alert_discord(
        {"node_id": "node-1", "hr": 72, "spo2": 98, "body_temp": 36.6, "machine_temp": 30.0}
    ) is False
    assert posted == []

    # Warning reading -> sends embed
    warn_reading = {"node_id": "node-1", "hr": 106, "spo2": 94, "body_temp": 36.7, "machine_temp": 31.0}
    assert gateway_module.maybe_alert_discord(warn_reading) is True
    assert len(posted) == 1
    assert posted[0][0] == "https://discord.com/api/webhooks/123/abc"
    assert posted[0][3] is True
    embed = posted[0][1]["embeds"][0]
    assert "WARNING" in embed["title"]
    assert "node-1" in embed["title"]

    # Repeated warning within cooldown -> suppressed
    now[0] = 1020.0
    assert gateway_module.maybe_alert_discord(warn_reading) is False
    assert len(posted) == 1

    # Escalation to critical -> sends immediately despite warning cooldown
    crit_reading = {"node_id": "node-1", "hr": 130, "spo2": 88, "body_temp": 39.0, "machine_temp": 31.0}
    assert gateway_module.maybe_alert_discord(crit_reading) is True
    assert len(posted) == 2
    assert "CRITICAL" in posted[1][1]["embeds"][0]["title"]

    # After cooldown expires -> warning can send again
    now[0] = 1065.0
    assert gateway_module.maybe_alert_discord(warn_reading) is True
    assert len(posted) == 3

    # Network failure does not raise
    def failing_post(*args, **kwargs):
        raise gateway_module.requests.exceptions.ConnectionError("discord down")

    monkeypatch.setattr(gateway_module.requests, "post", failing_post)
    now[0] = 1200.0
    assert gateway_module.maybe_alert_discord(crit_reading) is False


# ทดสอบว่า Discord alert จะไม่ทำงานหากไม่ได้ตั้ง webhook URL หรือใช้โปรโตคอลที่ไม่ใช่ HTTPS
def test_maybe_alert_discord_disabled_when_env_missing_or_http(monkeypatch):
    gateway_module._discord_last_alert_at.clear()
    crit_reading = {"node_id": "node-1", "hr": 130, "spo2": 88, "body_temp": 39.0, "machine_temp": 31.0}

    monkeypatch.delenv("DISCORD_WEBHOOK_URL", raising=False)
    assert gateway_module.maybe_alert_discord(crit_reading) is False

    monkeypatch.setenv("DISCORD_WEBHOOK_URL", "http://discord.com/api/webhooks/123/abc")
    assert gateway_module.maybe_alert_discord(crit_reading) is False


# ทดสอบการส่ง MQTT ACK (QoS 1), กรองข้อมูลซ้ำจาก node เดิมแต่ส่ง ACK ซ้ำให้ และรวมข้อมูลข้าม node ได้
def test_mqtt_collector_publishes_ack_and_deduplicates_retries(monkeypatch):
    enqueued = []
    published = []
    subscribed = []

    monkeypatch.setattr(gateway_module, "read_machine_temp", lambda: 30.0)
    monkeypatch.setattr(gateway_module, "read_dht11", lambda: (None, None))
    monkeypatch.setattr(gateway_module.time, "time", lambda: 1700000000.0)
    monkeypatch.setattr(gateway_module, "enqueue", lambda batch: enqueued.append(batch))
    monkeypatch.setattr(gateway_module, "flush_queue", lambda wait_for_retry: None)

    fake_client = SimpleNamespace(
        subscribe=lambda topic, qos=0: subscribed.append((topic, qos)),
        publish=lambda topic, payload, qos=0: published.append((topic, json.loads(payload), qos)),
        disconnect=lambda: None,
    )
    collector = gateway_module.MqttSessionCollector(n=2, loop=True)
    collector.on_connect(fake_client, None, None, 0, None)
    assert subscribed == [("vsm/sensor/+", 1)]

    # Helper จำลองการรับข้อความ MQTT จาก payload dict ตาม node_id
    def send(payload):
        msg = SimpleNamespace(topic=f"vsm/sensor/{payload['node_id']}", payload=json.dumps(payload).encode("utf-8"))
        collector.on_message(fake_client, None, msg)

    # First reading from node-1 (seq=5) -> accepted + ACK sent
    send(_sensor_payload(node_id="node-1", seq=5, hr=72))
    assert len(enqueued) == 0
    assert published == [("vsm/ack/node-1", {"node_id": "node-1", "seq": 5}, 1)]

    # Retried duplicate from node-1 (seq=5) -> NOT buffered again, but ACK re-sent
    send(_sensor_payload(node_id="node-1", seq=5, hr=72))
    assert len(enqueued) == 0
    assert len(published) == 2
    assert published[1] == ("vsm/ack/node-1", {"node_id": "node-1", "seq": 5}, 1)

    # Same seq=5 from a DIFFERENT node (node-2) -> accepted + completes batch of 2
    send(_sensor_payload(node_id="node-2", seq=5, hr=75))
    assert len(enqueued) == 1
    assert [r["node_id"] for r in enqueued[0]] == ["node-1", "node-2"]
    assert published[2] == ("vsm/ack/node-2", {"node_id": "node-2", "seq": 5}, 1)


# ทดสอบเมื่อ flush_queue อัปโหลดสำเร็จและ cloud ตอบกลับ ai_decision ระดับ high จะส่ง AI alert ไป Discord
def test_flush_queue_triggers_closed_loop_ai_discord_alert(tmp_path, monkeypatch):
    monkeypatch.setattr(gateway_module, "SPOOL_DIR", tmp_path)
    monkeypatch.setattr(gateway_module, "QUEUE_DB", tmp_path / "queue.sqlite3")
    gateway_module._discord_last_alert_at.clear()
    gateway_module.init_queue()

    monkeypatch.setenv("DISCORD_WEBHOOK_URL", "https://discord.com/api/webhooks/123/ai")
    gateway_module.enqueue([{"node_id": "node-1", "hr": 130, "spo2": 89, "body_temp": 38.9}])

    monkeypatch.setattr(
        gateway_module,
        "upload",
        lambda readings, session_id=None: {
            "success": True,
            "ai_decision": {
                "source": "gemini",
                "action": "alert",
                "risk_level": "high",
                "risk_score": 8,
                "risk_label": "ความเสี่ยงสูง",
                "summary": "Gemini AI detected high risk",
            },
        },
    )

    posted = []

    # Response จำลองสำหรับคำขอส่ง webhook ของ AI alert
    class FakeResp:
        # จำลองว่า HTTP response ปกติไม่เกิด error
        def raise_for_status(self):
            return None

    monkeypatch.setattr(
        gateway_module.requests,
        "post",
        lambda url, json=None, timeout=None, verify=None: posted.append((url, json)) or FakeResp(),
    )

    gateway_module.flush_queue(wait_for_retry=False)
    assert gateway_module.oldest_queued() is None
    assert len(posted) == 1
    assert posted[0][0] == "https://discord.com/api/webhooks/123/ai"
    embed = posted[0][1]["embeds"][0]
    assert "AI ALERT" in embed["title"]
    assert "Gemini AI detected high risk" in embed["description"]
