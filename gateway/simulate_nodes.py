"""Simulate multiple ESP32 sensor nodes over MQTT for Scalability demos & PDR testing.

Example (run alongside 1 physical ESP32 node for Scalability = 2/3 points):
    python gateway/simulate_nodes.py --nodes sim-node-1 sim-node-2 --interval 2
"""
import argparse
import json
import os
import random
import threading
import time

from dotenv import load_dotenv
from pathlib import Path

load_dotenv(Path(__file__).with_name(".env"))


def build_reading(node_id, seq, start_monotonic, abnormal=False):
    bus_v = round(random.uniform(4.90, 5.10), 2)
    current_ma = round(random.uniform(95.0, 145.0), 1)
    if abnormal:
        hr = random.randint(118, 132)
        spo2 = random.randint(89, 93)
        body_temp = round(random.uniform(38.1, 38.8), 2)
    else:
        hr = random.randint(65, 84)
        spo2 = random.randint(96, 99)
        body_temp = round(random.uniform(36.3, 37.0), 2)
    return {
        "node_id": node_id,
        "seq": seq,
        "hr": hr,
        "spo2": spo2,
        "body_temp": body_temp,
        "amb_temp": round(random.uniform(25.0, 29.0), 2),
        "bus_v": bus_v,
        "current_ma": current_ma,
        "power_mw": round(bus_v * current_ma, 1),
        "finger": True,
        "uptime_ms": int((time.monotonic() - start_monotonic) * 1000),
    }


def main():
    import paho.mqtt.client as mqtt

    ap = argparse.ArgumentParser(description="Simulate multiple VSM MQTT sensor nodes")
    ap.add_argument("--broker", default=os.environ.get("MQTT_BROKER_URL", "127.0.0.1"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("MQTT_BROKER_PORT", "1883")))
    ap.add_argument("--user", default=os.environ.get("MQTT_USER", ""))
    ap.add_argument("--password", default=os.environ.get("MQTT_PASSWORD", ""))
    ap.add_argument("--nodes", nargs="+", default=["sim-node-1", "sim-node-2"],
                    help="node IDs to simulate")
    ap.add_argument("--abnormal-node", default=None,
                    help="optional node ID that emits abnormal vitals for alert/AI demo")
    ap.add_argument("--interval", type=float, default=2.0, help="publish interval in seconds")
    ap.add_argument("--count", type=int, default=0, help="messages per node (0 = run forever)")
    args = ap.parse_args()

    sent_at = {}
    acked = set()
    rtts_ms = []
    lock = threading.Lock()

    def on_connect(client, userdata, flags, reason_code, properties):
        if reason_code == 0:
            for node_id in args.nodes:
                client.subscribe(f"vsm/ack/{node_id}", qos=1)
            print(f"Connected to MQTT {args.broker}:{args.port}; simulating {', '.join(args.nodes)}")
        else:
            print(f"MQTT connect failed: {reason_code}")

    def on_message(client, userdata, msg):
        try:
            data = json.loads(msg.payload.decode("utf-8", errors="ignore"))
            key = (data["node_id"], int(data["seq"]))
        except (ValueError, KeyError, TypeError):
            return
        now = time.monotonic()
        with lock:
            if key in sent_at and key not in acked:
                acked.add(key)
                rtt = (now - sent_at[key]) * 1000.0
                rtts_ms.append(rtt)
                print(f"[ack] {key[0]} seq={key[1]} rtt={rtt:.1f} ms")

    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
    client.on_connect = on_connect
    client.on_message = on_message
    if args.user:
        client.username_pw_set(args.user, args.password)
    client.connect(args.broker, args.port, keepalive=60)
    client.loop_start()

    start_mono = time.monotonic()
    seq = 0
    try:
        while args.count == 0 or seq < args.count:
            for node_id in args.nodes:
                reading = build_reading(
                    node_id,
                    seq,
                    start_mono,
                    abnormal=(node_id == args.abnormal_node),
                )
                payload = json.dumps(reading)
                with lock:
                    sent_at[(node_id, seq)] = time.monotonic()
                client.publish(f"vsm/sensor/{node_id}", payload, qos=1)
                print(f"[sent] {node_id} seq={seq} hr={reading['hr']} spo2={reading['spo2']} temp={reading['body_temp']}")
            seq += 1
            time.sleep(args.interval)
        time.sleep(1.0)  # wait briefly for final ACKs
    except KeyboardInterrupt:
        pass
    finally:
        client.loop_stop()
        client.disconnect()
        with lock:
            total = len(sent_at)
            got = len(acked)
            pdr = (got / total * 100.0) if total else 0.0
            print(f"\n--- Summary: sent={total}, acked={got}, PDR={pdr:.1f}% ---")
            if rtts_ms:
                print(
                    f"ACK RTT: mean={sum(rtts_ms)/len(rtts_ms):.1f} ms, "
                    f"min={min(rtts_ms):.1f} ms, max={max(rtts_ms):.1f} ms"
                )


if __name__ == "__main__":
    main()
