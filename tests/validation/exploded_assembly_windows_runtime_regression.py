"""Replay exploded assembly inspection in a Windows Ninja Release build.

The private probe feeds the production exploded-view request path, verifies
CPU and GPU picking independently, and observes authored and presented poses.
Run from the Visual Studio developer shell with Vulkan validation available.
"""

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import struct

from assembly_alignment_windows_runtime_regression import make_fixture as make_alignment_meshes, world_point
from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import (
    REPO, ReviewEditor, digest, link_probe, release_ninja, verify_validation,
)


ROOT_NODE = 'Rotated assembly root'
CARRIER = 'Nested bracket carrier'
FIRST = 'Fastener A'
SECOND = 'Fastener B'
HIDDEN = 'Hidden fastener'
OUTSIDE = 'Fixed mount'
NAMES = (ROOT_NODE, CARRIER, FIRST, SECOND, HIDDEN, OUTSIDE)
ANCHOR = (0.09, -0.10, 0.0)
VIEW_NAME = 'Service layout'
FACTOR = 0.75

REQUEST = r'''
  auto request = gui.consumeExplodedAssemblyRequest();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  nlohmann::json response;
  std::string action, error;
'''

ACTIONS = r'''
  if (probe) {
    try {
      using Json = nlohmann::json;
      const auto data = Json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "open-panel") {
        gui.openExplodedAssembly();
      } else if (action == "pick") {
        const auto point = data.at("position").get<std::array<double, 3>>();
        const auto extent = svc_.swapChainManager.extent();
        const auto projected = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
            glm::dvec2(extent.width, extent.height), {point[0], point[1], point[2]});
        if (!projected) throw std::runtime_error("Fixture target is outside the renderer viewport");
        const auto pixel = projected->screenPixels;
        const auto owner = [&](uint32_t draw) -> Json {
          const auto node = selectedRuleNode(sceneGraph_, manager, draw);
          return node == kNoNode ? Json(nullptr) : Json(occurrenceLabel(sceneGraph_, node));
        };
        const auto hit = subs_.sceneController->pickRenderableNodeHit(buffers_.cameraData, extent, pixel.x, pixel.y);
        response["cpuOwner"] = owner(hit.hit ? hit.nodeIndex : kNoNode);
        uint32_t pickId = gpu::kPickIdNone;
        response["gpuAvailable"] = samplePickIdAtCursor(pixel.x, pixel.y, pickId);
        response["gpuId"] = pickId;
        const auto encoded = pickId & gpu::kPickIdObjectMask;
        const bool sceneHit = encoded != 0 && (pickId & (gpu::kPickIdBimMask | gpu::kPickIdLightMask)) == 0;
        response["gpuOwner"] = owner(sceneHit ? subs_.sceneController->nodeIndexForObject(encoded - 1) : kNoNode);
        selectMeshNodeAtCursor(pixel.x, pixel.y);
        response["selectedOwner"] = owner(sceneState_.selectedMeshNode);
      } else if (action == "add") {
        request = ui::ExplodedAssemblyRequest{Command::AddSelection, state.documentGeneration};
      } else if (action == "update") {
        const auto direction = data.at("direction").get<std::array<double, 3>>();
        request = ui::ExplodedAssemblyRequest{.command = Command::UpdateRule, .documentGeneration = state.documentGeneration,
            .ruleId = data.at("id").get<uint32_t>(), .worldDirection = {direction[0], direction[1], direction[2]},
            .distance = data.at("distance").get<double>()};
      } else if (action == "factor") {
        request = ui::ExplodedAssemblyRequest{.command = Command::SetFactor, .documentGeneration = state.documentGeneration,
                                             .factor = data.at("value").get<double>()};
      } else if (action == "save-view" || action == "load-view") {
        request = ui::ExplodedAssemblyRequest{.command = action == "save-view" ? Command::SaveView : Command::LoadView,
            .documentGeneration = state.documentGeneration, .viewName = data.at("name").get<std::string>()};
      } else if (action == "save-project") {
        saveReviewProject(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "save-scene") {
        saveSceneModel(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "screenshot") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot") {
        throw std::runtime_error("Unknown exploded assembly test action");
      }
    } catch (const std::exception& e) {
      error = e.what();
    }
  }
'''

OBSERVATION = r'''
  if (probe) {
    const auto matrix = [](const glm::mat4& transform) {
      std::array<float, 16> result{};
      for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
          result[column * 4 + row] = transform[column][row];
      return result;
    };
    response["action"] = action;
    response["error"] = error;
    response["build"] = rendererBuildMetadata();
    response["loading"] = modelLoadPending();
    response["primary"] = activePrimaryModelPath_;
    response["factor"] = view.factor;
    response["exploded"] = view.isExploded;
    response["diagnostic"] = view.diagnostic;
    response["diagnosticIsError"] = view.diagnosticIsError;
    response["views"] = view.viewNames;
    if (view.focusRuleId) response["focusRule"] = *view.focusRuleId;
    response["nodes"] = nlohmann::json::object();
    const auto& source = std::as_const(*subs_.sceneManager).animationSource();
    for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
      const auto* node = sceneGraph_.getNode(index);
      if (!node || node->sourceNodeIndex < 0 || std::size_t(node->sourceNodeIndex) >= source.nodes.size()) continue;
      response["nodes"][node->name] = {{"sourceNode", node->sourceNodeIndex}, {"id", index}, {"parent", node->parent},
          {"visible", sceneGraph_.isNodeEffectivelyVisible(index)}, {"local", matrix(node->localTransform)},
          {"sourceMesh", source.nodes[std::size_t(node->sourceNodeIndex)].mesh},
          {"world", matrix(node->worldTransform)}, {"presented", matrix(subs_.sceneController->presentationWorldTransform(index))}};
    }
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def compile_probe(ninja, build, work):
    frontend = REPO / 'src/renderer/core/RendererFrontendExplodedAssembly.cpp'
    includes = ('#include "Container/renderer/bim/BimMeasurementSnapping.h"\n'
                '#include "Container/renderer/core/RendererBuildMetadata.h"\n'
                '#include "Container/utility/Platform.h"\n'
                '#include "Container/utility/SwapChainManager.h"\n'
                '#include <fstream>\n#include <GLFW/glfw3.h>\n#include <nlohmann/json.hpp>\n')
    code = frontend.read_text(encoding='utf-8')
    code = replace_once(code, '  const auto request = gui.consumeExplodedAssemblyRequest();\n', REQUEST)
    code = replace_once(code, ' && !gui.explodedAssemblyVisible() && !request) return;',
                        ' && !gui.explodedAssemblyVisible() && !request && !probe) return;')
    code = replace_once(code, '  using Command = ui::ExplodedAssemblyCommand;\n',
                        '  using Command = ui::ExplodedAssemblyCommand;\n' + ACTIONS)
    code = replace_once(code, '  gui.setExplodedAssemblyUiState(std::move(view));\n',
                        OBSERVATION + '  gui.setExplodedAssemblyUiState(std::move(view));\n')
    target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/' + frontend.name + '.obj'
    return compile_copy(ninja, build, work, frontend, includes + code, target)


def make_fixture(path):
    make_alignment_meshes(path)
    model = json.loads(path.read_text(encoding='utf-8'))
    tilt = math.radians(6)
    model['extensionsUsed'] = ['KHR_node_visibility']
    model['scenes'] = [{'nodes': [0]}]
    model['nodes'] = [
        {'name': ROOT_NODE, 'translation': [-.85, -.25, .15], 'rotation': [0, 0, math.sin(tilt), math.cos(tilt)],
         'scale': [1.05, 1.05, 1.05], 'children': [1, 5]},
        {'name': CARRIER, 'mesh': 0, 'translation': [-.20, -.30, .0], 'children': [2, 3, 4]},
        {'name': FIRST, 'mesh': 1, 'translation': [-.85, .25, .18], 'scale': [.3, .3, .3]},
        {'name': SECOND, 'mesh': 1, 'translation': [.75, .28, .18], 'scale': [.3, .3, .3]},
        {'name': HIDDEN, 'mesh': 1, 'translation': [0, 1.4, .2], 'scale': [.3, .3, .3],
         'extensions': {'KHR_node_visibility': {'visible': False}}},
        {'name': OUTSIDE, 'mesh': 0, 'translation': [1.85, -.55, 0]},
    ]
    model['materials'] = [
        {'pbrMetallicRoughness': {'baseColorFactor': [.19, .36, .47, 1], 'metallicFactor': .15, 'roughnessFactor': .55}},
        {'pbrMetallicRoughness': {'baseColorFactor': [.66, .43, .18, 1], 'metallicFactor': .25, 'roughnessFactor': .45}},
    ]
    for index, mesh in enumerate(model['meshes']):
        mesh['primitives'][0]['material'] = index
    path.write_text(json.dumps(model, indent=2) + '\n', encoding='utf-8')


def pick(editor, point, expected_owner):
    def read_ready_pick():
        picked = editor.command('pick', position=point)
        return picked if picked['gpuAvailable'] else None

    result = editor.wait(f'GPU pick readback for {expected_owner}', read_ready_pick)
    assert result['cpuOwner'] == result['gpuOwner'] == result['selectedOwner'] == expected_owner, result
    return result['gpuId']


def add_rule(editor, nodes, owner, direction, distance):
    pick(editor, world_point(nodes[owner]['world'], ANCHOR), owner)
    added = editor.command('add')
    assert 'focusRule' in added and not added['diagnosticIsError'], added
    updated = editor.command('update', id=added['focusRule'], direction=direction, distance=distance)
    assert not updated['diagnosticIsError'], updated


def assert_matrix_near(actual, expected):
    assert all(math.isclose(a, b, rel_tol=0, abs_tol=2e-6) for a, b in zip(actual, expected, strict=True)), (actual, expected)


def verify_layout(receipt, initial, amount):
    assert receipt['factor'] == amount and receipt['exploded'] == (amount != 0), receipt
    assert not receipt['diagnosticIsError'], receipt
    offsets = {CARRIER: (0, 1.4, 0), FIRST: (-.6, 1.4, 0), SECOND: (0, 1.4, 0), HIDDEN: (0, 1.4, 0)}
    for name in NAMES:
        node = receipt['nodes'][name]
        authored = {key: value for key, value in node.items() if key != 'presented'}
        assert authored == {key: value for key, value in initial[name].items() if key != 'presented'}, (name, node)
        if amount == 0 or name not in offsets:
            assert node['presented'] == initial[name]['world'], (name, node)
        else:
            expected = initial[name]['world'].copy()
            expected[12:15] = [value + amount * delta for value, delta in zip(expected[12:15], offsets[name])]
            assert_matrix_near(node['presented'], expected)


def verify_displaced_picks(editor, initial, displaced):
    first_id = pick(editor, world_point(displaced[FIRST]['presented'], ANCHOR), FIRST)
    second_id = pick(editor, world_point(displaced[SECOND]['presented'], ANCHOR), SECOND)
    assert first_id and second_id and first_id != second_id, (first_id, second_id)
    assert pick(editor, world_point(displaced[HIDDEN]['presented'], ANCHOR), None) == 0
    assert pick(editor, world_point(initial[FIRST]['world'], ANCHOR), None) == 0
    assert pick(editor, world_point(initial[SECOND]['world'], ANCHOR), None) == 0
    return {FIRST: first_id, SECOND: second_id}


def verify_export(path):
    data = path.read_bytes()
    magic, version, size, json_size, chunk = struct.unpack_from('<5I', data)
    assert (magic, version, size, chunk) == (0x46546c67, 2, len(data), 0x4e4f534a)
    model = json.loads(data[20:20 + json_size])
    nodes = model['nodes']
    named = {node['name']: node for node in nodes if node.get('name') in NAMES}
    assert set(named) == set(NAMES), named
    assert {nodes[index].get('name') for index in named[ROOT_NODE]['children']} >= {CARRIER, OUTSIDE}
    assert {nodes[index].get('name') for index in named[CARRIER]['children']} >= {FIRST, SECOND, HIDDEN}
    assert named[HIDDEN]['extensions']['KHR_node_visibility']['visible'] is False
    assert all(not buffer.get('uri') for buffer in model['buffers']), model['buffers']
    # Portable export may attach each shared mesh under an authored occurrence
    # as a mesh child. Compare the reimport's picked mesh labels to the GLB.
    fasteners = {}
    for name in (FIRST, SECOND):
        owner = named[name]
        if 'mesh' not in owner:
            owner, = (nodes[index] for index in owner['children'] if 'mesh' in nodes[index])
        fasteners[name] = owner
    assert fasteners[FIRST]['mesh'] == fasteners[SECOND]['mesh'], fasteners
    return {name: node['name'] for name, node in fasteners.items()}


def verify_reopened_pose(reopened, original):
    for name in NAMES:
        node = reopened[name]
        assert node['visible'] == original[name]['visible'], (name, node)
        assert_matrix_near(node['local'], original[name]['local'])
        assert_matrix_near(node['world'], original[name]['world'])
        assert node['presented'] == node['world'], (name, node)


def wait_loaded(editor, expected_revision):
    ready = editor.state('assembly loaded', lambda state: not state['loading'] and state['primary'] and
                         all(name in state['nodes'] for name in NAMES))
    build = ready['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build
    return ready


def exercise(probe, work, expected_revision):
    source = work / 'exploded-assembly.gltf'
    make_fixture(source)
    original_hash = digest(source)
    project = work / 'assembly.vsrproject'
    exported = work / 'assembly.glb'
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1280', '--height', '830', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache'),
               '--background-color', '.065', '.085', '.115', '--camera-position', '1.2', '0', '8',
               '--camera-target', '1.2', '0', '0']

    def start(label, flag, path):
        return ReviewEditor(probe, work / label, environment,
                            [*options, '--review-recovery-dir', str(work / (label + '-recovery')), flag, str(path)])

    editor = start('author', '--model', source)
    try:
        ready = wait_loaded(editor, expected_revision)
        baseline = ready['nodes']
        assert abs(baseline[ROOT_NODE]['world'][1]) > .20, baseline[ROOT_NODE]
        assert baseline[CARRIER]['parent'] == baseline[ROOT_NODE]['id'], baseline[CARRIER]
        for name in (FIRST, SECOND, HIDDEN):
            assert baseline[name]['parent'] == baseline[CARRIER]['id'], baseline[name]
        assert baseline[FIRST]['sourceMesh'] == baseline[SECOND]['sourceMesh'] == 1, baseline
        assert baseline[FIRST]['id'] != baseline[SECOND]['id'], baseline
        assert not baseline[HIDDEN]['visible'] and baseline[FIRST]['visible'] and baseline[SECOND]['visible'], baseline
        editor.command('open-panel')
        verify_layout(ready, baseline, 0)
        add_rule(editor, baseline, CARRIER, [0, 2, 0], 1.4)
        add_rule(editor, baseline, FIRST, [-4, 0, 0], .6)
        laid_out = editor.command('factor', value=FACTOR)
        verify_layout(laid_out, baseline, FACTOR)
        ids = verify_displaced_picks(editor, baseline, laid_out['nodes'])
        saved = editor.command('save-view', name=VIEW_NAME)
        assert VIEW_NAME in saved['views'] and not saved['diagnosticIsError'], saved
        editor.command('save-project', path=str(project))
        editor.command('save-scene', path=str(exported))
        verify_layout(editor.command('snapshot'), baseline, FACTOR)
        editor.capture('exploded-assembly.png')
        verify_layout(editor.command('factor', value=0), baseline, 0)
        pick(editor, world_point(baseline[FIRST]['world'], ANCHOR), FIRST)
        pick(editor, world_point(baseline[SECOND]['world'], ANCHOR), SECOND)
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    exported_pick_labels = verify_export(exported)
    saved = json.loads(project.read_text(encoding='utf-8'))
    assert saved['version'] == 7, saved
    manifest_view, = saved['explosionViews']
    assert (manifest_view['name'], manifest_view['amount']) == (VIEW_NAME, FACTOR), manifest_view
    occurrences = [rule['occurrence'] for rule in manifest_view['rules']]
    assert [target['gltfSourceNode'] for target in occurrences] == [1, 2], occurrences
    assert all(target['gltfScene'] == 0 and target['sourceKey'] == 'primary' for target in occurrences), occurrences
    assert [rule['distance'] for rule in manifest_view['rules']] == [1.4, .6], manifest_view

    reopened = start('project-reopen', '--review-project', project)
    try:
        restored = wait_loaded(reopened, expected_revision)
        assert VIEW_NAME in restored['views'] and not restored['exploded'] and restored['factor'] == 0, restored
        verify_reopened_pose(restored['nodes'], baseline)
        restored_view = reopened.command('load-view', name=VIEW_NAME)
        verify_layout(restored_view, restored['nodes'], FACTOR)
        verify_displaced_picks(reopened, restored['nodes'], restored_view['nodes'])
        reopened.close()
    finally:
        if reopened.process.poll() is None:
            reopened.process.kill()
            reopened.process.wait(30)

    portable = start('glb-reopen', '--model', exported)
    try:
        reimported = wait_loaded(portable, expected_revision)
        assert not reimported['views'] and not reimported['exploded'], reimported
        verify_reopened_pose(reimported['nodes'], baseline)
        first_id = pick(portable, world_point(baseline[FIRST]['world'], ANCHOR), exported_pick_labels[FIRST])
        second_id = pick(portable, world_point(baseline[SECOND]['world'], ANCHOR), exported_pick_labels[SECOND])
        assert first_id and second_id and first_id != second_id, (first_id, second_id)
        portable.close()
    finally:
        if portable.process.poll() is None:
            portable.process.kill()
            portable.process.wait(30)

    assert digest(source) == original_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': ready['build'], 'sourceSha256': original_hash, 'glbSha256': digest(exported),
        'factor': FACTOR, 'displacedGpuIds': ids, 'displacedCpuAndViewportSelectionAgreed': True,
        'hiddenChildStayedHidden': True, 'resetExactlyRestoredAuthoredPose': True,
        'namedViewReopenedInactiveAndReapplied': True, 'explodedExportReopenedAssembled': True,
        'reopenedGlbGpuIds': {FIRST: first_id, SECOND: second_id},
        'screenshot': 'author/exploded-assembly.png',
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified nested presentation, distinct GPU and CPU picks, exact reset, named view reopen, and assembled GLB.')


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
    work = args.output_dir.resolve() / datetime.now(timezone.utc).strftime('exploded-assembly-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, [compile_probe(ninja, build, work)])
    exercise(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
