"""Replay a Belval district flight with streamed and unstreamed Gaussian splats."""

import argparse
import json
import math
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp
from time import perf_counter

import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation


# Keep the historical viewport and camera for direct density comparisons.
SIZE = (640, 360)
FOV = 44.
IDENTITY = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]


def build_probe(build, work):
    guard = federation.replace_once
    case = '        camera->setPosition({eye[0], eye[1], eye[2]});\n'
    federation.REQUEST = guard(federation.REQUEST, case,
                               '        if (auto* perspective = dynamic_cast<container::scene::PerspectiveCamera*>(camera))\n'
                               '          perspective->setNearFar(0.1f, 6000.0f);\n' + case)
    case = '      } else if (action != "snapshot") {\n'
    federation.REQUEST = guard(federation.REQUEST, case,
                               '      } else if (action != "snapshot" && action != "tile-performance") {\n')
    case = '    appendNeuralCaptureTelemetry(response);\n'
    federation.OBSERVATION = guard(federation.OBSERVATION, case, case + r'''    if (action == "tile-performance") {
      const auto metrics = captureTelemetry();
      const Json empty = Json::object();
      const auto shader = metrics.value("shaderReload", empty);
      const auto oit = metrics.value("oit", empty);
      const auto* projection = glm::value_ptr(buffers_.cameraData.unjitteredViewProj);
      response["perf"] = {{"deviceLocalBytes", shader.value("vmaDeviceLocalBytes", uint64_t{})},
                         {"oitNodeBytes", oit.value("nodeBufferBytes", uint64_t{}) * svc_.swapChainManager.imageCount()},
                         {"oitOverflowed", oit.value("overflowed", false)},
                         {"frameHistory", metrics.value("frameHistory", Json::array())},
                         {"viewProjection", std::vector(projection, projection + 16)}};
    }
''')
    return federation.build_probe(build, work)


def settings(work, technique):
    environment, flags = federation.editor_settings(work)
    for arg, value in (('--width', SIZE[0]), ('--height', SIZE[1]), ('--render-technique', technique)):
        flags[flags.index(arg) + 1] = str(value)
    return environment, [*flags, '--model', '', '--camera-fov', str(FOV), '--exposure', '.92',
                         '--tone-map', 'neutral', '--environment-intensity', '.76',
                         '--directional-intensity', '1.4', '--background-color', '.46', '.54', '.64']


def stage_fixtures(source, work):
    fixtures = work / 'fixtures'
    shutil.copytree(source, fixtures)
    report = json.loads((fixtures / 'belval-tile-verification.json').read_bytes())
    files = {'streamed': ('belval-district.vsrtiles', 'gaussianTiles'),
             'static': (report['reference']['path'], 'gaussianSplats'),
             **{name: (fault['manifest'], 'gaussianTiles') for name, fault in report['faults'].items()}}
    bindings = {}
    for key, (filename, kind) in files.items():
        source_asset = fixtures / filename
        metadata = {'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': f'act-belval-{key}',
                    'name': f'ACT Belval {key}', 'representation': kind, 'sourceAxes': 'yUp', 'sourceUnits': 'metres',
                    'sourceOrigin': [0, 0, 0], 'source': {'path': filename, 'fingerprint': federation.fingerprint(source_asset)},
                    'horizontalReference': report['horizontalReference'], 'verticalReference': report['verticalReference'],
                    'axisOrder': 'eastingNorthingHeight', 'metresPerSurveyUnit': 1,
                    'surveyTransform': {'origin': report['siteOriginEastNorthHeight'], 'surveyFromRebasedSource': IDENTITY},
                    'controls': [], 'dependencies': [], 'cameras': [], 'provenance': report['provenance']}
        binding = fixtures / f'{key}-registration.json'
        binding.write_text(json.dumps(metadata, indent=2) + '\n', encoding='utf-8')
        bindings[key] = (metadata['key'], binding)
    return bindings, report, np.asarray(json.loads((fixtures / 'belval-seam-witnesses.json').read_bytes()))


def aim(editor, eye, target):
    x, y, z = (end - start for start, end in zip(eye, target, strict=True))
    yaw = math.degrees(math.atan2(-z, x))
    pitch = math.degrees(math.atan2(y, math.hypot(x, z)))
    return editor.command('aim', eye=list(eye), yaw=yaw, pitch=pitch)


def plan_flight(suggested, steps):
    overview = np.asarray(suggested['overviewEyeAndAim'])
    inspection = np.asarray(suggested['inspectionEyeAndAim'])
    # Increase sampling density near the BIM target where projected errors
    # and frame-to-frame changes become larger for the same displacement.
    weights = 1. - np.linspace(1., 0., steps + 1) ** 2
    inbound = [((1. - weight) * overview + weight * inspection).tolist() for weight in weights]
    return inbound + inbound[-2::-1]


def stream(state, key):
    return federation.neural_layer(state, key).get('stream', {})


def check_residency(stats):
    assert 0 < stats['drawTileSplats'] <= stats['residentSplats'], stats
    assert 0 < stats['peakAccountedGpuBytes'] <= stats['gpuBudgetBytes'], stats
    assert stats['workspacePeakAccountedGpuBytes'] <= stats['workspaceGpuBudgetBytes'], stats
    assert stats['residentGpuBytes'] + stats['pendingGpuBytes'] + stats['retiringGpuBytes'] <= stats['gpuBudgetBytes']
    assert stats['failedTiles'] == 0, stats


def coverage(editor, key, predicate=lambda stats: True):
    def ready(state):
        stats = stream(state, key)
        return stats.get('drawTiles') and predicate(stats)
    return stream(editor.state(f'useful district coverage for {key}', ready), key)


def remove_layer(editor, key):
    federation.wait_operation(editor, 'remove-site-layer', sourceKey=key)


def capture(editor, path):
    editor.command('screenshot', path=str(path))
    federation.wait_for_png(editor, path)
    with Image.open(path) as image:
        assert image.size == SIZE, (path, image.size)
        image.verify()


def frame_profile(frames):
    valid = [ms for ms in frames.values() if ms is not None and math.isfinite(ms) and ms > 0.]
    assert valid, 'No native GPU graphics timing samples were recorded'
    return {'samples': len(valid), **{f'p{percentile}Ms': float(np.percentile(valid, percentile))
                                     for percentile in (50, 95, 99)}}


def sample_flight(editor, route, target, key=None):
    target.mkdir()
    graphics, device_peak, oit_peak, poses = {}, 0, 0, []
    for number, (eye, location) in enumerate(route):
        aim(editor, eye, location)
        if key is not None and number == len(route) // 2:
            coverage(editor, key, lambda stats: not stats['pendingRequests'] and
                     any(tile.startswith('l3-') for tile in stats['drawTiles']))
        sampled = editor.command('tile-performance')
        perf = sampled['perf']
        device_peak = max(device_peak, perf['deviceLocalBytes'])
        oit_peak = max(oit_peak, perf['oitNodeBytes'])
        assert 0 < perf['oitNodeBytes'] <= perf['deviceLocalBytes'] and not perf['oitOverflowed'], (number, perf)
        for entry in perf['frameHistory']:
            if entry['gpuFrameIndex'] is not None:
                graphics[entry['gpuFrameIndex']] = entry['gpuGraphicsMs']
        picture = target / f'{number:03d}.png'
        capture(editor, picture)
        if key is not None:
            assert stream(sampled, key)['drawTiles'], (number, sampled['neuralCaptures'])
            check_residency(stream(sampled, key))
        poses.append({'image': picture.name, 'camera': [eye, location], 'viewProjection': perf['viewProjection'],
                      'oitOverflowed': perf['oitOverflowed'], 'oitNodeBytes': perf['oitNodeBytes'],
                      **({'stream': stream(sampled, key)} if key is not None else {})})
    return {'poses': poses, 'frameGpuGraphics': frame_profile(graphics), 'deviceLocalBytesSampledMax': device_peak,
            'oitNodeBytesSampledMax': oit_peak}


def image_pixels(path):
    with Image.open(path) as image:
        return np.asarray(image.convert('RGB'), dtype=np.float32) / 255.


def visible_pixel_witness(editor, key, work):
    visible, hidden = (work / f'district-{label}.png' for label in ('visible', 'hidden'))
    capture(editor, visible)
    federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=False)
    capture(editor, hidden)
    difference = np.abs(image_pixels(visible) - image_pixels(hidden))
    changed = float(np.mean(np.max(difference, axis=-1) > 3. / 255.))
    assert changed > .025, (key, changed, visible, hidden)
    federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=True)
    coverage(editor, key)
    return {'changedPixelFractionAbove3Of255': changed, 'meanAbsError': float(difference.mean()),
            'visibleImage': visible.name, 'hiddenImage': hidden.name}


def seam_errors(difference, view_projection, witness):
    height, width = difference.shape[:2]
    homogeneous = np.concatenate((witness, np.ones((*witness.shape[:-1], 1))), axis=-1)
    projection = np.asarray(view_projection).reshape(4, 4, order='F')
    clip = homogeneous @ projection.T
    depth = clip[..., 3]
    ndc = clip[..., :3] / np.where(depth[..., None] > 0, depth[..., None], 1)
    pixels = (ndc[..., :2] * np.array([.5, -.5]) + .5) * np.array([width, height])
    visible = ((depth > 0).all(axis=1) & ((ndc[..., 2] >= 0) & (ndc[..., 2] <= 1)).all(axis=1) &
               ((pixels >= 1) & (pixels < np.array([width, height]) - 1)).all(axis=(1, 2)))
    # A distant viewpoint may project seam and neighboring controls to the
    # same pixel. Such points provide no independent interface measurement.
    separated = (np.linalg.norm(pixels[:, 1:] - pixels[:, :1], axis=-1) >= 1.5).all(axis=1)
    selected = pixels[visible & separated].astype(int)
    if not len(selected):
        return {'witnesses': 0, 'seamMeanAbsError': None, 'neighborMeanAbsError': None}
    sample = difference[selected[..., 1], selected[..., 0]]
    return {'witnesses': len(sample), 'seamMeanAbsError': float(sample[:, 0].mean()),
            'neighborMeanAbsError': float(sample[:, 1:].mean())}


def compare_images(work, streamed, static, witness):
    rows = []
    last_residual, last_frontier = None, None
    for frame, reference in zip(streamed['poses'], static['poses'], strict=True):
        assert frame['camera'] == reference['camera']
        np.testing.assert_allclose(frame['viewProjection'], reference['viewProjection'], atol=1e-5, rtol=1e-5)
        rendered = image_pixels(work / 'streamed' / frame['image'])
        complete = image_pixels(work / 'static' / reference['image'])
        residual = rendered - complete
        difference = np.abs(residual)
        stats = frame['stream']
        frontier = stats.get('drawTileIndices', stats['drawTiles'])
        rows.append({'image': frame['image'], 'meanAbsError': float(difference.mean()),
                     'p95AbsError': float(np.percentile(difference, 95)),
                     **seam_errors(difference, frame['viewProjection'], witness),
                     'frontierChanged': last_frontier is not None and last_frontier != frontier,
                     # Difference of residuals cancels reference scene motion.
                     'temporalResidualMeanAbsError': float(np.abs(residual - last_residual).mean())
                     if last_residual is not None else None})
        last_residual, last_frontier = residual, frontier
    return rows


def exercise(probe, work, district, fixture, technique, revision, steps):
    bindings, sources, witness = stage_fixtures(fixture, work)
    opts = settings(work, technique)
    route = plan_flight(sources['suggestedFlight'], steps)
    result = {'source': sources, 'technique': technique, 'viewport': SIZE}
    with federation.running_editor(probe, work / 'editor', opts, revision) as editor:
        ready = federation.wait_operation(editor, 'open', path=str(district))
        assert ready['site']['frame']['horizontalReference'] == sources['horizontalReference'], ready['site']
        assert ready['site']['frame']['originMetres'] == sources['siteOriginEastNorthHeight'], ready['site']
        object_count = len(ready['objects'])
        assert object_count > 800, 'Expected the authored Belval district context'
        for terrain in sorted({row['key'] for row in ready['terrainObjects'] if row['visible']}):
            federation.wait_operation(editor, 'terrain-visibility', sourceKey=terrain, visible=False)
        aim(editor, *route[0])
        key, registration = bindings['streamed']
        start = perf_counter()
        federation.wait_operation(editor, 'register-neural-capture', path=str(registration))
        initial = coverage(editor, key)
        result['firstCoverage'] = {'nativeMs': initial['firstCoverageMs'],
                                   'hostElapsedMs': (perf_counter() - start) * 1000., 'stream': initial}
        result['visiblePixelWitness'] = visible_pixel_witness(editor, key, work)
        evictions_before_flight = coverage(editor, key)['evictedTiles']
        result['streamedFlight'] = sample_flight(editor, route, work / 'streamed', key)
        finish = coverage(editor, key, lambda stats: stats['evictedTiles'] > evictions_before_flight and
                                                       not stats['pendingRequests'])
        assert finish['publishedTiles'] > 1 and finish['missingTiles'] == finish['corruptTiles'] == 0, finish
        check_residency(finish)
        if sources.get('interpolatedElevations'):
            peak = max(row['stream']['drawTileSplats'] for row in result['streamedFlight']['poses'])
            assert peak > 970755, f'Dense flight never drew more than the original reference ({peak} splats)'
            result['peakDrawTileSplats'] = peak
        result['settledStream'] = finish
        (work / 'streamed-flight-only.json').write_text(json.dumps(result, indent=2, allow_nan=False) + '\n', encoding='utf-8')
        save = work / 'belval-streamed.vsrfederation'
        federation.wait_operation(editor, 'save', path=str(save))
        reopened = federation.wait_operation(editor, 'open', path=str(save))
        assert len(reopened['objects']) == object_count, reopened['sources']
        coverage(editor, key)
        remove_layer(editor, key)

        static_key, static_registration = bindings['static']
        static = federation.wait_operation(editor, 'register-neural-capture', path=str(static_registration))
        assert federation.neural_layer(static, static_key)['splatCount'] == sources['reference']['samples'], static['neuralCaptures']
        result['staticFlight'] = sample_flight(editor, route, work / 'static')
        remove_layer(editor, static_key)

        result['faultFallback'] = {}
        # A downward view of the known center seam intersects both faulty
        # leaves at a distance where they are requested by the same budget.
        aim(editor, (15., 88., 35.), (0., 8.5, -67.5))
        for fault, counter in (('missing', 'missingTiles'), ('corrupt', 'corruptTiles')):
            fault_key, fault_registration = bindings[fault]
            federation.wait_operation(editor, 'register-neural-capture', path=str(fault_registration))
            fallback = coverage(editor, fault_key, lambda stats: stats[counter] == 1 and not stats['pendingRequests'])
            check_residency(fallback)
            result['faultFallback'][fault] = fallback
            capture(editor, work / f'{fault}-fallback.png')
            remove_layer(editor, fault_key)
    result['imageComparison'] = compare_images(work, result['streamedFlight'], result['staticFlight'], witness)
    assert any(frame['witnesses'] for frame in result['imageComparison']), result['imageComparison']
    result['source']['manifestBytes'] = (fixture / 'belval-district.vsrtiles').stat().st_size
    (work / 'gaussian-tile-flight.json').write_text(json.dumps(result, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(json.dumps({key: result[key] for key in ('firstCoverage', 'settledStream', 'faultFallback')}, indent=2), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--fixture', type=Path, required=True, help='district tiles, static SPZ and fixture receipts')
    parser.add_argument('--workspace', type=Path, required=True, help='relocatable ACT Belval district IFC workspace')
    parser.add_argument('--expected-revision')
    parser.add_argument('--technique', choices=('forward-raster', 'deferred-raster'), default='deferred-raster')
    parser.add_argument('--flight-steps', type=int, default=8, help='number of intervals in each direction')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows Vulkan')
    if not 2 <= args.flight_steps <= 32:
        parser.error('--flight-steps must be between 2 and 32')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='belval-gaussian-flight-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    exercise(probe.resolve(strict=True), work, args.workspace.resolve(strict=True), args.fixture.resolve(strict=True),
             args.technique, args.expected_revision, args.flight_steps)


if __name__ == '__main__':
    main()
