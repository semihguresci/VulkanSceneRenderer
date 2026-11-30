"""Check native assembly face alignment in a Windows Ninja Release build.

The private probe projects fixture targets to framebuffer coordinates, then
calls the editor's normal viewport selection, source pick, preview and edit
paths. Run from the Visual Studio developer shell with Vulkan validation.
"""

import argparse
from base64 import b64encode
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import struct

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import (
    REPO, ReviewEditor, digest, link_probe, release_ninja, verify_validation,
)


MOVING = 'Moving bracket'
SIBLING = 'Shared-mesh bracket'
PARENT = 'Rotated bracket parent'
FIXED = 'Tilted fixed plate'
SHEAR = 'Shear test bracket'
MOVING_ANCHOR = (0.13, -0.17, 0.0)
FIXED_ANCHOR = (0.20, -0.12, 0.0)
FIXED_NORMAL = (0.0, 0.6, 0.8)

ALIGNMENT_REQUEST = r'''
  static unsigned probeSequence = 1;
  std::ifstream probeInput("project-request-" + std::to_string(probeSequence) + ".json");
  const bool probeRequestAvailable = probeInput.is_open();
  const bool probeActive = probeSequence > 1 || probeRequestAvailable;
  std::string action, error;
  auto request = gui.consumeComponentAlignmentRequest();
  if (probeRequestAvailable) {
    try {
      const auto probe = nlohmann::json::parse(probeInput);
      action = probe.at("action").get<std::string>();
      using Command = ui::ComponentAlignmentCommand;
      const auto setRequest = [&](Command command) {
        request = ui::ComponentAlignmentRequest{command, {ui::ComponentAlignmentMode::PlanarFaces,
                                                          false, probe.value("offsetMeters", 0.0)}};
      };
      if (action == "begin" || action == "click") {
        const auto coordinates = probe.at("position").get<std::array<double, 3>>();
        const auto extent = svc_.swapChainManager.extent();
        const auto pixels = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
            glm::dvec2(extent.width, extent.height), {coordinates[0], coordinates[1], coordinates[2]});
        if (!pixels) throw std::runtime_error("Fixture target is outside the viewport");
        if (action == "begin") {
          selectMeshNodeAtCursor(pixels->screenPixels.x, pixels->screenPixels.y);
          gui.openComponentAlignment();
          setRequest(Command::Begin);
        } else {
          if (!componentAlignmentPicking()) throw std::runtime_error("Alignment pick is not armed");
          updateMeasurementAtCursor(pixels->screenPixels.x, pixels->screenPixels.y, true);
        }
      } else if (action == "pick-moving") {
        setRequest(Command::PickMoving);
      } else if (action == "pick-fixed") {
        setRequest(Command::PickFixed);
      } else if (action == "options") {
        setRequest(Command::Options);
      } else if (action == "apply") {
        setRequest(Command::Apply);
      } else if (action == "cancel") {
        setRequest(Command::Cancel);
      } else if (action == "undo" || action == "redo") {
        ensureSceneEditHistory();
        finishEditGestures();
        if (!(action == "undo" ? sceneEdits_->undo() : sceneEdits_->redo()))
          throw std::runtime_error("Alignment history could not be replayed");
      } else if (action == "screenshot") {
        requestScreenshot(util::pathFromUtf8(probe.at("path").get<std::string>()));
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        throw std::runtime_error("Unknown assembly alignment test action");
      }
    } catch (const std::exception& failure) {
      error = failure.what();
    }
  }
  if (!gui.componentAlignmentVisible() && !probeActive) {
'''

ALIGNMENT_OBSERVATION = r'''
  if (probeRequestAvailable) {
    const auto vector = [](glm::dvec3 p) { return std::array{p.x, p.y, p.z}; };
    const auto matrix = [](const glm::mat4& transform) {
      std::array<float, 16> result{};
      for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
          result[column * 4 + row] = transform[column][row];
      return result;
    };
    nlohmann::json response{{"action", action}, {"error", error}, {"build", rendererBuildMetadata()},
        {"loading", modelLoadPending()}, {"primary", activePrimaryModelPath_},
        {"active", view.active}, {"canApply", view.canApply}, {"picking", static_cast<int>(view.picking)},
        {"movingOccurrence", view.movingOccurrenceLabel}, {"diagnostic", view.diagnostic},
        {"diagnosticIsError", view.diagnosticIsError}};
    if (sceneEdits_) {
      response["undo"] = std::string(sceneEdits_->undoLabel());
      response["redo"] = std::string(sceneEdits_->redoLabel());
      response["undoCount"] = sceneEdits_->undoCount();
      response["redoCount"] = sceneEdits_->redoCount();
    }
    if (view.preview) {
      response["preview"] = {{"translation", vector(view.preview->translationWorld)},
          {"rotationDegrees", view.preview->rotationDegrees}, {"edges", view.preview->previewEdges.size()}};
      if (view.preview->targetWorldPosition)
        response["preview"]["target"] = vector(*view.preview->targetWorldPosition);
    }
    if (view.metersPerRendererUnit) response["metresPerRendererUnit"] = *view.metersPerRendererUnit;
    const auto witness = [&](const char* key, const auto& picked) {
      if (!picked) return;
      response[key] = {{"position", vector(picked->worldPosition)}, {"occurrence", picked->occurrenceLabel},
                       {"hasSourceFace", picked->worldFace.has_value()}};
      if (picked->worldDirection) response[key]["normal"] = vector(*picked->worldDirection);
    };
    witness("moving", view.moving);
    witness("fixed", view.fixed);
    response["nodes"] = nlohmann::json::object();
    const auto& source = std::as_const(*subs_.sceneManager).animationSource();
    for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
      const auto* node = sceneGraph_.getNode(index);
      if (!node || node->sourceNodeIndex < 0 || std::size_t(node->sourceNodeIndex) >= source.nodes.size()) continue;
      response["nodes"][node->name] = {{"id", index}, {"parent", node->parent},
          {"sourceNode", node->sourceNodeIndex}, {"local", matrix(node->localTransform)},
          {"sourceMesh", source.nodes[std::size_t(node->sourceNodeIndex)].mesh},
          {"world", matrix(node->worldTransform)}};
    }
    std::ofstream output("project-response-" + std::to_string(probeSequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def compile_probe(ninja, build, work):
    frontend = REPO / 'src/renderer/core/RendererFrontend.cpp'
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontend.cpp.obj'
    text = '#include "Container/utility/SceneEditHistory.h"\n' + frontend.read_text(encoding='utf-8')
    text = replace_once(text, '  const auto request = gui.consumeComponentAlignmentRequest();\n'
                        '  if (!gui.componentAlignmentVisible()) {\n', ALIGNMENT_REQUEST)
    text = replace_once(text, '  gui.setComponentAlignmentUiState(std::move(view));\n',
                        ALIGNMENT_OBSERVATION + '  gui.setComponentAlignmentUiState(std::move(view));\n')
    return compile_copy(ninja, build, work, frontend, text, target)


def make_fixture(path):
    # The two editable brackets reference the same mesh; each mesh has a front
    # seat and a return flange. The fixed face is tilted about world X.
    bracket = [(-.44, -.41, 0), (.44, -.41, 0), (.44, .41, 0), (-.44, .41, 0),
               (-.44, -.41, -.25), (-.44, .41, -.25)]
    plate = [(-.64, -.56, 0), (.64, -.56, 0), (.64, .56, 0), (-.64, .56, 0)]
    data = bytearray()
    views, accessors, meshes = [], [], []

    def accessor(content, target, metadata):
        while len(data) % 4:
            data.append(0)
        views.append({'buffer': 0, 'byteOffset': len(data), 'byteLength': len(content), 'target': target})
        data.extend(content)
        accessors.append({'bufferView': len(views) - 1, **metadata})
        return len(accessors) - 1

    for points, indices in ((bracket, (0, 1, 2, 0, 2, 3, 4, 0, 3, 4, 3, 5)), (plate, (0, 1, 2, 0, 2, 3))):
        axes = list(zip(*points))
        pos = accessor(b''.join(struct.pack('<3f', *point) for point in points), 34962,
                       {'componentType': 5126, 'type': 'VEC3', 'count': len(points),
                        'min': [min(axis) for axis in axes], 'max': [max(axis) for axis in axes]})
        idx = accessor(struct.pack(f'<{len(indices)}H', *indices), 34963,
                       {'componentType': 5123, 'type': 'SCALAR', 'count': len(indices)})
        meshes.append({'primitives': [{'attributes': {'POSITION': pos}, 'indices': idx}]})

    half_turn = math.radians(15)
    half_tilt = -.5 * math.asin(FIXED_NORMAL[1])
    nodes = [
        {'name': PARENT, 'rotation': [0, 0, math.sin(half_turn), math.cos(half_turn)], 'children': [1, 2]},
        {'name': MOVING, 'mesh': 0, 'translation': [-1.95, 0, .35], 'scale': [1.2, .8, 1.1]},
        {'name': SIBLING, 'mesh': 0, 'translation': [1.95, 0, .35]},
        {'name': FIXED, 'mesh': 1, 'rotation': [math.sin(half_tilt), 0, 0, math.cos(half_tilt)],
         'translation': [0, 0, -.1]},
        {'name': 'Nonuniform shear test parent', 'translation': [0, 1.8, .35],
         'scale': [1.0, 1.45, .65], 'children': [5]},
        {'name': SHEAR, 'mesh': 0},
    ]
    path.write_text(json.dumps({'asset': {'version': '2.0'}, 'scene': 0, 'scenes': [{'nodes': [0, 3, 4]}],
        'nodes': nodes, 'meshes': meshes, 'accessors': accessors, 'bufferViews': views,
        'buffers': [{'byteLength': len(data), 'uri': 'data:application/octet-stream;base64,' +
                     b64encode(data).decode('ascii')}]}, indent=2) + '\n', encoding='utf-8')


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def world_point(transform, local):
    return [sum(transform[col * 4 + row] * local[col] for col in range(3)) + transform[12 + row]
            for row in range(3)]


def world_normal(transform):
    ax, ay, az, _, bx, by, bz = transform[:7]
    cross = (ay * bz - az * by, az * bx - ax * bz, ax * by - ay * bx)
    length = math.sqrt(dot(cross, cross))
    return [value / length for value in cross]


def verify_pose(receipt, initial, offset):
    nodes = receipt['nodes']
    for name in (SIBLING, PARENT, FIXED, SHEAR):
        assert nodes[name] == initial[name], (name, initial[name], nodes[name])
    assert nodes[MOVING]['parent'] == nodes[PARENT]['id'], nodes[MOVING]
    for column, scale in enumerate((1.2, .8, 1.1)):
        basis = nodes[MOVING]['local'][column * 4:column * 4 + 3]
        assert math.isclose(dot(basis, basis), scale * scale, abs_tol=2e-6), basis
    plate_normal = world_normal(nodes[FIXED]['world'])
    moving_normal = world_normal(nodes[MOVING]['world'])
    assert math.isclose(dot(moving_normal, plate_normal), -1.0, abs_tol=2e-10), moving_normal
    moving = world_point(nodes[MOVING]['world'], MOVING_ANCHOR)
    fixed = world_point(nodes[FIXED]['world'], FIXED_ANCHOR)
    expected = [point + offset * axis for point, axis in zip(fixed, plate_normal)]
    assert math.dist(moving, expected) < 3e-6, (moving, expected)
    gap = dot([a - b for a, b in zip(moving, fixed)], plate_normal)
    return {'signedGapMillimetres': gap * 1000, 'movingNormal': moving_normal,
            'fixedNormal': plate_normal, 'normalDot': dot(moving_normal, plate_normal)}


def pick_pair(editor, moving_name, moving, fixed):
    started = editor.command('begin', position=moving)
    assert started['active'] and moving_name in started['movingOccurrence'], started
    assert editor.command('pick-moving')['picking'] == 1
    picked = editor.command('click', position=moving)
    assert picked['moving']['hasSourceFace'] and math.dist(picked['moving']['position'], moving) < 3e-6, picked
    assert not picked['picking']
    assert editor.command('pick-fixed')['picking'] == 2
    preview = editor.command('click', position=fixed)
    assert preview['fixed']['hasSourceFace'] and FIXED in preview['fixed']['occurrence'], preview
    assert not preview['picking'] and math.dist(preview['fixed']['position'], fixed) < 3e-6, preview
    assert math.dist(preview['fixed']['normal'], FIXED_NORMAL) < 2e-6, preview
    return preview


def verify_preview(receipt, initial, fixed, offset):
    assert receipt['active'] and receipt['canApply'] and not receipt['diagnosticIsError'], receipt
    assert receipt['nodes'] == initial and receipt['metresPerRendererUnit'] == 1, receipt
    assert receipt['preview']['edges'] == 12, receipt
    target = [point + offset * normal for point, normal in zip(fixed, FIXED_NORMAL)]
    assert math.dist(receipt['preview']['target'], target) < 3e-6, receipt
    expected_rotation = math.degrees(math.acos(-FIXED_NORMAL[2]))
    assert math.isclose(receipt['preview']['rotationDegrees'], expected_rotation, abs_tol=2e-4), receipt


def exercise(probe, work, expected_revision):
    fixture = work / 'assembly-alignment.gltf'
    make_fixture(fixture)
    source_digest = digest(fixture)
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1200', '--height', '800', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache'),
               '--review-recovery-dir', str(work / 'recovery'), '--model', str(fixture),
               '--camera-position', '0', '0', '8', '--camera-target', '0', '0', '0']
    editor = ReviewEditor(probe, work / 'editor', environment, options)
    try:
        ready = editor.state('alignment fixture loaded', lambda state: not state['loading'] and state['primary'] and
                             all(name in state['nodes'] for name in (MOVING, SIBLING, PARENT, FIXED, SHEAR)))
        assert ready['build']['configuration'] == 'Release', ready['build']
        if expected_revision:
            revision = ready['build']['revision']
            assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), ready['build']
        initial = ready['nodes']
        assert initial[MOVING]['parent'] == initial[SIBLING]['parent'] == initial[PARENT]['id'], initial
        assert initial[MOVING]['sourceNode'] != initial[SIBLING]['sourceNode'], initial
        assert initial[MOVING]['sourceMesh'] == initial[SIBLING]['sourceMesh'] == 0, initial
        assert abs(initial[PARENT]['world'][1]) > .49, initial[PARENT]
        moving = world_point(initial[MOVING]['world'], MOVING_ANCHOR)
        fixed = world_point(initial[FIXED]['world'], FIXED_ANCHOR)

        verify_preview(pick_pair(editor, MOVING, moving, fixed), initial, fixed, 0)
        cancelled = editor.command('cancel')
        assert not cancelled['active'] and 'cancelled' in cancelled['diagnostic'], cancelled
        assert cancelled['nodes'] == initial and not cancelled.get('undo'), cancelled

        shear = world_point(initial[SHEAR]['world'], MOVING_ANCHOR)
        rejected = pick_pair(editor, SHEAR, shear, fixed)
        assert not rejected['canApply'] and rejected['diagnosticIsError'], rejected
        assert 'shear' in rejected['diagnostic'].lower(), rejected
        assert editor.command('apply')['nodes'] == initial
        editor.command('cancel')

        outcomes = {}
        for offset in (0.0, 0.005):
            preview = pick_pair(editor, MOVING, moving, fixed)
            if offset:
                preview = editor.command('options', offsetMeters=offset)
            verify_preview(preview, initial, fixed, offset)
            if offset:
                editor.capture('offset-preview.png')
            committed = editor.command('apply', offsetMeters=offset)
            assert not committed['active'] and committed['undo'] == 'Align assembly', committed
            assert committed['undoCount'] == 1 and committed['redoCount'] == 0, committed
            applied = editor.state('applied pose published', lambda state: state['nodes'][MOVING]['world'] !=
                                                                         initial[MOVING]['world'])
            outcomes[str(offset * 1000)] = verify_pose(applied, initial, offset)
            editor.command('undo')
            undone = editor.state('original pose published after Undo', lambda state: state['nodes'] == initial)
            assert not undone['undo'] and undone['redo'] == 'Align assembly', undone
            editor.command('redo')
            redone = editor.state('aligned pose published after Redo', lambda state: state['nodes'] == applied['nodes'])
            assert redone['undo'] == 'Align assembly' and not redone['redo'], redone
            editor.command('undo')
            editor.state('original pose restored for next case', lambda state: state['nodes'] == initial)
        editor.command('close')
        exit_code = editor.process.wait(60)
        if exit_code:
            raise RuntimeError(f'Alignment probe exited with {exit_code}; see {editor.log}')
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    assert digest(fixture) == source_digest
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': ready['build'], 'sourceSha256': source_digest, 'outcomesByOffsetMillimetres': outcomes,
        'movingAndSiblingShareSourceMesh': True, 'siblingRetainedPose': True, 'cancelRetainedPose': True,
        'undoRedoRestoredExactPoses': True, 'shearRejected': rejected['diagnostic'],
        'offsetPreviewScreenshot': 'editor/offset-preview.png',
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified native viewport face picks, flush and +5 mm fits, shear rejection, cancel and Undo/Redo.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path, help='Reuse a matching private test executable')
    parser.add_argument('--expected-revision', help='Require a clean renderer build at this commit or prefix')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This check requires Windows')
    build = args.build_dir.resolve(strict=True)
    work = args.output_dir.resolve() / datetime.now(timezone.utc).strftime('assembly-alignment-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, [compile_probe(ninja, build, work)])
    exercise(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
