"""Check NeRF import, calibrated rendering, clipping and persistence on Windows Vulkan."""

import argparse
import json
import math
import os
from pathlib import Path
import statistics
import sys
from tempfile import mkdtemp

import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation

sys.path.insert(0, str(federation.REPO / 'tools'))
from pack_nerf_grid import IDENTITY, write_nerf_grid


SITE_FRAME = {'horizontalReference': 'EPSG:25832', 'verticalReference': 'EPSG:5783',
              'originMetres': [450000, 5410000, 25], 'projectXAngleDegrees': 0}
SYNTHETIC_KEY = 'analytic-field'
SYNTHETIC_SIZE = (480, 360)
EYE = (0., 1.25, 4.)
SIGMA = .6
COLOR = np.array([.88, .18, .42])


def build_probe(build, work):
    guard = federation.replace_once
    case = '      } else if (action == "resize-window") {\n'
    federation.REQUEST = guard(federation.REQUEST, case, r'''      } else if (action == "set-nerf-clip") {
        auto clip = gui.sectionPlaneState();
        const auto normal = data.at("normal").get<std::array<float, 3>>();
        clip.enabled = data.at("enabled").get<bool>();
        clip.normal = {normal[0], normal[1], normal[2]};
        clip.offset = data.value("offset", 0.f);
        clip.visualPlaneVisible = false;
        gui.setSectionPlaneState(clip);
      } else if (action == "nerf-reference-backdrop") {
        static std::vector<RadianceFieldLayerDraw> savedDraws;
        auto& draws = ifcFederation_->fields.draws;
        if (data.at("muted").get<bool>()) {
          savedDraws = std::move(draws);
          draws.clear();
        } else {
          draws = std::move(savedDraws);
        }
      } else if (action == "neural-performance") {
''' + case)
    case = '          if (action == "neural-capture-visibility") return Command::SetNeuralCaptureVisibility;\n'
    federation.REQUEST = guard(federation.REQUEST, case, case + r'''          if (action == "frame-neural-capture") return Command::FrameNeuralCapture;
          if (action == "preview-neural-camera") return Command::PreviewNeuralCamera;
          if (action == "exit-neural-camera") return Command::ExitNeuralCamera;
          if (action == "place-radiance-field") return Command::SetRadianceFieldPlacement;
''')
    case = '        if (request->command == Command::SetSiteFrame) {\n'
    federation.REQUEST = guard(federation.REQUEST, case, r'''        if (request->command == Command::SetRadianceFieldPlacement) {
          request->radiancePlacement = util::SiteNeuralCapturePlacement{
              .translationMetres = data.at("translationMetres").get<util::SitePoint>(),
              .rotationDegrees = data.at("rotationDegrees").get<util::SitePoint>(),
              .scale = data.at("scale").get<double>()};
        }
''' + case)
    case = '    appendNeuralCaptureTelemetry(response);\n'
    federation.OBSERVATION = guard(federation.OBSERVATION, case, case + r'''    if (action == "neural-performance") {
      const auto metrics = captureTelemetry();
      const Json empty = Json::object();
      const auto shader = metrics.value("shaderReload", empty);
      response["perf"] = {{"deviceLocalBytes", shader.value("vmaDeviceLocalBytes", uint64_t{})},
                           {"passes", metrics.value("passes", Json::array())},
                           {"frameHistory", metrics.value("frameHistory", Json::array())}};
    }
''')
    return federation.build_probe(build, work)


def settings(work, size, technique):
    environment, flags = federation.editor_settings(work)
    for arg, value in (('--width', size[0]), ('--height', size[1]), ('--render-technique', technique)):
        flags[flags.index(arg) + 1] = str(value)
    return environment, [*flags, '--exposure', '1', '--tone-map', 'neutral',
                         '--background-color', '0', '0', '0', '--model', '']


def read_exr(path, expected_size):
    os.environ.setdefault('OPENCV_IO_ENABLE_OPENEXR', '1')
    import cv2

    image = cv2.imdecode(np.frombuffer(path.read_bytes(), np.uint8), cv2.IMREAD_UNCHANGED)
    assert image is not None and image.shape == (expected_size[1], expected_size[0], 3), path
    assert image.dtype == np.float32 and np.isfinite(image).all(), path
    return image[:, :, ::-1]


def screenshot(editor, path, size):
    editor.command('screenshot', path=str(path))
    receipt = path.with_suffix(path.suffix + '.capture.json')

    def published():
        try:
            return path.stat().st_size > 0 and json.loads(receipt.read_text(encoding='utf-8'))
        except (OSError, ValueError):
            return None

    metadata = editor.wait(path.name, published)
    assert metadata['colorSpace'] == 'linear-sRGB' and not metadata['toneMappingApplied'], metadata
    return read_exr(path, size)


def center(frame):
    y, x = np.array(frame.shape[:2]) // 2
    return frame[y - 1:y + 2, x - 1:x + 2].mean(axis=(0, 1))


def stage_synthetic(work):
    shape = (12, 10, 8, 4)
    field = np.zeros(shape, dtype='<f4')
    field[..., 0] = SIGMA
    field[..., 1:] = COLOR
    model = work / 'homogeneous.vsrnerf'
    write_nerf_grid(model, field, (-.8, .6, -1), (.8, 1.9, 1.25))
    camera_pose = [1, 0, 0, 0, 0, -1, 0, 0, 0, 0, -1, 0, *EYE, 1]
    # The source calibration is larger than the sensor dataset raster limit.
    # Its normalized lens must still produce the same viewport projection.
    calibration = 8
    metadata = {'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': SYNTHETIC_KEY, 'name': 'Homogeneous model',
                'representation': 'nerf', 'sourceAxes': 'yUp', 'sourceUnits': 'reconstructionUnits', 'sourceOrigin': [0, 0, 0],
                'source': {'path': model.name, 'fingerprint': federation.fingerprint(model)}, 'axisOrder': 'eastingNorthingHeight',
                'horizontalReference': SITE_FRAME['horizontalReference'], 'verticalReference': SITE_FRAME['verticalReference'],
                'metresPerSurveyUnit': 1, 'surveyTransform': {'origin': SITE_FRAME['originMetres'], 'surveyFromRebasedSource': IDENTITY},
                'controls': [], 'dependencies': [],
                'provenance': {'captureId': SYNTHETIC_KEY, 'method': 'constant field', 'capturedAt': '',
                               'producer': 'Container validation', 'notes': 'Analytically integrable test medium'},
                'cameras': [{'id': 'frontal', 'image': None, 'sourceFromCamera': camera_pose,
                             'width': SYNTHETIC_SIZE[0] * calibration, 'height': SYNTHETIC_SIZE[1] * calibration,
                             'fx': 400. * calibration, 'fy': 400. * calibration,
                             'cx': 240. * calibration, 'cy': 180. * calibration, 'distortion': None}]}
    manifest = work / 'synthetic.json'
    manifest.write_text(json.dumps(metadata), encoding='utf-8')
    return manifest


def preview_camera(editor, key, camera_id):
    state = editor.command('preview-neural-camera', sourceKey=key, name=camera_id)
    assert state['neuralCaptures']['camera'] == {'layer': key, 'name': camera_id}, state
    editor.command('snapshot')


def aim(editor, eye=EYE):
    editor.command('exit-neural-camera')
    editor.command('aim', eye=eye, yaw=90)
    editor.command('snapshot')


def assert_beer_lambert(actual, backdrop, length):
    transmittance = math.exp(-SIGMA * length)
    expected = COLOR * (1 - transmittance) + backdrop * transmittance
    assert np.abs(actual - expected).max() < .025, (actual, expected, length)


def exercise_synthetic(probe, work, technique, revision):
    work.mkdir(parents=True)
    source = stage_synthetic(work)
    architecture = work / 'wall.ifc'
    federation.write_revised_ifc(architecture, federation.FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    workspace = work / 'analytic.vsrfederation'
    size = SYNTHETIC_SIZE

    def frame(editor, label):
        return screenshot(editor, work / f'{label}.exr', size)

    def capture(editor, label):
        return center(frame(editor, label))

    def visibility(editor, visible):
        return federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=SYNTHETIC_KEY, visible=visible)

    opts = settings(work, size, technique)
    with federation.running_editor(probe, work / 'editor-create', opts, revision) as editor:
        state = federation.wait_operation(editor, 'add', name='IFC wall', path=str(architecture))
        wall = federation.source(state, 'IFC wall')['key']
        state = federation.wait_operation(editor, 'register-neural-capture', path=str(source))
        field = federation.neural_layer(state, SYNTHETIC_KEY)
        assert field['kind'] == 'nerf' and field['renderable'] and field['radianceField']['grid'] == [8, 10, 12], field
        preview_camera(editor, SYNTHETIC_KEY, 'frontal')
        occluded = capture(editor, 'with-field-and-wall')
        picked = editor.command('pick')
        assert picked['selected']['sourceKey'] == wall and picked['selected']['sourceId'] == federation.WALL_SOURCE_ID, picked
        visibility(editor, False)
        aim(editor)
        wall_only = capture(editor, 'wall-only')
        assert_beer_lambert(occluded, wall_only, 1.25 - .125)

        federation.wait_operation(editor, 'visibility', sourceKey=wall, visible=False)
        empty = capture(editor, 'empty-background')
        visibility(editor, True)
        preview_camera(editor, SYNTHETIC_KEY, 'frontal')
        clear = capture(editor, 'unoccluded-field')
        assert_beer_lambert(clear, empty, 2.25)
        editor.command('set-nerf-clip', enabled=True, normal=(0, 0, 1), offset=0)
        clipped = frame(editor, 'clipped-field')
        visibility(editor, False)
        aim(editor)
        clipped_backdrop = frame(editor, 'clipped-background')
        assert_beer_lambert(center(clipped), center(clipped_backdrop), 1.25)
        assert np.allclose(clipped[:8, :8], clipped_backdrop[:8, :8], atol=.012)
        visibility(editor, True)
        editor.command('set-nerf-clip', enabled=False, normal=(0, 0, 1), offset=0)
        aim(editor)
        federation.wait_operation(editor, 'place-radiance-field', sourceKey=SYNTHETIC_KEY,
                                  translationMetres=[10, 0, 0], rotationDegrees=[0, 0, 0], scale=1)
        shifted = capture(editor, 'outside-camera')
        assert np.allclose(shifted, empty, atol=.012), (shifted, empty)
        federation.wait_operation(editor, 'save', path=str(workspace))

    with federation.running_editor(probe, work / 'editor-reopen', opts, revision) as editor:
        reopened = federation.wait_operation(editor, 'open', path=str(workspace))
        field = federation.neural_layer(reopened, SYNTHETIC_KEY)['radianceField']
        assert field['worldFromTraining'][12:15] == [10, 0, 0], field
        preview_camera(editor, SYNTHETIC_KEY, 'frontal')
        clear_after = capture(editor, 'reopened-calibrated-field')
        visibility(editor, False)
        aim(editor, (EYE[0] + 10, EYE[1], EYE[2]))
        empty_after = capture(editor, 'reopened-background')
        assert_beer_lambert(clear_after, empty_after, 2.25)
        transmittance = math.exp(-SIGMA * 2.25)
        before = clear - empty * transmittance
        after = clear_after - empty_after * transmittance
        assert np.allclose(before, after, atol=.025), (before, after, empty, empty_after)
    print(f'{technique} analytic extinction, opaque depth, clipping, selection and persisted placement passed', flush=True)


def color_psnr(a, b, mask=None):
    difference = a - b
    if mask is not None:
        difference = difference[mask]
    return float(-10 * np.log10(max(1e-12, np.mean(difference ** 2)))) if len(difference) else None


def linear_to_srgb(value):
    value = np.clip(value, 0, 1)
    return np.where(value <= .0031308, 12.92 * value, 1.055 * value ** (1 / 2.4) - .055)


def profile(editor):
    rows = [editor.command('neural-performance') for _ in range(3)]
    passes = [p for row in rows for p in row['perf']['passes']
              if p['name'] == 'RadianceFields' and p['active'] and p['gpuTimed']]
    frames = {f['gpuFrameIndex']: f['gpuGraphicsMs'] for row in rows for f in row['perf']['frameHistory'][-10:]
              if f['gpuGraphicsMs'] is not None}
    return {'radiancePassGpuMs': statistics.median(p['gpuMs'] for p in passes) if passes else None,
            'frameGpuMs': statistics.median(frames.values()) if frames else None,
            'deviceLocalBytesSampledMax': max(row['perf']['deviceLocalBytes'] for row in rows),
            'radianceGpuBytesSampledMax': max(row['neuralCaptures'].get('gpuBytes', 0) for row in rows)}


def exercise_benchmark(probe, work, source, technique, revision):
    work.mkdir(parents=True)
    sidecar = source / 'site.json'
    manifest = json.loads(sidecar.read_text(encoding='utf-8'))
    size = manifest['cameras'][0]['width'], manifest['cameras'][0]['height']
    rows = []
    with federation.running_editor(probe, work / 'editor', settings(work, size, technique), revision) as editor:
        federation.wait_operation(editor, 'set-site-frame', **SITE_FRAME)
        state = federation.wait_operation(editor, 'register-neural-capture', path=str(sidecar))
        key = manifest['key']
        field = federation.neural_layer(state, key)
        assert field['kind'] == 'nerf' and field['renderable'], field
        for camera in manifest['cameras']:
            label = camera['id']
            preview_camera(editor, key, label)
            gpu = screenshot(editor, work / f'{label}.exr', size)
            performance = profile(editor)
            editor.command('nerf-reference-backdrop', muted=True)
            backdrop = screenshot(editor, work / f'{label}-backdrop.exr', size)
            editor.command('nerf-reference-backdrop', muted=False)
            with np.load(source / f'{label}-cpu.npz', allow_pickle=False) as oracle:
                expected, alpha = oracle['rgb'], oracle['alpha']
            remaining = backdrop * (1 - alpha[..., None])
            hdr_reference = expected + remaining
            screen = linear_to_srgb(gpu - remaining)
            target = linear_to_srgb(expected)
            covered = alpha >= .95
            with Image.open(source / f'{label}-color.png') as image:
                network = np.array(image.convert('RGB')).astype(np.float32) / 255
            gpu_vs_grid = color_psnr(screen, target)
            hdr_peak = math.log1p(max(float(gpu.max()), float(hdr_reference.max()), 1))
            hdr_psnr = color_psnr(np.log1p(gpu.clip(min=0)) / hdr_peak, np.log1p(hdr_reference.clip(min=0)) / hdr_peak)
            assert gpu_vs_grid > 25 and covered.any(), (label, gpu_vs_grid)
            rows.append({'camera': label, 'coveredFraction95': float(covered.mean()), 'gpuVsCpuGridPsnr': gpu_vs_grid,
                         'hdrCompositeVsCpuGridPsnr': hdr_psnr,
                         'gpuVsSourceModelPsnr': color_psnr(screen, network),
                         'coveredGpuVsSourceModelPsnr': color_psnr(screen, network, covered), **performance})
            Image.fromarray((screen * 255).round().astype(np.uint8)).save(work / f'{label}-gpu.png')
        # A camera behind the volume and facing away must produce no field contribution.
        editor.command('exit-neural-camera')
        editor.command('aim', eye=(0, 0, 2), yaw=-90)
        out_of_capture = center(screenshot(editor, work / 'unsupported-direction.exr', size))
        federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=key, visible=False)
        baseline = center(screenshot(editor, work / 'unsupported-baseline.exr', size))
        assert np.allclose(out_of_capture, baseline, atol=.012), (out_of_capture, baseline)
    report = {'technique': technique, 'scene': manifest['name'], 'views': rows}
    (work / 'gpu-comparison.json').write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(json.dumps(report, indent=2), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--technique', choices=('forward-raster', 'deferred-raster'), default='deferred-raster')
    parser.add_argument('--benchmark', type=Path, action='append', default=[])
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-nerf-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    executable = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    executable = executable.resolve(strict=True)
    exercise_synthetic(executable, work / 'analytic', args.technique, args.expected_revision)
    for benchmark in args.benchmark:
        exercise_benchmark(executable, work / benchmark.name, benchmark.resolve(strict=True),
                           args.technique, args.expected_revision)


if __name__ == '__main__':
    main()
