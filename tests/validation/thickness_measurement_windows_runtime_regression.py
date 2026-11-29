#!/usr/bin/env python3
"""Verify directional thickness picks and persisted IFC/glTF source anchors on Windows."""

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import shutil

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import (
    FIXTURES, PROJECT_HOOK, REPO, ReviewEditor, compile_project_probe, digest,
    link_probe, manifest, release_capture, release_ninja, verify_validation,
)


OCCURRENCES = {'glTF slab': (-.052, 0), 'Mirrored glTF slab': (-.016, 1), 'IFC slab': (.036, None)}
PROBE_BRIDGE = r'''#pragma once
#include "Container/utility/GuiManager.h"
namespace thickness_replay_test {
inline std::optional<container::ui::MeasurementThicknessControls> controls;
inline std::string diagnostic;
struct ScopedProbe {
  explicit ScopedProbe(container::ui::MeasurementThicknessControls requested) {
    controls = requested;
    diagnostic.clear();
  }
  ~ScopedProbe() { controls.reset(); }
};
}
'''
PROBE_ACTION = r'''      if (action == "probe-thickness") {
        ui::MeasurementThicknessControls controls;
        if (probe.contains("direction")) {
          const auto direction = probe.at("direction").get<std::array<double, 3>>();
          controls.directionMode = util::ReviewMeasurementThicknessMode::ExplicitWorld;
          controls.worldDirection = {direction[0], direction[1], direction[2]};
        }
        const thickness_replay_test::ScopedProbe scope(controls);
        const auto values = probe.at("position").get<std::array<double, 3>>();
        const auto ext = svc_.swapChainManager.extent();
        const auto projected = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj),
            glm::dvec2(ext.width, ext.height), glm::dvec3(values[0], values[1], values[2]));
        if (!projected) throw std::runtime_error("Test thickness entry is outside the viewport");
        updateMeasurementAtCursor(projected->screenPixels.x, projected->screenPixels.y, true);
        const auto rejection = probe.value("rejection", std::string{});
        const bool saved = gui.finishMeasurement();
        if (rejection.empty()) {
          if (!saved) throw std::runtime_error("Thickness save failed: " + thickness_replay_test::diagnostic);
          auto records = gui.measurementAnnotations();
          records.back().name = probe.at("name").get<std::string>();
          records.back().displayUnit = util::ReviewMeasurementDisplayUnit::Millimeters;
          gui.restoreMeasurementAnnotations(records);
        } else if (saved || thickness_replay_test::diagnostic.find(rejection) == std::string::npos) {
          throw std::runtime_error("Expected rejected thickness: " + thickness_replay_test::diagnostic);
        }
      } else if (action == "pick-measurement") {'''


def compile_thickness_probe(ninja, build, work):
    bridge = work / 'ThicknessReplayBridge.h'
    bridge.write_text(PROBE_BRIDGE, encoding='utf-8')
    gui = REPO / 'src/utility/GuiManager.cpp'
    source = '#include "' + bridge.as_posix() + '"\n' + gui.read_text(encoding='utf-8')
    source = replace_once(source, 'GuiManager::MeasurementMode GuiManager::measurementDraftMode() const {\n',
        'GuiManager::MeasurementMode GuiManager::measurementDraftMode() const {\n'
        '  if (thickness_replay_test::controls) return MeasurementMode::Thickness;\n')
    source = replace_once(source, 'const MeasurementThicknessControls &GuiManager::measurementThicknessControls() const {\n',
        'const MeasurementThicknessControls &GuiManager::measurementThicknessControls() const {\n'
        '  if (thickness_replay_test::controls) return *thickness_replay_test::controls;\n')
    source = replace_once(source, 'void GuiManager::setMeasurementThicknessPreview(MeasurementThicknessPreview preview) {\n',
        'void GuiManager::setMeasurementThicknessPreview(MeasurementThicknessPreview preview) {\n'
        '  if (thickness_replay_test::controls) thickness_replay_test::diagnostic = preview.diagnostic;\n')
    hook = replace_once(PROJECT_HOOK, '      if (action == "pick-measurement") {', PROBE_ACTION)
    return [
        compile_copy(ninja, build, work, gui, source, 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'),
        compile_project_probe(ninja, build, work, hook, bridge),
    ]


def check_project(project, missing_ifc=False):
    assert project['version'] == 5, project.keys()
    rows = {row['name']: row for row in project['measurements']}
    assert len(project['measurements']) == 6 and len(rows) == 6, rows.keys()
    for name, (x, gltf_node) in OCCURRENCES.items():
        for mode, distance, direction in (('inwardNormal', .004, (0, 0, -1)),
                                           ('explicitWorld', .005, (.6, 0, -.8))):
            row = rows[name + ' ' + mode]
            status = 'unresolved' if missing_ifc and gltf_node is None else 'verified'
            assert row['kind'] == 'thickness' and row['status'] == status, row
            assert row['canonicalUnit'] == 'm' and row['displayUnit'] == 'mm', row
            assert math.isclose(row['canonicalValue'], distance, abs_tol=2e-7), row
            assert row['thickness']['mode'] == mode, row
            assert math.dist(row['thickness']['direction'], direction) < 1e-7, row
            entry, exit = row['anchors']
            assert math.dist(entry['worldPosition'], (x + .003, .002, 0)) < 2e-7, row
            assert math.dist(exit['worldPosition'], (x + .003 + distance * direction[0], .002, -.004)) < 2e-7, row
            for anchor in (entry, exit):
                assert anchor['fromGeometry'] and anchor['status'] == status and anchor['worldFace'], anchor
                source = anchor['source']
                assert source and math.isclose(sum(source['barycentric']), 1.0, abs_tol=1e-10), anchor
                if gltf_node is None:
                    assert source['object']['sourceKey'] == 'bim', anchor
                    assert source['object']['ifcGuid'] == '1' + 'F' * 21, anchor
                else:
                    assert source['object']['sourceKey'] == 'primary', anchor
                    assert source['object']['gltfSourceNode'] == gltf_node, anchor
            assert entry['source']['triangle'] != exit['source']['triangle'], row
    return rows


def verify_reopen(authored, reopened):
    for name, row in reopened.items():
        before = authored[name]
        for a, b in zip(before['anchors'], row['anchors']):
            assert math.dist(a['worldPosition'], b['worldPosition']) < 1e-8, name
            assert a['source'] | {'barycentric': b['source']['barycentric']} == b['source'], name
            assert math.dist(a['source']['barycentric'], b['source']['barycentric']) < 1e-6, name


def exercise(probe, production, work, expected_revision):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1200', '--height', '800', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]
    primary = Path(shutil.copy2(FIXTURES / 'local-thickness-metres.gltf', work))
    bim = Path(shutil.copy2(FIXTURES / 'local-thickness-millimetres.ifc', work))
    hashes = {path.name: digest(path) for path in (primary, bim)}
    project = work / 'thickness.vsrproject'
    editor = ReviewEditor(probe, work / 'author', environment, [*options, '--model', str(primary),
        '--bim-model', str(bim), '--camera-position', '0', '0', '.19', '--camera-target', '0', '0', '0',
        '--review-recovery-dir', str(work / 'author-recovery')])
    try:
        editor.state('both slab sources loaded', lambda state: not state['loading'] and state['primary'] and state['bim'])
        for name, (x, _) in OCCURRENCES.items():
            position = [x + .003, .002, 0]
            editor.command('probe-thickness', position=position, name=name + ' inwardNormal')
            editor.command('probe-thickness', position=position, name=name + ' explicitWorld', direction=[.6, 0, -.8])
        editor.command('probe-thickness', position=[.039, .002, 0], direction=[1, 0, 0], rejection='graz')
        editor.command('save', path=str(project))
        authored = check_project(manifest(project))
        editor.command('close')
        result = editor.process.wait(60)
        assert result == 0, (hex(result & 0xffffffff), editor.log)
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    original = digest(project)
    reopened = work / 'reopened.vsrproject'
    telemetry = release_capture(production, work, environment, options, project, reopened)
    build = telemetry['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        assert build['revision'].startswith(expected_revision) and not build['revision'].endswith('-dirty'), build
    rows = check_project(manifest(reopened))
    verify_reopen(authored, rows)

    stale_dir = work / 'missing-ifc'
    stale_dir.mkdir()
    parked = bim.with_suffix('.parked')
    bim.rename(parked)
    try:
        stale = stale_dir / 'stale.vsrproject'
        release_capture(production, stale_dir, environment, options, project, stale)
        stale_rows = check_project(manifest(stale), missing_ifc=True)
        verify_reopen(authored, stale_rows)
        for name, row in stale_rows.items():
            if name.startswith('IFC'):
                restored = row | {'status': 'verified', 'anchors': [a | {'status': 'verified'} for a in row['anchors']]}
                assert restored == authored[name], row
    finally:
        parked.rename(bim)
    assert hashes == {path.name: digest(path) for path in (primary, bim)} and digest(project) == original
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': build, 'measurements': rows, 'missingIfcPreservedLastThickness': True,
        'inputSha256': hashes, 'reviewSha256': original,
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified six normal and oblique thickness measurements and both source anchors.', flush=True)


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('--build-dir', required=True, type=Path)
    args.add_argument('--output-dir', required=True, type=Path)
    args.add_argument('--expected-revision')
    args.add_argument('--probe-exe', type=Path, help='Reuse a probe linked against the same Release build')
    options = args.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This native thickness replay requires Windows')
    build = options.build_dir.resolve(strict=True)
    work = options.output_dir.resolve() / datetime.now(timezone.utc).strftime('thickness-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    if options.probe_exe:
        probe = options.probe_exe.resolve(strict=True)
    else:
        ninja = release_ninja(build)
        probe = link_probe(ninja, build, work, compile_thickness_probe(ninja, build, work))
    exercise(probe, build / 'VulkanSceneRenderer.exe', work, options.expected_revision)


if __name__ == '__main__':
    main()
