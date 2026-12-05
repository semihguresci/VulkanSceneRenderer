"""Verify display aspect or exact seek and reopen in native local video previews."""

import argparse
from fractions import Fraction
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp

from camera_projects_windows_runtime_regression import build_camera_project_probe, set_player_visible, show_player
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from review_attachments_windows_runtime_regression import (
    AttachmentAuthor, PANEL as AUTHORED_OBJECTS, run_editor, save,
)
from review_project_windows_runtime_regression import REPO, verify_validation
from review_scene_objects_windows_runtime_regression import nodes, verify_loaded
from video_review_windows_runtime_regression import capture_chart, make_aspect_clips, measured_aspect


def time_ns(point, base):
    return int(Fraction(point * base["numerator"], base["denominator"]) * 1_000_000_000)


def expect_aspect(quad, dar, *, reversed_bounds):
    edges, bounds = measured_aspect(quad)
    assert math.isclose(edges, dar, rel_tol=.008), (edges, dar, quad)
    expected_bounds = 1 / dar if reversed_bounds else dar
    assert math.isclose(bounds, expected_bounds, rel_tol=.008), (bounds, expected_bounds, quad)
    return {"edgeAspect": edges, "boundsAspect": bounds, "quad": quad}


def exact_seek_cases(clip):
    base = clip["timeBase"]
    first, second = clip["frames"][:2]
    assert base == {"numerator": 1, "denominator": 1_000}, base
    assert (first["frameId"], first["pts"], second["frameId"], second["pts"]) == (0, 120, 1, 160), (first, second)
    return [(160_000_000, second), (159_750_000, first)]


def exercise(editor, recording, manifest, clip, dar, backend, *, seek_cases=()):
    author = AttachmentAuthor(editor)
    workspace = show_player(author)
    workspace.set_sources(True)
    workspace.enter("##CameraRecordingPath", recording)

    def files(document):
        return [tile for tile in document["cameraPlayer"]["tiles"] if tile["source"] == "file" and tile["visible"]]

    start = clip["frames"][0]
    start_ns = time_ns(start["pts"], clip["timeBase"])
    ready = workspace.wait("the recorded file's first frame", lambda doc: any(
        tile["frameTimeNs"] == start_ns for tile in files(doc)), timeout=30)
    tile, = files(ready)
    assert (tile["width"], tile["height"]) == (manifest["width"], manifest["height"]), tile
    assert tile["rotationDegrees"] == clip["rotation"] and tile["decodeHardware"]["backend"] == backend, tile
    assert math.isclose(tile["displayAspectRatio"], dar), tile
    quarter_turn = clip["rotation"] % 180 == 90
    workspace.set_sources(False)

    def visible_tile():
        state = workspace.ui()
        image = state.get("cameraImages", {}).get(str(tile["id"]))
        return state if image and image["fullyVisible"] else None

    state = editor.wait("the complete Camera Player image quad", visible_tile)
    quad = state["cameraImages"][str(tile["id"])]["quad"]
    observed_tile = {**expect_aspect(quad, dar, reversed_bounds=quarter_turn),
                     **capture_chart(editor, state, quad, manifest, start, "camera-player"), "telemetry": tile}
    for request, expected in seek_cases:
        expected_ns = time_ns(expected["pts"], clip["timeBase"])
        workspace.enter(f"##CameraTileTimeNs:{tile['id']}", request)
        settled = workspace.wait(f"Camera Player seek {request} ns settles", lambda doc: any(
            row["id"] == tile["id"] and row["status"] == "Paused"
            and row["requestedTimeNs"] is not None and row["presentedSerial"] > tile["presentedSerial"]
            for row in files(doc)))
        next_tile, = (row for row in files(settled) if row["id"] == tile["id"])
        state = editor.wait("the Camera Player image after seek", visible_tile)
        quad = state["cameraImages"][str(tile["id"])]["quad"]
        pixels = capture_chart(editor, state, quad, manifest, expected, f"camera-player-seek-{request}")
        assert (next_tile["requestedTimeNs"], next_tile["frameTimeNs"]) == (request, expected_ns), next_tile
        observed_tile.setdefault("seeks", []).append({"requestedInputNs": request, "telemetry": next_tile, **pixels})
        tile = next_tile

    workspace.click(f"Place in scene:{tile['id']}")
    placed = author.wait_scene("the positioned recording panel", lambda document:
                               any(node["kind"] == "video" for node in nodes(document).values()))
    panel, = [node for node in nodes(placed).values() if node["kind"] == "video"]
    width, height = panel["dimensions"]
    assert math.isclose(width / height, 1 / dar if quarter_turn else dar, rel_tol=.008), panel
    assert panel["asset"] == tile["assetId"] and panel["capturePolicy"] == "reviewOverlay", panel
    set_player_visible(author, False)

    presented = author.wait_scene("the same frame in the positioned panel", lambda document:
                                  nodes(document)[panel["id"]]["video"]["presentedTimeNs"] == start_ns)
    panel_video = nodes(presented)[panel["id"]]["video"]
    assert (panel_video["frameWidth"], panel_video["frameHeight"]) == (manifest["width"], manifest["height"]), panel_video
    assert panel_video["rotationDegrees"] == clip["rotation"] and math.isclose(panel_video["displayAspectRatio"], dar), panel_video

    def visible_panel():
        state = author.ui()
        marker = state.get("authoredOverlay", {}).get("nodes", {}).get(str(panel["id"]))
        return state if marker and "quad" in marker else None

    state = editor.wait("the actual positioned video image quad", visible_panel, timeout=30)
    quad = state["authoredOverlay"]["nodes"][str(panel["id"])]["quad"]
    observed_panel = {**expect_aspect(quad, dar, reversed_bounds=quarter_turn),
                      **capture_chart(editor, state, quad, manifest, start, "positioned-video"),
                      "worldDimensions": [width, height], "asset": panel["asset"], "telemetry": panel_video}
    for request, expected in seek_cases:
        expected_ns = time_ns(expected["pts"], clip["timeBase"])
        author.reveal_panel()
        author.select(panel["name"], "video")
        author.reveal_widget("##AuthoredVideoTimeNs")
        author.enter("##AuthoredVideoTimeNs", request)

        def settled_panel(document):
            video = nodes(document)[panel["id"]]["video"]
            return (video["positionNs"] == request and video["status"] == "Paused"
                    and video["presentedSerial"] > panel_video["presentedSerial"])

        settled = author.wait_scene(f"positioned video seek {request} ns settles", settled_panel)
        panel_video = nodes(settled)[panel["id"]]["video"]
        author.click("View menu")
        author.click(AUTHORED_OBJECTS)
        editor.wait("the positioned video inspector closes", lambda: not author.ui()["authoredPanel"]["visible"])
        state = editor.wait("the positioned video image after seek", visible_panel)
        quad = state["authoredOverlay"]["nodes"][str(panel["id"])]["quad"]
        pixels = capture_chart(editor, state, quad, manifest, expected, f"positioned-video-seek-{request}")
        assert panel_video["presentedTimeNs"] == expected_ns, panel_video
        observed_panel.setdefault("seeks", []).append({"requestedInputNs": request, "telemetry": panel_video, **pixels})
    return {"cameraPlayer": observed_tile, "positionedVideo": observed_panel}


def save_exact_positions(author, project, request):
    save(author, project)
    document = json.loads(project.read_bytes())
    tile, = document["cameraLayout"]["tiles"]
    panel, = document["sceneObjects"]["nodes"]
    assert tile["source"] == "file" and panel["kind"] == "video" and tile["asset"] == panel["asset"]
    saved = {"project": str(project), "requestedInputNs": request, "asset": tile["asset"],
             "cameraPlayer": {"id": tile["id"], "positionNs": tile["positionNs"]},
             "positionedVideo": {"id": panel["id"], "positionNs": panel["video"]["positionNs"]}}
    assert (tile["positionNs"], panel["video"]["positionNs"]) == (request, request), saved
    return saved


def verify_reopened_positions(author, project, saved, manifest, clip, expected):
    author.file_dialog("Open Project menu", project)
    verify_loaded(author, project.name, require_objects=True)
    request = saved["requestedInputNs"]
    frame_ns = time_ns(expected["pts"], clip["timeBase"])
    panel_id = saved["positionedVideo"]["id"]
    tile_id = saved["cameraPlayer"]["id"]

    def panel_ready(document):
        node = nodes(document).get(panel_id)
        if not node or not node["overlayDrawn"]:
            return False
        video = node["video"]
        return (node["asset"] == saved["asset"] and video["status"] == "Paused"
                and video["positionNs"] == request and video["presentedTimeNs"] == frame_ns)

    panel_state = author.wait_scene("the reopened positioned video at its saved seek", panel_ready, timeout=30)
    set_player_visible(author, False)

    def visible_panel():
        state = author.ui()
        marker = state.get("authoredOverlay", {}).get("nodes", {}).get(str(panel_id))
        return state if marker and "quad" in marker else None

    state = author.editor.wait("the reopened positioned video image", visible_panel)
    quad = state["authoredOverlay"]["nodes"][str(panel_id)]["quad"]
    panel = capture_chart(author.editor, state, quad, manifest, expected, "reopened-positioned-video")
    panel["telemetry"] = nodes(panel_state)[panel_id]["video"]

    workspace = show_player(author)

    def tile_ready(document):
        return any(tile["id"] == tile_id and tile["source"] == "file" and tile["assetId"] == saved["asset"]
                   and tile["status"] == "Paused" and tile["visible"] and tile["requestedTimeNs"] == request
                   and tile["frameTimeNs"] == frame_ns for tile in document["cameraPlayer"]["tiles"])

    tile_state = workspace.wait("the reopened Camera Player at its saved seek", tile_ready, timeout=30)
    tile, = (row for row in tile_state["cameraPlayer"]["tiles"] if row["id"] == tile_id)
    pixels = workspace.capture("reopened-camera-player", {"file": (tile, {expected["frameId"]})})
    return {"cameraPlayer": {"telemetry": tile, **pixels}, "positionedVideo": panel}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for path in ("build-dir", "fixtures", "output-dir"):
        parser.add_argument("--" + path, type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path)
    parser.add_argument("--ffprobe", type=Path)
    parser.add_argument("--ffmpeg-bin", type=Path)
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--decoder", choices=("software", "vulkan"), default="software")
    parser.add_argument("--exact-seek-only", action="store_true", help="Verify exact seeks and saved positions with the original MP4")
    args = parser.parse_args()
    if not args.exact_seek_only and not (args.ffmpeg and args.ffprobe):
        parser.error("aspect verification needs --ffmpeg and --ffprobe")
    fixtures = args.fixtures.resolve(strict=True)
    manifest = json.loads((fixtures / "manifest.json").read_bytes())
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="camera-video-aspect-", dir=args.output_dir.resolve()))
    print(f"Native camera video evidence {work}", flush=True)
    if args.exact_seek_only:
        clip = manifest["clips"]["mp4"]
        dar = manifest["width"] / manifest["height"]
        recording = fixtures / clip["file"]
        independent = clip
        seek_cases = exact_seek_cases(clip)
    else:
        clips = make_aspect_clips(work, fixtures, manifest, args.ffmpeg.resolve(strict=True), args.ffprobe.resolve(strict=True))
        clip, dar, independent = clips["anamorphic-rotated"]
        recording = work / clip["file"]
        seek_cases = ()
    probe = (args.probe_exe.resolve(strict=True) if args.probe_exe else
             build_camera_project_probe(args.build_dir.resolve(strict=True), work))
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~", "CONTAINER_VIDEO_DECODE": args.decoder}
    env.pop("CONTAINER_VIDEO_DECODE_DEVICE", None)
    if args.ffmpeg_bin:
        env["PATH"] = str(args.ffmpeg_bin.resolve(strict=True)) + os.pathsep + env["PATH"]
    flags = ["--hidden", "--validation", "--width", "1720", "--height", "1080", "--msaa", "1",
             "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
             "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
    editor = CaptureEditor(probe, work / "editor", env, [
        *flags, "--editor-layout", str(work / "editor-layout.ini"), "--review-recovery-dir", str(work / "recovery"),
    ])
    project = work / "exact-seek.vsrproject"
    try:
        result = exercise(editor, recording, manifest, clip, dar, args.decoder, seek_cases=seek_cases)
        if seek_cases:
            request, expected = seek_cases[-1]
            result["saved"] = save_exact_positions(AttachmentAuthor(editor), project, request)
        telemetry = editor.work / "build.telemetry.json"
        editor.keyboard("telemetry", path=str(telemetry))
        result["build"] = json.loads(telemetry.read_bytes())["build"]
        if args.expected_revision:
            assert result["build"]["revision"] == args.expected_revision, result["build"]
        editor.close()
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    if seek_cases:
        result["reopened"] = run_editor(probe, work, "reopened", env, [
            *flags, "--editor-layout", str(work / "reopened-layout.ini"),
            "--review-recovery-dir", str(work / "reopened-recovery"),
        ], lambda author: verify_reopened_positions(author, project, result["saved"], manifest, clip, expected))
    result["input"] = independent
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    message = "preserved exact seeks through project reopen" if args.exact_seek_only else "preserved the actual display aspect"
    print(f"Camera Player and positioned video {message}", flush=True)


if __name__ == "__main__":
    main()
