"""Compare Belval capture inputs with unused ACT imagery and ground returns."""

import argparse
import csv
import json
import os
from pathlib import Path
import zipfile

os.environ.setdefault('OPENCV_IO_ENABLE_OPENEXR', '1')
import cv2
import laspy
import numpy as np
from PIL import Image
import tifffile

from prepare_relightable_site_examples import fingerprint


CELL_METRES = 20.
MIN_GROUND_RETURNS = 250
CHANGE_METRES = 1.
PROJECT_ORIGIN = (64131., 63317., 300.)
VISIBLE_RGB_DELTA = 3. / 255.


def read_terrain(path):
    with tifffile.TiffFile(path) as source:
        tags = source.pages[0].geotiff_tags
        if tags['ProjectedCSTypeGeoKey'] != 2169 or tags['GTRasterTypeGeoKey'] != 1:
            raise ValueError('Expected a pixel-area GeoTIFF in EPSG:2169')
        if tags['ModelTiepoint'][:3] != [0., 0., 0.]:
            raise ValueError('Expected a north-up raster with an origin at its outer corner')
        west, north, _ = tags['ModelTiepoint'][3:]
        step_x, step_y, _ = tags['ModelPixelScale']
        nodata = float(source.pages[0].tags[42113].value)
    ground = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
    if ground is None or ground.ndim != 2 or not (step_x > 0 and step_y > 0):
        raise ValueError(f'Cannot decode terrain from {path}')
    valid = np.isfinite(ground) & (ground != nodata)
    return ground, valid, (west, north, step_x, step_y)


def terrain_samples(ground, valid, frame, east, north):
    west, north_edge, x_step, y_step = frame
    u = (east - west) / x_step - .5
    v = (north_edge - north) / y_step - .5
    valid_indices = np.flatnonzero((u >= 0) & (u < ground.shape[1] - 1) &
                                  (v >= 0) & (v < ground.shape[0] - 1))
    u, v = u[valid_indices], v[valid_indices]
    i, j = u.astype(np.int64), v.astype(np.int64)
    usable = valid[j, i] & valid[j, i + 1] & valid[j + 1, i] & valid[j + 1, i + 1]
    i, j, u, v = i[usable], j[usable], u[usable], v[usable]
    dx, dy = u - i, v - j
    heights = ((1 - dy) * ((1 - dx) * ground[j, i] + dx * ground[j, i + 1]) +
               dy * ((1 - dx) * ground[j + 1, i] + dx * ground[j + 1, i + 1]))
    return valid_indices[usable], heights


def differences(values):
    return {'samples': len(values), 'mean': float(values.mean()), 'median': float(np.median(values)),
            'rmse': float(np.sqrt(np.mean(values ** 2))),
            'p95Absolute': float(np.quantile(np.abs(values), .95)),
            'maximumAbsolute': float(np.max(np.abs(values)))}


def height_cells(archive_path, ground, valid, frame, output):
    west, north, x_step, y_step = frame
    cols = int(np.ceil(ground.shape[1] * x_step / CELL_METRES))
    rows = int(np.ceil(ground.shape[0] * y_step / CELL_METRES))
    counts = np.zeros(rows * cols, np.int64)
    differences_sum = np.zeros(rows * cols)
    squared_sum = np.zeros(rows * cols)
    used_tiles = []
    with zipfile.ZipFile(archive_path) as archive:
        for tile in sorted(name for name in archive.namelist() if name.lower().endswith('.laz')):
            with archive.open(tile) as stream, laspy.open(stream) as source:
                tile_count = 0
                for points in source.chunk_iterator(200_000):
                    classified_ground = points.classification == 2
                    east = np.asarray(points.x)[classified_ground]
                    n = np.asarray(points.y)[classified_ground]
                    heights_2019 = np.asarray(points.z)[classified_ground]
                    keep, heights_2024 = terrain_samples(ground, valid, frame, east, n)
                    cell_x = ((east[keep] - west) / CELL_METRES).astype(np.int64)
                    cell_y = ((north - n[keep]) / CELL_METRES).astype(np.int64)
                    cell = cell_y * cols + cell_x
                    residual = heights_2024 - heights_2019[keep]
                    counts += np.bincount(cell, minlength=counts.size)
                    differences_sum += np.bincount(cell, weights=residual, minlength=counts.size)
                    squared_sum += np.bincount(cell, weights=residual ** 2, minlength=counts.size)
                    tile_count += len(keep)
                if tile_count:
                    used_tiles.append({'member': tile, 'matchedGroundReturns': tile_count})
    populated = counts >= MIN_GROUND_RETURNS
    if not np.any(populated):
        raise ValueError('The reference point cloud has no sufficiently sampled cells in this terrain')
    means = differences_sum[populated] / counts[populated]
    possible_change = np.abs(means) > CHANGE_METRES
    with (output / 'cross-epoch-ground-cells.csv').open('w', newline='', encoding='utf-8') as stream:
        writer = csv.writer(stream)
        writer.writerow(['west_m', 'south_m', 'east_m', 'north_m', 'returns',
                         'mean_2024_minus_2019_m', 'rmse_m', 'possible_change'])
        for index, residual, flag in zip(np.flatnonzero(populated), means, possible_change, strict=True):
            row, col = divmod(index, cols)
            left = west + col * CELL_METRES
            top = north - row * CELL_METRES
            writer.writerow([left, top - CELL_METRES, left + CELL_METRES, top, counts[index],
                             f'{residual:.6f}', f'{np.sqrt(squared_sum[index] / counts[index]):.6f}', bool(flag)])
    cell_map = np.full(rows * cols, np.nan)
    cell_map[populated] = means
    return {'unit': 'metres', 'direction': 'ACT 2024 DTM interpolated height minus ACT 2019 class-2 return height',
            'surveyScope': 'Independent aerial-survey epochs. Raw 2019 LAZ has no embedded vertical CRS. '
                           'No height correction was fitted. Differences include physical changes and dataset error.',
            'cellMetres': CELL_METRES, 'minimumReturnsPerCell': MIN_GROUND_RETURNS, 'members': used_tiles,
            'matchedGroundReturns': int(counts.sum()), 'populatedCells': differences(means),
            'possibleChangeAbsoluteCellMeanThresholdMetres': CHANGE_METRES,
            'possibleChangeCells': int(possible_change.sum()),
            'cellsWithinThreshold': differences(means[~possible_change]) if not possible_change.all() else None,
            'reports': ['cross-epoch-ground-cells.csv']}, cell_map.reshape(rows, cols)


def image_landmarks(fit, holdout, ground, valid, frame, output):
    cv2.setNumThreads(1)
    contrast = cv2.createCLAHE(clipLimit=2., tileGridSize=(16, 16))
    gray = [contrast.apply(cv2.cvtColor(image, cv2.COLOR_RGB2GRAY)) for image in (fit, holdout)]
    sift = cv2.SIFT_create(nfeatures=10_000, contrastThreshold=.015)
    records = [sift.detectAndCompute(image, None) for image in gray]
    points1, type1 = records[0]
    points2, type2 = records[1]
    if type1 is None or type2 is None:
        raise ValueError('No textured landmarks in the orthophotos')
    matcher = cv2.BFMatcher(cv2.NORM_L2)

    def ratio_matches(source, target):
        return {first.queryIdx: first.trainIdx for first, second in matcher.knnMatch(source, target, k=2)
                if first.distance < .75 * second.distance}

    forward, backward = ratio_matches(type1, type2), ratio_matches(type2, type1)
    reciprocal = [(a, b) for a, b in forward.items() if backward.get(b) == a]
    if not reciprocal:
        raise ValueError('No reciprocal orthophoto landmarks')
    west, north, step_x, step_y = frame
    x_pixel = step_x * ground.shape[1] / fit.shape[1]
    y_pixel = step_y * ground.shape[0] / fit.shape[0]
    pairs = np.array([[points1[a].pt, points2[b].pt] for a, b in reciprocal])
    metres = (pairs[:, 0] - pairs[:, 1]) * [x_pixel, -y_pixel]
    distance = np.linalg.norm(metres, axis=1)
    near = distance <= 6.
    if int(near.sum()) < 50:
        raise ValueError('Fewer than 50 reciprocal image landmarks within 6 m')
    ref = pairs[:, 1] + .5
    ref_e, ref_n = west + ref[:, 0] * x_pixel, north - ref[:, 1] * y_pixel
    with (output / 'cross-epoch-image-landmarks.csv').open('w', newline='', encoding='utf-8') as stream:
        writer = csv.writer(stream)
        writer.writerow(['reference_east_m', 'reference_north_m', 'offset_east_m', 'offset_north_m',
                         'distance_m', 'within_local_gate'])
        writer.writerows(zip(ref_e, ref_n, metres[:, 0], metres[:, 1], distance, near, strict=True))
    photo_valid = cv2.resize(valid.astype(np.uint8), fit.shape[1::-1], interpolation=cv2.INTER_NEAREST) == 1
    photo = photo_metrics(fit, holdout, photo_valid)
    return {'unit': 'metres', 'candidates': len(reciprocal), 'gateMetres': 6.,
            'direction': '2025 image landmark position minus independent 2023 image landmark position',
            'interpretation': 'Image-landmark agreement in the provider georeference. No warp or georeference was fitted. '
                              'Roof parallax, land changes and failed matches contribute to outliers.',
            'acceptedDistance': differences(distance[near]), 'eastOffset': differences(metres[near, 0]),
            'northOffset': differences(metres[near, 1]), 'rawOrthoRgb': photo,
            'reports': ['cross-epoch-image-landmarks.csv']}


def photo_metrics(actual, reference, valid):
    if not np.any(valid):
        raise ValueError('The images have no shared valid sample support')
    delta = (actual[valid].astype(np.float32) - reference[valid]) / 255.
    mae = float(np.mean(np.abs(delta)))
    rmse = float(np.sqrt(np.mean(delta ** 2)))
    return {'pixels': int(valid.sum()), 'coverageFraction': float(valid.mean()), 'srgbMae': mae,
            'srgbRmse': rmse, 'srgbPsnrDb': float(-20 * np.log10(rmse)) if rmse > 0 else None}


def read_rgb(path):
    with Image.open(path) as image:
        return np.asarray(image.convert('RGB'))


def read_linear_exr(path):
    receipt = path.with_suffix(path.suffix + '.capture.json')
    export = json.loads(receipt.read_bytes())
    if export['colorSpace'] != 'linear-sRGB' or export['toneMappingApplied'] or export.get('exposureApplied', False):
        raise ValueError(f'Expected an unexposed scene-linear renderer EXR at {path}')
    image = cv2.imdecode(np.frombuffer(path.read_bytes(), np.uint8), cv2.IMREAD_UNCHANGED)
    if image is None or image.ndim != 3 or image.shape[2] not in (3, 4) or not np.isfinite(image).all():
        raise ValueError(f'Expected a scene-linear RGB EXR at {path}')
    return image[:, :, 2::-1], fingerprint(receipt)


def native_comparison(args, fit, holdout, ground, valid, frame, cell_means):
    actual, receipt = read_linear_exr(args.capture_exr)
    linear = np.clip(actual, 0., 1.)
    srgb = np.where(linear <= .0031308, 12.92 * linear, 1.055 * linear ** (1. / 2.4) - .055)
    rgb = np.rint(255. * srgb).astype(np.uint8)
    state = json.loads(args.capture_state.read_bytes())
    state = state.get('nadir', state)
    camera = state.get('camera', state)
    if args.capture_hidden_exr:
        hidden, hidden_receipt = read_linear_exr(args.capture_hidden_exr)
        hidden_camera = state['hiddenCamera']
        if hidden.shape != actual.shape or any(camera[key] != hidden_camera[key]
                                                for key in ('position', 'unjitteredViewProjColumns')):
            raise ValueError('Expected a scan-hidden EXR capture at the same camera pose and projection')
        covered = np.max(np.abs(actual - hidden), axis=-1) > VISIBLE_RGB_DELTA
        coverage_method = {'method': 'Visible scan RGB difference after hiding only the Gaussian layer',
                           'thresholdLinearRgb': VISIBLE_RGB_DELTA, 'hiddenCaptureReceipt': hidden_receipt}
    else:
        coverage = read_rgb(args.capture_coverage)
        if coverage.shape != rgb.shape or not np.array_equal(coverage[:, :, 0], coverage[:, :, 1]):
            raise ValueError('Expected a matched-size Capture Coverage diagnostic image')
        covered = coverage[:, :, 0] >= 128
        coverage_method = {'method': 'Capture Coverage diagnostic', 'thresholdOutOf255': 128}
    matrix = np.asarray(camera['unjitteredViewProjColumns'], dtype=float).reshape(4, 4).T
    camera_near_vertical = np.linalg.norm(matrix[:2, 1]) < .05 * np.linalg.norm(matrix[0, :3])
    if not np.allclose(matrix[3], [0., 0., 0., 1.], atol=1e-6) or not camera_near_vertical:
        raise ValueError('Expected a near-nadir orthographic projection')
    height, width = rgb.shape[:2]
    yy, xx = np.mgrid[:height, :width] + .5
    ndc = np.stack((2. * xx / width - 1., 1. - 2. * yy / height), axis=-1)
    west, north_edge, x_step, y_step = frame
    inverse = np.linalg.inv(matrix[:2, [0, 2]])
    heights = np.zeros((height, width))
    for iteration in range(4):
        # Solve the top-down ray at the sampled DTM height. Three updates are
        # enough even for the editor's one-degree tilt from vertical.
        local = (ndc - matrix[:2, 3] - heights[:, :, None] * matrix[:2, 1]) @ inverse.T
        east, north = PROJECT_ORIGIN[0] + local[:, :, 0], PROJECT_ORIGIN[1] - local[:, :, 1]
        if iteration < 3:
            keep, elevation = terrain_samples(ground, valid, frame, east.ravel(), north.ravel())
            heights.ravel()[keep] = elevation - PROJECT_ORIGIN[2]

    def remap(source, method=cv2.INTER_LINEAR, missing=0):
        sx, sy = x_step * valid.shape[1] / source.shape[1], y_step * valid.shape[0] / source.shape[0]
        px = ((east - west) / sx - .5).astype(np.float32)
        py = ((north_edge - north) / sy - .5).astype(np.float32)
        return cv2.remap(source, px, py, method, borderMode=cv2.BORDER_CONSTANT, borderValue=missing)

    fit_view, holdout_view = (remap(image) for image in (fit, holdout))
    measurable = remap(valid.astype(np.uint8), cv2.INTER_NEAREST) == 1
    interior = cv2.erode(measurable.astype(np.uint8), np.ones((5, 5), np.uint8)) == 1
    if not np.any(interior) or not np.any(covered):
        raise ValueError('The native view has insufficient valid geographic support')
    usable = interior & covered
    patches = remap(cell_means.astype(np.float32), cv2.INTER_NEAREST, float('nan'))
    small_change = usable & (np.abs(patches) <= CHANGE_METRES)
    change_image = np.copy(holdout_view)
    change_image[np.isfinite(patches) & (np.abs(patches) > CHANGE_METRES)] = [223, 142, 60]
    difference = np.max(np.abs(rgb.astype(np.float32) - holdout_view), axis=2)
    heat = cv2.applyColorMap(np.rint(difference).astype(np.uint8), cv2.COLORMAP_INFERNO)[:, :, ::-1]
    heat[~usable] = [25, 30, 41]
    files = {'native-splat-srgb.png': rgb, 'act-2025-color-source.png': fit_view,
             'act-2023-withheld-reference.png': holdout_view, 'withheld-maximum-rgb-error.png': heat,
             'possible-ground-changes.png': change_image, 'visible-scan-mask.png': covered.astype(np.uint8) * 255}
    for label, pixels in files.items():
        Image.fromarray(pixels).save(args.output_dir / label)
    return {'size': [width, height], 'camera': camera, 'captureReceipt': receipt,
            'gpu': state.get('gpu'), 'technique': state.get('technique'), 'oit': state.get('oit'),
            'displayTransfer': 'Native scene-linear EXR clipped to [0,1] and encoded as sRGB',
            'geometryScope': 'One overhead view of measured bare earth colored by an aerial orthophoto. '
                             'Roof outlines from the photograph do not supply roof geometry.',
            'interiorGroundPixels': int(interior.sum()), 'coverage': coverage_method,
            'uncoveredInteriorGroundPixels': int((interior & ~covered).sum()),
            'uncoveredInteriorGroundFraction': float((interior & ~covered).sum() / interior.sum()),
            'nativeVsColorSource': photo_metrics(rgb, fit_view, usable),
            'nativeVsWithheld': photo_metrics(rgb, holdout_view, usable),
            'colorSourceVsWithheld': photo_metrics(fit_view, holdout_view, usable),
            'nativeVsWithheldSmallGroundChangeCells': photo_metrics(rgb, holdout_view, small_change),
            'reports': list(files)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--terrain', type=Path, required=True, help='2024 Belval district GeoTIFF')
    parser.add_argument('--color-source', type=Path, required=True, help='2025 ACT district orthophoto')
    parser.add_argument('--reference-photo', type=Path, required=True, help='2023 ACT orthophoto at the same outer bounds')
    parser.add_argument('--reference-lidar', type=Path, required=True, help='2019 ACT Belval parent tile LAZ archive')
    parser.add_argument('--capture-exr', type=Path, help='Optional native scan-only nadir scene-linear frame')
    mask = parser.add_mutually_exclusive_group()
    mask.add_argument('--capture-coverage', type=Path, help='Matching Capture Coverage PNG')
    mask.add_argument('--capture-hidden-exr', type=Path, help='Same native frame with the scan hidden')
    parser.add_argument('--capture-state', type=Path, help='Telemetry containing matching camera projections')
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    ground, valid, frame = read_terrain(args.terrain)
    fit, holdout = (read_rgb(path) for path in (args.color_source, args.reference_photo))
    if fit.shape != holdout.shape:
        raise ValueError('Expected matching pixel sizes and orthophoto footprint')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    terrain, cell_means = height_cells(args.reference_lidar, ground, valid, frame, args.output_dir)
    report = {'format': 'VulkanSceneRendererBelvalCaptureAccuracy', 'version': 1,
              'horizontalReference': 'EPSG:2169', 'terrainVerticalReference': 'EPSG:9895',
              'license': 'CC0-1.0, Administration du cadastre et de la topographie, Luxembourg',
              'inputs': {path.name: fingerprint(path) for path in
                         (args.terrain, args.color_source, args.reference_photo, args.reference_lidar)},
              'independentGround': terrain,
              'independentOrthophoto': image_landmarks(fit, holdout, ground, valid, frame, args.output_dir)}
    native = (args.capture_exr, args.capture_coverage or args.capture_hidden_exr, args.capture_state)
    if any(native):
        if not all(native):
            parser.error('Supply the native EXR, either mask source and camera telemetry together')
        report['inputs'].update({path.name: fingerprint(path) for path in native})
        report['nativeViewport'] = native_comparison(args, fit, holdout, ground, valid, frame, cell_means)
    destination = args.output_dir / 'belval-accuracy.json'
    destination.write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(destination)


if __name__ == '__main__':
    main()
