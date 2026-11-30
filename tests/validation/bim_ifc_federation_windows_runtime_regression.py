"""Replay the IFC Sources workflow against a native Windows Release editor.

The private renderer probe uses normal IFC Sources requests and viewport picking.
The run verifies exact source identities, shared positioning, workspace reopen,
visibility, source-only reload, and rollback with Vulkan synchronization validation.
"""

import argparse
import json
import math
import os
from pathlib import Path
from shutil import copyfile
from tempfile import mkdtemp

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


FIXTURES = REPO / 'tests/fixtures/bim'
WALL_GUID = '3000000000000000000027'
WALL_SOURCE_ID = '#27'
CONTROL_POINT_SOURCE_ID = '#47'

REQUEST = r'''
  auto request = gui.consumeIfcSourcesRequest();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  std::string action, probeError;
  std::optional<uint32_t> pickId;
  std::optional<bool> viewpointRestored;
  static std::unordered_map<std::string, ui::ViewpointSnapshotState> viewpoints;
  if (probe) {
    try {
      const auto data = nlohmann::json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "aim") {
        auto* camera = subs_.cameraController ? subs_.cameraController->camera() : nullptr;
        if (!camera) throw std::runtime_error("The probe could not find the active camera.");
        const auto eye = data.at("eye").get<std::array<float, 3>>();
        camera->setPosition({eye[0], eye[1], eye[2]});
        camera->setYawPitch(data.at("yaw").get<float>(), data.value("pitch", 0.0f));
        refreshCameraData();
      } else if (action == "pick") {
        const auto extent = svc_.swapChainManager.extent();
        const double x = extent.width * 0.5;
        const double y = extent.height * 0.5;
        uint32_t sampled = 0;
        if (samplePickIdAtCursor(x, y, sampled)) pickId = sampled;
        clearSelectedMeshNode();
        selectMeshNodeAtCursor(x, y);
      } else if (action == "capture-viewpoint") {
        auto view = currentViewpointSnapshot();
        // Simulate an index from a different aggregate ordering while keeping
        // the real, captured source-scoped identity.
        if (data.contains("staleIndex"))
          view.selectedBimObjectIndex = data.at("staleIndex").get<uint32_t>();
        viewpoints.insert_or_assign(data.at("name").get<std::string>(), std::move(view));
      } else if (action == "restore-viewpoint") {
        viewpointRestored = restoreViewpointSnapshot(viewpoints.at(data.at("name").get<std::string>()));
      } else if (action == "screenshot") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()), true);
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        const auto decode = [&] {
          if (action == "add") return Command::Add;
          if (action == "open") return Command::Open;
          if (action == "save") return Command::Save;
          if (action == "visibility") return Command::SetVisibility;
          if (action == "reload") return Command::Reload;
          throw std::runtime_error("Unknown IFC federation probe action");
        };
        request = ui::IfcSourcesRequest{
            .command = decode(),
            .documentGeneration = ifcFederation_ ? ifcFederation_->generation : 0,
            .sourceKey = data.value("sourceKey", std::string{}),
            .path = data.value("path", std::string{}),
            .name = data.value("name", std::string{}),
            .visible = data.value("visible", true)};
      }
    } catch (const std::exception& failure) {
      probeError = failure.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    using Json = nlohmann::json;
    const auto fingerprint = [](const util::ContentFingerprint& revision) {
      return Json{{"sha256", revision.digest}, {"byteSize", revision.byteSize}};
    };
    Json sources = Json::array(), objects = Json::array(), selected = nullptr, installed = Json::array();
    for (size_t i = 0; i < state.rows.size(); ++i) {
      const auto& row = state.rows[i];
      const auto& saved = session.active.workspace.sources[i];
      sources.push_back({{"key", row.key}, {"name", row.name}, {"path", row.path},
          {"visible", row.visible}, {"status", row.status}, {"placed", row.placed},
          {"sourceDiagnostic", row.diagnostic}, {"coordinateEvidence", row.coordinateEvidence},
          {"coordinateReference", saved.coordinateReference}, {"fingerprint", fingerprint(saved.fingerprint)},
          {"metresPerSourceUnit", row.metresPerSourceUnit ? Json(*row.metresPerSourceUnit) : Json(nullptr)},
          {"projectFromSourceMeters", saved.projectFromSourceMeters ? Json(*saved.projectFromSourceMeters) : Json(nullptr)}});
    }
    if (subs_.bimManager && subs_.bimManager->hasScene()) {
      const auto& manager = *subs_.bimManager;
      const auto filter = currentBimDrawFilter();
      for (const auto& value : manager.modelSourceFingerprints()) installed.push_back(fingerprint(value));
      for (uint32_t object = 0; object < manager.objectData().size(); ++object) {
        const auto metadata = manager.metadataForObject(object);
        if (!metadata) continue;
        const auto source = ifc::SplitIfcFederationSourceId(metadata->sourceId);
        if (!source) continue;
        const auto origin = manager.objectData()[object].model[3];
        Json row{{"index", object}, {"sourceKey", std::string(source->sourceKey)},
                 {"sourceId", std::string(source->rawSourceId)}, {"guid", std::string(metadata->guid)},
                 {"productIdentity", metadata->productIdentityId}, {"fireRating", std::string(metadata->fireRating)},
                 {"visible", bimObjectVisibleByLayer(object) && manager.objectMatchesFilter(object, filter)},
                 {"origin", {origin.x, origin.y, origin.z}}};
        if (object == selectedBimObjectIndex_) selected = row;
        objects.push_back(std::move(row));
      }
    }
    Json response{{"action", action}, {"error", probeError}, {"build", rendererBuildMetadata()},
        {"generation", state.documentGeneration}, {"workspaceKey", session.active.workspace.key},
        {"workspacePath", state.workspacePath}, {"busy", state.busy}, {"failed", state.diagnosticIsError},
        {"diagnostic", state.diagnostic}, {"sources", sources}, {"objects", objects},
        {"selected", selected}, {"installedFingerprints", installed},
        {"materialCount", subs_.sceneManager ? subs_.sceneManager->materialCount() : 0},
        {"viewpointRestored", viewpointRestored ? Json(*viewpointRestored) : Json(nullptr)},
        {"gpuPickId", pickId ? Json(*pickId) : Json(nullptr)}};
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    unit = REPO / 'src/renderer/core/RendererFrontendIfcFederation.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, '  const auto request = gui.consumeIfcSourcesRequest();\n', REQUEST)
    code = replace_once(code, '  if (!request && !ifcFederation_) return;\n',
                        '  if (!probe && !request && !ifcFederation_) return;\n')
    publication = '  gui.setIfcSourcesUiState(std::move(state));\n'
    code = replace_once(code, publication, OBSERVATION + publication)
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/renderer/scene/CameraController.h"\n'
            '#include <fstream>\n#include <unordered_map>\n#include <GLFW/glfw3.h>\n' + code)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, unit, code, target)])


def source(state, role):
    rows = [row for row in state['sources'] if row['name'] == role]
    assert len(rows) == 1, state
    return rows[0]


def occurrence(state, source_key, raw_id):
    rows = [row for row in state['objects'] if (row['sourceKey'], row['sourceId']) == (source_key, raw_id)]
    assert len(rows) == 1, (source_key, raw_id, state)
    return rows[0]


def selected_wall(state, source_key, rating):
    selected = state['selected']
    assert selected and (selected['sourceKey'], selected['sourceId'], selected['guid']) == (
        source_key, WALL_SOURCE_ID, WALL_GUID), state
    assert selected['fireRating'] == rating and selected['visible'], selected
    return selected


def point(actual, expected):
    assert len(actual) == len(expected) == 3, (actual, expected)
    assert all(math.isclose(value, target, rel_tol=0.0, abs_tol=1e-4)
               for value, target in zip(actual, expected, strict=True)), (actual, expected)


def fingerprint(path):
    return {'sha256': digest(path), 'byteSize': path.stat().st_size}


def check_installation(state, arch_key, structure_key, structure_wall=(12, 0, -2)):
    assert not state['failed'] and len(state['objects']) == 4, state
    arch_wall = occurrence(state, arch_key, WALL_SOURCE_ID)
    structural_wall = occurrence(state, structure_key, WALL_SOURCE_ID)
    assert arch_wall['guid'] == structural_wall['guid'] == WALL_GUID, state
    assert arch_wall['productIdentity'] != structural_wall['productIdentity'], state
    assert all(row['visible'] for row in state['objects']), state
    point(arch_wall['origin'], (0, 0, 0))
    point(structural_wall['origin'], structure_wall)
    point(occurrence(state, arch_key, CONTROL_POINT_SOURCE_ID)['origin'], (10, 0, 0))
    point(occurrence(state, structure_key, CONTROL_POINT_SOURCE_ID)['origin'], (10, 0, 0))


def verify_build(state, expected_revision):
    build = state['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build


def wait_operation(editor, action, **fields):
    previous = editor.command('snapshot')['generation']
    editor.command(action, **fields)
    result = editor.state(action, lambda state: not state['busy'] and
                          (state['failed'] or state['generation'] > previous))
    assert not result['failed'] and result['generation'] == previous + 1, result
    return result


def pick_wall(editor, eye, yaw, expected_key, rating):
    editor.command('aim', eye=eye, yaw=yaw)
    editor.command('snapshot')
    return selected_wall(editor.command('pick'), expected_key, rating)


def verify_saved(path, arch, structure, arch_key, structure_key):
    saved = json.loads(path.read_bytes())
    assert saved['format'] == 'VulkanSceneRendererIfcFederation' and saved['version'] == 1, saved
    rows = {row['key']: row for row in saved['sources']}
    assert rows.keys() == {arch_key, structure_key}, rows
    for key, model, visible, unit in ((arch_key, arch, True, 0.001), (structure_key, structure, False, 1.0)):
        row = rows[key]
        reference = Path(row['path'])
        assert not reference.is_absolute() and (path.parent / reference).resolve() == model, row
        assert row['fingerprint'] == fingerprint(model), row
        assert row['metresPerSourceUnit'] == unit and row['visible'] == visible, row
        assert row['coordinateReference'].startswith('EPSG:25832'), row
        assert len(row['projectFromSourceMeters']) == 16, row
    assert saved['selection'] == {
        'sourceKey': arch_key, 'fingerprint': fingerprint(arch),
        'ifcGuid': WALL_GUID, 'ifcSourceId': WALL_SOURCE_ID}, saved
    return saved


def exercise(probe, work, expected_revision):
    models = work / 'models'
    models.mkdir()
    project = work / 'review'
    project.mkdir()
    arch = models / 'architecture-échelle.ifc'
    structure = models / 'structure-révision.ifc'
    copyfile(FIXTURES / 'federation-architecture-millimetres.ifc', arch)
    copyfile(FIXTURES / 'federation-structure-metres.ifc', structure)
    workspace = project / 'coordination-épreuve.vsrfederation'
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    flags = ['--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
             '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
             '--render-technique', 'deferred-raster', '--sky', 'plain',
             '--asset-cache-dir', str(work / 'cache'), '--review-recovery-dir', str(work / 'recovery')]

    first = ReviewEditor(probe, work / 'editor-create', environment, flags)
    try:
        verify_build(first.command('snapshot'), expected_revision)
        one = wait_operation(first, 'add', path=str(arch), name='Architecture')
        assert len(one['objects']) == 2, one
        two = wait_operation(first, 'add', path=str(structure), name='Structure')
        arch_key, structure_key = source(two, 'Architecture')['key'], source(two, 'Structure')['key']
        check_installation(two, arch_key, structure_key)
        assert two['installedFingerprints'] == [fingerprint(arch), fingerprint(structure)], two
        assert source(two, 'Architecture')['metresPerSourceUnit'] == 0.001, two
        assert source(two, 'Structure')['metresPerSourceUnit'] == 1.0, two
        pick_wall(first, (0, 1.25, 8), 90, arch_key, 'EI 60')
        pick_wall(first, (18, 1.25, -2), 180, structure_key, 'EI 90')
        pick_wall(first, (0, 1.25, 8), 90, arch_key, 'EI 60')

        hidden = wait_operation(first, 'visibility', sourceKey=structure_key, visible=False)
        assert source(hidden, 'Structure')['status'] == 'Hidden', hidden
        assert hidden['installedFingerprints'] == [fingerprint(arch)], hidden
        assert hidden['materialCount'] <= two['materialCount'], hidden
        assert {row['sourceKey'] for row in hidden['objects']} == {arch_key}, hidden
        selected_wall(hidden, arch_key, 'EI 60')
        saved_state = wait_operation(first, 'save', path=str(workspace))
        assert Path(saved_state['workspacePath']) == workspace, saved_state
        saved = verify_saved(workspace, arch, structure, arch_key, structure_key)
        first.close()
    finally:
        if first.process.poll() is None:
            first.process.kill()
            first.process.wait(30)

    reopened = ReviewEditor(probe, work / 'editor-reopen', environment, flags)
    try:
        initial = reopened.command('snapshot')
        verify_build(initial, expected_revision)
        assert not initial['workspaceKey'] and not initial['objects'], initial
        restored = wait_operation(reopened, 'open', path=str(workspace))
        assert restored['workspaceKey'] == saved['key'], restored
        assert Path(restored['workspacePath']) == workspace and len(restored['sources']) == 2, restored
        assert source(restored, 'Structure')['status'] == 'Hidden', restored
        assert {row['sourceKey'] for row in restored['objects']} == {arch_key}, restored
        selected_wall(restored, arch_key, 'EI 60')
        shown = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=True)
        check_installation(shown, arch_key, structure_key)
        selected_wall(shown, arch_key, 'EI 60')
        material_count = shown['materialCount']

        unrelated_index = occurrence(shown, structure_key, WALL_SOURCE_ID)['index']
        reopened.command('capture-viewpoint', name='architecture', staleIndex=unrelated_index)
        pick_wall(reopened, (18, 1.25, -2), 180, structure_key, 'EI 90')
        reopened.command('capture-viewpoint', name='structure')
        pick_wall(reopened, (0, 1.25, 8), 90, arch_key, 'EI 60')
        hidden_again = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=False)
        assert hidden_again['materialCount'] <= material_count, hidden_again
        refused = reopened.command('restore-viewpoint', name='structure')
        assert refused['viewpointRestored'] is False, refused
        selected_wall(refused, arch_key, 'EI 60')

        shown_again = wait_operation(reopened, 'visibility', sourceKey=structure_key, visible=True)
        assert shown_again['materialCount'] == material_count, shown_again
        identical = wait_operation(reopened, 'reload', sourceKey=structure_key)
        check_installation(identical, arch_key, structure_key)
        selected_wall(identical, arch_key, 'EI 60')
        assert identical['materialCount'] == material_count, identical
        assert identical['installedFingerprints'] == shown['installedFingerprints'], identical

        before_revision = fingerprint(structure)
        old_bytes = structure.read_bytes()
        original = b'#20=IFCCARTESIANPOINT((4.,0.,0.));'
        assert old_bytes.count(original) == 1, structure
        structure.write_bytes(old_bytes.replace(original, b'#20=IFCCARTESIANPOINT((5.5,0.,0.));'))
        after_revision = fingerprint(structure)
        assert before_revision != after_revision, structure
        # If the worker reopens Architecture as part of this operation, its
        # file is unavailable. The previously installed snapshot must suffice.
        unavailable_arch = arch.with_suffix('.held-for-structure-reload')
        arch.rename(unavailable_arch)
        try:
            revised = wait_operation(reopened, 'reload', sourceKey=structure_key)
        finally:
            unavailable_arch.rename(arch)
        check_installation(revised, arch_key, structure_key, structure_wall=(12, 0, -3.5))
        selected_wall(revised, arch_key, 'EI 60')
        assert source(revised, 'Architecture')['fingerprint'] == fingerprint(arch), revised
        assert source(revised, 'Structure')['fingerprint'] == after_revision, revised
        assert source(revised, 'Structure')['projectFromSourceMeters'] == source(shown, 'Structure')[
            'projectFromSourceMeters'], revised
        assert revised['installedFingerprints'] == [fingerprint(arch), after_revision], revised
        assert revised['materialCount'] == material_count, revised
        pick_wall(reopened, (18, 1.25, -3.5), 180, structure_key, 'EI 90')
        restored_viewpoint = reopened.command('restore-viewpoint', name='architecture')
        assert restored_viewpoint['viewpointRestored'] is True, restored_viewpoint
        selected_wall(restored_viewpoint, arch_key, 'EI 60')

        structure.write_bytes(b'This deliberately corrupted test copy is not IFC STEP.\n')
        reopened.command('reload', sourceKey=structure_key)
        failed = reopened.state('failed structure reload', lambda state: not state['busy'] and state['failed'])
        assert failed['diagnostic'] and failed['generation'] == revised['generation'], failed
        assert failed['objects'] == revised['objects'] and failed['selected'] == revised['selected'], failed
        assert failed['sources'] == revised['sources'], failed
        assert failed['installedFingerprints'] == revised['installedFingerprints'], failed
        assert failed['materialCount'] == material_count, failed
        assert fingerprint(structure) != source(failed, 'Structure')['fingerprint'], failed

        reopened.command('aim', eye=[19, 12, 19], yaw=120, pitch=-25)
        screenshot = work / 'ifc-federation-after-failed-reload.png'
        reopened.command('screenshot', path=str(screenshot))
        reopened.wait('federated IFC viewport image', lambda: screenshot.is_file() and screenshot.stat().st_size > 0)
        reopened.close()
    finally:
        if reopened.process.poll() is None:
            reopened.process.kill()
            reopened.process.wait(30)
    print('Verified scoped IFC picks, surveyed alignment, restart, one-source reload, and failed-reload retention.', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-ifc-federation-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    executable = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    exercise(executable.resolve(strict=True), work, args.expected_revision)


if __name__ == '__main__':
    main()
