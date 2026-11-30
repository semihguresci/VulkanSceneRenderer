"""Verify the IDS evaluator's CLI, report format, and exit status contract."""

import argparse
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, required=True)
    args = parser.parse_args()
    with TemporaryDirectory(prefix='container-ids-cli-') as root:
        check_project(args.exe.resolve(strict=True), Path(root).resolve())


if __name__ == '__main__':
    main()
