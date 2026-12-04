"""Exercise viewport navigation and Scene Hierarchy Focus with authored cameras.

Build the private navigation probe from a Visual Studio Developer Shell with a
completed Ninja Release renderer build. Requests call the same callbacks as the
compass without sending operating-system input. Set CONTAINER_RUN_GPU_AUTHORED_NAVIGATION=1 to run.
"""

import argparse
import json
import math
import os
from pathlib import Path
import subprocess

import bim_bcf_section_viewpoint_runtime_regression as bcf
from display_capture_test_support import validation_log_error
from frame_resource_initialization_runtime_regression import capture_command
from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, digest, link_probe, release_ninja


OPT_IN = 'CONTAINER_RUN_GPU_AUTHORED_NAVIGATION'
HIERARCHY_LANE = 'CONTAINER_TEST_AUTHORED_HIERARCHY_FOCUS'
TRACE = 'Test compass observation'
INVOKED = 'Test compass callback'
PERSPECTIVE = 4
ORTHOGRAPHIC = 5
EYE = [100., 2., 8.]
ROLL = math.radians(23.)
NEAR = .2
FAR = 350.
SETUP = 'Authored compass lock'
LOCKED = 'Deactivate the render setup before navigating the viewport.'
SAMPLES = {
    3: 'viewport-initial', 21: 'viewport-right', 27: 'viewport-orthographic', 31: 'viewport-perspective',
    35: 'authored-orthographic', 40: 'converted-perspective',
    44: 'authored-perspective', 49: 'converted-orthographic',
    53: 'authored-before-right', 71: 'authored-right',
    77: 'locked-initial', 81: 'locked-right', 85: 'locked-projection', 92: 'unlocked-viewport',
    98: 'before-frame-selection', 99: 'ctrl-f', 100: 'after-frame-selection',
    102: 'before-home', 103: 'after-home',
}
ACTIONS = {5: 'Right', 23: 'Orthographic', 29: 'Perspective', 37: 'Perspective', 46: 'Orthographic',
           55: 'Right', 79: 'Right', 83: 'Perspective'}
KEY_ACTIONS = ['Test viewport keyboard 99 Ctrl+F', 'Test viewport keyboard 100 F', 'Test viewport keyboard 103 Home']
HIERARCHY_SIZE = (1440, 1000)
PICK_A = [HIERARCHY_SIZE[0] // 2, HIERARCHY_SIZE[1] // 2]
ANCHOR_B_CENTER = (4., 1.0625, -2.)
HIERARCHY_SETUP = 'Authored hierarchy lock'
HIERARCHY_SAMPLES = {
    10: 'picked-a', 14: 'viewport-focus-b', 20: 'locked', 23: 'locked-row-c', 27: 'locked-focus-b',
    31: 'unlocked', 35: 'authored-focus-b', 39: 'authored-before-f', 43: 'authored-after-f',
}
HIERARCHY_ACTIONS = {12: ('Focus', 'Anchor B'), 21: ('Select', 'Anchor C'),
                     25: ('Focus', 'Anchor B'), 33: ('Focus', 'Anchor B')}


def build_keyboard_probe(ninja, build, work):
    unit = REPO / 'src/app/Application.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, '#include <fstream>', '#include <cstdio>\n#include <cstdlib>\n#include <fstream>')
    anchor = '    renderer_->processInput(captureSampleSeries ? 0.0f : fixedDt, useLiveViewportInput);'
    code = replace_once(code, anchor, r'''    const bool hierarchy = std::getenv("CONTAINER_TEST_AUTHORED_HIERARCHY_FOCUS") != nullptr;
    const bool chord = !hierarchy && frameNumber == 99;
    const int key = (chord || frameNumber == (hierarchy ? 41 : 100)) ? GLFW_KEY_F
                  : frameNumber == 103 ? GLFW_KEY_HOME : GLFW_KEY_UNKNOWN;
    if (key != GLFW_KEY_UNKNOWN && inputManager_) {
      inputManager_->handleWindowFocus(true);
      if (chord) inputManager_->handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_PRESS);
      inputManager_->handleKey(key, GLFW_PRESS);
      inputManager_->handleKey(key, GLFW_RELEASE);
      if (chord) inputManager_->handleKey(GLFW_KEY_LEFT_CONTROL, GLFW_RELEASE);
      std::fprintf(stderr, "Test viewport keyboard %u %s\n", frameNumber,
                   chord ? "Ctrl+F" : key == GLFW_KEY_F ? "F" : "Home");
    }
    renderer_->processInput(captureSampleSeries ? 0.0f : fixedDt,
                            useLiveViewportInput || key != GLFW_KEY_UNKNOWN);''')
    return compile_copy(ninja, build, work, unit, code, 'src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj')


def instrument_hierarchy(code):
    anchor = '  const auto requestEngine = [&](const RenderEngineOption& option) {'
    code = replace_once(code, anchor, f'''  if (std::getenv("{HIERARCHY_LANE}") && ImGui::GetFrameCount() == 3)
    navigate(ControlsSection::Hierarchy);
''' + anchor)
    anchor = '  hierarchyCache.refresh(sceneGraph);\n  if (actions.beginInlineRename'
    code = replace_once(code, anchor, f'''  hierarchyCache.refresh(sceneGraph);
  if (std::getenv("{HIERARCHY_LANE}")) {{
    for (uint32_t index = 0; index < sceneGraph.nodeCount(); ++index) {{
      const auto* entry = sceneGraph.getNode(index);
      if (entry && (entry->name == "Scene Root" || entry->name == "Measurement frame"))
        hierarchyCache.setExpanded(index, true);
    }}
    hierarchyCache.refresh(sceneGraph);
  }}
  if (actions.beginInlineRename''')
    anchor = '  if (ImGui::IsItemClicked(ImGuiMouseButton_Left) &&\n      !ImGui::IsItemToggledOpen() && actions.selectSceneNode != nullptr) {'
    code = replace_once(code, anchor, f'''  const bool hierarchy = std::getenv("{HIERARCHY_LANE}") != nullptr;
  const int probeFrame = ImGui::GetFrameCount();
  const bool probeSelect = hierarchy && probeFrame == 21 && node->name == "Anchor C";
  if ((ImGui::IsItemClicked(ImGuiMouseButton_Left) || probeSelect) &&
      !ImGui::IsItemToggledOpen() && actions.selectSceneNode != nullptr) {{
    if (probeSelect)
      std::fprintf(stderr, "Test hierarchy widget %d Select %u %s\\n", probeFrame, nodeIndex, node->name.c_str());''')
    anchor = '  if (ImGui::SmallButton("Focus##SceneHierarchyFocus") &&\n      actions.focusSceneNode != nullptr) {'
    return replace_once(code, anchor, '''  const bool probeFocus = hierarchy && (probeFrame == 12 || probeFrame == 25 || probeFrame == 33) &&
      node->name == "Anchor B";
  if ((ImGui::SmallButton("Focus##SceneHierarchyFocus") || probeFocus) && actions.focusSceneNode != nullptr) {
    if (probeFocus)
      std::fprintf(stderr, "Test hierarchy widget %d Focus %u %s\\n", probeFrame, nodeIndex, node->name.c_str());''')


def build_probe(build, work):
    work.mkdir(parents=True, exist_ok=False)
    unit = REPO / 'src/utility/GuiManager.cpp'
    code = unit.read_text(encoding='utf-8')
    code = replace_once(code, '#include <imgui_stdlib.h>', '#include <imgui_stdlib.h>\n#include <cstdio>\n#include <cstdlib>')
    code = instrument_hierarchy(code)
    probe = ['    const int testFrame = ImGui::GetFrameCount();',
             f'    const bool hierarchy = std::getenv("{HIERARCHY_LANE}") != nullptr;']
    for frame, action in ACTIONS.items():
        if action == 'Right':
            guard = 'setViewPreset'
            invoke = 'setViewPreset(CameraViewPreset::Right);'
        else:
            guard = ('orthographic' if action == 'Perspective' else '!orthographic') + ' && setProjectionMode'
            invoke = f'setProjectionMode(CameraProjectionMode::{action});'
        probe.extend([f'    if (!hierarchy && testFrame == {frame} && {guard}) {{', f'      {invoke}',
                      f'      std::fprintf(stderr, "{INVOKED} %d {action}\\n", testFrame);', '    }'])
    ordinary_frames = ' || '.join(f'testFrame == {frame}' for frame in SAMPLES)
    focus_frames = ' || '.join(f'testFrame == {frame}' for frame in HIERARCHY_SAMPLES)
    at_sample = f'hierarchy ? ({focus_frames}) : ({ordinary_frames})'
    probe.extend((f'    if ({at_sample}) {{',
                  f'      std::fprintf(stderr, "{TRACE} %d %d %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\\n",',
                  '                   testFrame, static_cast<int>(orthographic),',
                  '                   state.cameraForward.x, state.cameraForward.y, state.cameraForward.z,',
                  '                   state.cameraUp.x, state.cameraUp.y, state.cameraUp.z,',
                  '                   state.cameraRight.x, state.cameraRight.y, state.cameraRight.z);', '    }'))
    anchor = '        state.projectionMode == CameraProjectionMode::Orthographic;'
    code = replace_once(code, anchor, anchor + '\n' + '\n'.join(probe))
    ninja = release_ninja(build)
    obj = compile_copy(ninja, build, work, unit, code, 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj')
    return link_probe(ninja, build, work, [obj, build_keyboard_probe(ninja, build, work)])


def fixture(destination):
    asset = json.loads((REPO / 'tests/fixtures/measurement/ruler-metres.gltf').read_bytes())
    assert len(asset['nodes']) == PERSPECTIVE
    # Both authored cameras roll clockwise in the image and have non-window aspects.
    common = {'znear': NEAR, 'zfar': FAR}
    asset['cameras'] = [
        {'type': 'perspective', 'perspective': {**common, 'aspectRatio': 1.65, 'yfov': math.radians(55.)}},
        {'type': 'orthographic', 'orthographic': {**common, 'xmag': 4.5, 'ymag': 3.}},
    ]
    rotation = [0., 0., math.sin(ROLL / 2.), math.cos(ROLL / 2.)]
    for index, name in enumerate(('Authored perspective', 'Authored orthographic')):
        asset['nodes'].append({'name': name, 'translation': EYE, 'rotation': rotation, 'camera': index})
    asset['scenes'][0]['nodes'].extend((PERSPECTIVE, ORTHOGRAPHIC))
    bcf.save(destination, asset)


def write_sequence(path, *, hierarchy=False):
    if hierarchy:
        events = {
            8: {'viewportPointer': {'action': 'select', 'pixel': PICK_A}},
            10: {'depthProbe': PICK_A},
            16: {'cameraSelection': {'sourceNode': PERSPECTIVE}},
            18: {'renderSetup': {'action': 'capture', 'name': HIERARCHY_SETUP}},
            19: {'renderSetup': {'action': 'activate', 'name': HIERARCHY_SETUP}},
            29: {'renderSetup': {'action': 'deactivate'}},
            37: {'cameraSelection': {'sourceNode': PERSPECTIVE}},
        }
        bcf.save(path, {'schemaVersion': 1, 'frames': max(HIERARCHY_SAMPLES), 'sampleFrames': list(HIERARCHY_SAMPLES),
                        'events': [dict(frame=frame, **value) for frame, value in events.items()]})
        return
    # Home tests a source selected in the immediately preceding GUI frame.
    selections = {33: ORTHOGRAPHIC, 42: PERSPECTIVE, 51: PERSPECTIVE, 73: ORTHOGRAPHIC,
                  96: PERSPECTIVE, 102: ORTHOGRAPHIC}
    events = {frame: {'cameraSelection': {'sourceNode': source}} for frame, source in selections.items()}
    for frame, action in ((74, 'capture'), (75, 'activate')):
        events[frame] = {'renderSetup': {'action': action, 'name': SETUP}}
    events[87] = {'renderSetup': {'action': 'deactivate'}}
    events[89] = {'cameraSelection': {'viewport': True}}
    bcf.save(path, {'schemaVersion': 1, 'frames': max(SAMPLES), 'sampleFrames': list(SAMPLES),
                    'events': [dict(frame=frame, **value) for frame, value in sorted(events.items())]})


def read_trace(log, *, hierarchy=False):
    keys = ['Test viewport keyboard 41 F'] if hierarchy else KEY_ACTIONS
    assert [line for line in log.splitlines() if line.startswith('Test viewport keyboard ')] == keys
    actions, observations = {}, {}
    for line in log.splitlines():
        if line.startswith(INVOKED + ' '):
            raw_frame, action = line.removeprefix(INVOKED + ' ').split()
            frame = int(raw_frame)
            assert frame not in actions, line
            actions[frame] = action
        if line.startswith(TRACE + ' '):
            raw_frame, lens, *values = line.removeprefix(TRACE + ' ').split()
            frame = int(raw_frame)
            assert frame not in observations, line
            basis = list(map(float, values))
            observations[frame] = {'orthographic': bool(int(lens)), 'forward': basis[:3], 'up': basis[3:6], 'right': basis[6:]}
    assert actions == ({} if hierarchy else ACTIONS), actions
    assert observations.keys() == (HIERARCHY_SAMPLES if hierarchy else SAMPLES).keys(), observations
    return observations


def read_hierarchy_actions(log):
    rows = {}
    prefix = 'Test hierarchy widget '
    for line in log.splitlines():
        if line.startswith(prefix):
            raw_frame, action, node, name = line.removeprefix(prefix).split(' ', 3)
            frame = int(raw_frame)
            assert frame not in rows, line
            rows[frame] = {'action': action, 'node': int(node), 'name': name}
    assert {frame: (row['action'], row['name']) for frame, row in rows.items()} == HIERARCHY_ACTIONS, rows
    return rows


def collect(image, trace, technique, model, expected_revision, *, hierarchy=False):
    phases = {}
    samples = HIERARCHY_SAMPLES if hierarchy else SAMPLES
    for frame, label in samples.items():
        path = bcf.sample_path(image, frame, max(samples))
        state = json.loads(path.with_suffix('.telemetry.json').read_bytes())
        receipt = json.loads(path.with_suffix('.png.capture.json').read_bytes())
        assert state['technique'] == technique and state['validationEnabled'] and receipt['source'] == 'viewport', receipt
        assert Path(state['scene']['primary']).resolve() == model, state['scene']
        assert receipt['build']['configuration'] == 'Release', receipt['build']
        if expected_revision:
            actual = receipt['build']['revision']
            assert actual.startswith(expected_revision) and not actual.endswith('-dirty'), receipt['build']
        source = state['gltfCameraAuthoring']
        assert not source['truncated'] and len(source['authored']) == len(source['cameras']) == 2, source
        matrix = state['camera']['unjitteredViewProjColumns']
        phase = {'camera': state['camera']['position'], 'matrix': matrix,
                 'orthographic': [column[3] for column in matrix] == [0., 0., 0., 1.],
                 'authored': source['selectedSourceNode'], 'status': state['gui']['status'],
                 'inventory': {key: source[key] for key in ('asset', 'revision', 'publications', 'authored', 'evaluated', 'rests')},
                 'selection': [state['gui']['selectedMeshNodeId'], state['gui']['selectedBimObjectIndex']],
                 'renderSetup': state['renderSetup']['active'], 'compass': trace[frame], 'build': receipt['build'], 'image': str(path)}
        assert phase['orthographic'] == phase['compass']['orthographic'], (label, phase)
        if 'depthProbe' in state:
            phase['depthProbe'] = state['depthProbe']
        phases[label] = phase
    first = next(iter(phases.values()))['inventory']
    assert all(phase['inventory'] == first for phase in phases.values()), 'Viewport navigation modified the authored camera source'
    return phases


def project(matrix, point):
    xyz1 = (*point, 1.)
    x, y, z, w = (sum(matrix[c][r] * xyz1[c] for c in range(4)) for r in range(4))
    assert w > 0 and math.isfinite(w), (point, w)
    return [x / w, y / w, z / w]


def assert_close(actual, expected, tolerance=2.e-5):
    assert all(math.isclose(a, b, rel_tol=0., abs_tol=tolerance)
               for a, b in zip(actual, expected, strict=True)), (actual, expected)


def verify_conversion(before, after, source_node, orthographic):
    assert before['authored'] == source_node and before['orthographic'] != orthographic, before
    assert after['authored'] == -1 and after['orthographic'] == orthographic, after
    for phase in (before, after):
        assert_close(phase['camera'], EYE)
        assert_close(phase['compass']['forward'], [0., 0., -1.])
        assert_close(phase['compass']['right'], [math.cos(ROLL), math.sin(ROLL), 0.])
        assert_close(phase['compass']['up'], [-math.sin(ROLL), math.cos(ROLL), 0.])
        assert_close([project(phase['matrix'], (100., 2., 8. - clip))[2] for clip in (NEAR, FAR)], [1., 0.])
    # The ruler scene's geometry is on Z=-2. The conversion retains its image scale
    # in both axes at that plane, including each camera's authored fixed aspect.
    for witness in ((100., 2., -2.), (101., 2., -2.), (100., 3., -2.)):
        assert_close(project(after['matrix'], witness)[:2], project(before['matrix'], witness)[:2])


def verify(phases):
    initial, right = (phases[label] for label in ('viewport-initial', 'viewport-right'))
    assert initial['authored'] == right['authored'] == -1 and initial['matrix'] != right['matrix']
    assert_close(right['compass']['forward'], [-1., 0., 0.])
    assert phases['viewport-orthographic']['orthographic'] and not phases['viewport-perspective']['orthographic']
    verify_conversion(phases['authored-orthographic'], phases['converted-perspective'], ORTHOGRAPHIC, False)
    verify_conversion(phases['authored-perspective'], phases['converted-orthographic'], PERSPECTIVE, True)
    authored, turned = (phases[label] for label in ('authored-before-right', 'authored-right'))
    assert authored['authored'] == PERSPECTIVE and turned['authored'] == -1 and not turned['orthographic']
    assert turned['camera'][0] > 80. and turned['camera'] != authored['camera'], turned
    assert_close(turned['compass']['forward'], [-1., 0., 0.])
    locked = phases['locked-initial']
    assert locked['authored'] == ORTHOGRAPHIC and locked['orthographic'] and locked['renderSetup'] == SETUP, locked
    for label in ('locked-right', 'locked-projection'):
        snapshot = phases[label]
        assert snapshot['status'] == LOCKED, snapshot
        for key in ('authored', 'camera', 'matrix', 'renderSetup', 'compass'):
            assert snapshot[key] == locked[key], (label, key, locked, snapshot)
    unlocked = phases['unlocked-viewport']
    assert unlocked['renderSetup'] is None and unlocked['authored'] == -1, unlocked
    assert unlocked['matrix'] == turned['matrix'], unlocked

    before_f, chord = (phases[label] for label in ('before-frame-selection', 'ctrl-f'))
    assert before_f['authored'] == chord['authored'] == PERSPECTIVE and chord['matrix'] == before_f['matrix'], chord
    assert chord['selection'] == before_f['selection'] and chord['status'] != 'Camera framed selection', chord
    before_home = phases['before-home']
    assert before_home['authored'] == ORTHOGRAPHIC, before_home
    assert before_home['compass'] == phases['authored-orthographic']['compass'], before_home
    for before_label, after_label, status in (
            ('before-frame-selection', 'after-frame-selection', 'Camera framed selection'),
            ('before-home', 'after-home', 'Camera reset to scene bounds')):
        before, after = phases[before_label], phases[after_label]
        assert after['authored'] == -1 and after['matrix'] != before['matrix'] and after['status'] == status, after
        assert after['selection'] == before['selection'], after


def verify_hierarchy(phases, widgets):
    a = phases['picked-a']
    probe = a['depthProbe']
    assert probe['pixel'] == PICK_A and 0. < probe['opaque'] < 1., probe
    for route in ('cpu', 'gpu'):
        selected = probe['sceneInteraction'][route]['selection']
        assert (selected['sourceNode'], selected['name'], selected['graphNode']) == (1, 'Anchor A', a['selection'][0]), probe
    assert probe['sceneInteraction']['rawGpuId'] > 0 and a['authored'] == -1, a
    b = widgets[12]['node']
    c = widgets[21]['node']
    assert widgets[25]['node'] == widgets[33]['node'] == b and len({a['selection'][0], b, c}) == 3, widgets

    def assert_centered_b(phase):
        x, y, depth = project(phase['matrix'], ANCHOR_B_CENTER)
        assert_close([x, y], [0., 0.])
        assert 0. < depth < 1., (depth, phase)

    viewport = phases['viewport-focus-b']
    assert viewport['authored'] == -1 and viewport['selection'] == [b, -1], viewport
    assert viewport['matrix'] != a['matrix'] and viewport['status'] == f'Focused scene node {b}', viewport
    assert_centered_b(viewport)

    locked, row, refused = (phases[label] for label in ('locked', 'locked-row-c', 'locked-focus-b'))
    assert locked['authored'] == PERSPECTIVE and locked['renderSetup'] == HIERARCHY_SETUP, locked
    assert locked['selection'] == [b, -1] and row['selection'] == refused['selection'] == [c, -1], (locked, row, refused)
    assert row['status'] == f'Selected node {c}' and refused['status'] == LOCKED, (row, refused)
    for key in ('authored', 'camera', 'matrix', 'renderSetup', 'compass'):
        assert locked[key] == row[key] == refused[key], (key, locked, row, refused)

    unlocked, focused = (phases[label] for label in ('unlocked', 'authored-focus-b'))
    assert unlocked['renderSetup'] is None and unlocked['authored'] == PERSPECTIVE, unlocked
    assert focused['authored'] == -1 and focused['selection'] == [b, -1], focused
    assert focused['status'] == f'Focused scene node {b}' and focused['matrix'] != unlocked['matrix'], focused
    assert_centered_b(focused)

    before_f, after_f = (phases[label] for label in ('authored-before-f', 'authored-after-f'))
    assert before_f['authored'] == PERSPECTIVE and after_f['authored'] == -1, (before_f, after_f)
    assert before_f['selection'] == after_f['selection'] == [b, -1], (before_f, after_f)
    assert after_f['status'] == 'Camera framed selection', after_f
    assert_centered_b(after_f)
    assert_close(focused['camera'], after_f['camera'])
    for button_column, keyboard_column in zip(focused['matrix'], after_f['matrix'], strict=True):
        assert_close(button_column, keyboard_column)


def exercise_lane(renderer, validation, work, technique, model, layer, layer_receipt, expected_revision, *, hierarchy):
    work.mkdir()
    image, sequence = work / 'viewport.png', work / 'sequence.json'
    write_sequence(sequence, hierarchy=hierarchy)
    command = capture_command(renderer, model, sequence, image, technique)
    command.remove('--no-ui')
    width, height = HIERARCHY_SIZE if hierarchy else (960, 720)
    eye = ['1', '1', '8'] if hierarchy else ['1', '3', '8']
    target = ['1', '1', '-2'] if hierarchy else ['2', '1', '-2']
    for key, values in (('--width', [str(width)]), ('--height', [str(height)]),
                        ('--camera-position', eye), ('--camera-target', target)):
        first = command.index(key) + 1
        command[first:first + len(values)] = values
    command.extend(('--editor-layout', str(work / 'imgui.ini'), '--asset-cache-dir', str(work / 'cache'),
                    '--review-recovery-dir', str(work / 'recovery')))
    bcf.save(work / 'command.json', command)
    environment = bcf.layer_environment(work, {}, validation, None)
    if hierarchy:
        environment[HIERARCHY_LANE] = '1'
    else:
        environment.pop(HIERARCHY_LANE, None)
    logfile = work / 'renderer.log'
    with logfile.open('w', encoding='utf-8') as log:
        child = subprocess.run(command, cwd=renderer.parent, env=environment,
                               stdout=log, stderr=subprocess.STDOUT, timeout=180,
                               creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    log = logfile.read_text(encoding='utf-8', errors='replace')
    assert child.returncode == 0 and not validation_log_error(log), logfile
    bcf.verify_layers(log, layer, None)
    trace = read_trace(log, hierarchy=hierarchy)
    phases = collect(image, trace, technique, model, expected_revision, hierarchy=hierarchy)
    widgets = read_hierarchy_actions(log) if hierarchy else {}
    receipt = {'technique': technique, 'validationLayer': layer_receipt, 'phases': phases}
    if hierarchy:
        receipt['hierarchyWidgets'] = widgets
    bcf.save(work / 'results.json', receipt)
    if hierarchy:
        verify_hierarchy(phases, widgets)
        print(f'{technique}: verified Scene Hierarchy Focus, authored camera handoff, setup lock, and F parity.', flush=True)
    else:
        verify(phases)
        print(f'{technique}: verified authored projection and compass alignment, and protected the named camera setup.', flush=True)


def exercise(renderer, validation, output, techniques, expected_revision, *, hierarchy_only=False):
    output.mkdir(parents=True, exist_ok=False)
    model = output / 'rolled-authored-cameras.gltf'
    fixture(model)
    source_hash = digest(model)
    layer, layer_receipt = bcf.layer_files(validation, bcf.VALIDATION)
    for technique in techniques:
        if not hierarchy_only:
            exercise_lane(renderer, validation, output / technique, technique, model, layer, layer_receipt,
                          expected_revision, hierarchy=False)
        exercise_lane(renderer, validation, output / f'hierarchy-{technique}', technique, model, layer,
                      layer_receipt, expected_revision, hierarchy=True)
    assert digest(model) == source_hash


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    tasks = parser.add_subparsers(dest='operation', required=True)
    build = tasks.add_parser('build')
    build.add_argument('--build', type=Path, required=True)
    build.add_argument('--stage', type=Path, required=True)
    run = tasks.add_parser('run')
    for arg in ('renderer', 'validation', 'output'):
        run.add_argument(f'--{arg}', type=lambda value: Path(value).resolve(), required=True)
    run.add_argument('--expected-revision')
    run.add_argument('--technique', choices=('forward-raster', 'deferred-raster'), action='append')
    run.add_argument('--hierarchy-only', action='store_true', help='Run only the Scene Hierarchy Focus replay')
    args = parser.parse_args()
    if args.operation == 'build':
        print(build_probe(args.build.resolve(strict=True), args.stage.resolve()), flush=True)
    elif os.environ.get(OPT_IN) != '1':
        print(f'SKIP: set {OPT_IN}=1 to run GPU captures')
        return 77
    else:
        exercise(args.renderer, args.validation, args.output, args.technique or ('forward-raster', 'deferred-raster'),
                 args.expected_revision, hierarchy_only=args.hierarchy_only)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
