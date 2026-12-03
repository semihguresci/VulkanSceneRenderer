#!/usr/bin/env python3
"""Verify occurrence attachments and relative assets through the native editor."""

import argparse
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import mkdtemp

from bim_sensor_camera_runtime_regression import read_exr
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from gltf_sensor_camera_runtime_regression import CHANNELS, run_validated
from keyboard_review_windows_runtime_regression import replace_once
from review_scene_objects_windows_runtime_regression import (
    Author, BIM_NAME, BIM_ORIGIN, CAMERA, IMAGE_COLORS, IMAGE_DIMENSIONS, IMAGE_NAME,
    IMAGE_ORIGIN, IMAGE_PIXELS, LINE_ORIGIN, LINE_VERTICES, MESH_COPY_NAME,
    MESH_COPY_ORIGIN, MESH_NAME, MESH_ORIGIN, RenderWitness, assets, build_probe,
    create_line, fingerprint, fixture_gltf, fixtures, interpolate, near, nodes,
    overlay_image, overlay_line, overlay_point, quad_position, require, translation,
    verify_fixtures, verify_loaded, verify_measurements, viewport_tint, write_json,
)


NOTE_NAME = "Mesh occurrence note"
NOTE_TEXT = "Check copied badge\nRetain this review note"
NOTE_ORIGIN = (-2.32, 0.46, 0.0)
BIM_NOTE_NAME = "BIM occurrence note"
BIM_NOTE_TEXT = "IFC anchor approved\nDimensions in millimetres"
BIM_NOTE_ORIGIN = (-2.20, 1.53, 0.0)
IMAGE_COPY_NAME = "Second reference card"
IMAGE_COPY_ORIGIN = (-1.50, -1.60, 0.0)
IMAGE_COPY_DIMENSIONS = (1.10, 0.6875)
MOVED_ORIGINAL = (-1.19, -0.22, -0.20)
PANEL = "Authored objects"
ATTACH = "Attach to selected occurrence"
REBIND = "Rebind to selected occurrence"
MATCHING = "Relink matching asset"
REVISED = "Use as new revision"


def install_keyboard_observation(code):
    code = replace_once(
        code,
        "      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);",
        "      SendMessageW(native, WM_MOUSEMOVE, 0, location);\n"
        "      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);",
    )
    code = replace_once(
        code,
        '      renderer.requestScreenshot(command_->at("path").get<std::string>());',
        '      renderer.requestScreenshot(command_->at("path").get<std::string>(), command_->value("viewportOnly", false));',
    )
    return replace_once(code, '      result["frame"] = context->FrameCount;', r"""
      const auto root = ImGui::GetMainViewport()->Pos;
      for (const auto* window : context->Windows) {
        if (window->LastFrameActive == context->FrameCount &&
            std::string_view(window->Name).find("##AuthoredObjectList") != std::string_view::npos) {
          result["authoredList"] = {{"center", {window->Pos.x - root.x + window->Size.x * .5f,
                                                  window->Pos.y - root.y + window->Size.y * .5f}},
                                      {"scrollY", window->Scroll.y}, {"scrollMaxY", window->ScrollMax.y}};
          break;
        }
      }
      result["frame"] = context->FrameCount;""")


def observe_view_menu(code):
    for expr, label in [
        ('ImGui::BeginMenu("View")', "View menu"),
        ("ImGui::MenuItem(kReviewSceneObjectWindow, nullptr, reviewSceneObjectControls_.visible())", PANEL),
    ]:
        code = replace_once(code, expr, f'keyboard_review_test::ObserveNativeWidget("{label}", {expr})')
    return code


def fixture_bundle(work):
    paths, fingerprints, seed = fixtures(work)
    verify_fixtures(paths, fingerprints, seed)
    revised = work / "replacement" / paths["mesh"].name
    revised.parent.mkdir()
    fixture_gltf(revised, "Reusable unlit badge", 0.23, (0.03, 0.62, 0.73), (0, 0, 0))
    old_meta = json.loads(paths["mesh"].read_bytes())
    new_meta = json.loads(revised.read_bytes())
    require(old_meta["nodes"] == new_meta["nodes"] and old_meta["meshes"] == new_meta["meshes"],
            "The revised glTF fixture must keep the same node name and local occurrence")
    require(revised.name == paths["mesh"].name and fingerprint(revised) != fingerprints["mesh"],
            "The same-named replacement must be a different mesh revision")
    return paths, fingerprints, seed, revised


def move_owned(source, target, root):
    root = root.resolve(strict=True)
    require(source.resolve(strict=True).is_relative_to(root) and target.resolve().is_relative_to(root),
            "Test moves must stay inside the generated evidence directory")
    require(not target.exists(), f"Refusing to overwrite an existing fixture {target}")
    return source.rename(target)


def asset_row(document, identity):
    return assets(document)[identity]


def row(document, identity):
    return nodes(document)[identity]


def authored_revision(document, identity):
    return row(document, identity).get("attachment")


def status(document, identity):
    return row(document, identity)["attachmentStatus"]


def asset_id(document, identity):
    return row(document, identity)["asset"]


def persisted(path):
    root = json.loads(path.read_bytes())
    require((root["format"], root["version"]) == ("VulkanSceneRendererReviewProject", 11), "Expected native project version 11")
    verify_measurements(root)
    return root


def check_transform(actual, expected, label):
    require(near(actual, expected, tolerance=1e-6), f"{label} changed: expected {expected}, got {actual}")


class AttachmentAuthor(Author):
    def wait_scene(self, label, predicate, timeout=20):
        # A recoverable missing or changed asset is intentional in this test
        # and must not prevent reading the rest of the committed document.
        def find():
            document = self.snapshot()
            return document if "authoredSceneObjects" in document and predicate(document) else None
        return self.editor.wait(label, find, timeout=timeout)

    def reveal_panel(self):
        if self.ui().get("authoredPanel", {}).get("visible"):
            return
        self.click("View menu")
        self.click(PANEL)
        self.editor.wait("authored object inspector", lambda: self.ui().get("authoredPanel", {}).get("visible"))

    def scroll(self, delta):
        panel = self.ui().get("authoredPanel")
        require(panel and panel["visible"], "Authored object inspector isn't visible")
        x, y = panel["position"]
        width, height = panel["size"]
        self.editor.keyboard("wheel", position=[round(x + width * 0.78), round(y + height * 0.72)], delta=delta)

    def scroll_top(self):
        if self.ui().get("authoredPanel", {}).get("scrollY", 0) > 0:
            for _ in range(5):
                position = self.ui()["authoredPanel"]["scrollY"]
                if position <= 1:
                    return
                self.scroll(12)
            require(self.ui()["authoredPanel"]["scrollY"] <= 1, "Could not return the inspector to its first row")

    def reveal_widget(self, name):
        def find():
            state = self.ui()
            if name in state.get("nativeWidgets", {}):
                return True
            panel = state["authoredPanel"]
            if panel["scrollY"] < panel["scrollMaxY"] - 1:
                self.scroll(-4)
            return None
        self.editor.wait(name, find, timeout=16)

    def select(self, name, kind):
        self.scroll_top()
        prefix = f"{name}   ·   {kind.capitalize()}"

        def shown(state):
            return any(label.startswith(prefix) for label in state.get("nativeWidgets", {}))

        state = self.ui()
        if not shown(state):
            collection = state["authoredList"]
            center = [round(value) for value in collection["center"]]
            if collection["scrollY"] > 0:
                self.editor.keyboard("wheel", position=center, delta=16)
            for _ in range(6):
                state = self.ui()
                if shown(state) or state["authoredList"]["scrollY"] >= state["authoredList"]["scrollMaxY"] - 1:
                    break
                self.editor.keyboard("wheel", position=center, delta=-2)
        return super().select(name, kind)

    def pick_model(self, identity):
        def footprint():
            state = self.ui()
            overlay = state.get("authoredOverlay", {}).get("nodes", {})
            return overlay.get(str(identity), {}).get("modelSample")
        x, y = self.editor.wait(f"native rendered model occurrence {identity}", footprint)
        self.editor.keyboard("click", position=[round(x), round(y)])
        picked = self.wait_scene(
            f"native viewport occurrence selection for instance {identity}",
            lambda doc: (doc["authoredSceneObjects"]["selectedAttachmentTarget"] or {}).get("instance") == identity,
        )
        return picked["authoredSceneObjects"]["selectedAttachmentTarget"]

    def bind(self, note, target, *, rebind=False):
        before = self.snapshot()
        world = row(before, note)["worldTransform"]
        self.pick_model(target)
        self.select(row(before, note)["name"], "note")
        label = REBIND if rebind else ATTACH
        self.reveal_widget(label)
        self.click(label)
        after = self.wait(
            f"native {label} for instance {target}",
            lambda doc: status(doc, note) == "Resolved" and (authored_revision(doc, note) or {}).get("instance") == target,
        )
        attached = authored_revision(after, note)
        require(attached["sourceKey"] == asset_id(after, target) and attached["occurrence"], "Viewport bound the wrong source occurrence")
        require(row(after, note)["parent"] is None, "A source attachment was conflated with project ownership")
        check_transform(row(after, note)["worldTransform"], world, "Binding's visible world pose")
        check_transform(attached["fallbackWorld"], world, "Binding's saved fallback pose")
        self.scroll_top()
        return after

    def inspect_replacement(self, name, kind, candidate, matching):
        self.select(name, kind)
        self.reveal_widget("##AuthoredRelinkPath")
        self.enter("##AuthoredRelinkPath", candidate)
        expected = MATCHING if matching else REVISED
        self.reveal_widget(expected)
        require((REVISED if matching else MATCHING) not in self.ui()["nativeWidgets"],
                "The inspector offered the wrong relink action for this file content")
        return expected

    def capture_viewport_without_ui(self, name):
        before = self.ui()
        target = self.editor.work / (name + ".png")
        self.editor.keyboard("screenshot", path=str(target), viewportOnly=True)
        receipt = target.with_suffix(".png.capture.json")
        self.editor.wait("scene-only capture receipt", receipt.is_file, timeout=20)
        capture = json.loads(receipt.read_bytes())
        require(capture["source"] == "viewport" and capture["includesUi"] is False,
                "The native viewport-only path reported UI overlays")
        return RenderWitness(target, before)


def new_models_and_images(author, paths):
    mesh = author.create("model", paths["mesh"])
    author.edit(mesh, name=MESH_NAME, position=MESH_ORIGIN)
    mesh_copy = author.duplicate(mesh)
    author.edit(mesh_copy, name=MESH_COPY_NAME, position=MESH_COPY_ORIGIN)
    bim = author.create("model", paths["bim"])
    author.edit(bim, name=BIM_NAME, position=BIM_ORIGIN)
    image = author.create("image", paths["image"])
    author.edit(image, name=IMAGE_NAME, position=IMAGE_ORIGIN, dimensions=IMAGE_DIMENSIONS)
    image_copy = author.duplicate(image)
    author.edit(image_copy, name=IMAGE_COPY_NAME, position=IMAGE_COPY_ORIGIN, dimensions=IMAGE_COPY_DIMENSIONS)
    return {"mesh": mesh, "meshCopy": mesh_copy, "bim": bim, "image": image, "imageCopy": image_copy}


def new_attached_review(author, paths):
    ids = new_models_and_images(author, paths)
    note = author.create("note")
    author.edit(note, name=NOTE_NAME, position=NOTE_ORIGIN, text=NOTE_TEXT)
    original_occurrence = author.pick_model(ids["mesh"])
    bound = author.bind(note, ids["meshCopy"])
    require(row(bound, ids["mesh"])["graphNode"] != row(bound, ids["meshCopy"])["graphNode"]
            and asset_id(bound, ids["mesh"]) == asset_id(bound, ids["meshCopy"]), "The fixture lost its two runtime source instances")
    require(asset_id(bound, ids["image"]) == asset_id(bound, ids["imageCopy"]), "The two image panels did not share one asset")
    mesh_binding = authored_revision(bound, note)
    require(original_occurrence["instance"] != mesh_binding["instance"]
            and all(original_occurrence[key] == mesh_binding[key] for key in ("sourceKey", "revision", "occurrence")),
            "The two physical viewport picks did not distinguish the same local occurrence in separate instances")
    first_world = row(bound, note)["worldTransform"]
    # Moving the other instance of the same source must not move this note.
    author.select(MESH_NAME, "model")
    other_moved = author.edit(ids["mesh"], position=MOVED_ORIGINAL)
    require(authored_revision(other_moved, note) == mesh_binding, "Moving the other instance changed the attachment identity")
    check_transform(row(other_moved, note)["worldTransform"], first_world, "Note belonging to the other mesh instance")
    ids["meshNote"] = note

    bim_note = author.create("note")
    author.edit(bim_note, name=BIM_NOTE_NAME, position=BIM_NOTE_ORIGIN, text=BIM_NOTE_TEXT)
    author.bind(bim_note, ids["bim"])
    ids["bimNote"] = bim_note
    ids["line"] = create_line(author)
    return ids, author.snapshot()


def check_domain_objects(document, ids, mesh_status, *, images_available):
    require(set(nodes(document)) == set(ids.values()), "Project reopening changed authored node IDs")
    note = row(document, ids["meshNote"])
    bim_note = row(document, ids["bimNote"])
    require(note["text"] == NOTE_TEXT and bim_note["text"] == BIM_NOTE_TEXT, "An attached multiline note lost content")
    require(status(document, ids["meshNote"]) == mesh_status
            and status(document, ids["bimNote"]) == "Resolved", "Asset handling affected the wrong note")
    require(all(row(document, ids[key])["capturePolicy"] == "reviewOverlay"
                for key in ("meshNote", "bimNote", "line", "image", "imageCopy"))
            and all(row(document, ids[key])["capturePolicy"] == "sceneGeometry" for key in ("mesh", "meshCopy", "bim")),
            "Native scene telemetry conflated review-overlay and physical geometry capture policy")
    require(status(document, ids["line"]) == "Free" and authored_revision(document, ids["line"]) is None,
            "The free polyline unexpectedly acquired an attachment")
    require(all(near(actual, expected) for actual, expected in zip(
        row(document, ids["line"])["vertices"], LINE_VERTICES, strict=True)), "Free polyline vertices changed")
    require(near(translation(row(document, ids["line"])["worldTransform"]), LINE_ORIGIN), "Free polyline placement changed")
    image_asset = asset_id(document, ids["image"])
    require(image_asset == asset_id(document, ids["imageCopy"]), "Shared image links split into separate assets")
    image = asset_row(document, image_asset)
    require((image["width"], image["height"]) == IMAGE_PIXELS, "Image dimensions changed with availability")
    availability = "Ready" if images_available else "Missing"
    require(image["status"] == availability, f"The shared image asset reported the wrong availability: {image}")
    for key, placement, dimensions in [
        ("image", IMAGE_ORIGIN, IMAGE_DIMENSIONS),
        ("imageCopy", IMAGE_COPY_ORIGIN, IMAGE_COPY_DIMENSIONS),
    ]:
        image_node = row(document, ids[key])
        require(image_node["runtimeState"] == ("Ready" if images_available else "Unavailable"),
                f"Incorrect runtime availability of {key}: {image_node}")
        require(image_node["assetStatus"] == availability, f"{key} lost the shared asset's diagnosed availability")
        require(near(translation(image_node["worldTransform"]), placement)
                and near(image_node["dimensions"], dimensions), f"Missing or relinked image changed {key} placement")


def check_note_pixels(witness, identity, text):
    overlay = overlay_point(witness, identity)
    require(overlay["text"] == text, "The viewport glyph draw lost exact attachment text")
    first, last = overlay["textBounds"]
    mid = (first[1] + last[1]) / 2
    counts = (
        witness.text_pixels((first[0] + 4, first[1] + 4), (last[0] - 4, mid)),
        witness.text_pixels((first[0] + 4, mid), (last[0] - 4, last[1] - 4)),
    )
    require(min(counts) >= 15, f"The viewport screenshot lacks visible glyphs for {text!r}: {counts}")
    return overlay


def preview(author, label, ids, *, images_available):
    visible = [ids[key] for key in ("meshNote", "bimNote", "line")]
    image_ids = [ids[key] for key in ("image", "imageCopy")]
    missing = ()
    if images_available:
        visible += image_ids
    else:
        missing = tuple(image_ids)
    screenshot = author.capture(label, visible, missing)
    check_note_pixels(screenshot, ids["meshNote"], NOTE_TEXT)
    check_note_pixels(screenshot, ids["bimNote"], BIM_NOTE_TEXT)
    overlay_line(screenshot, ids["line"])
    if images_available:
        overlay_image(screenshot, ids["image"])
        overlay_image(screenshot, ids["imageCopy"])
    return screenshot


def verify_viewport_policy(author, ui, ids):
    scene_only = author.capture_viewport_without_ui("physical-viewport-no-review-overlays")
    for key in ("image", "imageCopy"):
        corners = ui.overlay[str(ids[key])]["quad"]
        patches = [quad_position(corners, x, y) for y in (0.25, 0.75) for x in (0.25, 0.75)]
        require(not any(scene_only.near_color(point, rgb, tolerance=25) for point, rgb in zip(patches, IMAGE_COLORS, strict=True)),
                "A positioned review image leaked into the native viewport-only PNG")
    for key in ("meshNote", "bimNote"):
        note = ui.overlay[str(ids[key])]
        lo, hi = note["textBounds"]
        require(not scene_only.near_color(note["point"], viewport_tint(note["tint"]), tolerance=24),
                "A review note marker leaked into the native viewport-only PNG")
        require(scene_only.text_pixels(lo, hi) <= max(2, ui.text_pixels(lo, hi) // 12),
                "Review note glyphs leaked into the native viewport-only PNG")
    line = ui.overlay[str(ids["line"])]
    require(all(not scene_only.near_color(interpolate(*segment, 0.5), viewport_tint(line["tint"]), tolerance=24)
                for segment in line["lines"]), "A free review line leaked into the native viewport-only PNG")
    for key in ("mesh", "meshCopy", "bim"):
        sample = ui.overlay[str(ids[key])]["modelSample"]
        color = ui.sample(sample)
        require(color[1] > color[0] + 10 and color[2] > color[0] + 15
                and scene_only.near_color(sample, color, tolerance=18),
                f"Physical {key} geometry disappeared with the review overlays")
    return str(scene_only.path)


def check_saved_links(path, ids, before, fingerprints):
    project = persisted(path)
    rows = {item["id"]: item for item in project["sceneObjects"]["nodes"]}
    resources = {item["id"]: item for item in project["sceneObjects"]["assets"]}
    require(set(rows) == set(ids.values()) and len(resources) == 3, "The v11 project changed runtime identity or duplicated an asset")
    for kind in ("mesh", "bim", "image"):
        identity = asset_id(before, ids[kind])
        require(resources[identity]["fingerprint"] == fingerprints[kind]
                and not Path(resources[identity]["path"]).is_absolute(), f"Saved {kind} source is not relative and content-bound")
    for key in ("meshNote", "bimNote"):
        expected = authored_revision(before, ids[key])
        require(rows[ids[key]]["attachment"] == expected, f"The durable {key} locator differs from the native binding")
        require(rows[ids[key]]["localTransform"] == row(before, ids[key])["localTransform"],
                "The saved attached pose was converted to unrelated world coordinates")
    require(not rows[ids["line"]].get("attachment"), "The free polyline was saved as an attachment")
    return project


def save(author, output):
    author.file_dialog("Save Project As menu", output)
    author.editor.wait(f"native project save {output.name}", output.is_file, timeout=25)


def check_complete_relocation(document, ids, bindings, paths, fingerprints):
    check_domain_objects(document, ids, "Resolved", images_available=True)
    for kind in ("mesh", "bim", "image"):
        asset = asset_row(document, asset_id(document, ids[kind]))
        require(Path(asset["path"]).resolve() == paths[kind].resolve() and asset["sha256"] == fingerprints[kind]["sha256"],
                f"The relocated project did not reopen its relative {kind} asset")
    for key in ("meshNote", "bimNote"):
        require(authored_revision(document, ids[key]) == bindings[key], f"Relocation changed {key} occurrence identity")
        check_transform(row(document, ids[key])["worldTransform"], bindings[key]["fallbackWorld"],
                        f"Relocated {key} world placement")


def test_missing_and_relink(author, ids, fixed, old_paths, replacements, baseline):
    note_id = ids["meshNote"]
    bim_note_id = ids["bimNote"]
    note_binding = authored_revision(fixed, note_id)
    bim_binding = authored_revision(fixed, bim_note_id)
    image_identity = asset_id(fixed, ids["image"])
    mesh_identity = asset_id(fixed, ids["meshCopy"])
    initially = author.wait_scene(
        "missing image and authored model tracked independently",
        lambda doc: set(nodes(doc)) == set(ids.values()) and status(doc, note_id) == "Unresolved"
        and status(doc, bim_note_id) == "Resolved"
        and all(row(doc, ids[key])["runtimeState"] == "Unavailable" for key in ("image", "imageCopy", "mesh", "meshCopy")),
        timeout=30,
    )
    check_domain_objects(initially, ids, "Unresolved", images_available=False)
    require(asset_row(initially, mesh_identity)["status"] == "Missing",
            "The missing model was not diagnosed as a missing shared asset")
    require(authored_revision(initially, note_id) == note_binding and authored_revision(initially, bim_note_id) == bim_binding,
            "The missing file changed a saved attachment key")
    check_transform(row(initially, note_id)["localTransform"], row(fixed, note_id)["localTransform"], "Missing source local pose")
    check_transform(row(initially, note_id)["worldTransform"], note_binding["fallbackWorld"], "Missing source world fallback")
    unavailable = preview(author, "missing-shared-image-and-source", ids, images_available=False)

    image_confirm = author.inspect_replacement(IMAGE_NAME, "image", replacements["image"], matching=True)
    before_confirm = author.snapshot()
    require(Path(asset_row(before_confirm, image_identity)["path"]).resolve() == old_paths["image"].resolve(),
            "Inspecting a matching image already changed the project")
    author.click(image_confirm)
    restored = author.wait_scene(
        "both image panels recovered through the single native relink",
        lambda doc: all(row(doc, ids[key])["runtimeState"] == "Ready" for key in ("image", "imageCopy"))
        and Path(asset_row(doc, image_identity)["path"]).resolve() == replacements["image"].resolve(),
    )
    check_domain_objects(restored, ids, "Unresolved", images_available=True)
    require(asset_id(restored, ids["image"]) == image_identity and asset_id(restored, ids["imageCopy"]) == image_identity,
            "Matching image relink replaced an asset ID or split the panels")
    recovered_images = preview(author, "both-image-panels-relinked", ids, images_available=True)

    model_confirm = author.inspect_replacement(MESH_COPY_NAME, "model", replacements["revised"], matching=False)
    inspected = author.snapshot()
    require(Path(asset_row(inspected, mesh_identity)["path"]).resolve() == old_paths["mesh"].resolve()
            and status(inspected, note_id) == "Unresolved" and authored_revision(inspected, note_id) == note_binding,
            "Inspecting a same-named changed model silently attached its occurrence")
    author.click(model_confirm)
    stale = author.wait_scene(
        "explicit new revision leaves the old locator stale",
        lambda doc: status(doc, note_id) == "Stale" and all(
            row(doc, ids[key])["runtimeState"] == "Ready" for key in ("mesh", "meshCopy"))
        and Path(asset_row(doc, mesh_identity)["path"]).resolve() == replacements["revised"].resolve(),
    )
    check_domain_objects(stale, ids, "Stale", images_available=True)
    require(authored_revision(stale, note_id) == note_binding and authored_revision(stale, bim_note_id) == bim_binding,
            "A model revision replacement silently rebound an annotation")
    check_transform(row(stale, note_id)["localTransform"], row(fixed, note_id)["localTransform"], "Stale source local pose")
    check_transform(row(stale, note_id)["worldTransform"], note_binding["fallbackWorld"], "Stale source world fallback")
    stale_preview = preview(author, "revised-model-stale-note-fallback", ids, images_available=True)

    rebound = author.bind(note_id, ids["meshCopy"], rebind=True)
    check_domain_objects(rebound, ids, "Resolved", images_available=True)
    revised_binding = authored_revision(rebound, note_id)
    require(revised_binding["revision"] != note_binding["revision"] and revised_binding["sourceKey"] == note_binding["sourceKey"]
            and revised_binding["instance"] == note_binding["instance"]
            and revised_binding["occurrence"] == note_binding["occurrence"], "Explicit rebind lost same-occurrence identity or revision")
    check_transform(row(rebound, note_id)["localTransform"], row(fixed, note_id)["localTransform"], "World-preserving rebind local pose")
    check_transform(row(rebound, note_id)["worldTransform"], note_binding["fallbackWorld"], "World-preserving rebind visible pose")
    require(authored_revision(rebound, bim_note_id) == bim_binding, "Explicit mesh rebind changed the unrelated BIM locator")
    rebound_preview = preview(author, "explicitly-rebound-note", ids, images_available=True)
    output = baseline.parent / "rebound-review.vsrproject"
    save(author, output)
    final = check_saved_links(output, ids, rebound, {
        "mesh": fingerprint(replacements["revised"]),
        "bim": fingerprint(old_paths["bim"]),
        "image": fingerprint(replacements["image"]),
    })
    previous_rows = {entry["id"]: entry for entry in persisted(baseline)["sceneObjects"]["nodes"]}
    final_rows = {entry["id"]: entry for entry in final["sceneObjects"]["nodes"]}
    for identity in previous_rows.keys() - {note_id}:
        require(previous_rows[identity] == final_rows[identity], f"Relinking unexpectedly changed node {identity}")
    return {
        "saved": str(output), "oldMeshRevision": note_binding["revision"], "reboundMeshRevision": revised_binding["revision"],
        "screenshots": {
            "missing": str(unavailable.path), "imagesRelinked": str(recovered_images.path),
            "stale": str(stale_preview.path), "rebound": str(rebound_preview.path),
        },
        "build": rebound["build"], "gpu": rebound["gpu"],
    }


def run_editor(probe, work, name, env, flags, exercise):
    editor = CaptureEditor(probe, work / name, env, flags)
    try:
        result = exercise(AttachmentAuthor(editor))
        editor.close()
        return result
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def run_native(probe, work, paths, fingerprints, seed, revised):
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {
        **os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
        "VK_LOADER_LAYERS_DISABLE": "~implicit~",
    }
    common = [
        "--hidden", "--validation", "--width", "1440", "--height", "1440", "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
        "--render-technique", "deferred-raster", "--sky", "plain",
        "--asset-cache-dir", str(work / "cache"), "--camera-position", *map(str, CAMERA),
        "--camera-target", "0", "0", "0", "--camera-fov", "43",
    ]
    saved = seed.parent / "portable-review.vsrproject"

    def create(author):
        verify_loaded(author, seed.name, require_objects=False)
        ids, state = new_attached_review(author, paths)
        check_domain_objects(state, ids, "Resolved", images_available=True)
        screen = preview(author, "authored-portable-review", ids, images_available=True)
        no_ui = verify_viewport_policy(author, screen, ids)
        save(author, saved)
        check_saved_links(saved, ids, state, fingerprints)
        return ids, state, {"ui": str(screen.path), "viewportOnly": no_ui}

    ids, authored, captures = run_editor(
        probe, work, "author", env,
        [*common, "--review-project", str(seed), "--review-recovery-dir", str(work / "author-recovery")], create,
    )
    verify_fixtures(paths, fingerprints, seed)
    old_bundle = seed.parent
    moved = move_owned(old_bundle, work / "relocated-project", work)
    paths = {kind: moved / path.relative_to(old_bundle) for kind, path in paths.items()}
    relocated = moved / saved.name
    bindings = {key: authored_revision(authored, ids[key]) for key in ("meshNote", "bimNote")}

    def intact(author):
        author.ui()
        author.file_dialog("Open Project menu", relocated)
        verify_loaded(author, relocated.name, require_objects=True)
        state = author.wait_scene(
            "the intact moved bundle resolves both occurrence bindings",
            lambda doc: set(nodes(doc)) == set(ids.values())
            and all(status(doc, ids[key]) == "Resolved" for key in bindings),
            timeout=30,
        )
        check_complete_relocation(state, ids, bindings, paths, fingerprints)
        screenshot = preview(author, "complete-relocated-review", ids, images_available=True)
        return state, str(screenshot.path)

    moved_state, intact_capture = run_editor(
        probe, work, "relocated-open", env,
        [*common, "--model", str(paths["base"]), "--review-recovery-dir", str(work / "relocated-recovery")], intact,
    )
    exact = moved / "replacements" / "exact"
    changed = moved / "replacements" / "changed"
    exact.mkdir(parents=True)
    changed.mkdir()
    replacements = {
        "image": move_owned(paths["image"], exact / paths["image"].name, work),
        "mesh": move_owned(paths["mesh"], exact / paths["mesh"].name, work),
        "revised": changed / revised.name,
    }
    shutil.copyfile(revised, replacements["revised"])

    def reopen_missing(author):
        verify_loaded(author, relocated.name, require_objects=True)
        author.reveal_panel()
        return test_missing_and_relink(author, ids, moved_state, paths, replacements, relocated)

    relink = run_editor(
        probe, work, "missing-and-relink", env,
        [*common, "--review-project", str(relocated), "--review-recovery-dir", str(work / "missing-recovery")], reopen_missing,
    )
    require(all(
        fingerprint(replacements.get(kind, path)) == fingerprints[kind] for kind, path in paths.items()
    ) and fingerprint(replacements["revised"]) == fingerprint(revised), "The native project changed source asset bytes")
    return {
        "capturePolicy": captures, "relocatedScreenshot": intact_capture, "relocatedProject": str(relocated),
        "objectIds": ids, "sourceFingerprints": fingerprints, "relink": relink,
    }


def calibrated_fixture(work):
    model = work / "calibrated-physical-source.gltf"
    fixture_gltf(model, "Physical panel only", 0.30, (0.03, 0.49, 0.87), (0, 0, -2))
    labels = work / "calibrated-labels.json"
    instance, semantic = 71001, 17
    write_json(labels, {
        "schema": "container.gltf-sensor-labels", "version": 1, "backgroundId": 0,
        "source": {"primary": fingerprint(model), "dependencies": [], "metersPerSourceUnit": 1, "sceneIndex": 0},
        "classes": [{"semanticId": semantic, "name": "Physical panel"}],
        "instances": [{"nodeIndex": 0, "instanceIndex": None, "instanceId": instance, "semanticId": semantic}],
    })
    camera = work / "calibrated-camera.json"
    intrinsics = {
        "width": 96, "height": 72, "fx": 90, "fy": 90, "cx": 48, "cy": 36,
        "nearMeters": 0.1, "farMeters": 12,
    }
    write_json(camera, {
        "schema": "container.sensor-camera", "version": 1, "intrinsics": intrinsics,
        "baseFromCamera": {"xyz": [0, 0, 0]},
    })
    return model, labels, camera, intrinsics, instance, semantic


def calibrated_policy(renderer, work, project):
    model, labels, camera, intrinsics, instance, semantic = calibrated_fixture(work)
    shared = [
        "--hidden", "--no-ui", "--validation", "--render-technique", "deferred-raster", "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ray-query", "--no-ddgi", "--sky", "plain",
        "--sensor-camera", str(camera), "--sensor-gltf-labels", str(labels),
    ]
    negative = work / "rejected-review-project-dataset"
    response = subprocess.run(
        [str(renderer), *shared, "--review-project", str(project), "--sensor-output", str(negative)],
        capture_output=True, timeout=45, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0), check=False,
    )
    output = response.stdout + response.stderr
    (work / "calibrated-review-rejection.log").write_bytes(output)
    require(response.returncode != 0 and not negative.exists()
            and b"--sensor-camera" in output and (b"review" in output.lower() or b"single" in output.lower()),
            f"The calibrated dataset path did not explicitly reject the review project: {output[-400:]!r}")

    physical = work / "calibrated-physical-dataset"
    run_validated(
        renderer, work, ["--model", str(model), *shared, "--sensor-output", str(physical)],
        "calibrated-physical-source",
    )
    dataset = json.loads((physical / "dataset.json").read_bytes())
    frame = physical / "frame-00000000.exr"
    planes = read_exr(frame, expected_channels=CHANNELS, width=intrinsics["width"], height=intrinsics["height"])
    cx, cy = intrinsics["cx"], intrinsics["cy"]
    require(
        {value for scanline in planes["InstanceID"] for value in scanline} == {0, instance}
        and {value for scanline in planes["ClassID"] for value in scanline} == {0, semantic}
        and planes["InstanceID"][cy][cx] == instance and planes["ClassID"][cy][cx] == semantic
        and math.isclose(planes["Z"][cy][cx], 2.0, abs_tol=0.005) and planes["Z"][0][0] == 0,
        "The calibrated frame did not contain exactly physical geometry IDs and metric depth",
    )
    return {"dataset": str(physical / "dataset.json"), "schema": dataset["schema"], "sampleDepthMeters": planes["Z"][cy][cx],
            "instanceId": instance, "semanticId": semantic, "reviewProjectRejected": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--expected-revision")
    parser.add_argument("--fixture-only", action="store_true")
    args = parser.parse_args()
    require(args.fixture_only or args.build_dir is not None, "The native regression requires --build-dir")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="review-attachments-", dir=args.output_dir.resolve()))
    print(f"Native attachment evidence {work}", flush=True)
    paths, fingerprints, seed, revised = fixture_bundle(work)
    if args.fixture_only:
        source, labels, spec, *_ = calibrated_fixture(work)
        result = {"legacyProject": str(seed), "fingerprints": fingerprints, "revisedAsset": str(revised),
                  "calibratedSource": str(source), "calibratedLabels": str(labels), "cameraSpec": str(spec)}
    else:
        directory = args.build_dir.resolve(strict=True)
        probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(
            directory, work, keyboard_probe=install_keyboard_observation, gui_probe=observe_view_menu,
        )
        result = run_native(probe, work, paths, fingerprints, seed, revised)
        if args.expected_revision:
            require(result["relink"]["build"]["revision"] == args.expected_revision, "The native editor did not match the requested revision")
        write_json(work / "editor-results.json", result)
        result["calibratedPolicy"] = calibrated_policy(directory / "VulkanSceneRenderer.exe", work,
                                                       Path(result["relink"]["saved"]))
        result["probeExecutable"] = str(probe)
    write_json(work / "results.json", result)
    print("Portable attachment regression passed", flush=True)


if __name__ == "__main__":
    main()
