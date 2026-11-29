"""Pick, save, reopen and check IFC/glTF circular review dimensions on Windows."""

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import shutil

from keyboard_review_windows_runtime_regression import compile_copy, replace_once
from review_project_windows_runtime_regression import (
    FIXTURES, REPO, ReviewEditor, compile_project_probe, digest, link_probe,
    manifest, release_capture, release_ninja, verify_validation,
)


CENTERS = {'glTF left': -.06, 'glTF right': -.02, 'IFC left': .02, 'IFC right': .06}
NORMAL = (0.0, -.5, math.sqrt(3) / 2)


def compile_circle_probe(ninja, build, work):
    gui = REPO / 'src/utility/GuiManager.cpp'
    source = replace_once(gui.read_text(encoding='utf-8'),
        'GuiManager::MeasurementMode GuiManager::measurementDraftMode() const {\n'
        '  if (!measurementEditingIndex_)\n    return measurementMode_;',
        'GuiManager::MeasurementMode GuiManager::measurementDraftMode() const {\n'
        '  if (!measurementEditingIndex_)\n    return MeasurementMode::Circle;')
    # The private copy selects the existing tool. The editor still snaps real
    # source points, records their witnesses, fits the circle, and saves it.
    gui_target = 'src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj'
    return [compile_copy(ninja, build, work, gui, source, gui_target),
            compile_project_probe(ninja, build, work)]


def check_project(project, stale_ifc=False):
    assert project['version'] == 4, project.keys()
    circles = {record['name']: record for record in project['measurements']}
    assert set(circles) == set(CENTERS), circles.keys()
    gltf_instances = set()
    ifc_guids = set()
    for name, center in CENTERS.items():
        record = circles[name]
        bim = name.startswith('IFC')
        status = 'unresolved' if bim and stale_ifc else 'verified'
        assert record['status'] == status and record['kind'] == 'circle', record
        assert record['displayUnit'] == 'mm' and record['canonicalUnit'] == 'm', record
        assert math.isclose(record['canonicalValue'], .02, abs_tol=2e-7), record
        fit = record['circle']
        scale = record['metersPerRendererUnit']
        assert fit['mode'] == 'rimPoints' and fit['sampleCount'] == 4, fit
        assert math.dist(fit['center'], (center, 0, 0)) * scale < 2e-7, fit
        assert abs(sum(a * b for a, b in zip(fit['axis'], NORMAL))) > .999999, fit
        assert math.isclose(fit['radius'] * scale, .01, abs_tol=1e-7), fit
        assert math.isclose(fit['coverageDegrees'], 270, abs_tol=.02), fit
        assert 0 <= fit['radialRms'] <= fit['radialTolerance'], fit
        assert 0 <= fit['radialMaximum'] <= fit['radialTolerance'], fit
        assert 0 <= fit['planarityMaximum'] <= fit['planarityTolerance'], fit
        objects = [anchor['source']['object'] for anchor in record['anchors']]
        assert len(objects) == 4 and all(anchor['status'] == status for anchor in record['anchors']), record
        assert all(obj['sourceKey'] == ('bim' if bim else 'primary') for obj in objects), objects
        key = 'ifcGuid' if bim else 'gltfInstance'
        values = {obj[key] for obj in objects}
        assert len(values) == 1 and None not in values and '' not in values, objects
        (ifc_guids if bim else gltf_instances).update(values)
    assert gltf_instances == {0, 1}, gltf_instances
    assert ifc_guids == {'1' + 'E' * 21, '2' + 'E' * 21}, ifc_guids
    return circles


def verify_reopen(previous, observed, stale_ifc=False):
    for name, previous_circle in previous.items():
        current_circle = observed[name]
        if stale_ifc and name.startswith('IFC'):
            restored = current_circle | {'status': 'verified', 'anchors': [
                anchor | {'status': 'verified'} for anchor in current_circle['anchors']
            ]}
            assert restored == previous_circle, current_circle
        for key in ('canonicalValue', 'metersPerRendererUnit'):
            assert math.isclose(previous_circle[key], current_circle[key], rel_tol=1e-9)
        old_fit, new_fit = previous_circle['circle'], current_circle['circle']
        for key in ('radialRms', 'radialMaximum', 'planarityMaximum', 'radialTolerance', 'planarityTolerance'):
            assert math.isclose(old_fit[key], new_fit[key], abs_tol=1e-8), (old_fit, new_fit)
        for old, new in zip(previous_circle['anchors'], current_circle['anchors']):
            assert old['source'] == new['source'], (old, new)
            assert math.dist(old['worldPosition'], new['worldPosition']) < 1e-8, (old, new)


def exercise(probe, production, work, expected_revision):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '1200', '--height', '800', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]
    primary = Path(shutil.copy2(FIXTURES / 'tilted-rims-metres.gltf', work))
    bim = Path(shutil.copy2(FIXTURES / 'tilted-rims-millimetres.ifc', work))
    hashes = {primary.name: digest(primary), bim.name: digest(bim)}
    project = work / 'circle-review.vsrproject'
    editor = ReviewEditor(probe, work / 'author', environment, [*options, '--model', str(primary),
        '--bim-model', str(bim), '--camera-position', '0', '0', '.19', '--camera-target', '0', '0', '0',
        '--review-recovery-dir', str(work / 'author-recovery')])
    try:
        editor.state('both rim sources loaded', lambda state: not state['loading'] and state['primary'] and state['bim'])
        # Move a quarter millimetre into the annulus so the ray intersects a
        # triangle even if floating point rounds away from the boundary vertex.
        r = .01025
        for name, x in CENTERS.items():
            points = [[x+r, 0, 0], [x, r*NORMAL[2], -r*NORMAL[1]],
                      [x-r, 0, 0], [x, -r*NORMAL[2], r*NORMAL[1]]]
            editor.command('pick-measurement', name=name, positions=points, millimeters=True)
        editor.command('save', path=str(project))
        captured = check_project(manifest(project))
        editor.command('close')
        result = editor.process.wait(60)
        assert result == 0, (result, editor.log)
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    original_hash = digest(project)
    reopened = work / 'reopened.vsrproject'
    telemetry = release_capture(production, work, environment, [*options, '--review-recovery-dir', str(work / 'recovery')],
                                project, reopened)
    assert telemetry['build']['configuration'] == 'Release', telemetry['build']
    if expected_revision:
        revision = telemetry['build']['revision']
        assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), telemetry['build']
    assert all(row['status'] == 'Verified' for row in telemetry['reviewProject']['measurements']), telemetry['reviewProject']
    verify_reopen(captured, check_project(manifest(reopened)))

    # The standard Release executable must retain the last fit if an exact
    # bound source is unavailable, without promoting stale geometry to Verified.
    stale_directory = work / 'missing-source'
    stale_directory.mkdir()
    parked = bim.with_suffix('.parked')
    bim.rename(parked)
    try:
        stale = work / 'stale.vsrproject'
        release_capture(production, stale_directory, environment,
            [*options, '--review-recovery-dir', str(work / 'recovery')], project, stale)
        verify_reopen(captured, check_project(manifest(stale), stale_ifc=True), stale_ifc=True)
    finally:
        parked.rename(bim)
    assert hashes == {path.name: digest(path) for path in (primary, bim)} and digest(project) == original_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': telemetry['build'], 'circles': captured, 'inputSha256': hashes,
        'missingSourceRetainedLastFit': True, 'reviewSha256': original_hash,
    }, indent=2) + '\n', encoding='utf-8')
    print('Reopened four verified 20 mm circles with distinct IFC/glTF instance witnesses and preserved the last IFC fit when missing.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--output-dir', required=True, type=Path)
    parser.add_argument('--probe-exe', type=Path, help='Reuse a matching private test executable')
    parser.add_argument('--expected-revision', help='Require a clean renderer build at this commit or prefix')
    args = parser.parse_args()
    if os.name != 'nt':
        raise RuntimeError('This release check requires Windows')
    build = args.build_dir.resolve(strict=True)
    work = args.output_dir.resolve() / datetime.now(timezone.utc).strftime('circle-review-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    production = (build / 'VulkanSceneRenderer.exe').resolve(strict=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, compile_circle_probe(ninja, build, work))
    exercise(probe, production, work, args.expected_revision)


if __name__ == '__main__':
    main()
