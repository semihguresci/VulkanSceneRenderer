"""Compare a native ETH3D Pipes scan with the DSLR images and laser depth maps."""

import argparse
import json
import os
from pathlib import Path
from shutil import copy2
from tempfile import mkdtemp

import numpy as np
from PIL import Image
import pycolmap

import bim_ifc_federation_windows_runtime_regression as federation
import bim_nerf_windows_runtime_regression as capture
import bim_neural_compositing_windows_runtime_regression as compositing


SIZE = (640, 426)
PANEL_MIN = (-2.36, -1.021, -.44)
PANEL_MAX = (-2.24, -.341, .04)
CROP_MIN = np.array((-5.4, -1.16, -2.0))
CROP_MAX = np.array((2.6, .94, 1.35))
DATASET = 'https://www.eth3d.net/datasets'
LICENSE = 'https://creativecommons.org/licenses/by-nc-sa/4.0/'


def build_probe(build, work):
    original = federation.REQUEST
    case = '          if (action == "neural-capture-visibility") return Command::SetNeuralCaptureVisibility;\n'
    request = federation.replace_once(original, case, case +
        '          if (action == "preview-neural-camera") return Command::PreviewNeuralCamera;\n')
    case = '      } else if (action == "albedo-display") {\n'
    federation.REQUEST = federation.replace_once(request, case, r'''      } else if (action == "isolate-pipes-capture") {
        // Keep the calibrated comparison camera when removing only the draw.
        static decltype(ifcFederation_->siteSplatDraws) savedDraws;
        auto& draws = ifcFederation_->siteSplatDraws;
        if (data.at("muted").get<bool>()) {
          if (!savedDraws.empty() || draws.empty()) throw std::runtime_error("Expected a visible Pipes capture.");
          savedDraws = std::move(draws);
          draws.clear();
        } else {
          if (savedDraws.empty()) throw std::runtime_error("Expected an isolated Pipes capture.");
          draws = std::move(savedDraws);
          savedDraws.clear();
        }
''' + case)
    try:
        return compositing.build_probe(build, work)
    finally:
        federation.REQUEST = original


def stage_case(folder, work):
    case = json.loads((folder / 'case.json').read_text(encoding='utf-8'))
    if case['name'] != 'ETH3D Pipes':
        raise ValueError('Expected the prepared ETH3D Pipes comparison fixture')
    manifest = json.loads((folder / case['assets']['bakedCapture']).read_text(encoding='utf-8'))
    payload = folder / manifest['source']['path']
    if federation.fingerprint(payload) != manifest['source']['fingerprint']:
        raise ValueError('The baked scan differs from the prepared capture')
    copy2(payload, work / payload.name)
    proposal, = case['assets']['proposal']
    copy2(folder / proposal, work / proposal)
    manifest['cameras'] = [dict(ref['sourceCamera'], id=ref['pose'], image=None, distortion=None)
                           for ref in case['references']]
    manifest_path = work / 'pipes.site.json'
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    return case, manifest, manifest_path, work / proposal


def read_camera(calibration):
    lines = calibration.read_text(encoding='utf-8').splitlines()
    row, = [line.split() for line in lines if line and not line.startswith('#')]
    camera_id, model, width, height, *params = row
    return pycolmap.Camera(camera_id=int(camera_id), model=model, width=int(width),
                          height=int(height), params=list(map(float, params)))


def read_pose(calibration, name):
    lines = calibration.read_text(encoding='utf-8').splitlines()
    row, = [line.split() for line in lines if line.endswith('/' + name)]
    return np.array(row[1:8], dtype=float)


def camera_rays(camera):
    width, height = SIZE
    x, y = np.meshgrid(np.arange(width) + .5, np.arange(height) + .5)
    nx = (x * camera['width'] / width - camera['cx']) / camera['fx']
    ny = (y * camera['height'] / height - camera['cy']) / camera['fy']
    return np.stack((nx, ny, np.ones_like(nx)), axis=-1)


def linear_to_srgb(value):
    value = np.clip(value, 0, 1)
    return np.where(value <= .0031308, value * 12.92, 1.055 * value ** (1 / 2.4) - .055)


def srgb_to_linear(value):
    return np.where(value <= .04045, value / 12.92, ((value + .055) / 1.055) ** 2.4)


def write_rgb(path, srgb):
    Image.fromarray(np.round(np.clip(srgb, 0, 1) * 255).astype(np.uint8)).save(path)


def official_depth(path, distorted, rays):
    import cv2

    raw = np.memmap(path, dtype='<f4', mode='r', shape=(distorted.height, distorted.width))
    if raw.nbytes != path.stat().st_size:
        raise ValueError(f'Unexpected ETH3D depth raster size: {path}')
    # COLMAP pixel centers start at (0.5, 0.5). cv2 uses zero-based centers.
    pixels = distorted.img_from_cam(rays.reshape(-1, 3)).reshape(*rays.shape[:2], 2)
    map_x, map_y = np.moveaxis((pixels - .5).astype(np.float32), -1, 0)
    return cv2.remap(raw, map_x, map_y, cv2.INTER_NEAREST,
                     borderMode=cv2.BORDER_CONSTANT, borderValue=float('inf'))


def panel_entry(eye, rays):
    with np.errstate(divide='ignore'):
        a = (PANEL_MIN - eye) / rays
        b = (PANEL_MAX - eye) / rays
    enter = np.max(np.minimum(a, b), axis=-1)
    exit = np.min(np.maximum(a, b), axis=-1)
    return np.where((enter > 0) & (enter <= exit), enter, np.inf)


def measure(camera, depth, rays, photo, scans):
    import cv2

    linear, backdrop, combined, panel_only = scans
    pose = np.asarray(camera['sourceFromCamera']).reshape(4, 4).T
    project_rays = rays @ pose[:3, :3].T
    valid_depth = np.isfinite(depth) & (depth > 0)
    world = pose[:3, 3] + project_rays * np.where(valid_depth, depth, 0)[..., None]
    inside = np.all((world > CROP_MIN + .08) & (world < CROP_MAX - .08), axis=-1)
    support = valid_depth & inside
    if np.count_nonzero(support) < 1000:
        raise ValueError('Too little measured depth inside the corridor crop')
    scan_visible = np.max(np.abs(linear - backdrop), axis=-1) > .03
    common = support & scan_visible
    if np.count_nonzero(common) < 1000:
        raise ValueError('Too little scan and laser coverage for a photo comparison')
    native = linear_to_srgb(linear)
    delta = native[common] - photo[common]
    linear_delta = linear[common] - srgb_to_linear(photo[common])

    panel = panel_entry(pose[:3, 3], project_rays)
    interior = cv2.erode(np.isfinite(panel).astype(np.uint8), np.ones((5, 5), np.uint8)) > 0
    # Use rays with a confident laser return behind the authored surface and
    # visible scan coverage before adding the proposal. Exclude thin edges.
    panel_visible = np.max(np.abs(panel_only - backdrop), axis=-1) > .03
    behind = common & interior & panel_visible & (depth > panel + .10)
    combined_delta = np.max(np.abs(combined - panel_only), axis=-1)
    hidden = combined_delta <= .03
    if np.count_nonzero(behind) < 50:
        raise ValueError('Too few covered rays have a measured surface behind the proposal')
    return {'measuredPixelsInCrop': int(support.sum()), 'commonPhotoPixels': int(common.sum()),
            'scanVisibilityMissFraction': float(np.mean(~scan_visible[support])),
            'srgbPsnr': float(-10 * np.log10(np.mean(delta ** 2))),
            'linearRgbRmse': float(np.sqrt(np.mean(linear_delta ** 2))),
            'laserRaysBehindPanel': int(behind.sum()),
            'occlusionMissFraction': float(np.mean(~hidden[behind])),
            'occlusionLinearMaxChannelDeltaP95': float(np.percentile(combined_delta[behind], 95))}, native


def profile(editor):
    state = editor.command('snapshot')
    return state['hybridViewProjection'], state['build']


def verify_projection(camera, rays, projection):
    width, height = SIZE
    rows = np.array([3, height // 2, height - 4])
    columns = np.array([4, width // 2, width - 5])
    pose = np.asarray(camera['sourceFromCamera']).reshape(4, 4).T
    world = pose[:3, 3] + rays[rows, columns] @ pose[:3, :3].T
    clip = np.column_stack((world, np.ones(3))) @ np.asarray(projection).reshape(4, 4)
    camera_pixels = (clip[:, :2] / clip[:, 3:4] * [.5, -.5] + .5) * SIZE
    np.testing.assert_allclose(camera_pixels, np.column_stack((columns, rows)) + .5, atol=.02)


def replay(args, work):
    case, manifest, path, proposal = stage_case(args.case, work)
    distorted = read_camera(args.reference / 'dslr_calibration_jpg/cameras.txt')
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(args.build_dir, work)
    environment, flags = capture.settings(work, SIZE, 'deferred-raster')
    rows = []
    with federation.running_editor(probe, work / 'editor', (environment, flags), args.revision) as editor:
        state = federation.wait_operation(editor, 'add', name='IFC proposal', path=str(proposal))
        source = federation.source(state, 'IFC proposal')['key']
        federation.wait_operation(editor, 'set-site-frame', **case['siteFrame'])
        federation.wait_operation(editor, 'register-neural-capture', path=str(path))
        for camera, reference in zip(manifest['cameras'], case['references'], strict=True):
            name, image = camera['id'], reference['sourceImageName']
            rgb_path = args.undistorted / 'images/dslr_images_undistorted' / image
            if federation.fingerprint(rgb_path)['sha256'] != reference['originalPhotoSha256']:
                raise ValueError(f'Unexpected reference image: {rgb_path}')
            raw_pose = read_pose(args.reference / 'dslr_calibration_jpg/images.txt', image)
            undistorted_pose = read_pose(args.undistorted / 'dslr_calibration_undistorted/images.txt', image)
            np.testing.assert_array_equal(raw_pose, undistorted_pose)
            with Image.open(rgb_path) as opened:
                if opened.size != (camera['width'], camera['height']):
                    raise ValueError(f'Image size differs from the saved intrinsics: {rgb_path}')
                photo = np.asarray(opened.convert('RGB').resize(SIZE, Image.Resampling.LANCZOS)) / 255
            rays = camera_rays(camera)
            depth_path = args.reference / 'ground_truth_depth/dslr_images' / image
            depth = official_depth(depth_path, distorted, rays)

            federation.wait_operation(editor, 'visibility', sourceKey=source, visible=False)
            capture.preview_camera(editor, manifest['key'], name)
            editor.command('hybrid-display', mode='lit')
            projection, build = profile(editor)
            verify_projection(camera, rays, projection)

            def export(label):
                np.testing.assert_allclose(profile(editor)[0], projection, atol=1e-6)
                return capture.screenshot(editor, work / f'{name}-{label}.exr', SIZE)

            def export_without_capture(label):
                editor.command('isolate-pipes-capture', muted=True)
                try:
                    return export(label)
                finally:
                    editor.command('isolate-pipes-capture', muted=False)

            linear = export('scan-only')
            backdrop = export_without_capture('background')

            federation.wait_operation(editor, 'visibility', sourceKey=source, visible=True)
            combined = export('scan-and-panel')
            panel_only = export_without_capture('panel-only')
            measurements, native = measure(camera, depth, rays, photo, (linear, backdrop, combined, panel_only))
            if measurements['occlusionMissFraction'] > .01:
                raise ValueError(f'The IFC panel failed to occlude the scan at {name}: {measurements}')
            comparison = work / f'{name}-scan-and-reference.png'
            write_rgb(comparison, np.concatenate((native, photo), axis=1))
            occlusion = work / f'{name}-bim-occlusion.png'
            write_rgb(occlusion, np.concatenate((linear_to_srgb(combined), linear_to_srgb(panel_only)), axis=1))
            rows.append({'camera': camera, 'projection': projection, 'sourcePhoto': image,
                         'photoFingerprint': federation.fingerprint(rgb_path),
                         'depthFingerprint': federation.fingerprint(depth_path),
                         'comparison': comparison.name, 'occlusion': occlusion.name,
                         'linearExports': [f'{name}-{label}.exr' for label in
                                           ('scan-only', 'background', 'scan-and-panel', 'panel-only')],
                         **measurements})
    validation_log = (work / 'editor' / 'editor.log').read_text(encoding='utf-8', errors='replace')
    if 'Validation Error' in validation_log or 'VUID-' in validation_log:
        raise ValueError('Vulkan validation reported errors. See editor/editor.log.')
    report = {'dataset': DATASET, 'license': LICENSE, 'cameraModel': distorted.model.name,
              'build': build, 'size': SIZE, 'captureFingerprint': manifest['source']['fingerprint'],
              'photoScope': 'Held-out Nikon DSLR photographs. Baked colors came from the laser mesh.',
              'depthScope': 'Published ETH3D laser depth, remapped to undistorted DSLR rays. '
                            'Same scan family as the reconstruction. No pose or exposure fit.',
              'visibilityScope': 'Color change above 0.03 in any linear RGB channel with the scan draw toggled.',
              'occlusionScope': 'Visible scan with measured depth at least 0.10 m behind the panel and '
                                'inside the panel boundary. A color change above 0.03 vs panel-only is a miss.',
              'comparisonOrder': ['native scan', 'reference photograph'],
              'occlusionImageOrder': ['scan and panel', 'panel only'], 'views': rows}
    (work / 'pipes-accuracy.json').write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print(json.dumps([{key: row[key] for key in ('sourcePhoto', 'srgbPsnr', 'linearRgbRmse',
                                                 'scanVisibilityMissFraction', 'occlusionMissFraction')}
                      for row in rows], indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--case', type=Path, required=True, help='Directory with the prepared Pipes case.json')
    parser.add_argument('--undistorted', type=Path, required=True, help='Extracted Pipes undistorted archive')
    parser.add_argument('--reference', type=Path, required=True, help='Pipes folder with JPG calibration and depth')
    parser.add_argument('--revision', default='')
    parser.add_argument('--probe-exe', type=Path, help='Use an already built instance of this replay probe')
    args = parser.parse_args()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='pipes-accuracy-', dir=args.output_dir.resolve()))
    os.environ.setdefault('OPENCV_IO_ENABLE_OPENEXR', '1')
    print(f'Evidence directory: {work}', flush=True)
    replay(args, work)


if __name__ == '__main__':
    main()
