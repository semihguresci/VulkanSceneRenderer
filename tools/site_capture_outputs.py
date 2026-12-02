"""Package native neural assets with a verifiable calibrated capture record."""

import argparse
from contextlib import ExitStack
import gzip
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct

from pack_nerf_grid import HEADER as NERF_HEADER, IDENTITY
from site_capture_package import (capture_coverage, fingerprint_file, load_capture_package,
                                  validate_capture_survey, validate_capture_transform)


SCHEMA = 'container.site-capture-output'
VERSION = 1
_MIB = 1024 * 1024
_GAUSSIAN_BUDGET = 512 * _MIB
_PLY_SCALARS = {name: size for size, names in (
    (1, ('char', 'uchar', 'int8', 'uint8')), (2, ('short', 'ushort', 'int16', 'uint16')),
    (4, ('int', 'uint', 'int32', 'uint32', 'float', 'float32')), (8, ('double', 'float64')),
) for name in names}
_CONFIG_SUFFIXES = {'.cfg', '.json', '.toml', '.txt', '.yaml', '.yml'}
_REPRESENTATION = {'.ply': 'gaussianSplats', '.spz': 'gaussianSplats', '.vsrnerf': 'nerf'}


def _text(value, label, maximum=512):
    if (not isinstance(value, str) or not value.strip() or len(value.encode('utf-8')) > maximum or
            any(ord(char) < 32 or ord(char) == 127 for char in value)):
        raise ValueError(f'{label} must be nonempty text without control characters')
    return value


def _nerf_layout(path):
    with path.open('rb') as stream:
        header = stream.read(NERF_HEADER.size)
        if len(header) != NERF_HEADER.size:
            raise ValueError('Truncated .vsrnerf header')
        magic, version, flags, x, y, z, degree, size, *tail = NERF_HEADER.unpack(header)
        if (magic, version, flags) != (b'VSRNERF\0', 1, 0):
            raise ValueError('Unsupported .vsrnerf signature, version or flags')
        if (degree > 2 or not all(2 <= n <= 192 for n in (x, y, z)) or size > 64 * _MIB or
                size != x * y * z * (1 + 3 * (degree + 1) ** 2) * 4 or
                path.stat().st_size != NERF_HEADER.size + size):
            raise ValueError('Invalid or oversized .vsrnerf sample layout')
        lower, upper = tail[:3], tail[3:6]
        if not all(math.isfinite(b - a) and a < b for a, b in zip(lower, upper, strict=True)):
            raise ValueError('Invalid .vsrnerf grid bounds')
        validate_capture_transform(tail[6:-1], 'training-to-source', allow_scale=True)
        if hashlib.file_digest(stream, 'sha256').digest() != tail[-1]:
            raise ValueError('.vsrnerf payload SHA-256 does not match the header')
    return {'version': version, 'dimensions': [x, y, z], 'shDegree': degree,
            'bounds': [lower, upper], 'rawSourceFromTraining': tail[6:-1]}


def _ply_line(stream):
    line = stream.readline(4097)
    if not line.endswith(b'\n') or len(line) > 4096 or stream.tell() > 64 * 1024:
        raise ValueError('Missing, truncated or oversized Graphdeco PLY header')
    return line.decode('ascii').split()


def _ply_layout(path):
    with path.open('rb') as stream:
        signature, header_format = _ply_line(stream), _ply_line(stream)
        if signature != ['ply'] or header_format not in (
                ['format', 'binary_little_endian', '1.0'], ['format', 'ascii', '1.0']):
            raise ValueError('Expected an ASCII or little-endian Graphdeco PLY 1.0 asset')
        vertex, count, properties = False, 0, {}
        while (parts := _ply_line(stream)) != ['end_header']:
            if not parts or parts[0] in ('comment', 'obj_info'):
                continue
            if parts[0] == 'element' and len(parts) == 3:
                vertex = parts[1] == 'vertex'
                element_count = int(parts[2])
                if vertex and not count and element_count > 0:
                    count = element_count
                elif vertex or element_count != 0:
                    raise ValueError('Graphdeco PLY requires one nonempty vertex element and no other data')
            elif parts[0] == 'property' and not vertex and count:
                continue
            elif (parts[0] == 'property' and vertex and len(parts) == 3 and parts[1] in _PLY_SCALARS and
                    parts[2] not in properties and len(properties) < 256):
                properties[parts[2]] = _PLY_SCALARS[parts[1]]
            else:
                raise ValueError('Invalid Graphdeco PLY property or element')
        payload = path.stat().st_size - stream.tell()
    required = {'x', 'y', 'z', 'opacity'} | {f'{prefix}_{i}' for prefix in ('f_dc', 'scale') for i in range(3)} | {
        f'rot_{i}' for i in range(4)}
    extra = {name for name in properties if name.startswith('f_rest_')}
    degrees = {0: 0, 9: 1, 24: 2, 45: 3}
    if (not count or not required.issubset(properties) or len(extra) not in degrees or
            extra != {f'f_rest_{i}' for i in range(len(extra))}):
        raise ValueError('Graphdeco PLY is missing required Gaussian attributes or complete SH data')
    stride = sum(properties.values())
    if ((header_format[1] == 'binary_little_endian' and payload != count * stride) or
            (header_format[1] == 'ascii' and payload < count * (2 * len(properties) - 1))):
        raise ValueError('Graphdeco PLY vertex count does not match the payload')
    return {'splatCount': count, 'shDegree': degrees[len(extra)]}


def _spz_layout(path):
    with path.open('rb') as stream:
        compressed = stream.read(2) == b'\x1f\x8b'
        stream.seek(0)
        if compressed:
            with gzip.GzipFile(fileobj=stream) as reader:
                header = reader.read(16)
            stream.seek(-4, 2)
            trailer = stream.read(4)
        else:
            header = stream.read(32)
            table = stream.read(6 * 16)
    if len(header) != (16 if compressed else 32):
        raise ValueError('Truncated SPZ header')
    magic, version, count, degree, precision, flags, reserved = struct.unpack_from('<4sIIBBBB', header)
    if (magic != b'NGSP' or version not in ((2, 3) if compressed else (4,)) or count == 0 or
            degree > 3 or precision > 30 or flags & ~1 or (compressed and reserved)):
        raise ValueError('Unsupported SPZ encoding, flags or layout')
    coefficients = (degree + 1) ** 2
    rotations = 3 if version == 2 else 4
    stream_sizes = [count * width for width in (9, 1, 3, 3, rotations)]
    if coefficients > 1:
        stream_sizes.append(count * 3 * (coefficients - 1))
    if sum(stream_sizes) + count * (40 + 12 * coefficients) >= _GAUSSIAN_BUDGET:
        raise ValueError('SPZ packed and decoded fields exceed the runtime budget')
    if compressed:
        if struct.unpack('<I', trailer)[0] != 16 + sum(stream_sizes):
            raise ValueError('SPZ gzip length does not match the layout')
    else:
        if (reserved != len(stream_sizes) or struct.unpack_from('<I', header, 16)[0] != 32 or any(header[20:]) or
                len(table) < 16 * len(stream_sizes)):
            raise ValueError('SPZ Zstd directory header is invalid')
        packed_size = 0
        for index, expected in enumerate(stream_sizes):
            stored, decoded = struct.unpack_from('<QQ', table, 16 * index)
            if not stored or decoded != expected:
                raise ValueError('SPZ Zstd directory does not match the layout')
            packed_size += stored
        if path.stat().st_size != 32 + 16 * len(stream_sizes) + packed_size:
            raise ValueError('SPZ Zstd directory does not span the file')
    return {'version': version, 'splatCount': count, 'shDegree': degree}


def preflight_asset(path):
    """Check export type and layout. The renderer validates decoded Gaussian values."""
    path = Path(path)
    extension = path.suffix.lower()
    if extension == '.vsrnerf':
        return _nerf_layout(path)
    if extension not in ('.ply', '.spz'):
        raise ValueError('Expected a Graphdeco .ply, .spz or .vsrnerf export')
    if path.stat().st_size > _GAUSSIAN_BUDGET:
        raise ValueError('Gaussian file exceeds the 512 MiB input budget')
    result = (_ply_layout if extension == '.ply' else _spz_layout)(path)
    if result['splatCount'] * (48 + 12 * (result['shDegree'] + 1) ** 2) > _GAUSSIAN_BUDGET:
        raise ValueError('Gaussian field exceeds the 512 MiB GPU asset budget')
    return result


def _asset_camera(frame, transform):
    pose = frame['sourceFromCamera']
    scale = math.hypot(*transform[:3])
    rotation = [sum(transform[4 * axis + row] / scale * pose[4 * col + axis] for axis in range(3))
                for col in range(3) for row in range(4)]
    center = [sum(transform[4 * axis + row] * pose[12 + axis] for axis in range(3)) + transform[12 + row]
              for row in range(4)]
    camera = {key: frame[key] for key in ('id', 'width', 'height', 'fx', 'fy', 'cx', 'cy', 'distortion')}
    camera['sourceFromCamera'] = rotation + center
    validate_capture_transform(camera['sourceFromCamera'], f"camera {frame['id']}")
    camera['image'] = None
    return camera


def _registration_manifest(registration, document, capture, camera_ids):
    survey_keys = {'horizontalReference', 'verticalReference', 'axisOrder', 'metresPerSurveyUnit', 'controls'}
    extras = {'surveyTransform', 'sourceOrigin', 'name'}
    if not isinstance(registration, dict) or set(registration) - survey_keys - extras:
        raise ValueError('Invalid renderer registration fields')
    survey = {key: registration[key] for key in survey_keys if key in registration}
    validate_capture_survey(survey)
    transform = registration.get('surveyTransform')
    origin = registration.get('sourceOrigin', [0, 0, 0])
    if not isinstance(origin, list) or len(origin) != 3 or not all(type(v) in (float, int) and math.isfinite(v) for v in origin):
        raise ValueError('sourceOrigin requires three finite canonical source coordinates')
    if transform is None:
        if sum(not control['checkOnly'] for control in survey['controls']) < 3:
            raise ValueError('Registration requires three non-collinear fit controls or a supplied survey transform')
    elif not isinstance(transform, dict) or set(transform) != {'origin', 'surveyFromRebasedSource'}:
        raise ValueError('surveyTransform requires origin and surveyFromRebasedSource')
    else:
        where = transform['origin']
        if not isinstance(where, list) or len(where) != 3 or not all(type(v) in (float, int) and math.isfinite(v) for v in where):
            raise ValueError('surveyTransform.origin requires three finite survey coordinates')
        validate_capture_transform(transform['surveyFromRebasedSource'], 'surveyFromRebasedSource', allow_scale=True)

    by_id = {frame['id']: frame for frame in capture['frames']}
    chosen = [f['id'] for f in capture['frames'] if f['split'] == 'heldOut'] if camera_ids is None else list(camera_ids)
    if len(chosen) > 1024 or len(set(chosen)) != len(chosen) or any(camera_id not in by_id for camera_id in chosen):
        raise ValueError('Choose up to 1024 distinct calibrated camera IDs from the original capture')
    provenance = capture.get('provenance', {})
    return {'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': document['id'],
            'name': _text(registration.get('name', document['id']), 'registration name'),
            'representation': document['representation'], 'source': document['asset'],
            'sourceAxes': document['assetSourceAxes'], 'sourceUnits': 'reconstructionUnits', 'sourceOrigin': origin,
            **survey, 'surveyTransform': transform,
            'provenance': {'captureId': document['captureId'], 'method': document['training']['method'],
                           'capturedAt': provenance.get('capturedAt', ''), 'producer': document['training']['tool'],
                           'notes': 'See asset.json for the capture fingerprint and training configuration.'},
            'cameras': [_asset_camera(by_id[camera_id], document['assetFromCapture']) for camera_id in chosen],
            'dependencies': [document['captureMetadata'], document['training']['configuration']]}


def _reference(path):
    return {'path': path.name, 'fingerprint': fingerprint_file(path)}


def _write_json(path, document):
    path.write_text(json.dumps(document, indent=2, allow_nan=False, ensure_ascii=False) + '\n', encoding='utf-8')


def package_output(capture_manifest, asset_path, output_dir, *, representation, output_id, training,
                   registration=None, asset_from_capture=None, asset_source_axes=None, camera_ids=None):
    """Bundle an exported model and its exact calibration and training receipts.

    Registration, when supplied, describes the asset's coordinate frame. The
    optional transform maps canonical capture coordinates into canonical asset
    coordinates for Gaussian exports. A NeRF's training transform is in its file.
    """
    if (not isinstance(training, dict) or not {'tool', 'revision', 'method', 'configuration'} <= training.keys() or
            training.keys() - {'tool', 'revision', 'method', 'configuration', 'source', 'license'}):
        raise ValueError('Training requires tool, revision, method and configuration, with optional source and license')
    details = {key: _text(value, f'training {key}') for key, value in training.items() if key != 'configuration'}
    if details['revision'].strip().lower() in {'latest', 'main', 'master', 'head'}:
        raise ValueError('Training revision must identify an exact release or source revision')
    output_id = _text(output_id, 'output id', 128)
    capture_manifest = Path(capture_manifest).resolve(strict=True)
    source_fingerprint = fingerprint_file(capture_manifest)
    capture = load_capture_package(capture_manifest)
    asset_path = Path(asset_path).resolve(strict=True)
    config_path = Path(training['configuration']).resolve(strict=True)
    output_dir = Path(output_dir).absolute()
    if output_dir.exists() or output_dir.is_symlink():
        raise FileExistsError(output_dir)
    if _REPRESENTATION.get(asset_path.suffix.lower()) != representation or representation not in set(_REPRESENTATION.values()):
        raise ValueError('Representation does not match the native export type')
    limit = (64 * _MIB + NERF_HEADER.size) if representation == 'nerf' else _GAUSSIAN_BUDGET
    if not asset_path.is_file() or not 0 < asset_path.stat().st_size <= limit:
        raise ValueError('Export is empty, oversized or unavailable')
    if not config_path.is_file() or not 0 < config_path.stat().st_size <= 16 * _MIB:
        raise ValueError('Training configuration must be a nonempty file up to 16 MiB')
    asset_from_capture = list(IDENTITY) if asset_from_capture is None else list(asset_from_capture)
    validate_capture_transform(asset_from_capture, 'assetFromCapture', allow_scale=True)
    asset_source_axes = capture['sourceAxes'] if asset_source_axes is None else asset_source_axes
    if asset_source_axes not in ('yUp', 'zUp'):
        raise ValueError('Asset source axes must be yUp or zUp')
    if representation == 'nerf' and (asset_from_capture != list(IDENTITY) or asset_source_axes != capture['sourceAxes']):
        raise ValueError('A NeRF export must encode training-to-capture alignment in its .vsrnerf header')
    if camera_ids is not None and registration is None:
        raise ValueError('Selected preview cameras require a renderer registration')

    output_dir.parent.mkdir(parents=True, exist_ok=True)
    with ExitStack() as cleanup:
        output_dir.mkdir()
        cleanup.callback(output_dir.rmdir)
        snapshot = output_dir / 'capture-metadata.json'
        cleanup.callback(snapshot.unlink, missing_ok=True)
        shutil.copyfile(capture_manifest, snapshot)
        if fingerprint_file(snapshot) != source_fingerprint or fingerprint_file(capture_manifest) != source_fingerprint:
            raise ValueError('Capture manifest changed during packaging')
        config_suffix = config_path.suffix.lower()
        configuration = output_dir / ('training-config' + (config_suffix if config_suffix in _CONFIG_SUFFIXES else '.cfg'))
        cleanup.callback(configuration.unlink, missing_ok=True)
        shutil.copyfile(config_path, configuration)
        if not 0 < configuration.stat().st_size <= 16 * _MIB:
            raise ValueError('Training configuration changed during packaging')
        details['configuration'] = _reference(configuration)
        model = output_dir / ('asset' + asset_path.suffix.lower())
        cleanup.callback(model.unlink, missing_ok=True)
        shutil.copyfile(asset_path, model)
        asset_layout = preflight_asset(model)
        result = {'schema': SCHEMA, 'version': VERSION, 'id': output_id, 'representation': representation,
                  'captureId': capture['captureId'], 'captureMetadata': _reference(snapshot),
                  'coverage': capture_coverage(capture), 'asset': _reference(model), 'assetLayout': asset_layout,
                  'assetSourceAxes': asset_source_axes, 'assetFromCapture': asset_from_capture, 'training': details,
                  'siteRegistration': None}
        if registration is not None:
            site = output_dir / 'site.json'
            cleanup.callback(site.unlink, missing_ok=True)
            _write_json(site, _registration_manifest(registration, result, capture, camera_ids))
            if site.stat().st_size > 2 * _MIB:
                raise ValueError('Site registration exceeds the runtime 2 MiB size limit')
            result['siteRegistration'] = _reference(site)
        receipt = output_dir / 'asset.json'
        cleanup.callback(receipt.unlink, missing_ok=True)
        _write_json(receipt, result)
        cleanup.pop_all()
    return result


def _verify_reference(root, reference, allowed_names):
    name = reference['path']
    if name not in allowed_names:
        raise ValueError(f'Unexpected asset package path {name!r}')
    path = root / name
    if path.resolve(strict=True).parent != root or fingerprint_file(path) != reference['fingerprint']:
        raise ValueError(f'Asset package fingerprint mismatch for {name}')
    return path


def verify_output(output_dir, capture_manifest=None):
    """Check packaged bytes and optionally verify against the original capture directory."""
    root = Path(output_dir).resolve(strict=True)
    with (root / 'asset.json').open('rb') as stream:
        raw = stream.read(2 * _MIB + 1)
    if len(raw) > 2 * _MIB:
        raise ValueError('Asset receipt exceeds the 2 MiB size limit')
    document = json.loads(raw.decode('utf-8'))
    if (not isinstance(document, dict) or document.get('schema') != SCHEMA or
            type(document.get('version')) is not int or document['version'] != VERSION):
        raise ValueError('Unsupported site capture output format or version')
    _verify_reference(root, document['captureMetadata'], {'capture-metadata.json'})
    _verify_reference(root, document['training']['configuration'], {'training-config' + ext for ext in _CONFIG_SUFFIXES})
    model = _verify_reference(root, document['asset'], {'asset' + ext for ext in _REPRESENTATION})
    layout = preflight_asset(model)
    if (_REPRESENTATION[model.suffix] != document['representation'] or
            json.loads(json.dumps(layout)) != document['assetLayout']):
        raise ValueError('Export representation or layout no longer matches its receipt')
    if document['siteRegistration'] is not None:
        _verify_reference(root, document['siteRegistration'], {'site.json'})
    if capture_manifest is not None:
        if fingerprint_file(capture_manifest) != document['captureMetadata']['fingerprint']:
            raise ValueError('Original capture manifest does not match the packaged snapshot')
        capture = load_capture_package(capture_manifest)
        if capture['captureId'] != document['captureId'] or capture_coverage(capture) != document['coverage']:
            raise ValueError('Original capture identity or coverage no longer matches the receipt')
    return document


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    subcommands = cli.add_subparsers(dest='command', required=True)
    pack = subcommands.add_parser('pack', help='publish a calibrated renderer asset package')
    pack.add_argument('capture', type=Path, help='original capture.json with its input files')
    pack.add_argument('asset', type=Path, help='native .ply, .spz or .vsrnerf export in the capture frame')
    pack.add_argument('output', type=Path, help='new output directory')
    pack.add_argument('--output-id', required=True, help='stable identifier for the asset and renderer layer')
    pack.add_argument('--representation', choices=sorted(set(_REPRESENTATION.values())), help='inferred from the file suffix if omitted')
    pack.add_argument('--training-tool', required=True)
    pack.add_argument('--training-revision', required=True, help='pinned version or source revision')
    pack.add_argument('--training-method', required=True)
    pack.add_argument('--training-config', type=Path, required=True)
    pack.add_argument('--training-source', help='checkpoint URL or provenance identifier')
    pack.add_argument('--training-license', help='record the source license or terms')
    pack.add_argument('--registration', type=Path, help='survey placement JSON in the output asset frame')
    pack.add_argument('--asset-from-capture', type=float, nargs=16, metavar='M',
                      help='column-major canonical capture-to-asset similarity for Gaussian assets')
    pack.add_argument('--asset-source-axes', choices=('yUp', 'zUp'), help='raw asset axis convention')
    pack.add_argument('--camera-id', action='append', help='calibrated preview camera to include; defaults to held-out cameras')
    verify = subcommands.add_parser('verify', help='check output checksums and layout')
    verify.add_argument('output', type=Path, help='output directory containing asset.json')
    verify.add_argument('--capture', type=Path, help='also validate the original capture.json and its inputs')
    args = cli.parse_args()
    try:
        if args.command == 'verify':
            document = verify_output(args.output, args.capture)
        else:
            training = {'tool': args.training_tool, 'revision': args.training_revision, 'method': args.training_method,
                        'configuration': args.training_config}
            if args.training_source is not None:
                training['source'] = args.training_source
            if args.training_license is not None:
                training['license'] = args.training_license
            registration = json.loads(args.registration.read_text(encoding='utf-8-sig')) if args.registration else None
            if args.registration is not None and not isinstance(registration, dict):
                raise ValueError('Renderer registration must be a JSON object')
            document = package_output(args.capture, args.asset, args.output, output_id=args.output_id,
                                      representation=args.representation or _REPRESENTATION.get(args.asset.suffix.lower()),
                                      training=training, registration=registration, asset_from_capture=args.asset_from_capture,
                                      asset_source_axes=args.asset_source_axes, camera_ids=args.camera_id)
    except (OSError, EOFError, OverflowError, TypeError, KeyError, ValueError) as error:
        cli.exit(1, f'site capture output failed: {error}\n')
    print(json.dumps({key: document[key] for key in ('id', 'representation', 'asset', 'assetLayout', 'siteRegistration',
                                                   'coverage')}, indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
