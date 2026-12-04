"""Verify native BIM elevation framing from an active authored glTF camera.

Build the private request probe from a Visual Studio Developer Shell with a
completed Ninja Release renderer build. Set CONTAINER_RUN_GPU_BIM_ELEVATION=1
before running. The probe calls the same handler as the Right elevation button.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
import bim_bcf_section_viewpoint_runtime_regression as bcf
import bim_service_routes_runtime_regression as routes
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command
from keyboard_review_windows_runtime_regression import compile_copy, replace_once, split_windows_tool
from review_project_windows_runtime_regression import release_ninja


ATTESTATION = 'Test replay queued native Right elevation at ImGui frame 5'
PRESENTATION_TRACE = 'Test elevation presentation'
LOCK_ALIGN_ENV = 'CONTAINER_TEST_BIM_ELEVATION_LOCK_ALIGN'
OPT_IN = 'CONTAINER_RUN_GPU_BIM_ELEVATION'
SAMPLES = {3: 'before', 25: 'after-routes-off', 31: 'after-routes-on'}
ENDPOINTS = [point for segment in (routes.WATER, routes.CABLE, routes.UPPER) for point in segment]
LOCK_NAME = 'Authored elevation replay lock'


def build_probe(build, stage):
    stage.mkdir(parents=True, exist_ok=False)
    source = ROOT / 'src/utility/GuiManager.cpp'
    code = source.read_text(encoding='utf-8')
    code = replace_once(code, '#include <imgui_stdlib.h>', '#include <imgui_stdlib.h>\n#include <cstdio>\n#include <cstdlib>')
    tree = '    if (ImGui::TreeNode("BIM")) {'
    code = replace_once(code, tree, '    ImGui::SetNextItemOpen(true, ImGuiCond_Always);\n' + tree)
    anchor = '      if (ImGui::TreeNode("BIM Elevation View")) {'
    code = replace_once(code, anchor, '\n'.join((
        '      if (ImGui::GetFrameCount() == 5) {',
        f'        if (std::getenv("{LOCK_ALIGN_ENV}")) bimElevationViewState_.syncSectionPlaneToView = true;',
        '        bimElevationViewState_.useDepthTestedLines = false;',
        '        requestElevationView(CameraViewPreset::Right);',
        f'        std::fputs("{ATTESTATION}\\n", stderr);',
        '      }',
        '      if (ImGui::GetFrameCount() == 3 || ImGui::GetFrameCount() == 25) {',
        f'        std::fprintf(stderr, "{PRESENTATION_TRACE} %d %d %d %d %d %.9g %.9g %.9g\\n",',
        '                     ImGui::GetFrameCount(), static_cast<int>(appliedBimElevationStyle_),',
        '                     static_cast<int>(wireframeSettings_.enabled), static_cast<int>(wireframeSettings_.depthTest),',
        '                     static_cast<int>(sectionPlaneState_.enabled),',
        '                     sectionPlaneState_.normal.x, sectionPlaneState_.normal.y, sectionPlaneState_.normal.z);',
        '      }',
        anchor,
    )))
    ninja = release_ninja(build)
    obj = compile_copy(ninja, build, stage, source, code,
                       'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj')
    for dll in build.glob('*.dll'):
        shutil.copy2(dll, stage / dll.name)
    for name in ('spv_shaders', 'materials', 'hdr'):
        shutil.copytree(build / name, stage / name)

    # Keep both the executable and its compile/link outputs outside the shared build.
    rule = 'CXX_EXECUTABLE_LINKER__VulkanSceneRenderer_Release'
    entries = json.loads(subprocess.check_output([ninja, '-t', 'compdb', '-x', rule], cwd=build, text=True))
    command = next(row['command'] for row in entries if row['output'] == 'VulkanSceneRenderer.exe')
    linker, flags = split_windows_tool(command.split(' -- ', 1)[1])
    flags = flags.split(' && ', 1)[0]
    exe = stage / 'VulkanSceneRenderer-elevation-request-probe.exe'
    for setting, path in {'out': exe, 'pdb': stage / 'probe.pdb', 'implib': stage / 'probe.lib'}.items():
        flags, count = re.subn(rf'/{setting}:(?:"[^"]*"|\S+)', lambda _: f'/{setting}:"{path}"', flags, flags=re.I)
        assert count == 1, f'Missing {setting} in the Release link command'
    response = stage / 'link.rsp'
    response.write_text(f'"{obj}" {flags} /MANIFEST:EMBED\n', encoding='utf-8')
    subprocess.run([linker, '@' + str(response)], check=True, cwd=build)
    identity = build / 'release_identity/Release/renderer.json'
    bcf.save(stage / 'source-provenance.json', {
        'source': str(source), 'sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
        'probeSha256': hashlib.sha256(exe.read_bytes()).hexdigest(),
        'stockRenderer': json.loads(identity.read_bytes()) if identity.is_file() else None,
    })
    print(exe, flush=True)


def fixture(output):
    model, camera = output / 'service-routes.ifc', output / 'authored-camera.gltf'
    routes.write_ifc(model)
    routes.write_camera(camera)
    asset = json.loads(camera.read_bytes())
    asset['nodes'][1]['translation'][0] = 100.
    bcf.save(camera, asset)
    return model, camera


def run_case(renderer, layer_dir, output, model, camera, technique, source):
    output.mkdir()
    seq, image = output / 'sequence.json', output / 'viewport.png'
    events = {1: {'bimServiceRoutes': routes.routes(enabled=False)}, 27: {'bimServiceRoutes': routes.routes()}}
    uses_setup = source in ('locked', 'viewport-setup')
    if uses_setup:
        events[1]['renderSetup'] = {'action': 'capture', 'name': LOCK_NAME}
        events[2] = {'renderSetup': {'action': 'activate', 'name': LOCK_NAME}}
    bcf.save(seq, {'schemaVersion': 1, 'frames': max(SAMPLES), 'sampleFrames': list(SAMPLES),
                   'events': [dict(frame=frame, **value) for frame, value in sorted(events.items())]})
    command = capture_command(renderer, camera, seq, image, technique)
    command.remove('--no-ui')
    for key, values in (('--width', [960]), ('--height', [720]), ('--camera-position', [8, 6, 10]),
                        ('--camera-target', [0, 2, 0])):
        start = command.index(key) + 1
        command[start:start + len(values)] = list(map(str, values))
    command.extend(('--bim-model', str(model), '--bim-import-scale', '1', '--tone-map', 'neutral',
                    '--editor-layout', str(output / 'imgui.ini'), '--asset-cache-dir', str(output / 'cache'),
                    '--review-recovery-dir', str(output / 'recovery')))
    if source in ('authored', 'locked'):
        command.extend(('--gltf-camera-node', '1'))
    if uses_setup:
        command[command.index('--display-mode') + 1] = 'overview'
    bcf.save(output / 'command.json', command)
    validation, layer_receipt = bcf.layer_files(layer_dir, bcf.VALIDATION)
    layer_env = bcf.layer_environment(output, {}, layer_dir, None)
    layer_env.pop(LOCK_ALIGN_ENV, None)
    if source == 'locked':
        layer_env[LOCK_ALIGN_ENV] = '1'
    with (output / 'renderer.log').open('w', encoding='utf-8') as log:
        child = subprocess.run(command, cwd=renderer.parent, env=layer_env, stdout=log, stderr=subprocess.STDOUT,
                               timeout=150, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    log = (output / 'renderer.log').read_text(encoding='utf-8', errors='replace')
    assert child.returncode == 0 and not validation_log_error(log), output
    bcf.verify_layers(log, validation, None)
    assert log.count(ATTESTATION) == 1, f'The native GUI request did not fire exactly once: {output}'
    display = {}
    for line in log.splitlines():
        if line.startswith(PRESENTATION_TRACE + ' '):
            frame, style, wireframe, depth, cut, *normal = line.removeprefix(PRESENTATION_TRACE + ' ').split()
            display[int(frame)] = {'style': int(style), 'wireframe': bool(int(wireframe)), 'depthTest': bool(int(depth)),
                                   'sectionEnabled': bool(int(cut)), 'sectionNormal': [float(axis) for axis in normal]}
    assert set(display) == {3, 25}, f'Missing elevation presentation observations: {output}'
    phases, pixels = {}, {}
    for frame, name in SAMPLES.items():
        path = bcf.sample_path(image, frame, max(SAMPLES))
        state = json.loads(path.with_suffix('.telemetry.json').read_bytes())
        receipt = json.loads(Path(str(path) + '.capture.json').read_bytes())
        assert state['technique'] == technique and state['validationEnabled'], state['technique']
        assert Path(state['scene']['auxiliary']).resolve() == model and Path(state['scene']['primary']).resolve() == camera
        assert receipt['source'] == 'viewport' and not receipt['includesUi']
        with Image.open(path) as png:
            pixels[name] = np.asarray(png.convert('RGB'), dtype=np.int16)
        matrix = np.asarray(state['camera']['unjitteredViewProjColumns']).T
        inventory = state['gltfCameraAuthoring']
        assert not inventory['truncated'] and len(inventory['authored']) == 1 and len(inventory['cameras']) == 2, inventory
        camera_sources = {key: inventory[key] for key in ('asset', 'revision', 'publications', 'authored', 'evaluated', 'rests')}
        phases[name] = {'image': str(path), 'build': receipt['build'], 'matrix': matrix.tolist(),
                        'position': state['camera']['position'], 'authoredCamera': state['gltfAnimation']['selectedCameraNode'],
                        'cameraSources': camera_sources,
                        'renderSetup': state['renderSetup']['active'], 'setupDiagnostic': state['renderSetup']['diagnostic'],
                        'gui': state['gui'], 'routeTelemetry': receipt['bim']['serviceRoutes'],
                        'endpointsClip': [(matrix @ [*point, 1.]).tolist() for point in ENDPOINTS]}
    first, after, final = (phases[name] for name in SAMPLES.values())
    assert first['cameraSources'] == after['cameraSources'] == final['cameraSources'], 'Elevation changed the authored camera source'
    assert after['matrix'] == final['matrix'], output
    assert not after['routeTelemetry']['enabled'] and final['routeTelemetry']['enabled'], final['routeTelemetry']
    assert [final['routeTelemetry'][key] for key in ('plumbingSegments', 'electricalSegments')] == [2, 1]
    strokes = [int(routes.stroke_mask(pixels['after-routes-off'], pixels['after-routes-on'], kind).sum())
               for kind in ('plumbing', 'electrical')]
    proof = {'technique': technique, 'source': source, 'validationLayer': layer_receipt, 'changedRoutePixels': strokes,
             'presentation': display, 'captureOperation': ATTESTATION,
             'allEndpointsVisible': all(abs(x) < 1 and abs(y) < 1 and 0 <= z <= 1 and w == 1
                                        for x, y, z, w in final['endpointsClip']), 'captures': phases}
    bcf.save(output / 'results.json', proof)
    return proof


def run_witness(args):
    args.output.mkdir(parents=True, exist_ok=False)
    model, camera = fixture(args.output)
    input_hashes = {path.name: hashlib.sha256(path.read_bytes()).hexdigest() for path in (model, camera)}
    techniques = args.technique or ('forward-raster', 'deferred-raster')
    for technique in techniques:
        result = args.output / technique
        result.mkdir()
        authored = run_case(args.renderer, args.validation, result / 'authored', model, camera, technique, 'authored')
        control = run_case(args.renderer, args.validation, result / 'control', model, camera, technique, 'viewport-control')
        before, after = (authored['captures'][name] for name in ('before', 'after-routes-on'))
        reference = control['captures']['after-routes-on']
        assert before['authoredCamera'] == 1 and before['position'] == [100., 2., 8.], before
        assert control['allEndpointsVisible'] and min(control['changedRoutePixels']) > 40 and reference['authoredCamera'] == -1
        assert 'Applied BIM Right elevation' in after['gui']['status'] and 'Applied BIM Right elevation' in reference['gui']['status']
        row = reference['matrix'][0]
        assert abs(row[0]) < 1e-5 and row[2] < 0 and reference['matrix'][3] == [0., 0., 0., 1.], reference
        if args.baseline:
            assert after['authoredCamera'] == 1 and after['matrix'] == before['matrix'], after
            assert not authored['allEndpointsVisible'] and authored['changedRoutePixels'] == [0, 0], authored
        else:
            assert after['authoredCamera'] == -1 and after['matrix'] == reference['matrix'], after
            assert authored['allEndpointsVisible'] and authored['changedRoutePixels'] == control['changedRoutePixels'], authored
        for case in (authored, control):
            assert case['presentation'][3]['depthTest'] and not case['presentation'][25]['depthTest'], case['presentation']
        if not args.baseline and technique == techniques[0]:
            lock = run_case(args.renderer, args.validation, result / 'locked', model, camera, technique, 'locked')
            prior, current = (lock['captures'][name] for name in ('before', 'after-routes-on'))
            assert prior['renderSetup'] == current['renderSetup'] == LOCK_NAME and current['authoredCamera'] == 1, current
            assert prior['matrix'] == current['matrix'] and prior['gui']['displayMode'] == current['gui']['displayMode'], current
            assert lock['presentation'][3] == lock['presentation'][25], 'Blocked request changed technical style or the section plane'
            message = f"{current['gui']['status']} {current['setupDiagnostic']}".lower()
            assert 'deactivate the render setup before applying a bim elevation' in message, current
            viewport_setup = run_case(args.renderer, args.validation, result / 'viewport-setup', model, camera, technique, 'viewport-setup')
            viewport_locked = viewport_setup['captures']['after-routes-on']
            assert viewport_locked['renderSetup'] == LOCK_NAME and viewport_locked['authoredCamera'] == -1, viewport_locked
            assert viewport_locked['matrix'] == reference['matrix'] and viewport_setup['allEndpointsVisible'], viewport_locked
            assert 'Applied BIM Right elevation' in viewport_locked['gui']['status'], viewport_locked
        print(result, flush=True)
    assert all(hashlib.sha256(path.read_bytes()).hexdigest() == input_hashes[path.name] for path in (model, camera))
    bcf.save(args.output / 'inputs.json', input_hashes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest='operation', required=True)
    build = modes.add_parser('build')
    build.add_argument('--build', type=Path, required=True)
    build.add_argument('--stage', type=Path, required=True)
    run = modes.add_parser('run')
    for flag in ('renderer', 'validation', 'output'):
        run.add_argument('--' + flag, type=lambda s: Path(s).resolve(), required=True)
    run.add_argument('--technique', choices=('forward-raster', 'deferred-raster'), action='append')
    run.add_argument('--baseline', action='store_true')
    args = parser.parse_args()
    if args.operation == 'build':
        build_probe(args.build.resolve(strict=True), args.stage.resolve())
    else:
        if os.environ.get(OPT_IN) != '1':
            print(f'SKIP: set {OPT_IN}=1 to run GPU captures')
            return 77
        run_witness(args)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
