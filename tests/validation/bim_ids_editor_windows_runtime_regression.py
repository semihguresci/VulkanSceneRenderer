"""Validate IFC information requirements in the native Windows Release editor.

Use a Ninja Release build of VulkanSceneRenderer and BimIdsValidator with
Vulkan validation available. The private probe submits ordinary IDS editor
requests and observes published findings, selection, and camera state.
"""

import argparse
import json
import math
import os
from pathlib import Path
from shutil import copyfile
from tempfile import mkdtemp
from xml.etree import ElementTree

from bim_ids_cli_regression import FIXTURES, PROPERTY_WALL, check_source, read_report, run
from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


SOURCE_ID = '#67'
SPECIFICATION = 'wall-fire-rating'
REQUIREMENT = SPECIFICATION + '/requirement-1'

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
      else if (action == "select") request.selectFinding = data.at("row").get<size_t>();
      else if (action == "frame") request.frameFinding = data.at("row").get<size_t>();
      else if (action == "export-json") request.exportJsonPath = data.at("path").get<std::string>();
      else if (action == "export-bcf") request.exportBcfPath = data.at("path").get<std::string>();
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
    if (subs_.bimManager) {
      if (const auto metadata = subs_.bimManager->metadataForObject(selectedBimObjectIndex_))
        selectedElement = {{"guid", metadata->guid}, {"sourceId", metadata->sourceId}};
    }
    Json response{{"action", action}, {"error", error}, {"build", rendererBuildMetadata()},
                  {"model", state.modelPath}, {"ids", state.idsPath}, {"canRun", state.canRun},
                  {"working", state.running}, {"reportReady", state.reportReady}, {"outcome", state.outcome},
                  {"diagnostic", state.diagnostic}, {"failed", state.diagnosticIsError}, {"findings", findings},
                  {"selectedRow", state.selectedFinding ? Json(*state.selectedFinding) : Json(nullptr)},
                  {"selectedElement", selectedElement}, {"camera", camera}};
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    unit = REPO / 'src/renderer/core/RendererFrontendBimIdsValidation.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, 'namespace ids = util::ids;\n',
                        'namespace ids = util::ids;\nui::BimIdsValidationUiState publishedIdsUi;\n')
    code = replace_once(code, '  subs_.guiManager->setBimIdsValidationUiState(std::move(state));\n',
                        '  publishedIdsUi = state;\n  subs_.guiManager->setBimIdsValidationUiState(std::move(state));\n')
    code = replace_once(code, '  const auto request = gui.consumeBimIdsValidationUiRequests();\n', REQUEST)
    code = replace_once(code, '  if (!request.loadIdsPath && !request.run && !request.cancel && !request.clear &&\n',
                        '  if (!probe && !request.loadIdsPath && !request.run && !request.cancel && !request.clear &&\n')
    end = '  publishBimIdsValidationUi();\n}\n\n} // namespace container::renderer'
    code = replace_once(code, end, '  publishBimIdsValidationUi();\n' + OBSERVATION + '}\n\n} // namespace container::renderer')
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include <fstream>\n#include <GLFW/glfw3.h>\n' + code)
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + unit.name + '.obj'
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, unit, code, target)])


def verify_bcf(viewpoint, source, reason):
    standard = ElementTree.parse(viewpoint).getroot()
    assert standard.tag == 'VisualizationInfo', viewpoint
    selected, = standard.findall('.//Selection/Component')
    assert selected.get('IfcGuid') == PROPERTY_WALL, selected.attrib
    camera = standard.find('PerspectiveCamera')
    assert camera is not None and camera.find('CameraViewPoint') is not None, viewpoint

    sidecar = ElementTree.parse(viewpoint.with_suffix('.bcfv.container.xml')).getroot()
    assert sidecar.get('VisualizationSha256') == digest(viewpoint), sidecar.attrib
    proof, = sidecar.findall('./ContainerSnapshot/BimModelSource')
    assert (proof.get('Sha256'), int(proof.get('ByteSize'))) == (digest(source), source.stat().st_size), proof.attrib
    identity = sidecar.find('./ContainerSnapshot/SelectionState')
    assert identity is not None and (identity.get('BimGuid'), identity.get('BimSourceId')) == (PROPERTY_WALL, SOURCE_ID)
    assert Path(identity.get('BimModelPath')).resolve() == source, identity.attrib
    pin, = sidecar.findall('./ContainerMarkup/Pin')
    assert (pin.get('IfcGuid'), pin.get('AuthoringToolId')) == (PROPERTY_WALL, SOURCE_ID), pin.attrib
    assert pin.get('Guid') and reason in pin.get('Label', '') and pin.find('Location') is not None, pin.attrib


def validate(editor, ids_path, outcome):
    staged = editor.command('stage', path=str(ids_path))
    assert staged['ids'] == str(ids_path) and staged['canRun'] and not staged['reportReady'] and not staged['failed'], staged
    editor.command('run')
    completed = editor.state('validation completes', lambda state: not state['working'])
    assert completed['reportReady'] and completed['outcome'] == outcome and not completed['failed'], completed
    return completed


def compare_report(editor, validator, model, ids_path, destination, status):
    saved = editor.command('export-json', path=str(destination))
    assert not saved['failed'], saved
    report = json.loads(destination.read_bytes())
    assert report == read_report(run(validator, model, ids_path), status), report
    check_source(report['model'], model)
    check_source(report['ids'], ids_path)
    return report


def exercise(probe, validator, work, expected_revision):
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

        completed = validate(editor, failing, 'Failed')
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    build = args.build_dir.resolve(strict=True)
    validator = (build / 'BimIdsValidator.exe').resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-ids-editor-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(build, work)
    exercise(probe.resolve(strict=True), validator, work, args.expected_revision)


if __name__ == '__main__':
    main()
