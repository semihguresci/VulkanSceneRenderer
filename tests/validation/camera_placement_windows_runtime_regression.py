"""Replay the docked camera placement tool and verify its count against EXR."""

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path

from gltf_sensor_camera_runtime_regression import (
    CHANNELS, FIRST, OCCLUDER, capture, pose_matrix, read_exr, write_fixture, write_json, write_sidecar, y_up,
)
from keyboard_review_windows_runtime_regression import Editor, build_probe, replace_once


CLEAR = "Clear placement"
BLOCKED = "Blocked placement"
POSITIONS = {CLEAR: (0.0, 1.45, 0.0), BLOCKED: (0.0, 0.0, 0.0)}
LENS_NAME = "Pinhole"
AUTHORED_NAMES = {name: f"{LENS_NAME} ({name})" for name in POSITIONS}
TARGET = FIRST.ids[0]
OCCLUDER_SCALE = (2.5, 2.0, 1.0)
PERSPECTIVE = {"aspectRatio": 1.4, "yfov": 0.85, "znear": 0.1, "zfar": 6.0}


def make_fixture(work):
    model, labels = work / "camera-placement.gltf", work / "camera-placement-labels.json"
    dependencies = write_fixture(model)
    source = json.loads(model.read_bytes())
    assert source["nodes"][2]["mesh"] == 1
    source["nodes"][2]["scale"] = list(OCCLUDER_SCALE)
    source["cameras"] = [{"name": LENS_NAME, "type": "perspective", "perspective": PERSPECTIVE}]
    for name, position in POSITIONS.items():
        source["scenes"][source["scene"]]["nodes"].append(len(source["nodes"]))
        source["nodes"].append({"name": name, "camera": 0, "translation": list(y_up(*position))})
    write_json(model, source)
    write_sidecar(labels, model, dependencies)

    # Both camera bases look along +X. A plane at x projects to a fixed interval
    # in each axis after dividing its offset by x. Check clearance and full
    # cover independently, with margin beyond a subpixel raster boundary.
    def interval(panel, origin, axis, scale=1.0):
        forward = panel.center[0] - origin[0]
        extent = (panel.half_width if axis == 1 else panel.half_height) * scale
        center = panel.center[axis] - origin[axis]
        return ((center - extent) / forward, (center + extent) / forward)

    for axis in (1, 2):
        target_lo, target_hi = interval(FIRST, POSITIONS[BLOCKED], axis)
        near_lo, near_hi = interval(OCCLUDER, POSITIONS[BLOCKED], axis, OCCLUDER_SCALE[axis - 1])
        assert near_lo + 0.04 < target_lo < target_hi < near_hi - 0.04
    clear_target = interval(FIRST, POSITIONS[CLEAR], 1)
    clear_cover = interval(OCCLUDER, POSITIONS[CLEAR], 1, OCCLUDER_SCALE[0])
    assert clear_cover[1] + 0.04 < clear_target[0]
    return model, labels


def observe_widgets(source, widgets):
    for expression, label in widgets.items():
        source = replace_once(source, expression, f"keyboard_review_test::ObserveNativeWidget({label}, {expression})")
    return source


def observe_main_menu(source):
    frame = "  ImGui::NewFrame();\n"
    source = replace_once(source, frame, "  keyboard_review_test::ApplyReplayMousePosition();\n" + frame)
    return observe_widgets(source, {
        'ImGui::BeginMenu("View")': '"View menu"',
        'ImGui::MenuItem(kCameraPlacementWindow, nullptr, cameraPlacementVisible_)': '"Camera Placement"',
    })


def observe_placement(source):
    source = observe_widgets(source, {
        'ImGui::RadioButton("3D overview", !state.cameraView)': '"3D overview"',
        'ImGui::RadioButton("Camera image", state.cameraView)': '"Camera image"',
        'ImGui::BeginCombo("##PlacementActiveCamera", active ? active->name.c_str() : "Select a candidate camera")':
            '"Active camera"',
        'ImGui::Selectable(state.candidates[index].name.c_str(), selected)': '"Select " + state.candidates[index].name',
        'ImGui::BeginCombo("##PlacementAuthoredCamera", "Add authored camera…")': '"Add authored camera"',
        'ImGui::Selectable(camera.name.c_str())': '"Add " + camera.name',
        'ImGui::Checkbox(label.c_str(), &checked)': 'std::to_string(target.instanceId)',
        'ImGui::Button("Evaluate visibility")': '"Evaluate visibility"',
        'ImGui::CollapsingHeader("Files", state.targets.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0)': '"Files"',
        'ImGui::InputTextWithHint(id, "Local file path", &path)': 'id',
        **{f'ImGui::Button("{label}")': f'"{label}"'
           for label in ("Open labels", "Save recipe", "Open recipe", "Export camera spec")},
    })
    source = replace_once(source, "  using Kind = CameraPlacementUiActionKind;\n",
                          "  keyboard_review_test::ObserveCameraPlacement(state);\n  using Kind = CameraPlacementUiActionKind;\n")
    status = '        ImGui::TextWrapped("%s", result->status.c_str());\n'
    return replace_once(source, status, status +
                        "        keyboard_review_test::ObserveCameraPlacementResult(candidate.name, *result);\n")


def exercise(editor, labels, work):
    def state():
        return editor.command("wait", frames=3)

    def observe_panel(action, predicate):
        def accepted(reply):
            panel = reply.get("cameraPlacement")
            if panel and panel["statusIsError"]:
                raise AssertionError(f"{action}: {panel['status']}")
            return panel if panel and predicate(panel) else None
        return editor.observe(action, accepted)

    def click(label, scroll=0):
        if scroll:
            for _ in range(12):
                reply = state()
                if label in reply.get("nativeWidgets", {}):
                    break
                panel = reply["cameraPlacement"]
                editor.command("wheel", position=[round(x) for x in panel["scrollPosition"]], delta=scroll)
        position = editor.observe(label, lambda reply: reply.get("nativeWidgets", {}).get(label))
        editor.command("click", position=[round(x) for x in position])

    def enter_file(field, path):
        click(field, scroll=-3)
        editor.text_focus()
        editor.keys("Ctrl", "A")
        editor.text(path)
        editor.keys("Enter")

    def save(output, field, button):
        enter_file(field, output)
        click(button, scroll=-2)
        editor.wait(output.name, output.is_file)

    click("View menu")
    click("Camera Placement")
    panel = observe_panel("authored cameras in the docked panel",
                          lambda item: set(item["authoredCameras"]) == set(AUTHORED_NAMES.values()))
    assert panel["docked"], panel

    enter_file("##PlacementLabelsPath", labels)
    click("Open labels", scroll=-2)
    observe_panel("verified label file", lambda item: item["status"] == "Label mapping loaded")
    for name in POSITIONS:
        click("Add authored camera", scroll=4)
        click(f"Add {AUTHORED_NAMES[name]}")
        observe_panel(f"added {name}", lambda item: any(camera["name"] == name for camera in item["candidates"]))
    click(str(TARGET), scroll=-2)
    observe_panel("selected repeated target", lambda item: item["selectedTargets"] == [TARGET])

    recipe = work / "saved-camera-placement.json"
    click("Files", scroll=-3)
    save(recipe, "##PlacementRecipePath", "Save recipe")
    doc = json.loads(recipe.read_bytes())
    assert (doc["schema"], doc["version"], doc["targetInstanceIds"]) == ("container.camera-placement", 1, [TARGET]), doc
    assert (recipe.parent / doc["labelPath"]).resolve() == labels.resolve(), doc
    assert len(doc["labelSha256"]) == 64 and len(doc["candidates"]) == 2, doc
    assert [camera["name"] for camera in doc["candidates"]] == list(POSITIONS), doc
    for camera in doc["candidates"]:
        verify_pose(camera["worldFromCamera"], camera["name"])

    click("Open recipe", scroll=-2)
    loaded = observe_panel("restored calibrated candidates and target", lambda item: item["status"] == "Camera recipe loaded")
    assert loaded["selectedTargets"] == [TARGET] and len(loaded["candidates"]) == 2, loaded
    click("3D overview", scroll=4)
    observe_panel("overview", lambda item: not item["cameraView"])
    editor.capture("camera-placement-overview.png")

    comparisons = {}
    for index, name in enumerate(POSITIONS):
        click("Active camera", scroll=4)
        click(f"Select {name}")
        observe_panel(f"selected {name}", lambda item: item["activeCandidate"] == index)
        click("Camera image", scroll=4)
        observe_panel(f"showing {name} camera image", lambda item: item["cameraView"])
        click("Evaluate visibility", scroll=-2)
        result = observe_panel(f"evaluated {name}", lambda item: not item["busy"] and item["candidates"][index]["results"])
        sample, = result["candidates"][index]["results"]
        assert sample["id"] == TARGET, sample
        if name == CLEAR:
            assert sample["pixels"] > 0 and sample["status"] == "Visible", sample
        else:
            assert sample["pixels"] == 0 and sample["status"] == "Occluded", sample

        for _ in range(10):
            panel = state()["cameraPlacement"]
            if {"camera": name, **sample} in panel["visibleResults"]:
                break
            editor.command("wheel", position=[round(x) for x in panel["scrollPosition"]], delta=-2)
        else:
            raise AssertionError(f"The {name} result never appeared in the table: {panel}")
        editor.capture(f"camera-placement-{name.split()[0].lower()}-preview.png")

        spec = work / f"{name.split()[0].lower()}-sensor-camera.json"
        save(spec, "##PlacementSensorPath", "Export camera spec")
        comparisons[name] = (sample, spec)
        click("3D overview", scroll=4)
        observe_panel("returned to 3D overview", lambda item: not item["cameraView"])
    return comparisons


def verify_pose(matrix, camera):
    expected = pose_matrix((POSITIONS[camera], 0.0))
    assert all(math.isclose(actual, reference, abs_tol=2e-6)
               for column, expected_column in zip(matrix, expected, strict=True)
               for actual, reference in zip(column, expected_column, strict=True)), (camera, matrix, expected)


def verify_captures(renderer, work, model, labels, comparisons):
    results = {}
    for name, (preview, spec_path) in comparisons.items():
        spec = json.loads(spec_path.read_bytes())
        assert (spec["schema"], spec["version"]) == ("container.sensor-camera", 1), spec
        assert "worldFromCamera" in spec and "baseFromCamera" not in spec, spec
        verify_pose(spec["worldFromCamera"], name)
        lens = spec["intrinsics"]
        destination = capture(renderer, work, model, labels, spec_path, f"capture-{name.split()[0].lower()}")
        frame = json.loads((destination / "frame-00000000.json").read_bytes())
        assert frame["intrinsics"] == lens, frame
        verify_pose(frame["worldFromCamera"], name)
        planes = read_exr(destination / "frame-00000000.exr", expected_channels=CHANNELS,
                          width=lens["width"], height=lens["height"])
        observed = sum(row.count(TARGET) for row in planes["InstanceID"])
        assert observed == preview["pixels"], (name, preview["pixels"], observed)
        results[name] = {"preview": preview, "capturePixels": observed, "intrinsics": lens}
        del planes
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--generate-only", action="store_true")
    args = parser.parse_args()
    stamp = datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S-%f")
    work = args.output_dir.resolve() / f"camera-placement-{stamp}"
    work.mkdir(parents=True)
    model, labels = make_fixture(work)
    print(f"Camera placement artifacts: {work}", flush=True)
    if args.generate_only:
        return 0
    if os.name != "nt" or args.build_dir is None:
        parser.error("a Windows Ninja Release --build-dir is required for native playback")
    build = args.build_dir.resolve(strict=True)
    renderer = (build / "VulkanSceneRenderer.exe").resolve(strict=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(
        build, work, False, True, observe_main_menu,
        additional_ui_probes=(("GuiManagerCameraPlacement.cpp", observe_placement),))
    editor = Editor(probe, work, ("--model", str(model), "--import-scale", "1", "--no-bloom",
        "--sky-horizon", "0", "0", "0", "--environment-intensity", "0", "--directional-intensity", "0",
        "--bounce-intensity", "0", "--camera-position", "3.4", "2.3", "-0.3", "--camera-target", "0", "0", "-2.3"))
    try:
        comparisons = exercise(editor, labels, work)
        telemetry = work / "camera-placement-telemetry.json"
        editor.command("telemetry", path=str(telemetry))
        build_info = json.loads(telemetry.read_bytes())["build"]
        assert build_info["configuration"] == "Release", build_info
        if args.expected_revision:
            assert build_info["revision"] == args.expected_revision, build_info
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    results = verify_captures(renderer, work, model, labels, comparisons)
    write_json(work / "results.json", {"build": build_info, "targetInstanceId": TARGET, "cameras": results})
    print("PASS native camera placement, saved calibration, and exact preview/capture visibility counts", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
