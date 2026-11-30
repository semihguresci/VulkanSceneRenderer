"""Verify the IDS evaluator's CLI, report format, and exit status contract."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
from shutil import copyfile
import subprocess
from tempfile import TemporaryDirectory


FIXTURES = Path(__file__).resolve().parents[1] / 'fixtures/bim'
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
            expected = 3 if ids.name in unsupported else {'pass': 0, 'fail': 1, 'invalid': 2}[ids.name.split('-', 1)[0]]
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    parser.add_argument('--official-dir', type=Path, help='Local copy of buildingSMART IDS v1.0.0')
    args = parser.parse_args()
    executable = args.exe.resolve(strict=True)
    with TemporaryDirectory(prefix='container-ids-cli-') as root:
        check_project(executable, Path(root).resolve())
    if args.official_dir:
        check_official(executable, args.official_dir)


if __name__ == '__main__':
    main()
