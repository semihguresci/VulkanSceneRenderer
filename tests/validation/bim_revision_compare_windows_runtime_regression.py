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
        editor.state('the revised IFC loads', lambda s: not s['loading'] and s['active'] and Path(s['active']) == after)
        editor.command('compare', tolerance=0.001, set='Pset_WallCommon')
        checked = editor.state('the revision comparison finishes', lambda s: not s['working'])
        assert not checked['failed'] and Path(checked['revision']) == after, checked
        row = next(i for i, finding in enumerate(checked['findings'])
                   if finding == {'kind': 'shape', 'identity': APERTURE})

        report_path = work / 'revision-report.json'
        exported = editor.command('export', path=str(report_path))
        assert not exported['failed'], exported
        verify_report(json.loads(report_path.read_bytes()), before, after)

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
    work = Path(mkdtemp(prefix='bim-revision-compare-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    executable = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    exercise(executable.resolve(strict=True), work, args.expected_revision)


if __name__ == '__main__':
    main()
