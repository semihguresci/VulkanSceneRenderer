"""Verify native paused-video persistence and independent archive gap stepping."""

import argparse
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp
import time

from camera_projects_windows_runtime_regression import build_camera_project_probe, set_player_visible, show_player
from review_attachments_windows_runtime_regression import PANEL, run_editor, save
from review_project_windows_runtime_regression import REPO
from review_scene_objects_windows_runtime_regression import nodes, verify_loaded
from video_pts_fixtures import command, decode_rgb, pixel_id
from video_review_windows_runtime_regression import capture_chart


SCALE = 1000
HOLD_SECONDS = 1.1
NANOSECONDS = 1_000_000_000


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def make_fixture(args, work):
    manifest = json.loads((args.fixtures / "manifest.json").read_bytes())
    source = manifest["clips"]["mp4"]
    recording = work / "long-sample.mp4"
    command(args.ffmpeg, "-nostdin", "-v", "error", "-copyts", "-itsscale", SCALE,
            "-i", args.fixtures / source["file"], "-map", "0:v:0", "-an", "-c:v", "copy",
            "-video_track_timescale", 1000, "-avoid_negative_ts", "disabled", recording, cwd=work)
    probe = json.loads(command(args.ffprobe, "-v", "error", "-select_streams", "v:0",
                               "-show_streams", "-show_frames", "-of", "json", recording, cwd=work))
    stream, = probe["streams"]
    base = Fraction(stream["time_base"])
    frames = probe["frames"]
    assert stream["codec_name"] == "h264" and stream["pix_fmt"] == "yuv420p", stream
    assert (stream["width"], stream["height"]) == (manifest["width"], manifest["height"])
    original_base = Fraction(source["timeBase"]["numerator"], source["timeBase"]["denominator"])
    assert [int(frame["pts"]) * base for frame in frames] == [
        frame["pts"] * original_base * SCALE for frame in source["frames"]]
    interval = (int(frames[1]["pts"]) - int(frames[0]["pts"])) * base
    assert interval >= 20, "The native controls need a long first sample, not a race against its boundary"
    raw = decode_rgb(args.ffmpeg, recording)
    stride = manifest["width"] * manifest["height"] * 3
    assert len(raw) == stride * len(frames)
    for index in range(len(frames)):
        def sample(x, y):
            offset = index * stride + (y * manifest["width"] + x) * 3
            return raw[offset:offset + 3]
        assert pixel_id(sample) == source["frames"][index]["frameId"]

    archive = work / "independent-archive"
    track = archive / "track-000"
    track.mkdir(parents=True)
    media = track / "segment-000001.mp4"
    shutil.copyfile(recording, media)
    rows = []
    for index, frame in enumerate(frames):
        # A remux can preserve short packet durations while scaling PTS. Index
        # the same covering intervals used by local playback, not packet gaps.
        duration = (int(frames[index + 1]["pts"]) - int(frame["pts"]) if index + 1 < len(frames)
                    else int(frame["duration"]))
        if index == 1:
            duration //= 2  # Leave a gap after the second indexed sample.
        assert duration > 0
        rows.append({"frameId": index + 1, "sourcePts": int(frame["pts"]),
                     "sourceTimeBase": {"numerator": base.numerator, "denominator": base.denominator},
                     "sourceSequence": None, "sourceSession": None, "adapterReceiveUnixNs": None,
                     "hostReceiveUnixNs": index, "hostRelativeNs": index, "acquisition": None,
                     "sessionNs": None, "sessionEndNs": None, "outputPts": int(frame["pts"]),
                     "outputDurationPts": duration})
    write_json(track / "segment-000001.json", {
        "schema": "container.camera-segment", "version": 1, "ordinal": 1, "generation": 1,
        "codec": "h264", "media": media.name, "mediaBytes": media.stat().st_size, "closure": "stop",
        "width": manifest["width"], "height": manifest["height"], "calibrationId": None, "calibration": None,
        "timeBase": {"numerator": base.numerator, "denominator": base.denominator},
        "frameCount": len(rows), "frames": rows, "gapBefore": None, "gaps": [], "clockDiscontinuities": [],
    })
    write_json(archive / "session.json", {
        "schema": "container.camera-session", "version": 1, "state": "complete", "startedUnixNs": 0,
        "finishedUnixNs": 1, "committedBytes": media.stat().st_size, "telemetry": [],
        "limits": {"maxBytes": 268435456, "segmentBytes": 16777216, "maxFramesPerSegment": 180,
                   "maxSegments": 64, "segmentMs": 1000000, "maxBufferedBytes": 33554432},
        "tracks": [{"robotId": "pause-robot", "cameraId": "independent", "directory": "track-000",
                    "source": "rtsp", "mode": "reencode", "clock": {"domain": "unmapped",
                    "provenance": "unmapped", "sourceAnchorNs": 0, "sessionAnchorNs": 0}}],
    })
    return manifest, {"file": recording, "archive": archive}, {
        "fileStartNs": int(int(frames[0]["pts"]) * base * NANOSECONDS),
        "sampleDurationNs": int(interval * NANOSECONDS), "stream": stream,
        "archiveFirstDurationNs": int(rows[0]["outputDurationPts"] * base * NANOSECONDS),
        "recordingSha256": hashlib.sha256(recording.read_bytes()).hexdigest(),
        "independentDecodedRgbSha256": hashlib.sha256(raw).hexdigest(), "frameCount": len(frames),
    }


def pause_inside_sample(click, wait, current, play_label, pause_label, start_ns, end_ns):
    before_play = time.monotonic_ns()
    click(play_label)
    playing = wait("natural playback started", lambda document: current(document)["playing"])
    after_play = time.monotonic_ns()
    assert current(playing)["speed"] == 1, current(playing)
    time.sleep(HOLD_SECONDS)
    before_pause = time.monotonic_ns()
    click(pause_label)
    paused = wait("natural playback paused inside the first sample", lambda document:
                  not current(document)["playing"])
    after_pause = time.monotonic_ns()
    # Actual native transitions lie between each command's dispatch and its
    # observed state. These independent host intervals bound the saved clock.
    bounds = [start_ns + before_pause - after_play, start_ns + after_pause - before_play]
    assert start_ns < bounds[0] < bounds[1] < end_ns, bounds
    return {"cursorBoundsNs": bounds, "paused": current(paused),
            "playDispatchDurationNs": after_play - before_play,
            "pauseDispatchDurationNs": after_pause - before_pause}


def capture_panel(author, manifest, label, panel_id):
    def visible():
        state = author.ui()
        marker = state.get("authoredOverlay", {}).get("nodes", {}).get(str(panel_id))
        return state if marker and "quad" in marker else None
    state = author.editor.wait("the actual positioned video image", visible)
    return capture_chart(author.editor, state, state["authoredOverlay"]["nodes"][str(panel_id)]["quad"],
                         manifest, {"frameId": 0}, label)


def author_paused_project(author, source, recording, manifest, fixture, project, report):
    workspace = show_player(author)
    workspace.set_sources(True)
    workspace.enter("##CameraRecordingPath" if source == "file" else "##CameraSessionPath", recording)
    start_ns = fixture["fileStartNs"] if source == "file" else 0

    def tile(document):
        return next((row for row in document["cameraPlayer"]["tiles"] if row["source"] == source), None)

    initial = workspace.wait("the first independent sample", lambda document:
                             tile(document) and tile(document)["visible"] and not tile(document)["playing"]
                             and not tile(document)["followsSession"] and tile(document)["frameTimeNs"] == start_ns,
                             timeout=30)
    report["build"] = initial["build"]
    if report.get("expectedRevision"):
        assert initial["build"]["revision"] == report["expectedRevision"], initial["build"]
    first = tile(initial)
    assert first["decodeHardware"]["backend"] == report["decoder"], first
    workspace.set_sources(False)
    workspace.click(f"Pin:{first['id']}")
    workspace.click(f"Place in scene:{first['id']}")
    placed = author.wait_scene("a positioned recording before playback", lambda document:
                               any(node["kind"] == "video" for node in nodes(document).values()))
    panel, = (node for node in nodes(placed).values() if node["kind"] == "video")
    assert panel["asset"] == first["assetId"] and not panel["video"]["sessionTime"], panel
    report["tileId"], report["panelId"] = first["id"], panel["id"]
    report["asset"] = first["assetId"]
    report["frameStartNs"] = start_ns
    end_ns = start_ns + fixture["sampleDurationNs"]
    report["cameraPlayer"] = pause_inside_sample(
        workspace.click, workspace.wait, tile, f"Play:{first['id']}", f"Pause:{first['id']}", start_ns, end_ns)
    assert tile(workspace.observe())["frameTimeNs"] == start_ns, "The witness advanced beyond its first sample"
    report["cameraPlayer"]["pixels"] = workspace.capture("naturally-paused-player", {"file": (tile(workspace.observe()), {0})})

    workspace.click(f"Place in scene:{first['id']}")
    copied = author.wait_scene("a second panel inherits the already paused tile position", lambda document:
                               len(nodes(document)) == 2 and any(node["id"] != panel["id"]
                               and node["video"]["status"] == "Paused" for node in nodes(document).values()))
    copy_panel, = (node for node in nodes(copied).values() if node["id"] != panel["id"])
    assert copy_panel["asset"] == panel["asset"] and not copy_panel["video"]["sessionTime"]
    report["pausedHandoff"] = {"id": copy_panel["id"], "positionNs": copy_panel["video"]["positionNs"]}
    set_player_visible(author, False)
    author.reveal_panel()
    # Native placement selects the new panel. Delete that temporary copy and
    # keep the original panel for the independent natural-playback witness.
    author.reveal_widget("Delete object")
    author.click("Delete object")
    author.wait_scene("only the independently played original panel remains", lambda document:
                      set(nodes(document)) == {panel["id"]})
    report["pausedHandoff"]["removed"] = True
    author.select(panel["name"], "video")
    author.reveal_widget("Play video")

    def video(document):
        return nodes(document)[panel["id"]]["video"]

    author.wait_scene("positioned panel before natural playback", lambda document:
                      video(document)["status"] == "Paused" and video(document)["presentedTimeNs"] == start_ns)
    # The scene-video telemetry uses status instead of a separate playing flag.
    def panel_clock(document):
        state = video(document)
        return {**state, "playing": state["status"] == "Playing"}

    report["positionedVideo"] = pause_inside_sample(
        author.click, author.wait_scene, panel_clock, "Play video", "Pause video", start_ns, end_ns)
    assert video(author.snapshot())["presentedTimeNs"] == start_ns
    author.click("View menu")
    author.click(PANEL)
    report["positionedVideo"]["pixels"] = capture_panel(author, manifest, "naturally-paused-panel", panel["id"])
    save(author, project)
    document = json.loads(project.read_bytes())
    saved_tile, = document["cameraLayout"]["tiles"]
    saved_panel, = (node for node in document["sceneObjects"]["nodes"] if node["kind"] == "video")
    report["saved"] = {"project": str(project), "cameraPlayerNs": saved_tile["positionNs"],
                       "positionedVideoNs": saved_panel["video"]["positionNs"]}
    write_json(author.editor.work / "paused-position-evidence.json", report)
    errors = []
    for key, saved in (("cameraPlayer", saved_tile["positionNs"]), ("positionedVideo", saved_panel["video"]["positionNs"])):
        low, high = report[key]["cursorBoundsNs"]
        if not low <= saved <= high:
            errors.append(f"{source}/{key}: saved {saved} ns, expected the naturally paused cursor within [{low}, {high}]")
    low, high = report["cameraPlayer"]["cursorBoundsNs"]
    if not low <= report["pausedHandoff"]["positionNs"] <= high:
        errors.append(f"{source}/Place in scene: copied {report['pausedHandoff']['positionNs']} ns, expected [{low}, {high}]")
    assert not errors, "\n".join(errors)
    assert report["pausedHandoff"]["positionNs"] == saved_tile["positionNs"], "The frozen tile position changed"
    assert (saved_tile["id"], saved_panel["id"]) == (first["id"], panel["id"])
    assert saved_tile["asset"] == saved_panel["asset"] == report["asset"]
    assert not saved_tile["followSession"] and not saved_panel["video"]["sessionTime"]
    return report["saved"]


def reopened(author, source, project, report, manifest):
    author.file_dialog("Open Project menu", project)
    verify_loaded(author, project.name, require_objects=True)
    expected = report["saved"]
    start_ns = report["frameStartNs"]
    panel_id = report["panelId"]
    state = author.wait_scene("reopened positioned panel retains the exact naturally paused cursor", lambda document:
                              panel_id in nodes(document) and nodes(document)[panel_id]["overlayDrawn"]
                              and nodes(document)[panel_id]["video"]["status"] == "Paused"
                              and nodes(document)[panel_id]["video"]["positionNs"] == expected["positionedVideoNs"]
                              and nodes(document)[panel_id]["video"]["presentedTimeNs"] == start_ns, timeout=30)
    set_player_visible(author, False)
    panel = {"telemetry": nodes(state)[panel_id]["video"],
             "pixels": capture_panel(author, manifest, "reopened-paused-panel", panel_id)}
    workspace = show_player(author)
    def tile(document):
        return next((row for row in document["cameraPlayer"]["tiles"] if row["id"] == report["tileId"]), None)
    state = workspace.wait("reopened Camera Player retains the exact naturally paused cursor", lambda document:
                           tile(document) and tile(document)["source"] == source and tile(document)["visible"]
                           and not tile(document)["playing"] and tile(document)["positionNs"] == expected["cameraPlayerNs"]
                           and tile(document)["requestedTimeNs"] == expected["cameraPlayerNs"]
                           and tile(document)["frameTimeNs"] == start_ns, timeout=30)
    result = {"cameraPlayer": {"telemetry": tile(state),
                               "pixels": workspace.capture("reopened-paused-player", {"file": (tile(state), {0})})},
              "positionedVideo": panel}
    second_save = project.with_name("reopened-paused.vsrproject")
    save(author, second_save)
    document = json.loads(second_save.read_bytes())
    saved_tile, = document["cameraLayout"]["tiles"]
    saved_panel, = (node for node in document["sceneObjects"]["nodes"] if node["kind"] == "video")
    assert saved_tile["positionNs"] == expected["cameraPlayerNs"]
    assert saved_panel["video"]["positionNs"] == expected["positionedVideoNs"]
    result["secondSave"] = str(second_save)
    return result


def archive_gap_witness(args, archive):
    session = json.loads((archive / "session.json").read_bytes())
    track, = session["tracks"]
    assert track["clock"]["domain"] == "unmapped", "Use the independent paused-project archive fixture"
    directory = archive / track["directory"]
    receipt = json.loads((directory / "segment-000001.json").read_bytes())
    rows = receipt["frames"]
    assert len(rows) >= 3 and [row["frameId"] for row in rows] == list(range(1, len(rows) + 1))
    media = directory / receipt["media"]
    probe = json.loads(command(args.ffprobe, "-v", "error", "-select_streams", "v:0",
                               "-show_streams", "-show_frames", "-of", "json", media, cwd=directory))
    stream, = probe["streams"]
    base = Fraction(receipt["timeBase"]["numerator"], receipt["timeBase"]["denominator"])
    assert Fraction(stream["time_base"]) == base
    assert [int(frame["pts"]) for frame in probe["frames"]] == [row["outputPts"] for row in rows]
    assert (stream["width"], stream["height"]) == (192, 112)
    raw = decode_rgb(args.ffmpeg, media)
    stride = 192 * 112 * 3
    assert len(raw) == stride * len(rows)
    ids = []
    for index in range(len(rows)):
        def sample(x, y):
            offset = index * stride + (y * 192 + x) * 3
            return raw[offset:offset + 3]
        ids.append(pixel_id(sample))
    assert ids == list(range(len(rows))), "The archive's independently decoded chart IDs changed"

    def media_ns(pts):
        ticks = pts - rows[0]["outputPts"]
        return (ticks * base.numerator * NANOSECONDS + base.denominator - 1) // base.denominator

    before, after = rows[1:3]
    gap_start = media_ns(before["outputPts"] + before["outputDurationPts"])
    gap_end = media_ns(after["outputPts"])
    gap = (gap_start + gap_end) // 2 + 123456
    assert gap_start < gap < gap_end, "The fixture needs a genuine interior media gap after indexed frame 2"
    return {"archive": str(archive), "mediaSha256": hashlib.sha256(media.read_bytes()).hexdigest(),
            "decodedRgbSha256": hashlib.sha256(raw).hexdigest(), "gapStartNs": gap_start,
            "gapEndNs": gap_end, "requestNs": gap, "allVisibleIds": ids,
            "previous": {"frameId": 2, "mediaNs": media_ns(before["outputPts"]), "visibleId": 1},
            "next": {"frameId": 3, "mediaNs": media_ns(after["outputPts"]), "visibleId": 2}}


def verify_archive_gap_steps(author, archive, witness, report):
    workspace = show_player(author)
    width, height = author.ui()["nativeClientSize"]
    # At 144 DPI the wide pinned image pushes the time field below the
    # panel's clip rectangle. Narrow this replay panel so the image and real
    # playback controls both fit without clicking a clipped input's padding.
    panel_height = height - 90
    author.editor.keyboard("camera-layout", position=[width - 760, 40], size=[740, panel_height])
    workspace.set_sources(True)
    workspace.enter("##CameraSessionPath", archive)

    def tile(document):
        return next((row for row in document["cameraPlayer"]["tiles"] if row["source"] == "archive"), None)

    initial = workspace.wait("the independent archive's first indexed frame", lambda document:
                             tile(document) and tile(document)["visible"] and tile(document)["frameId"] == 1
                             and not tile(document)["followsSession"] and not tile(document)["playing"], timeout=30)
    report["build"] = initial["build"]
    if report.get("expectedRevision"):
        assert report["build"]["revision"] == report["expectedRevision"], report["build"]
    first = tile(initial)
    assert first["decodeHardware"]["backend"] == report["decoder"], first
    tile_id = first["id"]
    group = initial["cameraPlayer"]["session"]
    assert not group["playing"]
    workspace.set_sources(False)
    workspace.click(f"Pin:{tile_id}")
    workspace.wait("the independent gap-step tile is pinned", lambda document:
                   document["cameraPlayer"]["pinnedTile"] == tile_id)
    def time_field_visible():
        position = workspace.ui().get("nativeWidgets", {}).get(f"##CameraTileTimeNs:{tile_id}")
        return position if position and position[1] < 40 + panel_height - 80 else None
    author.editor.wait("the unclipped native tile time field", time_field_visible)
    report["witness"] = witness
    errors = []
    for direction, label in (("previous", "Previous frame"), ("next", "Next frame")):
        workspace.enter(f"##CameraTileTimeNs:{tile_id}", witness["requestNs"])
        blank = workspace.wait(f"the exact blank gap before {direction}", lambda document:
                               tile(document)["requestedTimeNs"] == witness["requestNs"]
                               and tile(document)["frameId"] is None and tile(document)["frameTimeNs"] is None
                               and not tile(document)["visible"] and not tile(document)["playing"])
        image = author.editor.capture(f"gap-before-{direction}.png")
        receipt = image.with_suffix(".png.capture.json")
        author.editor.wait("blank gap screenshot receipt", receipt.is_file)
        assert json.loads(receipt.read_bytes())["includesUi"]
        workspace.click(f"{label}:{tile_id}")
        # Observe any actual stepped frame first. The old implementation must
        # leave evidence for both wrong results rather than time out on ID 2.
        stepped = workspace.wait(f"the actual {direction} result from the gap", lambda document:
                                 tile(document)["visible"] and tile(document)["frameId"] is not None
                                 and not tile(document)["playing"] and not tile(document)["followsSession"]
                                 and tile(document)["presentedSerial"] > tile(blank)["presentedSerial"])
        actual = tile(stepped)
        pixels = workspace.capture(f"gap-step-{direction}", {direction: (actual, set(witness["allVisibleIds"]))})
        expected = witness[direction]
        report[direction] = {"blank": tile(blank), "blankImage": str(image), "expected": expected,
                             "actual": actual, "pixels": pixels}
        if (actual["frameId"] != expected["frameId"] or actual["frameTimeNs"] != expected["mediaNs"]
                or actual["requestedTimeNs"] != expected["mediaNs"]
                or pixels["tiles"][direction]["visibleId"] != expected["visibleId"]):
            errors.append(f"{direction}: expected indexed frame {expected}, got frameId={actual['frameId']}, "
                          f"mediaNs={actual['frameTimeNs']}, requestNs={actual['requestedTimeNs']}, "
                          f"visibleId={pixels['tiles'][direction]['visibleId']}")
        assert actual["sessionTimeNs"] is None and actual["assetId"] == first["assetId"]
        for state in (blank, stepped):
            session = state["cameraPlayer"]["session"]
            assert session["cursorNs"] == group["cursorNs"] and not session["playing"]
    write_json(author.editor.work / "gap-step-evidence.json", report)
    assert not errors, "\n".join(errors)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("build-dir", "fixtures", "ffmpeg", "ffprobe", "output-dir"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--decoder", choices=("software", "vulkan"), default="software")
    parser.add_argument("--source", choices=("file", "archive", "both"), default="both")
    parser.add_argument("--fixture-only", action="store_true", help="Prepare and independently inspect media without launching the editor")
    parser.add_argument("--gap-step-only", action="store_true", help="Check native Previous/Next from a blank independent archive gap")
    parser.add_argument("--archive", type=Path, help="Reuse an independent paused-project archive for --gap-step-only")
    args = parser.parse_args()
    if args.archive and not args.gap_step_only:
        parser.error("--archive requires --gap-step-only")
    if args.gap_step_only and args.fixture_only:
        parser.error("--gap-step-only cannot be combined with --fixture-only")
    for name in ("build_dir", "fixtures", "ffmpeg", "ffprobe", "probe_exe", "archive"):
        if getattr(args, name) is not None:
            setattr(args, name, getattr(args, name).resolve(strict=True))
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="paused-camera-project-", dir=args.output_dir.resolve()))
    print(f"Native paused camera project evidence {work}", flush=True)
    report = {"passed": False, "decoder": args.decoder, "sources": {}}
    try:
        if args.archive:
            manifest = json.loads((args.fixtures / "manifest.json").read_bytes())
            inputs, fixture = {"archive": args.archive}, {}
        else:
            manifest, inputs, fixture = make_fixture(args, work)
        report["fixture"] = fixture
        if args.fixture_only:
            report["passed"] = True
            return 0
        probe = args.probe_exe or build_camera_project_probe(args.build_dir, work)
        report["probeExecutable"] = str(probe)
        (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
        env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
               "VK_LOADER_LAYERS_DISABLE": "~implicit~", "CONTAINER_VIDEO_DECODE": args.decoder}
        env.pop("CONTAINER_VIDEO_DECODE_DEVICE", None)
        env["PATH"] = str(args.ffmpeg.parent) + os.pathsep + env["PATH"]
        flags = ["--hidden", "--validation", "--width", "1720", "--height", "1080", "--msaa", "1",
                 "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
                 "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
        if args.gap_step_only:
            witness = archive_gap_witness(args, inputs["archive"])
            case = report["sources"]["archiveGapSteps"] = {"decoder": args.decoder,
                                                           "expectedRevision": args.expected_revision}
            run_editor(probe, work, "gap-steps", env,
                       [*flags, "--editor-layout", str(work / "gap-layout.ini"),
                        "--review-recovery-dir", str(work / "gap-recovery")],
                       lambda author: verify_archive_gap_steps(author, inputs["archive"], witness, case))
            report["passed"] = True
            return 0
        for source in (inputs if args.source == "both" else (args.source,)):
            case = report["sources"][source] = {"decoder": args.decoder, "expectedRevision": args.expected_revision}
            project = work / f"paused-{source}.vsrproject"
            run_editor(probe, work, source, env, [*flags, "--editor-layout", str(work / f"{source}-layout.ini"),
                       "--review-recovery-dir", str(work / f"{source}-recovery")], lambda author:
                       author_paused_project(author, source, inputs[source], manifest, fixture, project, case))
            case["reopened"] = run_editor(probe, work, source + "-reopened", env,
                [*flags, "--editor-layout", str(work / f"{source}-reopened-layout.ini"),
                 "--review-recovery-dir", str(work / f"{source}-reopened-recovery")],
                lambda author: reopened(author, source, project, case, manifest))
        report["passed"] = True
        return 0
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        write_json(work / "results.json", report)


if __name__ == "__main__":
    raise SystemExit(main())
