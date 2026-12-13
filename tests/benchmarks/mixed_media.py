"""Time the optional #990 software decoder and playback cases in Release processes."""

import math
import os
from pathlib import Path
import re
import shutil
import sys
import xml.etree.ElementTree as ET

import dataset_capture_benchmark as benchmark

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "validation"))
from ltc_package_smoke import require, sha256


CASES = {
    "decodeAndDrainMs": "VideoDecoder.PresentsAllReorderedFramesAndDrainsAtEndInBothContainers",
    "seekAndCheckMs": "VideoDecoder.SeeksToTheCoveringPtsAndPreservesTheFollowingFrame",
    "badInputAndPreCancelMs": "VideoDecoder.BadInputAndPreCancelledOperationsLeaveOtherReadersUsable",
    "playbackSeekStepAndStopMs": "VideoPlayback.BackwardStepAfterBeforeStartSeekKeepsTheFirstOccurrence",
}
CLIPS = {"mp4": "vfr-bframes.mp4", "mkv": "vfr-bframes.mkv", "rotated": "rotated.mp4",
         "firstDuplicate": "duplicate-start.mkv"}
DLL = re.compile(r"(avcodec|avdevice|avfilter|avformat|avutil|swresample|swscale|postproc)-[0-9]+\.dll", re.I)


def case_times(path, expected):
    """CTest alone can report success when a filtered case skipped or never ran."""
    root = ET.parse(path).getroot()
    cases = root.findall("testsuite/testcase")
    require(root.tag == "testsuites" and len(cases) == len(expected) and
            root.get("failures") == root.get("errors") == "0", f"Failed or incomplete GoogleTest report {path}")
    times = {}
    for case in cases:
        name = f"{case.get('classname')}.{case.get('name')}"
        require(case.get("status") == "run" and case.get("result") == "completed" and
                not any(case.find(tag) is not None for tag in ("failure", "error", "skipped")),
                f"Media case {name} did not complete successfully in {path}")
        ms = float(case.attrib["time"]) * 1000
        require(math.isfinite(ms) and ms >= 0, f"Invalid duration for {name} in {path}")
        times[name] = ms
    require(times.keys() == set(expected) and len(times) == len(cases), f"Unexpected media case inventory in {path}")
    return times


def runtime_hashes(rows):
    result = {row["file"].lower(): row["sha256"].lower() for row in rows}
    require(len(rows) == len(result) and all(DLL.fullmatch(name) for name in result) and
            {"avcodec", "avformat", "avutil", "swscale"} <= {name.split("-")[0] for name in result},
            "Incomplete or ambiguous FFmpeg decoder runtime inventory")
    return result


def check_runtime(directory, expected):
    actual = {p.name.lower(): sha256(p) for p in directory.iterdir() if DLL.fullmatch(p.name)}
    require(expected == actual, f"Unexpected FFmpeg runtime DLLs or hashes in {directory}")


def media_inputs(candidate, work):
    require(candidate.media_build and candidate.video_fixtures,
            "A decoder-enabled candidate requires a #990 media build and generated video fixtures")
    build = candidate.media_build.resolve(strict=True)
    exe = build / "tests/video_decoder_tests.exe"
    evidence = build / "product-validation/media"
    profile = benchmark.read_json(evidence / "profile.json")
    options = profile["options"]
    require(profile["profile"] == "media" and profile["configuration"] == "Release" and
            profile["revision"] == candidate.revision and options["ENABLE_TESTS"] == "ON" and
            options["ENABLE_VIDEO_DECODER"] == "ON" and options.get("CMAKE_BUILD_TYPE", "") in ("", "Release") and
            options["ENABLE_VIDEO_ENCODER"] == ("ON" if candidate.info["video_encoder_enabled"] else "OFF"),
            f"Expected matching Release media profile and video features in {evidence}")
    ctest = ET.parse(evidence / "ctest.junit.xml").getroot()
    test = ctest.find("testcase[@name='video_decoder_tests']")
    require(ctest.get("failures") == "0" and test is not None and test.get("status") == "run" and
            not any(test.find(tag) is not None for tag in ("failure", "error", "skipped")),
            f"Missing successful video_decoder_tests CTest result in {evidence}")
    report = evidence / "video_decoder_tests.xml"
    require(exe.stat().st_mtime_ns <= report.stat().st_mtime_ns and
            set(CASES.values()) <= set(profile["requiredMediaCases"]),
            f"Stale or incomplete #990 media qualification in {evidence}")
    case_times(report, profile["requiredMediaCases"])

    runtime = runtime_hashes(candidate.info["ffmpeg_redistribution"]["runtime"])
    selected = runtime_hashes(benchmark.read_json(evidence / "ffmpeg-runtime.json")["runtime"])
    require(runtime.items() <= selected.items(), "Candidate FFmpeg runtime differs from the #990 media profile")
    check_runtime(exe.parent, runtime)
    check_runtime(candidate.root, runtime)

    fixture = work / "fixtures"
    (fixture / "charts").mkdir(parents=True)
    hashes = {}
    for name in ("manifest.json", "bad.mp4", "charts/chart-000.png", *CLIPS.values()):
        target = fixture / name
        shutil.copyfile(candidate.video_fixtures / name, target)
        hashes[name] = candidate.fixture(target)
    require(hashes["manifest.json"] == sha256(evidence / "manifest.json"),
            "Video fixture manifest differs from the #990 media profile")
    manifest = benchmark.read_json(fixture / "manifest.json")
    for key, name in CLIPS.items():
        clip = manifest["clips"][key]
        require(clip["file"] == name and hashes[name] == clip["sha256"] and clip["frames"],
                f"Missing or mismatched video fixture {name}")
    identity = {"revision": profile["revision"], "executableSha256": sha256(exe),
                "compiler": options["CMAKE_CXX_COMPILER"],
                "evidenceSha256": {name: sha256(evidence / name) for name in
                                   ("profile.json", "video_decoder_tests.xml", "ctest.junit.xml", "ffmpeg-runtime.json")}}
    return exe, identity, runtime, manifest, hashes


def run(candidate, work, cycles=6):
    require(candidate.info["video_decoder_enabled"] is True and cycles > 0,
            "The media slice needs a decoder-enabled candidate and measured cycles")
    require(candidate.device["build"]["revision"] == candidate.revision and
            candidate.device["build"]["configuration"] == "Release", "Expected the qualified Release renderer")
    exe, identity, runtime, manifest, hashes = media_inputs(candidate, work)
    workload = {
        "cycles": cycles, "warmupCycles": 1, "fixtureSha256": hashes, "ffmpegSha256": runtime,
        "backend": "FFmpeg software", "cases": CASES, "width": manifest["width"], "height": manifest["height"],
        "drainedFrames": sum(len(manifest["clips"][key]["frames"]) for key in ("mp4", "mkv", "rotated")),
        "seekChecks": 14, "preCancelledOperations": 3, "threadedPlaybackSessions": 2,
        "cachePolicy": "Fresh test process per cycle. OS file caches persist.",
        "scope": "GoogleTest case times include checks and object teardown. Process time includes startup, "
                 "all four cases, XML output, exit and 10 ms memory polling.",
    }
    env = {k: v for k, v in os.environ.items() if not k.startswith("GTEST_")}
    env.update(CONTAINER_VIDEO_DECODE="software", CONTAINER_VIDEO_TEST_FIXTURES=str(work / "fixtures"))
    raw, quiescence = [], []
    for cycle in range(cycles + 1):
        path = work / f"cycle-{cycle:02d}"
        path.mkdir()
        command = [str(exe), "--gtest_filter=" + ":".join(CASES.values()), "--gtest_output=xml:cases.xml"]
        seconds, memory = benchmark.run_renderer(command, path, path / "test.log", env, 60)
        times = case_times(path / "cases.xml", CASES.values())
        row = {"cycle": cycle, "warmup": cycle == 0, "directory": path.name, "test": identity,
               "processMs": seconds * 1000, "cyclesPerSecond": 1 / seconds, "hostMemory": memory,
               "caseMs": {key: times[name] for key, name in CASES.items()}}
        benchmark.write_json(path / "measurements.json", row)
        raw.append(row)
        if cycle:
            quiescence.append({"cycle": cycle, "processExited": True, "completedCases": sorted(times)})
    require(sha256(exe) == identity["executableSha256"], "Media test executable changed during measurement")
    check_runtime(exe.parent, runtime)
    metrics = {name: [row[name] for row in raw[1:]] for name in ("processMs", "cyclesPerSecond")}
    unavailable = [
        "Case times include open, work, verification and teardown. No isolated stop or in-flight cancellation timer.",
        "Software decoding exposes no GPU activity, worker queue depth or retained resources across process exits.",
    ]
    for name in CASES:
        samples = [row["caseMs"][name] for row in raw[1:]]
        if min(samples) > 0:
            metrics[name] = samples
        else:
            unavailable.append(f"{name} fell below GoogleTest's millisecond resolution in at least one cycle.")
    for name in ("peakCommitBytes", "peakResidentBytes"):
        samples = [row["hostMemory"][name] for row in raw[1:]]
        if all(samples):
            metrics[name] = samples
        else:
            unavailable.append(f"{name} unavailable in at least one media process.")
    return {"workload": workload, "raw": raw, "metrics": metrics,
            "quiescence": quiescence, "unavailable": unavailable}
