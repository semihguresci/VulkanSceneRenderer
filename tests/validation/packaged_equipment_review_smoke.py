"""Verify native replay of the archived doorway equipment example."""

import json
import math
import shutil

from ltc_package_smoke import require, sha256


EQUIPMENT_FILES = ("README.md", "doorway.ifc", "doorway-equipment-bindings.json", "doorway-equipment.jsonl")
EQUIPMENT_PAYLOAD = {"BimRoboticsTwin.exe", *(f"examples/equipment/{name}" for name in EQUIPMENT_FILES)}
NAMESPACE = "bim-equipment"
CLOCK = "gateway-monotonic"
SOURCE = "fixture:door-controller"
DOOR = "bim/13:bim-equipment/guid/9:door-guid"
STALE_AFTER = 2_000_000_000
SIZE = (640, 480)

# Each witness includes the held observation time, quality, value and freshness.
CHECKPOINTS = (
    ("healthy", 1_000_000_000, (1_000_000_000, "good", 0, False), (1_000_000_000, "good", "closed", False)),
    ("missing", 2_000_000_000, (2_000_000_000, "missing", None, False), (1_500_000_000, "good", "open", False)),
    ("stale", 4_500_000_000, (2_000_000_000, "missing", None, True), (1_500_000_000, "good", "open", True)),
    ("recovered", 5_000_000_000, (5_000_000_000, "good", 32.5, False), (5_000_000_000, "good", "closed", False)),
)
CHANNELS = {"pressure": ("Hydraulic pressure", "number", "kPa"), "contact": ("Door contact", "state", "")}


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def verify_tracks(tracks, pressure, contact, *, editor):
    by_channel = {}
    for row in tracks:
        event = row if editor else row["event"]
        payload = event if editor else event["payload"]
        channel = payload["channel"]
        require(channel in CHANNELS and channel not in by_channel, f"Unexpected equipment track: {row}")
        observed, quality, value, stale = pressure if channel == "pressure" else contact
        require((event["entityId"], event["kind"], event["source"]) == (DOOR, "equipment-measurement", SOURCE)
                and (payload["name"], payload["type"], payload["unit"]) == CHANNELS[channel]
                and (event["eventTimestampNanoseconds" if editor else "timestampNanoseconds"],
                     event["receivedTimestampNanoseconds"], payload["quality"], payload["value"]) ==
                    (observed, observed + 10_000_000, quality, value)
                and type(payload["value"]) is not bool and row["stale"] is stale,
                f"Wrong held equipment observation for {channel}: {row}")
        if editor:
            position = row["rendererPosition"]
            require(isinstance(position, list) and len(position) == 3 and all(math.isfinite(axis) for axis in position),
                    f"The packaged model did not resolve the doorway occurrence: {row}")
        by_channel[channel] = row
    require(by_channel.keys() == CHANNELS.keys(), f"Missing expected equipment tracks: {tracks}")
    return by_channel


def verify_equipment_review(run, runtime, output, revision, *, label):
    """Use the packaged CLI and editor with the existing isolated runner."""
    output.mkdir()
    fixture = shutil.copytree(runtime / "examples/equipment", output / "equipment")
    cache = output / "cache"
    model = fixture / "doorway.ifc"
    twin = runtime / "BimRoboticsTwin.exe"
    renderer = runtime / "VulkanSceneRenderer.exe"
    recording = output / "doorway-recording.json"

    def invoke(action, *args):
        return json.loads(run.run(f"{label}-{action}", twin, *args).stdout)

    ingest = invoke("ingest", "ingest", model, fixture / "doorway-equipment.jsonl", recording, NAMESPACE, CLOCK,
                    "--equipment-bindings", fixture / "doorway-equipment-bindings.json")
    require(ingest["schema"] == "container.bim-twin-ingest-result" and ingest["outputPublished"] is True
            and (ingest["lines"], ingest["accepted"], ingest["duplicates"], ingest["rejected"]) == (8, 7, 1, 0),
            f"Packaged equipment ingest did not handle the fixture: {ingest}")
    verified = invoke("verify", "verify", recording)
    require((verified["schema"], verified["sourceNamespace"], verified["clockId"], verified["eventCount"],
             verified["firstTimestampNanoseconds"], verified["lastTimestampNanoseconds"], verified["staleAfterNanoseconds"])
            == ("container.bim-twin-verification", NAMESPACE, CLOCK, 7, CHECKPOINTS[0][1], CHECKPOINTS[-1][1], STALE_AFTER)
            and verified["sceneSource"]["layers"] == [{"sha256": sha256(model), "byteSize": model.stat().st_size}],
            f"Packaged Twin verified a different model or timeline: {verified}")

    checks = {}
    for name, cursor, pressure, contact in CHECKPOINTS:
        sample = invoke(f"sample-{name}", "sample", recording, cursor)
        require((sample["schema"], sample["sourceNamespace"], sample["clockId"], sample["timestampNanoseconds"])
                == ("container.bim-twin-sample", NAMESPACE, CLOCK, cursor), f"Unexpected packaged sample: {sample}")
        cli_tracks = verify_tracks(sample["tracks"], pressure, contact, editor=False)

        image = output / f"{name}.png"
        run.run(f"{label}-editor-{name}", renderer, "--model", model, "--import-scale", 1, "--hidden",
                "--width", SIZE[0], "--height", SIZE[1], "--no-validation",
                "--render-technique", "deferred-raster", "--msaa", 1,
                "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
                "--camera-position", 3.2, 4.8, 7.2, "--camera-target", 0, 1.48, 0,
                "--editor-layout", run.directory / f"{label}.ini",
                "--asset-cache-dir", cache,
                "--review-recovery-dir", run.directory / f"{label}-recovery",
                "--bim-twin-replay", recording, "--bim-twin-time-ns", cursor,
                "--warmup-frames", 5, "--capture-frame", 6, "--screenshot", image)
        telemetry = image.with_suffix(".telemetry.json")
        sidecar = image.with_suffix(".png.capture.json")
        state, metadata = read_json(telemetry), read_json(sidecar)
        require((metadata["source"], metadata["includesUi"], metadata["width"], metadata["height"])
                == ("window", True, *SIZE) and state["build"] == metadata["build"]
                and state["build"]["revision"] == revision and image.stat().st_size > 0,
                f"Packaged equipment capture does not identify the expected editor build: {image}")
        replay = state["bimTwinReplay"]
        require(replay["sourceMatched"] is True and not replay["sourceError"] and replay["playing"] is False
                and (replay["sourceNamespace"], replay["clockId"], replay["timestampNanoseconds"],
                     replay["resolvedAssetCount"], replay["unresolvedAssetCount"]) == (NAMESPACE, CLOCK, cursor, 1, 0),
                f"Packaged editor did not open the verified doorway timeline: {replay}")
        editor_tracks = verify_tracks(replay["tracks"], pressure, contact, editor=True)
        checks[name] = {"timestampNanoseconds": cursor, "cliTracks": cli_tracks, "editorTracks": editor_tracks,
                        "image": str(image), "imageSha256": sha256(image), "telemetry": str(telemetry),
                        "captureMetadata": str(sidecar), "build": state["build"]}
    require(any((cache / "bim_optimized_metadata").glob("*.json"))
            and not (runtime / "cache/bim_optimized_metadata").exists(),
            "BIM metadata was not isolated to the equipment project's cache")
    return {"recording": str(recording), "recordingSha256": sha256(recording), "verification": verified, "checks": checks}
