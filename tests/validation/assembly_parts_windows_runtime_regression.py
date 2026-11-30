"""Verify assembly parts lists and item callouts in the Windows Release editor.

Use a Visual Studio developer shell with Vulkan validation and a Ninja Release
build. The probe compiles private copies of the editor request and overlay
translation units. The production editor uses its regular scene and GPU picks,
parts-list requests, PNG export, and review-project save and reopen.
"""

import argparse
from collections import Counter
from copy import deepcopy
import csv
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp

from assembly_alignment_windows_runtime_regression import make_fixture as make_meshes, world_point
from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, ReviewEditor, digest, link_probe, release_ninja


SHARED_ID = 'M6-20'
OTHER_ID = 'M6-25'
PART_NAME = 'Fastener'
BRANCH_NAME = 'Bracket'
ROOT_NAME = 'Service assembly'
LEFT = (2, 3, 4)
RIGHT = (6, 7, 8)
HIDDEN = 4
OTHER = 9
ANCHOR = (0.09, -0.10, 0.0)

PROBE_HEADER = r'''
#pragma once
#include <nlohmann/json.hpp>

namespace assembly_parts_probe {
inline nlohmann::json leaders = nlohmann::json::array();
inline nlohmann::json outlines = nlohmann::json::array();

inline nlohmann::json overlayEntry(const auto& occurrence) {
  const auto center = (occurrence.worldBoundsMin + occurrence.worldBoundsMax) * .5;
  return {{"item", occurrence.itemNumber ? nlohmann::json(*occurrence.itemNumber) : nlohmann::json(nullptr)},
          {"center", {center.x, center.y, center.z}}, {"highlighted", occurrence.highlighted}};
}
}
'''

REQUEST = r'''
  auto request = gui.consumeAssemblyPartsRequest();
  static unsigned sequence = 1;
  std::ifstream input("project-request-" + std::to_string(sequence) + ".json");
  const bool probe = input.is_open();
  using Json = nlohmann::json;
  Json response, data;
  std::string action, error;
  if (probe) {
    try {
      data = Json::parse(input);
      action = data.at("action").get<std::string>();
      if (action == "open-panel") gui.openAssemblyParts();
    } catch (const std::exception& e) {
      error = e.what();
    }
  }
'''

ACTIONS = r'''
  if (probe && error.empty()) {
    try {
      using ProbeCommand = ui::AssemblyPartsCommand;
      if (action == "pick") {
        const auto point = data.at("position").get<std::array<double, 3>>();
        const auto extent = svc_.swapChainManager.extent();
        const auto projected = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
            glm::dvec2(extent.width, extent.height), {point[0], point[1], point[2]});
        if (!projected) throw std::runtime_error("Fixture point is outside the renderer viewport");
        const auto pixel = projected->screenPixels;
        const auto authoredNode = [&](uint32_t index) -> Json {
          const auto* node = sceneGraph_.getNode(index);
          if (node && node->meshOwnerGraphNode != kNoNode)
            node = sceneGraph_.getNode(node->meshOwnerGraphNode);
          return node && node->sourceNodeIndex >= 0 ? Json(node->sourceNodeIndex) : Json(nullptr);
        };
        const auto hit = subs_.sceneController->pickRenderableNodeHit(buffers_.cameraData, extent, pixel.x, pixel.y);
        response["cpuNode"] = authoredNode(hit.hit ? hit.nodeIndex : kNoNode);
        uint32_t pickId = gpu::kPickIdNone;
        response["gpuAvailable"] = samplePickIdAtCursor(pixel.x, pixel.y, pickId);
        response["gpuId"] = pickId;
        const auto encoded = pickId & gpu::kPickIdObjectMask;
        const bool meshHit = encoded != 0 && (pickId & (gpu::kPickIdBimMask | gpu::kPickIdLightMask)) == 0;
        response["gpuNode"] = authoredNode(meshHit ? subs_.sceneController->nodeIndexForObject(encoded - 1) : kNoNode);
        selectMeshNodeAtCursor(pixel.x, pixel.y);
        response["selectedNode"] = authoredNode(sceneState_.selectedMeshNode);
      } else if (action == "select-row") {
        request = ui::AssemblyPartsRequest{.command = ProbeCommand::SelectRow, .documentGeneration = state.generation,
            .rowKey = data.at("key").get<std::string>(),
            .branchScope = data.contains("scope") ? std::optional{data.at("scope").get<std::string>()} : std::nullopt};
      } else if (action == "callouts") {
        request = ui::AssemblyPartsRequest{.command = ProbeCommand::SetCallouts, .documentGeneration = state.generation,
            .showCallouts = data.at("enabled").get<bool>()};
      } else if (action == "csv") {
        request = ui::AssemblyPartsRequest{.command = ProbeCommand::ExportCsv, .documentGeneration = state.generation,
            .path = data.at("path").get<std::string>()};
      } else if (action == "save-project") {
        saveReviewProject(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "screenshot") {
        requestScreenshot(util::pathFromUtf8(data.at("path").get<std::string>()));
      } else if (action == "close") {
        glfwSetWindowShouldClose(svc_.nativeWindow, GLFW_TRUE);
      } else if (action != "snapshot" && action != "open-panel") {
        throw std::runtime_error("Unknown assembly parts test action");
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
    const auto rowData = [](const ui::AssemblyPartsRowUi& row) -> Json {
      return {{"key", row.key}, {"name", row.name}, {"partId", row.partId},
              {"item", row.itemNumber ? Json(*row.itemNumber) : Json(nullptr)}, {"total", row.total},
              {"visible", row.visible}, {"unresolved", row.unresolved}};
    };
    response["action"] = action;
    response["error"] = error;
    response["build"] = rendererBuildMetadata();
    response["primary"] = activePrimaryModelPath_;
    response["loading"] = view.busy;
    response["canExport"] = view.canExport;
    response["stale"] = view.numberingNeedsRestart;
    response["callouts"] = view.showCallouts;
    response["diagnostic"] = view.diagnostic;
    response["diagnosticIsError"] = view.diagnosticIsError;
    response["row"] = view.selectedRowKey;
    response["scope"] = view.selectedBranchScope ? Json(*view.selectedBranchScope) : Json(nullptr);
    response["flat"] = Json::array();
    for (const auto& row : view.flatRows) response["flat"].push_back(rowData(row));
    response["hierarchy"] = Json::array();
    for (const auto& node : view.hierarchyRows) {
      auto entry = rowData(node.row);
      entry["branch"] = node.branch;
      entry["scope"] = node.branchScope ? Json(*node.branchScope) : Json(nullptr);
      entry["depth"] = node.depth;
      response["hierarchy"].push_back(std::move(entry));
    }
    response["leaders"] = assembly_parts_probe::leaders;
    response["outlines"] = assembly_parts_probe::outlines;
    response["nodes"] = Json::object();
    const auto& source = manager.animationSource();
    for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
      const auto* node = sceneGraph_.getNode(index);
      if (!node || node->sourceNodeIndex < 0 || std::size_t(node->sourceNodeIndex) >= source.nodes.size()) continue;
      response["nodes"][std::to_string(node->sourceNodeIndex)] = {{"id", index}, {"parent", node->parent},
          {"name", node->name}, {"visible", sceneGraph_.isNodeEffectivelyVisible(index)},
          {"mesh", source.nodes[std::size_t(node->sourceNodeIndex)].mesh},
          {"world", matrix(node->worldTransform)}};
    }
    std::ofstream output("project-response-" + std::to_string(sequence++) + ".json", std::ios::binary);
    output << response.dump() << '\n';
  }
'''


def compile_probe(ninja, build, work):
    header = work / 'assembly_parts_native_probe.h'
    header.write_text(PROBE_HEADER, encoding='utf-8')
    include = '#include "' + header.as_posix() + '"\n'
    frontend = REPO / 'src/renderer/core/RendererFrontendAssemblyParts.cpp'
    code = frontend.read_text(encoding='utf-8')
    code = replace_once(code, '  const auto request = gui.consumeAssemblyPartsRequest();\n', REQUEST)
    code = replace_once(code, ' && !gui.assemblyPartsVisible() && !request) return;',
                        ' && !gui.assemblyPartsVisible() && !request && !probe) return;')
    code = replace_once(code, '  const auto currentNode = sceneState_.selectedMeshNode;\n',
                        ACTIONS + '  const auto currentNode = sceneState_.selectedMeshNode;\n')
    code = replace_once(code, '  gui.setAssemblyPartsUiState(std::move(view));\n',
                        OBSERVATION + '  gui.setAssemblyPartsUiState(std::move(view));\n')
    includes = ('#include "Container/renderer/bim/BimMeasurementSnapping.h"\n'
                '#include "Container/renderer/core/RendererBuildMetadata.h"\n'
                '#include "Container/utility/SwapChainManager.h"\n'
                '#include <fstream>\n#include <GLFW/glfw3.h>\n')
    renderer_target = 'src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/'
    renderer = compile_copy(ninja, build, work, frontend, include + includes + code,
                            renderer_target + frontend.name + '.obj')

    gui = REPO / 'src/utility/GuiManagerAssemblyParts.cpp'
    code = gui.read_text(encoding='utf-8')
    signature = '                                        std::span<const AssemblyPartsOverlayOccurrence> occurrences) const {\n'
    code = replace_once(code, signature, signature + '  assembly_parts_probe::leaders.clear();\n'
                        '  assembly_parts_probe::outlines.clear();\n')
    code = replace_once(code, '    for (unsigned corner = 0; corner < 8; ++corner) {\n',
                        '    bool observedOutline = false;\n    for (unsigned corner = 0; corner < 8; ++corner) {\n')
    code = replace_once(code, '          draw->AddLine(a, b, accent, 1.25f * dpi);\n',
                        '          draw->AddLine(a, b, accent, 1.25f * dpi);\n'
                        '          if (!std::exchange(observedOutline, true))\n'
                        '            assembly_parts_probe::outlines.push_back(assembly_parts_probe::overlayEntry(occurrence));\n')
    label = '        draw->AddText({corner.x + 6.0f * dpi, corner.y + 3.0f * dpi}, tint, label.c_str());\n'
    code = replace_once(code, label, label +
                        '        auto observed = assembly_parts_probe::overlayEntry(occurrence);\n'
                        '        observed["label"] = label;\n'
                        '        assembly_parts_probe::leaders.push_back(std::move(observed));\n')
    gui_target = 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/'
    ui = compile_copy(ninja, build, work, gui, include + '#include <utility>\n' + code, gui_target + gui.name + '.obj')
    return [renderer, ui]


def make_fixture(path):
    make_meshes(path)
    model = json.loads(path.read_text(encoding='utf-8'))
    stock = model['meshes'][1]
    distinct = deepcopy(stock)
    stock.update(name=PART_NAME, extras={'partNumber': SHARED_ID})
    distinct['name'] = PART_NAME
    for index, mesh in enumerate((stock, distinct)):
        mesh['primitives'][0]['material'] = index
    model['meshes'] = [stock, distinct]
    model['materials'] = [
        {'pbrMetallicRoughness': {'baseColorFactor': [.70, .42, .12, 1], 'metallicFactor': .25, 'roughnessFactor': .4}},
        {'pbrMetallicRoughness': {'baseColorFactor': [.18, .37, .57, 1], 'metallicFactor': .3, 'roughnessFactor': .4}},
    ]
    model['extensionsUsed'] = ['KHR_node_visibility']
    model['scenes'] = [{'nodes': [0]}]

    def part(x, y, mesh=0, **extra):
        return {'name': PART_NAME, 'mesh': mesh, 'translation': [x, y, 0], 'scale': [.35, .35, .35], **extra}

    model['nodes'] = [
        {'name': ROOT_NAME, 'children': [1, 5, OTHER]},
        {'name': BRANCH_NAME, 'translation': [-1.0, .25, 0], 'children': list(LEFT)},
        part(-.41, .56), part(.41, .56),
        part(0, -.25, extensions={'KHR_node_visibility': {'visible': False}}),
        {'name': BRANCH_NAME, 'translation': [1.0, .25, 0], 'children': list(RIGHT)},
        part(-.41, .56), part(.41, .56), part(0, -.25),
        part(0, -.95, mesh=1, extras={'partId': OTHER_ID}),
    ]
    path.write_text(json.dumps(model, indent=2) + '\n', encoding='utf-8')


def wait_loaded(editor, expected_revision, stale=False):
    ready = editor.state('assembly loaded', lambda value: not value['loading'] and value['primary'] and
                         len(value['nodes']) == 10)
    build = ready['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build
    editor.command('open-panel')
    return editor.state('parts panel ready', lambda value:
                        len(value['flat']) == 2 and value['stale'] == stale and value['canExport'] != stale)


def verify_catalog(state):
    rows = {row['partId']: row for row in state['flat']}
    assert set(rows) == {SHARED_ID, OTHER_ID}, rows
    shared, other = rows[SHARED_ID], rows[OTHER_ID]
    assert (shared['total'], shared['visible'], shared['unresolved']) == (6, 5, 0), shared
    assert (other['total'], other['visible'], other['unresolved']) == (1, 1, 0), other
    assert shared['name'] == other['name'] == PART_NAME, rows
    assert shared['item'] > 0 and other['item'] > 0 and shared['item'] != other['item'], rows
    branches = [row for row in state['hierarchy'] if row['branch']]
    root, = (row for row in branches if row['name'] == ROOT_NAME)
    assert (root['total'], root['visible']) == (7, 6), root
    brackets = {row['scope']: row for row in branches if row['name'] == BRANCH_NAME}
    scopes = [str(state['nodes'][str(source)]['id']) for source in (1, 5)]
    assert set(brackets) == set(scopes), brackets
    assert [(brackets[scope]['total'], brackets[scope]['visible']) for scope in scopes] == [(3, 2), (3, 3)], brackets
    groups = [row for row in state['hierarchy'] if not row['branch'] and row['partId'] == SHARED_ID]
    assert {row['scope']: (row['total'], row['visible'], row['item']) for row in groups} == {
        scopes[0]: (3, 2, shared['item']), scopes[1]: (3, 3, shared['item']),
    }, groups
    meshes = [state['nodes'][str(source)]['mesh'] for source in LEFT + RIGHT + (OTHER,)]
    assert meshes == [0] * 6 + [1], meshes
    assert not state['nodes'][str(HIDDEN)]['visible'], state
    return rows, scopes


def pick(editor, state, source, row=None):
    point = world_point(state['nodes'][str(source)]['world'], ANCHOR)

    def ready_pick():
        value = editor.command('pick', position=point)
        return value if value['gpuAvailable'] else None

    selected = editor.wait(f'GPU pick for source node {source}', ready_pick)
    visible_source = None if source == HIDDEN else source
    assert selected['cpuNode'] == selected['gpuNode'] == selected['selectedNode'] == visible_source, selected
    assert selected['row'] == (row['key'] if row else ''), selected
    return selected['gpuId']


def verify_overlay(editor, state, rows, highlighted):
    shared_item = rows[SHARED_ID]['item']
    other_item = rows[OTHER_ID]['item']
    visible = set(LEFT + RIGHT + (OTHER,)) - {HIDDEN}

    def identifier(entry):
        matching_node = min(visible, key=lambda source: math.dist(
            entry['center'], state['nodes'][str(source)]['world'][12:15]))
        assert math.dist(entry['center'], state['nodes'][str(matching_node)]['world'][12:15]) < .08, entry
        return matching_node

    result = editor.state('rendered leader labels and outlines', lambda value:
                          len(value['leaders']) == len(visible) and len(value['outlines']) == len(highlighted))
    leaders = {identifier(entry): entry for entry in result['leaders']}
    outlines = {identifier(entry): entry for entry in result['outlines']}
    assert set(leaders) == visible and set(outlines) == set(highlighted), (leaders, outlines)
    for node, entry in leaders.items():
        number = other_item if node == OTHER else shared_item
        assert (entry['item'], entry['label'], entry['highlighted']) == (number, str(number), node in highlighted), entry
    assert all(entry['highlighted'] for entry in outlines.values()), outlines
    return {str(node): entry['label'] for node, entry in leaders.items()}


def verify_csv(path, rows, scopes):
    with path.open(encoding='utf-8', newline='') as stream:
        reader = csv.DictReader(stream)
        assert {'item_number', 'part_id', 'quantity', 'visible_quantity', 'part_name', 'identity',
                'assembly_paths', 'occurrence_references'} == set(reader.fieldnames), reader.fieldnames
        data = list(reader)
    assert len(data) == 2, data
    for part_id, sources in ((SHARED_ID, LEFT + RIGHT), (OTHER_ID, (OTHER,))):
        exported, = (row for row in data if row['part_id'] == part_id)
        row = rows[part_id]
        assert (int(exported['item_number']), int(exported['quantity']), int(exported['visible_quantity'])) == (
            row['item'], row['total'], row['visible']), exported
        assert (exported['identity'], exported['part_name']) == ('Declared', PART_NAME), exported
        assert set(exported['occurrence_references'].split('; ')) == {f'node:{source}' for source in sources}, exported
        paths = exported['assembly_paths'].split(' | ')
        assert all(path.startswith(ROOT_NAME + ' [node ') for path in paths), exported
        if part_id == SHARED_ID:
            assert len(paths) == 2 and all(any(path.endswith(f'{BRANCH_NAME} [node {scope}]') for path in paths)
                                            for scope in scopes), exported
        else:
            assert len(paths) == 1 and BRANCH_NAME not in paths[0], exported
    return data


def exercise(probe, work, expected_revision):
    source = work / 'shared-fasteners.gltf'
    make_fixture(source)
    source_hash = digest(source)
    output = work / 'assembly-parts.csv'
    project = work / 'assembly.vsrproject'
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1600', '--height', '950', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache'),
               '--background-color', '.065', '.085', '.115', '--camera-position', '0', '0', '8',
               '--camera-target', '0', '0', '0']

    def start(label, flag, path):
        return ReviewEditor(probe, work / label, environment,
                            [*options, '--review-recovery-dir', str(work / (label + '-recovery')), flag, str(path)])

    editor = start('author', '--model', source)
    try:
        baseline = wait_loaded(editor, expected_revision)
        rows, scopes = verify_catalog(baseline)
        assert not baseline['callouts'] and not baseline['stale'], baseline
        ids = {str(node): pick(editor, baseline, node, rows[OTHER_ID if node == OTHER else SHARED_ID])
               for node in (LEFT[0], RIGHT[0], OTHER)}
        assert len(set(ids.values())) == 3 and all(ids.values()), ids
        assert pick(editor, baseline, HIDDEN) == 0

        state = editor.command('callouts', enabled=True)
        assert state['callouts'] and not state['diagnosticIsError'], state
        shared = rows[SHARED_ID]
        selected = editor.command('select-row', key=shared['key'])
        assert selected['row'] == shared['key'] and selected['scope'] is None, selected
        leaders = verify_overlay(editor, baseline, rows, set(LEFT + RIGHT) - {HIDDEN})
        editor.capture('assembly-parts.png')
        scoped = editor.command('select-row', key=shared['key'], scope=scopes[0])
        assert scoped['row'] == shared['key'] and scoped['scope'] == scopes[0], scoped
        verify_overlay(editor, baseline, rows, set(LEFT) - {HIDDEN})

        exported = editor.command('csv', path=str(output))
        assert not exported['diagnosticIsError'], exported
        csv_rows = verify_csv(output, rows, scopes)
        editor.command('save-project', path=str(project))
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    manifest = json.loads(project.read_text(encoding='utf-8'))
    assert manifest['version'] == 8, manifest
    saved, = manifest['assemblyParts']
    assert saved['sourceKey'] == 'primary' and saved['scene'] == 0 and saved['calloutsVisible'], saved
    assert saved['revision']['sha256'] == source_hash, saved
    assert {item['key']: item['itemNumber'] for item in saved['itemNumbers']} == {
        row['key']: row['item'] for row in rows.values()}, saved

    reopened = start('reopened', '--review-project', project)
    try:
        loaded = wait_loaded(reopened, expected_revision)
        restored, restored_scopes = verify_catalog(loaded)
        assert loaded['callouts'] and not loaded['stale'], loaded
        assert restored == rows, (restored, rows)
        pick(reopened, loaded, OTHER, restored[OTHER_ID])
        restored_leaders = verify_overlay(reopened, loaded, restored, {OTHER})
        assert restored_leaders == leaders, restored_leaders
        follow = reopened.command('select-row', key=restored[SHARED_ID]['key'], scope=restored_scopes[1])
        assert not follow['diagnosticIsError'], follow
        verify_overlay(reopened, loaded, restored, set(RIGHT))
        reopened.close()
    finally:
        if reopened.process.poll() is None:
            reopened.process.kill()
            reopened.process.wait(30)

    # Simulate a project saved after explicit relinking to a modified source.
    # The current project source is verified, while the old list still carries
    # its original revision and must remain dormant.
    changed_source = work / 'relinked-fasteners.gltf'
    changed_model = json.loads(source.read_text(encoding='utf-8'))
    changed_model['asset']['generator'] = 'Updated source revision'
    changed_source.write_text(json.dumps(changed_model) + '\n', encoding='utf-8')
    relinked_manifest = deepcopy(manifest)
    primary, = (entry for entry in relinked_manifest['sources'] if entry['key'] == 'primary')
    primary['path'] = changed_source.name
    primary['fingerprint'] = {'sha256': digest(changed_source), 'byteSize': changed_source.stat().st_size}
    relinked_project = work / 'relinked.vsrproject'
    relinked_project.write_text(json.dumps(relinked_manifest) + '\n', encoding='utf-8')
    retained = work / 'relinked-resaved.vsrproject'
    stale_editor = start('relinked', '--review-project', relinked_project)
    try:
        stale = wait_loaded(stale_editor, expected_revision, stale=True)
        assert not stale['callouts'] and 'another source revision' in stale['diagnostic'], stale
        assert {row['partId'] for row in stale['flat']} == set(rows), stale
        assert all(row['item'] is None for row in stale['flat']), stale
        stale_editor.command('save-project', path=str(retained))
        stale_editor.close()
    finally:
        if stale_editor.process.poll() is None:
            stale_editor.process.kill()
            stale_editor.process.wait(30)
    assert json.loads(retained.read_text(encoding='utf-8'))['assemblyParts'] == [saved]

    assert digest(source) == source_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': baseline['build'], 'sourceSha256': source_hash, 'projectSha256': digest(project),
        'parts': csv_rows, 'drawnLeaderLabelsBySourceNode': leaders, 'distinctGpuPickIds': ids,
        'hiddenSourceNode': HIDDEN, 'flatAndBranchHighlightsVerified': True,
        'restoredItemNumbersAndCallouts': True, 'changedSourceKeepsHistoricalNumbersDormant': True,
        'screenshot': 'author/assembly-parts.png',
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified parts counts, selected occurrences, rendered callout labels, CSV and project reopen.')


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
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='assembly-parts-', dir=output))
    print(f'Evidence {work}', flush=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, compile_probe(ninja, build, work))
    exercise(probe, work, args.expected_revision)


if __name__ == '__main__':
    main()
