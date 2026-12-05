"""Reopen the offline Belval site packages and verify measured district terrain."""

import argparse
from contextlib import contextmanager
import json
import math
from pathlib import Path
import re
from shutil import copy2
from tempfile import mkdtemp

import numpy as np
import rasterio
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation
from dataset_recipe_editor_windows_runtime_regression import RecipeEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER
from video_review_windows_runtime_regression import click


SITE_FRAME = {'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
              'originMetres': [64131., 63317., 300.], 'projectXAngleDegrees': 0.}
DISTRICT_VIEW = ((1250., 1230., 1480.), (40., 4., 190.))
CAMPUS_VIEW = ((355., 236., 528.), (14., 13., -36.))
PHOTOMESH_VIEW = ((1500., 1400., 1690.), (30., 12., 175.))
SECTION_SAMPLES = [(0., 308.55), (15., 308.49), (30., 308.37), (45., 308.55), (60., 308.44)]
BUDGET_FIELD = 'Ray surface budget (MiB)'
BUDGET_DIAGNOSTIC = 'Unsupported reference scene (DDGI surface metadata exceeds configured surface budget)'
DISTRICT_PATH_SAMPLES = 32


def budget_input_sources(build, work):
    cache = (build / 'CMakeCache.txt').read_text(encoding='utf-8')
    imgui = re.search(r'^imgui_DIR:[^=]+=(.+)$', cache, re.M)
    assert imgui, 'The release CMake cache does not identify its linked docking ImGui package'
    headers = Path(imgui[1]).resolve(strict=True).parents[1] / 'include'
    replace = federation.replace_once

    def docking_headers(code):
        for header in ('imgui.h', 'imgui_internal.h', 'imgui_stdlib.h', 'imgui_impl_glfw.h', 'imgui_impl_vulkan.h'):
            code = code.replace(f'#include <{header}>', f'#include "{(headers / header).as_posix()}"')
        return code

    observation = work / 'budget_observation.h'
    observation.write_text(docking_headers(OBSERVATION_HEADER.read_text(encoding='utf-8')), encoding='utf-8')
    observe = f'#include "{observation.as_posix()}"'
    probe = work / 'budget_keyboard.h'
    keys = replace(PROBE_HEADER.read_text(encoding='utf-8'), '#include <imgui_internal.h>\n', '')
    keys = replace(keys, '#include "windows_keyboard_review_observation.h"', observe)
    keys = replace(keys, '      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);',
                   '      SendMessageW(native, WM_MOUSEMOVE, 0, location);\n'
                   '      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);')
    keys = replace(keys, '    replayMousePosition.reset();\n', '')
    probe.write_text(keys, encoding='utf-8')

    app_path = federation.REPO / 'src/app/Application.cpp'
    app = replace(app_path.read_text(encoding='utf-8'), '#include <dwmapi.h>',
                  f'#include <dwmapi.h>\n#include "{probe.as_posix()}"')
    app = replace(app, '  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {',
                  '  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n'
                  '  while (!window_->shouldClose()) {')
    app = replace(app, '    window_->pollEvents();\n    renderer_->processInput(dt);',
                  '    window_->pollEvents();\n    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n'
                  '    renderer_->processInput(dt);')
    app = replace(app, '    renderer_->drawFrame(framebufferResized_);\n    if (renderer_->gfxCaptureComplete()) break;',
                  '    renderer_->drawFrame(framebufferResized_);\n'
                  '    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n'
                  '    if (renderer_->gfxCaptureComplete()) break;')

    gui_path = federation.REPO / 'src/utility/GuiManager.cpp'
    gui = replace(gui_path.read_text(encoding='utf-8'), '#include <imgui_stdlib.h>',
                  '#include <imgui_stdlib.h>\n' + observe)
    gui = replace(gui, '  ImGui::NewFrame();', '  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();')
    field = (f'ImGui::InputScalar("{BUDGET_FIELD}", ImGuiDataType_S64, &raySurfaceBudgetMiB,\n'
             '                           nullptr, nullptr, nullptr,\n'
             '                           ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)')
    for label, item in (('Render menu', 'ImGui::BeginMenu("Render")'),
                        ('Render settings', 'ImGui::MenuItem("Render settings")'),
                        (BUDGET_FIELD, field)):
        gui = replace(gui, item, f'keyboard_review_test::ObserveNativeWidget("{label}", {item})')
    return ((app_path, app, 'src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj'),
            (gui_path, docking_headers(gui), 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'))


def build_probe(build, work, recover_surface_budget=False):
    request, observation, original_link = federation.REQUEST, federation.OBSERVATION, federation.link_probe
    try:
        anchor = '        camera->setPosition({eye[0], eye[1], eye[2]});\n'
        federation.REQUEST = federation.replace_once(
            request, anchor,
            '        if (auto* perspective = dynamic_cast<container::scene::PerspectiveCamera*>(camera))\n'
            '          perspective->setNearFar(0.1f, 6000.0f);\n' + anchor)
        anchor = '    appendNeuralCaptureTelemetry(response);\n'
        extra_observation = ''
        if recover_surface_budget:
            extra_observation = ('    response["raySurfaceBudgetMiB"] = gui.ddgiSettings().surfaceBudgetBytes / (1024ull * 1024);\n'
                                 '    const auto& camera = telemetry.at("camera");\n'
                                 '    response["camera"] = {{"position", camera.at("position")},\n'
                                 '        {"unjitteredViewProjColumns", camera.at("unjitteredViewProjColumns")}};\n')
            inputs = budget_input_sources(build, work)

            def link_with_input(ninja, build, work, objects):
                input_objects = [federation.compile_copy(ninja, build, work, path, code, target)
                                 for path, code, target in inputs]
                return original_link(ninja, build, work, objects + input_objects)

            federation.link_probe = link_with_input
        federation.OBSERVATION = federation.replace_once(
            observation, anchor, anchor + '    const auto telemetry = captureTelemetry();\n'
            '    response["referencePath"] = telemetry.value("referencePath", Json::object());\n'
            '    response["adaptiveRaySurfaceBudget"] = gui.ddgiSettings().adaptiveSurfaceBudget;\n' + extra_observation)
        return federation.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation
        federation.link_probe = original_link


def read_json(path):
    return json.loads(path.read_bytes())


def stage_relocated(work, source):
    workspace = read_json(source)
    original = work / 'prepared'
    original.mkdir(parents=True)
    copy2(source, original / source.name)
    for row in workspace['sources'] + workspace['site']['layers']:
        relative = Path(row['path'])
        assert not relative.is_absolute() and '..' not in relative.parts, row
        dependency = source.parent / relative
        # Terrain and map layers have composite fingerprints that the native opener verifies.
        if row in workspace['sources']:
            assert row['fingerprint'] == federation.fingerprint(dependency), dependency
        target = original / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        copy2(dependency, target)
        if row.get('kind') == 'imagery':
            copy2(dependency.with_suffix('.pgw'), target.with_suffix('.pgw'))
    moved = work / 'relocated together'
    original.rename(moved)
    assert not original.exists()
    return moved / source.name, workspace


def section_evidence(editor, state):
    profile = state['siteSectionProfile']
    assert profile['lengthMetres'] == 60. and profile['terrainHeightQualified'], profile
    assert profile['verticalReference'] == 'EPSG:9895' and not profile['ifcHeightsQualified'], profile
    samples = []
    for station, height in SECTION_SAMPLES:
        result = editor.command('locate-site-section', revision=profile['revision'],
                                stationMetres=station, elevationMetres=height)['siteSectionProbe']
        federation.close_number(result['terrainElevationMetres'], height)
        samples.append({'stationMetres': station, 'terrainElevationMetres': result['terrainElevationMetres']})
    sill = next(index for index, line in enumerate(profile['ifc'])
                if 'Project-authored test sill' in line['occurrenceLabel']
                and abs(line['fromElevationMetres'] - 308.8) < 1e-5
                and abs(line['toElevationMetres'] - 308.8) < 1e-5
                and min(line['fromStationMetres'], line['toStationMetres']) <= 45.
                <= max(line['fromStationMetres'], line['toStationMetres']))
    result = editor.command('locate-site-section', revision=profile['revision'], stationMetres=45.,
                            elevationMetres=308.8, ifcSegment=sill)
    assert result['selected']['guid'] == '4000000000000000000127', result['selected']
    clearance = result['siteSectionProbe']['clearanceMetres']
    federation.close_number(clearance, .25, 1e-5)
    context_index, context = next((index, line) for index, line in enumerate(profile['ifc'])
                                  if 'ACT LoD2' in line['occurrenceLabel'])
    context_result = editor.command(
        'locate-site-section', revision=profile['revision'], ifcSegment=context_index,
        stationMetres=(context['fromStationMetres'] + context['toStationMetres']) / 2.,
        elevationMetres=(context['fromElevationMetres'] + context['toElevationMetres']) / 2.)['siteSectionProbe']
    assert context_result['clearanceMetres'] is None and 'no verified common' in context_result['verticalDiagnostic']
    return {'samples': samples, 'sillClearanceMetres': clearance,
            'contextClearanceMetres': None, 'contextDiagnostic': context_result['verticalDiagnostic']}


def tile_evidence(editor, state, saved, root):
    rows = {row['key']: row for row in state['terrainLayers']}
    assert len(rows) == len(state['terrainObjects']) == 5
    assert sorted(row['columnResolutionMetres'] for row in rows.values()) == [.5, 3., 3., 3., 3.]
    tiles = []
    for layer in saved['site']['layers']:
        if not layer['terrain']:
            continue
        path = root / layer['path']
        row = rows[layer['key']]
        assert row['status'] == 'Loaded' and not row['diagnostic'], row
        with rasterio.open(path) as source:
            assert source.crs.to_epsg() == 2169 and source.res == (
                row['columnResolutionMetres'], row['rowResolutionMetres'])
            samples = source.read(1, masked=True)
            assert (row['totalSamples'], row['validSamples']) == (samples.size, samples.count()), (path, row)
            centre = source.height // 2, source.width // 2
            coords = [float(value) for value in source.xy(*centre)]
            expected = float(samples[centre])
            pick = federation.locate_site_map(editor, coords)
            assert pick['elevationQualified'] and pick['imagePixel'] is not None, pick
            federation.close_number(pick['elevationMetres'], expected)
            tile = {'file': path.name, 'centralEastNorthMetres': coords, 'sourceMetres': expected,
                    'rendererMetres': pick['elevationMetres'], 'totalSamples': row['totalSamples'],
                    'validSamples': row['validSamples']}
            missing = np.argwhere(np.ma.getmaskarray(samples))
            if len(missing):
                coords = [float(value) for value in source.xy(*missing[len(missing) // 2])]
                pick = federation.locate_site_map(editor, coords)
                assert not pick['elevationQualified'] and pick['elevationMetres'] is None, pick
                assert pick['terrainStatus'] == 'Elevation NoData', pick
                tile['noDataWitnessEastNorthMetres'] = coords
            tiles.append(tile)
    assert sum('noDataWitnessEastNorthMetres' in tile for tile in tiles) == 1, tiles
    return tiles


def aim(editor, view):
    eye, target = view
    x, y, z = (end - start for start, end in zip(eye, target, strict=True))
    editor.command('aim', eye=eye, yaw=math.degrees(math.atan2(-z, x)),
                   pitch=math.degrees(math.atan2(y, math.hypot(x, z))))


def capture(editor, path, view, expected_technique, path_samples=None, *, budget_exhausted=None):
    if view is not None:
        aim(editor, view)
    if path_samples:
        def settled(state):
            reference = state['referencePath']
            if reference.get('attemptedSamples', 0) < path_samples:
                return False
            if budget_exhausted is None:
                return True
            width, height = state['framebufferSize']
            if budget_exhausted:
                return (reference['status'] == BUDGET_DIAGNOSTIC
                        and reference['unsupportedSamples'] == width * height * path_samples)
            return (not reference['status']
                    and reference['unsupportedSamples'] == reference['rejectedSamples'] == 0)

        editor.state('settled district path tracing', settled)
    editor.command('screenshot', path=str(path))
    federation.wait_for_png(editor, path)
    metadata_file = path.with_suffix('.png.capture.json')
    def complete_metadata():
        try:
            return read_json(metadata_file)
        except (OSError, json.JSONDecodeError):
            return None

    metadata = editor.wait(metadata_file.name, complete_metadata)
    if expected_technique:
        assert metadata['bim']['technique'] == expected_technique, metadata
    if path_samples:
        evidence = metadata['referencePath']
        assert metadata['source'] == 'viewport' and not metadata['includesUi'], metadata
        assert evidence['sampleLimitReached'] and evidence['attemptedSamplesPerPixel'] == path_samples, evidence
        assert evidence['backend'] == 'inline-ray-query' and evidence['rejectedSamples'] == 0, evidence
        if budget_exhausted:
            assert evidence['status'] == BUDGET_DIAGNOSTIC and evidence['hasDiagnostics'], evidence
            assert evidence['unsupportedSamples'] == metadata['width'] * metadata['height'] * path_samples, evidence
        else:
            assert not evidence['status'] and not evidence['hasDiagnostics'] and evidence['unsupportedSamples'] == 0, evidence
    with Image.open(path) as image:
        assert image.size == (1280, 900), image.size
        pixels = np.asarray(image.convert('RGB'))
        distinct_colors = int(np.unique(pixels.reshape(-1, 3), axis=0).shape[0])
        if budget_exhausted is None:
            assert distinct_colors > 1000, path
            assert np.mean((pixels[..., 0] > 244) & (pixels[..., 1] < 15) & (pixels[..., 2] > 244)) < .001, path
        else:
            magenta_fraction = float(np.mean((pixels[..., 0] > 225) & (pixels[..., 1] < 35) & (pixels[..., 2] > 225)))
            if budget_exhausted:
                assert magenta_fraction >= .98, (path, magenta_fraction)
            else:
                assert distinct_colors > 1000 and magenta_fraction < .001, (path, distinct_colors, magenta_fraction)
    record = {'image': path.name, 'metadata': metadata_file.name}
    if budget_exhausted is not None:
        record.update(magentaFraction=magenta_fraction, distinctColors=distinct_colors)
    return record


@contextmanager
def budget_editor(probe, directory, settings, expected_revision):
    editor = RecipeEditor(probe, directory, *settings)
    try:
        federation.verify_build(editor.command('snapshot'), expected_revision)
        yield editor
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def enter_budget(editor, draft, initial, applied):
    click(editor, BUDGET_FIELD)
    active = editor.keyboard('wait', frames=2)
    assert active['wantTextInput'] and active['activeId'] and active['navWindow'] == 'Scene Controls', active
    editor.keys('Ctrl', 'A')
    editor.keyboard('text', text=str(draft))
    staged = editor.command('snapshot')
    assert staged['raySurfaceBudgetMiB'] == initial, staged['raySurfaceBudgetMiB']
    editor.keys('Enter')
    observation = editor.keyboard('wait', frames=2)
    assert not observation['wantTextInput'], observation
    settled = editor.command('snapshot')
    assert settled['raySurfaceBudgetMiB'] == applied, settled['raySurfaceBudgetMiB']
    return settled


def surface_budget_recovery(editor, work, opened, technique):
    click(editor, 'Render menu')
    click(editor, 'Render settings')
    aim(editor, DISTRICT_VIEW)
    baseline = capture(editor, work / 'district-budget-128.png', None, technique,
                       DISTRICT_PATH_SAMPLES, budget_exhausted=True)
    before = editor.command('snapshot')
    assert before['raySurfaceBudgetMiB'] == 128, before['raySurfaceBudgetMiB']
    assert before['camera']['position'] == list(DISTRICT_VIEW[0]), before['camera']
    enter_budget(editor, 512, initial=128, applied=512)
    recovered = capture(editor, work / 'district-overview.png', None, technique,
                        DISTRICT_PATH_SAMPLES, budget_exhausted=False)
    after = enter_budget(editor, 0, initial=512, applied=512)
    for key in ('generation', 'workspaceKey', 'workspacePath', 'installedFingerprints', 'sources', 'site',
                'terrainLayers', 'selected', 'build'):
        assert before[key] == after[key] == opened[key], key
    assert before['camera'] == after['camera'], (before['camera'], after['camera'])
    failed_metadata, recovered_metadata = (read_json(work / capture_info['metadata'])
                                            for capture_info in (baseline, recovered))
    assert failed_metadata['sceneRevisions'] == recovered_metadata['sceneRevisions']
    invalid_reference = after['referencePath']
    assert invalid_reference['attemptedSamples'] == DISTRICT_PATH_SAMPLES and not invalid_reference['status'], invalid_reference
    assert invalid_reference['unsupportedSamples'] == invalid_reference['rejectedSamples'] == 0, invalid_reference
    assert invalid_reference['historyResets'] == recovered_metadata['referencePath']['historyResets'], invalid_reference
    return recovered, {'initialMiB': 128, 'appliedMiB': 512, 'afterZeroMiB': after['raySurfaceBudgetMiB'],
                       'before': baseline, 'recovered': recovered, 'camera': before['camera'],
                       'workspace': before['workspacePath'], 'workspaceGeneration': before['generation']}


def run(probe, work, district, photomesh, revision, path_trace, recover_surface_budget=False):
    parcel = federation.REPO / 'examples/belval/belval-entrance.vsrfederation'
    small, _ = stage_relocated(work / 'entrance', parcel)
    wide, district_workspace = stage_relocated(work / 'district', district)
    env, flags = federation.editor_settings(work)
    flags += ['--model', '', '--background-color', '.46', '.54', '.64', '--sky-horizon', '.59', '.66', '.74',
              '--exposure', '.92', '--tone-map', 'neutral', '--environment-intensity', '.76',
              '--directional-intensity', '1.4', '--camera-fov', '44']
    with federation.running_editor(probe, work / 'editor-entrance', (env, flags), revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(small))
        assert opened['site']['frame'] == SITE_FRAME and len(opened['objects']) == 42
        entrance = section_evidence(editor, opened)
    district_flags = flags.copy()
    technique = 'deferred-raster'
    if path_trace:
        technique = 'path-tracing'
        district_flags[district_flags.index('--render-technique') + 1] = technique
        district_flags.remove('--no-ray-query')
        district_flags += ['--path-spp', '2', '--path-samples', str(DISTRICT_PATH_SAMPLES),
                           '--path-bounces', '2', '--path-seed', '23']
        if recover_surface_budget:
            district_flags += ['--ddgi-surface-memory-mb', '128']
    session = budget_editor if recover_surface_budget else federation.running_editor
    budget_recovery = None
    with session(probe, work / 'editor-district', (env, district_flags), revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(wide))
        if path_trace:
            assert opened['adaptiveRaySurfaceBudget'] == (not recover_surface_budget), opened['adaptiveRaySurfaceBudget']
        assert opened['site']['frame'] == SITE_FRAME and len(opened['objects']) == 817
        assert opened['siteMap']['draped'] and len(opened['siteMap']['layers']) == 1
        for row in opened['sources'] + opened['site']['layers']:
            assert Path(row['path']).is_relative_to(wide.parent), row
        tiles = tile_evidence(editor, opened, district_workspace, wide.parent)
        section = section_evidence(editor, opened)
        assert section['samples'] == entrance['samples'], (section, entrance)
        path_samples = DISTRICT_PATH_SAMPLES if path_trace else None
        if recover_surface_budget:
            overview, budget_recovery = surface_budget_recovery(editor, work, editor.command('snapshot'), technique)
        else:
            overview = capture(editor, work / 'district-overview.png', DISTRICT_VIEW, technique, path_samples)
        captures = [overview, capture(editor, work / 'campus-in-district.png', CAMPUS_VIEW, technique, path_samples)]
    if photomesh:
        flags[flags.index('--model') + 1] = str(photomesh)
        with federation.running_editor(probe, work / 'editor-photomesh', (env, flags), revision) as editor:
            captures.append(capture(editor, work / 'district-aerial-photomesh.png', PHOTOMESH_VIEW, None))
    report = {'build': opened['build'], 'siteFrame': SITE_FRAME, 'ifcOccurrences': len(opened['objects']),
              'drapedOrthophoto': True, 'entrance': entrance, 'districtSection': section, 'terrain': tiles,
              'captures': captures}
    if path_trace:
        report['adaptiveRaySurfaceBudget'] = opened['adaptiveRaySurfaceBudget']
    if budget_recovery is not None:
        report['raySurfaceBudgetRecovery'] = budget_recovery
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--workspace', required=True, type=Path, help='Belval campus-and-district .vsrfederation')
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--expected-revision', required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--photomesh', type=Path, help='Capture the standalone Belval district GLB')
    parser.add_argument('--path-trace', action='store_true',
                        help='Render district views with 32 path samples using the default adaptive ray surface budget')
    parser.add_argument('--recover-surface-budget', action='store_true',
                        help='Recover the path-traced district through the native ray surface budget field')
    args = parser.parse_args()
    if args.recover_surface_budget and not args.path_trace:
        parser.error('--recover-surface-budget requires --path-trace')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='belval-district-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work, args.recover_surface_budget)
    report = run(probe.resolve(strict=True), work, args.workspace.resolve(strict=True),
                 args.photomesh.resolve(strict=True) if args.photomesh else None, args.expected_revision,
                 args.path_trace, args.recover_surface_budget)
    (work / 'district-replay.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Verified {report["ifcOccurrences"]} IFC occurrences and {len(report["terrain"])} terrain tiles', flush=True)


if __name__ == '__main__':
    main()
