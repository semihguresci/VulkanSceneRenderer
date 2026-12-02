"""Read and validate a portable, calibrated site capture package."""

import argparse
import json
import math
from pathlib import Path
import re
from sys import float_info

from PIL import Image

from sensor_capture_recipe import fingerprint


SCHEMA = 'container.site-capture-package'
VERSION = 1
FRAME_SOURCES = ('groundPhoto', 'dronePhoto', 'videoFrame')
FRAME_SPLITS = ('train', 'heldOut')
MAX_METADATA_BYTES = 64 * 1024 * 1024
MAX_FRAMES = 100_000
MAX_IMAGE_PIXELS = 64 * 1024 * 1024
_MAX_UINT64 = (1 << 64) - 1
_MAX_FLOAT32 = 3.4028234663852886e38
_MIN_FLOAT32 = 2 ** -149
_DEVICE_NAMES = {'CON', 'PRN', 'AUX', 'NUL'} | {
    prefix + number for prefix in ('COM', 'LPT') for number in '123456789¹²³'
}


def _require(condition, key, message):
    if not condition:
        raise ValueError(f'{key}: {message}')


def _keys(value, key, required, optional=()):
    _require(isinstance(value, dict) and all(isinstance(field, str) for field in value), key, 'expected a JSON object')
    missing = set(required) - value.keys()
    unknown = value.keys() - set(required) - set(optional)
    _require(not missing, key, f'missing fields {", ".join(sorted(missing))}')
    _require(not unknown, key, f'unknown fields {", ".join(sorted(unknown))}')


def _array(value, key, minimum, maximum):
    _require(isinstance(value, list) and minimum <= len(value) <= maximum,
             key, f'expected {minimum} to {maximum} array entries')
    return value


def _text(value, key, limit=512, allow_empty=False):
    _require(isinstance(value, str) and (allow_empty or value.strip()) and
             all(ord(char) >= 32 and ord(char) != 127 and not 0xD800 <= ord(char) <= 0xDFFF for char in value) and
             len(value.encode('utf-8')) <= limit,
             key, 'expected portable text without control characters')
    return value


def _enum(value, key, choices):
    _require(value in choices, key, f'expected one of {", ".join(choices)}')
    return value


def _int(value, key, minimum, maximum):
    _require(type(value) is int and minimum <= value <= maximum,
             key, f'expected an integer in [{minimum}, {maximum}]')
    return value


def _number(value, key, lower=-math.inf, upper=math.inf):
    _require(type(value) in (float, int) and -float_info.max <= value <= float_info.max and lower <= value <= upper,
             key, 'expected a finite number in range')
    return float(value)


def _positive(value, key):
    value = _number(value, key)
    _require(value > 0, key, 'expected a positive number')
    return value


def _numbers(value, key, count):
    return tuple(_number(item, f'{key}[{index}]')
                 for index, item in enumerate(_array(value, key, count, count)))


def validate_capture_transform(value, key, *, allow_scale=False):
    """Require a proper column-major rigid or positive uniform-scale transform."""
    matrix = _numbers(value, key, 16)
    _require(matrix[3::4] == (0, 0, 0, 1), key, 'expected a column-major affine transform')
    scale = math.hypot(*matrix[:3]) if allow_scale else 1
    _require(math.isfinite(scale) and scale > 0, key, 'expected a finite positive scale')
    axes = tuple(tuple(matrix[4 * col + row] / scale for row in range(3)) for col in range(3))
    for column, axis in enumerate(axes):
        for other in range(column, len(axes)):
            dot = sum(a * b for a, b in zip(axis, axes[other], strict=True))
            _require(abs(dot - (column == other)) <= 1e-8, key, 'expected orthogonal axes with uniform scale')
    x, y, z = axes
    determinant = (x[0] * (y[1] * z[2] - y[2] * z[1]) + x[1] * (y[2] * z[0] - y[0] * z[2]) +
                   x[2] * (y[0] * z[1] - y[1] * z[0]))
    _require(determinant > 0, key, 'expected a proper rotation without a reflection')


def fingerprint_file(path):
    """Return the byte size and SHA-256 using the renderer's receipt convention."""
    return fingerprint(Path(path))


def _file_reference(value, root, key, seen_paths):
    _keys(value, key, ('path', 'fingerprint'))
    name = _text(value['path'], f'{key}.path', 4096)
    parts = name.split('/')
    _require(not any(char in name for char in '\\:*?"<>|') and
             all(part and not part.endswith(('.', ' ')) and part.partition('.')[0].rstrip(' ').upper() not in _DEVICE_NAMES
                 for part in parts), key, 'expected a portable path inside the capture package')
    try:
        path = root.joinpath(*parts).resolve(strict=True)
    except (OSError, RuntimeError) as error:
        raise ValueError(f'{key}: file could not be resolved: {name}') from error
    _require(path.is_relative_to(root) and path.is_file(), key, 'expected a file inside the capture package')
    identities = {name.casefold(), path.relative_to(root).as_posix().casefold()}
    _require(seen_paths.isdisjoint(identities), key, 'file is already referenced by this capture package')
    expected = value['fingerprint']
    _keys(expected, f'{key}.fingerprint', ('byteSize', 'sha256'))
    _int(expected['byteSize'], f'{key}.fingerprint.byteSize', 1, _MAX_UINT64)
    _require(isinstance(expected['sha256'], str) and re.fullmatch('[0-9a-f]{64}', expected['sha256']),
             key, 'expected a lowercase SHA-256')
    try:
        _require(path.stat().st_size == expected['byteSize'] and fingerprint_file(path) == expected,
                 key, 'SHA-256 or byte size does not match the file')
    except OSError as error:
        raise ValueError(f'{key}: file could not be read: {name}') from error
    seen_paths.update(identities)
    return path


def _timestamp(entry, key):
    _require(('timestampNanoseconds' in entry) == ('clock' in entry), key,
             'timestampNanoseconds and clock must be provided together')
    if 'clock' in entry:
        _int(entry['timestampNanoseconds'], f'{key}.timestampNanoseconds', 0, _MAX_UINT64)
        _text(entry['clock'], f'{key}.clock', 128)


def _gnss(value, key):
    accuracy = ('horizontalAccuracyMetres', 'verticalAccuracyMetres')
    _keys(value, key, ('longitudeDegrees', 'latitudeDegrees'), ('heightMetres', 'heightReference', *accuracy))
    _number(value['longitudeDegrees'], f'{key}.longitudeDegrees', -180, 180)
    _number(value['latitudeDegrees'], f'{key}.latitudeDegrees', -90, 90)
    if 'heightMetres' in value:
        _number(value['heightMetres'], f'{key}.heightMetres')
    if 'heightReference' in value:
        _text(value['heightReference'], f'{key}.heightReference')
    for field in accuracy:
        if field in value:
            _number(value[field], f'{key}.{field}', 0)


def _frame(entry, key, root, seen_paths):
    _keys(entry, key, ('id', 'source', 'split', 'image', 'width', 'height', 'fx', 'fy', 'cx', 'cy',
                       'distortion', 'sourceFromCamera'), ('timestampNanoseconds', 'clock', 'gnss'))
    _text(entry['id'], f'{key}.id', 128)
    _enum(entry['source'], f'{key}.source', FRAME_SOURCES)
    _enum(entry['split'], f'{key}.split', FRAME_SPLITS)
    _timestamp(entry, key)
    if 'gnss' in entry:
        _gnss(entry['gnss'], f'{key}.gnss')
    validate_capture_transform(entry['sourceFromCamera'], f'{key}.sourceFromCamera')
    if entry['distortion'] is not None:
        _numbers(entry['distortion'], f'{key}.distortion', 5)
    width = _int(entry['width'], f'{key}.width', 1, MAX_IMAGE_PIXELS)
    height = _int(entry['height'], f'{key}.height', 1, MAX_IMAGE_PIXELS)
    _require(width * height <= MAX_IMAGE_PIXELS, key, 'camera image exceeds the pixel limit')
    for focal, centre, extent in (('fx', 'cx', width), ('fy', 'cy', height)):
        scale = 2 * (_positive(entry[focal], f'{key}.{focal}') / extent)
        offset = 2 * (_number(entry[centre], f'{key}.{centre}') / extent) - 1
        _require(_MIN_FLOAT32 <= scale <= _MAX_FLOAT32, f'{key}.{focal}', 'cannot form a float projection scale')
        _require(abs(offset) <= _MAX_FLOAT32, f'{key}.{centre}', 'cannot form a float projection offset')
    path = _file_reference(entry['image'], root, f'{key}.image', seen_paths)
    try:
        with Image.open(path) as image:
            _require(image.size == (width, height), f'{key}.image',
                     f'image dimensions {image.width} × {image.height} do not match calibration {width} × {height}')
            _require(not getattr(image, 'is_animated', False), f'{key}.image', 'expected a single still image')
            image.load()
    except (OSError, EOFError, SyntaxError, Image.DecompressionBombError) as error:
        raise ValueError(f'{key}.image: invalid or unreadable image') from error


def _scan(entry, key, root, seen_paths):
    _keys(entry, key, ('file', 'kind', 'sourceFromScan'), ('timestampNanoseconds', 'clock', 'confidence'))
    _enum(entry['kind'], f'{key}.kind', ('lidar', 'photogrammetry'))
    validate_capture_transform(entry['sourceFromScan'], f'{key}.sourceFromScan', allow_scale=True)
    _timestamp(entry, key)
    if 'confidence' in entry:
        value = entry['confidence']
        _keys(value, f'{key}.confidence', ('field', 'minimum', 'maximum'))
        _text(value['field'], f'{key}.confidence.field')
        minimum = _number(value['minimum'], f'{key}.confidence.minimum')
        _number(value['maximum'], f'{key}.confidence.maximum', minimum)
    _file_reference(entry['file'], root, f'{key}.file', seen_paths)


def validate_capture_survey(value):
    """Validate projected survey metadata and native fit and check controls."""
    _keys(value, 'survey', ('horizontalReference', 'verticalReference', 'axisOrder', 'metresPerSurveyUnit', 'controls'))
    _text(value['horizontalReference'], 'survey.horizontalReference', 1024)
    if value['verticalReference'] is not None:
        _text(value['verticalReference'], 'survey.verticalReference', 1024)
    _enum(value['axisOrder'], 'survey.axisOrder', ('eastingNorthingHeight', 'northingEastingHeight'))
    _positive(value['metresPerSurveyUnit'], 'survey.metresPerSurveyUnit')
    for index, entry in enumerate(_array(value['controls'], 'survey.controls', 0, 256)):
        key = f'survey.controls[{index}]'
        _keys(entry, key, ('source', 'surveyTarget', 'checkOnly'))
        _numbers(entry['source'], f'{key}.source', 3)
        _numbers(entry['surveyTarget'], f'{key}.surveyTarget', 3)
        _require(type(entry['checkOnly']) is bool, f'{key}.checkOnly', 'expected a boolean')


def validate_capture_package(document, root):
    """Validate metadata and referenced inputs in root, returning the unchanged document."""
    root = Path(root).resolve(strict=True)
    _require(root.is_dir(), root, 'expected a capture package directory')
    _keys(document, 'capture package', ('schema', 'version', 'captureId', 'sourceAxes', 'metricScale', 'frames'),
          ('scans', 'survey', 'provenance'))
    _require(document['schema'] == SCHEMA, 'schema', f'expected {SCHEMA}')
    _int(document['version'], 'version', VERSION, VERSION)
    _text(document['captureId'], 'captureId', 128)
    _enum(document['sourceAxes'], 'sourceAxes', ('yUp', 'zUp'))

    scale = document['metricScale']
    _keys(scale, 'metricScale', ('status', 'metresPerSourceUnit'), ('method',))
    status = _enum(scale['status'], 'metricScale.status', ('measured', 'estimated', 'unknown'))
    if status == 'unknown':
        _require(scale['metresPerSourceUnit'] is None, 'metricScale.metresPerSourceUnit', 'expected null for unknown scale')
    else:
        _positive(scale['metresPerSourceUnit'], 'metricScale.metresPerSourceUnit')
    if 'method' in scale:
        _text(scale['method'], 'metricScale.method')

    if 'survey' in document:
        validate_capture_survey(document['survey'])
    if 'provenance' in document:
        provenance = document['provenance']
        _keys(provenance, 'provenance', (), ('method', 'producer', 'capturedAt', 'source', 'license', 'notes'))
        for field, value in provenance.items():
            _text(value, f'provenance.{field}', 4096, allow_empty=True)

    ids, seen_paths = set(), set()
    for index, entry in enumerate(_array(document['frames'], 'frames', 1, MAX_FRAMES)):
        key = f'frames[{index}]'
        _frame(entry, key, root, seen_paths)
        _require(entry['id'] not in ids, f'{key}.id', 'expected a unique frame identifier')
        ids.add(entry['id'])
    for index, entry in enumerate(_array(document.get('scans', []), 'scans', 0, MAX_FRAMES)):
        _scan(entry, f'scans[{index}]', root, seen_paths)
    return document


def _unique_json_fields(pairs):
    result = {}
    for key, value in pairs:
        _require(key not in result, key, 'duplicate JSON field')
        result[key] = value
    return result


def _invalid_constant(constant):
    raise ValueError(f'invalid JSON number {constant}')


def read_capture_json(path):
    """Read bounded UTF-8 metadata with unique fields and finite numbers."""
    path = Path(path).resolve(strict=True)
    with path.open('rb') as stream:
        data = stream.read(MAX_METADATA_BYTES + 1)
    _require(len(data) <= MAX_METADATA_BYTES, path, f'manifest exceeds {MAX_METADATA_BYTES} bytes')
    try:
        return json.loads(data.decode('utf-8-sig'), object_pairs_hook=_unique_json_fields,
                          parse_constant=_invalid_constant)
    except (ValueError, RecursionError) as error:
        raise ValueError(f'{path}: {error}') from error


def load_capture_package(path):
    """Open a bounded UTF-8 manifest and validate its local capture package."""
    path = Path(path).resolve(strict=True)
    return validate_capture_package(read_capture_json(path), path.parent)


def capture_coverage(document):
    """Report validation split, capture baseline and absent optional evidence."""
    splits = dict.fromkeys(FRAME_SPLITS, 0)
    sources = dict.fromkeys(FRAME_SOURCES, 0)
    split_digests = {split: set() for split in FRAME_SPLITS}
    train_centres = set()
    for frame in document['frames']:
        split = frame['split']
        splits[split] += 1
        sources[frame['source']] += 1
        split_digests[split].add(frame['image']['fingerprint']['sha256'])
        if split == 'train':
            train_centres.add(tuple(frame['sourceFromCamera'][12:15]))
    checks = document.get('survey', {}).get('controls', [])
    scans = document.get('scans', [])
    scale = document['metricScale']['status']
    shared = len(split_digests['train'] & split_digests['heldOut'])
    warnings = []
    if not splits['train']:
        warnings.append('No training frames are available.')
    elif len(train_centres) < 2:
        warnings.append('The training cameras have no translational baseline for triangulation.')
    if not splits['heldOut']:
        warnings.append('No held-out frames are available for image comparison.')
    if shared:
        warnings.append('The training and held-out splits share identical image content.')
    if scale != 'measured':
        warnings.append(f'Metric scale is {scale}.')
    if not any(control['checkOnly'] for control in checks):
        warnings.append('No independent survey check controls are available.')
    return {'splitCounts': splits, 'sourceCounts': sources, 'trainingCameraCentres': len(train_centres),
            'sharedSplitImageCount': shared, 'metricScaleStatus': scale, 'scanCount': len(scans),
            'scansWithConfidence': sum('confidence' in scan for scan in scans),
            'surveyFitControlCount': sum(not control['checkOnly'] for control in checks),
            'surveyCheckControlCount': sum(control['checkOnly'] for control in checks),
            'framesWithTimestamps': sum('timestampNanoseconds' in frame for frame in document['frames']),
            'framesWithGnss': sum('gnss' in frame for frame in document['frames']), 'warnings': warnings}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path, help='versioned capture.json to verify')
    args = parser.parse_args()
    try:
        document = load_capture_package(args.capture)
    except (OSError, ValueError) as error:
        parser.exit(1, f'site capture validation failed: {error}\n')
    print(json.dumps(capture_coverage(document), indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
