"""Review an IFC revision pair in the native Windows Release editor.

The private renderer probe submits ordinary comparison UI requests. It checks
source identity, independent findings, camera stability, effective BIM
visibility, and the exported report with Vulkan synchronization validation.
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
APERTURE = '3000000000000000000027'
MOVED = '3000000000000000000047'
PROPERTY = '3000000000000000000067'
REORDERED = '3000000000000000000087'
WALLS = {APERTURE, MOVED, PROPERTY, REORDERED}

REQUEST = r'''
  auto request = gui.consumeBimRevisionCompareUiRequests();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  std::string action, error;
  if (probe) {
    try {
      const auto data = nlohmann::json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "baseline") request.captureBaseline = true;
      else if (action == "load") request.loadRevisedPath = data.at("path").get<std::string>();
      else if (action == "compare") request.compare = ui::BimRevisionCompareStart{
          data.at("tolerance").get<double>(), data.at("set").get<std::string>()};
      else if (action == "frame") request.frameRow = data.at("row").get<size_t>();
      else if (action == "select") request.selectRow = data.at("row").get<size_t>();
      else if (action == "merge-camera") {
        if (!mergeSceneModel(data.at("path").get<std::string>(), geometry::gltf::GltfMergeOptions{}))
          throw std::runtime_error("Failed to append the authored camera fixture");
      } else if (action == "choose-authored") {
        (void)setGltfCameraNode(cameraNodeByName(data.at("name").get<std::string>()));
      }
      else if (action == "display") {
        const auto side = data.at("side").get<std::string>();
        if (side == "before") request.display = ui::BimRevisionDisplay::Before;
        else if (side == "after") request.display = ui::BimRevisionDisplay::After;
        else if (side == "both") request.display = ui::BimRevisionDisplay::Both;
        else throw std::runtime_error("Unknown test display mode");
        request.isolate = data.at("isolate").get<bool>();
      } else if (action == "export") request.exportPath = data.at("path").get<std::string>();
      else if (action == "screenshot") requestScreenshot(data.at("path").get<std::string>());
      else if (action == "close-overlay") request.selectRow = state.selected;
      else if (action == "clear") request.clear = true;
      else if (action == "close") glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      else if (action != "snapshot") throw std::runtime_error("Unknown revision test action");
    } catch (const std::exception& failure) {
      error = failure.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    using Json = nlohmann::json;
    Json findings = Json::array(), camera = Json::array(), visible = Json::object(), projectedCentre = nullptr;
    for (const auto& item : state.result.changes)
      findings.push_back({{"kind", FindingCode(item.kind)}, {"identity", item.identity}});
    for (glm::length_t col = 0; col < 4; ++col)
      for (glm::length_t row = 0; row < 4; ++row)
        camera.push_back(buffers_.cameraData.viewProj[col][row]);
    if (subs_.bimManager && subs_.bimManager->hasScene()) {
      const auto& bim = *subs_.bimManager;
      const auto filter = currentBimDrawFilter();
      for (uint32_t index = 0; index < bim.objectData().size(); ++index) {
        const auto meta = bim.metadataForObject(index);
        if (!meta || meta->guid.empty()) continue;
        auto& count = visible[std::string(meta->guid)];
        if (count.is_null()) count = 0u;
        if (bimObjectVisibleByLayer(index) && bim.objectMatchesFilter(index, filter))
          count = count.get<unsigned>() + 1u;
      }
      if (state.toRenderer(bim)) {
        glm::dvec3 lo(std::numeric_limits<double>::infinity()), hi(-std::numeric_limits<double>::infinity());
        for (const auto* lines : {&state.beforeRenderer, &state.afterRenderer})
          for (const auto& line : *lines)
            for (const auto& point : line) {
              lo = glm::min(lo, point);
              hi = glm::max(hi, point);
            }
        const auto* main = ImGui::GetMainViewport();
        const auto projected = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
            glm::dvec2(main->Size.x, main->Size.y), (lo + hi) * 0.5);
        if (projected) projectedCentre = {projected->screenPixels.x + main->Pos.x,
                                          projected->screenPixels.y + main->Pos.y};
      }
    }
    const auto viewport = gui.workspaceLayout(false, false).center;
    Json response{{"action", action}, {"error", error}, {"build", rendererBuildMetadata()},
                  {"loading", modelLoadPending()}, {"working", state.job.valid()},
                  {"active", state.activeSource ? util::pathToUtf8(state.activeSource->path) : ""},
                  {"baseline", state.baseline ? util::pathToUtf8(state.baseline->path) : ""},
                  {"revision", state.revision ? util::pathToUtf8(state.revision->path) : ""},
                  {"diagnostic", state.diagnostic}, {"failed", state.diagnosticIsError},
                  {"findings", findings}, {"camera", camera}, {"visible", visible},
                  {"projectedCentre", projectedCentre},
                  {"viewportCentre", {viewport.position.x + viewport.size.x * 0.5f,
                                      viewport.position.y + viewport.size.y * 0.5f}},
                  {"beforeEdges", state.beforeLines.size()}, {"afterEdges", state.afterLines.size()}};
    appendCameraProjectionTelemetry(response);
    const auto& eye = buffers_.cameraData.cameraWorldPosition;
    response["eye"] = {eye.x, eye.y, eye.z};
    response["selected"] = state.selected ? Json(*state.selected) : Json(nullptr);
    response["display"] = static_cast<int>(state.display);
    response["isolated"] = state.isolated;
    const auto mainPosition = ImGui::GetMainViewport()->Pos;
    response["viewportBounds"] = {viewport.position.x - mainPosition.x, viewport.position.y - mainPosition.y,
                                   viewport.size.x, viewport.size.y};
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    unit = REPO / 'src/renderer/core/RendererFrontendBimRevisionCompare.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, '  const auto request = gui.consumeBimRevisionCompareUiRequests();\n', REQUEST)
    code = replace_once(code, '  if (!request.captureBaseline && !request.compare && !request.cancel && !request.clear &&\n',
                        '  if (!probe && !request.captureBaseline && !request.compare && !request.cancel && !request.clear &&\n')
    end = '  publishBimRevisionComparisonUi();\n}\n\nstd::shared_ptr<const std::vector<uint8_t>>'
    code = replace_once(code, end, '  publishBimRevisionComparisonUi();\n' + OBSERVATION
                        + '}\n\nstd::shared_ptr<const std::vector<uint8_t>>')
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/renderer/bim/BimMeasurementSnapping.h"\n'
            '#include "Container/geometry/GltfMerge.h"\n'
            '#include <fstream>\n#include <GLFW/glfw3.h>\n' + code)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, unit, code, target)])


def verify_report(report, before, after):
    assert report['schema'] == 'container.bim-revision-comparison' and report['version'] == 1, report
    for key, source in (('baseline', before), ('revision', after)):
        assert Path(report[key]['path']) == source, report
        assert report[key]['sha256'] == digest(source) and report[key]['bytes'] == source.stat().st_size, report
    assert report['options']['lengthToleranceMeters'] == 0.001, report
    assert report['options']['propertySet'] == 'Pset_WallCommon', report
    shape = [row for row in report['findings'] if row['identity'] == APERTURE]
    assert [row['kind'] for row in shape] == ['shape'], shape
    moved = [row for row in report['findings'] if row['identity'] == MOVED]
    assert {row['kind'] for row in moved} == {'bounds', 'placement'}, moved
    pose = next(row for row in moved if row['kind'] == 'placement')
    first = pose['baseline']['placementMetresColumnMajor'][12]
    last = pose['revision']['placementMetresColumnMajor'][12]
    assert math.isclose(last - first, 1.25, abs_tol=1e-6), pose
    properties = [row for row in report['findings'] if row['identity'] == PROPERTY]
    assert [row['kind'] for row in properties] == ['property'], properties
    rating = properties[0]
    assert rating['property'] == {'set': 'Pset_WallCommon', 'name': 'FireRating'}, rating
    assert (rating['beforeValue'], rating['afterValue']) == ('EI 60', 'EI 90'), rating
    assert all(row['identity'] != REORDERED for row in report['findings']), report


def compare_revisions(editor, before, after, expected_revision):
    initial = editor.state('the baseline IFC loads', lambda s: not s['loading'] and
                           s['active'] and Path(s['active']) == before and WALLS <= s['visible'].keys())
    assert initial['build']['configuration'] == 'Release', initial
    if expected_revision:
        actual = initial['build']['revision']
        assert actual.startswith(expected_revision) and not actual.endswith('-dirty'), initial
    editor.command('baseline')
    captured = editor.state('the baseline snapshot finishes', lambda s: not s['working'])
    assert not captured['failed'] and Path(captured['baseline']) == before, captured
    editor.command('load', path=str(after))
    loaded = editor.state('the revised IFC loads', lambda s: not s['loading'] and s['active'] and Path(s['active']) == after)
    editor.command('compare', tolerance=0.001, set='Pset_WallCommon')
    checked = editor.state('the revision comparison finishes', lambda s: not s['working'])
    assert not checked['failed'] and Path(checked['revision']) == after, checked
    row, = (i for i, finding in enumerate(checked['findings'])
            if finding == {'kind': 'shape', 'identity': APERTURE})
    return initial, loaded, checked, row


def export_report(editor, destination, before, after):
    exported = editor.command('export', path=str(destination))
    assert not exported['failed'], exported
    verify_report(json.loads(destination.read_bytes()), before, after)
    return exported


def exercise(probe, work, expected_revision):
    before = work / 'baseline-échelle.ifc'
    after = work / 'revision-ouverture.ifc'
    copyfile(FIXTURES / 'revision-before-millimetres.ifc', before)
    copyfile(FIXTURES / 'revision-after-metres.ifc', after)
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    flags = ['--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
             '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
             '--render-technique', 'deferred-raster', '--sky', 'plain', '--bim-model', str(before),
             '--asset-cache-dir', str(work / 'cache'), '--review-recovery-dir', str(work / 'recovery')]
    editor = ReviewEditor(probe, work / 'editor', environment, flags)
    try:
        _, _, checked, row = compare_revisions(editor, before, after, expected_revision)
        export_report(editor, work / 'revision-report.json', before, after)

        framed = editor.command('frame', row=row)
        assert 0 < framed['beforeEdges'] < framed['afterEdges'], framed
        assert framed['projectedCentre'] and all(abs(a - b) <= 2.0 for a, b in
                zip(framed['projectedCentre'], framed['viewportCentre'], strict=True)), framed
        for side in ('before', 'after', 'both'):
            active = editor.command('display', side=side, isolate=True)
            assert active['camera'] == framed['camera'], active
            assert all(active['visible'][guid] == 0 for guid in WALLS - {APERTURE}), active
            assert (active['visible'][APERTURE] > 0) == (side != 'before'), active
            image = work / f'wall-{side}.png'
            editor.command('screenshot', path=str(image))
            editor.wait(f'the {side} overlay screenshot', lambda: image.is_file() and image.stat().st_size > 0)
        closed = editor.command('close-overlay')
        assert closed['revision'] and closed['findings'] == checked['findings'], closed
        assert not closed['beforeEdges'] and not closed['afterEdges'], closed
        assert all(closed['visible'][guid] > 0 for guid in WALLS), closed
        cleared = editor.command('clear')
        assert not cleared['baseline'] and not cleared['revision'] and not cleared['findings'], cleared
        assert all(cleared['visible'][guid] > 0 for guid in WALLS), cleared
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    print('Verified IFC revisions, fixed-camera overlays, isolation, and both report fingerprints.', flush=True)


def capture_overlay_ink(editor, path, state):
    import numpy as np
    from PIL import Image

    receipt = path.with_suffix('.png.capture.json')
    editor.command('screenshot', path=str(path))
    editor.wait('the composed overlay screenshot', lambda: path.is_file() and receipt.is_file())
    metadata = json.loads(receipt.read_bytes())
    assert metadata['source'] == 'window' and metadata['includesUi'], metadata
    with Image.open(path) as image:
        pixels = np.asarray(image.convert('RGB'))
    x, y, w, h = map(round, state['viewportBounds'])
    assert 0 <= x < x + w <= pixels.shape[1] and 0 <= y < y + h <= pixels.shape[0], state['viewportBounds']
    crop = pixels[y:y+h, x:x+w]
    # ImGui feeds these RGB values to the linear framebuffer. Count the resulting sRGB PNG ink.
    linear = np.array(((255, 197, 111), (87, 221, 242))) / 255.
    srgb = np.rint(255. * (1.055 * linear ** (1. / 2.4) - .055)).astype(np.uint8)
    return [int(np.all(crop == color, axis=2).sum()) for color in srgb]


def camera_inventory(state):
    inventory = state['gltfCameraAuthoring']
    assert not inventory['truncated'] and len(inventory['authored']) == 1 and len(inventory['cameras']) == 2, inventory
    return {key: inventory[key] for key in ('asset', 'revision', 'publications', 'authored', 'evaluated', 'rests', 'cameras')}


def exercise_focus_case(probe, work, layer_dir, expected_revision, before, after, camera, technique, authored):
    from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_environment, layer_files, verify_layers

    work.mkdir(parents=True)
    validation_library, layer_receipt = layer_files(layer_dir, VALIDATION)
    environment = layer_environment(work, {}, layer_dir, None)
    flags = ['--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
             '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
             '--render-technique', technique, '--sky', 'plain', '--model', str(camera),
             '--bim-model', str(before), '--bim-import-scale', '1',
             '--camera-position', '0', '2', '8', '--camera-target', '0', '1.2', '0',
             '--editor-layout', str(work / 'imgui.ini'), '--asset-cache-dir', str(work / 'cache'),
             '--review-recovery-dir', str(work / 'recovery')]
    editor = ReviewEditor(probe, work / 'editor', environment, flags)
    try:
        _, loaded, compared, row = compare_revisions(editor, before, after, expected_revision)
        # Loading the revised IFC can replace the primary glTF, so append the camera to the live revised scene.
        if not loaded['gltfCameraAuthoring']['cameras']:
            merged = editor.command('merge-camera', path=str(camera))
            assert Path(merged['active']) == Path(merged['revision']) == after and merged['findings'] == compared['findings'], merged
        if authored:
            editor.command('choose-authored', name='Front')
            view = editor.state('the chosen authored camera is rendered', lambda s: s['eye'] == [100., 2., 8.])
            assert view['gltfCameraAuthoring']['selectedSourceNode'] >= 0, view
        else:
            view = editor.command('snapshot')
            assert view['gltfCameraAuthoring']['selectedSourceNode'] == -1, view
        sources = camera_inventory(view)
        selected = editor.command('select', row=row)
        assert selected['selected'] == row and selected['camera'] == view['camera'], selected
        exported = export_report(editor, work / 'revision-report.json', before, after)
        assert exported['camera'] == view['camera'], exported
        isolated = editor.command('display', side='both', isolate=True)
        assert isolated['selected'] == row and isolated['isolated'] and isolated['camera'] == view['camera'], isolated
        assert isolated['visible'][APERTURE] > 0 and all(isolated['visible'][guid] == 0 for guid in WALLS - {APERTURE}), isolated
        proof = {'technique': technique, 'authored': authored, 'layer': layer_receipt, 'initial': isolated}
        if authored:
            assert capture_overlay_ink(editor, work / 'authored-offscreen.png', isolated) == [0, 0]
            if technique == 'forward-raster':
                rejected = editor.command('frame', row=len(compared['findings']))
                assert rejected['failed'] and 'finding is no longer available' in rejected['diagnostic'].lower(), rejected
                for key in ('camera', 'gltfCameraAuthoring', 'selected', 'visible', 'display', 'isolated', 'beforeEdges', 'afterEdges'):
                    assert rejected[key] == isolated[key], (key, isolated, rejected)
                proof['rejected'] = rejected
        framed = editor.command('frame', row=row)
        assert not framed['failed'] and not framed['diagnostic'] and framed['selected'] == row, framed
        assert framed['visible'] == isolated['visible'] and framed['isolated'] and framed['display'] == isolated['display'], framed
        assert 0 < framed['beforeEdges'] < framed['afterEdges'] and framed['findings'] == compared['findings'], framed
        assert framed['camera'] != view['camera'] and framed['gltfCameraAuthoring']['selectedSourceNode'] == -1, framed
        assert camera_inventory(framed) == sources, 'Frame finding modified authored camera sources'
        assert framed['projectedCentre'] and all(abs(a - b) <= 2.0 for a, b in
            zip(framed['projectedCentre'], framed['viewportCentre'], strict=True)), framed
        ink = capture_overlay_ink(editor, work / 'framed-finding.png', framed)
        assert min(ink) > 40, ink
        proof.update(framed=framed, overlayPixels=ink)
        editor.close()
        verify_layers(editor.log.read_text(encoding='utf-8', errors='replace'), validation_library, None)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    (work / 'results.json').write_text(json.dumps(proof, indent=2) + '\n', encoding='utf-8')
    return proof


def exercise_authored_focus(probe, work, layer_dir, expected_revision):
    from bim_service_routes_runtime_regression import write_camera

    before, after, camera = work / 'baseline.ifc', work / 'revision.ifc', work / 'authored-camera.gltf'
    copyfile(FIXTURES / 'revision-before-millimetres.ifc', before)
    copyfile(FIXTURES / 'revision-after-metres.ifc', after)
    write_camera(camera)
    asset = json.loads(camera.read_bytes())
    asset['nodes'][1]['translation'][0] = 100.
    camera.write_text(json.dumps(asset) + '\n', encoding='utf-8')
    hashes = {path: digest(path) for path in (before, after, camera)}
    for technique in ('forward-raster', 'deferred-raster'):
        group = work / technique
        args = (layer_dir, expected_revision, before, after, camera, technique)
        control = exercise_focus_case(probe, group / 'viewport', *args, False)
        authored = exercise_focus_case(probe, group / 'authored', *args, True)
        assert authored['framed']['camera'] == control['framed']['camera'], group
        assert authored['overlayPixels'] == control['overlayPixels'], group
        print(f'{technique}: native Frame finding aligned both overlays with the viewport control.', flush=True)
    assert all(digest(path) == old for path, old in hashes.items()), hashes
    (work / 'inputs.json').write_text(json.dumps({path.name: sha for path, sha in hashes.items()}, indent=2) + '\n', encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--authored-focus', action='store_true', help='Qualify Frame finding from an authored camera')
    parser.add_argument('--layer-dir', type=Path, help='Khronos validation layer directory for --authored-focus')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    if args.authored_focus and not args.layer_dir:
        parser.error('--authored-focus requires --layer-dir')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-revision-compare-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    executable = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    if args.authored_focus:
        exercise_authored_focus(executable.resolve(strict=True), work, args.layer_dir.resolve(strict=True), args.expected_revision)
    else:
        exercise(executable.resolve(strict=True), work, args.expected_revision)


if __name__ == '__main__':
    main()
