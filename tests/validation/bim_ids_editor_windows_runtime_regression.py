"""Validate IFC information requirements in the native Windows Release editor.

Use a Ninja Release build of VulkanSceneRenderer and BimIdsValidator with
Vulkan validation available. The private probe submits ordinary IDS editor
requests and observes published findings, selection, and camera state.
"""

import argparse
from itertools import product
import json
import math
import os
from pathlib import Path
from shutil import copyfile
from tempfile import mkdtemp
from xml.etree import ElementTree

from bim_ids_cli_regression import FIXTURES, IDS, PROPERTY_WALL, check_source, read_report, run
from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


SOURCE_ID = '#67'
SPECIFICATION = 'wall-fire-rating'
REQUIREMENT = SPECIFICATION + '/requirement-1'
FOCUS_SETUP = 'IDS focus camera lock'
FOCUS_LOCK_MESSAGE = 'Deactivate the render setup before framing a BIM element.'
# The IFC fixture authors a 3 m × 0.2 m rectangle extruded 2.4 m, centered at X=12 m.
WALL_CENTER = (12., 1.2, 0.)
WALL_CORNERS = tuple(product((10.5, 13.5), (0., 2.4), (-.1, .1)))

# The private probe can hold a real, computed report until the ordinary Cancel
# action requests stop. This guarantees the ordering even for a tiny IDS file.
HELD_VALIDATION = r'''
        auto result = ids::ValidateFiles(source.model.path, source.idsPath, source.model.fingerprint, stop);
        if (holdNextIdsReport.exchange(false)) {
          std::mutex mutex;
          std::unique_lock lock(mutex);
          std::condition_variable_any released;
          idsReportComputed.count_down();
          released.wait(lock, stop, [] { return false; });
        }
        return result;
'''

REQUEST = r'''
  auto request = gui.consumeBimIdsValidationUiRequests();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  std::string action, error;
  if (probe) {
    try {
      const auto data = nlohmann::json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "stage") request.loadIdsPath = data.at("path").get<std::string>();
      else if (action == "run") request.run = true;
      else if (action == "run-held") {
        holdNextIdsReport = true;
        request.run = true;
      }
      else if (action == "cancel") request.cancel = true;
      else if (action == "select") request.selectFinding = data.at("row").get<size_t>();
      else if (action == "frame") request.frameFinding = data.at("row").get<size_t>();
      else if (action == "lock-camera") {
        const auto name = data.at("name").get<std::string>();
        handleRenderSetup({ui::RenderSetupAction::Capture, name, {}, {}});
        handleRenderSetup({ui::RenderSetupAction::Activate, name, {}, {}});
      }
      else if (action == "unlock-camera") handleRenderSetup({ui::RenderSetupAction::Deactivate, {}, {}, {}});
      else if (action == "export-json") request.exportJsonPath = data.at("path").get<std::string>();
      else if (action == "export-bcf") request.exportBcfPath = data.at("path").get<std::string>();
      else if (action == "screenshot") requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()));
      else if (action == "close") glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      else if (action != "snapshot") throw std::runtime_error("Unknown IDS editor test action");
    } catch (const std::exception& failure) {
      error = failure.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    using Json = nlohmann::json;
    const auto& state = publishedIdsUi;
    Json findings = Json::array(), camera = Json::array(), selectedElement = nullptr;
    for (const auto& row : state.findings) {
      findings.push_back({{"status", static_cast<int>(row.status)}, {"name", row.specificationName},
          {"specification", row.specificationId}, {"requirement", row.requirementId}, {"facet", row.facet},
          {"expected", row.expected}, {"observed", row.observed}, {"reason", row.reason},
          {"identity", row.elementIdentity}, {"canFrame", row.canFrame}, {"canExportBcf", row.canExportBcf}});
    }
    for (glm::length_t column = 0; column < 4; ++column)
      for (glm::length_t row = 0; row < 4; ++row)
        camera.push_back(buffers_.cameraData.viewProj[column][row]);
    const auto& eye = buffers_.cameraData.cameraWorldPosition;
    const auto& direction = buffers_.cameraData.cameraForward;
    if (subs_.bimManager) {
      if (const auto metadata = subs_.bimManager->metadataForObject(selectedBimObjectIndex_))
        selectedElement = {{"guid", metadata->guid}, {"sourceId", metadata->sourceId}};
    }
    Json response{{"action", action}, {"error", error}, {"build", rendererBuildMetadata()},
                  {"model", state.modelPath}, {"ids", state.idsPath}, {"canRun", state.canRun},
                  {"request", review.lastRequestId()}, {"admitted", nullptr},
                  {"reportComputed", idsReportComputed.try_wait()},
                  {"working", state.running}, {"reportReady", state.reportReady}, {"outcome", state.outcome},
                  {"diagnostic", state.diagnostic}, {"failed", state.diagnosticIsError}, {"findings", findings},
                  {"selectedRow", state.selectedFinding ? Json(*state.selectedFinding) : Json(nullptr)},
                  {"selectedElement", selectedElement}, {"camera", camera},
                  {"eye", {eye.x, eye.y, eye.z}}, {"direction", {direction.x, direction.y, direction.z}}};
    if (const auto& admitted = review.admitted()) {
      const auto& source = admitted->witness;
      response["admitted"] = {{"request", admitted->requestId}, {"model", util::pathToUtf8(source.model.path)},
          {"asset", source.model.assetId}, {"modelSha256", source.model.fingerprint.digest},
          {"ids", util::pathToUtf8(source.idsPath)}, {"idsSha256", review.result()->idsFingerprint.digest}};
    }
    appendRenderSetupTelemetry(response);
    appendCameraProjectionTelemetry(response);
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def build_probe(build, work, capture_panel=False):
    ninja = release_ninja(build)
    unit = REPO / 'src/renderer/core/RendererFrontendBimIdsValidation.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, 'namespace ids = util::ids;\n',
                        'namespace ids = util::ids;\nui::BimIdsValidationUiState publishedIdsUi;\n'
                        'std::atomic_bool holdNextIdsReport{};\nstd::latch idsReportComputed{1};\n')
    code = replace_once(code, '        return ids::ValidateFiles(source.model.path, source.idsPath, source.model.fingerprint, stop);\n',
                        HELD_VALIDATION)
    code = replace_once(code, '  subs_.guiManager->setBimIdsValidationUiState(std::move(state));\n',
                        '  publishedIdsUi = state;\n  subs_.guiManager->setBimIdsValidationUiState(std::move(state));\n')
    code = replace_once(code, '  const auto request = gui.consumeBimIdsValidationUiRequests();\n', REQUEST)
    code = replace_once(code, '  if (!request.loadIdsPath && !request.run && !request.cancel && !request.clear &&\n',
                        '  if (!probe && !request.loadIdsPath && !request.run && !request.cancel && !request.clear &&\n')
    end = '  publishBimIdsValidationUi();\n}\n\n} // namespace container::renderer'
    code = replace_once(code, end, '  publishBimIdsValidationUi();\n' + OBSERVATION + '}\n\n} // namespace container::renderer')
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include <atomic>\n#include <condition_variable>\n#include <latch>\n#include <mutex>\n'
            '#include <fstream>\n#include <GLFW/glfw3.h>\n' + code)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    objects = [compile_copy(ninja, build, work, unit, code, target)]
    if capture_panel:
        # Expand and scroll the native controls in the private probe. The
        # product draws its own findings, selected row, and framed viewport.
        gui = REPO / 'src/utility/GuiManager.cpp'
        text = gui.read_text(encoding='utf-8')
        anchor = '  if (expandControls)\n    sceneControlsVisible_ = *expandControls;\n'
        text = replace_once(text, anchor,
                            '  const bool showIds = bimIdsValidationUiState_.selectedFinding &&\n'
                            '      std::filesystem::exists("capture-ids-panel");\n'
                            '  if (showIds) expandControls = true;\n' + anchor)
        anchor = '    if (ImGui::TreeNode("BIM")) {'
        text = replace_once(text, anchor, '    if (showIds) ImGui::SetNextItemOpen(true);\n' + anchor)
        anchor = '      drawBimIdsValidationPanel();'
        text = replace_once(text, anchor, '      if (showIds) ImGui::SetNextItemOpen(true);\n' + anchor +
                            '\n      if (showIds) ImGui::SetScrollHereY(1.0f);')
        objects.append(compile_copy(ninja, build, work, gui, text,
                                    'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'))
    return link_probe(ninja, build, work, objects)


def verify_bcf(viewpoint, source, reason, camera_type='PerspectiveCamera', *, guid=PROPERTY_WALL, source_id=SOURCE_ID):
    standard = ElementTree.parse(viewpoint).getroot()
    assert standard.tag == 'VisualizationInfo', viewpoint
    selected, = standard.findall('.//Selection/Component')
    assert selected.get('IfcGuid') == guid, selected.attrib
    camera = standard.find(camera_type)
    assert camera is not None and camera.find('CameraViewPoint') is not None, viewpoint

    sidecar = ElementTree.parse(viewpoint.with_suffix('.bcfv.container.xml')).getroot()
    assert sidecar.get('VisualizationSha256') == digest(viewpoint), sidecar.attrib
    proof, = sidecar.findall('./ContainerSnapshot/BimModelSource')
    assert (proof.get('Sha256'), int(proof.get('ByteSize'))) == (digest(source), source.stat().st_size), proof.attrib
    identity = sidecar.find('./ContainerSnapshot/SelectionState')
    assert identity is not None and (identity.get('BimGuid'), identity.get('BimSourceId')) == (guid, source_id)
    assert Path(identity.get('BimModelPath')).resolve() == source, identity.attrib
    pin, = sidecar.findall('./ContainerMarkup/Pin')
    assert (pin.get('IfcGuid'), pin.get('AuthoringToolId')) == (guid, source_id), pin.attrib
    assert pin.get('Guid') and reason in pin.get('Label', '') and pin.find('Location') is not None, pin.attrib
    return camera, pin


def validate(editor, ids_path, outcome):
    staged = editor.command('stage', path=str(ids_path))
    assert staged['ids'] == str(ids_path) and staged['canRun'] and not staged['reportReady'] and not staged['failed'], staged
    started = editor.command('run')
    completed = editor.state('validation completes', lambda state: not state['working'])
    assert completed['reportReady'] and completed['outcome'] == outcome and not completed['failed'], completed
    receipt = completed['admitted']
    assert receipt and receipt['request'] == started['request'] > staged['request'], completed
    assert receipt['asset'] and Path(receipt['model']) == Path(staged['model']), receipt
    assert receipt['modelSha256'] == digest(Path(staged['model'])), receipt
    assert Path(receipt['ids']) == ids_path and receipt['idsSha256'] == digest(ids_path), receipt
    return completed


def compare_report(editor, validator, model, ids_path, destination, status):
    saved = editor.command('export-json', path=str(destination))
    assert not saved['failed'], saved
    report = json.loads(destination.read_bytes())
    assert report == read_report(run(validator, model, ids_path), status), report
    check_source(report['model'], model)
    check_source(report['ids'], ids_path)
    return report


def exercise(probe, validator, work, expected_revision, capture_panel):
    model = work / 'murs-échantillon.ifc'
    failing = work / 'exigences-feu-école.IDS'
    invalid = work / 'exigences-invalides.ids'
    copyfile(FIXTURES / 'revision-before-millimetres.ifc', model)
    copyfile(FIXTURES / 'ids/fire-rating-fail.ids', failing)
    copyfile(FIXTURES / 'ids/invalid-missing-applicability.ids', invalid)
    source_hashes = {path: digest(path) for path in (model, failing, invalid)}
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1200', '--height', '800', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--bim-model', str(model),
               '--asset-cache-dir', str(work / 'cache'), '--review-recovery-dir', str(work / 'recovery')]
    editor = ReviewEditor(probe, work / 'editor', environment, options)
    try:
        initial = editor.state('the native IFC loads', lambda state: not state['working'] and state['model'] and
                               Path(state['model']) == model)
        assert initial['build']['configuration'] == 'Release', initial
        if expected_revision:
            revision = initial['build']['revision']
            assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), initial

        staged = editor.command('stage', path=str(invalid))
        assert staged['canRun'] and not staged['reportReady'], staged
        held = editor.command('run-held')
        computed = editor.state('worker holds the first report', lambda state: state['reportComputed'])
        assert computed['working'] and computed['admitted'] is None and not computed['reportReady'], computed
        stopping = editor.command('cancel')
        assert stopping['working'] and stopping['diagnostic'] == 'Cancelling IDS validation…', stopping
        retired = editor.state('cancelled validation retires', lambda state: not state['working'])
        assert retired['canRun'] and retired['diagnostic'] == 'IDS validation cancelled.', retired
        assert retired['admitted'] is None and not retired['reportReady'] and not retired['findings'], retired
        completed = validate(editor, failing, 'Failed')
        assert completed['admitted']['request'] > held['request'], completed
        assert completed['admitted']['modelSha256'] == source_hashes[model], completed
        assert completed['admitted']['idsSha256'] == source_hashes[failing], completed
        row, = (index for index, finding in enumerate(completed['findings'])
                if finding['requirement'] == REQUIREMENT and finding['identity'] == f'{PROPERTY_WALL} / {SOURCE_ID}')
        finding = completed['findings'][row]
        assert finding['specification'] == SPECIFICATION and finding['facet'] == 'property', finding
        assert finding['observed'] == 'EI 60' and 'EI 90' in finding['expected'], finding
        assert finding['canFrame'] and finding['canExportBcf'] and finding['reason'], finding
        selected = editor.command('select', row=row)
        assert selected['selectedRow'] == row and selected['camera'] == completed['camera'], selected
        framed = editor.command('frame', row=row)
        assert not framed['failed'] and framed['selectedRow'] == row, framed
        assert framed['selectedElement'] == {'guid': PROPERTY_WALL, 'sourceId': SOURCE_ID}, framed
        assert framed['camera'] != selected['camera'] and all(map(math.isfinite, framed['camera'])), framed

        bcf = work / 'finding-feu-école.bcfv'
        saved = editor.command('export-bcf', path=str(bcf))
        assert not saved['failed'] and saved['camera'] == framed['camera'], saved
        verify_bcf(bcf, model, finding['reason'])
        report = compare_report(editor, validator, model, failing, work / 'editor-failure.json', 1)
        assert report['outcome'] == 'fail', report
        failure, = (row for spec in report['specifications'] for row in spec['findings']
                    if row.get('requirementId') == REQUIREMENT and row.get('reason') == 'property-value-mismatch')
        assert failure['element']['guid'] == PROPERTY_WALL and failure['element']['sourceId'] == SOURCE_ID, failure

        rejected = validate(editor, invalid, 'Invalid IDS')
        assert rejected['selectedRow'] is None and not any(row['canFrame'] or row['canExportBcf']
                                                          for row in rejected['findings']), rejected
        invalid_report = compare_report(editor, validator, model, invalid, work / 'editor-invalid.json', 2)
        assert invalid_report['outcome'] == 'invalid-ids' and invalid_report['diagnostics'], invalid_report
        editor.close()
        assert all(digest(path) == sha256 for path, sha256 in source_hashes.items()), source_hashes
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    print('Verified native IDS framing, source-qualified BCF, and editor/CLI JSON parity for failed and invalid IDS.', flush=True)
    exercise_numeric(probe, validator, work, environment, options, capture_panel)


def exercise_numeric(probe, validator, work, environment, options, capture_panel):
    guid, source_id = '3100000000000000000040', '#40'
    passing, tighter = IDS / 'numeric-ranges.ids', IDS / 'numeric-tight.ids'
    model = work / 'numeric-millimetres.ifc'
    copyfile(IDS / model.name, model)
    # Keep the wall drawable in the unsupported case. Only the occurrence's
    # height uses the conversion chain with a context-dependent base unit.
    unresolved = work / 'unresolved-wall.ifc'
    height = "#50=IFCPROPERTYSINGLEVALUE('ClearHeight',$,IFCLENGTHMEASURE(2000.0),$);"
    unresolved.write_text(replace_once(model.read_text(encoding='utf-8'), height, """\
#70=IFCDIMENSIONALEXPONENTS(1,0,0,0,0,0,0);
#71=IFCCONTEXTDEPENDENTUNIT(#70,.LENGTHUNIT.,'Survey scale');
#72=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),#71);
#73=IFCCONVERSIONBASEDUNIT(#70,.LENGTHUNIT.,'SITE_FOOT',#72);
#50=IFCPROPERTYSINGLEVALUE('ClearHeight',$,IFCLENGTHMEASURE(7.0),#73);"""), encoding='utf-8')
    source_hashes = {path: digest(path) for path in (model, unresolved, passing, tighter)}
    for active in (model, unresolved):
        flags = options.copy()
        for option, value in [('--bim-model', str(active)), ('--width', '1920' if capture_panel else '1440'),
                              ('--height', '1152' if capture_panel else '900'),
                              ('--review-recovery-dir', str(work / (active.stem + '-recovery')))]:
            flags[flags.index(option) + 1] = value
        flags += ['--model', '', '--bim-import-scale', '1', '--camera-position', '3', '2', '6',
                  '--camera-target', '0', '1', '0', '--background-color', '.46', '.54', '.64',
                  '--editor-layout', str(work / f'{active.stem}.ini')]
        editor = ReviewEditor(probe, work / active.stem, environment, flags)
        try:
            editor.state('the numeric wall loads', lambda s: s['model'] and Path(s['model']) == active)
            if active == unresolved:
                state = validate(editor, tighter, 'Unsupported evaluation')
                row, = state['findings']
                assert not row['canFrame'] and not row['canExportBcf'], row
                report = compare_report(editor, validator, active, tighter, work / 'numeric-unsupported.json', 3)
                failure, = report['specifications'][0]['findings']
                assert failure['reason'] == 'property-unit-unsupported', failure
                evidence = failure['numeric']
                assert evidence['canonicalValue'] is None and evidence['factor'] is None, evidence
                assert '7.0 SITE_FOOT' in row['observed'] and evidence['diagnostic'] in row['observed'], row
            else:
                state = validate(editor, tighter, 'Failed')
                row, = state['findings']
                assert row['requirement'] == 'clear-height/requirement-1', row
                assert row['identity'] == f'{guid} / {source_id}' and row['canFrame'] and row['canExportBcf'], row
                assert row['observed'] == '2000.0 mm = 2 m (project)' and '(2.0, 2.5] m' in row['expected'], row
                selected = editor.command('select', row=0)
                assert selected['selectedRow'] == 0 and selected['camera'] == state['camera'], selected
                framed = editor.command('frame', row=0)
                assert not framed['failed'] and framed['selectedElement'] == {'guid': guid, 'sourceId': source_id}, framed
                assert framed['camera'] != selected['camera'] and visible(project(framed['camera'], (0., 1., 0.))), framed
                if capture_panel:
                    from bim_ifc_federation_windows_runtime_regression import wait_for_png

                    (editor.work / 'capture-ids-panel').touch()
                    # Let ImGui apply tab focus, expansion and scrolling before the full-frame capture.
                    for _ in range(4):
                        editor.command('snapshot')
                    screenshot = wait_for_png(editor, editor.capture('ids-numeric-review.png'))
                    print(f'Numeric review capture {screenshot}', flush=True)

                viewpoint = work / 'numeric-finding.bcfv'
                saved = editor.command('export-bcf', path=str(viewpoint))
                assert not saved['failed'] and saved['camera'] == framed['camera'], saved
                _, pin = verify_bcf(viewpoint, active, row['reason'], guid=guid, source_id=source_id)
                assert row['observed'] in pin.get('Label') and row['expected'] in pin.get('Label'), pin.attrib
                position = tuple(float(pin.find(f'Location/{axis}').text) for axis in 'XYZ')
                assert math.dist(position, (0., 1., 0.)) < 1.e-5, position
                report = compare_report(editor, validator, active, tighter, work / 'numeric-failure.json', 1)
                failure, = report['specifications'][0]['findings']
                assert failure['reason'] == 'property-below-minimum' and failure['numeric']['canonicalValue'] == 2, failure

                passed = validate(editor, passing, 'Passed')
                assert passed['selectedRow'] is None and len(passed['findings']) == 7, passed
                assert all(not item['canFrame'] and not item['canExportBcf'] for item in passed['findings']), passed
                report = compare_report(editor, validator, active, passing, work / 'numeric-pass.json', 0)
                assert report['outcome'] == 'pass', report
            editor.close()
        finally:
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)
    assert all(digest(path) == old for path, old in source_hashes.items()), source_hashes
    print('Verified numeric editor and CLI parity, framed wall, measured BCF pin and unsupported conversion.', flush=True)


def project(matrix, point):
    world = (*point, 1.)
    return [sum(matrix[4 * c + r] * world[c] for c in range(4)) for r in range(4)]


def visible(clip):
    x, y, z, w = clip
    return w > 0 and abs(x) < w and abs(y) < w and 0 <= z <= w


def camera_source(state):
    inventory = state['gltfCameraAuthoring']
    assert not inventory['truncated'] and len(inventory['authored']) == 1 and len(inventory['cameras']) == 2
    return {key: inventory[key] for key in ('asset', 'revision', 'publications', 'authored', 'evaluated', 'rests')}


def focus_receipt(state):
    return {**{key: state[key] for key in ('build', 'camera', 'eye', 'direction', 'selectedRow', 'selectedElement',
                                          'diagnostic', 'failed', 'renderSetup')},
            'authoredNode': state['gltfCameraAuthoring']['selectedSourceNode'],
            'wallCenterClip': project(state['camera'], WALL_CENTER),
            'wallCornersClip': [project(state['camera'], point) for point in WALL_CORNERS]}


def export_focus_view(editor, state, model, reason, path, camera_type):
    exported = editor.command('export-bcf', path=str(path))
    assert not exported['failed'] and focus_receipt(exported) == focus_receipt(state), exported
    camera, pin = verify_bcf(path, model, reason, camera_type)

    def vector_at(element, name):
        return [float(element.find(f'{name}/{axis}').text) for axis in 'XYZ']

    def bcf_axes(value):
        return [value[0], -value[2], value[1]]

    eye = vector_at(camera, 'CameraViewPoint')
    direction = vector_at(camera, 'CameraDirection')
    position = vector_at(pin, 'Location')
    for actual, expected in ((eye, bcf_axes(state['eye'])), (direction, bcf_axes(state['direction'])),
                             (position, WALL_CENTER)):
        assert all(math.isclose(a, b, abs_tol=1.e-5) for a, b in zip(actual, expected)), (path, actual, expected)
    return {'path': str(path), 'cameraType': camera.tag, 'eye': eye, 'direction': direction, 'pin': position}


def exercise_authored_case(probe, work, layer_dir, expected_revision, model, ids_path, camera, technique, authored):
    from msaa_attachment_capabilities_runtime_regression import VALIDATION, layer_environment, layer_files, verify_layers

    work.mkdir(parents=True)
    layer, layer_receipt = layer_files(layer_dir, VALIDATION)
    environment = layer_environment(work, {}, layer_dir, None)
    initial_camera = 1 if authored else -1
    options = ['--hidden', '--validation', '--width', '960', '--height', '720', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', technique, '--sky', 'plain', '--model', str(camera),
               '--bim-model', str(model), '--bim-import-scale', '1',
               '--camera-position', '0', '2', '8', '--camera-target', '0', '1.2', '0',
               '--editor-layout', str(work / 'imgui.ini'), '--asset-cache-dir', str(work / 'cache'),
               '--review-recovery-dir', str(work / 'recovery')]
    if authored:
        options.extend(('--gltf-camera-node', str(initial_camera)))
    editor = ReviewEditor(probe, work / 'editor', environment, options)
    try:
        started = editor.state('the IFC and requested camera load', lambda state:
                               state['model'] and Path(state['model']) == model and
                               state['gltfCameraAuthoring']['selectedSourceNode'] == initial_camera)
        assert started['build']['configuration'] == 'Release', started['build']
        if expected_revision:
            revision = started['build']['revision']
            assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), started['build']
        completed = validate(editor, ids_path, 'Failed')
        row, = (i for i, finding in enumerate(completed['findings'])
                if finding['requirement'] == REQUIREMENT and finding['identity'] == f'{PROPERTY_WALL} / {SOURCE_ID}')
        finding = completed['findings'][row]
        assert finding['canFrame'] and finding['canExportBcf'] and finding['observed'] == 'EI 60' and 'EI 90' in finding['expected'], finding
        selected = editor.command('select', row=row)
        before = focus_receipt(selected)
        assert before['selectedRow'] == row and before['camera'] == completed['camera'] and before['authoredNode'] == initial_camera
        assert before['selectedElement'] == completed['selectedElement'], before
        assert not visible(before['wallCenterClip']), before
        source = camera_source(selected)
        proof = {'technique': technique, 'authored': authored, 'layer': layer_receipt, 'initial': before, 'finding': finding}

        if authored:
            assert before['eye'] == [100., 2., 8.], before
            proof['exportOnly'] = export_focus_view(editor, selected, model, finding['reason'],
                                                    work / 'authored-without-framing.bcfv', 'OrthogonalCamera')
            if technique == 'forward-raster':
                locked = focus_receipt(editor.command('lock-camera', name=FOCUS_SETUP))
                assert locked['renderSetup']['active'] == FOCUS_SETUP and locked['camera'] == before['camera'], locked
                blocked = focus_receipt(editor.command('frame', row=row))
                assert blocked['failed'] and blocked['diagnostic'] == FOCUS_LOCK_MESSAGE, blocked
                for key in ('authoredNode', 'camera', 'selectedRow', 'selectedElement', 'renderSetup'):
                    assert blocked[key] == locked[key], (key, locked, blocked)
                unlocked = focus_receipt(editor.command('unlock-camera'))
                assert unlocked['renderSetup']['active'] is None and unlocked['authoredNode'] == initial_camera, unlocked
                proof.update(locked=locked, refused=blocked, unlocked=unlocked)

        framed = editor.command('frame', row=row)
        after = focus_receipt(framed)
        assert not after['failed'] and not after['diagnostic'] and after['selectedRow'] == row, after
        assert after['selectedElement'] == {'guid': PROPERTY_WALL, 'sourceId': SOURCE_ID}, after
        assert after['authoredNode'] == -1 and after['camera'] != before['camera'], after
        assert all(visible(clip) for clip in after['wallCornersClip']), after
        x, y, _, w = after['wallCenterClip']
        assert abs(x / w) < 1.e-5 and abs(y / w) < 1.e-5, after
        assert camera_source(framed) == source, 'IDS Frame edited authored camera records'
        proof['framed'] = after
        proof['exportFramed'] = export_focus_view(editor, framed, model, finding['reason'],
                                                  work / 'framed-finding.bcfv', 'PerspectiveCamera')
        editor.close()
        verify_layers(editor.log.read_text(encoding='utf-8', errors='replace'), layer, None)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    (work / 'results.json').write_text(json.dumps(proof, indent=2) + '\n', encoding='utf-8')
    return proof


def exercise_authored_focus(probe, work, layer_dir, expected_revision):
    from bim_service_routes_runtime_regression import write_camera

    model, ids_path, camera = work / 'walls.ifc', work / 'fire-rating.ids', work / 'authored-camera.gltf'
    copyfile(FIXTURES / 'revision-before-millimetres.ifc', model)
    copyfile(FIXTURES / 'ids/fire-rating-fail.ids', ids_path)
    write_camera(camera)
    asset = json.loads(camera.read_bytes())
    asset['nodes'][1]['translation'][0] = 100.
    camera.write_text(json.dumps(asset) + '\n', encoding='utf-8')
    sources = {path: digest(path) for path in (model, ids_path, camera)}
    for technique in ('forward-raster', 'deferred-raster'):
        cases = work / technique
        common = (layer_dir, expected_revision, model, ids_path, camera, technique)
        control = exercise_authored_case(probe, cases / 'viewport', *common, False)
        authored = exercise_authored_case(probe, cases / 'authored', *common, True)
        assert authored['framed']['camera'] == control['framed']['camera'], cases
        for key in ('cameraType', 'eye', 'direction', 'pin'):
            assert authored['exportFramed'][key] == control['exportFramed'][key], (cases, key)
        print(f'{technique}: IDS Frame matched the viewport control and exported the framed IFC wall.', flush=True)
    assert all(digest(path) == old for path, old in sources.items()), sources
    (work / 'inputs.json').write_text(json.dumps({path.name: sha for path, sha in sources.items()}, indent=2) + '\n', encoding='utf-8')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--authored-focus', action='store_true', help='Qualify IDS framing from an authored camera')
    parser.add_argument('--capture-panel', action='store_true', help='Capture the native numeric IDS review panel')
    parser.add_argument('--layer-dir', type=Path, help='Khronos validation layer directory for --authored-focus')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    build = args.build_dir.resolve(strict=True)
    if args.authored_focus and not args.layer_dir:
        parser.error('--authored-focus requires --layer-dir')
    if args.authored_focus and args.capture_panel:
        parser.error('--capture-panel applies to the standard IDS regression')
    validator = None if args.authored_focus else (build / 'BimIdsValidator.exe').resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-ids-editor-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(build, work, args.capture_panel)
    if args.authored_focus:
        exercise_authored_focus(probe.resolve(strict=True), work, args.layer_dir.resolve(strict=True), args.expected_revision)
    else:
        exercise(probe.resolve(strict=True), validator, work, args.expected_revision, args.capture_panel)


if __name__ == '__main__':
    main()
