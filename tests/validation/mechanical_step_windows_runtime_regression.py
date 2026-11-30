"""Check the converted shared-brackets AP242 fixture in the Windows Release editor.

Run in the Visual Studio developer shell for a Ninja Release build with Vulkan
validation available. Pass the GLB converted from shared-brackets-ap242.step.
Only the resulting GLB is copied into the deployment directory.
"""

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import shutil

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import (
    PROJECT_HOOK, REPO, ReviewEditor, compile_project_probe, digest, link_probe,
    manifest, release_capture, release_ninja, verify_validation,
)


SOURCE = REPO / 'tests/fixtures/mechanical_step/shared-brackets-ap242.step'
ASSEMBLY = 'Shared bracket assembly'
BRACKETS = {
    'Bracket A': ((-.045, .008, -.007), (-.025, .008, -.007)),
    'Bracket B': ((.042, -.003, .012), (.042, -.003, -.008)),
}
SEEDS = {
    'Bracket A': ((-.04465, .008, -.00735), (-.02535, .008, -.00735)),
    'Bracket B': ((.04235, -.003, .01165), (.04235, -.003, -.00765)),
}

SCENE_OBSERVATION = r'''
      if (action == "snapshot" && !modelLoadPending() && subs_.sceneManager) {
        const auto &source = subs_.sceneManager->animationSource();
        response["nodes"] = nlohmann::json::object();
        for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
          const auto *node = sceneGraph_.getNode(index);
          if (!node || node->sourceNodeIndex < 0 || size_t(node->sourceNodeIndex) >= source.nodes.size()) continue;
          const auto &authored = source.nodes[size_t(node->sourceNodeIndex)];
          if (node->name != authored.name) continue;
          const auto &world = node->worldTransform;
          const auto point = [](glm::vec4 value) { return std::array{value.x, value.y, value.z}; };
          const auto *parent = sceneGraph_.getNode(node->parent);
          nlohmann::json row{{"sourceNode", node->sourceNodeIndex}, {"mesh", authored.mesh},
                             {"parent", parent ? parent->name : std::string{}},
                             {"origin", point(world[3])}, {"localX", point(world[0])},
                             {"visible", sceneGraph_.isNodeEffectivelyVisible(index)}};
          if (authored.mesh >= 0 && size_t(authored.mesh) < source.meshes.size()) {
            const auto &mesh = source.meshes[size_t(authored.mesh)];
            row["meshName"] = mesh.name;
            if (!mesh.primitives.empty()) {
              const auto material = mesh.primitives.front().material;
              if (material >= 0 && size_t(material) < source.materials.size())
                row["baseColor"] = source.materials[size_t(material)].pbrMetallicRoughness.baseColorFactor;
            }
          }
          response["nodes"].emplace(authored.name, std::move(row));
        }
      }
'''


def build_probe(build, work):
    ninja = release_ninja(build)
    hook = replace_once(PROJECT_HOOK, '      appendReviewProjectTelemetry(response);',
                        SCENE_OBSERVATION + '      appendReviewProjectTelemetry(response);')
    # Exercise the regular viewport measurement path with Vertex snap selected.
    gui = REPO / 'src/utility/GuiManager.cpp'
    code = replace_once(gui.read_text(encoding='utf-8'), '  return measureSnapMode_;',
                        '  return MeasurementSnapKind::Vertex;')
    objects = [compile_project_probe(ninja, build, work, hook),
               compile_copy(ninja, build, work, gui, code,
                            'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj')]
    return link_probe(ninja, build, work, objects)


def near(observed, expected, tolerance=2e-7):
    assert len(observed) == len(expected) and math.dist(observed, expected) < tolerance, (observed, expected)


def check_scene(nodes):
    assembly, a, b, spacer = (nodes[name] for name in (ASSEMBLY, *BRACKETS, 'Spacer C'))
    assert assembly['mesh'] == -1, assembly
    assert all(row['parent'] == ASSEMBLY and row['visible'] for row in (a, b, spacer)), nodes
    assert a['mesh'] == b['mesh'] >= 0 and spacer['mesh'] != a['mesh'], nodes
    assert a['sourceNode'] != b['sourceNode'], nodes
    assert a['meshName'] == b['meshName'] == 'Shared bracket' and spacer['meshName'] == 'Copper spacer', nodes
    near(a['origin'], (-.045, .003, -.007))
    near(b['origin'], (.042, -.008, .012))
    near(spacer['origin'], (.002, -.013, -.028))
    near(a['localX'], (1, 0, 0))
    near(b['localX'], (0, 0, -1))
    near(a['baseColor'], (.08, .22, .78, 1))
    near(b['baseColor'], a['baseColor'])
    near(spacer['baseColor'], (.82, .30, .06, 1))


def check_measurements(project, nodes):
    rulers = {row['name']: row for row in project['measurements']}
    assert set(rulers) == BRACKETS.keys() and len(project['measurements']) == len(BRACKETS), rulers
    for name, points in BRACKETS.items():
        ruler = rulers[name]
        assert ruler['kind'] == 'twoPoint' and ruler['status'] == 'verified', ruler
        assert ruler['canonicalUnit'] == 'm' and ruler['displayUnit'] == 'mm', ruler
        assert ruler['calibrationStatus'] == 'known' and ruler['metersPerRendererUnit'] == 1, ruler
        assert math.isclose(ruler['canonicalValue'], .020, abs_tol=2e-7), ruler
        assert len(ruler['anchors']) == 2, ruler
        for anchor, point in zip(ruler['anchors'], points):
            assert anchor['fromGeometry'] and anchor['status'] == 'verified' and anchor['snapKind'] == 'vertex', anchor
            near(anchor['worldPosition'], point)
            obj = anchor['source']['object']
            assert obj['sourceKey'] == 'primary' and obj['gltfSourceNode'] == nodes[name]['sourceNode'], obj
    return rulers


def exercise(probe, production, work, glb, expected_revision):
    deployment = work / 'deployment'
    deployment.mkdir()
    model = Path(shutil.copy2(glb, deployment / 'shared-brackets.glb'))
    source_hash = digest(SOURCE)
    model_hash = digest(model)
    assert list(deployment.iterdir()) == [model] and model_hash == digest(glb)
    settings = work / 'vk_layer_settings.txt'
    settings.write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {name: value for name, value in os.environ.items() if not name.startswith(('PYTHON', 'OCCT', 'CASROOT'))}
    environment.update(VK_LAYER_SETTINGS_PATH=str(work), VK_LOADER_DEBUG='layer', VK_LOADER_LAYERS_DISABLE='~implicit~')
    options = ['--hidden', '--validation', '--width', '1200', '--height', '800', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]
    project = work / 'brackets-review.vsrproject'
    editor = ReviewEditor(probe, work / 'author', environment, [*options, '--model', str(model),
        '--camera-position', '0', '.17', '.14', '--camera-target', '0', '-.005', '-.006',
        '--review-recovery-dir', str(work / 'author-recovery')])
    try:
        state = editor.state('deployed GLB loaded', lambda row: not row['loading'] and row.get('primary') and row.get('nodes'))
        assert Path(state['primary']).resolve() == model and not state['bim'], state
        nodes = state['nodes']
        check_scene(nodes)
        for name, seeds in SEEDS.items():
            editor.command('pick-measurement', name=name, positions=seeds, millimeters=True)
        editor.command('save', path=str(project))
        captured = check_measurements(manifest(project), nodes)
        editor.command('close')
        result = editor.process.wait(60)
        assert result == 0, (result, editor.log)
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    reopened = work / 'reopened.vsrproject'
    telemetry = release_capture(production, work, environment, [*options, '--review-recovery-dir', str(work / 'recovery')],
                                project, reopened)
    build = telemetry['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        revision = build['revision']
        assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), build
    assert check_measurements(manifest(reopened), nodes) == captured, reopened
    assert digest(SOURCE) == source_hash and digest(model) == digest(glb) == model_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': build, 'sourceSha256': source_hash, 'glbSha256': model_hash,
        'loadedAssembly': nodes, 'measurements': captured,
    }, indent=2) + '\n', encoding='utf-8')
    print('Opened the standalone GLB, picked both shared bracket occurrences, and verified both 20 mm rulers after Release reopen.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--glb', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This Release editor check requires Windows')
    build = args.build_dir.resolve(strict=True)
    glb = args.glb.resolve(strict=True)
    stamp = datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S-%f')
    work = args.output_dir.resolve() / f'mechanical-step-{stamp}'
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    exercise(probe, (build / 'VulkanSceneRenderer.exe').resolve(strict=True), work, glb, args.expected_revision)


if __name__ == '__main__':
    main()
