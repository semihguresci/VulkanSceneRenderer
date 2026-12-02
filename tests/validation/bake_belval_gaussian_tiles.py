"""Build the offline Belval Gaussian streaming fixture from the pinned ACT rasters."""

import argparse
import gzip
import hashlib
import json
from pathlib import Path
import shutil
import struct

import cv2
import numpy as np
from PIL import Image


DATASET = {
    'belval-district-dtm2024.tif': '29214baa43c9af60b3ab695a2d650621c2a9e91b9c14f7d73816354b009ecb6e',
    'belval-district-ortho2025.png': '709b7cd8f0e06f7d37a64f41059a5198ea7d8da24910b85c6c71ec9a62f6954b',
    'belval-district-ortho2025.pgw': '13c67c5f6ac51dc494c1adc48b7c2a880f8fc4efb5b01b5f7e9e671546db130e',
}
PROJECT_ORIGIN = (64131.0, 63317.0, 300.0)
FOOTPRINT = (63381.0, 62567.0, 64881.0, 64067.0)
SAMPLE_COUNT = 1000
SAMPLE_SPACING = 1.5
LEVELS = 4
POSITION_FRACTION_BITS = 12
POSITION_UNITS = 1 << POSITION_FRACTION_BITS
SH0 = 0.2820947918
GPU_BYTES_PER_SH0 = 48 + 12
MIB = 1024 * 1024
PROVENANCE = {
    'captureId': 'act-belval-district-dtm2024-ortho2025',
    'method': 'ACT bare-earth survey raster and aerial RGB, converted to Gaussian terrain surfels',
    'capturedAt': 'LiDAR 2024 and orthophoto 2025-05',
    'producer': 'Luxembourg Administration du cadastre et de la topographie (ACT)',
    'notes': 'CC0 1.0. EPSG:2169 projected and EPSG:9895 ellipsoidal heights. '
             'The data represents the measured ground surface. Buildings are authored IFC context.',
}


def fingerprint(path):
    with path.open('rb') as stream:
        return {'byteSize': path.stat().st_size, 'sha256': hashlib.file_digest(stream, 'sha256').hexdigest()}


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def read_sources(folder):
    for name, digest in DATASET.items():
        if fingerprint(folder / name)['sha256'] != digest:
            raise ValueError(f'Unexpected ACT source fingerprint: {name}')
    ground = cv2.imread(str(folder / 'belval-district-dtm2024.tif'), cv2.IMREAD_UNCHANGED)
    if ground is None or ground.shape != (SAMPLE_COUNT, SAMPLE_COUNT) or ground.dtype != np.float64:
        raise ValueError('Expected the verified 1000 × 1000 Float64 DTM')
    with Image.open(folder / 'belval-district-ortho2025.png') as ortho:
        if ortho.size != (3 * SAMPLE_COUNT, 3 * SAMPLE_COUNT):
            raise ValueError('Expected the verified 3000 × 3000 district orthophoto')
        # Nine 0.5 m photo pixels cover each 1.5 m ground cell.
        rgb = np.asarray(ortho.convert('RGB')).reshape(SAMPLE_COUNT, 3, SAMPLE_COUNT, 3, 3)
        color = rgb.mean(axis=(1, 3)) / 255.0
    valid = np.isfinite(ground) & (ground != -9999.0)
    x = FOOTPRINT[0] - PROJECT_ORIGIN[0] + SAMPLE_SPACING * (np.arange(SAMPLE_COUNT) + 0.5)
    z = PROJECT_ORIGIN[1] - FOOTPRINT[3] + SAMPLE_SPACING * (np.arange(SAMPLE_COUNT) + 0.5)
    xx, zz = np.meshgrid(x, z)
    positions = np.stack((xx, np.where(valid, ground - PROJECT_ORIGIN[2], 0), zz), axis=-1)
    return positions, normals(ground, valid), color, valid


def normals(ground, valid):
    # Use one-sided gradients at NoData boundaries and the survey footprint.
    # Edges that are invalid on either side contribute no slope.
    slopes = []
    for axis in (1, 0):
        terrain = np.moveaxis(ground, axis, 0)
        covered = np.moveaxis(valid, axis, 0)
        edges = covered[1:] & covered[:-1]
        delta = np.where(edges, (terrain[1:] - terrain[:-1]) / SAMPLE_SPACING, 0.)
        gradient = np.pad(delta, ((1, 0), (0, 0))) + np.pad(delta, ((0, 1), (0, 0)))
        edge_count = np.pad(edges, ((1, 0), (0, 0))).astype(np.int32) + np.pad(edges, ((0, 1), (0, 0)))
        slopes.append(np.moveaxis(gradient / np.maximum(edge_count, 1), 0, axis))
    surface = np.stack((-slopes[0], np.ones_like(ground), -slopes[1]), axis=-1)
    return surface / np.linalg.norm(surface, axis=-1, keepdims=True)


def level_samples(positions, normal, color, valid, stride):
    if stride == 1:
        return positions, normal, color, valid.astype(np.float64), np.zeros(valid.shape)
    side = SAMPLE_COUNT // stride
    coverage = valid.reshape(side, stride, side, stride).sum(axis=(1, 3))

    def average(data):
        blocks = np.where(valid[..., None], data, 0.).reshape(side, stride, side, stride, 3)
        return blocks.sum(axis=(1, 3)) / np.maximum(coverage[..., None], 1)

    centers = average(positions)
    tangent = average(normal)
    tangent /= np.maximum(np.linalg.norm(tangent, axis=-1, keepdims=True), 1.e-12)
    # Geometric error is the largest distance from any covered source sample
    # to its coarse surfel center, including variation in elevation.
    delta = positions.reshape(side, stride, side, stride, 3) - centers[:, None, :, None, :]
    distance = np.linalg.norm(delta, axis=-1)
    errors = np.where(valid.reshape(side, stride, side, stride), distance, 0.).max(axis=(1, 3))
    return centers, tangent, average(color), coverage / (stride * stride), errors


def byte_round(values):
    return np.clip(np.rint(values), 0, 255).astype('u1')


def quantize_rotation(normals):
    # Quaternion rotating +Y onto the surface normal, in [x, y, z, w] order.
    q = np.stack((normals[:, 2], np.zeros(len(normals)), -normals[:, 0], 1. + normals[:, 1]), axis=-1)
    q /= np.linalg.norm(q, axis=-1, keepdims=True)
    largest = np.argmax(np.abs(q), axis=-1)
    q *= np.where(q[np.arange(len(q)), largest] < 0, -1., 1.)[:, None]
    encoded = largest.astype('<u4')
    packable = np.ones_like(q, dtype=bool)
    packable[np.arange(len(q)), largest] = False
    components = q[packable].reshape(len(q), 3)
    limit = np.sqrt(.5)
    magnitudes = np.clip(np.rint(np.abs(components) * (511. / limit)), 0, 511).astype('<u4')
    unsigned = magnitudes | (np.signbit(components).astype('<u4') << 9)
    for axis in range(3):
        encoded = (encoded << 10) | unsigned[:, axis]
    # Recover the quantized quaternion for the exact three-sigma local bounds.
    decoded = np.zeros_like(q)
    decoded[packable] = (np.copysign(magnitudes * (limit / 511.), components)).ravel()
    decoded[np.arange(len(q)), largest] = np.sqrt(np.maximum(0., 1. - np.sum(decoded ** 2, axis=-1)))
    return encoded, decoded.astype('<f4').astype(np.float64)


def write_spz(path, positions, normals, rgb, coverage, spacing):
    if len(positions) == 0:
        raise ValueError('SPZ payload requires at least one Gaussian')
    fixed = np.rint(positions * POSITION_UNITS).astype(np.int32)
    if np.any(fixed < -(1 << 23)) or np.any(fixed >= (1 << 23)):
        raise ValueError('SPZ source must fit signed 24-bit relative coordinates')
    position_bytes = ((fixed[..., None] >> np.array([0, 8, 16])) & 255).astype('u1')
    rotations, decoded_rotation = quantize_rotation(normals)
    opacity = byte_round(255. * .98 * coverage)
    # The native SPZ codec maps byte RGB to RGB SH0, which the splat pass
    # reconstructs in the source sRGB color space before scene blending.
    color = byte_round(255. * (.5 + .15 * (rgb - .5) / SH0))
    scale = byte_round((np.log(np.array([.63, .055, .63]) * spacing) + 10.) * 16.)
    scales = np.broadcast_to(scale, (len(fixed), 3))
    # Zero SH degree, right/up/back axes, gzip streams. Version 3 rotations
    # omit the largest component and store three 10-bit signed magnitudes.
    header = struct.pack('<4sIIBBBB', b'NGSP', 3, len(fixed), 0, POSITION_FRACTION_BITS, 0, 0)
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open('wb') as stream, gzip.GzipFile(filename='', fileobj=stream, mode='wb', mtime=0) as encoded:
        encoded.write(header)
        for values in (position_bytes, opacity, color, scales, rotations):
            encoded.write(values.tobytes())
    decoded_center = fixed.astype(np.float64) / POSITION_UNITS
    decoded_scale = np.exp(scale.astype(np.float32) / 16. - 10.).astype(np.float64)
    x, y, z, w = decoded_rotation.T
    vertical = np.stack((2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)), axis=-1)
    squared_vertical = vertical ** 2
    radius = 3. * np.sqrt((1. - squared_vertical) * decoded_scale[0] ** 2 + squared_vertical * decoded_scale[1] ** 2)
    # Margin covers decoder float rounding and float AABB publication.
    return ((decoded_center - radius).min(axis=0) - .001, (decoded_center + radius).max(axis=0) + .001,
            decoded_center)


def create_tiles(output, levels):
    tiles = []
    level_receipts = [{} for _ in levels]
    leaf_quantization = []

    def add_tile(level, row, column):
        centers, tangent, rgb, coverage, error = levels[level]
        tile_cells = SAMPLE_COUNT // (1 << (LEVELS - 1))
        row_start = tile_cells * row
        col_start = tile_cells * column
        tile_slice = np.s_[row_start:row_start + tile_cells, col_start:col_start + tile_cells]
        valid = coverage[tile_slice] > 0
        if not valid.any():
            return None
        tile_id = f'l{level}-r{row}-c{column}'
        span = SAMPLE_COUNT * SAMPLE_SPACING / (1 << level)
        origin = np.array([span * (column + .5) - 750., 0., span * (row + .5) - 750.])
        relative = f'tiles/{tile_id}.spz'
        position = centers[tile_slice][valid]
        low, high, quantized_center = write_spz(output / relative, position - origin,
                                               tangent[tile_slice][valid], rgb[tile_slice][valid],
                                               coverage[tile_slice][valid], SAMPLE_SPACING * (1 << (LEVELS - 1 - level)))
        if level == len(levels) - 1:
            leaf_quantization.append(float(np.abs(quantized_center + origin - position).max()))
        source = fingerprint(output / relative)
        tile = {'id': tile_id, 'origin': origin.tolist(), 'children': [],
                'source': {'path': relative, 'fingerprint': source}, 'gpuBytes': int(valid.sum()) * GPU_BYTES_PER_SH0,
                'geometricError': float(error[tile_slice].max())}
        index = len(tiles)
        tiles.append(tile)
        if level < len(levels) - 1:
            for dx, dz in ((0, 0), (1, 0), (0, 1), (1, 1)):
                child = add_tile(level + 1, row * 2 + dz, column * 2 + dx)
                if child is None:
                    continue
                node = tiles[child]
                tile['children'].append(child)
                child_offset = np.asarray(node['origin']) - origin
                low = np.minimum(low, np.asarray(node['boundsMin']) + child_offset)
                high = np.maximum(high, np.asarray(node['boundsMax']) + child_offset)
                tile['geometricError'] = max(tile['geometricError'], node['geometricError'])
        tile['boundsMin'] = low.tolist()
        tile['boundsMax'] = high.tolist()
        counts = level_receipts[level]
        for key, quantity in {'tiles': 1, 'splats': int(valid.sum()), 'fileBytes': source['byteSize'],
                              'gpuBytes': tile['gpuBytes']}.items():
            counts[key] = counts.get(key, 0) + quantity
        counts['maximumGeometricErrorMetres'] = max(counts.get('maximumGeometricErrorMetres', 0), tile['geometricError'])
        return index

    root = add_tile(0, 0, 0)
    if root != 0:
        raise ValueError('Expected a nonempty district root')
    package = {'format': 'VulkanSceneRendererGaussianTiles', 'version': 1, 'root': root,
               'provenance': PROVENANCE, 'tiles': tiles}
    return package, level_receipts, max(leaf_quantization)


def unpack_testing_reference(path):
    with gzip.open(path, 'rb') as stream:
        magic, version, count, degree, bits, flags, reserved = struct.unpack('<4sIIBBBB', stream.read(16))
        if (magic, version, degree, bits, flags, reserved) != (b'NGSP', 3, 0, POSITION_FRACTION_BITS, 0, 0):
            raise ValueError(f'Unexpected fixture SPZ header for {path.name}')
        center = np.frombuffer(stream.read(count * 9), dtype='u1').reshape(count, 3, 3).astype('<i4')
        center = np.sum(center << np.array([0, 8, 16], dtype='<i4'), dtype='<i4', axis=-1)
        center = (center ^ (1 << 23)) - (1 << 23)
        attributes = b''.join(stream.read(count * width) for width in (1, 3, 3, 4))
        if len(attributes) != count * 11 or stream.read(1):
            raise ValueError(f'Unexpected fixture SPZ attribute layout for {path.name}')
    return center, attributes


def reference_report(output, package, positions, normal, color, valid):
    reference = output / 'belval-district-full-resolution.spz'
    _, _, reference_center = write_spz(reference, positions[valid], normal[valid], color[valid],
                                       np.ones(int(valid.sum())), SAMPLE_SPACING)
    full_positions, full_attributes = unpack_testing_reference(reference)
    atlas_positions = np.full((SAMPLE_COUNT, SAMPLE_COUNT, 3), np.iinfo(np.int32).min, dtype='<i4')
    attribute_atlas = np.empty((SAMPLE_COUNT, SAMPLE_COUNT, 11), dtype='u1')

    def attribute_table(count, attributes):
        streams, start = [], 0
        for width in (1, 3, 3, 4):
            end = start + count * width
            streams.append(np.frombuffer(attributes[start:end], dtype='u1').reshape(count, width))
            start = end
        return np.concatenate(streams, axis=-1)

    for tile in package['tiles']:
        if tile['children']:
            continue
        local, attributes = unpack_testing_reference(output / tile['source']['path'])
        project = local + np.rint(np.asarray(tile['origin']) * POSITION_UNITS).astype('<i4')
        columns = np.rint((project[:, 0] / POSITION_UNITS + 750.) / SAMPLE_SPACING - .5).astype(int)
        rows = np.rint((project[:, 2] / POSITION_UNITS + 750.) / SAMPLE_SPACING - .5).astype(int)
        if np.any(atlas_positions[rows, columns, 0] != np.iinfo(np.int32).min):
            raise ValueError('Duplicate full-resolution splat at a tile seam')
        atlas_positions[rows, columns] = project
        attribute_atlas[rows, columns] = attribute_table(len(project), attributes)
    if not np.array_equal(atlas_positions[..., 0] != np.iinfo(np.int32).min, valid):
        raise ValueError('Full-resolution tiles differ from the ACT coverage mask')
    if not np.array_equal(atlas_positions[valid], full_positions):
        raise ValueError('Full-resolution tile centers differ from the unstreamed reference')
    if not np.array_equal(attribute_atlas[valid], attribute_table(len(full_positions), full_attributes)):
        raise ValueError('Full-resolution tile SPZ attributes differ from the unstreamed reference')
    witness = positions[500, 500]
    if not valid[500, 500]:
        raise ValueError('Expected a covered source cell next to the project origin')
    # The source centers are quarter-metre aligned and their surveyed heights
    # carry centimetres. Record an independent submillimetre codec-step witness
    # to expose Float32 cancellation at the projected easting as well.
    surveyed = witness[0] + PROJECT_ORIGIN[0]
    step = 1. / POSITION_UNITS
    naive_step = float(np.float32(surveyed + step) - np.float32(surveyed))
    return {'path': reference.name, 'fingerprint': fingerprint(reference), 'samples': len(full_positions),
            'leafCentersAndAllAttributesExact': True, 'coverageMaskExact': True,
            'maximumReferencePositionResidualMetres': float(np.abs(reference_center - positions[valid]).max()),
            'centreWitness': {'eastingNorthingMetres': [surveyed, PROJECT_ORIGIN[1] - witness[2]],
                              'dtmHeightMetres': witness[1] + PROJECT_ORIGIN[2],
                              'localCodecStepMetres': step, 'stepViaAbsoluteFloat32Metres': naive_step}}


def make_fault_variants(output, package):
    # A camera above the centre of the original southwestern campus block
    # requests these contiguous leaves on opposite sides of its tile seam.
    by_id = {node['id']: index for index, node in enumerate(package['tiles'])}
    missing, corrupt = by_id['l3-r3-c3'], by_id['l3-r3-c4']
    diagnostics = {}
    for name, target in (('missing', missing), ('corrupt', corrupt)):
        variant = json.loads(json.dumps(package))
        receipt = variant['tiles'][target]['source']
        relative = f'faults/{name}-{variant["tiles"][target]["id"]}.spz'
        if name == 'corrupt':
            path = output / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(output / receipt['path'], path)
            with path.open('r+b') as data:
                data.seek(receipt['fingerprint']['byteSize'] // 2)
                previous = data.read(1)
                data.seek(-1, 1)
                data.write(bytes([previous[0] ^ 0x40]))
        receipt['path'] = relative
        manifest = f'belval-district-{name}.vsrtiles'
        write_json(output / manifest, variant)
        diagnostics[name] = {'manifest': manifest, 'tileId': variant['tiles'][target]['id'], 'path': relative}
    return diagnostics


def seam_witnesses(positions, valid):
    # Each triplet records a finest-tile interface and two nearby surface
    # points at separate sample centers for image-space controls.
    tile_width = SAMPLE_COUNT // (1 << (LEVELS - 1))
    witnesses = []
    for axis in (0, 1):
        across = np.moveaxis(positions, axis, 0)
        covered = np.moveaxis(valid, axis, 0)
        for boundary in range(tile_width, SAMPLE_COUNT, tile_width):
            parallel = np.arange(2, SAMPLE_COUNT - 2, 5)
            parallel = parallel[np.all(covered[boundary - 2:boundary + 2, parallel], axis=0)]
            center = (across[boundary - 1, parallel] + across[boundary, parallel]) / 2.
            witnesses.extend(np.stack((center, across[boundary - 2, parallel], across[boundary + 1, parallel]),
                                      axis=1).tolist())
    return witnesses


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='Belval district folder with the pinned ACT rasters')
    parser.add_argument('output', type=Path, help='New directory for the fixtures')
    arguments = parser.parse_args()
    arguments.output.mkdir(parents=True, exist_ok=False)
    positions, normal, color, valid = read_sources(arguments.source)
    levels = [level_samples(positions, normal, color, valid, 1 << level) for level in reversed(range(LEVELS))]
    package, counts, quantization = create_tiles(arguments.output, levels)
    write_json(arguments.output / 'belval-district.vsrtiles', package)
    reference = reference_report(arguments.output, package, positions, normal, color, valid)
    faults = make_fault_variants(arguments.output, package)
    write_json(arguments.output / 'belval-seam-witnesses.json', seam_witnesses(positions, valid))
    write_json(arguments.output / 'belval-tile-verification.json', {
        'provenance': PROVENANCE, 'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
        'siteOriginEastNorthHeight': PROJECT_ORIGIN, 'areaEdgesWestSouthEastNorth': FOOTPRINT,
        'validSourceSamples': int(valid.sum()), 'sourceSampleSpacingMetres': SAMPLE_SPACING,
        'fixturePositionQuantizationMetres': 1. / POSITION_UNITS, 'maximumLeafResidualMetres': quantization,
        'diskBytes': sum(level['fileBytes'] for level in counts),
        'totalAmortizedGpuBytes': sum(level['gpuBytes'] for level in counts),
        'maxTileGpuBytes': max(tile['gpuBytes'] for tile in package['tiles']),
        'gpuBytesAllLeaves': counts[-1]['gpuBytes'], 'levels': counts,
        'reference': reference, 'faults': faults,
        'suggestedFlight': {
            'horizontalReference': 'EPSG:2169', 'coordinateMode': 'project-local east/up/south metres',
            'overviewEyeAndAim': [[1150., 1120., 1280.], [0., 8., 0.]],
            'inspectionEyeAndAim': [[-91., 28., -17.], [-58.75, 8.55, -51.25]],
            'verticalFovDegrees': 44., 'nearFarMetres': [.1, 6000.],
            'cameraSpeedMetresPerSecond': 120., 'budgetStressBytes': 16 * MIB,
        },
    })


if __name__ == '__main__':
    main()
