"""Verify SQLite twin history against portable doorway recordings and measure native queries."""

from __future__ import annotations

import argparse
from contextlib import closing
import json
import math
import os
from pathlib import Path
import platform
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "tests" / "fixtures" / "robotics"
NS = 1_000_000_000
HISTORY_INFO = "container.bim-twin-history-info"
HISTORY_WINDOW = "container.bim-twin-history-window"
IDENTITY = ("sourceNamespace", "sceneSource", "clockId", "staleAfterNanoseconds")
UINT64_MAX = (1 << 64) - 1
LARGE_COUNT = 100_000
SHARD_SIZE = 25_000
SAMPLE_RUNS = 25
QUERY_WIDTH = 128
START_NS = 10 * NS
STEP_NS = 10_000_000
JOURNAL_MAGIC = bytes.fromhex("d9d505f920a163d7")


def write_json(path, value):
    with path.open("w", encoding="utf-8") as stream:
        json.dump(value, stream, separators=(",", ":"), allow_nan=False)
        stream.write("\n")
    return path


def command(tool, *arguments):
    return [str(tool), *map(str, arguments)]


def run(tool, *arguments, success=True, json_output=True):
    result = subprocess.run(command(tool, *arguments), cwd=tool.parent, capture_output=True, timeout=120)
    if not success:
        assert result.returncode != 0, (result.args, result.stdout)
        return result.stderr.decode("utf-8", errors="replace")
    return read_result(result.args, result.returncode, result.stdout, result.stderr, json_output=json_output)


def read_result(args, returncode, output, error, *, json_output=True):
    assert returncode == 0, (args, returncode, error.decode("utf-8", errors="replace"))
    return json.loads(output) if json_output else output


def portable(path, reference, events, version=None):
    return write_json(path, {**reference, "events": events, "version": reference["version"] if version is None else version})


def fixture(tool, work):
    model = FIXTURES / "doorway.ifc"
    output = work / "doorway-v5.json"
    result = run(tool, "ingest", model, FIXTURES / "doorway-equipment.jsonl", output, "bim-equipment", "gateway-monotonic",
                 "--equipment-bindings", FIXTURES / "doorway-equipment-bindings.json")
    assert result["accepted"] == 7 and result["duplicates"] == 1, result
    data = json.loads(output.read_bytes())
    assert data["version"] == 5
    return output, data


def event(kind, asset, when, payload):
    return {"kind": kind, "entityId": asset, "timestampNanoseconds": when, "source": "fixture:history", "payload": payload}


def legacy_parts(door):
    robot = "fixture:rover"
    return {
        1: [
            event("robot-pose", robot, NS, {"position": [0, 0, 0], "yaw": 0}),
            event("planned-path", robot, NS, {"points": [[0, 1, 0], [4, 1, 0]]}),
        ],
        2: [
            event("robot-health", robot, 1_100_000_000, {"state": "nominal", "batteryPercent": 95.0}),
            event("task-status", robot, 1_200_000_000, {"taskId": "inspect", "state": "running", "progress": 0.5}),
            event("task-status", robot, 1_200_000_000, {"taskId": "report", "state": "queued"}),
        ],
        3: [
            event("operator-alarm", robot, 1_250_000_000, {"alarmId": "clearance", "severity": "warning",
                  "message": "Door clearance", "active": True, "position": [2, 0, 1]}),
        ],
        4: [
            event("robot-pose", robot, 2 * NS, {"position": [4, 0, 0], "yaw": 0.4,
                  "contact": {"otherEntityId": door, "positionMeters": [4, 0, 0], "normal": [1, 0, 0]}}),
        ],
    }


def info(tool, database):
    result = run(tool, "history-info", database)
    assert result["schema"] == HISTORY_INFO and result["version"] == 1, result
    return result


def window(tool, database, start, end, *filters):
    result = run(tool, "history-query", database, start, end, *filters)
    assert result["schema"] == HISTORY_WINDOW and result["version"] == 1, result
    return result["events"]


def channel(row):
    return row["payload"].get("channel")


def filters_for(door, *, equipment=False):
    return ("--asset", door, "--channel", "pressure") if equipment else ("--asset", door)


def verify_portable(tool, work, source, reference):
    equipment = reference["events"]
    door = equipment[0]["entityId"]
    parts = legacy_parts(door)
    paths = {version: portable(work / f"doorway-v{version}.json", reference, rows, version)
             for version, rows in parts.items()}
    mixed = work / "mixed.json"
    all_events = [*equipment, *(row for rows in parts.values() for row in rows)]
    unordered = portable(work / "mixed-unordered.json", reference, all_events)
    run(tool, "import", unordered, mixed, json_output=False)
    canonical = json.loads(mixed.read_bytes())["events"]
    database = work / "doorway.sqlite"

    # Import later timestamps first so a window cannot accidentally rely on insertion order.
    run(tool, "history-import", database, paths[2], paths[4])
    run(tool, "history-import", database, paths[1], paths[3], source)
    before = info(tool, database)
    assert {key: before[key] for key in IDENTITY} == {key: reference[key] for key in IDENTITY}, before
    assert before["recordingVersion"] == 5 and before["eventCount"] == len(canonical), before
    assert (before["firstTimestampNanoseconds"], before["lastTimestampNanoseconds"]) == (
        canonical[0]["timestampNanoseconds"], canonical[-1]["timestampNanoseconds"])

    queries = []
    for when in (0, NS, 1_500_000_000, 2 * NS, 3_500_000_000, 3_500_000_001, 4 * NS, 4 * NS + 1,
                 4_500_000_000, 5 * NS):
        baseline = run(tool, "sample", mixed, when)
        sample = run(tool, "history-sample", database, when)
        assert sample == baseline, (when, sample, baseline)
        pressure = run(tool, "history-sample", database, when, *filters_for(door, equipment=True))
        assert pressure == {**baseline, "tracks": [row for row in baseline["tracks"]
                           if row["event"]["entityId"] == door and channel(row["event"]) == "pressure"]}, pressure
        tracks = {channel(row["event"]): (row["event"]["payload"]["value"], row["event"]["payload"]["quality"], row["stale"])
                  for row in sample["tracks"] if row["event"]["kind"] == "equipment-measurement"}
        queries.append({"timestampNanoseconds": when, "equipment": tracks})
    assert queries[1]["equipment"] == {"pressure": (0, "good", False), "contact": ("closed", "good", False)}
    assert queries[2]["equipment"] == {"pressure": (21.25, "bad", False), "contact": ("open", "good", False)}
    assert not queries[4]["equipment"]["contact"][2] and queries[5]["equipment"]["contact"][2]
    assert not queries[6]["equipment"]["pressure"][2] and queries[7]["equipment"]["pressure"][2]
    assert queries[8]["equipment"] == {"pressure": (None, "missing", True), "contact": ("open", "good", True)}
    assert queries[9]["equipment"] == {"pressure": (32.5, "good", False), "contact": ("closed", "good", False)}

    assert window(tool, database, 0, UINT64_MAX) == canonical
    both = [row for row in equipment if row["timestampNanoseconds"] == NS]
    assert window(tool, database, NS, NS, *filters_for(door)) == both
    assert window(tool, database, 0, UINT64_MAX, "--channel", "contact") == [
        row for row in canonical if channel(row) == "contact"]
    assert window(tool, database, 0, UINT64_MAX, "--asset", "fixture:missing") == []
    assert window(tool, database, 0, NS - 1) == []
    run(tool, "history-query", database, NS, NS - 1, success=False)

    duplicate = run(tool, "history-import", database, source, *paths.values())
    assert duplicate["inserted"] == 0 and info(tool, database) == before, duplicate
    first_pressure = next(row for row in equipment if channel(row) == "pressure")
    retried = {**first_pressure, "receivedTimestampNanoseconds": first_pressure["receivedTimestampNanoseconds"] + 1}
    retry = portable(work / "retry.json", reference, [retried])
    assert run(tool, "history-import", database, retry)["inserted"] == 0
    assert window(tool, database, NS, NS, *filters_for(door, equipment=True)) == [first_pressure]

    rolled_back = event("bim-asset-state", door, NS - 1, {"state": "inspection pending"})
    conflict = {**first_pressure, "payload": {**first_pressure["payload"], "value": 99}}
    conflicting_log = portable(work / "conflict.json", reference, [conflict, rolled_back])
    run(tool, "history-import", database, conflicting_log, success=False)
    assert info(tool, database) == before and window(tool, database, 0, UINT64_MAX) == canonical

    added = event("bim-asset-state", door, 6 * NS, {"state": "checked"})
    append = portable(work / "append.json", reference, [added], version=1)
    alien = portable(work / "other-clock.json", {**reference, "clockId": "unrelated-clock"}, [added], version=1)
    run(tool, "history-import", database, alien, success=False)
    assert info(tool, database) == before
    run(tool, "history-import", database, append, conflicting_log, success=False)
    assert info(tool, database)["eventCount"] == before["eventCount"] + 1
    assert window(tool, database, 0, UINT64_MAX) == [*canonical, added]
    return {"initialEventCount": len(canonical), "importedRecordingVersions": [1, 2, 3, 4, 5],
            "duplicateInserted": 0, "conflictRolledBack": True, "earlierFileKept": True,
            "metadataMismatchRejected": True, "samples": queries}


def verify_unsigned(tool, work, reference):
    door = reference["events"][0]["entityId"]
    timestamps = [(1 << 63) - 1, 1 << 63, (1 << 63) + 1, UINT64_MAX - 1, UINT64_MAX]
    rows = [event("bim-asset-state", door, when, {"state": f"state-{index}"}) for index, when in enumerate(timestamps)]
    database = work / "unsigned.sqlite"
    source = portable(work / "unsigned.json", reference, list(reversed(rows)), version=1)
    run(tool, "history-import", database, source)
    result = info(tool, database)
    assert [result["firstTimestampNanoseconds"], result["lastTimestampNanoseconds"]] == [timestamps[0], UINT64_MAX]
    assert window(tool, database, timestamps[0], timestamps[-1]) == rows
    for row in rows:
        when = row["timestampNanoseconds"]
        assert run(tool, "history-sample", database, when) == run(tool, "sample", source, when)
    return timestamps


def large_recordings(work, reference):
    initial = [row for row in reference["events"] if row["timestampNanoseconds"] == NS]
    pressure = next(row for row in initial if channel(row) == "pressure")
    contact = next(row for row in initial if channel(row) == "contact")

    def row_at(index):
        when = START_NS + index * STEP_NS
        base = pressure if index % 2 == 0 else contact
        value = (index // 2) % 512 / 4 if index % 2 == 0 else ("open" if index % 4 == 1 else "closed")
        return {**base, "timestampNanoseconds": when, "receivedTimestampNanoseconds": when + 1_000_000,
                "payload": {**base["payload"], "value": value}}

    paths = []
    for start in range(0, LARGE_COUNT, SHARD_SIZE):
        end = min(start + SHARD_SIZE, LARGE_COUNT)
        rows = [row_at(index) for index in range(start, end)]
        paths.append(portable(work / f"history-{start:06}.json", reference, rows))
    return paths, row_at


def interrupt_writer(tool, log_file, database, shards, probe):
    args = command(tool, "history-import", database, *shards)
    with log_file.open("wb") as log, subprocess.Popen(args, cwd=tool.parent, stdout=log,
                                                   stderr=subprocess.STDOUT) as process:
        deadline = time.monotonic() + 90
        observed = None
        try:
            while time.monotonic() < deadline and process.poll() is None:
                try:
                    observed = probe()
                except (FileNotFoundError, PermissionError):
                    pass
                if observed is not None:
                    break
                time.sleep(0.001)
            assert observed is not None and process.poll() is None, (args, observed, log_file)
        finally:
            if process.poll() is None:
                process.kill()
            process.wait(timeout=10)
    assert process.returncode != 0, (args, observed, log_file)
    return observed


def interrupt_import(tool, work, database, shards, before):
    journal = database.with_name(f"{database.name}-journal")

    def journal_bytes():
        length = journal.stat().st_size
        return length if length >= 4096 else None

    with closing(sqlite3.connect(database)) as reader:
        # A concurrent reader lets the rollback-journal writer begin but holds its commit.
        assert reader.execute("PRAGMA journal_mode").fetchone()[0] == "delete"
        reader.execute("BEGIN")
        reader.execute("SELECT COUNT(*) FROM sqlite_master").fetchone()
        assert not journal.exists()
        observed_size = interrupt_writer(tool, work / "interrupted-import.log", database, shards, journal_bytes)
    assert info(tool, database) == before, "Interrupted history import exposed incomplete data"
    return observed_size


def recover_spilled_write(tool, work, source, reference, shard):
    database = work / "crashed-writer.sqlite"
    journal = database.with_name(f"{database.name}-journal")
    run(tool, "history-import", database, source)
    before = info(tool, database)
    original_size = database.stat().st_size

    def database_growth():
        # A synchronized journal header plus database growth means uncommitted pages reached the database file.
        with journal.open("rb") as stream:
            magic = stream.read(len(JOURNAL_MAGIC))
        growth = database.stat().st_size - original_size
        return growth if magic == JOURNAL_MAGIC and growth >= 4096 else None

    growth = interrupt_writer(tool, work / "crashed-writer.log", database, [shard], database_growth)
    journal_size = journal.stat().st_size
    with journal.open("rb") as stream:
        assert stream.read(len(JOURNAL_MAGIC)) == JOURNAL_MAGIC
    assert info(tool, database) == before, "Opening a history with a hot journal failed to restore the prior manifest"
    assert window(tool, database, 0, UINT64_MAX) == reference["events"]
    assert database.stat().st_size == original_size
    return {"databaseGrowthBytesBeforeCrash": growth, "hotJournalBytes": journal_size, "committedHistoryRestored": True}


def peak_windows(process):
    import ctypes
    from ctypes import wintypes

    class ProcessMemoryCounters(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t), ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t), ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t), ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t), ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    memory = ProcessMemoryCounters()
    memory.cb = ctypes.sizeof(memory)
    read = ctypes.WinDLL("psapi", use_last_error=True).GetProcessMemoryInfo
    read.argtypes = [wintypes.HANDLE, ctypes.POINTER(ProcessMemoryCounters), wintypes.DWORD]
    read.restype = wintypes.BOOL
    # Use CPython's held process handle so the measurements remain readable after a fast child exits.
    if not read(int(process._handle), ctypes.byref(memory), memory.cb):
        raise ctypes.WinError(ctypes.get_last_error())
    return memory.PeakWorkingSetSize


def wait_and_measure(process, started, timeout):
    if sys.platform == "win32":
        process.wait(timeout=timeout)
        elapsed = (time.perf_counter() - started) * 1000
        return elapsed, peak_windows(process)
    deadline = started + timeout
    while True:
        pid, status, usage = os.wait4(process.pid, os.WNOHANG)
        if pid:
            process.returncode = os.waitstatus_to_exitcode(status)
            elapsed = (time.perf_counter() - started) * 1000
            bytes_per_unit = 1 if sys.platform == "darwin" else 1024
            return elapsed, usage.ru_maxrss * bytes_per_unit
        if time.perf_counter() >= deadline:
            raise subprocess.TimeoutExpired(process.args, timeout)
        time.sleep(0.001)


def timed_run(tool, work, *arguments):
    args = command(tool, *arguments)
    with tempfile.TemporaryFile(dir=work) as out, tempfile.TemporaryFile(dir=work) as err:
        started = time.perf_counter()
        with subprocess.Popen(args, cwd=tool.parent, stdout=out, stderr=err) as process:
            try:
                elapsed, peak_bytes = wait_and_measure(process, started, timeout=120)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise
        out.seek(0)
        err.seek(0)
        result = read_result(args, process.returncode, out.read(), err.read())
    assert peak_bytes > 0, (args, peak_bytes)
    return result, {"latencyMs": elapsed, "peakResidentBytes": peak_bytes}


def distribution(runs):
    latencies = sorted(row["latencyMs"] for row in runs)
    peaks = sorted(row["peakResidentBytes"] for row in runs)
    return {"runs": len(runs), "minLatencyMs": latencies[0], "medianLatencyMs": statistics.median(latencies),
            "p95LatencyMs": latencies[math.ceil(0.95 * len(runs)) - 1], "maxLatencyMs": latencies[-1],
            "medianPeakResidentBytes": statistics.median(peaks), "maxPeakResidentBytes": peaks[-1], "measurements": runs}


def benchmark(tool, work, source, reference):
    shards, row_at = large_recordings(work, reference)
    crash_recovery = recover_spilled_write(tool, work, source, reference, shards[0])
    database = work / "large.sqlite"
    run(tool, "history-import", database, source)
    before = info(tool, database)
    journal_bytes = interrupt_import(tool, work, database, shards, before)
    assert window(tool, database, 0, UINT64_MAX) == reference["events"]
    # Replay the same files after reopening the database, including out-of-order shards.
    imported, import_measurement = timed_run(tool, work, "history-import", database, *reversed(shards))
    assert imported["inserted"] == LARGE_COUNT, imported
    total = info(tool, database)
    assert total["eventCount"] == LARGE_COUNT + before["eventCount"], total
    assert total["lastTimestampNanoseconds"] == row_at(LARGE_COUNT - 1)["timestampNanoseconds"], total
    assert "narrower time range" in run(tool, "history-query", database, 0, UINT64_MAX, success=False)

    door = reference["events"][0]["entityId"]
    samples, queries = [], []
    for run_index in range(SAMPLE_RUNS):
        index = 2 * ((run_index * 7919) % ((LARGE_COUNT - QUERY_WIDTH) // 2))
        first = row_at(index)["timestampNanoseconds"]
        last = row_at(index + QUERY_WIDTH - 1)["timestampNanoseconds"]
        sample, measurement = timed_run(tool, work, "history-sample", database, last, "--asset", door)
        assert {channel(row["event"]): row["event"] for row in sample["tracks"]} == {
            "pressure": row_at(index + QUERY_WIDTH - 2), "contact": row_at(index + QUERY_WIDTH - 1)}, sample
        assert all(not row["stale"] for row in sample["tracks"]), sample
        samples.append(measurement)
        result, measurement = timed_run(tool, work, "history-query", database, first, last, *filters_for(door, equipment=True))
        expected = [row_at(row) for row in range(index, index + QUERY_WIDTH, 2)]
        assert result["schema"] == HISTORY_WINDOW and result["events"] == expected, (first, last, result)
        queries.append(measurement)
    assert window(tool, database, total["lastTimestampNanoseconds"], UINT64_MAX) == [row_at(LARGE_COUNT - 1)]
    return {"eventCount": total["eventCount"], "databaseBytes": database.stat().st_size,
            "duringInterruptedImportJournalBytes": journal_bytes, "interruptedImportRolledBack": True,
            "hotJournalRecovery": crash_recovery,
            "import": import_measurement, "sample": distribution(samples), "filteredWindow": distribution(queries),
            "filteredWindowRows": QUERY_WIDTH // 2, "platform": platform.platform(),
            "timingScope": "Native process launch, SQLite open, query and JSON output to disk",
            "peakMemoryMetric": "Windows PeakWorkingSetSize" if sys.platform == "win32" else "Native child ru_maxrss"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tool", required=True, type=Path, help="Built SQLite-enabled BimRoboticsTwin executable")
    parser.add_argument("--output", required=True, type=Path, help="Parent directory for validation evidence")
    parser.add_argument("--quick", action="store_true", help="Skip the large benchmark and writer crash checks")
    args = parser.parse_args()
    tool = args.tool.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(prefix="bim-twin-history-", dir=output))
    print(f"Twin history evidence {work}", flush=True)
    source, reference = fixture(tool, work)
    result = {"portableReplay": verify_portable(tool, work, source, reference),
              "unsignedTimestamps": verify_unsigned(tool, work, reference)}
    if not args.quick:
        result["largeHistory"] = benchmark(tool, work, source, reference)
    write_json(work / "results.json", {"passed": True, **result})
    print("PASS SQLite history import, ordering, freshness, and portable replay parity", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
