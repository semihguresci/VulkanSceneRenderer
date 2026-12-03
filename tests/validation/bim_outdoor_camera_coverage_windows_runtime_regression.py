"""Compare outdoor IFC camera coverage with rendered IDs and metric depth."""

import argparse
import json
from pathlib import Path
import re
import runpy
from tempfile import mkdtemp

import numpy as np

import bim_ifc_federation_windows_runtime_regression as federation


SIZE = (800, 600)
VIEWPOINTS = ((3.0, 1.8, 9.0), (3.0, 10.0, 9.0))
TARGET_SOURCE = 'Survey target wall'
PIXEL = np.dtype([('depth', '<f4'), ('normal', '<f4', 3), ('object_id', '<u4')])
SURFACE_DATE = '2024-06-15'


REQUEST = r'''
  using ProbeJson = nlohmann::json;
  static unsigned probeSequence = 1;
  static bool probeOpen = false;
  std::ifstream probeInput("coverage-request-" + std::to_string(probeSequence) + ".json");
  const bool probe = probeInput.is_open();
  probeOpen = probeOpen || probe;
'''


ACTION = r'''
  std::string probeAction, probeError;
  auto selectedAction = subs_.guiManager->drawCameraPlacementWindow(viewportBounds, panel);
  if (probe) {
    try {
      const auto data = ProbeJson::parse(probeInput);
      probeAction = data.at("action").get<std::string>();
      using ProbeKind = ui::CameraPlacementUiActionKind;
      if (probeAction == "rendered") {
        const auto candidate = state.recipe.candidates.at(data.at("candidateIndex").get<size_t>());
        const auto settings = robotics::fitCameraPlacementCalibration(candidate.settings, extent.width, extent.height);
        const auto filter = cameraPlacementBimFilter();
        const auto base = "coverage-rendered-" + std::to_string(probeSequence);
        requestCameraPlacementReadback(settings, candidate.frame,
            [this, base, settings](std::span<const SceneDataCapturePixel> pixels, std::string_view error) {
          ProbeJson observed{{"width", settings.width}, {"height", settings.height}, {"error", error}};
          if (error.empty()) {
            ProbeJson objects = ProbeJson::array();
            const auto* bim = subs_.bimManager.get();
            if (bim) {
              for (const auto& metadata : bim->elementMetadata()) {
                const auto layer = IfcTerrainLayerKey(metadata.sourceId);
                objects.push_back({{"pickId", gpu::kPickIdBimMask | (metadata.objectIndex + 1)},
                                   {"guid", metadata.guid}, {"terrainLayer", layer}});
              }
            }
            observed["objects"] = std::move(objects);
            std::ofstream binary(base + ".bin", std::ios::binary);
            binary.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size_bytes()));
          }
          std::ofstream output(base + ".json", std::ios::binary);
          output << observed.dump() << '\n';
        }, &filter);
        // For this independent rendering challenge, let the actual visible
        // IFC terrain surfaces contribute to the ordinary G-buffer.
        cameraPlacementPreview_.modelOnlyFilter.reset();
      } else if (probeAction == "capture-review") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()), false);
      } else if (probeAction == "type-filter") {
        auto& gui = *subs_.guiManager;
        auto filter = gui.bimFilterState();
        filter.type = data.at("type").get<std::string>();
        filter.typeFilterEnabled = !filter.type.empty();
        gui.applyViewpointBimFilters(filter, gui.bimPhaseTimelineUiState());
      } else if (probeAction != "snapshot") {
        const auto kind = [&] {
          if (probeAction == "add-camera") return ProbeKind::AddViewportCamera;
          if (probeAction == "select-camera") return ProbeKind::SelectCamera;
          if (probeAction == "target") return ProbeKind::ToggleTarget;
          if (probeAction == "ground") return ProbeKind::SelectGround;
          if (probeAction == "surface") return ProbeKind::SelectSurface;
          if (probeAction == "date") return ProbeKind::SetSurfaceDate;
          if (probeAction == "include-surface") return ProbeKind::SetIncludeSurface;
          if (probeAction == "budget") return ProbeKind::SetCameraBudget;
          if (probeAction == "evaluate") return ProbeKind::Evaluate;
          if (probeAction == "optimize") return ProbeKind::Optimize;
          if (probeAction == "overview") return ProbeKind::OverviewView;
          if (probeAction == "save") return ProbeKind::SaveRecipe;
          if (probeAction == "open") return ProbeKind::LoadRecipe;
          throw std::invalid_argument("Unknown outdoor coverage replay action.");
        }();
        ui::CameraPlacementUiAction request{.kind = kind};
        request.candidateIndex = data.value("candidateIndex", size_t{});
        request.instanceId = data.value("instanceId", uint32_t{});
        request.path = data.value("path", std::string{});
        request.enabled = data.value("enabled", false);
        request.cameraBudget = data.value("cameraBudget", uint32_t{1});
        selectedAction = std::move(request);
      }
    } catch (const std::exception& error) { probeError = error.what(); }
  }
  const auto observeProbe = std::shared_ptr<void>(nullptr, [&](void*) {
    if (!probe) return;
    ProbeJson reply{{"action", probeAction}, {"probeError", probeError},
        {"busy", panel.busy}, {"status", panel.status}, {"failed", panel.statusIsError},
        {"cameraView", cameraPlacementViewActive()}, {"targets", ProbeJson::array()},
        {"candidates", ProbeJson::array()}, {"canOptimize", panel.canOptimize},
        {"bimObjectRevision", bim ? bim->objectDataRevision() : 0},
        {"layoutRows", panel.layoutRows}};
    for (const auto& target : panel.targets)
      reply["targets"].push_back({{"id", target.instanceId}, {"name", target.name}, {"selected", target.selected}});
    for (const auto& camera : panel.candidates) {
      ProbeJson rows = ProbeJson::array();
      for (const auto& row : camera.results)
        rows.push_back({{"id", row.instanceId}, {"visiblePixels", row.visiblePixels},
                        {"status", row.status}, {"detail", row.detail}});
      reply["candidates"].push_back({{"name", camera.name}, {"results", std::move(rows)}});
    }
    std::ofstream output("coverage-response-" + std::to_string(probeSequence++) + ".json", std::ios::binary);
    output << reply.dump() << '\n';
  });
  if (const auto& action = selectedAction) {
'''


def build_probe(build, work, *, action_source=ACTION):
    ninja = federation.release_ninja(build)
    source = federation.REPO / 'src/renderer/core/RendererFrontendCameraPlacement.cpp'
    code = source.read_text(encoding='utf-8')
    entry = 'void RendererFrontend::drawCameraPlacementWorkspace(const ui::GuiPanelBounds& viewportBounds) {\n'
    code = federation.replace_once(code, entry, entry + REQUEST)
    code = federation.replace_once(code, '  if (!subs_.guiManager->cameraPlacementVisible()) {',
                                   '  if (!probeOpen && !subs_.guiManager->cameraPlacementVisible()) {')
    code = federation.replace_once(code,
        '  if (const auto action = subs_.guiManager->drawCameraPlacementWindow(viewportBounds, panel)) {\n', action_source)
    code = ('#include "Container/utility/SceneData.h"\n'
            '#include <nlohmann/json.hpp>\n#include <fstream>\n' + code)
    target = f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{source.name}.obj'
    objects = [federation.compile_copy(ninja, build, work, source, code, target)]

    source = federation.REPO / 'src/renderer/core/RendererFrontendIfcFederation.cpp'
    code = source.read_text(encoding='utf-8')
    code = federation.replace_once(code, '  const auto request = gui.consumeIfcSourcesRequest();\n', federation.REQUEST)
    code = federation.replace_once(code, '  if (!request && !ifcFederation_) return;\n',
                                   '  if (!probe && !request && !ifcFederation_) return;\n')
    assignment = '  gui.setIfcSourcesUiState(std::move(state));\n'
    code = federation.replace_once(code, assignment, federation.OBSERVATION + assignment)
    code = ('#include "Container/renderer/core/RendererBuildMetadata.h"\n'
            '#include "Container/renderer/core/IfcTerrainLayer.h"\n'
            '#include "Container/renderer/scene/CameraController.h"\n'
            '#include <fstream>\n#include <ranges>\n#include <unordered_map>\n#include <GLFW/glfw3.h>\n' + code)
    target = f'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/{source.name}.obj'
    objects.append(federation.compile_copy(ninja, build, work, source, code, target))

    source = federation.REPO / 'src/utility/GuiManagerCameraPlacement.cpp'
    code = source.read_text(encoding='utf-8')
    code = federation.replace_once(code, '  if (!initialized_ || !imguiFrameOpen_ || !cameraPlacementVisible_)',
                                   '  if (std::filesystem::exists("coverage-show-panel")) cameraPlacementVisible_ = true;\n'
                                   '  if (!initialized_ || !imguiFrameOpen_ || !cameraPlacementVisible_)')
    target = f'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/{source.name}.obj'
    objects.append(federation.compile_copy(ninja, build, work, source, '#include <filesystem>\n' + code, target))
    return federation.link_probe(ninja, build, work, objects)


class CoverageProbe:
    def __init__(self, editor):
        self.editor = editor
        self.sequence = 0
        (editor.work / 'coverage-show-panel').touch()

    def command(self, action, **data):
        self.sequence += 1
        root = self.editor.work
        request = root / f'coverage-request-{self.sequence}.json'
        temp = request.with_suffix('.tmp')
        temp.write_text(json.dumps({'action': action, **data}), encoding='utf-8')
        temp.replace(request)
        reply = self.read(action, root / f'coverage-response-{self.sequence}.json')
        assert reply['action'] == action and not reply['probeError'], reply
        return reply

    def read(self, label, file):
        def read():
            try:
                data = file.read_bytes()
                return json.loads(data) if data.endswith(b'\n') else None
            except (OSError, ValueError):
                return None

        return self.editor.wait(label, read)

    def state(self, label, predicate):
        def check():
            state = self.command('snapshot')
            return state if predicate(state) or state['failed'] else None

        state = self.editor.wait(label, check)
        assert not state['failed'], state
        return state

    def rendered(self, candidate):
        state = self.command('rendered', candidateIndex=candidate)
        assert not state['failed'], state
        file = self.editor.work / f'coverage-rendered-{self.sequence}.json'
        response = self.read('retired rendered depth and IDs', file)
        assert not response['error'], response
        pixels = np.fromfile(file.with_suffix('.bin'), dtype=PIXEL)
        assert pixels.size == response['width'] * response['height'], response
        return pixels, response['objects']


def stage_files(work):
    model = work / 'survey-wall.ifc'
    template = federation.FIXTURES / 'federation-architecture-millimetres.ifc'
    federation.write_revised_ifc(model, template, 'EPSG:5783')
    content = model.read_text(encoding='ascii')
    content = federation.replace_once(content, '#20=IFCCARTESIANPOINT((0.,0.,0.));',
                                       '#20=IFCCARTESIANPOINT((30000.,-9000.,350.));')
    content = federation.replace_once(content, '4000.,250.', '250.,3600.')
    content = federation.replace_once(content, 'Architecture wall with colliding GUID', TARGET_SOURCE)
    content = content[:content.index('#40=')] + content[content.index('#48='):]
    content = federation.replace_once(content, ',(#27,#47),#14)', ',(#27),#14)')
    model.write_text(content, encoding='ascii')

    writer = runpy.run_path(str(federation.TERRAIN_FIXTURES / 'make_elevation_fixture.py'))['write_raster']
    profiles = {'flat': lambda x: 0.0, 'ridge': lambda x: 3.8 if x in (7, 8) else 0.0,
                'missing': lambda x: -10024 if x in (6, 7) else 0.0,
                'surface': lambda x: 8.0 if x in (10, 11) else 0.0}
    layers = {}
    for label, heights in profiles.items():
        path = work / f'{label}.tif'
        writer(path, 'ramp', elevation_adjustment=lambda x, y: heights(x) - .5 * x - .25 * y)
        layers[label] = path
    return model, layers


def stage_workspace(editor, model, layers, workspace):
    installed = federation.wait_operation(editor, 'add', path=str(model), name=TARGET_SOURCE)
    assert installed['site']['frame']['verticalReference'] == 'EPSG:5783', installed
    assert len(installed['objects']) == 1, installed
    keys = {}
    for name, path in layers.items():
        state = federation.wait_operation(editor, 'add-site-layer', name=name, path=str(path),
            horizontalReference='', verticalReference='', axisOrder='ENH', metresPerUnit=1.0,
            terrain={'role': 'surface' if name == 'surface' else 'ground',
                     'window': [0, 0, 32, 16], 'visible': name == 'flat'})
        row = state['site']['layers'][-1]
        keys[name] = row['key']
        assert row['verticalReference'] == 'EPSG:5783' and row['terrain']['raster']['hasNoData'], row
    federation.wait_operation(editor, 'save', path=str(workspace))
    return keys


def target_mask(pixels, objects):
    entry, = [entry for entry in objects if entry['guid'] == federation.WALL_GUID and not entry['terrainLayer']]
    return pixels['object_id'] == entry['pickId']


def check_rendered(pixels, objects, seen, obstacle):
    target = target_mask(pixels, objects)
    count = int(target.sum())
    if obstacle:
        ids = [row['pickId'] for row in objects if row['terrainLayer'] == obstacle]
        assert ids and count == 0 and seen is not None, (ids, count)
        rays = pixels[seen]
        assert rays.size and np.isin(rays['object_id'], ids).all(), objects
        assert 1.0 < rays['depth'].min() <= rays['depth'].max() < 24.0, rays['depth']
        return {'targetPixels': count, 'nearerTerrainPixels': int(rays.size), 'nearerDepthRangeMetres':
                [float(rays['depth'].min()), float(rays['depth'].max())]}, target
    assert count > 32, count
    depths = pixels['depth'][target]
    # The high camera sees the top as well as the front face of the 0.25 m wall.
    assert 26.855 <= depths.min() <= 26.895 and depths.max() <= 27.145, depths
    assert np.mean(np.abs(depths - 26.875) <= .02) > .9, depths
    return {'targetPixels': count, 'targetDepthRangeMetres': [float(depths.min()), float(depths.max())]}, target


def exercise(probe_exe, work, revision):
    source_dir = work / 'site'
    source_dir.mkdir()
    model, layers = stage_files(source_dir)
    workspace = source_dir / 'outdoor.vsrfederation'
    recipe = source_dir / 'selected-camera-recipe.json'
    environment, flags = federation.editor_settings(work)
    for option, value in zip(('--width', '--height'), SIZE, strict=True):
        flags[flags.index(option) + 1] = str(value)
    flags[flags.index('--sky') + 1] = 'gradient'
    flags += ['--sky-horizon', '0.32', '0.42', '0.56', '--sky-zenith', '0.10', '0.24', '0.50',
              '--sky-ground', '0.20', '0.20', '0.18', '--environment-intensity', '1.0',
              '--directional-direction', '0.6', '-0.8', '0.3', '--directional-intensity', '2.0']
    receipts = []
    with federation.running_editor(probe_exe, work / 'native', (environment, flags), revision) as editor:
        build = editor.command('snapshot')['build']
        keys = stage_workspace(editor, model, layers, workspace)
        probe = CoverageProbe(editor)
        row = probe.state('outdoor BIM target', lambda item: len(item['targets']) == 1)
        target, = row['targets']
        probe.command('target', instanceId=target['id'])
        for index, eye in enumerate(VIEWPOINTS):
            editor.command('aim', eye=eye, yaw=0.0)
            probe.command('add-camera')
            probe.state('candidate camera added', lambda item: len(item['candidates']) == index + 1)

        layers_visible = {'flat'}
        selected_ground = None
        include_surface = False
        seen = {}
        scenarios = [
            ('flat-low', 'flat', False, 0, 'Visible', None),
            ('ridge-low', 'ridge', False, 0, 'Occluded', 'ridge'),
            ('ridge-high', 'ridge', False, 1, 'Visible', None),
            ('missing-low', 'missing', False, 0, 'Unknown', None),
            ('surface-high', 'ridge', True, 1, 'Occluded', 'surface'),
        ]
        for label, ground, surface, candidate, status, obstacle in scenarios:
            probe.command('overview')
            visible = {ground, 'surface'} if surface else {ground}
            for name in sorted(layers_visible ^ visible):
                federation.wait_operation(editor, 'terrain-visibility', sourceKey=keys[name], visible=name in visible)
            if visible != layers_visible:
                federation.wait_operation(editor, 'save', path=str(workspace))
            layers_visible = visible
            if not surface and include_surface:
                probe.command('include-surface', enabled=False)
            if ground != selected_ground:
                probe.command('ground', path=keys[ground])
                selected_ground = ground
            if surface and not include_surface:
                probe.command('surface', path=keys['surface'])
                probe.command('date', path=SURFACE_DATE)
                probe.command('include-surface', enabled=True)
            include_surface = surface
            probe.command('select-camera', candidateIndex=candidate)
            probe.command('evaluate')
            finished = probe.state(f'{label} evaluation', lambda item: not item['busy'] and
                                   bool(item['candidates'][candidate]['results']))
            result, = finished['candidates'][candidate]['results']
            assert result['status'] == status, (label, result)
            assert (result['visiblePixels'] > 0) == (status == 'Visible'), (label, result)
            if status == 'Unknown':
                assert 'missing elevation' in result['detail'], result

            pixels, objects = probe.rendered(candidate)
            measured, visibility = check_rendered(pixels, objects, seen.get(candidate), keys[obstacle] if obstacle else None)
            if status == 'Visible':
                seen[candidate] = visibility
                assert result['visiblePixels'] == measured['targetPixels'], (result, measured)
            if status == 'Occluded':
                witness = re.fullmatch(r'(Ground DTM|Surface DSM) blocks a sightline at \(([^)]+)\) project m',
                                       result['detail'])
                assert witness and witness[1] == ('Surface DSM' if surface else 'Ground DTM'), result
                point = [float(axis) for axis in witness[2].split(', ')]
                # The fixture cameras have no tilt and face along positive project X.
                expected_east = VIEWPOINTS[candidate][0] + measured['nearerDepthRangeMetres'][0]
                assert len(point) == 3 and abs(point[0] - expected_east) < .02, (result, measured)
                result['witnessProjectMetres'] = point
            if label == 'ridge-high':
                probe.state('both ridge candidates evaluated', lambda item: item['canOptimize'])
                probe.command('budget', cameraBudget=1)
                chosen = probe.command('optimize')
                name = finished['candidates'][candidate]['name']
                assert not chosen['failed'] and len(chosen['layoutRows']) == 1, chosen
                assert chosen['layoutRows'][0].startswith(f'{name} · 1 '), chosen
                layout = {'scenario': 'ridge', 'cameraBudget': 1, 'chosenCandidate': candidate,
                          'status': chosen['status'], 'rows': chosen['layoutRows']}
            view = work / f'{label}.png'
            editor.command('screenshot', path=str(view))
            editor.wait(view.name, view.is_file)
            receipts.append({'case': label, 'candidate': candidate, 'ground': ground, 'includeSurface': surface,
                             'assessment': result, 'rendered': measured, 'capture': view.name})
            if label == 'ridge-high':
                review = work / 'ridge-layout-review.png'
                probe.command('capture-review', path=str(review))
                editor.wait(review.name, review.is_file)
                layout['capture'] = review.name
                probe.command('type-filter', type='IfcDoor')
                filtered = probe.state('stale layout cleared after changing IFC type filter',
                                       lambda item: 'BIM visibility changed' in item['status'])
                assert filtered['bimObjectRevision'] == chosen['bimObjectRevision'], filtered
                assert not filtered['canOptimize'] and not filtered['layoutRows'], filtered
                assert all(not camera['results'] for camera in filtered['candidates']), filtered
                assert filtered['targets'] == chosen['targets'], filtered
                layout['visibilityChange'] = filtered['status']
                probe.command('type-filter', type='')

        probe.command('budget', cameraBudget=1)
        probe.command('save', path=str(recipe))
        editor.wait(recipe.name, recipe.is_file)
        saved = json.loads(recipe.read_bytes())
        assert (saved['version'], saved['targetInstanceIds']) == (2, [target['id']]), saved
        scenario = saved['outdoor']
        assert scenario['includeSurface'] and scenario['surfaceDate'] == SURFACE_DATE, scenario
        assert scenario['ground']['key'] == keys['ridge'] and scenario['surface']['key'] == keys['surface'], scenario
        assert scenario['workspace']['fingerprint'] == federation.fingerprint(workspace), scenario
        assert len(saved['candidates']) == len(VIEWPOINTS) and scenario['cameraBudget'] == 1, saved
        loaded = probe.command('open', path=str(recipe))
        assert not loaded['failed'] and len(loaded['candidates']) == len(VIEWPOINTS), loaded

    log = (work / 'native' / 'editor.log').read_text(encoding='utf-8', errors='replace')
    errors = [line for line in log.splitlines() if any(marker in line for marker in
              ('Validation Error:', 'SYNC-HAZARD', '[imgui-error]'))]
    assert not errors, '\n'.join(errors[:20])
    output = {'build': build, 'calibratedExtent': SIZE, 'targetGuid': federation.WALL_GUID, 'cases': receipts,
              'layout': layout, 'workspace': workspace.relative_to(work).as_posix(),
              'recipe': recipe.relative_to(work).as_posix()}
    (work / 'outdoor-coverage-evidence.json').write_text(json.dumps(output, indent=2) + '\n', encoding='utf-8')
    print(f'Verified native flat, ridge, NoData and dated surface camera coverage in {work}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-outdoor-coverage-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(args.build_dir.resolve(), work)
    exercise(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
