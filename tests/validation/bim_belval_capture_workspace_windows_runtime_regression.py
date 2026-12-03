"""Verify a relocated real Belval capture, calibrated viewpoints, and IFC inspection."""

import argparse
import json
import math
from pathlib import Path
from shutil import copy2
from tempfile import mkdtemp

import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation
from bim_gaussian_tiles_windows_runtime_regression import coverage as wait_tiles, image_pixels
from bim_nerf_windows_runtime_regression import screenshot as linear_capture


SIZE = (640, 640)
NADIR_SIZE = (432, 432)
ORIGIN = [64131., 63317., 300.]
PROPOSAL = '4000000000000000000127'
SILL_E, SILL_N, SILL_H = 64072.25, 63368.25, 308.8
INSPECT = 'Sill inspection'


def build_probe(build, work):
    replace = federation.replace_once
    request, observation = federation.REQUEST, federation.OBSERVATION
    try:
        federation.REQUEST = replace(request, '      } else if (action == "resize-window") {\n', r'''      } else if (action == "survey-ortho") {
        auto& controller = *subs_.cameraController;
        controller.setOrthographic(scene::SceneGraph::kInvalidNode, true);
        auto& camera = static_cast<scene::OrthographicCamera&>(*controller.camera());
        const auto eye = data.at("eye").get<std::array<float, 3>>();
        camera.setPosition({eye[0], eye[1], eye[2]});
        camera.setYawPitch(90.0f, -89.0f);
        camera.setViewHeight(data.at("viewHeight").get<float>());
        camera.setNearFar(0.1f, 6000.0f);
        refreshCameraData();
      } else if (action == "capture-display") {
        const auto mode = data.at("mode").get<std::string>();
        gui.setGBufferViewMode(mode == "coverage" ? ui::GBufferViewMode::CaptureCoverage
            : mode == "occlusion" ? ui::GBufferViewMode::CaptureOcclusion : ui::GBufferViewMode::Lit);
      } else if (action == "sill-floor-plan") {
        auto presentation = *currentViewpointSnapshot().presentation;
        presentation.floorPlan = {.enabled = data.at("enabled").get<bool>(), .depthTest = false,
            .elevationMode = ui::BimFloorPlanElevationMode::SourceElevation,
            .color = {1, 0.3f, 0.015f}, .opacity = 1.0f, .lineWidth = 3.0f};
        gui.applyViewpointPresentation(presentation);
      } else if (action == "resize-window") {
''')
        marker = '          if (action == "neural-capture-visibility") return Command::SetNeuralCaptureVisibility;\n'
        federation.REQUEST = replace(federation.REQUEST, marker, marker + r'''          if (action == "select-capture-camera") return Command::PreviewNeuralCamera;
          if (action == "exit-capture-camera") return Command::ExitNeuralCamera;
''')
        federation.REQUEST = replace(federation.REQUEST, 'action != "snapshot"',
                                     'action != "snapshot" && action != "inspect-capture"')
        marker = '    appendNeuralCaptureTelemetry(response);\n'
        federation.OBSERVATION = replace(observation, marker, marker + r'''    if (action == "inspect-capture") {
      const auto capture = captureTelemetry();
      response["view"] = {{"camera", capture.at("camera")}, {"gpu", capture.at("gpu")},
          {"technique", capture.at("technique")}, {"oit", capture.at("oit")}};
    }
''')
        return federation.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation


def read(path):
    return json.loads(path.read_bytes())


def calibrated_camera(name, eye, aim):
    forward = np.asarray(aim, dtype=np.float64) - eye
    forward /= np.linalg.norm(forward)
    right = np.cross(forward, (0, 1, 0))
    right /= np.linalg.norm(right)
    down = np.cross(forward, right)
    pose = np.column_stack((right, down, forward, eye))
    pose = np.vstack((pose, [0, 0, 0, 1]))
    focal = SIZE[1] / (2 * math.tan(math.radians(42 / 2)))
    return {'id': name, 'width': SIZE[0], 'height': SIZE[1], 'fx': focal, 'fy': focal,
            'cx': SIZE[0] / 2, 'cy': SIZE[1] / 2, 'sourceFromCamera': pose.ravel(order='F').tolist(),
            'image': None, 'distortion': None}


def stage(workspace, destination):
    root = workspace.parent.parent
    staged = destination / workspace.relative_to(root)
    document = read(workspace)
    layer = next(layer for layer in document['site']['layers'] if layer['neuralCapture'])
    manifest = (workspace.parent / layer['path']).resolve(strict=True)
    refs = [(workspace.parent / row['path']).resolve(strict=True)
            for row in document['sources'] + document['site']['layers']]
    refs += [(manifest.parent / tile['source']['path']).resolve(strict=True) for tile in read(manifest)['tiles']]
    refs += [path.with_suffix('.pgw') for path in refs if path.suffix == '.png']
    for path in refs:
        target = destination / path.relative_to(root)
        target.parent.mkdir(parents=True, exist_ok=True)
        copy2(path, target)
    layer['neuralCapture']['cameras'] = [
        calibrated_camera('District overview', [1150., 1120., 1280.], [0., 8., 0.]),
        calibrated_camera(INSPECT, [-62.5, 11.6, -45.], [SILL_E - ORIGIN[0], 8.67, ORIGIN[1] - SILL_N]),
    ]
    staged.write_text(json.dumps(document, indent=2) + '\n', encoding='utf-8')
    return staged, layer


def capture(editor, path, size=SIZE):
    editor.command('screenshot', path=str(path))
    federation.wait_for_png(editor, path)
    with Image.open(path) as image:
        assert image.size == size, (path, image.size)
    sidecar = path.with_suffix(path.suffix + '.capture.json')

    def published():
        try:
            return read(sidecar)
        except (OSError, ValueError):
            return None

    return editor.wait(sidecar.name, published)


def assert_selection(state, source_key):
    selected = state['selected']
    assert selected and (selected['sourceKey'], selected['sourceId'], selected['guid']) == (
        source_key, '#27', PROPOSAL), selected
    assert selected['visible'], selected
    return selected


def sill_section(editor, source_key, line):
    operation = editor.state('loaded sill cross-section', lambda state: state['siteSectionProfile'] is not None)
    assert operation['site']['section'] == line
    profile = operation['siteSectionProfile']
    assert profile['terrainHeightQualified'] and profile['verticalReference'] == 'EPSG:9895', profile
    choices = [(index, segment) for index, segment in enumerate(profile['ifc'])
               if 'Project-authored test sill' in segment['occurrenceLabel']
               and np.allclose([segment['fromElevationMetres'], segment['toElevationMetres']], SILL_H, atol=1e-5, rtol=0)
               and min(segment['fromStationMetres'], segment['toStationMetres']) <= 45
               <= max(segment['fromStationMetres'], segment['toStationMetres'])]
    assert choices, profile
    state = editor.command('locate-site-section', revision=profile['revision'], stationMetres=45.,
                           elevationMetres=SILL_H, ifcSegment=choices[0][0])
    assert_selection(state, source_key)
    result = state['siteSectionProbe']
    federation.point(result['siteMetres'], (SILL_E, SILL_N, SILL_H), 1e-5)
    assert result['clearanceMetres'] is not None and .15 < result['clearanceMetres'] < .35, result
    return result


def native_camera(editor, key, name):
    active = editor.command('inspect-capture')
    assert active['neuralCaptures']['camera'] == {'layer': key, 'name': name}
    return active['view']['camera']


def has_plan_receipt(metadata):
    plan = metadata['bim']['floorPlan']
    return plan['enabled'] and plan['drawCount'] > 0 and plan['recordedRoute'] != 'none'


def oit_has_drops(state):
    oit = state['view']['oit']
    return oit.get('overflowed', False) or oit.get('droppedFragments', 0) > 0


def run(probe, work, source, revision):
    original, layer = stage(source, work / 'prepared')
    key = layer['key']
    workspace = read(original)
    assert workspace['site']['frame']['originMetres'] == ORIGIN
    assert workspace['site']['frame']['horizontalReference'] == layer['horizontalReference'] == 'EPSG:2169'
    assert workspace['site']['frame']['verticalReference'] == layer['verticalReference'] == 'EPSG:9895'
    environment, flags = federation.editor_settings(work)
    for dimension, value in zip(('width', 'height'), SIZE, strict=True):
        flags[flags.index('--' + dimension) + 1] = str(value)
    flags += ['--model', '', '--exposure', '1', '--tone-map', 'neutral', '--background-color', '.46', '.54', '.64']
    settings = environment, flags
    saved = original.with_name('belval-inspection.vsrfederation')
    with federation.running_editor(probe, work / 'editor-first', settings, revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(original))
        assert len(opened['objects']) == 817 and 'camera' not in opened['neuralCaptures'], opened['diagnostic']
        sill = federation.source(opened, 'belval-test-sill')
        context = federation.source(opened, 'belval-district-context')
        assert sill['horizontalReference'] == 'EPSG:2169' and sill['verticalReference'] == 'EPSG:9895'
        assert sill['placed'] and context['placed']
        editor.command('select-capture-camera', sourceKey=key, name='District overview')
        wait_tiles(editor, key)
        capture(editor, work / 'district-with-ifc.png')
        federation.wait_operation(editor, 'visibility', sourceKey=context['key'], visible=False)
        terrain_key = next(row['key'] for row in workspace['site']['layers'] if row['terrain'])
        line = {'terrainLayerKey': terrain_key, 'startEastNorthMetres': [SILL_E, SILL_N - 45],
                'endEastNorthMetres': [SILL_E, SILL_N + 15]}
        federation.wait_operation(editor, 'set-site-section', section=line)
        original_cut = sill_section(editor, sill['key'], line)
        editor.command('select-capture-camera', sourceKey=key, name=INSPECT)
        wait_tiles(editor, key, lambda stream: not stream['pendingRequests'])
        active = native_camera(editor, key, INSPECT)
        federation.point(active['position'], [-62.5, 11.6, -45.], 1e-5)
        assert_selection(editor.command('pick'), sill['key'])
        federation.wait_operation(editor, 'save', path=str(saved))
        header = read(saved)
        assert header['captureView'] == {'layerKey': key, 'cameraId': INSPECT}
        assert header['site']['frame'] == workspace['site']['frame'] and header['site']['section'] == line
        assert all(not Path(row['path']).is_absolute() for row in header['sources'] + header['site']['layers'])
        capture(editor, work / 'sill-before-move.png')

    # Rename the whole dependency root so an accidental absolute path cannot work.
    moved = work / 'relocated together'
    old_root = work / 'prepared'
    relocated = moved / saved.relative_to(old_root)
    old_root.rename(moved)
    assert not original.exists() and not saved.exists()
    with federation.running_editor(probe, work / 'editor-reopen', settings, revision) as editor:
        reopened = federation.wait_operation(editor, 'open', path=str(relocated))
        assert_selection(reopened, sill['key'])
        refs = reopened['sources'] + reopened['site']['layers']
        assert all(Path(row['path']).is_relative_to(moved) for row in refs), refs
        wait_tiles(editor, key, lambda stream: not stream['pendingRequests'])
        restored = native_camera(editor, key, INSPECT)
        np.testing.assert_allclose(restored['unjitteredViewProjColumns'], active['unjitteredViewProjColumns'], rtol=0, atol=1e-6)
        assert_selection(editor.command('pick'), sill['key'])
        assert sill_section(editor, sill['key'], line) == original_cut
        capture(editor, work / 'sill-after-move.png')
        editor.command('sill-floor-plan', enabled=True)
        assert has_plan_receipt(capture(editor, work / 'sill-source-floor-plan.png'))
        plan_diff = np.abs(image_pixels(work / 'sill-source-floor-plan.png') - image_pixels(work / 'sill-after-move.png'))
        assert np.count_nonzero(plan_diff.max(axis=-1) > 8 / 255) > 8, 'The BIM plan did not appear in the rendered image'
        editor.command('sill-floor-plan', enabled=False)
        editor.command('capture-display', mode='coverage')
        capture(editor, work / 'sill-capture-coverage.png')
        federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=False)
        hidden = editor.command('snapshot')
        assert 'camera' not in hidden['neuralCaptures'] and not federation.neural_layer(hidden, key)['visible']
        assert federation.occurrence(hidden, sill['key'], '#27')['visible']
        federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=True)
        editor.command('select-capture-camera', sourceKey=key, name=INSPECT)
        wait_tiles(editor, key, lambda stream: not stream['pendingRequests'])
        editor.command('capture-display', mode='lit')
        editor.command('exit-capture-camera')

        # Scan-only north-up comparison with independent ACT imagery. The
        # editor pitch limit leaves a one-degree tilt; the projection is saved.
        federation.wait_operation(editor, 'visibility', sourceKey=sill['key'], visible=False)
        editor.command('survey-ortho', eye=[0., 850., 14.7], viewHeight=1502.)
        # Resize to clear any transparency overflow recorded during inspection.
        editor.command('resize-window', size=NADIR_SIZE)
        editor.state('resized framebuffer', lambda state: tuple(state['framebufferSize']) == NADIR_SIZE)
        wait_tiles(editor, key, lambda stream: not stream['pendingRequests'])
        capture(editor, work / 'district-nadir.png', NADIR_SIZE)
        visible = linear_capture(editor, work / 'district-nadir.exr', NADIR_SIZE)
        diagnostics = {}
        for mode, identifier in (('coverage', 15), ('occlusion', 17)):
            editor.command('capture-display', mode=mode)
            diagnostic = work / f'district-nadir-{mode}.png'
            assert capture(editor, diagnostic, NADIR_SIZE)['displayMode'] == identifier
            diagnostics[mode] = image_pixels(diagnostic)[..., 1] > 3 / 255
        nadir = editor.command('inspect-capture')
        assert not oit_has_drops(nadir), nadir['view']['oit']
        editor.command('capture-display', mode='lit')
        federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=False)
        hidden = linear_capture(editor, work / 'district-nadir-hidden.exr', NADIR_SIZE)
        nadir['view']['hiddenCamera'] = editor.command('inspect-capture')['view']['camera']
        assert nadir['view']['camera'] == nadir['view']['hiddenCamera']
        (work / 'district-nadir-view.json').write_text(json.dumps(nadir['view'], indent=2) + '\n', encoding='utf-8')
        mask = np.max(np.abs(visible - hidden), axis=-1) > 3 / 255
        assert np.mean(mask) > .3, 'District coverage is too sparse for this comparison'
        diagnostic_overlap = {}
        for mode, found in diagnostics.items():
            diagnostic_overlap[mode] = float(np.count_nonzero(found & mask) / np.count_nonzero(found | mask))
            assert diagnostic_overlap[mode] > .85, (mode, diagnostic_overlap[mode])
        Image.fromarray((mask * 255).astype(np.uint8)).save(work / 'district-nadir-visible-pixels.png')
        editor.command('capture-display', mode='coverage')
        hidden_diagnostic = work / 'district-nadir-hidden-coverage.png'
        capture(editor, hidden_diagnostic, NADIR_SIZE)
        assert image_pixels(hidden_diagnostic).max() < 3 / 255, 'Hidden scan was present in the coverage view'

        missing_manifest = relocated.with_name('missing-manifest.vsrfederation')
        broken = read(relocated)
        next(row for row in broken['site']['layers'] if row['key'] == key)['path'] = 'missing-scans.vsrtiles'
        missing_manifest.write_text(json.dumps(broken), encoding='utf-8')
        fallback = federation.wait_operation(editor, 'open', path=str(missing_manifest))
        assert_selection(fallback, sill['key'])
        assert 'camera' not in fallback['neuralCaptures'] and 'capture camera is unavailable' in fallback['diagnostic']

    report = {'build': reopened['build'], 'workspace': str(relocated), 'proposalGuid': PROPOSAL,
              'siteFrame': reopened['site']['frame'], 'camera': restored, 'section': original_cut,
              'planChangedPixels': int(np.count_nonzero(plan_diff.max(axis=-1) > 8 / 255)),
              'missingManifestDiagnostic': fallback['diagnostic'],
              'nadir': nadir['view'], 'nadirSize': list(NADIR_SIZE), 'nadirVisibilityAbove3Of255': float(np.mean(mask)),
              'nadirDiagnosticMaskIoU': diagnostic_overlap, 'nadirTransparencyBudgetExceeded': oit_has_drops(nadir)}
    (work / 'workspace-evidence.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(f'Verified relocated workspace, source-elevation plan, IFC section, and coverage in {work}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--workspace', type=Path, required=True, help='Belval streamed district IFC workspace with relative inputs')
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='belval-capture-workspace-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    run(probe.resolve(strict=True), work, args.workspace.resolve(strict=True), args.expected_revision)


if __name__ == '__main__':
    main()
