"""Capture a smooth viewport flight through a saved IFC and Gaussian workspace."""

import argparse
from base64 import b64encode
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp
from time import perf_counter

import cv2
import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation
import bim_relightable_site_windows_runtime_regression as relighting


def build_probe(build, work):
    request, observation = federation.REQUEST, federation.OBSERVATION
    replace = federation.replace_once
    federation.REQUEST = replace(request, '  std::optional<uint32_t> pickId;\n',
                                 '  std::optional<uint32_t> pickId;\n'
                                 '  uint64_t capturedFrame = 0;\n')
    federation.REQUEST = replace(federation.REQUEST, 'if (action == "aim") {',
                                 'if (action == "aim" || action == "flight-image") {')
    federation.REQUEST = replace(federation.REQUEST, '        refreshCameraData();\n', r'''        refreshCameraData();
        if (action == "flight-image") {
          capturedFrame = frame_.submittedFrameCount;
          requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()), true);
        }
''')
    federation.REQUEST = replace(federation.REQUEST, '      } else if (action == "pick") {\n', r'''      } else if (action == "flight-timeline") {
        auto& controls = gui.gltfAnimationControls();
        if (data.value("selectFlight", false)) {
          controls.requestedClip = 0;
          controls.requestedCameraNode = 0;
          controls.requestedLoop = false;
        }
        if (data.contains("time")) controls.requestedTime = data.at("time").get<double>();
        if (data.contains("playing")) controls.requestedPlaying = data.at("playing").get<bool>();
      } else if (action == "pick") {
''')
    federation.OBSERVATION = replace(observation, '    appendNeuralCaptureTelemetry(response);\n', r'''    if (action == "flight-image") {
      response["flightImage"] = {{"frameIndex", capturedFrame}};
    }
    if (action == "flight-timeline") {
      const auto& controls = gui.gltfAnimationControls();
      response["flightPlayback"] = {{"time", controls.time}, {"playing", controls.playing},
          {"clip", controls.selectedClip}, {"camera", controls.cameraNode},
          {"error", controls.error}, {"cameraError", controls.cameraProjectionError}};
    }
    appendNeuralCaptureTelemetry(response);
''')
    try:
        return relighting.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation


def interpolate(camera, fps, seconds_per_leg):
    """Use a cosine ramp on every leg so movement eases through the anchor views."""
    poses = camera['poses']
    points = np.asarray([[pose['eye'], pose['target']] for pose in poses], dtype=float)
    steps = max(2, round(fps * seconds_per_leg))
    weights = ((1 - np.cos(np.pi * np.arange(steps) / steps)) / 2)[:, None, None]
    legs = [(1 - weights) * first + weights * last for first, last in zip(points[:-1], points[1:], strict=True)]
    route = np.concatenate([*legs, points[-1:]])
    if np.any(np.linalg.norm(route[:, 1] - route[:, 0], axis=1) < .001):
        raise ValueError('Flight eye coincides with the target between anchor views')
    return route, steps


def camera_fields(eye, target, clips):
    x, y, z = target - eye
    return {'eye': eye.tolist(), 'yaw': math.degrees(math.atan2(-z, x)),
            'pitch': math.degrees(math.atan2(y, math.hypot(x, z))),
            'nearMetres': clips[0], 'farMetres': clips[1]}


def validate_projection(matrix, eye, target):
    view_projection = np.asarray(matrix).reshape(4, 4, order='F')
    normal = target - eye
    normal /= np.linalg.norm(normal)
    clip = view_projection @ [*(eye + normal), 1.]
    assert clip[3] > 0 and np.abs(clip[:2] / clip[3]).max() < .001, (eye, target, clip)


def captured_timing(editor, frame_index):
    def find():
        state = editor.command('relighting-telemetry')['relighting']
        history = state.pop('frameHistory')
        graphics = next((sample for sample in history if sample['gpuFrameIndex'] == frame_index and
                         sample['gpuGraphicsMs'] is not None and sample['gpuGraphicsMs'] > 0), None)
        cpu = next((sample for sample in history if sample['frameIndex'] == frame_index), None)
        if graphics is not None and cpu is not None:
            return state, graphics, cpu
        return None

    return editor.wait(f'GPU timestamp for capture frame {frame_index}', find, timeout=15)


def workspace_assets(path):
    document = json.loads(path.read_bytes())
    assets = []
    for row in [*document['sources'], *document['site']['layers']]:
        reference = Path(row['path'])
        if reference.is_absolute() or '..' in reference.parts:
            raise ValueError(f'Expected package-relative asset beside {path}: {reference}')
        fingerprint = federation.fingerprint(path.parent / reference)
        assert fingerprint == row['fingerprint'], reference
        assets.append({'path': reference.as_posix(), **fingerprint})
    return document, assets


def viewport_metadata(path):
    metadata = json.loads(path.with_suffix('.png.capture.json').read_bytes())
    assert metadata['source'] == 'viewport' and not metadata['includesUi'] and 'gaussianSplats' in metadata, path
    assert metadata['bim']['modelFormat'] == 'vsrfederation', path
    return metadata


def encode_and_verify(output, frames, size, fps):
    video = output / 'flight.mp4'
    writer = cv2.VideoWriter(str(video), cv2.VideoWriter_fourcc(*'mp4v'), fps, size)
    if not writer.isOpened():
        raise RuntimeError(f'MPEG-4 Part 2 encoding is unavailable for {video}')
    try:
        for path in frames:
            with Image.open(path) as image:
                assert image.size == size, (path, image.size)
                writer.write(np.ascontiguousarray(np.asarray(image.convert('RGB'))[:, :, ::-1]))
    finally:
        writer.release()
    decoder = cv2.VideoCapture(str(video))
    errors = []
    try:
        assert decoder.isOpened() and abs(decoder.get(cv2.CAP_PROP_FPS) - fps) < .01, video
        for source in frames:
            success, decoded = decoder.read()
            assert success and decoded.shape[:2] == size[::-1], source
            with Image.open(source) as image:
                rgb = np.asarray(image.convert('RGB'), dtype=np.float32)
            errors.append(float(np.mean(np.abs(decoded[:, :, ::-1] - rgb))) / 255.)
        assert not decoder.read()[0], 'The video contains extra frames'
    finally:
        decoder.release()
    worst = max(errors)
    assert worst < .05, f'Video looks unlike the original renderer frames: mean absolute error {worst}'
    return {'file': video.name, **federation.fingerprint(video), 'frames': len(frames), 'fps': fps,
            'durationSeconds': len(frames) / fps, 'codec': 'MPEG-4 Part 2 (mp4v)',
            'encodedFrameMaximumMeanAbsoluteError': worst}


def percentiles(values):
    return {f'p{percentile}Ms': float(np.percentile(values, percentile)) for percentile in (50, 95, 99)}


def camera_asset(path, receipt):
    """Store the verified samples as an authored glTF camera and timeline."""
    frames = receipt['frames']
    fps = receipt['video']['fps']
    camera = receipt['camera']
    size = receipt['size']
    positions = [row['eye'] for row in frames]
    rotations = []
    for row in frames:
        angles = camera_fields(np.asarray(row['eye']), np.asarray(row['target']), (0., 0.))
        yaw, pitch = math.radians(angles['yaw']), math.radians(angles['pitch'])
        yaw -= math.pi * .5  # glTF cameras look down local -Z.
        cp, sp = math.cos(pitch / 2), math.sin(pitch / 2)
        cy, sy = math.cos(yaw / 2), math.sin(yaw / 2)
        rotation = np.array([cy * sp, sy * cp, -sy * sp, cy * cp])
        if rotations and np.dot(rotation, rotations[-1]) < 0:
            rotation = -rotation
        rotations.append(rotation.tolist())
    raw, accessors, views = bytearray(), [], []

    def accessor(values, shape, include_bounds=False):
        array = np.asarray(values, dtype='<f4')
        views.append({'buffer': 0, 'byteOffset': len(raw), 'byteLength': array.nbytes})
        raw.extend(array.tobytes())
        entry = {'bufferView': len(views) - 1, 'componentType': 5126, 'count': len(array), 'type': shape}
        if include_bounds:
            entry['min'] = np.atleast_1d(array.min(axis=0)).tolist()
            entry['max'] = np.atleast_1d(array.max(axis=0)).tolist()
        accessors.append(entry)
        return len(accessors) - 1

    times = accessor(np.arange(len(frames)) / fps, 'SCALAR', True)
    translation = accessor(positions, 'VEC3')
    orientation = accessor(rotations, 'VEC4')
    # The renderer's primary glTF loader requires one supported primitive.
    # Keep it in an inactive scene, outside the camera and authored IFC scene.
    inactive = accessor([[0., 0., 0.], [1., 0., 0.], [0., 1., 0.]], 'VEC3', True)
    dimensions = {'yfov': math.radians(camera['verticalFovDegrees']), 'aspectRatio': size[0] / size[1],
                  'znear': camera['nearMetres'], 'zfar': camera['farMetres']}
    document = {'asset': {'version': '2.0', 'generator': 'VulkanSceneRenderer site flight replay'}, 'scene': 0,
                'scenes': [{'name': 'Site flight', 'nodes': [0]}, {'name': 'Loader geometry', 'nodes': [1]}],
                'nodes': [{'name': 'Site flight camera', 'camera': 0, 'translation': positions[0],
                           'rotation': rotations[0]}, {'name': 'Unused loader triangle', 'mesh': 0}],
                'meshes': [{'primitives': [{'attributes': {'POSITION': inactive}}]}],
                'cameras': [{'name': 'Site flight', 'type': 'perspective', 'perspective': dimensions}],
                'animations': [{'name': 'Site flight', 'samplers': [
                    {'input': times, 'output': output, 'interpolation': 'LINEAR'}
                    for output in (translation, orientation)], 'channels': [
                    {'sampler': index, 'target': {'node': 0, 'path': channel}}
                    for index, channel in enumerate(('translation', 'rotation'))]}],
                'accessors': accessors, 'bufferViews': views, 'buffers': [{'byteLength': len(raw),
                    'uri': 'data:application/octet-stream;base64,' + b64encode(raw).decode('ascii')}]}
    relighting.write_json(path, document)


def viewport_rgb(path):
    with Image.open(path) as image:
        return np.asarray(image.convert('RGB'), dtype=np.float32)


def settle_transparency(editor, output, eye, target, clips, size):
    editor.command('aim', **camera_fields(eye, target, clips))
    previous_pixels, previous_capacity = None, None
    for attempt in range(8):
        sample = output / f'warmup-{attempt}.png'
        relighting.save_png(editor, sample, size)
        oit = editor.command('relighting-telemetry')['relighting']['oit']
        pixels = viewport_rgb(sample)
        capacity = oit['nodeCapacity']
        if not oit['overflowed'] and previous_pixels is not None and previous_capacity == capacity:
            delta = float(np.mean(np.abs(pixels - previous_pixels))) / 255.
            if delta < .0005:
                return {'captureCount': attempt + 1, 'settledOitCapacity': capacity, 'consecutiveDisplayRgbMAE': delta}
        previous_pixels, previous_capacity = pixels, capacity
    raise RuntimeError(f'The initial camera never settled within the transparency pool in {output}')


def verify_playback(editor, output, frames, fps, size):
    def wait_playback(predicate):
        def sample():
            state = editor.command('flight-timeline')['flightPlayback']
            if state['error'] or state['cameraError']:
                raise RuntimeError(f'Native animation failed: {state}')
            return state if state['clip'] == state['camera'] == 0 and predicate(state) else None
        return editor.wait('site flight animation', sample)

    editor.command('flight-timeline', selectFlight=True, time=0., playing=True)
    playing = wait_playback(lambda state: state['playing'] and state['time'] > .25)
    editor.command('flight-timeline', playing=False)
    paused = wait_playback(lambda state: not state['playing'] and state['time'] >= playing['time'])
    snapshots = []
    for index in (0, len(frames) // 2, len(frames) - 1):
        seconds = index / fps
        editor.command('flight-timeline', time=seconds)
        state = wait_playback(lambda state: not state['playing'] and abs(state['time'] - seconds) < 1e-5)
        frame = frames[index]
        exposure = output / f'playback-{index:04d}.png'
        relighting.save_png(editor, exposure, size)
        current = editor.command('relighting-telemetry')['relighting']
        viewport_metadata(exposure)
        np.testing.assert_allclose(current['camera']['position'], frame['eye'], atol=.001, rtol=0)
        np.testing.assert_allclose(current['camera']['unjitteredViewProjColumns'],
                                   frame['unjitteredViewProjColumns'], atol=1e-4, rtol=1e-6)
        delta = viewport_rgb(exposure) - viewport_rgb(output / frame['image'])
        mae = float(np.mean(np.abs(delta))) / 255.
        assert mae < .005, (frame['image'], mae)
        snapshots.append({'state': state, 'preview': exposure.name, 'matchedRouteFrame': index, 'displayRgbMAE': mae})
    return {'playing': playing, 'paused': paused, 'previews': snapshots}


def record_flight(probe, output, case_file, hdr, args):
    case = relighting.read_case(case_file)
    workspace = case_file.with_name('relightable.vsrfederation')
    document, assets = workspace_assets(workspace)
    assert document['site']['frame'] == case['siteFrame'], workspace
    relightable = json.loads(case['assets']['relightableCapture'].read_bytes())
    camera = case['camera']
    size = tuple(camera['size'])
    clips = (camera['nearMetres'], camera['farMetres'])
    route, steps = interpolate(camera, args.fps, args.seconds_per_leg)
    light = next(condition for condition in case['lighting'] if condition['name'] == args.light)
    cached = args.cached_solar_dir / case_file.parent.name / 'solar.json' if args.cached_solar_dir else None
    sun = relighting.solar_receipt(probe, output / 'calibration', case, args.expected_revision, cached)
    lighting = sun['conditions'][args.light]['lighting']
    options = relighting.renderer_settings(output, case, light, 'relightable', size, 1, hdr, lighting)
    rail = output / 'site-flight.gltf'
    camera_asset(rail, {'camera': camera, 'size': size, 'video': {'fps': args.fps},
                        'frames': [{'eye': eye.tolist(), 'target': target.tolist()} for eye, target in route]})
    options[1][options[1].index('--model') + 1] = str(rail)
    image_dir = output / 'frames'
    image_dir.mkdir()
    images, records = [], []
    with federation.running_editor(probe, output / 'editor', options, args.expected_revision) as editor:
        opened = federation.wait_operation(editor, 'open', path=str(workspace))
        layer = federation.neural_layer(opened, relightable['key'])
        assert layer['visible'] and layer['renderable'] and layer['relightable'] and layer['splatCount'] > 0, layer
        assert any(row['guid'] == case['validation']['pick']['guid'] and row['visible']
                   for row in opened['objects']), opened['objects']
        initial = relighting.telemetry(editor, 'relightable', 1, hdr)
        for key, value in lighting.items():
            np.testing.assert_allclose(initial['lighting'][key], value, atol=2e-6, rtol=2e-6)
        assert initial['exposure']['mode'] == 'manual'
        np.testing.assert_allclose(initial['exposure']['resolvedExposure'], light['exposure'], atol=1e-5, rtol=0)
        warmup = settle_transparency(editor, output, *route[0], clips, size)
        for index, (eye, target) in enumerate(route):
            start = perf_counter()
            image = image_dir / f'{index:04d}.png'
            capture = editor.command('flight-image', path=str(image), **camera_fields(eye, target, clips))['flightImage']
            federation.wait_for_png(editor, image)
            wall_ms = (perf_counter() - start) * 1000
            frame_index = capture['frameIndex']
            assert not records or frame_index > records[-1]['rendererFrameIndex']
            current, graphics, cpu = captured_timing(editor, frame_index)
            np.testing.assert_allclose(current['camera']['position'], eye, atol=.001, rtol=0)
            np.testing.assert_allclose(current['camera']['clipMetres'], clips, atol=1e-4, rtol=0)
            projection = current['camera']['unjitteredViewProjColumns']
            validate_projection(np.asarray(projection).ravel(), eye, target)
            viewport_metadata(image)
            with Image.open(image) as rendered:
                pixels = np.asarray(rendered.convert('RGB'))
            assert pixels.shape == (*size[::-1], 3) and np.ptp(pixels) > 24, image
            images.append(image)
            records.append({'image': image.relative_to(output).as_posix(), 'eye': eye.tolist(), 'target': target.tolist(),
                            'rendererFrameIndex': frame_index, 'unjitteredViewProjColumns': projection,
                            'gpuGraphicsMs': graphics['gpuGraphicsMs'], 'cpuPhasesMs': cpu['cpuPhasesMs'],
                            'captureRoundTripMs': wall_ms, 'deviceLocalBytes': current['deviceLocalBytes'],
                            'oitOverflowed': bool(current['oit'].get('overflowed', False)), **federation.fingerprint(image)})
            if index % steps == 0:
                print(f'{case["name"]}: {index + 1}/{len(route)} frames captured', flush=True)
        playback = verify_playback(editor, output, records, args.fps, size)
    log = (output / 'editor' / 'editor.log').read_text(encoding='utf-8', errors='replace')
    assert 'Validation Error' not in log and 'VUID-' not in log, log
    overflowed = 'OIT storage reached the' in log or any(row['oitOverflowed'] for row in records)
    video = encode_and_verify(output, images, size, args.fps)
    assert len({row['sha256'] for row in records}) == len(route), 'A pose repeated the same renderer image'
    device_peak = max(row['deviceLocalBytes'] for row in records)
    assert device_peak > 0
    receipt = {'case': case['name'], 'caseFingerprint': federation.fingerprint(case_file), 'build': opened['build'],
               'gpu': initial['gpu'], 'technique': initial['technique'], 'size': size, 'camera': camera,
               'light': light, 'effectiveLighting': lighting, 'toneMap': case['export']['toneMap'],
               'rendererArguments': options[1],
               'workspace': {'path': workspace.name, **federation.fingerprint(workspace), 'assets': assets,
                             'siteFrame': document['site']['frame'], 'splatCount': layer['splatCount'],
                             'openedIfcOccurrences': len(opened['objects'])},
               'environmentFingerprint': federation.fingerprint(hdr), 'transparentFragmentsDropped': overflowed,
               'initialViewWarmup': warmup,
               'frameGpuGraphics': {'scope': 'Vulkan graphics timestamp of each exact submitted viewport PNG frame.',
                                    'samples': len(records), **percentiles([row['gpuGraphicsMs'] for row in records])},
               'captureRoundTrip': {'scope': 'Host request through completed PNG, includes polling and disk encoding.',
                                    **percentiles([row['captureRoundTripMs'] for row in records])},
               'deviceLocalBytesSampledMax': device_peak,
               'deviceLocalBytesScope': 'Peak VMA-tracked device-local allocation sampled after each capture.',
               'validationEnabled': True, 'video': video, 'frames': records}
    receipt['authoredCamera'] = {'path': rail.name, **federation.fingerprint(rail)}
    receipt['authoredCameraPlayback'] = playback
    relighting.write_json(output / 'receipt.json', receipt)
    print(f'{case["name"]}: verified {video["frames"]} frames, native play/pause and three seeks in {output}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case', action='append', type=Path, required=True)
    parser.add_argument('--hdr', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--cached-solar-dir', type=Path,
                        help='Reuse native solar calibration receipts indexed by case directory name')
    renderer = parser.add_mutually_exclusive_group(required=True)
    renderer.add_argument('--build-dir', type=Path)
    renderer.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--fps', type=int, default=24)
    parser.add_argument('--seconds-per-leg', type=float, default=2)
    parser.add_argument('--light', default='morning')
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('This replay uses the native Windows Vulkan editor')
    if not 12 <= args.fps <= 60 or not 1 <= args.seconds_per_leg <= 5:
        parser.error('Specify 12–60 frames per second and 1–5 seconds per leg')
    cases = [path.resolve(strict=True) for path in args.case]
    names = [path.parent.name for path in cases]
    if len(set(names)) != len(names):
        parser.error('Case directory names must be distinct')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='scan-site-flight-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    hdr = args.hdr.resolve(strict=True)
    for name, case in zip(names, cases, strict=True):
        output = work / name
        output.mkdir()
        record_flight(probe.resolve(strict=True), output, case, hdr, args)


if __name__ == '__main__':
    main()
