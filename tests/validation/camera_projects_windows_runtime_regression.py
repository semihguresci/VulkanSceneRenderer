#!/usr/bin/env python3
"""Verify native camera layout and scene video persistence after relocation."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp
import xml.etree.ElementTree as ET

from camera_session_runtime_regression import (
    FRONT_ID, LATE_ID, LATE_OPTICAL_FRAME, NANOSECONDS, REAR_ID, fraction, graceful_recording, index_frames,
    index_tracks, make_fixtures, read_chart, start_ros_fixture,
)
from camera_workspace_windows_runtime_regression import (
    LAYOUT_ACTION, OBSERVATION, PANEL, PANEL_OBSERVATION, Workspace, camera_controls_probe_source,
    frame_at, named_tile, visible_reference,
)
from keyboard_review_windows_runtime_regression import replace_once
from review_attachments_windows_runtime_regression import (
    asset_id, asset_row, authored_revision, calibrated_policy, check_note_pixels,
    check_transform, install_keyboard_observation, move_owned, observe_view_menu, row, run_editor, save,
)
from review_scene_objects_windows_runtime_regression import (
    CAMERA, IMAGE_COLORS, IMAGE_DIMENSIONS, IMAGE_NAME, IMAGE_ORIGIN, MESH_NAME, MESH_ORIGIN, build_probe,
    fingerprint, fixtures, nodes, overlay_image, quad_position, require, verify_loaded, verify_measurements, write_json,
)
from video_pts_fixtures import HEIGHT, PALETTE, WIDTH


NOTE_NAME = "Review note"
NOTE_TEXT = "Wall camera checked\nMeasure the mounting height"
NOTE_ORIGIN = (-2.32, 0.46, 0.0)
VIDEO_NAME = "Wall camera review"
VIDEO_ORIGIN = (-1.10, 1.21, 0.15)
VIDEO_DIMENSIONS = (1.76, 1.76 * HEIGHT / WIDTH)
PRIVATE_PROFILE_MARKER = "local-profile-fixture-only"


@dataclass(frozen=True)
class FrameWitness:
    time_ns: int
    requested_ns: int
    indexed_id: int
    visible_id: int


@dataclass(frozen=True)
class Fixture:
    seed: Path
    sources: dict
    used_fingerprints: dict
    archive: Path
    inventory: dict
    committed_dependencies: dict
    charts_parent: Path
    following: FrameWitness
    independent: FrameWitness
    panel: FrameWitness


def archive_inventory(archive):
    return {path.relative_to(archive).as_posix(): fingerprint(path)
            for path in sorted(archive.rglob("*")) if path.is_file()}


def independent_time(segment, frame):
    # Each stream segment starts at its first PTS. The reader rounds interval boundaries up to whole ns.
    first_pts = segment["frames"][0]["outputPts"]
    return math.ceil((frame["outputPts"] - first_pts) * fraction(segment["timeBase"]) * NANOSECONDS)


def make_fixture(args, work):
    paths, fingerprints, seed = fixtures(work)
    if args.orthographic_viewport:
        project = json.loads(seed.read_bytes())
        viewpoint = ET.fromstring(project["viewpointStateXml"])
        camera = viewpoint.find("PerspectiveCamera")
        camera.tag = "OrthogonalCamera"
        lens = camera.find("FieldOfView")
        lens.tag = "ViewToWorldScale"
        lens.text = "3.0"
        xml = ET.tostring(viewpoint, encoding="unicode")
        project.update(viewpointXml=xml, viewpointStateXml=xml)
        write_json(seed, project)
    witness = args.archive_witness
    if witness is None:
        recorder = argparse.Namespace(**vars(args))
        recorder.output = work / "recording-witness"
        recorder.output.mkdir()
        graceful_recording(recorder, make_fixtures(recorder))
        witness = recorder.output

    recording = json.loads((witness / "complete-inspect.json").read_bytes())
    require(recording["state"] == "complete" and not recording["incompleteTail"], "Use a complete camera archive fixture")
    tracks = index_tracks(recording)
    source_archive = witness / "complete-session"
    archive = seed.parent / "assets" / "recorded-cameras"
    shutil.copytree(source_archive, archive)
    inventory = archive_inventory(archive)
    require(inventory == archive_inventory(source_archive) and "session.json" in inventory, "Session bundle changed during copy")
    committed = {}
    for track in tracks.values():
        for segment in track["segments"]:
            media = Path(track["directory"]) / segment["media"]
            for path in (media, media.with_suffix(".json")):
                key = path.as_posix()
                require(key not in committed and key in inventory, "Archive lost an individually committed source file")
                committed[key] = inventory[key]
    require((witness / "fixtures" / "charts").is_dir(), "The live fixture needs independently generated numbered charts")

    front, rear = tracks[FRONT_ID], tracks[REAR_ID]
    front_entries = [entry for entry in index_frames(front) if entry[1]["sessionNs"] is not None
                     and frame_at(rear, entry[1]["sessionNs"])]
    require(len(front_entries) >= 8 and len(rear["segments"][0]["frames"]) >= 13,
            "The archive has insufficient shared and independent frame positions")
    front_entry = front_entries[5]
    rear_segment = rear["segments"][0]
    cache = {}

    def frames(track, entry, start, requested):
        return FrameWitness(start, requested, entry[1]["frameId"], visible_reference(args, archive, track, entry, cache))

    def independent_seek(index, fraction_divisor):
        frame, next_frame = rear_segment["frames"][index:index + 2]
        start = independent_time(rear_segment, frame)
        end_pts = min(frame["outputPts"] + frame["outputDurationPts"], next_frame["outputPts"])
        end = independent_time(rear_segment, {"outputPts": end_pts})
        requested = start + (end - start) // fraction_divisor
        require(start < requested < end, "The archive fixture needs an interior seek within the recorded frame")
        return frames(rear, (rear_segment, frame), start, requested)

    session_time = front_entry[1]["sessionNs"]
    requested_session_time = session_time
    if args.session_placement_only or args.viewport_placement_only:
        session_end = front_entry[1]["sessionEndNs"]
        requested_session_time = session_time + (session_end - session_time) // 2
        require(session_time < requested_session_time < session_end,
                "The synchronized placement test needs an interior session cursor")
    following = frames(front, front_entry, session_time, requested_session_time)
    independent = independent_seek(5, 3)
    panel = independent_seek(11, 2)
    require(independent.requested_ns != panel.requested_ns and independent.visible_id != panel.visible_id,
            "The rear camera needs different proven frames for the tile and attached scene video")
    return Fixture(seed, paths, fingerprints, archive, inventory, committed, witness / "fixtures", following, independent, panel)


def write_external_camera_profile(work):
    private = work / PRIVATE_PROFILE_MARKER
    private.mkdir()
    profile, snapshot = private / "live-camera-profiles.json", private / "live-private-camera.bin"
    write_json(profile, {"version": 1, "feeds": [{
        "robotId": LATE_ID[0], "cameraId": LATE_ID[1], "source": "ros2", "snapshot": snapshot.name,
        "opticalFrame": LATE_OPTICAL_FRAME, "staleMs": 600,
    }]})
    return profile, snapshot


def persisted(path, fixture, ids, before, archive):
    raw = path.read_bytes()
    document = json.loads(raw)
    require((document["format"], document["version"]) == ("VulkanSceneRendererReviewProject", 12),
            "Expected a native v12 project")
    verify_measurements(document)
    require(all(marker.encode() not in raw for marker in (
        PRIVATE_PROFILE_MARKER, "live-camera-profiles.json", "live-private-camera.bin", "snapshot", "opticalFrame", "rtsp://",
    )), "A portable project serialized local connection configuration")

    objects = document["sceneObjects"]
    saved_nodes = {item["id"]: item for item in objects["nodes"]}
    require(set(saved_nodes) == set(ids.values()), "The portable file changed scene object IDs")
    for label, identity in ids.items():
        live, saved = row(before, identity), saved_nodes[identity]
        require(all(saved[key] == live[key] for key in ("kind", "name", "asset", "text", "dimensions", "localTransform")),
                f"The portable file changed {label} geometry or identity")

    video_asset = saved_nodes[ids["video"]]["asset"]
    video = saved_nodes[ids["video"]]["video"]
    require(video == {"robotId": REAR_ID[0], "cameraId": REAR_ID[1], "positionNs": fixture.panel.requested_ns,
                      "sessionTime": False, "speed": 1, "capturePolicy": "reviewOverlay"},
            "The placed video did not save its requested in-frame cursor and editor-overlay policy")
    require(saved_nodes[ids["video"]]["attachment"] == authored_revision(before, ids["video"])
            and saved_nodes[ids["video"]]["attachment"]["instance"] == ids["model"],
            "The saved video lost its model occurrence locator")

    layout = document["cameraLayout"]
    require(layout["capturePolicy"] == "operatorUi" and layout["sessionAsset"] == video_asset and layout["visible"]
            and layout["columns"] == 3 and layout["sessionPositionNs"] == fixture.following.time_ns,
            "The portable layout did not retain the shared asset, paused cursor, columns and capture policy")
    tiles = {(item["source"], item["robotId"], item["cameraId"]): item for item in layout["tiles"]}
    required = {("archive", *FRONT_ID), ("archive", *REAR_ID), ("live", *LATE_ID)}
    require(len(layout["tiles"]) == 3 and set(tiles) == required, "The portable layout changed camera identities")
    front, rear, live = tiles[("archive", *FRONT_ID)], tiles[("archive", *REAR_ID)], tiles[("live", *LATE_ID)]
    for identity, source, tile in [(FRONT_ID, "archive", front), (REAR_ID, "archive", rear), (LATE_ID, "live", live)]:
        require(tile["id"] == named_tile(before, identity, source)["id"], f"The portable layout reminted {identity}")
    require(front["followSession"] and not rear["followSession"] and not live["followSession"]
            and front["asset"] == rear["asset"] == video_asset and live["asset"] is None
            and rear["positionNs"] == fixture.independent.requested_ns and layout["pinnedTile"] == rear["id"],
            "Live references, independent recording cursor or pin state were not saved")
    require(live == {"id": live["id"], "source": "live", "asset": None, "robotId": LATE_ID[0],
                     "cameraId": LATE_ID[1], "positionNs": 0, "followSession": False, "speed": 1},
            "The live connection was serialized as more than a profile identity")

    model_and_image = {"gltf": "mesh", "image": "image"}
    require({item["kind"] for item in objects["assets"]} == {*model_and_image, "cameraSession"},
            "The source list did not retain exactly one shared recording asset")
    for asset in objects["assets"]:
        path_from_project = Path(asset["path"])
        resolved = (path.parent / path_from_project).resolve()
        require(not path_from_project.is_absolute(), f"{asset['kind']} was not stored relative to the project")
        if asset["kind"] == "cameraSession":
            require(asset["id"] == video_asset and resolved == (archive / "session.json").resolve()
                    and asset["fingerprint"] == fixture.inventory["session.json"], "Session asset identity or manifest hash changed")
            actual = {item["path"]: item["fingerprint"] for item in asset["dependencies"]}
            require(len(actual) == len(asset["dependencies"]) and actual == fixture.committed_dependencies,
                    "Archive segment receipts and media were not content-bound as relative dependencies")
        else:
            key = model_and_image[asset["kind"]]
            require(asset["fingerprint"] == fixture.used_fingerprints[key] == fingerprint(resolved),
                    f"The legacy {key} asset fingerprint changed")
    source, = document["sources"]
    require(not Path(source["path"]).is_absolute() and source["fingerprint"] == fixture.used_fingerprints["base"]
            == fingerprint(path.parent / source["path"]), "The legacy base model lost its portable source fingerprint")
    return document


def frame_visible(tile, expected):
    return (tile and tile["visible"] and tile["frameId"] == expected.indexed_id
            and (tile["width"], tile["height"]) == (WIDTH, HEIGHT))


def independent_active(tile, expected):
    return (frame_visible(tile, expected) and tile["frameTimeNs"] == expected.time_ns
            and tile["requestedTimeNs"] == tile["positionNs"] == expected.requested_ns)


def both_tracks_active(document, fixture):
    front, rear = named_tile(document, FRONT_ID, "archive"), named_tile(document, REAR_ID, "archive")
    return (frame_visible(front, fixture.following) and front["sessionTimeNs"] == fixture.following.time_ns
            and independent_active(rear, fixture.independent))


def editor_video_pixels(witness, panel_id, expected, *, center_error=None):
    quad = witness.overlay[str(panel_id)]["quad"]
    x_span, y_span = math.dist(quad[0], quad[1]), math.dist(quad[0], quad[3])
    require(y_span >= 40 and math.isclose(x_span / y_span, WIDTH / HEIGHT, rel_tol=0.025),
            "The scene video quad distorted the recorded aspect ratio")
    for point in quad:
        x, y = point
        top, bottom = witness.viewport
        require(top[0] <= x < bottom[0] and top[1] <= y < bottom[1], "The scene video quad was clipped")
    if center_error is not None:
        require(center_error <= 2.0, f"The placed video center is {center_error:.2f} px from the viewport center")

    def sample(x, y):
        return witness.sample(quad_position(quad, (x + .5) / WIDTH, (y + .5) / HEIGHT))

    visible = read_chart(sample, witness.path.name, tolerance=30)
    require(visible == expected.visible_id, f"The scene video displayed frame {visible}, expected {expected.visible_id}")
    return quad


def scene_capture(author, name, ids, fixture, *, video_available=True, verify_no_ui=False):
    shown = [identity for label, identity in ids.items() if video_available or label != "video"]
    missing = [] if video_available else [ids["video"]]
    screenshot = author.capture(name, visible=shown, missing=missing)
    image_samples = overlay_image(screenshot, ids["image"])
    check_note_pixels(screenshot, ids["note"], NOTE_TEXT)
    model_sample = screenshot.overlay[str(ids["model"])]["modelSample"]
    color = screenshot.sample(model_sample)
    require(color[1] > color[0] + 10 and color[2] > color[0] + 15, "The original scene model was not drawn")
    result = {"editor": str(screenshot.path)}
    if video_available:
        quad = editor_video_pixels(screenshot, ids["video"], fixture.panel)
        if verify_no_ui:
            scene = author.capture_viewport_without_ui(name + "-scene-only")
            require(scene.near_color(model_sample, color, tolerance=18), "Viewport-only capture lost the scene model")
            require(not any(scene.near_color(point, rgb, tolerance=25) for point, rgb in
                            zip(image_samples, IMAGE_COLORS, strict=True)), "Viewport-only capture included review image pixels")
            for x, y, color in PALETTE[:3]:
                location = quad_position(quad, (x + .5) / WIDTH, (y + .5) / HEIGHT)
                require(not scene.near_color(location, color, tolerance=30), "Viewport-only capture included recorded video pixels")
            result["viewportOnly"] = str(scene.path)
    return result


def build_camera_project_probe(directory, work):
    camera_header = work / "camera_workspace_observation.h"
    camera_header.write_text(OBSERVATION + "\nnamespace camera_workspace_test { inline bool panelRequested{}; }\n",
                             encoding="utf-8")
    camera_reference = f'#include "{camera_header.as_posix()}"'
    common = work / "authored_object_common_observation.h"
    common_reference = f'#include "{common.as_posix()}"'

    def keyboard(code):
        code = install_keyboard_observation(code)
        code = replace_once(code, common_reference, common_reference + "\n" + camera_reference)
        code = replace_once(code, '    } else if (action_ == "diagnostics-size") {',
                            LAYOUT_ACTION + '    } else if (action_ == "diagnostics-size") {')
        return replace_once(code, '      result["frame"] = context->FrameCount;',
                            PANEL_OBSERVATION + '      result["cameraPanelRequested"] = camera_workspace_test::panelRequested;\n'
                            '      result["frame"] = context->FrameCount;')

    def gui(code):
        code = replace_once(code, common_reference, common_reference + "\n" + camera_reference)
        code = replace_once(code, "  if (ImGui::BeginMainMenuBar()) {",
                            "  camera_workspace_test::panelRequested = liveCamerasVisible_;\n"
                            "  if (ImGui::BeginMainMenuBar()) {")
        anchor = 'ImGui::MenuItem("Camera player", nullptr, liveCamerasVisible_)'
        return replace_once(observe_view_menu(code), anchor,
                            f'keyboard_review_test::ObserveNativeWidget("{PANEL}", {anchor})')

    def overlay(code):
        anchor = 'state.displayed[node.id] = "video";'
        return replace_once(code, anchor, anchor + '\n      authored_object_test::quad(node.id, *quad, "");')

    return build_probe(directory, work, keyboard_probe=keyboard, gui_probe=gui, overlay_probe=overlay,
                       extra_sources=[camera_controls_probe_source(f'{common_reference}\n{camera_reference}')])


def set_player_visible(author, desired):
    if author.ui()["cameraPanelRequested"] == desired:
        return
    author.click("View menu")
    author.click(PANEL)
    author.editor.wait("camera player window visibility",
                       lambda: author.ui()["cameraPanelRequested"] == desired)


def show_player(author):
    set_player_visible(author, True)
    workspace = Workspace(author.editor)
    width, height = author.ui()["nativeClientSize"]
    # Keep the native Camera player in the right half to test elsewhere in the viewport.
    author.editor.keyboard("camera-layout", position=[width - 1000, 40], size=[980, height - 90])
    return workspace


def create_scene(author, fixture):
    author.reveal_panel()
    model = author.create("model", fixture.sources["mesh"])
    author.edit(model, name=MESH_NAME, position=MESH_ORIGIN)
    image = author.create("image", fixture.sources["image"])
    author.edit(image, name=IMAGE_NAME, position=IMAGE_ORIGIN, dimensions=IMAGE_DIMENSIONS)
    note = author.create("note")
    author.edit(note, name=NOTE_NAME, position=NOTE_ORIGIN, text=NOTE_TEXT)
    return {"model": model, "image": image, "note": note}


def seek_player(author, workspace, fixture):
    workspace.set_sources(True)
    workspace.enter("##CameraSessionPath", fixture.archive)
    session = workspace.wait("native Camera player loaded the recording session", lambda doc:
                             doc["cameraPlayer"]["session"]["loaded"] and named_tile(doc, LATE_ID, "archive"))
    workspace.set_sources(False)
    survey = named_tile(session, LATE_ID, "archive")["id"]
    workspace.click(f"Remove:{survey}")
    live = workspace.wait("local live camera profile and two recorded camera tiles", lambda doc:
                          doc["cameraPlayer"]["tileCount"] == 3 and named_tile(doc, LATE_ID)
                          and named_tile(doc, LATE_ID)["presentedFrames"] > 0)
    require(named_tile(live, LATE_ID)["status"].casefold().startswith("live"),
            "The configured profile never presented its external live RGB sample")
    workspace.set_columns(2, 3)

    workspace.enter("##CameraGroupTimeNs", fixture.following.time_ns)
    following = workspace.wait("native shared archive cursor", lambda doc:
                               doc["cameraPlayer"]["session"]["cursorNs"] == fixture.following.time_ns
                               and frame_visible(named_tile(doc, FRONT_ID, "archive"), fixture.following))
    rear_id = named_tile(following, REAR_ID, "archive")["id"]
    workspace.click(f"Follow session:{rear_id}")
    workspace.enter(f"##CameraTileTimeNs:{rear_id}", fixture.independent.requested_ns)
    independent = workspace.wait("recorded rear tile retained its seek and presented the indexed frame", lambda doc:
                                  both_tracks_active(doc, fixture)
                                  and not named_tile(doc, REAR_ID, "archive")["followsSession"])
    screenshot = workspace.capture("native-camera-layout-before-save", {
        "front follows session": (named_tile(independent, FRONT_ID, "archive"), {fixture.following.visible_id}),
        "independent rear": (named_tile(independent, REAR_ID, "archive"), {fixture.independent.visible_id}),
    })
    quad = workspace.ui()["cameraImages"][str(rear_id)]["quad"]
    scene_only = author.capture_viewport_without_ui("camera-layout-scene-only")
    for x, y, color in PALETTE[:3]:
        location = quad_position(quad, (x + .5) / WIDTH, (y + .5) / HEIGHT)
        require(not scene_only.near_color(location, color, tolerance=30), "Viewport-only capture included operator camera pixels")
    screenshot["viewportOnly"] = str(scene_only.path)
    return rear_id, screenshot


def author_video(author, workspace, ids, rear_id, fixture):
    workspace.click(f"Place in scene:{rear_id}")
    inserted = author.wait_scene("native Place in scene created a recording panel",
                                 lambda doc: any(item["kind"] == "video" for item in nodes(doc).values()))
    video_id, = [item["id"] for item in nodes(inserted).values() if item["kind"] == "video"]
    ids["video"] = video_id
    set_player_visible(author, False)
    author.reveal_panel()
    author.select(row(inserted, video_id)["name"], "video")
    authored = author.edit(video_id, name=VIDEO_NAME, position=VIDEO_ORIGIN, dimensions=VIDEO_DIMENSIONS)
    world = row(authored, video_id)["worldTransform"]
    picked = author.pick_model(ids["model"])
    author.select(VIDEO_NAME, "video")
    author.reveal_widget("Attach to selected occurrence")
    author.click("Attach to selected occurrence")
    bound = author.wait_scene("scene video attached to the viewport-selected occurrence", lambda doc:
                              row(doc, video_id)["attachmentStatus"] == "Resolved")
    binding = authored_revision(bound, video_id)
    require(all(binding[name] == picked[name] for name in ("instance", "sourceKey", "revision", "occurrence")),
            "The video did not attach to the native viewport-selected model occurrence")
    check_transform(row(bound, video_id)["worldTransform"], world, "Scene video pose after attaching")
    author.reveal_widget("##AuthoredVideoTimeNs")
    author.enter("##AuthoredVideoTimeNs", fixture.panel.requested_ns)
    state = wait_scene_video(author, ids, fixture)
    author.scroll_top()
    return state


def wait_scene_video(author, ids, fixture):
    def ready(doc):
        if ids["video"] not in nodes(doc):
            return False
        panel = row(doc, ids["video"])
        video = panel.get("video") or {}
        return (panel["attachmentStatus"] == "Resolved" and panel["assetStatus"] == "Ready" and panel["overlayDrawn"]
                and video.get("positionNs") == fixture.panel.requested_ns
                and video.get("presentedTimeNs") == fixture.panel.time_ns
                and (video.get("frameWidth"), video.get("frameHeight")) == (WIDTH, HEIGHT))

    state = author.wait_scene("attached scene video presents its saved independent frame", ready, timeout=30)
    panel = row(state, ids["video"])
    require(panel["capturePolicy"] == "reviewOverlay" and panel["video"]["cameraId"] == REAR_ID[1]
            and panel["video"]["robotId"] == REAR_ID[0] and not panel["video"]["sessionTime"],
            "The positioned recording lost its distinct camera identity and editor capture policy")
    return state


def restored_layout(doc, original, fixture, rear_id, *, missing=False):
    player = doc.get("cameraPlayer") or {}
    if player.get("tileCount") != 3 or player.get("columns") != 3 or player.get("pinnedTile") != rear_id:
        return False
    if player["session"]["cursorNs"] != fixture.following.time_ns or player["session"]["playing"]:
        return False
    for identity, source in ((FRONT_ID, "archive"), (REAR_ID, "archive"), (LATE_ID, "live")):
        actual = named_tile(doc, identity, source)
        require(actual and actual["id"] == named_tile(original, identity, source)["id"],
                f"The restored camera layout changed {identity}'s tile ID")
    front, rear, live = named_tile(doc, FRONT_ID, "archive"), named_tile(doc, REAR_ID, "archive"), named_tile(doc, LATE_ID)
    if not (live["status"] == "Disconnected" and live["presentedFrames"] == 0):
        return False
    expected_asset = named_tile(original, REAR_ID, "archive")["assetId"]
    require(front["assetId"] == rear["assetId"] == expected_asset, "Archive tiles no longer share their portable asset")
    if not front["followsSession"] or rear["followsSession"] or rear["positionNs"] != fixture.independent.requested_ns:
        return False
    if missing:
        return (not player["session"]["loaded"] and not front["visible"] and not rear["visible"]
                and all(tile["mediaStatus"] == "Missing" for tile in (front, rear)))
    return player["session"]["loaded"] and independent_active(rear, fixture.independent)


def compare_objects(before, after, ids):
    require(set(nodes(after)) == set(ids.values()), "The relocated project changed authored IDs")
    for label, identity in ids.items():
        old, new = row(before, identity), row(after, identity)
        require(all(old[key] == new[key] for key in ("id", "kind", "name", "asset", "dimensions", "text", "attachment")),
                f"The relocated project changed the {label} identity or attachment")
        for key in ("localTransform", "worldTransform"):
            check_transform(new[key], old[key], f"Relocated {label} {key}")


def capture_layout(workspace, fixture, rear_id, name):
    workspace.click(f"Unpin:{rear_id}")
    state = workspace.wait("both persisted camera tiles render their own saved frame", lambda doc:
                           both_tracks_active(doc, fixture))
    result = workspace.capture(name, {
        "front follows session": (named_tile(state, FRONT_ID, "archive"), {fixture.following.visible_id}),
        "independent rear": (named_tile(state, REAR_ID, "archive"), {fixture.independent.visible_id}),
    })
    workspace.click(f"Pin:{rear_id}")
    return result


def exercise_session_placement(args, work, fixture, open_editor):
    expected = fixture.following
    destination = fixture.seed.parent / "session-camera-placement.vsrproject"

    def wait_following_frame(workspace):
        def ready(document):
            player = document["cameraPlayer"]
            tile = named_tile(document, FRONT_ID, "archive")
            return (player["session"]["cursorNs"] == expected.requested_ns and not player["session"]["playing"]
                    and frame_visible(tile, expected) and tile["followsSession"]
                    and tile["sessionTimeNs"] == expected.time_ns and tile["requestedTimeNs"] == expected.requested_ns)

        state = workspace.wait("the followed frame covering the exact shared session cursor", ready, timeout=30)
        if args.expected_revision:
            require(state["build"]["revision"] == args.expected_revision, f"Unexpected build {state['build']}")
        return named_tile(state, FRONT_ID, "archive")

    def observe_panel(author, panel_id, label, *, initial=False):
        def ready(document):
            panel = nodes(document).get(panel_id)
            return (panel and panel["overlayDrawn"] and panel["video"]["sessionTime"]
                    and panel["video"]["status"] == "Paused" and panel["video"]["presentedTimeNs"] == expected.time_ns)

        state = author.wait_scene("a paused session panel displaying the same covering frame", ready, timeout=30)
        panel = row(state, panel_id)
        require((panel["video"]["robotId"], panel["video"]["cameraId"]) == FRONT_ID,
                "The positioned panel selected a different camera track")
        capture = author.capture(label, visible=[panel_id])
        result = {"positionNs": panel["video"]["positionNs"], "presentedTimeNs": panel["video"]["presentedTimeNs"],
                  "asset": panel["asset"], "image": str(capture.path)}
        if args.viewport_placement_only:
            client_width = capture.pixels.width / capture.scale_x
            quad = capture.overlay[str(panel_id)]["quad"]
            quad_center = quad_position(quad, .5, .5)
            viewport_center = [sum(axis) * .5 for axis in zip(*capture.viewport, strict=True)]
            result.update(quad=quad, viewport=capture.viewport, quadCenter=quad_center, viewportCenter=viewport_center,
                          centerErrorPx=math.dist(quad_center, viewport_center), clientWidth=client_width,
                          localTransform=panel["localTransform"], worldTransform=panel["worldTransform"],
                          dimensions=panel["dimensions"])
            if args.orthographic_viewport:
                result["clipWRow"] = [column[3] for column in state["camera"]["unjitteredViewProjColumns"]]
            write_json(work / f"{label}-geometry.json", result)
            if args.orthographic_viewport:
                require(result["clipWRow"] == [0.0, 0.0, 0.0, 1.0],
                        f"The placed panel was not rendered with the orthographic camera: {result['clipWRow']}")
            require(capture.viewport[1][0] < client_width,
                    "The right dock did not reserve space in the scene viewport")
        editor_video_pixels(capture, panel_id, expected, center_error=result.get("centerErrorPx") if initial else None)
        if args.narrow_viewport:
            require(max(panel["dimensions"]) < 1.59, "The narrow viewport did not scale down the default 1.6 m panel")
        elif args.viewport_placement_only:
            require(math.isclose(max(panel["dimensions"]), 1.6, abs_tol=1e-6),
                    "Centering the panel changed the default size even though the full image fits")
        return result

    def place(author):
        verify_loaded(author, fixture.seed.name, require_objects=False)
        workspace = show_player(author)
        workspace.set_sources(True)
        workspace.enter("##CameraSessionPath", fixture.archive)
        loaded = workspace.wait("the synchronized recording is loaded", lambda document:
                                document["cameraPlayer"]["session"]["loaded"]
                                and named_tile(document, FRONT_ID, "archive"), timeout=30)
        workspace.set_sources(False)
        tile_id = named_tile(loaded, FRONT_ID, "archive")["id"]
        workspace.click(f"Pin:{tile_id}")
        workspace.enter("##CameraGroupTimeNs", expected.requested_ns)
        tile = wait_following_frame(workspace)
        source = workspace.capture("followed-session-source", {"front": (tile, {expected.visible_id})})
        workspace.click(f"Place in scene:{tile_id}")
        state = author.wait_scene("native Place in scene created the followed recording panel", lambda document:
                                  any(item["kind"] == "video" for item in nodes(document).values()))
        panel_id, = [item["id"] for item in nodes(state).values() if item["kind"] == "video"]
        placed = row(state, panel_id)
        placed_position = placed["video"]["positionNs"]
        set_player_visible(author, False)
        if not args.viewport_placement_only:
            author.reveal_panel()
            author.select(placed["name"], "video")
            author.edit(panel_id, name=VIDEO_NAME, position=VIDEO_ORIGIN, dimensions=VIDEO_DIMENSIONS)
        panel = observe_panel(author, panel_id, "placed-session-frame", initial=True)
        require(panel["positionNs"] == placed_position, "The panel position changed after initial placement")
        save(author, destination)
        return panel_id, tile, source, panel

    panel_id, original_tile, source, authored = open_editor("session-placement", fixture.seed, place)
    manifest = json.loads(destination.read_bytes())
    persisted_panel, = (item for item in manifest["sceneObjects"]["nodes"] if item["id"] == panel_id)
    require(persisted_panel["video"]["sessionTime"] and persisted_panel["asset"] == original_tile["assetId"]
            and manifest["cameraLayout"]["sessionPositionNs"] == expected.requested_ns,
            "The saved project changed the followed source or group cursor")

    def reopen(author):
        verify_loaded(author, destination.name, require_objects=True)
        if args.viewport_placement_only:
            author.reveal_panel()
        panel = observe_panel(author, panel_id, "reopened-session-frame")
        tile = wait_following_frame(show_player(author))
        require(tile["id"] == original_tile["id"] and panel["asset"] == authored["asset"],
                "The saved project changed the followed tile or positioned panel asset")
        return panel

    reopened = open_editor("session-placement-reopened", destination, reopen)
    if args.viewport_placement_only:
        for panel in (persisted_panel, reopened):
            check_transform(panel["localTransform"], authored["localTransform"], "Saved camera panel transform")
            require(panel["dimensions"] == authored["dimensions"], "Saving and reopening changed the camera panel dimensions")
        check_transform(reopened["worldTransform"], authored["worldTransform"], "Reopened camera panel world transform")
    positions = {"authored": authored["positionNs"], "saved": persisted_panel["video"]["positionNs"],
                 "reopened": reopened["positionNs"]}
    report = {"project": str(destination), "source": source, "authored": authored, "reopened": reopened,
              "expectedPositionNs": expected.requested_ns, "positionsNs": positions}
    write_json(work / "session-placement-witness.json", report)
    require(all(position == expected.requested_ns for position in positions.values()),
            f"Panel snapped to its image timestamp: expected cursor {expected.requested_ns} ns, got {positions}")
    return report


def session_detach_cases(recording, fixture):
    def media_times(track):
        frames = {}
        segment_start = 0
        for segment in track["segments"]:
            for frame in segment["frames"]:
                end = {"outputPts": frame["outputPts"] + frame["outputDurationPts"]}
                frames[frame["frameId"]] = (segment_start + independent_time(segment, frame),
                                            segment_start + independent_time(segment, end))
            segment_start = frames[segment["frames"][-1]["frameId"]][1]
        return frames, segment_start

    tracks = index_tracks(recording)
    front, rear = tracks[FRONT_ID], tracks[REAR_ID]
    front_media, _ = media_times(front)
    _, rear_media_end = media_times(rear)
    _, interior = frame_at(front, fixture.following.time_ns)
    start, end = interior["sessionNs"], interior["sessionEndNs"]
    cursor = start + (end - start) // 2
    media_start, media_end = front_media[interior["frameId"]]
    media_cursor = media_start + (cursor - start) * (media_end - media_start) // (end - start)
    require(start < cursor < end and media_start < media_cursor < media_end,
            "The detach test needs a strict interior cursor in both clocks")

    disconnect = max((gap for gap in front["gaps"] if gap["reason"] == "disconnected"),
                     key=lambda gap: gap["endNs"] - gap["startNs"])
    gap_cursor = (disconnect["startNs"] + disconnect["endNs"]) // 2
    _, previous = frame_at(front, disconnect["startNs"] - 1)
    _, successor = frame_at(front, disconnect["endNs"])
    seam = front_media[successor["frameId"]][0]
    require(frame_at(front, gap_cursor) is None and front_media[previous["frameId"]][1] == seam,
            "The detach test needs a session gap that collapses to a seam in the media timeline")

    rear_end = max(frame["sessionEndNs"] for _, frame in index_frames(rear) if frame["sessionEndNs"] is not None)
    require(frame_at(rear, rear_end) is None and frame_at(front, rear_end) is not None,
            "The rear track must end while the group timeline is still available")
    return {
        "interior": {"track": FRONT_ID, "sessionNs": cursor, "beforeFrameId": interior["frameId"],
                     "mediaNs": media_cursor, "frameId": interior["frameId"], "status": "Paused"},
        "disconnect": {"track": FRONT_ID, "sessionNs": gap_cursor, "beforeFrameId": None,
                       "beforeStatus": "Gap", "mediaNs": seam, "frameId": successor["frameId"], "status": "Paused"},
        "ended": {"track": REAR_ID, "sessionNs": rear_end, "beforeFrameId": None, "beforeStatus": "Track ended",
                  "mediaNs": rear_media_end, "frameId": None, "status": "Ended"},
    }


def exercise_session_detachment(args, work, fixture, open_editor):
    witness = args.archive_witness or work / "recording-witness"
    recording = json.loads((witness / "complete-inspect.json").read_bytes())
    cases = session_detach_cases(recording, fixture)
    path = work / "session-detach-witness.json"

    def detach(author):
        verify_loaded(author, fixture.seed.name, require_objects=False)
        workspace = show_player(author)
        workspace.set_sources(True)
        workspace.enter("##CameraSessionPath", fixture.archive)
        loaded = workspace.wait("the mapped archive session is loaded", lambda document:
                                document["cameraPlayer"]["session"]["loaded"]
                                and all(named_tile(document, track, "archive") for track in (FRONT_ID, REAR_ID)), timeout=30)
        workspace.set_sources(False)
        if args.expected_revision:
            require(loaded["build"]["revision"] == args.expected_revision, f"Unexpected build {loaded['build']}")
        report = {"build": loaded["build"], "cases": {}}
        failures = []

        for name, expected in cases.items():
            def tile(document):
                return named_tile(document, expected["track"], "archive")

            def at_shared_position(document):
                current = tile(document)
                group = document["cameraPlayer"]["session"]
                return (not group["playing"] and group["cursorNs"] == expected["sessionNs"] and current["followsSession"]
                        and current["requestedTimeNs"] == expected["sessionNs"]
                        and current["frameId"] == expected["beforeFrameId"]
                        and current["visible"] == (expected["beforeFrameId"] is not None)
                        and ("beforeStatus" not in expected or current["status"] == expected["beforeStatus"]))

            current = tile(workspace.observe())
            widget = f"Follow session:{current['id']}"
            if not current["followsSession"]:
                workspace.click(widget)
            workspace.enter("##CameraGroupTimeNs", expected["sessionNs"])
            before = workspace.wait(f"shared {name} cursor before detachment", at_shared_position)
            report["cases"][name] = {"expected": expected, "before": tile(before)}
            write_json(path, report)
            workspace.click(widget)
            after = workspace.wait(f"the independent {name} cursor", lambda document:
                                   not tile(document)["followsSession"] and not tile(document)["playing"]
                                   and tile(document)["status"] in {"Paused", "Ended"}
                                   and tile(document)["requestedTimeNs"] is not None
                                   and tile(document)["requestedTimeNs"] == tile(document)["positionNs"])
            actual = tile(after)
            group = after["cameraPlayer"]["session"]
            report["cases"][name].update(after=actual, sharedCursorAfterNs=group["cursorNs"])
            write_json(path, report)
            if (actual["requestedTimeNs"] != expected["mediaNs"] or actual["frameId"] != expected["frameId"]
                    or actual["status"] != expected["status"] or actual["visible"] != (expected["frameId"] is not None)
                    or group["cursorNs"] != expected["sessionNs"] or group["playing"]):
                failures.append(f"{name}: expected media time {expected['mediaNs']} ns, frame {expected['frameId']}, "
                                f"status {expected['status']}; observed {actual['requestedTimeNs']} ns, "
                                f"frame {actual['frameId']}, status {actual['status']}, group {group}")

        require(not failures, "\n".join(failures))
        return report

    return open_editor("session-detach", fixture.seed, detach)


def exercise(args, probe, work, fixture, profile):
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    width = "1280" if args.narrow_viewport else "1720"
    common = [
        "--hidden", "--validation", "--width", width, "--height", "1640", "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
        "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
        "--camera-position", *map(str, CAMERA), "--camera-target", "0", "0", "0", "--camera-fov", "43",
    ]
    destination = fixture.seed.parent / "portable-cameras.vsrproject"

    def open_editor(label, project, operation, *, use_external_profile=False, startup_model=None):
        options = [*common, "--review-recovery-dir", str(work / f"{label}-recovery")]
        options.extend(["--model", str(startup_model)] if startup_model else ["--review-project", str(project)])
        if use_external_profile:
            options.extend(["--live-cameras", str(profile)])
        return run_editor(probe, work, label, env, options, operation)

    if args.session_placement_only or args.viewport_placement_only:
        return exercise_session_placement(args, work, fixture, open_editor)
    if args.session_detach_only:
        return exercise_session_detachment(args, work, fixture, open_editor)

    def author_project(author):
        verify_loaded(author, fixture.seed.name, require_objects=False)
        set_player_visible(author, False)
        ids = create_scene(author, fixture)
        workspace = show_player(author)
        rear_id, layout_image = seek_player(author, workspace, fixture)
        author_video(author, workspace, ids, rear_id, fixture)
        scene = scene_capture(author, "positioned-recorded-video", ids, fixture, verify_no_ui=True)
        workspace = show_player(author)
        workspace.click(f"Pin:{rear_id}")
        original = workspace.wait("native saved layout pinned its independent rear tile", lambda doc:
                                  doc["cameraPlayer"]["pinnedTile"] == rear_id
                                  and independent_active(named_tile(doc, REAR_ID, "archive"), fixture.independent))
        save(author, destination)
        original_doc = persisted(destination, fixture, ids, original, fixture.archive)
        return ids, rear_id, original, original_doc, {"layout": layout_image, "scene": scene}

    ids, rear_id, original, original_doc, captures = open_editor(
        "author", fixture.seed, author_project, use_external_profile=True,
    )
    if args.expected_revision:
        require(original["build"]["revision"] == args.expected_revision,
                f"Expected {args.expected_revision} but captured {original['build']['revision']}")

    bundle = move_owned(fixture.seed.parent, work / "relocated-project", work)
    portable = bundle / destination.name
    archive = bundle / fixture.archive.relative_to(fixture.seed.parent)
    require(archive_inventory(archive) == fixture.inventory, "Moving the complete bundle changed recording bytes")

    def open_relocated(author):
        author.file_dialog("Open Project menu", portable)
        verify_loaded(author, portable.name, require_objects=True)
        author.editor.wait("saved Camera player visibility", lambda: author.ui()["cameraPanelRequested"])
        workspace = show_player(author)
        workspace.wait("restored camera layout and disconnected live profile", lambda doc:
                       restored_layout(doc, original, fixture, rear_id))
        layout = capture_layout(workspace, fixture, rear_id, "relocated-independent-cameras")
        set_player_visible(author, False)
        video_state = wait_scene_video(author, ids, fixture)
        compare_objects(original, video_state, ids)
        scene = scene_capture(author, "relocated-attached-review", ids, fixture)
        return {"layout": layout, "scene": scene}

    relocated = open_editor("relocated", portable, open_relocated,
                            startup_model=bundle / fixture.sources["base"].relative_to(fixture.seed.parent))
    relink_target = bundle / "relinked-media" / archive.name
    relink_target.parent.mkdir()
    move_owned(archive, relink_target, work)

    def relink_missing(author):
        verify_loaded(author, portable.name, require_objects=True)
        workspace = show_player(author)
        workspace.wait("both archive identities remain as missing-media placeholders", lambda doc:
                       restored_layout(doc, original, fixture, rear_id, missing=True))
        set_player_visible(author, False)
        video = author.wait_scene("missing recording suppresses only the video texture", lambda doc:
                                  row(doc, ids["video"])["assetStatus"] == "Missing"
                                  and row(doc, ids["video"])["video"]["positionNs"] == fixture.panel.requested_ns
                                  and not row(doc, ids["video"])["overlayDrawn"])
        compare_objects(original, video, ids)
        missing_capture = scene_capture(author, "missing-recording-video", ids, fixture, video_available=False)
        author.reveal_panel()
        confirm = author.inspect_replacement(VIDEO_NAME, "video", relink_target, matching=True)
        author.click(confirm)
        state = wait_scene_video(author, ids, fixture)
        compare_objects(original, state, ids)
        restored_asset = asset_row(state, asset_id(state, ids["video"]))
        require(Path(restored_asset["path"]).resolve() == (relink_target / "session.json").resolve(),
                "Matching relink did not update the shared recording path")
        scene = scene_capture(author, "relinked-attached-video", ids, fixture)
        workspace = show_player(author)
        state = workspace.wait("single matching relink restored both camera tiles", lambda doc:
                               restored_layout(doc, original, fixture, rear_id))
        layout = capture_layout(workspace, fixture, rear_id, "relinked-independent-cameras")
        final = bundle / "relinked-cameras.vsrproject"
        save(author, final)
        final_doc = persisted(final, fixture, ids, state, relink_target)
        require(final_doc["sceneObjects"]["nodes"] == original_doc["sceneObjects"]["nodes"]
                and final_doc["cameraLayout"] == original_doc["cameraLayout"],
                "Relinking matching media changed the portable scene records or the saved camera layout")
        require(archive_inventory(relink_target) == fixture.inventory, "Opening or relinking the archive changed source bytes")
        return {"project": str(final), "missing": missing_capture, "layout": layout, "scene": scene}

    relink = open_editor("missing-and-relink", portable, relink_missing)
    return {"build": original["build"], "gpu": original["gpu"], "objectIds": ids,
            "created": captures, "relocatedProject": str(portable), "relocated": relocated, "relink": relink}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ("build-dir", "output-dir", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + label, type=Path, required=True)
    parser.add_argument("--archive-witness", type=Path, help="Reuse a complete camera_session_runtime_regression.py output")
    parser.add_argument("--mediamtx", type=Path, help="Record the fixture when --archive-witness is omitted")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--expected-revision")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--fixture-only", action="store_true", help="Verify archive bytes and independent frame IDs without Vulkan")
    focused.add_argument("--session-placement-only", action="store_true",
                         help="Check the exact shared session cursor when placing and reopening video")
    focused.add_argument("--session-detach-only", action="store_true",
                         help="Check the independent playback position when a camera stops following the session")
    focused.add_argument("--viewport-placement-only", action="store_true",
                         help="Check that a newly placed video panel fits within the docked scene viewport")
    placement = parser.add_mutually_exclusive_group()
    placement.add_argument("--narrow-viewport", action="store_true",
                           help="Force the panel to scale down in the viewport placement check")
    placement.add_argument("--orthographic-viewport", action="store_true",
                           help="Run the viewport placement check with a restored orthographic camera")
    args = parser.parse_args()
    if (args.narrow_viewport or args.orthographic_viewport) and not args.viewport_placement_only:
        parser.error("--narrow-viewport and --orthographic-viewport require --viewport-placement-only")
    require(args.archive_witness or args.mediamtx, "Provide --archive-witness or a loopback --mediamtx executable")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.build_dir = args.build_dir.resolve(strict=True)
    args.renderer = (args.build_dir / "VulkanSceneRenderer.exe").resolve(strict=True)
    for name in ("ffmpeg", "ffprobe", "mediamtx", "archive_witness", "probe_exe"):
        path = getattr(args, name)
        if path is not None:
            setattr(args, name, path.resolve(strict=True))
    work = Path(mkdtemp(prefix="camera-projects-", dir=args.output_dir.resolve()))
    print(f"Native camera project evidence {work}", flush=True)
    fixture = make_fixture(args, work)
    evidence = {"fixture": {"archiveFileCount": len(fixture.inventory),
                            "committedDependencyCount": len(fixture.committed_dependencies),
                            "following": vars(fixture.following), "independent": vars(fixture.independent),
                            "panel": vars(fixture.panel)}}
    if args.session_detach_only or args.session_placement_only or args.viewport_placement_only:
        probe = args.probe_exe or build_camera_project_probe(args.build_dir, work)
        lane = "sessionDetach" if args.session_detach_only else (
            "viewportPlacement" if args.viewport_placement_only else "sessionPlacement")
        evidence[lane] = exercise(args, probe, work, fixture, None)
        evidence["probeExecutable"] = str(probe)
    elif not args.fixture_only:
        probe = args.probe_exe or build_camera_project_probe(args.build_dir, work)
        profile, snapshot = write_external_camera_profile(work)
        with ExitStack() as stack:
            stop, live_results = start_ros_fixture(stack, snapshot, fixture.charts_parent)
            native = exercise(args, probe, work, fixture, profile)
            stop.set()
            require(live_results.result(timeout=3) > 0, "The configured profile never published a snapshot")
        evidence.update(native)
        evidence["probeExecutable"] = str(probe)
        write_json(work / "editor-results.json", evidence)
        evidence["calibratedPolicy"] = calibrated_policy(args.renderer, work, Path(native["relink"]["project"]))
    write_json(work / "results.json", evidence)
    print("Portable camera project regression passed", flush=True)


if __name__ == "__main__":
    main()
