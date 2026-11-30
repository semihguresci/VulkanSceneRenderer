"""Convert an offline mechanical AP242 STEP assembly to a portable GLB."""

from __future__ import annotations

import argparse
from contextlib import contextmanager, ExitStack
from hashlib import sha256
from importlib.metadata import PackageNotFoundError, version
from itertools import combinations, islice
import json
import math
import os
from pathlib import Path
import re
from shutil import copyfile
import sys
import tempfile

from mechanical_step_data import StepImportError


_HEADER_LIMIT = 1024 * 1024
_HEADER_TOKEN = re.compile(rb"/\*.*?\*/|'(?:[^']|'')*'|[A-Za-z_][A-Za-z0-9_-]*|;", re.DOTALL)


def step_schemas(path: Path) -> list[str]:
    """Read FILE_SCHEMA without treating comments or quoted data as header keywords."""
    with path.open('rb') as source:
        header = source.read(_HEADER_LIMIT)
    tokens = (match[0] for match in _HEADER_TOKEN.finditer(header) if not match[0].startswith(b'/*'))
    if [token.upper() for token in islice(tokens, 4)] != [b'ISO-10303-21', b';', b'HEADER', b';']:
        raise StepImportError('The input does not start with an ISO 10303-21 STEP header.')

    schemas = None
    for token in tokens:
        record = token.upper()
        if record == b'ENDSEC':
            if next(tokens, None) != b';' or not schemas:
                break
            return schemas
        if record == b'FILE_SCHEMA':
            if schemas is not None:
                break
            schemas = []
            for value in tokens:
                if value == b';':
                    break
                if value.startswith(b"'"):
                    schemas.append(value[1:-1].replace(b"''", b"'").decode('ascii', errors='replace').strip())
    raise StepImportError('The STEP header needs one complete FILE_SCHEMA record.')


def snapshot(source: Path, target: Path) -> dict:
    fingerprint = sha256()
    size = 0
    with source.open('rb') as origin, target.open('xb') as copy:
        for block in iter(lambda: origin.read(1024 * 1024), b''):
            copy.write(block)
            fingerprint.update(block)
            size += len(block)
    return {'sha256': fingerprint.hexdigest(), 'byteSize': size}


def distinct_paths(source: Path, output: Path, report: Path) -> None:
    for first, second in combinations((source, output, report), 2):
        if first.resolve() == second.resolve() or (first.exists() and second.exists() and first.samefile(second)):
            raise ValueError('The STEP source, GLB output and conversion report must use separate files.')
    for target in (output, report):
        if target.exists() and not target.is_file():
            raise ValueError(f'Choose a file destination: {target}')


@contextmanager
def reserve_outputs(*destinations: Path):
    """Keep concurrent converters from interleaving publication to either destination."""
    lock_dir = Path(tempfile.gettempdir()) / 'container-mechanical-step-locks'
    lock_dir.mkdir(exist_ok=True)
    with ExitStack() as stack:
        for path in destinations:
            canonical = os.path.normcase(str(path.resolve()))
            key = sha256(os.fsencode(canonical)).hexdigest()
            lock = stack.enter_context((lock_dir / key).open('a+b'))
            lock.seek(0)
            try:
                if os.name == 'nt':
                    import msvcrt
                    msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl
                    fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as error:
                raise OSError(f'Cannot reserve {path} for publication: {error}') from error
        yield


def stage_file(destination: Path, contents: bytes) -> Path:
    destination.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix=f'.{destination.name}.', suffix='.tmp', dir=destination.parent)
    staged = Path(name)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(contents)
            stream.flush()
            os.fsync(stream.fileno())
    except BaseException:
        discard_stage(staged)
        raise
    return staged


def discard_stage(path: Path | None) -> None:
    if path is not None:
        try:
            path.unlink(missing_ok=True)
        except OSError:
            pass


def publish(glb_path: Path, glb: bytes, report_path: Path, report: dict) -> None:
    """Stage both outputs and publish the GLB last, restoring the report on failure."""
    glb_stage = report_stage = backup = None
    report_installed = backup_ready = False
    try:
        encoded_report = json.dumps(report, indent=2, ensure_ascii=False, allow_nan=False) + '\n'
        glb_stage = stage_file(glb_path, glb)
        report_stage = stage_file(report_path, encoded_report.encode('utf-8'))
        if os.path.lexists(report_path):
            backup = stage_file(report_path, b'')
            copyfile(report_path, backup)
            backup_ready = True
        os.replace(report_stage, report_path)
        report_installed = True
        os.replace(glb_stage, glb_path)
    except BaseException:
        if report_installed and backup_ready:
            try:
                os.replace(backup, report_path)
            except OSError as error:
                retained = backup
                backup = None
                raise OSError(f'The original conversion report is retained at {retained}.') from error
        elif report_installed:
            discard_stage(report_path)
        raise
    finally:
        discard_stage(glb_stage)
        discard_stage(report_stage)
        discard_stage(backup)


def load_adapter():
    try:
        from mechanical_step_occt import read_step
    except ImportError as error:
        raise StepImportError('Install the optional cadquery-ocp-novtk==7.9.3.1.1 backend before converting STEP.') from error
    return read_step


def backend_version() -> str | None:
    for name in ('cadquery-ocp-novtk', 'cadquery-ocp'):
        try:
            return version(name)
        except PackageNotFoundError:
            continue
    return None


def positive_number(value: str) -> float:
    try:
        number = float(value)
    except ValueError:
        raise argparse.ArgumentTypeError('expected a finite positive number') from None
    if not math.isfinite(number) or number <= 0:
        raise argparse.ArgumentTypeError('expected a finite positive number')
    return number


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='Input mechanical .step or .stp file with declared length units')
    parser.add_argument('output', type=Path, help='Destination .glb')
    parser.add_argument('--report', type=Path, help='Conversion report JSON (default: output stem followed by .conversion.json)')
    parser.add_argument('--linear-deflection-mm', type=positive_number, default=0.05,
                        help='Absolute linear tessellation deflection in mm (default: 0.05)')
    parser.add_argument('--angular-deflection-degrees', type=positive_number, default=15.0,
                        help='Angular tessellation deflection in degrees (default: 15)')
    args = parser.parse_args(argv)
    if args.angular_deflection_degrees >= 180:
        parser.error('--angular-deflection-degrees must be less than 180')

    source = args.source.absolute()
    output = args.output.absolute()
    report_path = (args.report or output.with_suffix('.conversion.json')).absolute()
    report = {
        'format': 'vulkan-scene-renderer.mechanical-step',
        'version': 1,
        'source': {'path': str(source), 'fingerprint': None, 'schemas': [], 'lengthUnits': []},
        'tessellation': {'linearDeflectionMm': args.linear_deflection_mm,
                         'angularDeflectionDegrees': args.angular_deflection_degrees},
        'outputCoordinates': {'lengthUnit': 'metre', 'cadMillimetresToGltf': '(x, z, -y) / 1000'},
        'warnings': [],
    }

    try:
        if source.suffix.lower() not in {'.step', '.stp'} or output.suffix.lower() != '.glb':
            raise ValueError('Choose a .step or .stp source and a .glb destination.')
        if report_path.suffix.lower() != '.json':
            raise ValueError('Choose a .json destination for the report.')
        distinct_paths(source, output, report_path)
        with tempfile.TemporaryDirectory(prefix='container-step-') as directory:
            copied = Path(directory) / 'source.step'
            fingerprint = snapshot(source, copied)
            report['source']['fingerprint'] = fingerprint
            schemas = step_schemas(copied)
            report['source']['schemas'] = schemas
            if any(not schema.upper().startswith('AP242_') for schema in schemas):
                raise StepImportError('This converter supports mechanical AP242 STEP. Found: ' + ', '.join(schemas))
            read_step = load_adapter()
            assembly = read_step(copied, args.linear_deflection_mm, args.angular_deflection_degrees)
        report['source']['lengthUnits'] = assembly.source_units
        report['warnings'] = list(dict.fromkeys(assembly.warnings))
        from mechanical_step_glb import build_glb
        glb, identity = build_glb(assembly, fingerprint['sha256'])
        report.update(status='converted', backend={'name': 'Open CASCADE', 'bindingVersion': backend_version()},
                      identity=identity, glb={'path': str(output), 'sha256': sha256(glb).hexdigest(), 'byteSize': len(glb)})
        with reserve_outputs(output, report_path):
            distinct_paths(source, output, report_path)
            publish(output, glb, report_path, report)
    except Exception as error:
        # Keep CLI failures machine-readable, including unexpected SDK binding errors.
        partial = isinstance(error, StepImportError) and error.partial
        if isinstance(error, StepImportError):
            report['source']['lengthUnits'] = error.source_units
            report['warnings'] = list(dict.fromkeys(report['warnings'] + error.warnings))
        report.pop('glb', None)
        report.pop('identity', None)
        report.update(status='partial' if partial else 'failed', message=str(error))
        print(json.dumps(report, ensure_ascii=True, allow_nan=False), file=sys.stderr)
        return 3 if partial else 1

    print(f'Converted {source.name} to {output}')
    print(f'Conversion report: {report_path}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
