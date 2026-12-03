"""Exercise the optional BIM twin adapter against a real local MQTT 5 broker."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
from threading import Event
import time


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests" / "fixtures" / "robotics"
SCHEMA = "container.bim-twin-mqtt-status"
NAMESPACE = "bim-equipment"
CLOCK = "test-gateway-clock"
SOURCE = "fixture:door-controller"
BASE = 1_700_000_000_123_456_789
STALE_NS = 2_000_000_000
PRESSURE = "fixture/door/pressure"
CONTACT = "fixture/door/contact"
PRIVATE_PROBE = b"payload-content-that-must-not-be-printed"


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def wait_for(predicate, description, *, process=None, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        if process is not None and process.poll() is not None:
            raise AssertionError(f"Process exited with {process.returncode} while waiting for {description}")
        time.sleep(0.04)
    raise AssertionError(f"Timed out waiting for {description}")


def free_loopback_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def stop_owned_process(process):
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=4)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=4)


@contextmanager
def child(command, work, name):
    silent = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with (work / f"{name}.stdout.log").open("wb") as out, (work / f"{name}.stderr.log").open("wb") as err:
        process = subprocess.Popen([str(arg) for arg in command], cwd=work, stdout=out, stderr=err,
                                   stdin=subprocess.DEVNULL, creationflags=silent)
        try:
            yield process
        finally:
            stop_owned_process(process)


@contextmanager
def broker(executable, config, port, work, name):
    def listening():
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.25):
                return True
        except OSError:
            return False

    with child([executable, "-c", config, "-v"], work, name) as process:
        wait_for(listening, f"broker on 127.0.0.1:{port} (see {work / f'{name}.stderr.log'})", process=process)
        yield process


@contextmanager
def publisher(mqtt, port):
    connected = Event()
    reasons = []
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, protocol=mqtt.MQTTv5)

    def on_connect(client, userdata, flags, reason, properties):
        reasons.append(reason)
        connected.set()

    client.on_connect = on_connect
    client.connect("127.0.0.1", port, keepalive=5)
    client.loop_start()
    try:
        assert connected.wait(5) and not reasons[0].is_failure, reasons
        yield client
    finally:
        client.disconnect()
        client.loop_stop()


def publish(client, topic, payload, *, retain=False):
    message = client.publish(topic, payload, qos=1, retain=retain)
    message.wait_for_publish(timeout=5)
    assert message.is_published(), (topic, message.rc)


class StatusLog:
    def __init__(self, path):
        self.path = path
        self.offset = 0
        self.pending = b""
        self.rows = []

    def read(self):
        if not self.path.is_file():
            return self.rows
        with self.path.open("rb") as stream:
            stream.seek(self.offset)
            block = stream.read()
            self.offset += len(block)
        *lines, self.pending = (self.pending + block).split(b"\n")
        for line in lines:
            if line.strip():
                row = json.loads(line)
                assert row["schema"] == SCHEMA and row["version"] == 1, row
                self.rows.append(row)
        return self.rows

    def count(self, kind):
        return sum(row["kind"] == kind for row in self.read())

    def receipts(self):
        return [row for row in self.read() if row["kind"] == "receipt"]


def scaled_decimal(nanoseconds, scale):
    whole, fraction = divmod(nanoseconds, scale)
    return f"{whole}.{fraction:0{len(str(scale)) - 1}d}"


@dataclass(frozen=True)
class Reading:
    channel: str
    value: float | str | None
    observed: int
    received: int
    quality: str = "good"

    @property
    def topic(self):
        return PRESSURE if self.channel == "pressure" else CONTACT

    def mqtt_payload(self, unit=None):
        pressure = self.channel == "pressure"
        time_scale = 1_000_000 if pressure else 1_000
        return json.dumps({
            "capture": {"time": scaled_decimal(self.observed, time_scale), "received": str(self.received)},
            "measurement": {"value": self.value, "quality": self.quality,
                            "unit": unit if unit is not None else ("kPa" if pressure else "")},
        }).encode("utf-8")

    def jsonl(self):
        return {"schema": "container.bim-twin-equipment-reading", "version": 1, "clockId": CLOCK,
                "source": SOURCE, "channel": self.channel, "timestampNanoseconds": self.observed,
                "receivedTimestampNanoseconds": self.received, "quality": self.quality, "value": self.value}


def configuration(port):
    fields = {"value": "/measurement/value", "quality": "/measurement/quality", "unit": "/measurement/unit",
              "timestamp": "/capture/time", "receivedTimestamp": "/capture/received"}
    return {
        "schema": "container.bim-twin-mqtt", "version": 1,
        "broker": {"host": "127.0.0.1", "port": port, "clientId": "container-twin-loopback",
                   "keepAliveSeconds": 5, "reconnectMinSeconds": 1, "reconnectMaxSeconds": 2,
                   "cleanStart": True, "sessionExpirySeconds": 0},
        "clock": {"id": CLOCK, "receipt": "payload"},
        "topics": [{"topic": topic, "qos": 1, "source": SOURCE, "channel": channel, "unit": unit,
                    "fields": fields, "timestampUnit": clock_unit, "receivedTimestampUnit": "ns"}
                   for topic, channel, unit, clock_unit in [(PRESSURE, "pressure", "kPa", "ms"),
                                                          (CONTACT, "contact", "", "us")]],
        "limits": {"queueCapacity": 16, "maxPayloadBytes": 4096},
    }


def run_tool(tool, work, name, *arguments):
    command = [str(tool), *(str(arg) for arg in arguments)]
    result = subprocess.run(command, cwd=work, capture_output=True, timeout=30, check=False)
    (work / f"{name}.stdout.log").write_bytes(result.stdout)
    (work / f"{name}.stderr.log").write_bytes(result.stderr)
    assert result.returncode == 0, (command, result.returncode, work / f"{name}.stderr.log")
    return json.loads(result.stdout)


def receive(log, count, process):
    wait_for(lambda: len(log.receipts()) >= count, f"receipt {count} in {log.path}", process=process)
    return log.receipts()[count - 1]


def compare(model, bindings, recorded, fixture_rows, receipts, tool, work):
    direct = work / "jsonl-reference.json"
    feed = work / "jsonl-reference.jsonl"
    feed.write_text("".join(json.dumps(reading.jsonl()) + "\n" for reading in fixture_rows), encoding="utf-8")
    response = run_tool(tool, work, "direct", "ingest", model, feed, direct, NAMESPACE, CLOCK,
                        "--equipment-bindings", bindings, "--stale-after-ns", STALE_NS)
    reported = [row["receipt"] for row in receipts if row["receipt"]["disposition"] != "malformed-payload"]
    assert [row["disposition"] for row in response["receipts"]] == [
        "accepted", "accepted", "duplicate", "conflict", "accepted", "accepted", "stale-observation", "accepted", "accepted",
    ], response
    assert len(response["receipts"]) == len(reported), (response, reported)
    for expected, actual in zip(response["receipts"], reported, strict=True):
        assert {k: v for k, v in expected.items() if k != "line"} == {k: v for k, v in actual.items() if k != "line"}, (expected, actual)
    assert recorded.read_bytes() == direct.read_bytes(), "MQTT and local JSONL recordings differ"

    cursor_checks = []
    for label, when, wanted in [
        ("baseline", BASE + 200_000_000, {"pressure": (0, "good", False), "contact": ("closed", "good", False)}),
        ("outage", BASE + 4_500_000_000, {"pressure": (None, "missing", True), "contact": ("open", "bad", True)}),
        ("recovered", BASE + 5_000_000_000, {"pressure": (32.5, "good", False), "contact": ("closed", "good", False)}),
    ]:
        mqtt_view = run_tool(tool, work, f"sample-{label}-mqtt", "sample", recorded, when)
        direct_view = run_tool(tool, work, f"sample-{label}-direct", "sample", direct, when)
        assert mqtt_view == direct_view, (label, mqtt_view, direct_view)
        actual = {track["event"]["payload"]["channel"]: (track["event"]["payload"]["value"],
                  track["event"]["payload"]["quality"], track["stale"]) for track in mqtt_view["tracks"]}
        assert actual == wanted, (label, actual, wanted)
        cursor_checks.append({"label": label, "timestampNanoseconds": when, "readings": actual})

    return {"sha256": hashlib.sha256(recorded.read_bytes()).hexdigest(), "cursorChecks": cursor_checks}


def exercise(mqtt, tool, broker_exe, work):
    port = free_loopback_port()
    broker_config = work / "broker.conf"
    broker_config.write_text(f"listener {port} 127.0.0.1\nallow_anonymous true\npersistence false\n", encoding="ascii")
    config = work / "mqtt.json"
    write_json(config, configuration(port))
    model = FIXTURES / "doorway.ifc"
    bindings = FIXTURES / "doorway-equipment-bindings.json"
    output = work / "mqtt-recording.json"
    baseline = Reading("pressure", 0, BASE, BASE + 10_000_000)
    contact = Reading("contact", "closed", BASE + 100_000_010, BASE + 110_000_020)
    duplicate = Reading("pressure", 0, BASE, BASE + 120_000_000)
    conflict = Reading("pressure", 10, BASE, BASE + 130_000_000)
    bad = Reading("contact", "open", BASE + 1_500_000_000, BASE + 1_510_000_000, "bad")
    missing = Reading("pressure", None, BASE + 2_000_000_000, BASE + 2_010_000_000, "missing")
    stale = Reading("pressure", 40, BASE + 500_000_000, BASE + 5_005_000_000)
    recovery = Reading("pressure", 32.5, BASE + 5_000_000_000, BASE + 5_010_000_000)
    recovered_contact = Reading("contact", "closed", BASE + 5_000_000_000, BASE + 5_010_000_010)
    command = [sys.executable, "-Bu", ROOT / "tools" / "bim_twin_mqtt.py", "--config", config,
               "--model", model, "--bindings", bindings, "--output", output, "--tool", tool,
               "--stale-after-ns", STALE_NS, "--duration", 20, "--checkpoint-interval", "0.25"]

    with broker(broker_exe, broker_config, port, work, "broker-first") as first_broker:
        with publisher(mqtt, port) as client:
            publish(client, baseline.topic, baseline.mqtt_payload(), retain=True)
        with child(command, work, "adapter") as adapter:
            log = StatusLog(work / "adapter.stdout.log")
            wait_for(lambda: log.count("subscribed") >= 1, "first subscription", process=adapter)
            first = receive(log, 1, adapter)
            assert first["retained"] and first["qos"] == 1 and not first["duplicate"], first

            with publisher(mqtt, port) as client:
                packets = [(row.topic, row.mqtt_payload()) for row in (contact, duplicate, conflict)]
                packets += [(PRESSURE, b'{"measurement":' + PRIVATE_PROBE),
                            (PRESSURE, baseline.mqtt_payload(unit="psi"))]
                packets += [(row.topic, row.mqtt_payload()) for row in (bad, missing)]
                for count, (topic, payload) in enumerate(packets, start=2):
                    publish(client, topic, payload)
                    receive(log, count, adapter)
            wait_for(lambda: output.is_file() and len(json.loads(output.read_bytes())["events"]) == 4,
                     "an openable checkpoint before the outage", process=adapter)
            (work / "before-outage.json").write_bytes(output.read_bytes())
            initial_subscriptions = log.count("subscribed")
            stop_owned_process(first_broker)
            wait_for(lambda: log.count("disconnected") >= 1, "actual broker disconnect", process=adapter)
            assert output.read_bytes() == (work / "before-outage.json").read_bytes()

            with broker(broker_exe, broker_config, port, work, "broker-restart"):
                wait_for(lambda: log.count("connected") >= 2 and log.count("subscribed") > initial_subscriptions,
                         "resubscription after broker restart", process=adapter)
                with publisher(mqtt, port) as client:
                    for count, row in enumerate((stale, recovery, recovered_contact), start=9):
                        publish(client, row.topic, row.mqtt_payload())
                        receive(log, count, adapter)
                wait_for(lambda: output.is_file() and len(json.loads(output.read_bytes())["events"]) == 6,
                         "new recording while subscriber is running", process=adapter)
                assert adapter.poll() is None, "Recovery did not publish until the subscriber stopped"
                assert adapter.wait(timeout=26) == 0, work / "adapter.stderr.log"

    assert log.count("closed") == 1
    assert not log.pending.strip(), log.pending
    assert log.count("queue-overflow") == 0
    receipts = log.receipts()
    assert [row["receipt"]["disposition"] for row in receipts] == [
        "accepted", "accepted", "duplicate", "conflict", "malformed-payload", "malformed-payload",
        "accepted", "accepted", "stale-observation", "accepted", "accepted",
    ], receipts
    assert PRIVATE_PROBE not in (work / "adapter.stdout.log").read_bytes()
    assert PRIVATE_PROBE not in (work / "adapter.stderr.log").read_bytes()
    check = compare(model, bindings, output, [baseline, contact, duplicate, conflict, bad, missing, stale,
                                            recovery, recovered_contact], receipts, tool, work)
    write_json(work / "results.json", {"passed": True, "retained": receipts[0]["retained"],
                                      "subscriptions": log.count("subscribed"),
                                      "disconnections": log.count("disconnected"),
                                      "dispositions": [row["receipt"]["disposition"] for row in receipts], **check})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tool", required=True, type=Path, help="Built BimRoboticsTwin executable")
    parser.add_argument("--broker", default="mosquitto", help="Mosquitto executable or PATH command")
    parser.add_argument("--output", required=True, type=Path, help="Parent directory for disposable test artifacts")
    args = parser.parse_args()
    try:
        import paho.mqtt.client as mqtt
    except ImportError:
        print("SKIP MQTT broker replay requires the optional paho-mqtt 2.1 package.", file=sys.stderr)
        return 77
    broker_exe = shutil.which(args.broker)
    if broker_exe is None:
        print(f"SKIP MQTT broker replay requires Mosquitto at {args.broker}.", file=sys.stderr)
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="bim-twin-mqtt-", dir=output))
    print(f"MQTT replay evidence {work}", flush=True)
    exercise(mqtt, args.tool.resolve(strict=True), Path(broker_exe).resolve(), work)
    print("PASS real MQTT broker restart, typed receipts, and JSONL recording parity", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
