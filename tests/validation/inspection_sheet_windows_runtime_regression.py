"""Verify a native inspection sheet against model picks and registered survey observations."""

import argparse
import csv
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shutil

from keyboard_review_windows_runtime_regression import replace_once
from review_project_windows_runtime_regression import (
    CAMERA, PROJECT_HOOK, ReviewEditor, compile_project_probe, digest, link_probe,
    make_fixtures, manifest, release_capture, release_ninja, sources, verify_picks, verify_validation,
)


SURVEY_CASES = (
    ('Survey 19.94 mm', 19.94, 'mm', 'belowLowerLimit'),
    ('Survey 19.95 mm', 19.95, 'mm', 'pass'),
    ('Survey 20.10 mm', 20.10, 'mm', 'pass'),
    ('Survey 20.11 mm', 20.11, 'mm', 'aboveUpperLimit'),
    ('Survey 20.104 mm', 20.104, 'mm', 'aboveUpperLimit'),
    ('Survey 0.0201 m', 0.0201, 'm', 'pass'),
)
MODEL_RULE = 'IFC member ruler'
REATTACHED_RULE = 'Replacement source ruler'
REPORT_OUTCOMES = {'pass': 'Pass', 'belowLowerLimit': 'Below lower limit',
                   'aboveUpperLimit': 'Above upper limit', 'indeterminate': 'Indeterminate'}

INSPECTION_ACTIONS = r'''      if (action.starts_with("inspection-")) {
        using InspectionCommand = ui::ReviewInspectionCommand;
        ui::ReviewInspectionRequest request;
        if (action == "inspection-add") {
          request.command = InspectionCommand::AddCharacteristic;
          auto& rule = request.characteristic;
          rule.name = probe.at("name").get<std::string>();
          rule.unit = util::InspectionUnit::Millimeters;
          rule.nominal = probe.at("nominal").get<double>();
          rule.lowerDeviation = probe.at("lowerDeviation").get<double>();
          rule.upperDeviation = probe.at("upperDeviation").get<double>();
        } else if (action == "inspection-export") {
          request.command = InspectionCommand::ExportCsv;
          request.path = probe.at("path").get<std::string>();
        } else if (action == "inspection-attach-survey" || action == "inspection-attach-measurement") {
          if (!reviewInspection_) throw std::runtime_error("Test inspection sheet is unavailable");
          const auto name = probe.at("name").get<std::string>();
          const auto check = std::ranges::find(reviewInspection_->checks, name, &util::InspectionCharacteristic::name);
          if (check == reviewInspection_->checks.end()) throw std::runtime_error("Test characteristic is unavailable");
          request.characteristicId = check->id;
          if (action == "inspection-attach-survey") {
            request.command = InspectionCommand::AttachSurvey;
            request.path = probe.at("path").get<std::string>();
          } else {
            request.command = InspectionCommand::AttachMeasurement;
          }
        } else {
          throw std::runtime_error("Unknown test inspection action");
        }
        if (probe.contains("measurement")) {
          const auto records = gui.measurementAnnotations();
          const auto title = probe.at("measurement").get<std::string>();
          const auto record = std::ranges::find(records, title, &util::ReviewMeasurement::name);
          if (record == records.end()) throw std::runtime_error("Test saved measurement is unavailable");
          request.measurementId = record->id;
        }
        applyReviewInspectionRequest(request);
      } else if (action == "pick-measurement") {'''


def compile_inspection_probe(ninja, build, work):
    hook = replace_once(PROJECT_HOOK, '      if (action == "pick-measurement") {', INSPECTION_ACTIONS)
    return compile_project_probe(ninja, build, work, hook)


def fingerprint(path):
    return {'sha256': digest(path), 'byteSize': path.stat().st_size}


def make_survey(work):
    work.mkdir()
    dataset = work / 'registered-dataset.csv'
    with dataset.open('w', encoding='utf-8', newline='') as stream:
        writer = csv.writer(stream)
        writer.writerow(('reference', 'value', 'unit'))
        writer.writerows((name, value, unit) for name, value, unit, _ in SURVEY_CASES)
    dataset_revision = fingerprint(dataset)
    readings = {}
    for index, (name, value, unit, _) in enumerate(SURVEY_CASES, start=1):
        path = work / f'observation-{index}.json'
        payload = {
            'format': 'container.registered-survey-observation', 'version': 1,
            'reference': name, 'registration': 'Inspection grid A', 'datasetRevision': dataset_revision,
            'value': value, 'unit': unit, 'verified': True,
        }
        path.write_text(json.dumps(payload, indent=2) + '\n', encoding='utf-8')
        readings[name] = path
    return dataset, readings


def revision_rows(provenance):
    sources_by_key = {row['sourceKey']: row['fingerprint'] for row in provenance['sources']}
    assert len(sources_by_key) == len(provenance['sources']), provenance
    return sources_by_key


def verify_model_provenance(provenance, annotation, key):
    assert provenance['origin'] == 'modelGeometry' and provenance['reference'] == str(annotation['id']), provenance
    assert provenance['registration'] == '', provenance
    source_objects = [anchor['source']['object'] for anchor in annotation['anchors']]
    assert all(obj['sourceKey'] == key and obj['fingerprint'] == source_objects[0]['fingerprint']
               for obj in source_objects), source_objects
    assert revision_rows(provenance) == {key: source_objects[0]['fingerprint']}, provenance


def verify_survey_provenance(provenance, name, dataset, path):
    assert provenance['origin'] == 'registeredSurvey' and provenance['reference'] == name, provenance
    assert provenance['registration'] == 'Inspection grid A', provenance
    assert revision_rows(provenance) == {
        'survey dataset': fingerprint(dataset), 'registered survey observation': fingerprint(path),
    }, provenance


def verify_author_manifest(project, dataset, readings):
    assert project['version'] == 6, project.keys()
    measurements = verify_picks(project)
    checks = {check['name']: check for check in project['inspectionChecks']}
    assert set(checks) == {MODEL_RULE, REATTACHED_RULE, *readings} and len(project['inspectionChecks']) == len(checks), checks
    for name in (MODEL_RULE, REATTACHED_RULE):
        rule = checks[name]
        current = measurements['IFC ruler' if name == MODEL_RULE else 'glTF ruler']
        assert rule['measurementId'] == current['id'] and rule['survey'] is None, rule
        assert rule['unit'] == 'mm' and rule['nominal'] == 2000, rule
        verify_model_provenance(rule['baseline'], measurements['IFC ruler'], 'bim')
    for name, value, unit, _ in SURVEY_CASES:
        check = checks[name]
        survey = check['survey']
        assert check['nominal'] == 20.0 and check['measurementId'] is None and check['unit'] == 'mm', check
        assert survey['value'] == value and survey['unit'] == unit and survey['verified'], survey
        assert check['baseline'] == survey['provenance'], check
        verify_survey_provenance(survey['provenance'], name, dataset, readings[name])
    assert all(check['lowerDeviation'] == -.05 and check['upperDeviation'] == .10 and
               check['includeLower'] and check['includeUpper'] for check in checks.values()), checks
    return checks, measurements


def verify_csv(path, checks, measurements, dataset, readings):
    with path.open(encoding='utf-8', newline='') as stream:
        ordered = list(csv.DictReader(stream))
    rows = {row['name']: row for row in ordered}
    assert rows.keys() == checks.keys() and len(rows) == len(ordered), rows.keys()
    for name, value, unit, outcome in SURVEY_CASES:
        row = rows[name]
        canonical = value / 1000.0 if unit == 'mm' else value
        assert row['canonical_unit'] == 'm' and float(row['canonical_measured']) == canonical, row
        assert float(row['canonical_lower_limit']) == .01995 and float(row['canonical_upper_limit']) == .0201, row
        assert float(row['canonical_signed_deviation']) == canonical - .02, row
        assert row['outcome'] == outcome and row['indeterminate_reason'] == 'none', row
        assert row['observation_origin'] == 'registeredSurvey' and row['measurement_id'] == '', row
        assert row['different_source_revision'] == 'false', row
        verify_survey_provenance(json.loads(row['current_provenance_json']), name, dataset, readings[name])
        assert json.loads(row['baseline_provenance_json']) == checks[name]['baseline'], row
        if value == 20.104:
            assert format(float(row['measured']), '.2f') == '20.10' and row['outcome'] == 'aboveUpperLimit', row
    for name, annotation, key in ((MODEL_RULE, 'IFC ruler', 'bim'), (REATTACHED_RULE, 'glTF ruler', 'primary')):
        row = rows[name]
        record = measurements[annotation]
        assert row['outcome'] == 'pass' and row['indeterminate_reason'] == 'none', row
        assert row['observation_origin'] == 'modelGeometry' and int(row['measurement_id']) == record['id'], row
        assert row['measurement_kind'] == 'twoPoint' and row['measurement_status'] == 'verified', row
        assert float(row['canonical_measured']) == record['canonicalValue'], row
        assert row['different_source_revision'] == ('true' if name == REATTACHED_RULE else 'false'), row
        assert json.loads(row['baseline_provenance_json']) == checks[name]['baseline'], row
        verify_model_provenance(json.loads(row['current_provenance_json']), record, key)
    assert all(row['include_lower'] == row['include_upper'] == 'true' and
               float(row['lower_deviation']) == -.05 and float(row['upper_deviation']) == .10
               for row in rows.values()), rows
    return rows


def verify_telemetry(report, missing_ifc=False):
    checks = {check['name']: check for check in report['inspectionChecks']}
    expected = {name: outcome for name, _, _, outcome in SURVEY_CASES}
    expected.update({MODEL_RULE: 'indeterminate' if missing_ifc else 'pass', REATTACHED_RULE: 'pass'})
    assert checks.keys() == expected.keys() and len(checks) == len(report['inspectionChecks']), checks.keys()
    for name, outcome in expected.items():
        check = checks[name]
        assert check['outcome'] == REPORT_OUTCOMES[outcome] and check['unit'] == 'mm', check
        assert check['differentSourceRevision'] is (name == REATTACHED_RULE), check
        nominal = 2000.0 if name in (MODEL_RULE, REATTACHED_RULE) else 20.0
        assert check['lowerLimit'] == nominal - .05 and check['upperLimit'] == nominal + .10, check
        if missing_ifc and name == MODEL_RULE:
            assert check['measured'] is None and check['signedDeviation'] is None, check
            assert check['reason'] == 'The measurement anchors could not be resolved', check
        else:
            assert check['measured'] is not None and check['signedDeviation'] is not None and not check['reason'], check
    return checks


def exercise(probe, production, work, expected_revision):
    (work / 'vk_layer_settings.txt').write_text('khronos_validation.validate_sync = true\n', encoding='ascii')
    environment = {**os.environ, 'VK_LAYER_SETTINGS_PATH': str(work), 'VK_LOADER_DEBUG': 'layer',
                   'VK_LOADER_LAYERS_DISABLE': '~implicit~'}
    options = ['--hidden', '--validation', '--width', '900', '--height', '640', '--msaa', '1',
               '--no-taa', '--no-bloom', '--no-ddgi', '--no-ray-query', '--no-native-ray-cache',
               '--render-technique', 'deferred-raster', '--sky', 'plain', '--asset-cache-dir', str(work / 'cache')]
    bundle = work / 'source-bundle'
    primary, bim = make_fixtures(bundle)
    dataset, readings = make_survey(work / 'survey')
    inputs = {str(path.relative_to(work)): digest(path) for path in (primary, bim, dataset, *readings.values())}
    project, table = bundle / 'inspection.vsrproject', work / 'inspection.csv'
    editor = ReviewEditor(probe, work / 'author', environment, [*options,
        '--model', str(primary), '--bim-model', str(bim), '--camera-position', *map(str, CAMERA),
        '--camera-target', '4', '1', '-2', '--review-recovery-dir', str(work / 'author-recovery')])
    try:
        editor.state('both ruler sources loaded', lambda state: not state['loading'] and state['primary'] and state['bim'])
        editor.command('pick-measurement', name='IFC ruler', positions=[[1, 1, -2], [3, 1, -2]], millimeters=True)
        editor.command('pick-measurement', name='glTF ruler', positions=[[5, 1, -2], [7, 1, -2]], millimeters=False)
        rule = {'lowerDeviation': -.05, 'upperDeviation': .10}
        for name in (MODEL_RULE, REATTACHED_RULE):
            editor.command('inspection-add', name=name, nominal=2000.0, measurement='IFC ruler', **rule)
        editor.command('inspection-attach-measurement', name=REATTACHED_RULE, measurement='glTF ruler')
        for name, path in readings.items():
            editor.command('inspection-add', name=name, nominal=20.0, **rule)
            editor.command('inspection-attach-survey', name=name, path=str(path))
        saved = editor.command('save', path=str(project))
        verify_telemetry(saved['reviewProject'])
        captured = manifest(project)
        checks, annotations = verify_author_manifest(captured, dataset, readings)
        editor.command('inspection-export', path=str(table))
        rows = verify_csv(table, checks, annotations, dataset, readings)
        editor.command('close')
        result = editor.process.wait(60)
        if result != 0:
            raise RuntimeError(f'Author probe exited with {result} (0x{result & 0xffffffff:08x}); see {editor.log}')
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)

    project_hash = digest(project)
    reopen_options = [*options, '--review-recovery-dir', str(work / 'release-recovery')]
    reopened = bundle / 'reopened.vsrproject'
    telemetry = release_capture(production, work, environment, reopen_options, project, reopened)
    build = telemetry['build']
    assert build['configuration'] == 'Release', build
    if expected_revision:
        revision = build['revision']
        assert revision.startswith(expected_revision) and not revision.endswith('-dirty'), build
    verified = verify_telemetry(telemetry['reviewProject'])
    reopened_manifest = manifest(reopened)
    assert reopened_manifest['version'] == 6 and reopened_manifest['inspectionChecks'] == captured['inspectionChecks']

    # Use a separate project directory with just the primary source so the
    # original bundle and the registered input files stay unchanged.
    missing = work / 'missing-ifc'
    missing.mkdir()
    shutil.copy2(primary, missing / primary.name)
    missing_project = Path(shutil.copy2(project, missing))
    stale = missing / 'stale.vsrproject'
    stale_telemetry = release_capture(production, missing, environment, reopen_options, missing_project, stale)
    assert sources(stale_telemetry['reviewProject'])['bim']['status'] == 'missing', stale_telemetry['reviewProject']
    indeterminate = verify_telemetry(stale_telemetry['reviewProject'], missing_ifc=True)
    stale_manifest = manifest(stale)
    assert stale_manifest['version'] == 6 and stale_manifest['inspectionChecks'] == captured['inspectionChecks']
    stale_ifc = next(record for record in stale_manifest['measurements'] if record['name'] == 'IFC ruler')
    assert stale_ifc['status'] == 'unresolved' and all(anchor['status'] == 'unresolved' for anchor in stale_ifc['anchors'])
    assert stale_ifc | {'status': 'verified', 'anchors': [anchor | {'status': 'verified'}
            for anchor in stale_ifc['anchors']]} == annotations['IFC ruler'], stale_ifc
    assert inputs == {relative: digest(work / relative) for relative in inputs} and digest(project) == project_hash
    (work / 'proof-summary.json').write_text(json.dumps({
        'build': build, 'inputSha256': inputs, 'inspectionProjectSha256': project_hash,
        'baselineChecks': checks, 'inspectionCsv': rows, 'reopenedChecks': verified,
        'missingIfcChecks': indeterminate,
    }, indent=2) + '\n', encoding='utf-8')
    print('Verified persisted model and survey inspections, exact CSV tolerance outcomes, and missing IFC indeterminate.')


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
    work = args.output_dir.resolve() / datetime.now(timezone.utc).strftime('inspection-sheet-%Y%m%d-%H%M%S-%f')
    work.mkdir(parents=True)
    print(f'Evidence {work}', flush=True)
    production = (build / 'VulkanSceneRenderer.exe').resolve(strict=True)
    ninja = release_ninja(build)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else link_probe(
        ninja, build, work, [compile_inspection_probe(ninja, build, work)])
    exercise(probe, production, work, args.expected_revision)


if __name__ == '__main__':
    main()
