"""Verify native Robot Sensors previews recover after a Windows snapshot read lock."""

import argparse
import json
import os
from pathlib import Path
import struct
from tempfile import mkdtemp
from time import monotonic

from bim_equipment_windows_runtime_regression import deny_snapshot_reads
from bim_sensor_camera_runtime_regression import write_json
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from dataset_recipe_editor_windows_runtime_regression import verify_revision
from gltf_sensor_camera_runtime_regression import fingerprint
from review_project_windows_runtime_regression import REPO


MODEL = REPO / 'tests/fixtures/robotics/doorway.ifc'
WIDTH, HEIGHT = 32, 24
SESSION = 'robot-snapshot-lock-recovery'
ROBOT = 'fixture/robot'
INITIAL, RECOVERY = 7, 8


def packet(model_source, sequence, tick, x, rgb, missing_pixels):
    header = {
        'schema': 'container.live-robot-sensors', 'version': 1, 'sequence': sequence,
        'tick': tick, 'ticksPerSecond': 100, 'width': WIDTH, 'height': HEIGHT,
        'fx': 24., 'fy': 24., 'cx': WIDTH / 2, 'cy': HEIGHT / 2, 'nearMeters': .05, 'farMeters': 20.,
        'worldFromCamera': [[0, -1, 0, 0], [0, 0, 1, 0], [-1, 0, 0, 0], [x, 0, 2, 1]],
        'positionMeters': [x, 0., 1.2], 'yawRadians': 0.,
        'linearMetersPerSecond': 0., 'angularRadiansPerSecond': 0.,
        'lidarRangesMeters': [], 'lidarAngleMinRadians': 0., 'lidarAngleIncrementRadians': 0.,
        'session': SESSION, 'robotId': ROBOT, 'sourceNamespace': 'live-robot-sensors', 'contact': None,
        'sceneSource': {'layers': [model_source], 'metersPerUnscaledRendererUnit': 1.},
    }
    pixels = WIDTH * HEIGHT
    depth = struct.pack('<I', 0x7FC00000) * missing_pixels + struct.pack('<f', 1.) * (pixels - missing_pixels)
    return json.dumps(header, allow_nan=False).encode('utf-8') + b'\n' + bytes(rgb) * pixels + depth


def validate_presented(state, *, sequence, tick, x, missing_pixels):
    assert state['imagesReady'] and state['sourceMatched'] and not state['paused'], state
    assert not state['uploadError'], state
    assert (state['session'], state['robotId'], state['width'], state['height']) == (SESSION, ROBOT, WIDTH, HEIGHT), state
    assert (state['sequence'], state['tick'], state['positionMeters'], state['cameraMissingPixels']) == (
        sequence, tick, [x, 0., 1.2], missing_pixels), state


def exercise(editor, work, watched, model_source, expected_revision):
    telemetry = work / 'latest.telemetry.json'

    def wait_sensor(label, accept, timeout=20):
        def find():
            editor.keyboard('telemetry', path=str(telemetry))
            sample = json.loads(telemetry.read_bytes())
            state = sample.get('liveRobotSensors', {})
            return (sample, state) if accept(state) else None
        sample, state = editor.wait(label, find, timeout)
        verify_revision(sample, expected_revision)
        return state

    wait_sensor('Robot Sensors to start polling', lambda state: 'imagesReady' in state, timeout=90)
    pending = watched.with_suffix('.pending')
    pending.write_bytes(packet(model_source, INITIAL, 100, 1., (208, 64, 32), 0))
    pending.replace(watched)
    initial = wait_sensor('the initial Robot Sensors previews', lambda state: state.get('imagesReady'))
    validate_presented(initial, sequence=INITIAL, tick=100, x=1., missing_pixels=0)
    assert not initial['readError'] and not initial['stale'], initial
    write_json(work / 'initial.json', initial)

    pending.write_bytes(b'broken\n')
    pending.replace(watched)
    malformed_stamp = watched.stat().st_mtime_ns
    malformed = wait_sensor('the malformed packet to preserve the last valid previews', lambda state:
                            'header must be a json object' in state.get('readError', '').lower())
    validate_presented(malformed, sequence=INITIAL, tick=100, x=1., missing_pixels=0)
    unchanged_until = monotonic() + 0.3
    wait_sensor('the malformed packet error to remain stable across polls', lambda state:
                state.get('sequence') == INITIAL and state.get('readError') == malformed['readError']
                and monotonic() >= unchanged_until)
    write_json(work / 'malformed.json', malformed)

    pending.write_bytes(packet(model_source, RECOVERY, 200, 2., (24, 152, 208), WIDTH))
    expected = fingerprint(pending)
    with deny_snapshot_reads(pending):
        pending.replace(watched)
        published = watched.stat()
        assert published.st_size == expected['byteSize'] and published.st_mtime_ns != malformed_stamp, published
        locked = wait_sensor('the exclusive lock to interrupt the snapshot read', lambda state:
                             'snapshot could not be opened' in state.get('readError', '').lower())
        validate_presented(locked, sequence=INITIAL, tick=100, x=1., missing_pixels=0)
        write_json(work / 'locked.json', locked)

    assert watched.stat().st_mtime_ns == published.st_mtime_ns and fingerprint(watched) == expected, watched
    recovered = wait_sensor('the unchanged recovery snapshot to reach the Robot Sensors previews', lambda state:
                            state.get('sequence') == RECOVERY and state.get('imagesReady') and not state['readError'])
    validate_presented(recovered, sequence=RECOVERY, tick=200, x=2., missing_pixels=WIDTH)
    assert watched.stat().st_mtime_ns == published.st_mtime_ns and fingerprint(watched) == expected, watched
    return {'initial': initial, 'malformed': malformed, 'locked': locked, 'recovered': recovered,
            'recoverySnapshot': {**expected, 'mtimeNanoseconds': published.st_mtime_ns}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe-exe', type=Path, required=True, help='Release editor with the Windows keyboard probe')
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--expected-revision', help='Exact renderer revision expected in capture telemetry')
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('This replay requires a native Windows renderer')
    probe = args.probe_exe.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='robot-snapshot-lock-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    model_source = fingerprint(MODEL)
    watched = work / 'latest.sensors'
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    env = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
           'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--model', str(MODEL), '--import-scale', '1', '--robot-sensors', str(watched),
               '--hidden', '--validation', '--width', '1280', '--height', '900', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]
    editor = CaptureEditor(probe, work / 'editor', env, options)
    try:
        result = exercise(editor, work, watched, model_source, args.expected_revision)
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    build = json.loads((work / 'latest.telemetry.json').read_bytes())['build']
    write_json(work / 'results.json', {'passed': True, 'build': build, 'model': model_source, **result})
    print('PASS native Robot Sensors recovered from a locked, unchanged snapshot', flush=True)


if __name__ == '__main__':
    main()
