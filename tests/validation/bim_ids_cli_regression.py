"""Verify the IDS evaluator's CLI, report format, and exit status contract."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from math import isclose
from pathlib import Path
from shutil import copyfile
import subprocess
from tempfile import TemporaryDirectory


FIXTURES = Path(__file__).resolve().parents[1] / 'fixtures/bim'
IDS = FIXTURES / 'ids'
PROPERTY_WALL = '3000000000000000000067'


def run(tool, model, ids, *options):
    return subprocess.run([str(tool), str(model), str(ids), *map(str, options)],
                          capture_output=True, timeout=40)


def read_report(process, status):
    assert process.returncode == status, (process.returncode, process.stdout, process.stderr)
    report = json.loads(process.stdout)
    assert report['schema'] == 'container.bim-ids-validation' and report['version'] == 1, report
    return report


def check_source(source, path):
    assert Path(source['path']) == path, source
    assert source['sha256'] == sha256(path.read_bytes()).hexdigest(), source
    assert source['bytes'] == path.stat().st_size, source


def check_project(tool, output):
    model = output / 'murs-échantillon.ifc'
    copyfile(FIXTURES / 'revision-before-millimetres.ifc', model)
    passing = read_report(run(tool, model, FIXTURES / 'ids/fire-rating-pass.ids'), 0)
    assert passing['outcome'] == 'pass', passing
    specs = {spec['id']: spec for spec in passing['specifications']}
    assert specs['rated-walls']['applicableCount'] == 1, specs
    assert specs['optional-doors']['applicableCount'] == 0 and specs['optional-doors']['outcome'] == 'pass', specs
    assert specs['prohibited-roof']['applicableCount'] == 0 and specs['prohibited-roof']['outcome'] == 'pass', specs

    ids = output / 'exigence-épreuve.ids'
    copyfile(FIXTURES / 'ids/fire-rating-fail.ids', ids)
    failed = read_report(run(tool, model, ids), 1)
    assert failed['outcome'] == 'fail' and failed['model']['ifcVersion'] == 'IFC4', failed
    check_source(failed['model'], model)
    check_source(failed['ids'], ids)
    specs = {spec['id']: spec for spec in failed['specifications']}
    wall = specs['wall-fire-rating']
    assert wall['applicableCount'] == 4, wall
    assert sum(row['reason'] == 'property-missing' for row in wall['findings']) == 3, wall
    wrong = next(row for row in wall['findings'] if row['reason'] == 'property-value-mismatch')
    assert wrong['requirementId'] == 'wall-fire-rating/requirement-1', wrong
    assert wrong['element']['guid'] == PROPERTY_WALL and wrong['element']['sourceId'] == '#67', wrong
    assert wrong['observed'] == 'EI 60' and 'EI 90' in wrong['expected'], wrong
    door = specs['door-required']
    assert door['applicableCount'] == 0 and door['outcome'] == 'fail', door
    assert door['findings'][0]['reason'] == 'no-applicable-elements' and door['findings'][0]['element'] is None, door
    prohibited = specs['wall-rating-prohibited']
    assert any(row['reason'] == 'prohibited-property' and row['element']['guid'] == PROPERTY_WALL
               for row in prohibited['findings']), prohibited

    target = output / 'rapport-épreuve.json'
    written = run(tool, model, ids, '--report', target)
    assert written.returncode == 1 and not written.stdout, written
    assert json.loads(target.read_bytes()) == failed
    refused = run(tool, model, ids, '--report', model)
    assert refused.returncode == 4, refused
    check_source(failed['model'], model)

    invalid = read_report(run(tool, model, FIXTURES / 'ids/invalid-missing-applicability.ids'), 2)
    assert invalid['outcome'] == 'invalid-ids' and invalid['diagnostics'], invalid
    unsupported = read_report(run(tool, model, FIXTURES / 'ids/unsupported-material.ids'), 3)
    assert unsupported['outcome'] == 'unsupported', unsupported
    assert any(row['facet'] == 'material' and row['reason'] == 'unsupported-requirement'
               for spec in unsupported['specifications'] for row in spec['findings']), unsupported
    missing = run(tool, output / 'missing.ifc', ids)
    assert missing.returncode == 4 and not missing.stdout, missing
    print('Verified passing, failing, invalid and unsupported IDS outcomes, source fingerprints and UTF-8 paths.')


def check_measure(row, data_type, raw, unit, source, canonical_unit, factor, value):
    evidence = row['numeric']
    assert row['observed'] == evidence['rawValue'] == raw, row
    assert evidence['dataType'] == data_type and evidence['unitSource'] == source, row
    assert evidence['rawUnit'] == unit and evidence['canonicalUnit'] == canonical_unit, row
    assert isclose(evidence['factor'], factor, rel_tol=1e-12), row
    assert isclose(evidence['canonicalValue'], value, rel_tol=1e-12), row
    assert evidence['diagnostic'] == '', row


def check_numeric_models(tool, output):
    passing = IDS / 'numeric-ranges.ids'
    tighter = IDS / 'numeric-tight.ids'
    # Independent SI expectations for the same two-metre wall in three projects.
    for name, raw, unit, factor in [('metres', '2.0', 'm', 1),
                                    ('millimetres', '2000.0', 'mm', 0.001),
                                    ('foot', '6.561679790026247', 'FOOT', 0.3048)]:
        model = IDS / f'numeric-{name}.ifc'
        report = read_report(run(tool, model, passing), 0)
        check_source(report['model'], model)
        check_source(report['ids'], passing)
        spec, = report['specifications']
        assert spec['id'] == 'wall-measures' and spec['applicableCount'] == 1, spec
        assert report['outcome'] == spec['outcome'] == 'pass', spec
        rows = spec['findings']
        assert len(rows) == 7, rows
        for number, row in enumerate(rows, 1):
            assert row['outcome'] == 'pass' and row['element']['sourceId'] == '#40', row
            assert row['requirementId'] == f'wall-measures/requirement-{number}', row

        # ClearHeight overrides a 1.5 m type value. DesignHeight is inherited.
        for row in rows[:2]:
            check_measure(row, 'IFCLENGTHMEASURE', raw, unit, 'project', 'm', factor, 2)
        # ExplicitHeight and the quantity Length both override the project unit.
        millimetres = name == 'millimetres'
        for row in rows[2:4]:
            check_measure(row, 'IFCLENGTHMEASURE', '2.0' if millimetres else '2000.0',
                          'm' if millimetres else 'mm', 'explicit', 'm', 1 if millimetres else 0.001, 2)
        check_measure(rows[4], 'IFCAREAMEASURE', '4000000.0' if millimetres else '4.0',
                      'mm2' if millimetres else 'm2', 'project', 'm2', 1e-6 if millimetres else 1, 4)
        check_measure(rows[5], 'IFCVOLUMEMEASURE', '1000000000.0' if millimetres else '1.0',
                      'mm3' if millimetres else 'm3', 'project', 'm3', 1e-9 if millimetres else 1, 1)
        check_measure(rows[6], 'IFCINTEGER', '2', '', '', '', 1, 2)

        failed = read_report(run(tool, model, tighter), 1)
        check_source(failed['model'], model)
        check_source(failed['ids'], tighter)
        row, = failed['specifications'][0]['findings']
        assert row['requirementId'] == 'clear-height/requirement-1', row
        assert row['element']['guid'] == '3100000000000000000040' and row['element']['sourceId'] == '#40', row
        assert row['outcome'] == 'fail' and row['reason'] == 'property-below-minimum', row
        check_measure(row, 'IFCLENGTHMEASURE', raw, unit, 'project', 'm', factor, 2)
        assert row['numeric']['lower'] == {'value': '2.0', 'inclusive': False}, row
        assert row['numeric']['upper'] == {'value': '2.5', 'inclusive': True}, row
        target = output / f'height-{name}.json'
        written = run(tool, model, tighter, '--report', target)
        assert written.returncode == 1 and not written.stdout, written
        assert json.loads(target.read_bytes()) == failed
    print('Verified metre, millimetre and FOOT reports, occurrence and unit overrides, and quantity conversions.')


def check_numeric_boundaries(tool, output):
    model = IDS / 'numeric-millimetres.ifc'
    ids = output / 'boundary.ids'

    def evaluate(bounds, status, *, cardinality='required', integer=False):
        data_type, name, base = ('IFCINTEGER', 'Layers', 'integer') if integer else (
            'IFCLENGTHMEASURE', 'ClearHeight', 'double')
        facets = ''.join(f'<xs:{kind} value="{value}"/>' for kind, value in bounds)
        ids.write_text(f'''<ids xmlns="http://standards.buildingsmart.org/IDS" xmlns:xs="http://www.w3.org/2001/XMLSchema">
          <info><title>Boundary test</title></info>
          <specifications><specification name="Boundary test" identifier="boundary" ifcVersion="IFC4">
            <applicability minOccurs="1" maxOccurs="unbounded">
              <entity><name><simpleValue>IFCWALL</simpleValue></name></entity>
            </applicability>
            <requirements><property dataType="{data_type}" cardinality="{cardinality}">
              <propertySet><simpleValue>WallReview</simpleValue></propertySet>
              <baseName><simpleValue>{name}</simpleValue></baseName>
              <value><xs:restriction base="xs:{base}">{facets}</xs:restriction></value>
            </property></requirements>
          </specification></specifications>
        </ids>''', encoding='utf-8')
        return read_report(run(tool, model, ids), status)

    # Move the bound across the authored 2000 mm. The inner offsets are
    # within the IDS tolerance at 2 m and the outer offsets are beyond it.
    values = ('1.99999', '1.999999', '2.0', '2.000001', '2.00001')
    for kind, statuses in [('minInclusive', (0, 0, 0, 0, 1)), ('minExclusive', (0, 1, 1, 1, 1)),
                           ('maxInclusive', (1, 0, 0, 0, 0)), ('maxExclusive', (1, 1, 1, 1, 0))]:
        for value, status in zip(values, statuses, strict=True):
            report = evaluate([(kind, value)], status)
            row, = report['specifications'][0]['findings']
            lower = kind.startswith('min')
            bound = row['numeric']['lower' if lower else 'upper']
            assert bound == {'value': value, 'inclusive': kind.endswith('Inclusive')}, row
            assert row['numeric'].get('upper' if lower else 'lower') is None, row
            if status:
                assert row['reason'] == ('property-below-minimum' if lower else 'property-above-maximum'), row

    for kind, cardinality, status, reason in [
            ('minExclusive', 'optional', 0, 'optional-property-not-satisfied'),
            ('minInclusive', 'prohibited', 1, 'prohibited-property'),
            ('minExclusive', 'prohibited', 0, 'no-prohibited-property')]:
        report = evaluate([(kind, '2.0')], status, cardinality=cardinality)
        row, = report['specifications'][0]['findings']
        assert row['reason'] == reason and row['numeric']['canonicalValue'] == 2, row

    empty = evaluate([('minExclusive', '1'), ('maxExclusive', '2')], 1, integer=True)
    assert empty['outcome'] == 'fail', empty
    nonfinite = evaluate([('minInclusive', 'NaN')], 3)
    row, = nonfinite['specifications'][0]['findings']
    assert row['reason'] == 'unsupported-requirement' and row['requirementId'] == 'boundary/requirement-1', row
    reversed_range = evaluate([('minInclusive', '3'), ('maxInclusive', '2')], 2)
    malformed = read_report(run(tool, model, IDS / 'numeric-invalid.ids'), 2)
    for invalid, name in [(reversed_range, 'boundary'), (malformed, 'invalid-height')]:
        assert invalid['outcome'] == 'invalid-ids' and invalid['diagnostics'], invalid
        assert f'{name}/requirement-1' in invalid['diagnostics'][0]['message'], invalid
    print('Verified numeric bounds, tolerance, cardinality, empty integer ranges and malformed constraints.')


def check_unresolved_units(tool):
    model = IDS / 'numeric-unresolved.ifc'
    report = read_report(run(tool, model, IDS / 'numeric-tight.ids'), 3)
    assert report['outcome'] == 'unsupported', report
    spec, = report['specifications']
    assert spec['applicableCount'] == 3, spec
    by_id = {row['element']['sourceId']: row for row in spec['findings']}
    for source_id, source, raw, unit in [('#40', 'project', '2.0', ''), ('#41', 'explicit', '7.0', 'SITE_FOOT')]:
        row = by_id[source_id]
        assert row['outcome'] == 'unsupported' and row['reason'] == 'property-unit-unsupported', row
        evidence = row['numeric']
        assert evidence['unitSource'] == source and evidence['rawValue'] == raw, row
        assert evidence['rawUnit'] == unit and evidence['canonicalUnit'] == 'm', row
        assert evidence['canonicalValue'] is None and evidence['factor'] is None and evidence['diagnostic'], row
    # A valid explicit unit still yields a definite failure on the same model.
    assert by_id['#42']['outcome'] == 'fail' and by_id['#42']['reason'] == 'property-below-minimum', by_id
    check_measure(by_id['#42'], 'IFCLENGTHMEASURE', '2.0', 'm', 'explicit', 'm', 1, 2)
    filtered = read_report(run(tool, model, IDS / 'numeric-ranges.ids'), 3)
    spec, = filtered['specifications']
    assert spec['applicableCount'] == 1, spec
    unknown = {row['element']['sourceId'] for row in spec['findings']
               if row['requirementId'] is None and row['reason'] == 'property-unit-unsupported'}
    assert unknown == {'#40', '#41'}, spec
    print('Verified unresolved project and conversion units alongside an evaluated failure.')


def check_official(tool, checkout):
    matrix = json.loads((FIXTURES / 'ids/buildingsmart-v1.0.0-coverage.json').read_bytes())
    source = checkout.resolve(strict=True) / 'Documentation/testcases'
    tasks = []
    for group, coverage in matrix['groups'].items():
        paired, unpaired = [], []
        for ids in sorted((source / group).glob('*.ids')):
            model = ids.with_suffix('.ifc')
            if model.is_file():
                paired.append(ids)
            else:
                unpaired.append(ids.name)
        assert len(paired) == coverage['pairs'], (group, len(paired), coverage)
        assert unpaired == coverage['unpaired'], (group, unpaired, coverage)
        unsupported = set(coverage['unsupported'])
        assert unsupported <= {ids.name for ids in paired}, (group, unsupported)
        for ids in paired:
            prefix = ids.name.split('-', 1)[0].split('_', 1)[0]
            expected = 3 if ids.name in unsupported else {'pass': 0, 'fail': 1, 'invalid': 2}[prefix]
            tasks.append((group, ids, expected))

    outcomes = {0: 'pass', 1: 'fail', 2: 'invalid-ids', 3: 'unsupported'}

    def check(task):
        group, ids, expected = task
        result = run(tool, ids.with_suffix('.ifc'), ids)
        assert result.returncode == expected, (group, ids.name, expected, result)
        report = read_report(result, expected)
        assert report['outcome'] == outcomes[expected], (group, ids.name, report)
        if expected == 3:
            outcomes_with_evidence = {row['outcome'] for row in report['diagnostics']}
            outcomes_with_evidence.update(row['outcome'] for spec in report['specifications']
                                          for row in spec['findings'])
            assert 'unsupported' in outcomes_with_evidence, (group, ids.name, report)
        return group, report['outcome']

    with ThreadPoolExecutor(max_workers=4) as pool:
        counts = Counter(pool.map(check, tasks))
    for group in matrix['groups']:
        print(group, ' '.join(f'{label}={counts[group, label]}' for label in outcomes.values()))
    print(f'Verified {len(tasks)} paired buildingSMART fixtures at {matrix["revision"]}.')


def check_malformed_numeric_evidence(tool, output):
    model = output / 'numeric-evidence.ifc'
    ids = output / 'numeric-evidence.ids'
    template = (IDS / 'numeric-tight.ids').read_text(encoding='utf-8')
    metres = (IDS / 'numeric-metres.ifc').read_text(encoding='utf-8')
    foot = (IDS / 'numeric-foot.ifc').read_text(encoding='utf-8')
    occurrence = "#50=IFCPROPERTYSINGLEVALUE('ClearHeight',$,IFCLENGTHMEASURE(2.0),$);"
    assert occurrence in metres

    def evaluate(source, data_type='IFCLENGTHMEASURE', status=3):
        requirement = template.replace('IFCLENGTHMEASURE', data_type)
        if data_type == 'IFCPOSITIVEINTEGER':
            requirement = requirement.replace('xs:double', 'xs:integer').replace('2.0', '1').replace('2.5', '2')
        ids.write_text(requirement, encoding='utf-8')
        model.write_text(source, encoding='utf-8')
        report = read_report(run(tool, model, ids), status)
        check_source(report['model'], model)
        row, = report['specifications'][0]['findings']
        assert row['element']['sourceId'] == '#40', row
        assert row['outcome'] == ('pass' if status == 0 else 'unsupported'), row
        return row

    def single(args):
        return metres.replace(occurrence, f"#50=IFCPROPERTYSINGLEVALUE('ClearHeight',$,{args});")

    # A malformed occurrence still shadows the inherited ClearHeight.
    for data_type, valid, invalid in [
            ('IFCPOSITIVEINTEGER', '2', ("'2'", '2.0', '2E0', '0', '-1')),
            ('IFCREAL', '2.2', ("'2.2'", 'NaN', 'INF', '1.E999', '1.E-999'))]:
        evaluate(single(f'{data_type}({valid}),$'), data_type, 0)
        for value in invalid:
            row = evaluate(single(f'{data_type}({value}),$'), data_type)
            assert row['reason'] == 'property-evidence-unavailable', row
        evaluate(single(f'{data_type}({valid}),#1'), data_type)
    for args in ('2.2,$', 'IFCLENGTHMEASURE(2.2)', 'IFCLENGTHMEASURE(2.2),$,$'):
        evaluate(single(args))
    evaluate(metres.replace(occurrence, "#50=IFCQUANTITYLENGTH('ClearHeight',$,$,2.2,$);"))

    # Ignored STEP control bytes still contribute to the source fingerprint.
    control = evaluate(single('IFCLENGTHMEASURE(\x16\x162.2),$'), status=0)
    check_measure(control, 'IFCLENGTHMEASURE', '2.2', 'm', 'project', 'm', 1, 2.2)
    for source in (single('IFCLENGTHMEASURE(2.2),*'),
                   single('IFCLENGTHMEASURE(2.2),#1').replace('.LENGTHUNIT.,$,.METRE.', '.LENGTHUNIT.,*,.METRE.')):
        row = evaluate(source)
        assert row['reason'] == 'property-unit-unsupported' and row['numeric']['unitSource'] == 'explicit', row
        assert row['numeric']['canonicalValue'] is None, row

    for old, new in [
            ('#14,.LENGTHUNIT.', '$,.LENGTHUNIT.'), ('#14,.LENGTHUNIT.', '*,.LENGTHUNIT.'),
            ('EXPONENTS(1,', 'EXPONENTS(1.,'), ('IFCLENGTHMEASURE(0.3048)', '0.3048'),
            ('0.3048', '-0.3048'), ('0.3048', '0.'), ('0.3048', '1.E999'), ('0.3048', '1.E-999')]:
        assert old in foot
        row = evaluate(foot.replace(old, new))
        assert row['reason'] == 'property-unit-unsupported' and row['numeric']['unitSource'] == 'project', row
        assert row['numeric']['factor'] is None and row['numeric']['canonicalValue'] is None, row

    choices = 'IFCLENGTHMEASURE(2200.),IFCLENGTHMEASURE(2300.)'
    enumeration = metres.replace(occurrence, f"""#90=IFCPROPERTYENUMERATION('Heights',({choices}),#13);
#50=IFCPROPERTYENUMERATEDVALUE('ClearHeight',$,(IFCLENGTHMEASURE(2200.)),#90);""")
    selected = evaluate(enumeration, status=0)
    check_measure(selected, 'IFCLENGTHMEASURE', '2200.', 'mm', 'explicit', 'm', .001, 2.2)
    evaluate(enumeration.replace('(IFCLENGTHMEASURE(2200.))', f'({choices})'))
    evaluate(enumeration.replace('(IFCLENGTHMEASURE(2200.))', 'WRAPPER(IFCLENGTHMEASURE(2200.))'))
    evaluate(enumeration.replace(',#90);', ',#1);'))
    evaluate(enumeration.replace('IFCLENGTHMEASURE(2300.)', 'IFCAREAMEASURE(2300.)'))
    evaluate(enumeration.replace('(IFCLENGTHMEASURE(2200.))', '(IFCLENGTHMEASURE(2250.))'))
    print('Verified malformed numeric values, ambiguous selections and invalid unit declarations.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--official-dir', type=Path, help='Local copy of buildingSMART IDS v1.0.0')
    args = parser.parse_args()
    executable = args.exe.resolve(strict=True)
    with TemporaryDirectory(prefix='container-ids-cli-') as root:
        output = Path(root).resolve()
        check_project(executable, output)
        check_numeric_models(executable, output)
        check_numeric_boundaries(executable, output)
        check_unresolved_units(executable)
        check_malformed_numeric_evidence(executable, output)
    if args.official_dir:
        check_official(executable, args.official_dir)


if __name__ == '__main__':
    main()
