"""Replay a registered relightable scan and its BIM proposal on Windows Vulkan.

Each case describes a registered PLY pair, a PBR reference mesh, IFC sources,
two solar conditions and a camera route. The issue's research comparison uses
the receipt's scene-linear EXRs, actual light values and camera projections.
"""

import argparse
import json
import math
import os
from pathlib import Path
import re
from tempfile import mkdtemp
from time import perf_counter

import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation
from bim_nerf_windows_runtime_regression import read_exr, screenshot


FORMAT = 'VulkanSceneRendererRelightingReplay'
MODES = ('relightable', 'baked', 'reference')
LUMA = [.2126, .7152, .0722]


def identifier(name):
    if not isinstance(name, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9_-]*', name):
        raise ValueError(f'Invalid replay identifier {name!r}')
    return name


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def read_case(path):
    path = path.resolve(strict=True)
    case = json.loads(path.read_bytes())
    if case['format'] != FORMAT or case['version'] != 1:
        raise ValueError(f'Invalid replay format or version in {path}')
    identifier(case.get('id', path.parent.name))
    for group in (case['lighting'], case['camera']['poses']):
        names = {identifier(value['name']) for value in group}
        if len(group) < 2 or len(names) != len(group):
            raise ValueError(f'A replay needs at least two unique lights and camera poses in {path}')
    location = case['siteLocation']
    if not (-90 <= location['latitudeDegrees'] <= 90 and -180 <= location['longitudeDegrees'] <= 180):
        raise ValueError(f'Invalid geolocated sun station in {path}')
    camera, export = case['camera'], case['export']
    width, height = camera['size']
    camera.setdefault('nearMetres', .1)
    camera.setdefault('farMetres', 6000.)
    if not (0 < camera['verticalFovDegrees'] < 180 and width >= 32 and height >= 32):
        raise ValueError(f'Invalid viewport or vertical field of view in {path}')
    if not (0 < camera['nearMetres'] < camera['farMetres'] < math.inf):
        raise ValueError(f'Invalid camera clips in {path}')
    if (export['width'] < width or export['height'] < height or
            width * export['height'] != height * export['width']):
        raise ValueError(f'The export size must match the preview aspect in {path}')
    for pose in camera['poses']:
        eye, target = np.asarray(pose['eye'], float), np.asarray(pose['target'], float)
        if (eye.shape != (3,) or target.shape != (3,) or not np.isfinite([eye, target]).all() or
                np.linalg.norm(eye - target) < .001):
            raise ValueError(f'Invalid camera pose {pose["name"]} in {path}')
    assets = case['assets']
    for name in ('referenceMesh', 'relightableCapture', 'bakedCapture'):
        assets[name] = (path.parent / assets[name]).resolve(strict=True)
    assets['proposal'] = [(path.parent / file).resolve(strict=True) for file in assets['proposal']]
    if not assets['proposal']:
        raise ValueError(f'Replay requires an editable BIM proposal in {path}')
    for reference in case.get('references', []):
        reference['image'] = (path.parent / reference['image']).resolve(strict=True)
    return case


def build_probe(build, work):
    request, observation = federation.REQUEST, federation.OBSERVATION
    compile_copy = federation.compile_copy
    replace = federation.replace_once
    federation.REQUEST = replace(request, '        camera->setPosition({eye[0], eye[1], eye[2]});\n',
                                 '        if (auto* perspective = dynamic_cast<container::scene::PerspectiveCamera*>(camera))\n'
                                 '          perspective->setNearFar(data.value("nearMetres", 0.1f),\n'
                                 '                                  data.value("farMetres", 6000.0f));\n'
                                 '        camera->setPosition({eye[0], eye[1], eye[2]});\n')
    for axis, dimension in (('x', 'width'), ('y', 'height')):
        before = f'        const double {axis} = extent.{dimension} * 0.5;\n'
        after = f'        const double {axis} = data.value("{axis}", extent.{dimension} * 0.5);\n'
        federation.REQUEST = replace(federation.REQUEST, before, after)
    federation.REQUEST = replace(federation.REQUEST, '      } else if (action != "snapshot") {\n', r'''      } else if (action == "clear-relighting-pick") {
        clearSelectedMeshNode();
      } else if (action != "snapshot" && action != "relighting-telemetry") {
''')
    marker = '    appendNeuralCaptureTelemetry(response);\n'
    federation.OBSERVATION = replace(observation, marker, marker + r'''    if (action == "relighting-telemetry") {
      const auto capture = captureTelemetry();
      const Json empty = Json::object();
      const auto allocation = capture.value("shaderReload", empty);
      response["relighting"] = {{"gpu", capture.value("gpu", "unknown")},
          {"technique", capture.value("technique", "unknown")},
          {"camera", capture.value("camera", empty)}, {"lighting", capture.value("lighting", empty)},
          {"environment", capture.value("environment", empty)},
          {"exposure", capture.value("exposure", empty)},
          {"oit", capture.value("oit", empty)},
          {"referencePath", capture.value("referencePath", empty)},
          {"deviceLocalBytes", allocation.value("vmaDeviceLocalBytes", uint64_t{})},
          {"frameHistory", capture.value("frameHistory", Json::array())}};
      auto& relighting = response["relighting"];
      if (subs_.lightingManager)
        relighting["directionalShadowEnabled"] = subs_.lightingManager->lightingData().shadowEnabled != 0u;
      if (subs_.shadowManager) {
        relighting["shadowCascades"] = Json::array();
        for (const auto& cascade : subs_.shadowManager->shadowData().cascades)
          relighting["shadowCascades"].push_back({{"splitDepthMetres", cascade.splitDepth},
              {"texelSizeMetres", cascade.texelSize}, {"worldRadiusMetres", cascade.worldRadius}});
      }
      if (subs_.cameraController) {
        if (const auto* camera = dynamic_cast<const container::scene::PerspectiveCamera*>(subs_.cameraController->camera()))
          relighting["camera"]["clipMetres"] = {camera->nearPlane(), camera->farPlane()};
      }
      relighting["shadowPasses"] = Json::array();
      for (const auto& pass : capture.value("passes", Json::array()))
        if (pass.value("name", std::string{}).starts_with("ShadowCascade"))
          relighting["shadowPasses"].push_back(pass);
    }
''')
    def compile_with_shadows(ninja, build, work, unit, code, target):
        headers = '#include "Container/renderer/lighting/LightingManager.h"\n'
        headers += '#include "Container/renderer/shadow/ShadowManager.h"\n'
        return compile_copy(ninja, build, work, unit, headers + code, target)

    federation.compile_copy = compile_with_shadows
    try:
        return federation.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation
        federation.compile_copy = compile_copy


def renderer_settings(work, case, light, mode, size, samples, shared_hdr=None, sun=None, raster='deferred-raster'):
    environment, flags = federation.editor_settings(work)
    settings = case['export']
    location = case['siteLocation']
    technique = 'path-tracing' if mode == 'reference' else raster
    for argument, value in (('--width', size[0]), ('--height', size[1]), ('--render-technique', technique),
                            ('--sky', 'atmosphere')):
        flags[flags.index(argument) + 1] = str(value)
    flags.extend(['--model', str(case['assets']['referenceMesh']) if mode == 'reference' else '',
                  '--import-scale', '1', '--camera-fov', str(case['camera']['verticalFovDegrees']),
                  '--display-mode', 'lit', '--exposure', str(light['exposure']), '--tone-map', settings['toneMap'],
                  '--environment-intensity', str(light['environmentIntensity']),
                  '--screen-reflections', 'off', '--ray-shadows', 'raster'])
    if shared_hdr is None:
        clock = light['localTime']
        if re.fullmatch(r'\d\d:\d\d:00', clock):
            clock = clock[:5]
        if not re.fullmatch(r'\d\d:\d\d', clock):
            raise ValueError(f'The native solar clock expects a whole minute, received {clock}')
        flags.extend(['--sky-location', str(location['latitudeDegrees']), str(location['longitudeDegrees']),
                      '--sky-date', light['localDate'], '--sky-time', clock,
                      '--sky-utc-offset', str(light['utcOffsetMinutes']), '--sky-solar', str(light['solarIrradiance'])])
    else:
        index = flags.index('--sky')
        flags[index:index+2] = ['--environment', str(shared_hdr)]
        flags.extend(['--directional-direction', *map(str, sun['directionalDirection']),
                      '--directional-color', *map(str, sun['directionalColor']),
                      '--directional-intensity', str(sun['directionalIntensity'])])
    if mode == 'reference':
        flags.remove('--no-ray-query')
        flags.extend(['--path-spp', str(settings['samplesPerFrame']), '--path-samples', str(samples),
                      '--path-bounces', str(settings['bounces']), '--path-seed', str(settings['seed']),
                      '--path-oidn', 'off', '--ddgi-surface-memory-mb', '512'])
    return environment, flags


def aim(editor, pose, clip):
    x, y, z = np.asarray(pose['target'], float) - pose['eye']
    yaw = math.degrees(math.atan2(-z, x))
    pitch = math.degrees(math.atan2(y, math.hypot(x, z)))
    return editor.command('aim', eye=pose['eye'], yaw=yaw, pitch=pitch, nearMetres=clip[0], farMetres=clip[1])


def project(point, telemetry, size):
    matrix = np.asarray(telemetry['camera']['unjitteredViewProjColumns'], float).T
    clip = matrix @ [*point, 1.]
    if not np.isfinite(clip).all() or clip[3] <= 0.:
        raise ValueError(f'Invalid or behind-camera witness {point}')
    return (clip[:2] / clip[3] * [1, -1] + 1.) * np.asarray(size) * .5


def telemetry(editor, mode, samples, hdr):
    def settled():
        data = editor.command('relighting-telemetry')['relighting']
        environment = data['environment']
        if not environment or environment['loading'] or environment['generating']:
            return None
        if hdr is None:
            return data if environment['skyMode'] == 3 and data['lighting']['directionalIntensity'] > 0 else None
        if not environment['hdrPath'] or Path(environment['hdrPath']).resolve() != hdr:
            return None
        if mode != 'reference':
            return data
        path = data['referencePath']
        if not path or data['technique'] != 'path-tracing':
            raise RuntimeError(f'Reference ray queries unavailable: {data}')
        return data if path['attemptedSamples'] == samples and path['backend'] == 'inline-ray-query' else None

    return editor.wait('lighting, projection, and accumulation', settled, timeout=180)


def load_scene(editor, case, mode):
    state = federation.wait_operation(editor, 'set-site-frame', **case['siteFrame'])
    for proposal in case['assets']['proposal']:
        state = federation.wait_operation(editor, 'add', path=str(proposal), name=proposal.stem)
    assert state['objects'], state
    if mode != 'reference':
        path = case['assets'][mode + 'Capture']
        key = json.loads(path.read_bytes())['key']
        state = federation.wait_operation(editor, 'register-neural-capture', path=str(path))
        capture = federation.neural_layer(state, key)
        assert capture['renderable'] and capture['relightable'] == (mode == 'relightable'), capture
    return state


def save_workspace(editor, path):
    if path.exists():
        raise FileExistsError(f'Choose a new workspace folder or retain the existing {path}')
    federation.wait_operation(editor, 'save', path=str(path))
    saved = json.loads(path.read_bytes())
    references = [row['path'] for row in saved['sources'] + saved['site']['layers'] if row['path']]
    assert len(references) >= 2 and all(not Path(reference).is_absolute() and
                                        (path.parent / reference).is_file() for reference in references), saved
    return {'path': str(path), 'references': references, 'fingerprint': federation.fingerprint(path)}


def save_png(editor, path, size):
    editor.command('screenshot', path=str(path))
    federation.wait_for_png(editor, path)
    with Image.open(path) as image:
        assert image.size == tuple(size), (path, image.size)
        image.verify()


def compare_source_photos(editor, work, case, size, state):
    references = case.get('references', [])
    if not references:
        return []
    for source in state['sources']:
        federation.wait_operation(editor, 'visibility', sourceKey=source['key'], visible=False)
    poses = {pose['name']: pose for pose in case['camera']['poses']}
    results = []
    for reference in references:
        pose = poses[reference['pose']]
        aim(editor, pose, (case['camera']['nearMetres'], case['camera']['farMetres']))
        picture = work / (pose['name'] + '-source-lighting.png')
        save_png(editor, picture, size)
        with Image.open(reference['image']) as expected, Image.open(picture) as actual:
            assert expected.size == actual.size, (reference['image'], expected.size, actual.size)
            a = np.asarray(expected.convert('RGB'), np.float32) / 255.
            b = np.asarray(actual.convert('RGB'), np.float32) / 255.
        results.append({'pose': pose['name'], 'png': str(picture), 'photo': str(reference['image']),
                        'displaySrgbRmse': linear_error(a, b)['rmse'],
                        'scope': 'Baked source colors only, comparison in display code values with approximate camera roll.'})
    return results


def inspect_proposal(editor, case, pose, data, size):
    witness = case.get('validation', {}).get('pick')
    if not witness or witness['pose'] != pose['name']:
        return None
    pixel = project(witness['position'], data, size)
    state = editor.command('pick', x=float(pixel[0]), y=float(pixel[1]))
    assert state['selected'] and state['selected']['guid'] == witness['guid'], state['selected']
    federation.point(state['pickedProjectMetres'], witness['position'], tolerance=witness.get('tolerance', .08))
    editor.command('clear-relighting-pick')
    return {'guid': state['selected']['guid'], 'position': state['pickedProjectMetres']}


def sample_witnesses(image, case, pose, data, size):
    values = {}
    for witness in case.get('validation', {}).get('witnesses', []):
        if witness['pose'] != pose['name']:
            continue
        x, y = np.floor(project(witness['position'], data, size)).astype(int)
        radius = witness.get('radiusPixels', 2)
        if not (radius <= x < size[0] - radius and radius <= y < size[1] - radius):
            raise ValueError(f'Off-screen witness {witness["name"]} in {pose["name"]}')
        patch = image[y-radius:y+radius+1, x-radius:x+radius+1]
        values[identifier(witness['name'])] = {'pixel': [int(x), int(y)], 'position': witness['position'],
                                            'linearRgb': patch.mean((0, 1)).tolist(),
                                            'linearLuminance': float((patch @ LUMA).mean())}
    return values


def sample_run(probe, work, case, light, mode, revision, hdr, sun, raster, export=False, photo_control=False,
               workspace=None, require_clean=False):
    work.mkdir(parents=True)
    settings = case['export']
    size = tuple(case['camera']['size'])
    if export:
        size = (settings['width'], settings['height'])
        if mode == 'relightable':
            size = tuple(settings.get('rasterSize', size))
    samples = case['export']['samples'] if export else case['export'].get('previewSamples', 16)
    poses = case['camera']['poses']
    if export:
        inspection_pose = case.get('validation', {}).get('pick', {}).get('pose', poses[0]['name'])
        export_pose = case['export'].get('pose', inspection_pose)
        poses = [pose for pose in poses if pose['name'] == export_pose]
        if not poses:
            raise ValueError(f'Unknown still pose {export_pose}')
    options = renderer_settings(work, case, light, mode, size, samples, hdr, sun, raster)
    settings = {'mode': mode, 'light': light['name'], 'size': size, 'export': export,
                'technique': options[1][options[1].index('--render-technique') + 1], 'arguments': options[1]}
    receipt = {**settings, 'frames': []}
    gpu_times = {}
    with federation.running_editor(probe, work / 'editor', options, revision) as editor:
        opened = load_scene(editor, case, mode)
        receipt['build'] = opened['build']
        receipt['openedIfcOccurrences'] = len(opened['objects'])
        for pose in poses:
            start = perf_counter()
            clip = (case['camera']['nearMetres'], case['camera']['farMetres'])
            aim(editor, pose, clip)
            state = telemetry(editor, mode, samples, hdr)
            ready_seconds = perf_counter() - start
            np.testing.assert_allclose(state['camera']['position'], pose['eye'], atol=.001, rtol=0)
            np.testing.assert_allclose(state['camera']['clipMetres'], clip, atol=1e-4, rtol=0)
            exr = work / (pose['name'] + '.exr')
            png = exr.with_suffix('.png')
            image = screenshot(editor, exr, size)
            assert float(image.max()) > 1e-4, exr
            save_png(editor, png, size)
            state = telemetry(editor, mode, samples, hdr)
            reference = state.pop('referencePath')
            if mode == 'reference':
                assert reference['unsupportedSamples'] == reference['rejectedSamples'] == 0, reference
            for key, value in sun.items():
                np.testing.assert_allclose(state['lighting'][key], value, atol=2e-6, rtol=2e-6)
            assert state['exposure']['mode'] == 'manual'
            assert math.isclose(state['exposure']['resolvedExposure'], light['exposure'], abs_tol=1e-5)
            for entry in state.pop('frameHistory'):
                time = entry['gpuGraphicsMs']
                if entry['gpuFrameIndex'] is not None and time is not None and math.isfinite(time) and time > 0:
                    gpu_times[entry['gpuFrameIndex']] = time
            pick = inspect_proposal(editor, case, pose, state, size) if not export else None
            receipt['frames'].append({'pose': pose, 'exr': str(exr), 'png': str(png), **state,
                                      **({'referencePath': reference} if reference else {}),
                                      'poseReadySeconds': ready_seconds,
                                      'pickedProposal': pick, 'witnesses': sample_witnesses(image, case, pose, state, size)})
        assert gpu_times, f'No valid GPU graphics timings in {work}'
        receipt['frameGpuGraphics'] = {'samples': len(gpu_times),
                                      'scope': 'Retired frames sampled during the editor replay, including settling and idle frames.', **{
            f'p{p}Ms': float(np.percentile(list(gpu_times.values()), p)) for p in (50, 95, 99)}}
        receipt['deviceLocalBytesSampledMax'] = max(frame['deviceLocalBytes'] for frame in receipt['frames'])
        assert receipt['deviceLocalBytesSampledMax'] > 0
        if photo_control:
            receipt['sourceLightPhotoComparisons'] = compare_source_photos(editor, work, case, size, opened)
        if workspace is not None:
            receipt['savedWorkspace'] = save_workspace(editor, workspace)
    log = (work / 'editor' / 'editor.log').read_text(encoding='utf-8', errors='replace')
    receipt['oitBudgetWarning'] = 'OIT storage reached the' in log
    receipt['transparentFragmentsDropped'] = receipt['oitBudgetWarning'] or any(
        frame.get('oit', {}).get('overflowed', False) for frame in receipt['frames'])
    write_json(work / 'receipt.json', receipt)
    if export and mode == 'relightable' and require_clean and receipt['transparentFragmentsDropped']:
        raise RuntimeError(f'The raster still exceeded the OIT budget. See {work / "receipt.json"}')
    print(f'{case["name"]}: {mode}, {light["name"]}, {size[0]}×{size[1]} passed', flush=True)
    return receipt


def toggle_proposal(editor, sources, visible):
    for source in sources:
        federation.wait_operation(editor, 'visibility', sourceKey=source['key'], visible=visible)


def contact_probe(probe, work, case, light, revision, hdr, sun, raster, tight_far, wide_far):
    work.mkdir(parents=True)
    size = tuple(case['camera']['size'])
    near, far = case['camera']['nearMetres'], wide_far or case['camera']['farMetres']
    pick = case['validation']['pick']
    pose = next(row for row in case['camera']['poses'] if row['name'] == pick['pose'])
    witnesses = case['validation']['expectedDirectShadow'][light['name']]
    options = renderer_settings(work, case, light, 'relightable', size, 1, hdr, sun, raster)
    results = {}
    with federation.running_editor(probe, work / 'editor', options, revision) as editor:
        opened = load_scene(editor, case, 'relightable')
        for label, clip in (('wide', (near, far)), ('tight', (near, tight_far))):
            samples = {}
            for enabled in (True, False):
                toggle_proposal(editor, opened['sources'], enabled)
                aim(editor, pose, clip)
                label_state = telemetry(editor, 'relightable', 1, hdr)
                keys = ('camera', 'lighting', 'directionalShadowEnabled', 'shadowCascades', 'shadowPasses')
                mini = {key: label_state[key] for key in keys}
                np.testing.assert_allclose(mini['camera']['clipMetres'], clip, atol=1e-4, rtol=0)
                if enabled:
                    assert mini['directionalShadowEnabled'] and any(row['active'] for row in mini['shadowPasses']), mini
                suffix = 'caster' if enabled else 'without-caster'
                raw = work / f'{label}-{suffix}.exr'
                image = screenshot(editor, raw, size)
                save_png(editor, raw.with_suffix('.png'), size)
                samples[suffix] = {'telemetry': mini, 'exr': str(raw),
                                   'witnesses': sample_witnesses(image, case, pose, label_state, size)}
            with_caster, without_caster = [samples[k]['witnesses'] for k in ('caster', 'without-caster')]
            responses = {}
            for name in witnesses:
                occluded, visible = with_caster[name]['linearLuminance'], without_caster[name]['linearLuminance']
                if visible <= 1e-8:
                    raise ValueError(f'No visible ground radiance at contact witness {name}')
                ratio = occluded / visible
                responses[name] = {'withCaster': occluded, 'withoutCaster': visible,
                                   'ratio': ratio, 'darkeningFraction': 1. - ratio}
            results[label] = {'clipMetres': clip, 'samples': samples, 'expectedWitnessRatios': responses}
    receipt = {'case': case['name'], 'light': light['name'], 'technique': raster, 'build': opened['build'],
               'pose': pose, 'expectedProposalShadow': witnesses, 'clipExperiments': results}
    write_json(work / 'contact-receipt.json', receipt)
    condensed = {label: row['expectedWitnessRatios'] for label, row in results.items()}
    print(f'{case["name"]}: {light["name"]} measured contact shadow {condensed}', flush=True)
    required = case['validation'].get('minDirectShadowFraction')
    if required is not None:
        assert all(row['darkeningFraction'] >= required for row in condensed['tight'].values()), condensed
    return receipt


def write_environment(path):
    # Disk-free, azimuth-independent linear-sRGB dome for the A/B comparison.
    # The upper hemisphere supplies diffuse and glossy IBL. The separately
    # calibrated sun supplies the beam and rotates with time of day.
    os.environ.setdefault('OPENCV_IO_ENABLE_OPENEXR', '1')
    import cv2

    height, width = 128, 256
    up = np.cos(np.pi * (np.arange(height) + .5) / height)
    dome = np.maximum(up, 0.)**4
    rgb = np.where(up[:, None] >= 0., [.13, .17, .24], [.045, .040, .035])
    rgb += dome[:, None] * [.50, .58, .72]
    bgr = np.broadcast_to(rgb[:, None, ::-1], (height, width, 3)).copy().astype(np.float32)
    success, encoded = cv2.imencode('.hdr', bgr)
    if not success:
        raise RuntimeError('Could not encode the shared Radiance HDR dome')
    path.write_bytes(encoded.tobytes())
    return {'path': str(path), 'fingerprint': federation.fingerprint(path), 'colorSpace': 'linear-sRGB',
            'license': 'CC0-1.0', 'sampling': 'latitude-longitude, 256 x 128, no solar disk'}


def solar_receipt(probe, work, case, revision, cached):
    inputs = {'station': case['siteLocation'], 'siteFrame': case['siteFrame'], 'lighting': case['lighting']}
    if cached and cached.is_file():
        source = json.loads(cached.read_bytes())
        if source['inputs'] != inputs:
            raise ValueError(f'Cached native solar inputs differ from the case: {cached}')
        return source

    result = {'inputs': inputs, 'conditions': {}}
    for light in case['lighting']:
        folder = work / light['name']
        folder.mkdir(parents=True)
        options = renderer_settings(folder, case, light, 'solar-calibration', (160, 96), 1)
        with federation.running_editor(probe, folder / 'editor', options, revision) as editor:
            state = telemetry(editor, 'solar-calibration', 1, None)
            light_data = {key: state['lighting'][key] for key in ('directionalDirection', 'directionalColor',
                                                                 'directionalIntensity', 'environmentIntensity')}
            assert math.isclose(np.linalg.norm(light_data['directionalDirection']), 1., abs_tol=1e-5), light_data
            assert light_data['directionalDirection'][1] < 0 and light_data['directionalIntensity'] > 0, light_data
            # The atmosphere uses east, up and north. Project X and Z follow
            # the site frame's signed horizontal axes, with Z south at zero.
            sky_direction = light_data['directionalDirection']
            east, up, north = sky_direction
            angle = math.radians(case['siteFrame']['projectXAngleDegrees'])
            cosine, sine = math.cos(angle), math.sin(angle)
            light_data['directionalDirection'] = [cosine * east + sine * north, up, sine * east - cosine * north]
            result['conditions'][light['name']] = {'lighting': light_data, 'skyIncomingEastUpNorth': sky_direction,
                                                   'arguments': options[1],
                                                   'build': editor.command('snapshot')['build']}
    directions = [row['lighting']['directionalDirection'] for row in result['conditions'].values()]
    assert not np.allclose(directions, directions[0], atol=.02), directions
    return result


def linear_error(first, second):
    delta = first - second
    return {'rmse': float(np.sqrt(np.mean(delta**2))), 'meanAbsoluteError': float(np.mean(np.abs(delta)))}


def measure_runs(case, runs, comparison_previews=()):
    result = {'pairedRenders': [], 'cameraPath': [], 'witnessRatios': [], 'stillProjectionMatches': []}
    by_light = {}
    previews = {(run['light'], run['technique'], run['mode']): run for run in comparison_previews}
    previews.update({(run['light'], run['technique'], run['mode']): run for run in runs if not run['export']})
    for run in runs:
        if not run['export']:
            by_light.setdefault(run['light'], []).append(run)
        else:
            preview = previews.get((run['light'], run['technique'], run['mode']))
            if preview is None:
                continue
            for still in run['frames']:
                capture = next(frame for frame in preview['frames'] if frame['pose'] == still['pose'])
                np.testing.assert_allclose(still['camera']['unjitteredViewProjColumns'],
                                           capture['camera']['unjitteredViewProjColumns'], atol=1e-5, rtol=0)
                result['stillProjectionMatches'].append({'light': run['light'], 'technique': run['technique'],
                                                          'mode': run['mode'], 'pose': still['pose']['name']})
        for frame in run['frames']:
            values = frame['witnesses']
            for pair in case.get('validation', {}).get('comparisons', []):
                if pair['first'] in values and pair['second'] in values:
                    a, b = [values[p]['linearLuminance'] for p in (pair['first'], pair['second'])]
                    result['witnessRatios'].append({'mode': run['mode'], 'technique': run['technique'],
                                                   'light': run['light'], 'export': run['export'],
                                                   'pose': frame['pose']['name'], 'name': pair['name'],
                                                   'firstLuminance': a, 'secondLuminance': b,
                                                   'ratio': a / b if b > 1e-8 else None})
    for light, group in by_light.items():
        reference = next((run for run in group if run['mode'] == 'reference'), None)
        if not reference:
            continue
        size = reference['size']
        ref_frames = [read_exr(Path(frame['exr']), size) for frame in reference['frames']]
        for run in group:
            if run is reference:
                continue
            errors = []
            for expected, expected_pixels, actual in zip(reference['frames'], ref_frames, run['frames'], strict=True):
                assert expected['pose'] == actual['pose'], (expected['pose'], actual['pose'])
                np.testing.assert_allclose(actual['camera']['unjitteredViewProjColumns'],
                                           expected['camera']['unjitteredViewProjColumns'], atol=1e-5, rtol=0)
                pixels = read_exr(Path(actual['exr']), size)
                errors.append(pixels - expected_pixels)
                result['pairedRenders'].append({'light': light, 'pose': actual['pose']['name'],
                                                'technique': run['technique'], 'mode': run['mode'],
                                                **linear_error(pixels, expected_pixels)})
            deltas = [linear_error(b, a)['rmse'] for a, b in zip(errors, errors[1:])]
            result['cameraPath'].append({'light': light, 'technique': run['technique'], 'mode': run['mode'],
                                         'frameToFrameResidualRmse': deltas,
                                         'interpretation': 'Image-space change of the error along the matched path, including occlusion changes.'})
    return result


def read_references(case):
    results = []
    for reference in case.get('references', []):
        path = reference['image']
        with Image.open(path) as image:
            size = image.size
            image.verify()
        results.append({**reference, 'image': str(path), 'size': size, 'fingerprint': federation.fingerprint(path),
                        'usage': 'Photograph under the acquisition lighting for visual reference. The proposed geometry and matched test illumination are later additions.'})
    return results


def execute_case(probe, work, case, case_file, hdr, args, cached_sun):
    work.mkdir(parents=True)
    revision = args.expected_revision
    modes = args.mode or MODES
    rasters = args.raster or ['deferred-raster', 'forward-raster']
    sun = solar_receipt(probe, work / 'solar-calibration', case, revision, cached_sun)
    write_json(work / 'solar.json', sun)
    case_fingerprint = federation.fingerprint(case_file)
    if args.contact_probe_far_metres is not None:
        for light in case['lighting']:
            if not args.export_light or args.export_light == light['name']:
                measured_sun = sun['conditions'][light['name']]['lighting']
                contact_probe(probe, work / light['name'], case, light, revision, Path(hdr['path']), measured_sun,
                              rasters[0], args.contact_probe_far_metres, args.contact_probe_wide_metres)
        return
    comparison_previews = []
    if args.still_only and cached_sun:
        comparison = cached_sun.with_name('receipt.json')
        if comparison.is_file():
            prior = json.loads(comparison.read_bytes())
            if prior['caseFingerprint'] != case_fingerprint or prior['sharedEnvironment']['fingerprint'] != hdr['fingerprint']:
                raise ValueError(f'Cached replay inputs differ from the still: {comparison}')
            comparison_previews = [run for run in prior['runs'] if not run['export']]
    runs = []
    for light in case['lighting']:
        if args.still_only and args.export_light and light['name'] != args.export_light:
            continue
        measured_sun = sun['conditions'][light['name']]['lighting']
        for mode in modes:
            paths = [rasters[0]] if mode == 'reference' else rasters
            for raster in paths:
                technique = 'path-tracing' if mode == 'reference' else raster
                folder = work / light['name'] / technique / mode
                settings = (case, light, mode, revision, Path(hdr['path']), measured_sun, raster)
                use_source = mode == 'baked' and raster == rasters[0] and light is case['lighting'][0]
                workspace = (case_file.with_name('relightable.vsrfederation') if args.save_workspaces and
                             mode == 'relightable' and raster == rasters[0] and light is case['lighting'][0] else None)
                if not args.still_only:
                    runs.append(sample_run(probe, folder / 'preview', *settings, photo_control=use_source, workspace=workspace))
                if (not args.preview_only and mode != 'baked' and (mode == 'reference' or raster == rasters[0]) and
                        (not args.export_light or args.export_light == light['name'])):
                    runs.append(sample_run(probe, folder / 'still', *settings, export=True,
                                           workspace=workspace if args.still_only else None,
                                           require_clean=args.require_clean_raster_stills))
    receipt = {'case': str(case_file), 'caseFingerprint': case_fingerprint,
               'name': case['name'], 'siteFrame': case['siteFrame'], 'siteLocation': case['siteLocation'],
               'sharedEnvironment': hdr, 'solarReceipt': str(work / 'solar.json'),
               'references': read_references(case), 'provenance': case.get('provenance', {}),
               'runs': runs, 'metrics': measure_runs(case, runs, comparison_previews)}
    write_json(work / 'receipt.json', receipt)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', type=Path, action='append', required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--cached-solar-dir', type=Path, help='Read validated case-name/solar.json receipts from this directory')
    scope = parser.add_mutually_exclusive_group()
    scope.add_argument('--preview-only', action='store_true')
    scope.add_argument('--still-only', action='store_true')
    scope.add_argument('--contact-probe-far-metres', type=float,
                       help='Compare the case far clip with a tighter far clip and toggle the proposal at a fixed pose')
    parser.add_argument('--contact-probe-wide-metres', type=float, help='Override the wider clip in the contact comparison')
    parser.add_argument('--export-light', help='Limit still exports to the named light condition')
    parser.add_argument('--still-samples', type=int, help='Override the path-traced still sample budget')
    parser.add_argument('--raster-still-size', nargs=2, type=int, metavar=('WIDTH', 'HEIGHT'),
                        help='Override raster still dimensions, preserving the case camera aspect')
    parser.add_argument('--require-clean-raster-stills', action='store_true',
                        help='Report a failure if the Gaussian OIT budget drops raster still fragments')
    parser.add_argument('--save-workspaces', action='store_true', help='Save the relightable workspace beside each case recipe')
    parser.add_argument('--plan-only', action='store_true')
    parser.add_argument('--mode', action='append', choices=MODES)
    parser.add_argument('--raster', action='append', choices=('deferred-raster', 'forward-raster'))
    args = parser.parse_args()
    if not args.plan_only and (os.name != 'nt' or not (args.build_dir or args.probe_exe)):
        parser.error('Windows and either --build-dir or --probe-exe are required for native replay')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    output = Path(mkdtemp(prefix='site-relighting-', dir=args.output_dir.resolve()))
    print(f'Evidence {output}', flush=True)
    paths = [path.resolve(strict=True) for path in args.case]
    cases = [read_case(path) for path in paths]
    if args.contact_probe_far_metres is not None and any(
            not case['camera']['nearMetres'] < args.contact_probe_far_metres <
            (args.contact_probe_wide_metres or case['camera']['farMetres']) < math.inf for case in cases):
        parser.error('Contact probe requires finite distances ordered as near, tight, and wide')
    if args.still_samples is not None:
        if not 1 <= args.still_samples <= 16_777_216:
            parser.error('--still-samples is outside the renderer sample limit')
        for case in cases:
            case['export']['samples'] = args.still_samples
    if args.raster_still_size is not None:
        width, height = args.raster_still_size
        for case in cases:
            preview_width, preview_height = case['camera']['size']
            if width < 32 or height < 32 or width * preview_height != height * preview_width:
                parser.error('--raster-still-size must preserve the viewport aspect')
            case['export']['rasterSize'] = [width, height]
    if args.export_light and any(args.export_light not in {light['name'] for light in case['lighting']} for case in cases):
        parser.error('--export-light must name a light in each case')
    case_ids = [case.get('id', path.parent.name) for case, path in zip(cases, paths, strict=True)]
    if len(set(case_ids)) != len(case_ids):
        parser.error('Replay case identifiers must be unique')
    hdr = write_environment(output / 'shared-ambient.hdr')
    write_json(output / 'plan.json', {'cases': [str(path) for path in paths], 'sharedEnvironment': hdr})
    if args.plan_only:
        return
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), output)
    for case, path, case_id in zip(cases, paths, case_ids, strict=True):
        cached = args.cached_solar_dir / case_id / 'solar.json' if args.cached_solar_dir else None
        execute_case(probe.resolve(strict=True), output / case_id, case, path, hdr, args, cached)


if __name__ == '__main__':
    main()
