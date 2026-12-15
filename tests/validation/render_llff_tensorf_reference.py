"""Render LLFF held-out cameras directly from the NerfBaselines TensorVMSplit checkpoint.

Run with the same CPU PyTorch, NumPy and Pillow environment as the grid baker.
Only --compare reads published images, after all requested frames are rendered.
"""

import argparse
import json
import math
from pathlib import Path
import time

import numpy as np
from PIL import Image
import torch

import bake_llff_tensorf_reference as baker


def sample_count(model):
    """Reproduce TensoRF's evaluation sample count (N_samples=-1)."""
    extent = model.bounds[1] - model.bounds[0]
    cells = torch.as_tensor(model.settings['gridSize']) - 1
    ratio = float(model.settings['step_ratio'])
    if (extent.shape != (3,) or cells.shape != (3,) or not (cells > 0).all() or
            not (extent > 0).all() or not math.isfinite(ratio) or ratio <= 0):
        raise ValueError('Invalid checkpoint grid or step ratio')
    step = (extent / cells).mean() * ratio
    count = float(torch.linalg.vector_norm(extent) / step)
    if not math.isfinite(count) or count < 1:
        raise ValueError('Invalid checkpoint sample count')
    return int(count) + 1


def ndc_rays(pose, intrinsics, native_size, size):
    """Map calibrated pixel centres to the training ray's near point and NDC displacement."""
    width, height = size
    w, h = native_size
    fx, fy, cx, cy = intrinsics
    if (min(width, height, w, h, fx, fy) <= 0 or not np.isfinite(intrinsics).all()
            or not np.isfinite(pose).all()):
        raise ValueError('Expected positive sizes, focal lengths and a finite camera')
    y, x = np.indices((height, width), dtype=np.float64).reshape(2, -1)
    local = np.column_stack((((x + .5) * w / width - cx) / fx,
                             ((y + .5) * h / height - cy) / fy, np.ones_like(x)))
    origin = pose[:3, 3] * baker.TRAINING_X_MIRROR
    direction = (local @ pose[:3, :3].T) * baker.TRAINING_X_MIRROR
    if origin[2] <= -1 or np.any(direction[:, 2] >= 0):
        raise ValueError('Expected a forward-facing camera looking through the LLFF near plane')
    # The adapter's ndc_rays_blender uses the original fx on both axes.
    # The pinhole unprojection above still uses both focal lengths and the principal point.
    scale = np.array([2 * fx / w, 2 * fx / h])
    slope = direction[:, :2] / direction[:, 2:]
    xy = origin[:2] - (1 + origin[2]) * slope
    near = np.column_stack((scale * xy, -np.ones(len(x))))
    far = np.column_stack((-scale * slope, np.ones(len(x))))
    return torch.as_tensor(near, dtype=torch.float32), torch.as_tensor(far - near, dtype=torch.float32)


@torch.inference_mode()
def integrate(model, origins, directions, count, chunk):
    """Evaluate the network along NDC rays and composite its native sRGB on black."""
    if count < 2 or chunk < 1:
        raise ValueError('Expected at least two samples and a positive ray chunk')
    if origins.shape != directions.shape or origins.ndim != 2 or origins.shape[1] != 3 or not len(origins):
        raise ValueError('Expected matching nonempty ray arrays with three components')
    if list(model.settings['near_far']) != [0., 1.]:
        raise ValueError('Expected the LLFF NDC interval [0, 1]')
    threshold = float(model.settings['rayMarch_weight_thres'])
    if not 0 <= threshold < 1:
        raise ValueError('Invalid checkpoint ray weight threshold')
    times = torch.linspace(0, 1, count)
    intervals = torch.diff(times)
    output = torch.empty((len(origins), 3))
    for start in range(0, len(origins), chunk):
        rows = slice(start, start + chunk)
        delta = directions[rows]
        lengths = torch.linalg.vector_norm(delta, dim=1, keepdim=True)
        # TensoRF samples at the left endpoint. Its last sample has zero distance.
        points = origins[rows, None] + delta[:, None] * times[:-1, None]
        views = (delta / lengths)[:, None].expand_as(points)
        sigma, linear = model.sample(points.reshape(-1, 3), views.reshape(-1, 3))
        tau = sigma.reshape(len(delta), -1) * intervals * lengths
        alpha = 1 - torch.exp(-tau)
        remainder = torch.cat((torch.ones_like(alpha[:, :1]), 1 - alpha[:, :-1] + 1e-10), dim=1)
        weights = alpha * remainder.cumprod(dim=1)
        # The threshold affects shading only. Even small weights attenuate later samples.
        weights = torch.where(weights > threshold, weights, 0)
        # The shared sampler exposes linear RGB for the Euclidean grid.
        srgb = torch.where(linear <= .0031308, 12.92 * linear, 1.055 * linear.pow(1 / 2.4) - .055)
        output[rows] = (weights[..., None] * srgb.reshape_as(points)).sum(dim=1)
    if not torch.isfinite(output).all():
        raise ValueError('Non-finite network output')
    return output.clamp_(0, 1).numpy()


def compare(rendered, media, relative):
    """Compare float sRGB using the grid benchmark's reference reduction."""
    height, width = rendered.shape[:2]
    paths = [media / label / relative for label in ('color', 'gt-color')]
    refs, centres = [], []
    for path in paths:
        with Image.open(path) as image:
            rgb = image.convert('RGB')
            refs.append(np.asarray(rgb.resize((width, height), Image.Resampling.LANCZOS), dtype=np.float32) / 255)
            # Odd integer reductions preserve exact native pixel centres. This
            # second comparison separates sampling differences from network error.
            sx, rx = divmod(rgb.width, width)
            sy, ry = divmod(rgb.height, height)
            if rx == ry == 0 and sx % 2 and sy % 2:
                centres.append(np.asarray(rgb)[sy // 2::sy, sx // 2::sx].astype(np.float32) / 255)
    network, photo = refs
    result = {'networkSha256': baker.sha256(paths[0]), 'photoSha256': baker.sha256(paths[1]),
              'directVsNetworkPsnr': baker.psnr(rendered, network),
              'directVsPhotoPsnr': baker.psnr(rendered, photo), 'networkVsPhotoPsnr': baker.psnr(network, photo)}
    if len(centres) == 2:
        result['nativePixelCentres'] = {'directVsNetworkPsnr': baker.psnr(rendered, centres[0]),
                                         'directVsPhotoPsnr': baker.psnr(rendered, centres[1]),
                                         'networkVsPhotoPsnr': baker.psnr(*centres)}
    return result


def render(source, output, scene, size, chunk, indices=None, compare_images=False):
    started = time.perf_counter()
    if min(size) <= 0 or math.prod(size) > 2_000_000 or chunk <= 0:
        raise ValueError('Expected a positive ray chunk and a positive raster of at most two million pixels')
    if output.resolve().is_relative_to(source.resolve()):
        raise ValueError('Use a new render directory outside the source archive')
    media = source / 'predictions'
    checkpoint = source / 'checkpoint' / 'tensorf.th'
    metadata_path = checkpoint.with_name('metadata.json')
    metadata = json.loads(metadata_path.read_text(encoding='utf-8'))
    profile = metadata['dataset_metadata']
    if profile['type'] != 'forward-facing' or profile['id'] != 'llff' or metadata['white_bg']:
        raise ValueError('Expected a forward-facing LLFF checkpoint with a black background')
    transform = np.asarray(metadata['dataset_transform'])
    paths = sorted((media / 'cameras').rglob('*.npz'))
    if indices is None:
        indices = list(range(1, len(paths) + 1))
    if not indices or len(set(indices)) != len(indices) or any(i < 1 or i > len(paths) for i in indices):
        raise ValueError('Expected unique, one-based held-out camera indices')
    model = baker.TensorVMSplit(checkpoint)
    count = sample_count(model)
    report = {
        'method': 'Direct TensoRF TensorVMSplit, NDC, sRGB on black, CPU',
        'source': f'https://huggingface.co/nerfbaselines/nerfbaselines/resolve/main/tensorf/llff/{scene}.zip',
        'checkpointSha256': baker.sha256(checkpoint), 'metadataSha256': baker.sha256(metadata_path),
        'rendererSha256': baker.sha256(Path(__file__)), 'samplerSha256': baker.sha256(Path(baker.__file__)),
        'torchVersion': torch.__version__, 'threads': torch.get_num_threads(),
        'samplesPerRay': count, 'rayChunk': chunk, 'width': size[0], 'height': size[1],
        'comparisons': [],
    }
    output.mkdir(parents=True, exist_ok=False)
    frames = []
    for index in indices:
        path = paths[index - 1]
        key = f'held-out-{index}'
        relative = path.relative_to(media / 'cameras').with_suffix('.png')
        print(f'Rendering {scene} {key} with {count} samples per ray', flush=True)
        start = time.perf_counter()
        with np.load(path, allow_pickle=False) as camera:
            if camera['camera_models'].item() != 0 or np.any(camera['distortion_parameters']):
                raise ValueError('Expected an undistorted pinhole camera')
            pose = baker.calibrated_pose(camera, transform)
            rays = ndc_rays(pose, camera['intrinsics'], camera['image_sizes'], size)
        rgb = integrate(model, *rays, count, chunk).reshape(size[1], size[0], 3)
        elapsed = time.perf_counter() - start
        capture = output / f'{key}-direct.png'
        Image.fromarray((rgb * 255).round().astype(np.uint8)).save(capture)
        report['comparisons'].append({
            'camera': key, 'publishedView': relative.as_posix(), 'cameraSha256': baker.sha256(path),
            'renderSeconds': elapsed, 'image': capture.name, 'imageSha256': baker.sha256(capture),
        })
        if compare_images:
            frames.append((rgb, relative))
        print(f'Saved {capture} after {elapsed:.2f} seconds', flush=True)
    if compare_images:
        report['comparison'] = 'Float sRGB vs published RGB reduced with Lanczos, PSNR in dB'
        for row, (rgb, relative) in zip(report['comparisons'], frames, strict=True):
            row.update(compare(rgb, media, relative))
    report['totalSeconds'] = time.perf_counter() - started
    (output / 'comparison.json').write_text(json.dumps(report, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='extracted NerfBaselines result archive')
    parser.add_argument('output', type=Path, help='new directory for captures and comparison.json')
    parser.add_argument('--scene', choices=('fortress', 'room'), required=True)
    parser.add_argument('--size', nargs=2, type=int, default=(336, 252), metavar=('WIDTH', 'HEIGHT'))
    parser.add_argument('--cameras', nargs='+', type=int, help='one-based held-out camera indices, default all')
    parser.add_argument('--chunk', type=int, default=96, help='rays evaluated together')
    parser.add_argument('--threads', type=int, default=4)
    parser.add_argument('--compare', action='store_true', help='read predictions and photos after rendering')
    args = parser.parse_args()
    if args.threads <= 0:
        parser.error('--threads must be positive')
    torch.set_num_threads(args.threads)
    report = render(args.source, args.output, args.scene, tuple(args.size), args.chunk, args.cameras, args.compare)
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
