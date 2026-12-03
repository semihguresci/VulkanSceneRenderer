"""Replay a read-only OPC UA doorway fixture through the BIM twin CLI."""

from __future__ import annotations

import argparse
import asyncio
from contextlib import asynccontextmanager, contextmanager
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests" / "fixtures" / "robotics"
STATUS_SCHEMA = "container.bim-twin-opcua-status"
NAMESPACE_URI = "urn:container:fixtures:doorway"
NAMESPACE = "bim-equipment"
CLOCK = "unix-epoch"
SOURCE = "fixture:door-controller"
BASE = 1_700_000_000_123_456_000
STALE_NS = 2_000_000_000


@dataclass(frozen=True)
class Reading:
    channel: str
    value: float | str | None
    observed: int
    received: int
    quality: str = "good"

    def jsonl(self):
        return {
            "schema": "container.bim-twin-equipment-reading", "version": 1, "clockId": CLOCK,
            "source": SOURCE, "channel": self.channel, "timestampNanoseconds": self.observed,
            "receivedTimestampNanoseconds": self.received, "quality": self.quality, "value": self.value,
        }


def reading(channel, value, offset, quality="good"):
    observed = BASE + offset
    return Reading(channel, value, observed, observed + 10_000_000, quality)


def utc_date(nanoseconds):
    return datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(microseconds=nanoseconds // 1000)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def free_loopback_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


async def wait_for(predicate, description, *, process=None, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        if process is not None and process.poll() is not None:
            raise AssertionError(f"Adapter exited with {process.returncode} while waiting for {description}")
        await asyncio.sleep(0.04)
    raise AssertionError(f"Timed out waiting for {description}")


@contextmanager
def child(command, work):
    silent = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    with (work / "adapter.stdout.log").open("wb") as out, (work / "adapter.stderr.log").open("wb") as err:
        process = subprocess.Popen([str(arg) for arg in command], cwd=work, stdout=out, stderr=err,
                                   stdin=subprocess.DEVNULL, creationflags=silent)
        try:
            yield process
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=4)


class StatusLog:
    def __init__(self, path):
        self.path = path

    def read(self, kind):
        # The adapter flushes a line at a time. Ignore an in-progress write.
        completed, _, _ = self.path.read_bytes().rpartition(b"\n")
        rows = [json.loads(line) for line in completed.splitlines()]
        assert all(row["schema"] == STATUS_SCHEMA and row["version"] == 1 for row in rows), rows
        return [row for row in rows if row["kind"] == kind]

    async def expect(self, kind, count, process):
        def find():
            rows = self.read(kind)
            return rows[count - 1] if len(rows) >= count else None

        return await wait_for(find, f"{kind} {count} in {self.path}", process=process)


@asynccontextmanager
async def doorway_server(server_class, ua, endpoint, initial, *, restart=False):
    server = server_class()
    await server.init()
    server.set_endpoint(endpoint)
    server.set_security_policy([ua.SecurityPolicyType.NoSecurity])
    server.set_identity_tokens([ua.AnonymousIdentityToken])
    server.set_force_server_timestamp(False)
    if restart:
        await server.register_namespace("urn:container:fixtures:inserted-on-restart")
    index = await server.register_namespace(NAMESPACE_URI)
    objects = server.nodes.objects
    nodes = {
        "pressure": await objects.add_variable(ua.NodeId(42, index), "Pressure", 0.0, ua.VariantType.Double),
        "contact": await objects.add_variable(ua.NodeId("DoorContact", index), "Contact", False, ua.VariantType.Boolean),
    }

    async def publish(row, *, wire_value=None, status=ua.StatusCodes.Good):
        node = nodes[row.channel]
        variant_type = ua.VariantType.Double if row.channel == "pressure" else ua.VariantType.Boolean
        if wire_value is None and row.value is not None:
            wire_value = row.value if row.channel == "pressure" else row.value == "open"
        variant = ua.Variant(wire_value, variant_type) if wire_value is not None else ua.Variant(None)
        value = ua.DataValue(variant, ua.StatusCode(status), utc_date(row.observed), utc_date(row.received))
        # Generate values inside the server. No OPC UA Write request is used.
        await server.write_attribute_value(node.nodeid, value)
        actual = await node.read_data_value(raise_on_bad_status=False)
        assert actual == value, (row, value, actual)

    for row in initial:
        await publish(row)
    for node in nodes.values():
        assert await node.get_access_level() == {ua.AccessLevel.CurrentRead}
        assert await node.get_user_access_level() == {ua.AccessLevel.CurrentRead}
    async with server:
        yield index, publish


def configuration(endpoint):
    return {
        "schema": "container.bim-twin-opcua", "version": 1,
        "endpoint": {"url": endpoint, "timeoutSeconds": 1, "reconnectMinSeconds": 1, "reconnectMaxSeconds": 1},
        "clock": {"observation": "source", "receipt": "server"},
        "subscription": {"publishingIntervalMs": 50, "queueCapacity": 16},
        "nodes": [
            {"namespaceUri": NAMESPACE_URI, "identifierType": "numeric", "identifier": 42,
             "source": SOURCE, "channel": "pressure", "unit": "kPa", "samplingIntervalMs": 50, "monitorQueueSize": 4},
            {"namespaceUri": NAMESPACE_URI, "identifierType": "string", "identifier": "DoorContact",
             "source": SOURCE, "channel": "contact", "unit": "", "samplingIntervalMs": 50, "monitorQueueSize": 4,
             "trueValue": "open", "falseValue": "closed"},
        ],
    }


def snapshot(path, expected_count):
    if path.is_file():
        contents = path.read_bytes()
        if len(json.loads(contents)["events"]) == expected_count:
            return contents
    return None


def run_tool(tool, work, name, *arguments):
    command = [str(tool), *(str(arg) for arg in arguments)]
    result = subprocess.run(command, cwd=work, capture_output=True, timeout=30, check=False)
    (work / f"{name}.stdout.log").write_bytes(result.stdout)
    (work / f"{name}.stderr.log").write_bytes(result.stderr)
    assert result.returncode == 0, (command, result.returncode, work / f"{name}.stderr.log")
    return json.loads(result.stdout)


def compare(model, bindings, recorded, fixture, receipts, tool, work):
    direct = work / "jsonl-reference.json"
    feed = work / "jsonl-reference.jsonl"
    feed.write_text("".join(json.dumps(row.jsonl()) + "\n" for row in fixture), encoding="utf-8")
    response = run_tool(tool, work, "direct", "ingest", model, feed, direct, NAMESPACE, CLOCK,
                        "--equipment-bindings", bindings, "--stale-after-ns", STALE_NS)
    assert [row["disposition"] for row in response["receipts"]] == ["accepted"] * len(fixture), response
    expected = {(row["timestampNanoseconds"], row["channel"]): row for row in response["receipts"]}
    accepted = [row["receipt"] for row in receipts if row["receipt"]["disposition"] == "accepted"]
    assert len(accepted) == len(expected), accepted
    for row in accepted:
        direct_row = expected[(row["timestampNanoseconds"], row["channel"])]
        assert {k: v for k, v in row.items() if k != "line"} == {k: v for k, v in direct_row.items() if k != "line"}
    assert recorded.read_bytes() == direct.read_bytes(), "OPC UA and local JSONL recordings differ"

    checks = [
        ("initial", BASE + 200_000_000,
         {"pressure": (0, "good", False), "contact": ("closed", "good", False)}),
        ("changed", BASE + 1_200_000_000,
         {"pressure": (12.5, "good", False), "contact": ("open", "good", False)}),
        ("outage", BASE + 4_500_000_000,
         {"pressure": (None, "missing", True), "contact": (None, "bad", True)}),
        ("recovered", BASE + 5_200_000_000,
         {"pressure": (32.5, "good", False), "contact": ("closed", "good", False)}),
    ]
    cursor_checks = []
    for name, when, wanted in checks:
        opcua_view = run_tool(tool, work, f"sample-{name}-opcua", "sample", recorded, when)
        direct_view = run_tool(tool, work, f"sample-{name}-direct", "sample", direct, when)
        assert opcua_view == direct_view, (name, opcua_view, direct_view)
        actual = {
            track["event"]["payload"]["channel"]: (track["event"]["payload"]["value"],
                                                   track["event"]["payload"]["quality"], track["stale"])
            for track in opcua_view["tracks"]
        }
        assert actual == wanted, (name, actual, wanted)
        cursor_checks.append({"label": name, "timestampNanoseconds": when, "readings": actual})
    return {"sha256": hashlib.sha256(recorded.read_bytes()).hexdigest(), "cursorChecks": cursor_checks}


async def exercise(server_class, ua, processor, tool, work):
    endpoint = f"opc.tcp://127.0.0.1:{free_loopback_port()}/doorway/"
    config = work / "opcua.json"
    write_json(config, configuration(endpoint))
    model = FIXTURES / "doorway.ifc"
    bindings = FIXTURES / "doorway-equipment-bindings.json"
    output = work / "opcua-recording.json"
    initial = [reading("pressure", 0.0, 0), reading("contact", "closed", 0)]
    updates = [
        (reading("pressure", 12.5, 500_000_000), ua.StatusCodes.Good),
        (reading("contact", "open", 1_000_000_000), ua.StatusCodes.Good),
        (reading("pressure", None, 1_500_000_000, "missing"), ua.StatusCodes.BadNoData),
        (reading("contact", None, 2_000_000_000, "bad"), ua.StatusCodes.BadSensorFailure),
    ]
    unsupported = reading("pressure", None, 2_200_000_000)
    recovered = [reading("pressure", 32.5, 5_000_000_000), reading("contact", "closed", 5_000_000_000)]
    command = [sys.executable, "-B", ROOT / "tools" / "bim_twin_opcua.py", "--config", config,
               "--model", model, "--bindings", bindings, "--output", output, "--tool", tool,
               "--stale-after-ns", STALE_NS, "--duration", 15, "--checkpoint-interval", "0.25"]

    original = processor._process_message
    request_ids = set()

    async def audit(instance, typeid, request_header, sequence_header, body):
        request_ids.add(typeid.Identifier)
        return await original(instance, typeid, request_header, sequence_header, body)

    log = StatusLog(work / "adapter.stdout.log")
    with patch.object(processor, "_process_message", audit), child(command, work) as adapter:
        async with doorway_server(server_class, ua, endpoint, initial) as (first_index, publish):
            await log.expect("subscribed", 1, adapter)
            await log.expect("receipt", 2, adapter)
            baseline_snapshot = await wait_for(lambda: snapshot(output, 2), "the initial checkpoint", process=adapter)
            (work / "initial.json").write_bytes(baseline_snapshot)
            for count, (row, status) in enumerate(updates, start=3):
                await publish(row, status=status)
                await log.expect("receipt", count, adapter)
            await publish(unsupported, wire_value=[1.0, 2.0])
            await log.expect("receipt", 7, adapter)
            before = await wait_for(lambda: snapshot(output, 6), "the checkpoint before outage", process=adapter)
            (work / "before-outage.json").write_bytes(before)

        await log.expect("disconnected", 1, adapter)
        assert output.read_bytes() == before
        (work / "during-outage.json").write_bytes(before)
        async with doorway_server(server_class, ua, endpoint, recovered, restart=True) as (second_index, _):
            assert second_index != first_index
            await log.expect("subscribed", 2, adapter)
            await log.expect("receipt", 9, adapter)
            after = await wait_for(lambda: snapshot(output, 8), "the checkpoint after recovery", process=adapter)
            assert adapter.poll() is None, "Recovery did not publish until the adapter stopped"
            (work / "after-recovery.json").write_bytes(after)
            assert await asyncio.to_thread(adapter.wait, 20) == 0, work / "adapter.stderr.log"
    assert output.read_bytes() == after

    assert ua.ObjectIds.CreateMonitoredItemsRequest_Encoding_DefaultBinary in request_ids, request_ids
    assert ua.ObjectIds.WriteRequest_Encoding_DefaultBinary not in request_ids, request_ids
    assert ua.ObjectIds.CallRequest_Encoding_DefaultBinary not in request_ids, request_ids
    monitored = log.read("monitored")
    nodes = {"pressure": ("numeric", 42), "contact": ("string", "DoorContact")}
    assert len(monitored) == 4, monitored
    for connection, index, previous in [(1, first_index, None), (2, second_index, first_index)]:
        session = [row for row in monitored if row["connection"] == connection]
        assert {row["channel"]: (row["identifierType"], row["identifier"]) for row in session} == nodes, session
        assert all(row["namespaceIndex"] == index and row["previousNamespaceIndex"] == previous for row in session)
    assert all(row["namespaceUri"] == NAMESPACE_URI and row["source"] == SOURCE for row in monitored), monitored
    checkpoints = log.read("checkpoint")
    assert any(row["eventCount"] == 8 and row["published"] for row in checkpoints), checkpoints
    closed = log.read("closed")
    assert len(closed) == 1 and closed[0]["eventCount"] == 8 and closed[0]["droppedPackets"] == 0, closed
    expected = (
        [(row, ua.StatusCodes.Good, "accepted") for row in initial]
        + [(row, status, "accepted") for row, status in updates]
        + [(unsupported, ua.StatusCodes.Good, "unsupported-datavalue")]
        + [(row, ua.StatusCodes.Good, "accepted") for row in recovered]
    )
    receipts = log.read("receipt")

    def receipt_key(row):
        return row["sourceTimestampNanoseconds"], row["channel"]

    for receipt, (row, status, disposition) in zip(sorted(receipts, key=receipt_key),
                                                    sorted(expected, key=lambda item: (item[0].observed, item[0].channel)),
                                                    strict=True):
        assert receipt["channel"] == row.channel, receipt
        assert receipt["sourceTimestampNanoseconds"] == row.observed, receipt
        assert receipt["serverTimestampNanoseconds"] == row.received, receipt
        assert receipt["statusCode"] == status, receipt
        assert receipt["receipt"]["disposition"] == disposition, receipt

    fixture = [*initial, *(row for row, _ in updates), *recovered]
    check = compare(model, bindings, output, fixture, receipts, tool, work)
    write_json(work / "results.json", {"passed": True, "namespaceIndices": [first_index, second_index],
                                      "subscriptions": len(log.read("subscribed")),
                                      "disconnections": len(log.read("disconnected")),
                                      "writeRequests": 0, "callRequests": 0,
                                      "dispositions": [row["receipt"]["disposition"] for row in receipts], **check})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tool", required=True, type=Path, help="Built BimRoboticsTwin executable")
    parser.add_argument("--output", required=True, type=Path, help="Parent directory for disposable test artifacts")
    args = parser.parse_args()
    try:
        from asyncua import Server, ua
        from asyncua.server.uaprocessor import UaProcessor
    except ImportError:
        print("SKIP OPC UA server replay requires the optional asyncua 2.1 package.", file=sys.stderr)
        return 77
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="bim-twin-opcua-", dir=output))
    print(f"OPC UA replay evidence {work}", flush=True)
    asyncio.run(exercise(Server, ua, UaProcessor, args.tool.resolve(strict=True), work))
    print("PASS read-only OPC UA monitoring, namespace remapping, and JSONL recording parity", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
