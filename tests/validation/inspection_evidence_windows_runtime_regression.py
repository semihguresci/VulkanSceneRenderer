#!/usr/bin/env python3
"""Verify native inspection queries and their explicitly linked robot evidence."""

import argparse
from dataclasses import dataclass
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp
import time

from camera_projects_windows_runtime_regression import archive_inventory, independent_time
from camera_session_runtime_regression import FRONT_ID, LATE_ID, graceful_recording, index_frames, index_tracks, make_fixtures as recording_fixtures
from camera_workspace_windows_runtime_regression import Workspace, build_probe as camera_probe, visible_reference
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import replace_once
from review_project_windows_runtime_regression import CAMERA, FIXTURES, REPO, make_fixtures as ruler_fixtures
from review_scene_objects_windows_runtime_regression import VIEWPOINT_XML, fingerprint, require, write_json


PANEL = "Assistant Surfaces"
TAB = "Inspection"
OUT = "Bracket width out of tolerance"
STALE = "Retired bracket dimension"
GAP = "Bracket observation during a recording gap"
UNSYNC = "Survey camera on an unmapped clock"
INDEPENDENT = "Survey camera independent media observation"
UNLINKED = "Other bracket without a camera link"
ASSET = "inspection-recordings"
SOURCE_OCCURRENCE = 1
OTHER_OCCURRENCE = 2
LOCAL_FACE = [[0.75, 0.75, 0], [1.25, 0.75, 0], [1, 1.5, 0]]

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace inspection_evidence_test {
inline nlohmann::json result;
inline int frame{};
inline std::uint32_t selectedMeasurement{};
}
"""

SUPERSESSION_GATE = r'''
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
namespace inspection_evidence_supersession_test {
thread_local bool heldRestore{};
void holdFirstRestore() {
  const auto* directory = std::getenv("CONTAINER_TEST_EVIDENCE_RESTORE_GATE_DIR");
  if (!directory || !*directory) return;
  static std::atomic_flag claimed = ATOMIC_FLAG_INIT;
  if (claimed.test_and_set()) return;
  heldRestore = true;
  const std::filesystem::path root(directory);
  {
    std::ofstream out(root / "entered.tmp", std::ios::binary);
    out << "{\"phase\":\"playback-restore\",\"threadId\":\"" << std::this_thread::get_id() << "\"}\n";
  }
  std::filesystem::rename(root / "entered.tmp", root / "entered.json");
  // Only the copied native TU holds this one Restore worker. The test always
  // releases it, and the deadline also bounds an interrupted test process.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  bool released = false;
  while (!(released = std::filesystem::is_regular_file(root / "release")) &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  {
    std::ofstream out(root / "exited.tmp", std::ios::binary);
    out << "{\"released\":" << (released ? "true" : "false") << "}\n";
  }
  std::filesystem::rename(root / "exited.tmp", root / "exited.json");
}
void completedFirstRestore() {
  if (!heldRestore) return;
  const std::filesystem::path root(std::getenv("CONTAINER_TEST_EVIDENCE_RESTORE_GATE_DIR"));
  {
    std::ofstream out(root / "completed.tmp", std::ios::binary);
    out << "{\"phase\":\"restore-complete\"}\n";
  }
  std::filesystem::rename(root / "completed.tmp", root / "completed.json");
}
}
'''

INSPECTION_LAYOUT = r"""
    } else if (action_ == "inspection-layout" && frame_ == 0) {
      auto* panel = ImGui::FindWindowByName("Assistant Surfaces");
      if (!panel) throw std::runtime_error("The inspection test needs an open Assistant Surfaces window");
      if (panel->DockId)
        ImGui::DockContextProcessUndockWindow(ImGui::GetCurrentContext(), panel);
      const auto size = command_->at("size").get<std::array<float, 2>>();
      const auto position = command_->at("position").get<std::array<float, 2>>();
      const auto origin = ImGui::GetMainViewport()->Pos;
      ImGui::SetWindowSize("Assistant Surfaces", {size[0], size[1]});
      ImGui::SetWindowPos("Assistant Surfaces", {origin.x + position[0], origin.y + position[1]});
      ImGui::SetWindowFocus("Assistant Surfaces");
"""

INSPECTION_RESULT = r"""
namespace inspection_evidence_test {
using namespace container;
using Json = nlohmann::json;

template<class T> Json nullable(const std::optional<T>& value) {
  return value ? Json(*value) : Json(nullptr);
}

Json fingerprint(const util::ContentFingerprint& value) {
  return {{"sha256", value.digest}, {"byteSize", value.byteSize}};
}

void lists(const ui::ReviewInspectionEvidenceResults& results) {
  frame = ImGui::GetFrameCount();
  result = {{"rows", Json::array()}};
  for (const auto& row : results.rows) {
    const auto& evaluation = row.evaluation;
    result["rows"].push_back({{"id", row.id}, {"name", row.name}, {"unit", util::InspectionUnitLabel(row.unit)},
        {"measurementId", nullable(row.measurementId)},
        {"measurementStatus", row.measurementStatus ? Json(util::ReviewMeasurementStatusLabel(*row.measurementStatus)) : Json(nullptr)},
        {"outcome", util::InspectionOutcomeLabel(evaluation.outcome)},
        {"reason", util::InspectionIndeterminateReasonLabel(evaluation.reason)},
        {"measured", nullable(evaluation.measured)},
        {"lowerLimit", nullable(evaluation.lowerLimit)}, {"upperLimit", nullable(evaluation.upperLimit)}});
  }
}

std::string_view status(ui::ReviewInspectionCameraStatus value) {
  using Camera = ui::ReviewInspectionCameraStatus;
  switch (value) {
    case Camera::Loading: return "loading";
    case Camera::Missing: return "missing";
    case Camera::Changed: return "changed";
    case Camera::Unavailable: return "unavailable";
    case Camera::Unsynchronized: return "unsynchronized";
    case Camera::Gap: return "gap";
    case Camera::Outside: return "outside";
    case Camera::Available: return "available";
  }
  return "";
}

void details(std::uint32_t id, const ui::ReviewInspectionEvidenceDetail& detail) {
  auto& json = result["detail"];
  json = {{"id", id}, {"measurementId", nullable(detail.measurementId)}, {"measurementName", detail.measurementName},
      {"recordedValue", nullable(detail.recordedValue)}, {"recordedUnit", detail.recordedUnit},
      {"revisions", Json::array()}, {"occurrences", Json::array()}, {"link", nullptr}, {"camera", nullptr},
      {"candidates", Json::array()}};
  for (const auto& candidate : detail.candidates)
    json["candidates"].push_back({{"tile", candidate.tile}, {"label", candidate.label},
        {"sessionAsset", candidate.evidence.sessionAsset}, {"timeNs", candidate.evidence.timeNs},
        {"sessionTime", candidate.evidence.sessionTime}});
  for (const auto& revision : detail.revisions)
    json["revisions"].push_back({{"sourceKey", revision.sourceKey}, {"fingerprint", fingerprint(revision.fingerprint)}});
  for (const auto& occurrence : detail.occurrences)
    json["occurrences"].push_back({{"anchorIndex", occurrence.anchorIndex}, {"label", occurrence.label}, {"available", occurrence.available}});
  if (detail.link) {
    const auto& link = *detail.link;
    json["link"] = {{"measurementId", link.measurementId}, {"sessionAsset", link.sessionAsset},
        {"revision", fingerprint(link.revision)}, {"robotId", link.robotId}, {"cameraId", link.cameraId},
        {"timeNs", link.timeNs}, {"sessionTime", link.sessionTime}};
  }
  if (detail.camera) {
    const auto& camera = *detail.camera;
    auto& value = json["camera"];
    value = {{"status", status(camera.status)}, {"detail", camera.detail}, {"requestedNs", camera.requestedNs},
        {"sessionTime", camera.sessionTime}, {"clockDomain", camera.clockDomain}, {"hasClockMapping", camera.hasClockMapping},
        {"sourceAnchorNs", nullable(camera.sourceAnchorNs)}, {"sessionAnchorNs", nullable(camera.sessionAnchorNs)},
        {"availableStartNs", nullable(camera.availableStartNs)}, {"availableEndNs", nullable(camera.availableEndNs)},
        {"gapStartNs", nullable(camera.gapStartNs)}, {"gapEndNs", nullable(camera.gapEndNs)}, {"gapReason", camera.gapReason},
        {"frame", nullptr}};
    if (camera.frame) {
      const auto& frame = *camera.frame;
      value["frame"] = {{"id", frame.frameId}, {"pts", frame.pts}, {"timeBase", {
          {"numerator", frame.timeBaseNumerator}, {"denominator", frame.timeBaseDenominator}}},
          {"sessionNs", nullable(frame.sessionNs)}, {"mediaNs", nullable(frame.mediaNs)}};
    }
  }
}

template<class... Args> bool Button(const char* label, Args&&... args) {
  return keyboard_review_test::ObserveNativeWidget(label, ImGui::Button(label, std::forward<Args>(args)...));
}

template<class... Args> bool BeginCombo(const char* label, Args&&... args) {
  return keyboard_review_test::ObserveNativeWidget(label, ImGui::BeginCombo(label, std::forward<Args>(args)...));
}

template<class... Args> bool Selectable(const char* label, Args&&... args) {
  const std::string_view id(label);
  return keyboard_review_test::ObserveNativeWidget(id.substr(0, id.find("###")),
      ImGui::Selectable(label, std::forward<Args>(args)...));
}
}
"""


@dataclass(frozen=True)
class PlaybackWitness:
    camera: tuple[str, str]
    time_ns: int
    indexed_id: int
    output_pts: int
    time_base: dict
    visible_id: int
    clock: dict


@dataclass(frozen=True)
class Fixture:
    project: Path
    archive: Path
    digests: dict
    document: dict
    inspection: dict
    evidence: dict
    front: PlaybackWitness
    survey: PlaybackWitness
    gap: dict


def fingerprint_bytes(data):
    return {"sha256": sha256(data).hexdigest(), "byteSize": len(data)}


def camera_asset_revision(asset):
    def digest_lines(value):
        return f"{value['sha256']}\n{value['byteSize']}\n"

    inputs = "VulkanSceneRenderer review source revision 1\n" + digest_lines(asset["fingerprint"])
    for dependency in sorted(asset["dependencies"], key=lambda row: row["path"]):
        name = dependency["path"]
        inputs += f"{len(name.encode('utf-8'))}:{name}\n" + digest_lines(dependency["fingerprint"])
    revision = {key: asset[key] for key in ("kind", "metresPerSourceUnit", "gltfScene", "width", "height")}
    revision.update({"format": "container.review-scene-asset-revision", "version": 1,
                     "inputs": fingerprint_bytes(inputs.encode("utf-8"))})
    return fingerprint_bytes(json.dumps(revision, sort_keys=True, separators=(",", ":")).encode("utf-8"))


def selection(node, revision):
    return {"sourceKey": "primary", "fingerprint": revision, "ifcGuid": "", "ifcSourceId": "",
            "gltfSourceNode": node, "gltfPrimitive": 0, "gltfInstance": None, "gltfScene": 0}


def new_measurement(identity, name, node, revision):
    def endpoint(index):
        point = LOCAL_FACE[index]
        return {
            "worldPosition": [point[0] + (4 if node == SOURCE_OCCURRENCE else 6), point[1], -2],
            "fromGeometry": True, "snapKind": "vertex", "occurrenceLabel": f"Anchor {'A' if node == SOURCE_OCCURRENCE else 'B'}",
            "metersPerRendererUnit": 1, "worldEdge": None, "worldFace": None, "status": "verified",
            "source": {"object": selection(node, revision), "triangle": 0, "ifcSourceElement": None,
                       "localFace": LOCAL_FACE, "barycentric": [int(index == axis) for axis in range(3)],
                       "edgeCorners": None},
        }

    return {"id": identity, "name": name, "kind": "twoPoint", "visible": True, "displayUnit": "mm",
            "canonicalUnit": "m", "canonicalValue": 0.5, "horizontalDistance": 0.5, "elevationDelta": 0,
            "calibrationStatus": "known", "metersPerRendererUnit": 1, "status": "verified",
            "anchors": [endpoint(index) for index in (0, 1)], "loopVertexCounts": [], "plane": "asDrawn",
            "regionBox": None}


def evidence_link(measurement, revision, camera, time_ns, session_time):
    return {"measurementId": measurement, "sessionAsset": ASSET, "revision": revision, "robotId": camera[0],
            "cameraId": camera[1], "timeNs": time_ns, "sessionTime": session_time}


def prepare_archive(args, work, bundle):
    witness = args.archive_witness
    if witness is None:
        recorder = argparse.Namespace(**vars(args))
        recorder.output = work / "recording-witness"
        recorder.output.mkdir()
        graceful_recording(recorder, recording_fixtures(recorder))
        witness = recorder.output
    source = witness / "complete-session"
    archive = bundle / "camera-session"
    shutil.copytree(source, archive)
    digests = archive_inventory(archive)
    require(digests == archive_inventory(source), "Recorded source bundle changed while copying it")
    index = json.loads((witness / "complete-inspect.json").read_bytes())
    require(index["state"] == "complete" and not index["incompleteTail"], "Use a fully committed camera session fixture")
    tracks = index_tracks(index)
    names = set()
    for track in tracks.values():
        for segment in track["segments"]:
            media = Path(track["directory"]) / segment["media"]
            names.update((media.as_posix(), media.with_suffix(".json").as_posix()))
    asset = {"id": ASSET, "kind": "cameraSession", "path": "camera-session/session.json",
             "fingerprint": digests["session.json"], "metresPerSourceUnit": None, "gltfScene": None,
             "width": 0, "height": 0, "dependencies": [{"path": name, "fingerprint": digests[name]} for name in sorted(names)]}
    front, survey = tracks[FRONT_ID], tracks[LATE_ID]
    require(front["clock"]["domain"] == "hostReceive" and survey["clock"]["domain"] == "unmapped",
            "Comparison needs an explicitly mapped camera and an independent camera clock")
    gap = max((row for row in front["gaps"] if row["reason"] == "disconnected"), key=lambda row: row["endNs"] - row["startNs"])
    before_gap = [entry for entry in index_frames(front) if entry[1]["sessionNs"] is not None
                  and entry[1]["sessionEndNs"] <= gap["startNs"]]
    require(len(before_gap) >= 5 and len(survey["segments"][0]["frames"]) >= 5, "Insufficient verified camera frame evidence")
    front_entry = before_gap[4]
    survey_segment = survey["segments"][0]
    survey_entry = (survey_segment, survey_segment["frames"][4])
    oracle = {}

    def sample(camera, track, entry, time_ns):
        segment, frame = entry
        return PlaybackWitness(camera, time_ns, frame["frameId"], frame["outputPts"], segment["timeBase"],
                               visible_reference(args, archive, track, entry, oracle), track["clock"])

    return (archive, digests, asset, gap, sample(FRONT_ID, front, front_entry, front_entry[1]["sessionNs"]),
            sample(LATE_ID, survey, survey_entry, independent_time(*survey_entry)))


def make_fixture(args, work):
    bundle = work / "project"
    model, _ = ruler_fixtures(bundle)
    revision = fingerprint(model)
    old_revision = fingerprint(FIXTURES / "ruler-metres.gltf")
    require(revision != old_revision, "The stale ruler must reference a different real model revision")
    archive, digests, asset, gap, front, survey = prepare_archive(args, work, bundle)
    recording_revision = camera_asset_revision(asset)
    names = [OUT, STALE, GAP, UNSYNC, INDEPENDENT, UNLINKED]
    measurements, checks = [], []
    for index, name in enumerate(names, start=1):
        used_revision = old_revision if name == STALE else revision
        node = OTHER_OCCURRENCE if name == UNLINKED else SOURCE_OCCURRENCE
        record = new_measurement(7000 + index, name, node, used_revision)
        measurements.append(record)
        checks.append({
            "id": 8000 + index, "name": name, "unit": "mm", "nominal": 480 if name == OUT else 500,
            "lowerDeviation": -2, "upperDeviation": 2, "includeLower": True, "includeUpper": True,
            "measurementId": record["id"], "survey": None,
            "baseline": {"origin": "modelGeometry", "reference": str(record["id"]), "registration": "",
                         "sources": [{"sourceKey": "primary", "fingerprint": used_revision}]},
        })
    inspection = {check["name"]: check for check in checks}

    def link(name, camera, time_ns, session_time):
        return evidence_link(inspection[name]["measurementId"], recording_revision, camera, time_ns, session_time)

    evidence = {OUT: link(OUT, front.camera, front.time_ns, True),
                GAP: link(GAP, front.camera, (gap["startNs"] + gap["endNs"]) // 2, True),
                UNSYNC: link(UNSYNC, survey.camera, front.time_ns, True),
                INDEPENDENT: link(INDEPENDENT, survey.camera, survey.time_ns, False)}
    viewpoint = VIEWPOINT_XML.replace("<X>0</X><Y>-9</Y><Z>0</Z>", "<X>4</X><Y>-10</Y><Z>1</Z>")
    document = {"format": "VulkanSceneRendererReviewProject", "version": 13,
                "viewpointXml": viewpoint, "viewpointStateXml": viewpoint, "annotationPaths": [],
                "selection": selection(OTHER_OCCURRENCE, revision), "measurements": measurements,
                "inspectionChecks": checks, "inspectionEvidence": list(evidence.values()),
                "explosionViews": [], "assemblyParts": [], "sceneObjects": {"assets": [asset], "nodes": []},
                "sources": [{"key": "primary", "kind": "primaryGltf", "path": model.name, "fingerprint": revision,
                             "importScale": 1, "metresPerSourceUnit": 1, "gltfScene": 0, "placementMatrix": None,
                             "placementTranslation": [0, 0, 0], "dependencies": []}]}
    project = bundle / "inspection-evidence.vsrproject"
    write_json(project, document)
    digests = archive_inventory(bundle)
    return Fixture(project, archive, digests, document, inspection, evidence, front, survey, gap)


def build_inspection_probe(build, work, *, supersession=False):
    observation = work / "inspection_evidence_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    common = work / "camera_workspace_common_observation.h"
    common_include = f'#include "{common.as_posix()}"'
    private_include = f'#include "{observation.as_posix()}"'
    includes = f"{common_include}\n{private_include}"

    def keyboard(code):
        code = replace_once(code, common_include, includes)
        code = replace_once(code, '    } else if (action_ == "diagnostics-size") {',
                            INSPECTION_LAYOUT + '    } else if (action_ == "diagnostics-size") {')
        anchor = '      result["frame"] = context->FrameCount;'
        return replace_once(code, anchor,
                            '      if (inspection_evidence_test::frame == context->FrameCount)\n'
                            '        result["inspection"] = inspection_evidence_test::result;\n'
                            '      result["selectedMeasurement"] = inspection_evidence_test::selectedMeasurement;\n'
                            + anchor)

    def gui(code):
        code = replace_once(code, common_include, includes)
        for expression, label in [
            ('ImGui::BeginMenu("View")', "View menu"),
            ('ImGui::MenuItem(kAssistantSurfacesWindow, nullptr, assistantSurfacesVisible_)', PANEL),
            ('ImGui::MenuItem("Camera player", nullptr, liveCamerasVisible_)', "Camera player"),
            ('ImGui::BeginMenu("File")', "File menu"),
            ('ImGui::MenuItem("Save Project As…", nullptr, false, canSaveProject)', "Save Project As menu"),
            ('ImGui::InputText("##ReviewProjectFilePath", &reviewProjectFilePathInput_)', "Review project path"),
            ('ImGui::Button(submitLabel)', "Submit project path"),
        ]:
            code = replace_once(code, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
        anchor = "  if (ImGui::BeginMainMenuBar()) {"
        return replace_once(code, anchor,
                            "  inspection_evidence_test::selectedMeasurement = selectedMeasurement_ &&\n"
                            "      *selectedMeasurement_ < savedMeasurements_.size()\n"
                            "      ? savedMeasurements_[*selectedMeasurement_].record.id : 0;\n" + anchor)

    host = REPO / "src/utility/GuiManagerA2ui.cpp"
    source = host.read_text(encoding="utf-8")
    source = replace_once(source, "#include <imgui_stdlib.h>", "#include <imgui_stdlib.h>\n" + common_include)
    source = replace_once(source, 'ImGui::BeginTabItem("Inspection")',
                          'keyboard_review_test::ObserveNativeWidget("Inspection", ImGui::BeginTabItem("Inspection"))')

    panel = REPO / "src/utility/GuiManagerInspection.cpp"
    panel_code = panel.read_text(encoding="utf-8")
    panel_code = replace_once(panel_code, "namespace container::ui {", includes + "\n" + INSPECTION_RESULT + "\nnamespace container::ui {")
    prefix, inspected = panel_code.split("void GuiManager::drawReviewInspectionEvidence() {", 1)
    body, rest = inspected.split("void GuiManager::openReviewInspectionFileDialog(", 1)
    for widget in ("Selectable", "Button", "BeginCombo"):
        body = body.replace(f"ImGui::{widget}(", f"inspection_evidence_test::{widget}(")
    anchor = "  const auto &results = reviewInspectionEvidenceQuery_(reviewInspectionEvidenceScope_);"
    body = replace_once(body, anchor, anchor + "\n  inspection_evidence_test::lists(results);")
    anchor = "  const auto detail = reviewInspectionEvidenceDetailQuery_(characteristicId);"
    body = replace_once(body, anchor, anchor + "\n  inspection_evidence_test::details(characteristicId, detail);")
    panel_code = prefix + "void GuiManager::drawReviewInspectionEvidence() {" + body + "void GuiManager::openReviewInspectionFileDialog(" + rest
    unit_target = "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/"
    sources = [
        (host, source, unit_target + host.name + ".obj"),
        (panel, panel_code, unit_target + panel.name + ".obj"),
    ]
    if supersession:
        frontend = REPO / "src/renderer/core/RendererFrontendLiveCameras.cpp"
        code = SUPERSESSION_GATE + frontend.read_text(encoding="utf-8")
        code = replace_once(code, "      if (intent == Mode::Restore) {",
                            "      if (intent == Mode::Restore) {\n"
                            "        inspection_evidence_supersession_test::holdFirstRestore();")
        # The first store belongs to MediaLoad; the later store is EvidenceVerification.
        prefix, suffix = code.split("    finished.store(true, std::memory_order_release);", 1)
        code = prefix + "    inspection_evidence_supersession_test::completedFirstRestore();\n" \
            "    finished.store(true, std::memory_order_release);" + suffix
        sources.append((frontend, code,
                        "src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontendLiveCameras.cpp.obj"))
    probe = camera_probe(build, work, keyboard_probe=keyboard, gui_probe=gui, extra_sources=sources)
    print(f"PROBE_LINKED {probe}", flush=True)
    return probe


class Reviewer(Workspace):
    def start_inspection(self):
        self.click("View menu")
        self.click(PANEL)
        state = self.ui()
        width, height = state["nativeClientSize"]
        self.editor.keyboard("inspection-layout", position=[width - 1000, 40], size=[980, height - 90])
        self.click(TAB)

    def results(self, expected, *, label=None):
        def find():
            state = self.ui().get("inspection")
            if not state:
                return None
            names = [row["name"] for row in state["rows"]]
            return state if len(names) == len(expected) and set(names) == set(expected) else None
        return self.editor.wait(label or "native inspection query rows", find, timeout=16)

    def result(self, check, status=None):
        self.click(check["name"])

        def find():
            state = self.ui().get("inspection") or {}
            detail = state.get("detail")
            if not detail or detail["id"] != check["id"]:
                return None
            return state if status is None or (detail["camera"] or {}).get("status") == status else None
        return self.editor.wait(f"Inspection detail for {check['name']}", find, timeout=25)

    def capture_inspection(self, name):
        target = self.editor.capture(name + ".png")
        receipt = target.with_suffix(".png.capture.json")
        self.editor.wait("inspection screenshot capture receipt", receipt.is_file, timeout=12)
        require(json.loads(receipt.read_bytes())["includesUi"], "The inspection screenshot did not include the native panel")
        return str(target)

    def save_evidence_snapshot(self, output):
        self.click("File menu")
        self.click("Save Project As menu")
        self.click("Review project path")
        require(self.ui()["wantTextInput"], "The native project path field did not receive focus")
        self.editor.keys("Ctrl", "A")
        self.editor.keyboard("text", text=str(output))
        self.editor.keys("Enter")
        self.click("Submit project path")
        self.editor.wait("a v13 project was saved with the evidence preview open", output.is_file, timeout=30)
        return json.loads(output.read_bytes())


def read_measurement(fixture, name):
    expected_id = fixture.inspection[name]["measurementId"]
    return next(measurement for measurement in fixture.document["measurements"] if measurement["id"] == expected_id)


def verify_query_row(state, fixture, name, outcome, status):
    check = fixture.inspection[name]
    saved = read_measurement(fixture, name)
    row, = [result for result in state["rows"] if result["name"] == name]
    require(row["id"] == check["id"] and row["measurementId"] == saved["id"]
            and row["measurementStatus"].casefold() == status.casefold() and row["outcome"] == outcome,
            f"Incorrect native outcome or persisted measurement identity for {name}: {row}")
    require(row["unit"] == check["unit"] and (row["lowerLimit"], row["upperLimit"]) == (
        check["nominal"] + check["lowerDeviation"], check["nominal"] + check["upperDeviation"]),
        f"The native inspection query changed the saved tolerance bounds: {row}")
    expected = None if outcome == "Indeterminate" else saved["canonicalValue"] * 1000
    require(row["measured"] == expected, f"The native inspection measured value disagrees with the project: {row}")
    return row


def verify_detail(state, fixture, name):
    result = state["detail"]
    saved = read_measurement(fixture, name)
    revisions = [{"sourceKey": "primary", "fingerprint": saved["anchors"][0]["source"]["object"]["fingerprint"]}]
    require((result["measurementId"], result["measurementName"], result["recordedValue"], result["recordedUnit"]) == (
        saved["id"], saved["name"], saved["canonicalValue"], saved["canonicalUnit"]),
        "The native detail changed the persisted value or units")
    require(result["revisions"] == revisions, "The native detail lost the persisted model source revision")
    require(result["link"] == fixture.evidence.get(name), "The inspector invented or lost the explicit evidence relation")
    return result


def camera_detail(result, fixture, name, status):
    camera = result["camera"]
    saved = fixture.evidence[name]
    clock = fixture.front.clock if saved["cameraId"] == FRONT_ID[1] else fixture.survey.clock
    require(camera["status"] == status and camera["requestedNs"] == saved["timeNs"]
            and camera["sessionTime"] == saved["sessionTime"] and camera["clockDomain"] == clock["domain"],
            f"Camera detail did not present the original clock and request for {name}: {camera}")
    mapped = clock["domain"] != "unmapped"
    require(camera["hasClockMapping"] == mapped, "The inspection detail invented or lost a clock mapping")
    if mapped:
        require(camera["sourceAnchorNs"] == clock["sourceAnchorNs"] and camera["sessionAnchorNs"] == clock["sessionAnchorNs"],
                "The displayed camera clock mapping changed the two archived anchors")
    if status == "gap":
        require((camera["gapStartNs"], camera["gapEndNs"], camera["gapReason"]) == (
            fixture.gap["startNs"], fixture.gap["endNs"], fixture.gap["reason"]), "The query changed the archived recording gap")
    if status != "available":
        require(camera["frame"] is None and camera["detail"], "Unavailable camera evidence should not offer a substitute frame")
    else:
        expected = fixture.front if name == OUT else fixture.survey
        frame = camera["frame"]
        require(camera["availableStartNs"] <= expected.time_ns < camera["availableEndNs"]
                and (frame["id"], frame["pts"], frame["timeBase"]) == (
                    expected.indexed_id, expected.output_pts, expected.time_base),
                "The native result points at a different indexed frame, PTS or availability interval")
        require(frame["sessionNs"] == (expected.time_ns if mapped else None)
                and (saved["sessionTime"] or frame["mediaNs"] == expected.time_ns),
                "The frame has the wrong mapped or independent presentation time")
    return camera


def show_frame(reviewer, expected, *, session_time, label):
    reviewer.click("Open recorded frame")
    reviewer.editor.wait("evidence opened the native Camera player", lambda: reviewer.ui().get("cameraPanelSize"), timeout=20)
    _, height = reviewer.ui()["nativeClientSize"]
    reviewer.editor.keyboard("camera-layout", position=[24, 40], size=[830, height - 90])
    reviewer.set_sources(False)

    def pinned_frame(document):
        player = document["cameraPlayer"]
        tile = next((item for item in player["tiles"] if item["id"] == player["pinnedTile"]), None)
        if not tile or not tile.get("evidenceOnly") or not tile["visible"]:
            return False
        return (tile["robotId"], tile["cameraId"], tile["frameId"], tile.get("outputPts"), tile.get("outputTimeBase")) == (
            *expected.camera, expected.indexed_id, expected.output_pts, expected.time_base)

    state = reviewer.wait("the evidence tile showed the exact archived frame and PTS", pinned_frame, timeout=30)
    player = state["cameraPlayer"]
    tile = next(item for item in player["tiles"] if item["id"] == player["pinnedTile"])
    require(tile["source"] == "archive" and tile["presentedSerial"] > 0 and not tile["playing"]
            and (tile["evidenceTimeNs"], tile["evidenceSessionTime"]) == (expected.time_ns, session_time)
            and tile["sessionTimeNs"] == (expected.time_ns if session_time else None),
            "The transient paused camera tile did not keep the selected evidence clock and time")
    expected_status = "Paused" if session_time else "Unsynchronized"
    require(tile["status"] == expected_status,
            f"Camera player labeled the {expected.clock['domain']} evidence {tile['status']!r}, expected {expected_status!r}")
    if not session_time:
        require(tile["frameTimeNs"] == expected.time_ns, "The video tile did not follow its independent media clock")
    return reviewer.capture(label, {f"{expected.camera[0]} / {expected.camera[1]}": (tile, {expected.visible_id})}), tile


def link_recording_smoke(reviewer, fixture, work):
    old = reviewer.observe()["cameraPlayer"]["pinnedTile"]
    reviewer.click(f"Remove:{old}")
    reviewer.set_sources(True)
    reviewer.enter("##CameraSessionPath", fixture.archive)
    reviewer.wait("ordinary Camera player opened the recording separately", lambda doc: doc["cameraPlayer"]["session"]["loaded"])
    reviewer.set_sources(False)
    reviewer.enter("##CameraGroupTimeNs", fixture.front.time_ns)

    def front_tile(document):
        return next((tile for tile in document["cameraPlayer"]["tiles"]
                     if (tile["robotId"], tile["cameraId"]) == FRONT_ID and not tile["evidenceOnly"]
                     and tile["frameId"] == fixture.front.indexed_id and tile["visible"] and not tile["playing"]), None)

    paused = reviewer.wait("ordinary front archive paused at the exact recorded frame", front_tile)
    front = front_tile(paused)
    check = fixture.inspection[UNLINKED]
    detail = verify_detail(reviewer.result(check), fixture, UNLINKED)
    candidate, = [entry for entry in detail["candidates"] if entry["tile"] == front["id"]]
    require(candidate["sessionTime"] and candidate["timeNs"] == fixture.front.time_ns
            and "Link recording" not in reviewer.ui()["nativeWidgets"],
            "The native inspector silently chose a recording instead of requiring an explicit selection")
    reviewer.click("##InspectionEvidenceCandidate")
    reviewer.click(candidate["label"])
    reviewer.click("Link recording")
    linked = reviewer.result(check, "available")["detail"]
    expected = evidence_link(check["measurementId"], fixture.evidence[OUT]["revision"], FRONT_ID, fixture.front.time_ns, True)
    expected["sessionAsset"] = candidate["sessionAsset"]
    require(linked["link"] == expected, "Link recording did not store the precise selected measurement and archived observation")
    screenshot = reviewer.capture_inspection("explicitly-linked-recording")
    original_links = {entry["measurementId"]: entry for entry in fixture.evidence.values()}
    linked_path = work / "inspection-evidence-manually-linked.vsrproject"
    saved_link = reviewer.save_evidence_snapshot(linked_path)
    saved_links = {entry["measurementId"]: entry for entry in saved_link["inspectionEvidence"]}
    require(saved_link["version"] == 13 and saved_links == {**original_links, expected["measurementId"]: expected},
            "Native Save As lost the explicitly selected recording or changed one of the original evidence links")
    reviewer.result(check, "available")
    reviewer.click("Unlink recording")

    def cleared():
        detail = (reviewer.ui().get("inspection") or {}).get("detail")
        return detail if detail and detail["id"] == check["id"] and detail["link"] is None and detail["camera"] is None else None

    reviewer.editor.wait("Unlink recording removed the explicitly linked observation", cleared)
    require("Open recorded frame" not in reviewer.ui()["nativeWidgets"], "Unlinked recording left its action enabled")
    unlinked_path = work / "inspection-evidence-manually-unlinked.vsrproject"
    saved_unlink = reviewer.save_evidence_snapshot(unlinked_path)
    require(saved_unlink["version"] == 13 and {entry["measurementId"]: entry for entry in saved_unlink["inspectionEvidence"]} == original_links,
            "Native Save As retained the removed link or changed the original evidence links")
    return {"linked": linked["link"], "screenshot": screenshot, "unlinked": True,
            "savedWithLink": str(linked_path), "savedAfterUnlink": str(unlinked_path)}


def exercise(args, probe, work, fixture):
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    flags = [
        "--hidden", "--validation", "--width", "1920", "--height", "1640", "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
        "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
        "--camera-position", *map(str, CAMERA), "--camera-target", "4", "1", "-2",
        "--review-project", str(fixture.project), "--review-recovery-dir", str(work / "review-recovery"),
    ]
    editor = CaptureEditor(probe, work / "editor", env, flags)
    reviewer = Reviewer(editor)

    def observe_project():
        state = reviewer.observe()
        project = state.get("reviewProject") or {}
        return (state, project) if project.get("path") and Path(project["path"]) == fixture.project else None

    def loaded():
        value = observe_project()
        if not value:
            return None
        _, project = value
        statuses = {row["id"]: row["status"] for row in project["measurements"]}
        if (project.get("selectedGltfSourceNode") == OTHER_OCCURRENCE and project.get("selectedGltfPrimitive") == 0
                and statuses.get(fixture.inspection[OUT]["measurementId"]) == "Verified"
                and statuses.get(fixture.inspection[STALE]["measurementId"]) == "Source changed"):
            return value
        return None

    try:
        first, _ = editor.wait("saved v13 project with verified and genuinely stale rulers", loaded, timeout=35)
        if args.expected_revision:
            require(first["build"]["revision"] == args.expected_revision,
                    f"Expected {args.expected_revision} but captured {first['build']['revision']}")
        reviewer.start_inspection()
        all_rows = reviewer.results(fixture.inspection)
        out = verify_query_row(all_rows, fixture, OUT, "Above upper limit", "Verified")
        stale = verify_query_row(all_rows, fixture, STALE, "Indeterminate", "Source changed")
        require("changed source revision" in stale["reason"], "The assistant did not explain the stale result")
        for name in (GAP, UNSYNC, INDEPENDENT, UNLINKED):
            verify_query_row(all_rows, fixture, name, "Pass", "Verified")

        reviewer.click("Selected occurrence")
        reviewer.results([UNLINKED], label="the initially selected source occurrence's result")
        unlinked = verify_detail(reviewer.result(fixture.inspection[UNLINKED]), fixture, UNLINKED)
        require(unlinked["camera"] is None and "Open recorded frame" not in reviewer.ui()["nativeWidgets"],
                "A result with no saved link acquired a video observation")
        original_selection = reviewer.ui()["selectedMeasurement"]
        require(original_selection != unlinked["measurementId"], "The saved-measurement button must change the active record in this fixture")
        reviewer.click("Open saved measurement")
        editor.wait("the native measurement inspector selected the requested saved record",
                    lambda: reviewer.ui()["selectedMeasurement"] == unlinked["measurementId"])

        reviewer.click("Out of tolerance")
        reviewer.results([OUT], label="only the single failed tolerance check")
        result = verify_detail(reviewer.result(fixture.inspection[OUT], "available"), fixture, OUT)
        mapped = camera_detail(result, fixture, OUT, "available")
        require([entry["available"] for entry in result["occurrences"]] == [True],
                "The assistant did not resolve the measurement's unique model occurrence")
        reviewer.click("Focus model element")

        def exact_selection():
            state = observe_project()
            return (state if state and state[1].get("selectedGltfSourceNode") == SOURCE_OCCURRENCE
                    and state[1].get("selectedGltfPrimitive") == 0 else None)
        _, selected = editor.wait("Focus model element selected exact glTF node 1 / primitive 0", exact_selection)
        reviewer.click("Selected occurrence")
        reviewer.results([OUT, GAP, UNSYNC, INDEPENDENT], label="results scoped to the freshly focused occurrence and revision")
        front_capture, front_tile = show_frame(reviewer, fixture.front, session_time=True, label="mapped-recorded-pts")

        reviewer.click("All checks")
        reviewer.results(fixture.inspection)
        result = verify_detail(reviewer.result(fixture.inspection[STALE]), fixture, STALE)
        require(result["camera"] is None and not any(entry["available"] for entry in result["occurrences"]),
                "The stale measurement was treated as if it still had a current occurrence or camera link")
        stale_capture = reviewer.capture_inspection("stale-saved-dimension")

        unavailable = {}
        for name, status in ((GAP, "gap"), (UNSYNC, "unsynchronized")):
            detail = verify_detail(reviewer.result(fixture.inspection[name], status), fixture, name)
            unavailable[status] = camera_detail(detail, fixture, name, status)
            require("Open recorded frame" not in reviewer.ui()["nativeWidgets"], f"The native inspector allowed seeking {status}")
            player = reviewer.observe()["cameraPlayer"]
            current, = [tile for tile in player["tiles"] if tile["id"] == player["pinnedTile"]]
            require(current["id"] == front_tile["id"] and current["frameId"] == front_tile["frameId"],
                    "Looking at unavailable evidence changed the active camera frame")
            unavailable[status]["screenshot"] = reviewer.capture_inspection(status + "-camera-evidence")

        detail = verify_detail(reviewer.result(fixture.inspection[INDEPENDENT], "available"), fixture, INDEPENDENT)
        independent = camera_detail(detail, fixture, INDEPENDENT, "available")
        survey_capture, _ = show_frame(reviewer, fixture.survey, session_time=False, label="independent-recorded-pts")
        resaved = work / "inspection-evidence-resaved.vsrproject"
        saved = reviewer.save_evidence_snapshot(resaved)
        expected_links = {entry["measurementId"]: entry for entry in fixture.evidence.values()}
        require(saved["version"] == 13 and {entry["measurementId"]: entry for entry in saved["inspectionEvidence"]} == expected_links
                and "cameraLayout" not in saved, "Opening evidence changed persistent links or serialized its transient player")
        manual_link = link_recording_smoke(reviewer, fixture, work) if args.link_smoke else None
        editor.close()
        return {"build": first["build"], "gpu": first["gpu"], "outOfTolerance": out, "stale": stale,
                "staleScreenshot": stale_capture, "selectedGltfSourceNode": selected["selectedGltfSourceNode"],
                "selectedGltfPrimitive": selected["selectedGltfPrimitive"], "openedMeasurementId": unlinked["measurementId"],
                "mapped": {"detail": mapped, "capture": front_capture}, "unavailable": unavailable,
                "independent": {"detail": independent, "capture": survey_capture}, "savedProject": str(resaved),
                "manualLink": manual_link, "probeExecutable": str(probe)}
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def exercise_supersession(args, probe, work, fixture):
    from camera_project_switch_responsiveness_windows_runtime_regression import (
        await_value, issue_keyboard, read_complete, receipt, snapshot,
    )
    from review_project_windows_runtime_regression import verify_validation

    gate = work / "restore-gate"
    gate.mkdir()
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "CONTAINER_TEST_EVIDENCE_RESTORE_GATE_DIR": str(gate),
           "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer", "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    flags = ["--hidden", "--validation", "--width", "1920", "--height", "1640", "--msaa", "1",
             "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
             "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
             "--camera-position", *map(str, CAMERA), "--camera-target", "4", "1", "-2",
             "--review-project", str(fixture.project), "--review-recovery-dir", str(work / "review-recovery")]
    editor = CaptureEditor(probe, work / "editor", env, flags)
    print(f"Supersession native PID: {editor.process.pid}; log: {editor.log}", flush=True)
    reviewer = Reviewer(editor)
    report = {"passed": False, "probeExecutable": str(probe), "failure": None, "postRelease": []}
    error, response = None, None

    def held():
        require((gate / "entered.json").is_file() and not (gate / "exited.json").exists()
                and not (gate / "release").exists(), "Evidence A's Restore worker was not still held")

    def only_b(document):
        player = document.get("cameraPlayer", {})
        tiles = player.get("tiles", [])
        require(not any(tile.get("evidenceOnly") and (tile["robotId"], tile["cameraId"]) != fixture.survey.camera
                        for tile in tiles), "Superseded evidence A published a stale tile")
        if len(tiles) != 1:
            return None
        tile = tiles[0]
        expected = fixture.survey
        if (not tile.get("evidenceOnly") or tile["id"] != player.get("pinnedTile") or not tile["visible"]
                or tile["presentedSerial"] == 0):
            return None
        wanted = (*expected.camera, expected.indexed_id, expected.output_pts, expected.time_base,
                  expected.time_ns, False)
        actual = (tile["robotId"], tile["cameraId"], tile["frameId"], tile.get("outputPts"),
                  tile.get("outputTimeBase"), tile.get("evidenceTimeNs"), tile.get("evidenceSessionTime"))
        if actual != wanted:
            return None
        require(not tile["playing"] and tile["status"] == "Unsynchronized"
                and tile["frameTimeNs"] == expected.time_ns, "Evidence B lost its independent paused clock")
        return tile

    try:
        first = reviewer.wait("saved inspection project", lambda doc:
                              (doc.get("reviewProject") or {}).get("path") == str(fixture.project), timeout=35)
        report["build"] = first["build"]
        if args.expected_revision:
            require(first["build"]["revision"].startswith(args.expected_revision), first["build"])
        reviewer.start_inspection()
        reviewer.results(fixture.inspection)
        verify_detail(reviewer.result(fixture.inspection[OUT], "available"), fixture, OUT)
        reviewer.click("Open recorded frame")
        report["entered"] = await_value(editor, "evidence A Restore gate", lambda: read_complete(gate / "entered.json"),
                                        time.monotonic() + 20)
        require(report["entered"]["phase"] == "playback-restore", report["entered"])
        held()
        width, height = reviewer.ui()["nativeClientSize"]
        editor.keyboard("camera-layout", position=[24, 40], size=[max(500, min(740, width - 1040)), height - 90])
        reviewer.set_sources(False)
        before = reviewer.observe()
        require(not before["cameraPlayer"]["tiles"], "Held evidence A unexpectedly published a camera tile")
        detail = verify_detail(reviewer.result(fixture.inspection[INDEPENDENT], "available"), fixture, INDEPENDENT)
        camera_detail(detail, fixture, INDEPENDENT, "available")
        position = editor.wait("evidence B Open recorded frame control", lambda:
                               reviewer.ui().get("nativeWidgets", {}).get("Open recorded frame"), timeout=10)
        held()
        started = time.monotonic()
        deadline = started + 8
        response = issue_keyboard(editor, "click", position=[round(axis) for axis in position])
        report["requestReceipt"] = str(response)
        clicked = receipt(editor, response, deadline)

        def b_published():
            state = snapshot(editor, "evidence-b-held", deadline)
            tile = only_b(state)
            return (state, tile) if tile else None

        state, tile = await_value(editor, "only evidence B presented while A is held", b_published, deadline)
        advanced = receipt(editor, issue_keyboard(editor, "wait", frames=4), deadline)
        require(advanced["frame"] > clicked["frame"], "The native frame loop did not advance after evidence B")
        held()
        report.update(elapsedSeconds=time.monotonic() - started, clickFrame=clicked["frame"],
                      advancedFrame=advanced["frame"], publishedWhileAHeld=tile)
        report["heldCapture"] = reviewer.capture("evidence-b-while-a-held",
            {f"{fixture.survey.camera[0]} / {fixture.survey.camera[1]}": (tile, {fixture.survey.visible_id})})
        held()
    except BaseException as failure:
        error = failure
        report["failure"] = f"{type(failure).__name__}: {failure}"
        report["gateHeldAtFailure"] = not (gate / "exited.json").exists()
    finally:
        (gate / "release").touch(exist_ok=True)
        try:
            if (gate / "entered.json").exists():
                report["exited"] = await_value(editor, "safe evidence A release", lambda: read_complete(gate / "exited.json"),
                                               time.monotonic() + 20)
                require(report["exited"]["released"], report["exited"])
            deadline = time.monotonic() + 30
            if response:
                receipt(editor, response, deadline)
                for index in range(8):
                    receipt(editor, issue_keyboard(editor, "wait", frames=4), deadline)
                    state = snapshot(editor, f"evidence-b-after-release-{index}", deadline)
                    tile = only_b(state)
                    if tile:
                        report["postRelease"].append(tile)
                require(len(report["postRelease"]) == 8, "Evidence B disappeared or A published after release")
                report["releasedBuild"] = state["build"]
                report["releasedCapture"] = reviewer.capture("evidence-b-after-a-release",
                    {f"{fixture.survey.camera[0]} / {fixture.survey.camera[1]}": (tile, {fixture.survey.visible_id})})
            editor.close()
            report["editorExitCode"] = editor.process.returncode
            verify_validation(editor.log)
        except BaseException as cleanup_failure:
            report["cleanupFailure"] = f"{type(cleanup_failure).__name__}: {cleanup_failure}"
            if error is None:
                error = cleanup_failure
        finally:
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)
            report["passed"] = error is None
            write_json(work / "supersession-results.json", report)
    if error is not None:
        raise error
    return report


def exercise_pin_restoration(args, probe, work, fixture):
    """Use native Pin/Open/Remove controls without modifying player state directly."""
    from review_project_windows_runtime_regression import verify_validation

    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    flags = ["--hidden", "--validation", "--width", "1920", "--height", "1640", "--msaa", "1",
             "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
             "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
             "--camera-position", *map(str, CAMERA), "--camera-target", "4", "1", "-2",
             "--review-project", str(fixture.project), "--review-recovery-dir", str(work / "review-recovery")]
    editor = CaptureEditor(probe, work / "editor", env, flags)
    print(f"Pin restoration native PID: {editor.process.pid}; log: {editor.log}", flush=True)
    reviewer = Reviewer(editor)
    report = {"passed": False, "probeExecutable": str(probe), "removals": [], "failure": None}
    error = None

    def ordinary_front(document):
        return next((tile for tile in document["cameraPlayer"]["tiles"]
                     if (tile["robotId"], tile["cameraId"]) == FRONT_ID and not tile["evidenceOnly"]
                     and tile["frameId"] == fixture.front.indexed_id and tile["visible"] and not tile["playing"]), None)

    def exact_paused_frame(tile):
        return (tile["frameId"], tile.get("outputPts"), tile.get("outputTimeBase"), tile["playing"]) == (
            fixture.front.indexed_id, fixture.front.output_pts, fixture.front.time_base, False)

    try:
        first = reviewer.wait("the inspection project loaded", lambda document:
                              Path((document.get("reviewProject") or {}).get("path", "")) == fixture.project,
                              timeout=35)
        report["build"], report["gpu"] = first["build"], first["gpu"]
        if args.expected_revision:
            require(first["build"]["revision"] == args.expected_revision,
                    f"Expected {args.expected_revision} but captured {first['build']['revision']}")
        reviewer.start_inspection()
        reviewer.results(fixture.inspection)
        reviewer.result(fixture.inspection[OUT], "available")
        _, initial = show_frame(reviewer, fixture.front, session_time=True, label="initial-evidence")
        reviewer.click(f"Remove:{initial['id']}")
        reviewer.wait("initial evidence removed", lambda document:
                      not any(tile["id"] == initial["id"] for tile in document["cameraPlayer"]["tiles"]))
        reviewer.set_sources(True)
        reviewer.enter("##CameraSessionPath", fixture.archive)
        reviewer.wait("ordinary archive opened", lambda document: document["cameraPlayer"]["session"]["loaded"])
        reviewer.set_sources(False)
        reviewer.enter("##CameraGroupTimeNs", fixture.front.time_ns)
        paused = reviewer.wait("ordinary front paused at its indexed frame", ordinary_front)
        front = ordinary_front(paused)
        require(exact_paused_frame(front), "The ordinary camera did not pause at the expected exact PTS")
        reviewer.click(f"Pin:{front['id']}")
        reviewer.wait("ordinary front pinned", lambda document: document["cameraPlayer"]["pinnedTile"] == front["id"])
        report["ordinaryTile"] = front
        report["beforeCapture"] = reviewer.capture("ordinary-pin-before-evidence",
            {"ordinary front": (front, {fixture.front.visible_id})})
        before_path = work / "ordinary-pin-before-evidence.vsrproject"
        before = reviewer.save_evidence_snapshot(before_path)
        require(before["cameraLayout"]["pinnedTile"] == front["id"], "The ordinary pin was not saved before evidence")
        report["savedBefore"] = str(before_path)

        for name, expected, session_time, label in (
                (OUT, fixture.front, True, "mapped"), (INDEPENDENT, fixture.survey, False, "independent")):
            reviewer.result(fixture.inspection[name], "available")
            preview_capture, evidence = show_frame(reviewer, expected, session_time=session_time, label=label + "-preview")
            reviewer.click(f"Remove:{evidence['id']}")
            state = reviewer.wait(label + " evidence removed", lambda document:
                                  not any(tile["id"] == evidence["id"] for tile in document["cameraPlayer"]["tiles"]))
            player = state["cameraPlayer"]
            removal = {"evidence": evidence, "previewCapture": preview_capture, "playerAfterRemove": player,
                       "afterCapture": reviewer.capture_inspection(label + "-after-remove")}
            report["removals"].append(removal)
            # Record the observed failure before asserting: removal itself must
            # complete, and a null pin is a defect rather than a loading timeout.
            write_json(work / "pin-restoration-results.json", report)
            require(player["pinnedTile"] == front["id"],
                    f"Removing {label} evidence lost the original ordinary pin: expected {front['id']}, got {player['pinnedTile']}")
            restored_state = reviewer.wait("restored ordinary pin presented its same paused frame", lambda document:
                                           document["cameraPlayer"]["pinnedTile"] == front["id"]
                                           and ordinary_front(document)
                                           and exact_paused_frame(ordinary_front(document)))
            restored = ordinary_front(restored_state)
            removal["restoredCapture"] = reviewer.capture(label + "-restored-ordinary-pin",
                {"ordinary front": (restored, {fixture.front.visible_id})})
            saved_path = work / (label + "-removed-evidence.vsrproject")
            saved = reviewer.save_evidence_snapshot(saved_path)
            require(saved["cameraLayout"]["pinnedTile"] == front["id"]
                    and saved["cameraLayout"] == before["cameraLayout"],
                    "Removing temporary evidence changed the persistent ordinary camera layout")
            removal["savedProject"] = str(saved_path)

        reviewer.click(f"Remove:{front['id']}")
        ordinary_removed = reviewer.wait("ordinary pinned camera removed", lambda document:
                                        not any(tile["id"] == front["id"] for tile in document["cameraPlayer"]["tiles"]))
        require(ordinary_removed["cameraPlayer"]["pinnedTile"] is None,
                "Removing the ordinary pinned camera retained a stale pin")
        report["ordinaryRemoval"] = ordinary_removed["cameraPlayer"]
    except BaseException as failure:
        error = failure
        report["failure"] = f"{type(failure).__name__}: {failure}"
    finally:
        try:
            editor.close()
            verify_validation(editor.log)
            report["editorExitCode"] = editor.process.returncode
        except BaseException as failure:
            report["cleanupFailure"] = f"{type(failure).__name__}: {failure}"
            if error is None:
                error = failure
        finally:
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)
            report["passed"] = error is None
            write_json(work / "pin-restoration-results.json", report)
    if error is not None:
        raise error
    return report


def exercise_pending_unlink(args, probe, work, fixture):
    """Unlink an observation while its private Restore worker is still held."""
    from camera_project_switch_responsiveness_windows_runtime_regression import await_value, read_complete
    from review_project_windows_runtime_regression import verify_validation

    gate = work / "restore-gate"
    gate.mkdir()
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "CONTAINER_TEST_EVIDENCE_RESTORE_GATE_DIR": str(gate),
           "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer", "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    flags = ["--hidden", "--validation", "--width", "1920", "--height", "1640", "--msaa", "1",
             "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
             "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
             "--camera-position", *map(str, CAMERA), "--camera-target", "4", "1", "-2",
             "--review-project", str(fixture.project),
             "--review-recovery-dir", str(work / "review-recovery")]
    editor = CaptureEditor(probe, work / "editor", env, flags)
    print(f"Pending unlink native PID: {editor.process.pid}; log: {editor.log}", flush=True)
    reviewer = Reviewer(editor)
    report = {"passed": False, "probeExecutable": str(probe), "postRelease": [], "failure": None}
    error = None

    def ordinary_front(document):
        return next((tile for tile in document["cameraPlayer"]["tiles"]
                     if (tile["robotId"], tile["cameraId"]) == FRONT_ID and not tile["evidenceOnly"]
                     and tile["frameId"] == fixture.front.indexed_id and tile.get("outputPts") == fixture.front.output_pts
                     and tile.get("outputTimeBase") == fixture.front.time_base and tile["visible"] and not tile["playing"]), None)

    def held():
        require((gate / "entered.json").is_file() and not (gate / "exited.json").exists()
                and not (gate / "release").exists(), "The unlinked evidence Restore worker was not still held")

    try:
        first = reviewer.wait("saved inspection project", lambda document:
                              (document.get("reviewProject") or {}).get("path") == str(fixture.project), timeout=35)
        report["build"], report["gpu"] = first["build"], first["gpu"]
        if args.expected_revision:
            require(first["build"]["revision"] == args.expected_revision, first["build"])
        reviewer.start_inspection()
        reviewer.results(fixture.inspection)
        reviewer.click("View menu")
        reviewer.click("Camera player")
        editor.wait("the ordinary Camera player panel", lambda: reviewer.ui().get("cameraPanelVisible"))
        _, height = reviewer.ui()["nativeClientSize"]
        editor.keyboard("camera-layout", position=[24, 40], size=[830, height - 90])
        reviewer.set_sources(True)
        reviewer.enter("##CameraSessionPath", fixture.archive)
        reviewer.wait("ordinary archive opened through Sources", lambda document:
                      document["cameraPlayer"]["session"]["loaded"])
        reviewer.set_sources(False)
        reviewer.enter("##CameraGroupTimeNs", fixture.front.time_ns)
        paused = reviewer.wait("ordinary front paused before evidence", ordinary_front)
        front = ordinary_front(paused)
        reviewer.click(f"Pin:{front['id']}")
        pinned = reviewer.wait("ordinary camera pinned before evidence", lambda document:
                               document["cameraPlayer"]["pinnedTile"] == front["id"] and ordinary_front(document))
        original_ids = {tile["id"] for tile in pinned["cameraPlayer"]["tiles"]}
        report["ordinaryBefore"] = pinned["cameraPlayer"]
        report["beforeCapture"] = reviewer.capture("ordinary-pin-before-pending-unlink",
            {"ordinary front": (front, {fixture.front.visible_id})})
        verify_detail(reviewer.result(fixture.inspection[OUT], "available"), fixture, OUT)
        reviewer.click("Open recorded frame")
        report["entered"] = await_value(editor, "pending evidence Restore gate", lambda: read_complete(gate / "entered.json"),
                                        time.monotonic() + 20)
        held()
        reviewer.click("Unlink recording")

        def unlinked():
            detail = (reviewer.ui().get("inspection") or {}).get("detail")
            return detail if detail and detail["id"] == fixture.inspection[OUT]["id"] \
                and detail["link"] is None and detail["camera"] is None else None

        report["unlinkedDetail"] = editor.wait("the actual Unlink action removed the relation and camera detail", unlinked)
        held()
        require("Open recorded frame" not in reviewer.ui()["nativeWidgets"], "Unlinked evidence still offered Open")
        report["heldCapture"] = reviewer.capture_inspection("unlinked-while-restore-held")
        held()
        (gate / "release").touch()
        report["exited"] = await_value(editor, "the unlinked Restore gate exited", lambda: read_complete(gate / "exited.json"),
                                       time.monotonic() + 20)
        require(report["exited"]["released"], report["exited"])
        # Old probes can still prove red by presenting exact stale evidence.
        # A passing run requires the verifier's completion receipt first, so
        # opening the later independent observation cannot mask slow work.
        completion_deadline = time.monotonic() + 20
        completed_observations = 0
        previous_frame = None
        while completed_observations < 12:
            advanced = editor.keyboard("wait", frames=4)
            require(previous_frame is None or advanced["frame"] > previous_frame, "Native UI frames stopped after unlink")
            previous_frame = advanced["frame"]
            state = reviewer.observe()
            player = state["cameraPlayer"]
            report["postRelease"].append({"uiFrame": previous_frame, "player": player})
            stale = [tile for tile in player["tiles"] if tile["evidenceOnly"]]
            if stale:
                def exact_stale(document):
                    return next((tile for tile in document["cameraPlayer"]["tiles"] if tile["evidenceOnly"]
                                 and (tile["robotId"], tile["cameraId"], tile["frameId"], tile.get("outputPts"),
                                      tile.get("outputTimeBase"), tile.get("evidenceTimeNs")) ==
                                 (*fixture.front.camera, fixture.front.indexed_id, fixture.front.output_pts,
                                  fixture.front.time_base, fixture.front.time_ns) and tile["visible"]), None)
                witnessed = reviewer.wait("unlinked OUT's stale exact frame was presented", exact_stale, timeout=15)
                tile = exact_stale(witnessed)
                report["staleEvidence"] = tile
                report["staleCapture"] = reviewer.capture("unlinked-evidence-published-after-release",
                    {"unlinked OUT": (tile, {fixture.front.visible_id})})
                write_json(work / "pending-unlink-results.json", report)
                raise AssertionError("Unlinked pending OUT evidence published its exact recorded frame after Restore completed")
            require({tile["id"] for tile in player["tiles"]} == original_ids
                    and player["pinnedTile"] == front["id"] and ordinary_front(state),
                    "Invalidating pending evidence changed the original paused camera tiles or pin")
            completed = read_complete(gate / "completed.json")
            if completed:
                require(completed["phase"] == "restore-complete", completed)
                report["completed"] = completed
                completed_observations += 1
            else:
                require(time.monotonic() < completion_deadline, "The gated Restore verifier did not report completion")
            time.sleep(.1)
        report["afterCapture"] = reviewer.capture("ordinary-pin-after-pending-unlink",
            {"ordinary front": (ordinary_front(state), {fixture.front.visible_id})})
        reviewer.result(fixture.inspection[INDEPENDENT], "available")
        report["independentCapture"], evidence = show_frame(reviewer, fixture.survey, session_time=False,
                                                            label="independent-after-pending-unlink")
        report["laterIndependentEvidence"] = evidence
        reviewer.click(f"Remove:{evidence['id']}")
        reviewer.wait("later independent evidence removed and original camera restored", lambda document:
                      not any(tile["evidenceOnly"] for tile in document["cameraPlayer"]["tiles"])
                      and document["cameraPlayer"]["pinnedTile"] == front["id"] and ordinary_front(document))
    except BaseException as failure:
        error = failure
        report["failure"] = f"{type(failure).__name__}: {failure}"
    finally:
        (gate / "release").touch(exist_ok=True)
        try:
            if (gate / "entered.json").exists():
                report["exited"] = await_value(editor, "safe pending evidence release", lambda: read_complete(gate / "exited.json"),
                                               time.monotonic() + 20)
            editor.close()
            verify_validation(editor.log)
            report["editorExitCode"] = editor.process.returncode
        except BaseException as failure:
            report["cleanupFailure"] = f"{type(failure).__name__}: {failure}"
            if error is None:
                error = failure
        finally:
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)
            report["passed"] = error is None
            write_json(work / "pending-unlink-results.json", report)
    if error is not None:
        raise error
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for label in ("build-dir", "output-dir", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + label, type=Path, required=True)
    parser.add_argument("--archive-witness", type=Path, help="Reuse an end-to-end camera_session_runtime_regression.py recording")
    parser.add_argument("--mediamtx", type=Path, help="Record the fixture when --archive-witness is omitted")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--expected-revision")
    parser.add_argument("--fixture-only", action="store_true", help="Prepare persisted measurements and check the recorded frame bytes")
    parser.add_argument("--link-smoke", action="store_true", help="Also link and unlink a manually paused archive tile through Inspection")
    parser.add_argument("--supersession-only", action="store_true", help="Open B while A's private Restore verification remains held")
    parser.add_argument("--pin-restoration-only", action="store_true", help="Remove mapped and independent evidence and restore the ordinary native camera pin")
    parser.add_argument("--pending-unlink-only", action="store_true", help="Unlink OUT while its private Restore worker is held and reject later stale evidence")
    parser.add_argument("--build-only", action="store_true", help="Link the private native probe without preparing or running fixtures")
    args = parser.parse_args()
    require(sum((args.supersession_only, args.pin_restoration_only, args.pending_unlink_only)) <= 1,
            "Select only one focused evidence regression")
    require(args.build_only or args.archive_witness or args.mediamtx,
            "Provide --archive-witness or a loopback --mediamtx executable")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.build_dir = args.build_dir.resolve(strict=True)
    args.renderer = (args.build_dir / "VulkanSceneRenderer.exe").resolve(strict=True)
    for name in ("ffmpeg", "ffprobe", "mediamtx", "archive_witness", "probe_exe"):
        path = getattr(args, name)
        if path is not None:
            setattr(args, name, path.resolve(strict=True))
    work = Path(mkdtemp(prefix="inspection-evidence-", dir=args.output_dir.resolve()))
    print(f"Native inspection evidence {work}", flush=True)
    if args.build_only:
        gated = args.supersession_only or args.pending_unlink_only
        probe = args.probe_exe or build_inspection_probe(args.build_dir, work, supersession=gated)
        write_json(work / "probe.json", {"executable": str(probe), "supersession": args.supersession_only,
                                        "pendingUnlink": args.pending_unlink_only})
        return
    fixture = make_fixture(args, work)
    evidence = {"project": str(fixture.project), "projectFingerprint": fingerprint(fixture.project),
                "recordingRevision": fixture.evidence[OUT]["revision"], "recordingGap": fixture.gap,
                "frontFrame": vars(fixture.front), "surveyFrame": vars(fixture.survey)}
    if not args.fixture_only:
        probe = args.probe_exe or build_inspection_probe(args.build_dir, work,
                                                      supersession=args.supersession_only or args.pending_unlink_only)
        if args.supersession_only:
            run = exercise_supersession
        elif args.pin_restoration_only:
            run = exercise_pin_restoration
        elif args.pending_unlink_only:
            run = exercise_pending_unlink
        else:
            run = exercise
        evidence.update(run(args, probe, work, fixture))
    require(archive_inventory(fixture.project.parent) == fixture.digests,
            "Native inspection and evidence queries changed the saved project or its sources")
    write_json(work / "results.json", evidence)
    print("Inspection evidence regression passed", flush=True)


if __name__ == "__main__":
    main()
