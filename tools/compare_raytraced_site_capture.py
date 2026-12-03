#!/usr/bin/env python3
"""Replay registered scan/proposal inputs in NVIDIA Vulkan Gaussian Splatting."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import time

import numpy as np


VKGS_RELEASE = '2026.2.12'
VKGS_WINDOWS_EXE_SHA256 = '2a918e90fde1fade3d968e2ea8847f35316a7f551353c62e8097eb4930f8abee'
# The pinned Graphdeco PLY loader changes RDF to RUB. Undo that change for project-world PLYs.
PROJECT_PLY_ROTATION = [180., 0., 0.]
VKGS_VISUALIZE_SPLAT_ID = 15
MIN_CAPTURE_COVERAGE = .01
RGBA32_HEADER = struct.Struct('<4I')
LUMINANCE = np.array([.2126, .7152, .0722], dtype=np.float32)


def sha256(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def write_json(path, value):
    temporary = path.with_suffix(path.suffix + '.tmp')
    temporary.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')
    temporary.replace(path)


def portable_path(asset, project):
    try:
        return Path(os.path.relpath(asset, project.parent)).as_posix()
    except ValueError:  # Assets may be on another Windows drive.
        return asset.as_posix()


def sun_rotation(direction):
    # The vendor rotates the local -Z axis as Rz * Ry * Rx.
    x, y, z = (float(component) for component in direction)
    length = math.hypot(x, y, z)
    if not math.isfinite(length) or length < 1e-8:
        raise ValueError('Native sun direction is invalid')
    return [math.degrees(math.asin(y / length)), math.degrees(math.atan2(-x, -z)), 0.]


def vendor_project(path, presets, light, hdr, scan, meshes, baked, roughness, frames, bounces):
    material = {
        'baseColor': [0., 0., 0.] if baked else [1., 1., 1.],
        'emissive': [1., 1., 1.] if baked else [0., 0., 0.],
        'emissiveStrength': 1., 'metallic': 0., 'roughness': roughness,
        'specularFactor': 0. if baked else 1., 'specularColorFactor': [1., 1., 1.],
        'maxBounces': 0 if baked else bounces,
    }
    return {
        'version': 8, 'camera': presets[-1], 'cameras': presets,
        'renderer': {
            'pipeline': 2, 'useAABBs': False, 'useSpheres': False, 'rtxTraceStrategy': 2,
            'particleDepth': 1, 'rtxMaxBounces': bounces, 'lightingEnabled': True, 'shadowsMode': 2,
            'temporalSampling': True, 'temporalSamplesCount': frames * (len(presets) + 2),
            'sizeCulling': 0, 'maxShDegree': 0, 'dlssEnabled': False, 'vsync': False,
            'particleEmissiveAoEnabled': False,
        },
        'environment': {'mode': 2, 'enabled': True, 'ibl': {
            'file': portable_path(hdr, path), 'intensity': light['environmentIntensity'],
            'rotation': [0., 0., 0.],
        }},
        'splatSets': [{'id': 0, 'path': portable_path(scan, path), 'storage': 0}],
        'splats': [{'splatSetId': 0, 'name': 'Registered site capture', 'show': True,
                    'position': [0., 0., 0.], 'rotation': PROJECT_PLY_ROTATION, 'scale': [1., 1., 1.],
                    'material': material}],
        'meshAssets': [{'id': index, 'path': portable_path(mesh, path)} for index, mesh in enumerate(meshes)],
        'meshInstances': [{'meshAssetId': index, 'name': mesh.stem, 'show': True}
                          for index, mesh in enumerate(meshes)],
        'lights': {
            'assets': [{'id': 0, 'type': 0, 'enabled': 1, 'castOnGs': 1,
                        'color': light['directionalColor'], 'intensity': light['directionalIntensity']}],
            'instances': [{'assetId': 0, 'name': 'Geolocated sun', 'translation': [0., 0., 0.],
                           'rotation': sun_rotation(light['directionalDirection'])}],
        },
        'settings': {'navigation': {'transition': 0.}, 'grid': {'show': False},
                     'lightProxies': {'show': False}, 'transformHelpers': {'show': False}},
        # COLOR_MAIN is the pre-tonemap buffer, so captures use a shared display transform below.
        'tonemapping': {'isActive': 0, 'autoExposure': 0, 'dither': 0},
    }


def sequence_config(pose_count, frames, repeat_first=True):
    def timing(count, average):
        return [f'--sequenceframes {count}', f'--sequenceaverages {average}', '--sequenceresetframes 0', '']

    lines = ['SEQUENCE "Load"', *timing(12, 8)]
    presets = [*range(pose_count), 0] if repeat_first else range(pose_count)
    for index, preset in enumerate(presets):
        lines += [f'SEQUENCE "Pose {index}"', f'--activateCameraPreset {preset}', *timing(frames, frames // 2),
                  f'SEQUENCE "Export {index}"', '--saveImageBuffer 0', f'--saveImage "pose-{index}.raw"',
                  *timing(1, 1)]
    return '\n'.join(lines)


def native_previews(receipt, name, size, poses):
    previews = {}
    for run in receipt['runs']:
        if run['export'] or run['light'] != name or tuple(run['size']) != size:
            continue
        if [frame['pose'] for frame in run['frames']] != poses:
            raise ValueError(f'Native camera path does not match the recipe for {name}')
        previews[run['mode'] + '@' + run['technique']] = run['frames']
    if not any(key.startswith('relightable@') for key in previews):
        raise ValueError(f'Native receipt has no matching relightable preview for {name}')
    return previews


def measured_camera(frame, camera):
    # Reverse-Z perspective maps d=near to 1 and d=far to 0, with clip W=d.
    matrix = np.asarray(frame['camera']['unjitteredViewProjColumns'], dtype=float).T
    depth_axis = matrix[3, :3]
    slope = float(matrix[2, :3] @ depth_axis / (depth_axis @ depth_axis))
    intercept = float(matrix[2, 3] - slope * matrix[3, 3])
    if not slope < 0. or not intercept > 0.:
        raise ValueError('Native replay needs a finite reverse-Z perspective lens')
    near, far = intercept / (1. - slope), -intercept / slope
    focal_scale = float(np.linalg.norm(matrix[1, :3]))
    vertical_fov = math.degrees(2. * math.atan(1. / focal_scale))
    if not math.isclose(vertical_fov, camera['verticalFovDegrees'], abs_tol=.001):
        raise ValueError('Native lens field of view differs from the case recipe')
    for key, actual in (('nearMetres', near), ('farMetres', far)):
        if key in camera and not math.isclose(camera[key], actual, rel_tol=1e-4):
            raise ValueError(f'Native lens {key} differs from the case recipe')
    position = np.asarray(frame['camera']['position'], dtype=float)
    return {'model': 0, 'dofMode': 0, 'clip': [near, far], 'fov': vertical_fov,
            'eye': position.tolist(), 'ctr': (position + depth_axis).tolist(),
            'up': (matrix[1, :3] / focal_scale).tolist()}


def read_vendor_rgb(path, size):
    with path.open('rb') as stream:
        header = stream.read(RGBA32_HEADER.size)
        expected = (*size, 4, 4)
        if len(header) != RGBA32_HEADER.size or RGBA32_HEADER.unpack(header) != expected:
            raise ValueError(f'Unexpected vendor float image header in {path}')
        rgba = np.fromfile(stream, dtype='<f4')
    if rgba.size != size[0] * size[1] * 4 or not np.isfinite(rgba).all():
        raise ValueError(f'Truncated or nonfinite vendor image {path}')
    return rgba.reshape(size[1], size[0], 4)[:, :, :3]


def preview_srgb(path, rgb, exposure):
    from PIL import Image

    display = np.clip(rgb * exposure, 0., 1.)
    srgb = np.where(display <= .0031308, 12.92 * display, 1.055 * display ** (1. / 2.4) - .055)
    Image.fromarray(np.rint(srgb * 255.).astype(np.uint8)).save(path)


def vendor_timing(log, visualization):
    source = log.read_text(encoding='utf-8', errors='replace')
    if not re.search(r'^\s*PIPELINE = 2\s*$', source, re.M) or 'vkCreateRayTracingPipelinesKHR' not in source:
        raise RuntimeError(f'The candidate did not prove that the RTX pipeline was active. See {log}')
    if 'RTX_HAS_PARTICLES = 1' not in source or 'GPU particle AS shared TLAS build' not in source:
        raise RuntimeError(f'The candidate did not prove that scan particles entered the RTX pipeline. See {log}')
    if 'RTX_HAS_MESHES = 1' not in source:
        raise RuntimeError(f'The candidate did not prove that the design mesh entered the RTX pipeline. See {log}')
    if not re.search(rf'^\s*VISUALIZE = {visualization}\s*$', source, re.M):
        raise RuntimeError(f'The candidate did not prove that the requested visualization was active. See {log}')
    timers = []
    for label, block in re.findall(r'^ParameterSequence \d+ "([^"]+)" = \{(.*?)^\}', source, re.M | re.S):
        for stage, mean, minimum, maximum in re.findall(
                r'Timer "(Frame|Raytracing)"; GPU; avg (\d+); min (\d+); max (\d+);', block):
            timers.append({'sequence': label, 'pass': stage, 'meanMs': int(mean) / 1000.,
                           'minMs': int(minimum) / 1000., 'maxMs': int(maximum) / 1000.})
    memory = re.findall(r'Memory (\w+);.*?Device Allocated\s+(\d+);', source)
    return {
        'gpuTimerWindows': timers,
        'peakReportedDeviceAllocationsByCategoryBytes': {
            key: max(int(size) for category, size in memory if category == key)
            for key in sorted({category for category, _ in memory})
        },
    }


def measure_witnesses(rgb, previews, index, radii):
    witnesses = {}
    for label, frames in previews.items():
        for name, native in frames[index].get('witnesses', {}).items():
            row = witnesses.get(name)
            if row is None:
                x, y = native['pixel']
                radius = radii[tuple(native['position'])]
                patch = rgb[y-radius:y+radius+1, x-radius:x+radius+1]
                row = witnesses[name] = {'pixel': native['pixel'], 'position': native['position'],
                                         'linearRgb': patch.mean((0, 1)).tolist(),
                                         'linearLuminance': float((patch @ LUMINANCE).mean()),
                                         'native': {}}
            row['native'][label] = {'pixel': native['pixel'], 'linearLuminance': native['linearLuminance']}
    return witnesses


def measure_run(directory, poses, size, exposure, previews, radii):
    frames = []
    for index, pose in enumerate(poses):
        raw = directory / f'pose-{index}_main.raw'
        rgb = read_vendor_rgb(raw, size)
        png = directory / f'pose-{index}.png'
        preview_srgb(png, rgb, exposure)
        luminance = rgb @ LUMINANCE
        frames.append({'pose': pose['name'], 'raw': raw.name, 'png': png.name,
                       'meanLinearLuminance': float(np.mean(luminance)),
                       'linearLuminanceP95': float(np.quantile(luminance, .95)),
                       'witnesses': measure_witnesses(rgb, previews, index, radii)})
    repeat = directory / f'pose-{len(poses)}_main.raw'
    reference = read_vendor_rgb(directory / frames[0]['raw'], size)
    repeated = read_vendor_rgb(repeat, size)
    delta = np.abs(reference - repeated)
    return frames, {'raw': repeat.name, 'pose': poses[0]['name'], 'linearMeanAbsoluteError': float(delta.mean()),
                    'linearP95AbsoluteError': float(np.quantile(delta, .95))}


def write_replay(directory, project, size, pose_count, frames, repeat_first=True):
    directory.mkdir()
    project_path = directory / 'capture.vkgs'
    write_json(project_path, project)
    (directory / 'replay.cfg').write_text(sequence_config(pose_count, frames, repeat_first), encoding='ascii')
    # Use an absolute project filename so the vendor can resolve its relative assets.
    return ['--size', *map(str, size), '--headless', '1', '--benchmark', '1', '--sequencefile', 'replay.cfg',
            str(project_path)]


def run_vendor(exe, arguments, directory, timeout, visualization=0):
    log = directory / 'vkgs.log'
    start = time.perf_counter()
    with log.open('wb') as stream:
        subprocess.run([str(exe), *arguments], cwd=directory, stdout=stream, stderr=subprocess.STDOUT,
                       timeout=timeout, check=True)
    return {'elapsedSeconds': time.perf_counter() - start, **vendor_timing(log, visualization)}


def measure_coverage(directory, size, frames, radii):
    coverage = []
    for index, frame in enumerate(frames):
        raw = directory / f'pose-{index}_main.raw'
        rgb = read_vendor_rgb(raw, size)
        # Vendor mode 15 shades only valid Gaussian IDs. Mesh and background pixels return black.
        hits = (rgb > .05).any(axis=2)
        witnesses = {}
        for name, witness in frame.get('witnesses', {}).items():
            x, y = witness['pixel']
            radius = radii[tuple(witness['position'])]
            patch = hits[max(y-radius, 0):y+radius+1, max(x-radius, 0):x+radius+1]
            witnesses[name] = float(patch.mean())
        png = directory / f'pose-{index}.png'
        preview_srgb(png, rgb, 1.)
        coverage.append({'pose': frame['pose']['name'], 'raw': raw.name, 'png': png.name,
                         'visiblePixelFraction': float(hits.mean()), 'witnessPixelFractions': witnesses})
    return coverage


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recipe', type=Path, help='Native relighting replay recipe')
    parser.add_argument('--native-receipt', type=Path, required=True)
    parser.add_argument('--vkgs', type=Path, help='Executable from the pinned Windows release')
    parser.add_argument('--proxy-splats', type=Path, help='Override the degree-zero sRGB albedo PLY in the recipe')
    parser.add_argument('--baked-splats', type=Path, help='Override the degree-zero sRGB baked PLY in the recipe')
    parser.add_argument('--mesh', type=Path, action='append', help='Override the proposal mesh with aligned glTF or GLB')
    parser.add_argument('--roughness', type=float, default=.72)
    parser.add_argument('--frames', type=int, default=64, help='Frame count per camera; first half is warmup')
    parser.add_argument('--bounces', type=int, default=2)
    parser.add_argument('--timeout-seconds', type=int, default=300)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--prepare-only', action='store_true', help='Write replay files without launching Vulkan')
    args = parser.parse_args()
    if not (0. <= args.roughness <= 1. and 8 <= args.frames <= 1024 and 1 <= args.bounces <= 8
            and args.timeout_seconds > 0):
        parser.error('Invalid roughness, frame count, bounce count, or timeout')
    recipe = json.loads(args.recipe.read_bytes())
    if recipe.get('format') != 'VulkanSceneRendererRelightingReplay' or recipe.get('version') != 1:
        parser.error('Expected a version 1 VulkanSceneRendererRelightingReplay recipe')
    size = tuple(recipe['camera']['size'])
    if len(size) != 2 or any(type(n) is not int or not 1 <= n <= 8192 for n in size):
        parser.error('Invalid viewport size')
    if not recipe['camera']['poses'] or not recipe['lighting']:
        parser.error('The recipe must contain a camera pose and a light condition')
    assets = recipe['assets']
    native = json.loads(args.native_receipt.read_bytes())
    recipe_digest = sha256(args.recipe)
    if native['caseFingerprint']['sha256'] != recipe_digest:
        parser.error('The supplied native receipt was produced from a different case recipe')
    shared = native['sharedEnvironment']
    hdr = (args.native_receipt.parent / shared['path']).resolve(strict=True)
    if hdr.suffix.lower() != '.hdr':
        parser.error('Both engines require the same Radiance .hdr to compare illumination')
    hdr_digest = sha256(hdr)
    if shared['fingerprint']['sha256'] != hdr_digest:
        parser.error('The shared HDR differs from the native receipt')
    work = args.output.resolve()
    meshes = [mesh.resolve(strict=True) for mesh in args.mesh or [args.recipe.parent / assets['proposalMesh']]]
    variants = {'proxy': (args.proxy_splats or args.recipe.parent / assets['vendorIntrinsicSplats']).resolve(strict=True),
                'baked': (args.baked_splats or args.recipe.parent / assets['vendorBakedSplats']).resolve(strict=True)}
    exe = args.vkgs.resolve(strict=True) if args.vkgs else None
    if not args.prepare_only and (exe is None or sha256(exe) != VKGS_WINDOWS_EXE_SHA256):
        parser.error(f'Provide --vkgs from the pinned Windows release {VKGS_RELEASE}')
    work.mkdir(parents=True, exist_ok=False)
    report = {'complete': False, 'vendorRelease': VKGS_RELEASE, 'executableSha256': VKGS_WINDOWS_EXE_SHA256, 'size': size,
              'scheduledFramesPerPose': args.frames, 'rtxBounces': args.bounces, 'proxyRoughness': args.roughness,
              'plyInstanceRotationDegrees': PROJECT_PLY_ROTATION,
              'deviceTimingScope': 'vendor per-frame GPU timing windows and reported category allocations',
              'previewTransfer': 'recipe exposure multiplier, clip, then sRGB',
              'environmentSha256': hdr_digest, 'meshSha256': [sha256(mesh) for mesh in meshes],
              'captureSha256': {variant: sha256(scan) for variant, scan in variants.items()},
              'nativeReceiptSha256': sha256(args.native_receipt), 'recipeSha256': recipe_digest, 'runs': []}
    radii = {tuple(witness['position']): witness.get('radiusPixels', 2)
             for witness in recipe.get('validation', {}).get('witnesses', ())}
    for index, condition in enumerate(recipe['lighting']):
        previews = native_previews(native, condition['name'], size, recipe['camera']['poses'])
        # A recorded frame supplies uploaded constants instead of duplicating solar calculations.
        frames = next(frames for label, frames in previews.items() if label.startswith('relightable@'))
        light = frames[0]['lighting']
        presets = [measured_camera(frame, recipe['camera']) for frame in frames]
        if index == 0:
            directory = work / 'coverage'
            project = vendor_project(directory / 'capture.vkgs', presets, light, hdr, variants['proxy'], meshes,
                                     False, args.roughness, 8, args.bounces)
            project['renderer'].update(visualize=VKGS_VISUALIZE_SPLAT_ID, rtxMaxBounces=0, temporalSampling=False)
            arguments = write_replay(directory, project, size, len(presets), 8, repeat_first=False)
            report['coverage'] = coverage = {'directory': directory.name, 'minimumVisiblePixelFraction': MIN_CAPTURE_COVERAGE,
                                             'arguments': arguments}
            if not args.prepare_only:
                run_vendor(exe, arguments, directory, args.timeout_seconds, VKGS_VISUALIZE_SPLAT_ID)
                coverage['frames'] = measure_coverage(directory, size, frames, radii)
                coverage['passed'] = all(frame['visiblePixelFraction'] >= MIN_CAPTURE_COVERAGE
                                         for frame in coverage['frames'])
                write_json(work / 'receipt.json', report)
                if not coverage['passed']:
                    raise RuntimeError(f'The candidate missed the Gaussian coverage threshold. See {work / "receipt.json"}')
        for variant, scan in variants.items():
            directory = work / f'{index:02d}-{variant}'
            project = vendor_project(directory / 'capture.vkgs', presets, light, hdr, scan, meshes, variant == 'baked',
                                     args.roughness, args.frames, args.bounces)
            arguments = write_replay(directory, project, size, len(presets), args.frames)
            row = {'variant': variant, 'light': condition['name'], 'directory': directory.name,
                   'lighting': light, 'clipMetres': presets[0]['clip'], 'arguments': arguments}
            if not args.prepare_only:
                row.update(run_vendor(exe, arguments, directory, args.timeout_seconds))
                row['frames'], row['returnToFirstPose'] = measure_run(directory, recipe['camera']['poses'], size,
                                                                     condition['exposure'], previews, radii)
            report['runs'].append(row)
            write_json(work / 'receipt.json', report)
    report['complete'] = not args.prepare_only
    write_json(work / 'receipt.json', report)
    print(work / 'receipt.json')


if __name__ == '__main__':
    main()
