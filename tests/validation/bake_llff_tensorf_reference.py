"""Bake a NerfBaselines LLFF TensorVMSplit checkpoint and prepare held-out comparisons."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys

import numpy as np
from PIL import Image
import torch
from torch.nn import functional as F

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from pack_nerf_grid import IDENTITY, write_nerf_grid


LOWER = (-4., -3., -9.)
UPPER = (4., 3., -1.)
DEFAULT_DIMENSIONS = (192, 144, 151)
LEGACY_DIMENSIONS = (152, 112, 192)
CAMERA_AXES = np.diag((-1., -1., -1.))
TRAINING_X_MIRROR = (-1., 1., 1.)


def open_checkpoint(path):
    # NumPy's types here reconstruct the archived packed occupancy array. Tensor
    # loading stays restricted to weights and this exact set of legacy types.
    numpy_types = [(np._core.multiarray._reconstruct, 'numpy.core.multiarray._reconstruct'),
                   np.ndarray, np.dtype, type(np.dtype(np.uint8))]
    with torch.serialization.safe_globals(numpy_types):
        return torch.load(path, weights_only=True, map_location='cpu')


def srgb_to_linear(value):
    return torch.where(value <= .04045, value / 12.92, ((value + .055) / 1.055).pow(2.4))


def linear_to_srgb(value):
    value = np.clip(value, 0, 1)
    return np.where(value <= .0031308, value * 12.92, 1.055 * value ** (1 / 2.4) - .055)


class TensorVMSplit:
    def __init__(self, path):
        saved = open_checkpoint(path)
        self.settings = saved['kwargs']
        if (self.settings['shadingMode'] != 'MLP_Fea' or self.settings['view_pe'] != 0 or
                self.settings['fea_pe'] != 0 or self.settings['fea2denseAct'] != 'relu'):
            raise ValueError('This converter expects the published LLFF MLP_Fea ReLU configuration')
        self.weights = saved['state_dict']
        self.bounds = self.settings['aabb']
        self.mask_bounds = torch.as_tensor(saved['alphaMask.aabb'])
        shape = saved['alphaMask.shape']
        self.mask = torch.from_numpy(np.unpackbits(saved['alphaMask.mask'], count=int(np.prod(shape))).reshape(shape)).float()

    def factors(self, prefix, points):
        for i, (xy, z) in enumerate((((0, 1), 2), ((0, 2), 1), ((1, 2), 0))):
            plane = F.grid_sample(self.weights[f'{prefix}_plane.{i}'], points[:, xy].reshape(1, 1, -1, 2),
                                  align_corners=True)[0, :, 0]
            line_grid = torch.stack((torch.zeros_like(points[:, z]), points[:, z]), dim=1).reshape(1, 1, -1, 2)
            line = F.grid_sample(self.weights[f'{prefix}_line.{i}'], line_grid, align_corners=True)[0, :, 0]
            yield plane * line

    def sample(self, ndc, view):
        count = len(ndc)
        sigma, rgb = torch.zeros(count), torch.zeros((count, 3))
        within = ((ndc >= self.bounds[0]) & (ndc <= self.bounds[1])).all(dim=1)
        if not within.any():
            return sigma, rgb
        points = ndc[within]
        mask_grid = 2 * (points - self.mask_bounds[0]) / (self.mask_bounds[1] - self.mask_bounds[0]) - 1
        occupied = F.grid_sample(self.mask, mask_grid.reshape(1, 1, 1, -1, 3), align_corners=True).flatten() > 0
        within[within.clone()] = occupied
        points = points[occupied]
        if len(points) == 0:
            return sigma, rgb
        normalized = 2 * (points - self.bounds[0]) / (self.bounds[1] - self.bounds[0]) - 1
        density = sum(product.sum(dim=0) for product in self.factors('density', normalized)).relu()
        sigma[within] = density * self.settings['distance_scale']
        hits = density > 0
        within[within.clone()] = hits
        points = normalized[hits]
        if len(points) == 0:
            return sigma, rgb
        features = torch.cat(tuple(self.factors('app', points)), dim=0).T
        features = F.linear(features, self.weights['basis_mat.weight'])
        value = torch.cat((features, view[within]), dim=1)
        for layer in (0, 2, 4):
            value = F.linear(value, self.weights[f'renderModule.mlp.{layer}.weight'],
                             self.weights[f'renderModule.mlp.{layer}.bias'])
            value = value.sigmoid() if layer == 4 else value.relu()
        rgb[within] = srgb_to_linear(value)
        return sigma, rgb


def sample_world(model, positions, scale_xy):
    # The original LLFF model is defined in projective NDC. Bake its inverse
    # projection into a bounded Euclidean box. Convert extinction by the
    # local NDC Jacobian along a ray from the fixed central training viewpoint.
    point = positions * positions.new_tensor(TRAINING_X_MIRROR)
    direction = F.normalize(point, dim=-1)
    x, y, z = point.T
    dx, dy, dz = direction.T
    sx, sy = scale_xy
    ndc = torch.stack((-sx * x / z, -sy * y / z, 1 + 2 / z), dim=1)
    derivative = torch.stack((-sx * (dx - x * dz / z) / z,
                              -sy * (dy - y * dz / z) / z, -2 * dz / z.square()), dim=1)
    length = torch.linalg.vector_norm(derivative, dim=1)
    density, radiance = model.sample(ndc, derivative / length[:, None])
    return density * length, radiance


def pad_empty_colors(grid):
    """Extend straight RGB by one voxel in place, keeping density unchanged."""
    # Trilinear filtering blends colors even at corners with zero density.
    # Use only occupied neighbors so padding cannot propagate between slabs.
    samples = torch.from_numpy(grid)
    slab = 16
    for start in range(0, len(samples), slab):
        end = min(start + slab, len(samples))
        window = samples[max(0, start - 1):end + 1]
        # Include one real slice on either side, with zeros at box boundaries.
        # Explicit padding also handles grids only two vertices wide.
        pad = (1, 1, 1, 1, int(start == 0), int(end == len(samples)))
        weighted = F.pad(window.permute(3, 0, 1, 2), pad)
        weighted[1:] *= weighted[:1]
        totals = F.avg_pool3d(weighted, 3, stride=1, divisor_override=1).permute(1, 2, 3, 0)
        target = samples[start:end]
        fill = (target[..., 0] == 0) & (totals[..., 0] > 0)
        neighbors = totals[fill]
        target[..., 1:][fill] = neighbors[:, 1:] / neighbors[:, :1]


@torch.no_grad()
def bake(model, dimensions, lower, upper, scale_xy, *, legacy=False):
    x, y, z = [torch.linspace(lo, hi, count) for lo, hi, count in zip(lower, upper, dimensions, strict=True)]
    sy, sx = torch.meshgrid(y, x, indexing='ij')
    xy = torch.stack((sx.flatten(), sy.flatten()), dim=1)
    result = np.empty((len(z), len(y), len(x), 4), dtype='<f4')
    for i, depth in enumerate(z):
        voxels = torch.cat((xy, torch.full((len(xy), 1), depth)), dim=1)
        density, color = sample_world(model, voxels, scale_xy)
        result[i] = torch.cat((density[:, None], color), dim=1).reshape(len(y), len(x), 4).numpy()
    if not legacy:
        pad_empty_colors(result)
    return result


def calibrated_pose(camera, transform):
    pose = np.eye(4)
    pose[:3, :3] = CAMERA_AXES @ (transform[:3, :3] / np.linalg.norm(transform[:3, 0])) @ camera['poses'][:, :3]
    pose[:3, 3] = CAMERA_AXES @ (transform[:3, :3] @ camera['poses'][:, 3] + transform[:3, 3])
    if not np.allclose(pose[:3, :3].T @ pose[:3, :3], np.eye(3), atol=1e-6) or np.linalg.det(pose[:3, :3]) <= 0:
        raise ValueError('Benchmark camera does not have a right-handed rigid pose')
    return pose


def render_grid(grid, lower, upper, pose, intrinsics, size):
    width, height = size
    fx, fy, cx, cy = intrinsics
    y, x = torch.meshgrid(torch.arange(height) + .5, torch.arange(width) + .5, indexing='ij')
    local = torch.stack(((x - cx) / fx, (y - cy) / fy, torch.ones_like(x)), dim=-1).reshape(-1, 3)
    rays = F.normalize(local @ torch.tensor(pose[:3, :3].T).float(), dim=-1)
    origin = torch.tensor(pose[:3, 3]).float()
    lo, hi = torch.tensor(lower).float(), torch.tensor(upper).float()
    source = torch.from_numpy(grid).permute(3, 0, 1, 2)[None]
    resolution = torch.tensor(grid.shape[-2::-1]) - 1
    all_rgb, all_alpha = [], []
    for direction in rays.split(1024):
        near, far = (lo - origin) / direction, (hi - origin) / direction
        entry = torch.minimum(near, far).amax(dim=1).clamp(min=0)
        exit = torch.maximum(near, far).amin(dim=1).clamp(min=0)
        length = (exit - entry).clamp(min=0)
        steps = (2 * length[:, None] * (direction.abs() / (hi - lo)) * resolution).amax(dim=1).ceil().clamp(1, 384)
        cell = length / steps
        index = torch.arange(int(steps.max()))
        time = entry[:, None] + cell[:, None] * (index + .5)
        points = origin + time[..., None] * direction[:, None]
        positions = 2 * (points - lo) / (hi - lo) - 1
        field = F.grid_sample(source, positions[None, None], align_corners=True).squeeze(0).squeeze(1)
        tau = (field[0] * cell[:, None] * (index < steps[:, None])).clamp(0, 80)
        alpha = -torch.expm1(-tau)
        transmittance = torch.exp(-F.pad(tau[:, :-1].cumsum(dim=1), (1, 0)))
        weights = alpha * transmittance * (transmittance > .0005)
        rgb = torch.einsum('crs,rs->rc', field[1:4], weights)
        all_rgb.append(rgb.numpy())
        all_alpha.append(weights.sum(dim=1).numpy())
    return np.concatenate(all_rgb).reshape(height, width, 3), np.concatenate(all_alpha).reshape(height, width)


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def psnr(a, b, mask=None):
    difference = a - b
    if mask is not None:
        difference = difference[mask]
    return float(-10 * np.log10(max(1e-12, np.mean(difference ** 2)))) if len(difference) else None


def bake_benchmark(source, output, scene, dimensions, size, *, legacy=False):
    if not all(2 <= n <= 192 for n in dimensions) or math.prod(dimensions) * 16 > 64 * (1 << 20):
        raise ValueError('Grid dimensions must be in [2, 192] and the payload must fit in 64 MiB')
    if not all(n > 0 for n in size) or math.prod(size) > 2_000_000:
        raise ValueError('Reference raster dimensions must be positive and fit in two million pixels')
    output.mkdir(parents=True, exist_ok=True)
    media = source / 'predictions'
    checkpoint = source / 'checkpoint' / 'tensorf.th'
    metadata = json.loads((checkpoint.parent / 'metadata.json').read_text(encoding='utf-8'))
    profile = metadata['dataset_metadata']
    if profile['type'] != 'forward-facing' or profile['id'] != 'llff' or metadata['white_bg']:
        raise ValueError('Expected the published forward-facing LLFF profile with black compositing background')
    transform = np.array(metadata['dataset_transform'])
    paths = sorted((media / 'cameras').rglob('*.npz'))
    if not paths:
        raise ValueError('No published held-out cameras are present')
    with np.load(paths[0], allow_pickle=False) as camera:
        scale_xy = 2 * camera['intrinsics'][:2] / camera['image_sizes']
    print(f'Baking {scene} at {dimensions}', flush=True)
    grid = bake(TensorVMSplit(checkpoint), dimensions, LOWER, UPPER, scale_xy, legacy=legacy)
    package = output / f'{scene}.vsrnerf'
    write_nerf_grid(package, grid, LOWER, UPPER)
    cameras, comparisons = [], []
    for index, path in enumerate(paths):
        with np.load(path, allow_pickle=False) as camera:
            pose = calibrated_pose(camera, transform)
            width, height = camera['image_sizes']
            intrinsics = camera['intrinsics'] * np.tile(np.array(size) / (width, height), 2)
        key = f'held-out-{index + 1}'
        print(f'Rendering CPU reference for {scene} {key}', flush=True)
        cameras.append({'id': key, 'image': None, 'sourceFromCamera': pose.flatten(order='F').tolist(),
                        'width': size[0], 'height': size[1], 'fx': intrinsics[0], 'fy': intrinsics[1],
                        'cx': intrinsics[2], 'cy': intrinsics[3], 'distortion': None})
        rgb, alpha = render_grid(grid, LOWER, UPPER, pose, intrinsics, size)
        np.savez(output / f'{key}-cpu.npz', rgb=rgb, alpha=alpha)
        baked = linear_to_srgb(rgb)
        original = path.relative_to(media / 'cameras').with_suffix('.png')
        actual = []
        for label in ('color', 'gt-color'):
            with Image.open(media / label / original) as image:
                reference = image.convert('RGB').resize(size, Image.Resampling.LANCZOS)
                reference.save(output / f'{key}-{label}.png')
                actual.append(np.asarray(reference).astype(np.float32) / 255)
        Image.fromarray((baked * 255).round().astype(np.uint8)).save(output / f'{key}-grid.png')
        supported = alpha >= .95
        comparisons.append({'camera': key, 'publishedView': original.name, 'coveredFraction95': float(supported.mean()),
                            'angleFromNominalDegrees': float(np.degrees(np.arccos(np.clip(-pose[2, 2], -1, 1)))),
                            'gridVsNetworkPsnr': psnr(baked, actual[0]),
                            'coveredGridVsNetworkPsnr': psnr(baked, actual[0], supported),
                            'gridVsPhotoPsnr': psnr(baked, actual[1]), 'networkVsPhotoPsnr': psnr(*actual)})

    site = {'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': scene, 'name': f'LLFF {scene}',
            'representation': 'nerf', 'sourceAxes': 'yUp', 'sourceUnits': 'reconstructionUnits', 'sourceOrigin': [0, 0, 0],
            'source': {'path': package.name, 'fingerprint': {'byteSize': package.stat().st_size, 'sha256': sha256(package)}},
            'horizontalReference': 'EPSG:25832', 'verticalReference': 'EPSG:5783',
            'axisOrder': 'eastingNorthingHeight', 'metresPerSurveyUnit': 1,
            'surveyTransform': {'origin': [450000, 5410000, 25], 'surveyFromRebasedSource': IDENTITY},
            'controls': [], 'dependencies': [], 'cameras': cameras,
            'provenance': {'captureId': f'llff-{scene}', 'method': 'TensoRF', 'capturedAt': '',
                           'producer': 'NerfBaselines', 'notes': 'Offline grid baked from the published LLFF checkpoint. Placement is a synthetic site fixture.'}}
    (output / 'site.json').write_text(json.dumps(site, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    proof = {'source': f'https://huggingface.co/nerfbaselines/nerfbaselines/resolve/main/tensorf/llff/{scene}.zip',
             'checkpointSha256': sha256(checkpoint), 'gridBounds': [LOWER, UPPER], 'gridDimensions': dimensions,
             'emptyVoxelColor': 'black' if legacy else 'densityWeightedNeighbors',
             'comparisons': comparisons}
    (output / 'comparison.json').write_text(json.dumps(proof, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    print(json.dumps(proof, indent=2), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='extracted NerfBaselines result archive')
    parser.add_argument('output', type=Path, help='new comparison and package directory')
    parser.add_argument('--scene', choices=('room', 'fortress'), required=True)
    parser.add_argument('--dimensions', nargs=3, type=int, metavar=('X', 'Y', 'Z'),
                        help='override the grid dimensions (default 192 144 151)')
    parser.add_argument('--legacy', action='store_true',
                        help='keep empty voxels black and default to the original 152 112 192 grid')
    parser.add_argument('--size', nargs=2, type=int, default=(336, 252), metavar=('WIDTH', 'HEIGHT'))
    parser.add_argument('--threads', type=int, default=8)
    args = parser.parse_args()
    torch.set_num_threads(args.threads)
    dimensions = args.dimensions or (LEGACY_DIMENSIONS if args.legacy else DEFAULT_DIMENSIONS)
    bake_benchmark(args.source.resolve(), args.output.resolve(), args.scene, dimensions, tuple(args.size),
                   legacy=args.legacy)


if __name__ == '__main__':
    main()
