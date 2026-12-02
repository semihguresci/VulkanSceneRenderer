"""Package registered COLMAP imagery, calibrated cameras and optional survey evidence."""

import argparse
from collections import defaultdict
import json
import math
from pathlib import Path, PureWindowsPath
import shutil
import sys
from tempfile import TemporaryDirectory
from time import perf_counter

import numpy as np
from PIL import Image

from site_capture_package import (
    MAX_FRAMES, MAX_IMAGE_PIXELS, MAX_METADATA_BYTES, SCHEMA, VERSION,
    capture_coverage, fingerprint_file, read_capture_json, validate_capture_package, validate_capture_transform,
)


PYCOLMAP_VERSION = '3.13.0'
MAX_TRACKS_PER_VIEW = 8192
MAX_EXPOSURE_OBSERVATIONS = 1_000_000
GRID_SIDE = 4
FRAME_METADATA = {'source', 'split', 'timestampNanoseconds', 'clock', 'gnss'}
INPUT_METADATA = {'captureId', 'sourceAxes', 'sourceFromColmap', 'metricScale', 'defaultSource',
                  'frames', 'scans', 'survey', 'provenance'}


class ReprojectionError(ValueError):
    def __init__(self, report):
        super().__init__('COLMAP calibration exceeds the reprojection error limit')
        self.report = report


def input_file(root, name):
    if (not isinstance(name, str) or PureWindowsPath(name).drive
            or any(part in ('', '.', '..') for part in name.split('/'))
            or any(char in name for char in '\\:*?"<>|')):
        raise ValueError(f'expected a portable input path under its root: {name!r}')
    path = (root / name).resolve(strict=True)
    if not path.is_relative_to(root) or not path.is_file():
        raise ValueError(f'input file escapes its root: {name}')
    return path


def copy_input(path, relative, staging):
    target = staging / relative
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        raise ValueError(f'duplicate output file: {relative}')
    shutil.copyfile(path, target)
    return {'path': relative, 'fingerprint': fingerprint_file(target)}


def camera_calibration(camera):
    model = camera.model.name
    params = camera.params.tolist()
    if model in {'SIMPLE_PINHOLE', 'SIMPLE_RADIAL', 'RADIAL'}:
        fx, cx, cy, *distortion = params
        fy = fx
    elif model in {'PINHOLE', 'OPENCV', 'FULL_OPENCV'}:
        fx, fy, cx, cy, *distortion = params
    else:
        raise ValueError(f'COLMAP camera model {model} is unsupported. Run COLMAP image_undistorter first.')
    if any(distortion[5:]):
        raise ValueError('FULL_OPENCV rational distortion requires image_undistorter')
    brown = (distortion + [0.] * 5)[:5] if distortion else None
    return {'width': camera.width, 'height': camera.height, 'fx': fx, 'fy': fy,
            'cx': cx, 'cy': cy, 'distortion': brown}


def track_observations(model, image):
    observed = [point for point in image.points2D if point.has_point3D()]
    if len(observed) > MAX_TRACKS_PER_VIEW:
        indices = np.linspace(0, len(observed) - 1, MAX_TRACKS_PER_VIEW, dtype=int)
        observed = [observed[index] for index in indices]
    if not observed:
        return np.empty((0,), dtype=np.int64), np.empty((0, 3)), np.empty((0, 2))
    ids = np.array([point.point3D_id for point in observed], dtype=np.uint64)
    xyz = np.array([model.points3D[int(point_id)].xyz for point_id in ids])
    xy = np.array([point.xy for point in observed])
    if not np.isfinite(xyz).all() or not np.isfinite(xy).all():
        raise ValueError(f'nonfinite COLMAP observations in {image.name}')
    return ids, xyz, xy


def check_view(model, image, camera, camera_from_world, path, split):
    if (camera.width < 1 or camera.height < 1 or camera.width * camera.height > MAX_IMAGE_PIXELS
            or not np.isfinite(camera.params).all() or not np.isfinite(camera_from_world).all()):
        raise ValueError(f'invalid camera intrinsics or pose for {image.name}')
    ids, world, pixels = track_observations(model, image)
    if len(ids):
        in_camera = world @ camera_from_world[:, :3].T + camera_from_world[:, 3]
        projected = camera.img_from_cam(in_camera)
        projectable = (in_camera[:, 2] > 0) & np.isfinite(projected).all(axis=1)
        residuals = np.linalg.norm(projected[projectable] - pixels[projectable], axis=1)
    else:
        projectable = np.empty((0,), dtype=bool)
        residuals = np.empty((0,))
    with Image.open(path) as raw:
        if raw.size != (camera.width, camera.height):
            raise ValueError(f'{image.name}: image dimensions {raw.size} do not match COLMAP calibration')
        # Compare matched scene points to reduce exposure confounding from different framing.
        pixel_index = np.floor(pixels).astype(np.int64)
        inside = ((pixel_index >= 0) & (pixel_index < raw.size)).all(axis=1)
        sample = raw.convert('RGB').load()
        rgb = np.asarray([sample[int(x), int(y)] for x, y in pixel_index[inside]]).reshape(-1, 3) / 255
    linear_rgb = np.where(rgb <= .04045, rgb / 12.92, ((rgb + .055) / 1.055) ** 2.4)
    luminance = linear_rgb @ [.2126, .7152, .0722]
    usable = (luminance >= .01) & (rgb.max(axis=1) < .99)
    exposure = zip(ids[inside][usable].tolist(), np.log2(luminance[usable]).tolist(), strict=True)
    grid = (pixels[inside] * GRID_SIDE / (camera.width, camera.height)).astype(int)
    report = {'file': image.name, 'split': split, 'observations': len(ids),
              'projectable': int(projectable.sum()), 'observedBins': int(len(np.unique(grid, axis=0))),
              'totalBins': GRID_SIDE ** 2,
              'rmsReprojectionPixels': float(np.sqrt(np.mean(residuals ** 2))) if len(residuals) else None,
              'p95ReprojectionPixels': float(np.percentile(residuals, 95)) if len(residuals) else None}
    return report, exposure


def exposure_evidence(samples):
    deviations = []
    matched_points = 0
    for observations in samples.values():
        if len(observations) >= 2:
            matched_points += 1
            deviations.extend(np.abs(np.asarray(observations) - np.median(observations)))
    return {'matchedPoints': matched_points, 'observations': len(deviations),
            'medianDeviationEv': float(np.median(deviations)) if deviations else None,
            'p95DeviationEv': float(np.percentile(deviations, 95)) if deviations else None}


def read_metadata(path):
    contents = read_capture_json(path)
    if not isinstance(contents, dict) or set(contents) - INPUT_METADATA:
        raise ValueError('invalid capture metadata fields')
    for field in ('captureId', 'sourceAxes'):
        if field not in contents:
            raise ValueError(f'missing capture metadata field {field}')
    if 'frames' in contents and not isinstance(contents['frames'], dict):
        raise ValueError('metadata.frames must map relative COLMAP image names to metadata objects')
    return contents


def package_colmap(model_dir, image_dir, metadata_path, output, max_p95=8.0):
    """Publish a capture directory only after all referenced files and poses validate."""
    import pycolmap

    if pycolmap.__version__ != PYCOLMAP_VERSION:
        raise ValueError(f'this importer requires pycolmap=={PYCOLMAP_VERSION}')
    if not math.isfinite(max_p95) or max_p95 <= 0:
        raise ValueError('reprojection limit must be finite and positive')
    started = perf_counter()
    metadata = read_metadata(metadata_path)
    model = pycolmap.Reconstruction(model_dir)
    registered = sorted((model.images[index] for index in model.reg_image_ids()), key=lambda image: image.name)
    if not 1 <= len(registered) <= MAX_FRAMES:
        raise ValueError(f'expected 1 to {MAX_FRAMES} registered COLMAP images')
    supplied_frames = metadata.get('frames', {})
    unknown_frames = set(supplied_frames) - {image.name for image in registered}
    if unknown_frames:
        raise ValueError(f'metadata references unregistered images: {", ".join(sorted(unknown_frames)[:8])}')
    source_transform = metadata.get('sourceFromColmap', np.eye(4).ravel(order='F').tolist())
    validate_capture_transform(source_transform, 'sourceFromColmap')
    source_from_world = np.asarray(source_transform).reshape((4, 4), order='F')
    image_dir = image_dir.resolve(strict=True)
    metadata_dir = metadata_path.resolve(strict=True).parent
    output = output.absolute()
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        raise ValueError(f'output already exists: {output}')
    document = {'schema': SCHEMA, 'version': VERSION, 'captureId': metadata['captureId'],
                'sourceAxes': metadata['sourceAxes'], 'frames': [],
                'metricScale': metadata.get('metricScale', {'status': 'unknown', 'metresPerSourceUnit': None})}
    for key in ('survey', 'provenance'):
        if key in metadata:
            document[key] = metadata[key]
    report = {'tool': 'PyCOLMAP', 'version': PYCOLMAP_VERSION,
              'sourceFromColmap': source_transform, 'reprojectionP95LimitPixels': max_p95,
              'unregisteredImages': model.num_images() - len(registered), 'views': []}
    exposure = defaultdict(list)
    exposure_observations = 0
    file_bytes = 0
    with TemporaryDirectory(prefix='.capture-', dir=output.parent) as temp:
        staging = Path(temp) / 'package'
        staging.mkdir()
        for image in registered:
            extra = supplied_frames.get(image.name, {})
            if not isinstance(extra, dict) or set(extra) - FRAME_METADATA:
                raise ValueError(f'invalid per-frame metadata for {image.name}')
            path = input_file(image_dir, image.name)
            camera = model.cameras[image.camera_id]
            pose = image.cam_from_world()
            quaternion = pose.rotation.quat
            norm = np.linalg.norm(quaternion)
            if not math.isfinite(norm) or abs(norm - 1) > 1e-5:
                raise ValueError(f'{image.name}: invalid COLMAP pose quaternion')
            # Text exports can round the unit quaternion to a few decimal places.
            pose = pycolmap.Rigid3d(pycolmap.Rotation3d(quaternion / norm), pose.translation)
            world_from_camera = np.eye(4)
            world_from_camera[:3] = pose.inverse().matrix()
            frame = {'id': f'colmap-{image.image_id}',
                     'source': metadata.get('defaultSource', 'groundPhoto'), 'split': 'train',
                     **extra, **camera_calibration(camera),
                     'sourceFromCamera': (source_from_world @ world_from_camera).ravel(order='F').tolist()}
            receipt = copy_input(path, f'images/{image.name}', staging)
            evidence, samples = check_view(model, image, camera, pose.matrix(),
                                           staging / receipt['path'], frame['split'])
            report['views'].append(evidence)
            for point_id, ev in samples:
                if exposure_observations == MAX_EXPOSURE_OBSERVATIONS:
                    break
                exposure[point_id].append(ev)
                exposure_observations += 1
            frame['image'] = receipt
            file_bytes += receipt['fingerprint']['byteSize']
            document['frames'].append(frame)
        if 'scans' in metadata:
            document['scans'] = []
            for scan in metadata['scans']:
                reference = scan['file']
                path = input_file(metadata_dir, reference['path'])
                copied = copy_input(path, f'scans/{reference["path"]}', staging)
                if 'fingerprint' in reference and copied['fingerprint'] != reference['fingerprint']:
                    raise ValueError(f'scan fingerprint does not match: {reference["path"]}')
                file_bytes += copied['fingerprint']['byteSize']
                document['scans'].append({**scan, 'file': copied})
        report['inputFileBytes'] = file_bytes
        report['exposureConsistency'] = exposure_evidence(exposure)
        report['exposureConsistency']['samplingLimitReached'] = exposure_observations == MAX_EXPOSURE_OBSERVATIONS
        report['coverage'] = capture_coverage(document)
        report['rejectedViews'] = [view['file'] for view in report['views']
                                   if (view['observations'] and not view['projectable']) or
                                   (view['p95ReprojectionPixels'] is not None and
                                    view['p95ReprojectionPixels'] > max_p95)]
        if report['rejectedViews']:
            raise ReprojectionError(report)
        validate_capture_package(document, staging)
        encoded = (json.dumps(document, indent=2, allow_nan=False) + '\n').encode('utf-8')
        if len(encoded) > MAX_METADATA_BYTES:
            raise ValueError('capture manifest exceeds the byte limit')
        (staging / 'capture.json').write_bytes(encoded)
        report['conversionSeconds'] = perf_counter() - started
        (staging / 'conversion.json').write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
        staging.rename(output)
    return report


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('model', type=Path, help='registered COLMAP model directory, text or binary')
    cli.add_argument('images', type=Path, help='folder matching registered image paths')
    cli.add_argument('metadata', type=Path, help='capture ID, axis convention, and optional source evidence JSON')
    cli.add_argument('output', type=Path, help='new portable capture package directory')
    cli.add_argument('--max-p95-reprojection-pixels', type=float, default=8)
    args = cli.parse_args()
    try:
        report = package_colmap(args.model, args.images, args.metadata, args.output, args.max_p95_reprojection_pixels)
    except ReprojectionError as error:
        print(json.dumps(error.report, indent=2, allow_nan=False), file=sys.stderr)
        cli.exit(1, f'{error}\n')
    except (ImportError, KeyError, OSError, RuntimeError, TypeError, ValueError) as error:
        cli.exit(1, f'site capture import failed: {error}\n')
    print(json.dumps({'coverage': report['coverage'], 'exposureConsistency': report['exposureConsistency'],
                      'conversionSeconds': report['conversionSeconds'], 'inputFileBytes': report['inputFileBytes']},
                     indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
