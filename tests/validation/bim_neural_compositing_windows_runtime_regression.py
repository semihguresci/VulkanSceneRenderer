"""Replay metric IFC, glTF glass, and native capture compositing on Windows Vulkan.

Run with a Ninja Release build in a Visual Studio developer shell. Each raster
path exports linear EXRs, viewport PNGs, and analytic per-pixel reference masks
with metric depths in NPZ files. The references use radial distance in metres,
with infinity for pixels that miss a layer.
"""

import argparse
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp

import numpy as np
from PIL import Image

import bim_ifc_federation_windows_runtime_regression as federation
import bim_nerf_windows_runtime_regression as nerf
from display_capture_test_support import Asset
from gaussian_splats_runtime_regression import Splat, decode_srgb, glb, write_ply


SIZE = (480, 360)
FOCAL_LENGTH = 420.
FOV = math.degrees(2 * math.atan(SIZE[1] / (2 * FOCAL_LENGTH)))
EYES = ((-.35, 1.30, 6.), (0., 1.30, 6.), (.35, 1.30, 6.))
TECHNIQUES = ('forward-raster', 'deferred-raster')
CASES = ('doorway', 'outdoor')
GLASS_COLOR = (.055, .38, .92)
GLASS_ALPHA = .48
FIELD_COLOR = np.array([.92, .13, .045])
FIELD_SIGMA = .75
FIELD_NEAR, FIELD_FAR = 1.55, -1.32
FIELD_BOUNDS = (-2.45, .05, .56, 2.55)
ROOM_WALL_Z = .11
FOLIAGE = (
    Splat((-.66, 1.32, 1.28), (.14, .20, .04), (.07, .88, .18), opacity=.81, angle=.48),
    Splat((.43, 1.32, -.66), (.16, .21, .03), (.64, .83, .07), opacity=.84, angle=-.49),
    Splat((-1.43, 1.3, -.36), (.13, .22, .04), (.91, .21, .09), opacity=.90),
    Splat((.94, 1.42, -.74), (.15, .20, .05), (.89, .23, .10), opacity=.86),
)


@dataclass(frozen=True)
class Rectangle:
    name: str
    bounds: tuple[float, float, float, float]
    z: float
    color: tuple[float, float, float]
    label: int


@dataclass(frozen=True)
class Fixture:
    case: str
    design: Path
    ifc: Path
    manifest: Path
    key: str
    glass: Rectangle
    wall: Rectangle
    details: tuple[Rectangle, ...]
    exclusion: dict
    splats: tuple[Splat, ...] = ()


def build_probe(build, work):
    guard = federation.replace_once
    request, observation = federation.REQUEST, federation.OBSERVATION
    case = '      } else if (action == "resize-window") {\n'
    federation.REQUEST = guard(request, case, r'''      } else if (action == "glass-visibility") {
        const auto visible = data.at("visible").get<bool>();
        bool found = false;
        for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
          const auto* node = sceneGraph_.getNode(index);
          if (node && node->sourceNodeIndex >= 0 && node->name == "Proposal glazing") {
            sceneGraph_.setVisible(index, visible);
            publishSceneEdit();
            found = true;
            break;
          }
        }
        if (!found) throw std::runtime_error("The replay glTF glazing node is missing.");
      } else if (action == "hybrid-section") {
        auto clip = gui.sectionPlaneState();
        clip.enabled = data.at("enabled").get<bool>();
        clip.normal = {0, 0, 1};
        clip.offset = 0;
        clip.visualPlaneVisible = false;
        gui.setSectionPlaneState(clip);
      } else if (action == "clear-hybrid-pick") {
        clearSelectedMeshNode();
      } else if (action == "hybrid-display") {
        const auto mode = data.at("mode").get<std::string>();
        gui.setGBufferViewMode(mode == "capture-occlusion" ? ui::GBufferViewMode::CaptureOcclusion
            : mode == "capture-coverage" ? ui::GBufferViewMode::CaptureCoverage
            : mode == "capture-overlap" ? ui::GBufferViewMode::CaptureOverlap : ui::GBufferViewMode::Lit);
      } else if (action == "hybrid-measure") {
        for (const auto& pixel : data.at("pixels")) {
          const auto coords = pixel.get<std::array<double, 2>>();
          updateMeasurementAtCursor(coords[0], coords[1], true);
        }
        if (!gui.finishMeasurement()) throw std::runtime_error("The replay measurement could not be finished.");
''' + case)
    case = '          if (action == "neural-capture-visibility") return Command::SetNeuralCaptureVisibility;\n'
    federation.REQUEST = guard(federation.REQUEST, case, case + r'''          if (action == "hybrid-exclusions") return Command::SetNeuralCaptureExclusionRegions;
''')
    case = '        if (request->command == Command::SetSiteFrame) {\n'
    federation.REQUEST = guard(federation.REQUEST, case, r'''        if (request->command == Command::SetNeuralCaptureExclusionRegions) {
          for (const auto& region : data.at("regions"))
            request->neuralCaptureExclusionRegions.push_back(util::SiteNeuralCaptureExclusionRegion{
                .boundsMinMetres = region.at("boundsMinMetres").get<util::SitePoint>(),
                .boundsMaxMetres = region.at("boundsMaxMetres").get<util::SitePoint>()});
        }
''' + case)
    for axis in ('x', 'y'):
        extent_field = 'width' if axis == 'x' else 'height'
        case = f'        const double {axis} = extent.{extent_field} * 0.5;\n'
        federation.REQUEST = guard(federation.REQUEST, case,
                                   f'        const double {axis} = data.value("{axis}", extent.{extent_field} * 0.5);\n')
    case = '    appendNeuralCaptureTelemetry(response);\n'
    federation.OBSERVATION = guard(observation, case, case + r'''    const auto* viewProjection = glm::value_ptr(buffers_.cameraData.unjitteredViewProj);
    response["hybridViewProjection"] = std::vector(viewProjection, viewProjection + 16);
    if (action == "hybrid-measure") {
      const auto records = gui.measurementAnnotations();
      if (!records.empty()) {
        const auto& measurement = records.back();
        response["hybridMeasurement"] = {{"value", measurement.canonicalValue}, {"anchors", Json::array()}};
        for (const auto& anchor : measurement.anchors) {
          response["hybridMeasurement"]["anchors"].push_back({
              {"position", anchor.worldPosition}, {"fromGeometry", anchor.fromGeometry}});
        }
        gui.restoreMeasurementAnnotations({});
      }
    }
''')
    try:
        return federation.build_probe(build, work)
    finally:
        federation.REQUEST, federation.OBSERVATION = request, observation


def write_design(path, glass, details):
    asset = Asset()
    model = asset.model
    model['nodes'] = []
    model['extensionsUsed'] = ['KHR_materials_unlit']
    for index, panel in enumerate((glass, *details)):
        left, bottom, right, top = panel.bounds
        z = panel.z
        positions = [(left, bottom, z), (right, bottom, z), (right, top, z), (left, top, z)]
        model['nodes'].append(dict(name=panel.name, mesh=index))
        model['meshes'].append(dict(primitives=[dict(
            attributes=dict(POSITION=asset.accessor('VEC3', positions),
                            NORMAL=asset.accessor('VEC3', [(0, 0, 1)] * 4)),
            indices=asset.accessor('SCALAR', [0, 1, 2, 0, 2, 3], 5123, indices=True), material=index)]))
        alpha = GLASS_ALPHA if panel.label == 1 else 1.
        model['materials'].append(dict(name=panel.name, doubleSided=True,
            pbrMetallicRoughness=dict(baseColorFactor=[*panel.color, alpha], roughnessFactor=.3, metallicFactor=0),
            alphaMode='BLEND' if alpha < 1 else 'OPAQUE', extensions={'KHR_materials_unlit': {}}))
    model['scenes'][0]['nodes'] = list(range(len(model['nodes'])))
    glb(asset, path)


def stage_fixture(work, case):
    work.mkdir(parents=True)
    indoor = case == 'doorway'
    key = f'{case}-capture'
    ifc = work / f'{case}.ifc'
    design = work / f'{case}-proposal.glb'
    manifest = work / f'{case}-registration.json'
    wall_width = 1.20 if indoor else .16
    wall_south_mm = 0 if indoor else 430
    wall_z = ROOM_WALL_Z + wall_south_mm / 1000
    wall = Rectangle('IFC masonry' if indoor else 'IFC steel post',
                     (-1.43 - wall_width / 2, 0, -1.43 + wall_width / 2, 2.5), wall_z, (0, 0, 0), 2)
    glass = Rectangle('Proposal glazing', (-.79 if indoor else -1.64, .16 if indoor else .48, 1.56, 2.40),
                      .31, GLASS_COLOR, 1)
    details = (
        Rectangle('Thin mullion', (.919, .08, .961, 2.48), .49, (.15, .16, .18), 3),
        Rectangle('Header', (-2.25, 2.40, 2.24, 2.57), .47, (.23, .25, .27), 3),
        Rectangle('Sill', (-.80 if indoor else -1.64, .11 if indoor else .39, 1.56, .16 if indoor else .48),
                  .46, (.26, .28, .30), 3),
    )
    if indoor:
        details += (
            Rectangle('Right doorway jamb', (1.55, .08, 2.02, 2.45), .48, (.25, .22, .18), 3),
            Rectangle('Room back wall', (-4., -1., 4., 4.), -2.05, (.16, .14, .12), 3),
        )
    write_design(design, glass, details)
    federation.write_revised_ifc(ifc, federation.FIXTURES / 'federation-architecture-millimetres.ifc', 'EPSG:5783')
    content = ifc.read_text(encoding='ascii')
    content = federation.replace_once(content, '#20=IFCCARTESIANPOINT((0.,0.,0.));',
                                      f'#20=IFCCARTESIANPOINT((-1430.,{-wall_south_mm:.1f},0.));')
    content = federation.replace_once(content, '4000.,250.', f'{wall_width * 1000:g}.,220.')
    content = federation.replace_once(content, 'Architecture wall with colliding GUID', wall.name)
    ifc.write_text(content, encoding='ascii', newline='\n')
    splats = ()
    if indoor:
        asset = work / 'captured-interior.vsrnerf'
        field = np.zeros((44, 24, 34, 4), dtype='<f4')  # z, y, x, (density, red, green, blue)
        field[..., 0] = FIELD_SIGMA
        field[..., 1:] = FIELD_COLOR
        nerf.write_nerf_grid(asset, field, (FIELD_BOUNDS[0], FIELD_BOUNDS[1], FIELD_FAR),
                             (FIELD_BOUNDS[2], FIELD_BOUNDS[3], FIELD_NEAR))
        exclusion = {'boundsMinMetres': [-.28, 1.01, glass.z], 'boundsMaxMetres': [.29, 1.59, 1.65]}
    else:
        asset = work / 'captured-planting.ply'
        seedlings = [Splat((x, .70 + .13 * math.sin(index), 1.16 + .10 * math.cos(index)),
                           (.035, .09, .018), (.12, .68, .10), opacity=.72, angle=.52 * math.sin(index))
                     for index, x in enumerate(np.linspace(-1.3, -.31, 16))]
        splats = (*FOLIAGE, *seedlings)
        write_ply(asset, splats, degree1=False)
        exclusion = {'boundsMinMetres': [-.91, 1.09, 1.08], 'boundsMaxMetres': [-.36, 1.58, 1.48]}
    # Axis-aligned source grid and project axes are both east, up, and south.
    # The registration places the source origin at the IFC survey origin.
    manifest.write_text(json.dumps({
        'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': key, 'name': key,
        'representation': 'nerf' if indoor else 'gaussianSplats', 'sourceAxes': 'yUp', 'sourceUnits': 'metres',
        'sourceOrigin': [0, 0, 0], 'source': {'path': asset.name, 'fingerprint': federation.fingerprint(asset)},
        'horizontalReference': 'EPSG:25832', 'verticalReference': 'EPSG:5783', 'axisOrder': 'eastingNorthingHeight',
        'metresPerSurveyUnit': 1, 'surveyTransform': {
            'origin': nerf.SITE_FRAME['originMetres'], 'surveyFromRebasedSource': nerf.IDENTITY},
        'controls': [], 'dependencies': [], 'cameras': [], 'provenance': {
            'captureId': key, 'method': 'Analytic compositing reference', 'producer': 'Container validation',
            'capturedAt': '', 'notes': 'Deterministic authored metres and native capture coordinates'},
    }, indent=2) + '\n', encoding='utf-8')
    return Fixture(case, design, ifc, manifest, key, glass, wall, details, exclusion, splats)


def focal_length(size):
    return FOCAL_LENGTH * size[1] / SIZE[1]


def project(point, eye, size=SIZE):
    relative = np.asarray(point) - eye
    return np.asarray(size) * .5 + focal_length(size) * relative[:2] * [1, -1] / -relative[2]


def check_projection(state, eye, size):
    view_projection = np.array(state['hybridViewProjection']).reshape((4, 4)).T
    assert tuple(state['framebufferSize']) == size, state['framebufferSize']
    for point in ((0, 1.3, 0), (1.3, 1.9, .32), (-1.43, .95, ROOM_WALL_Z)):
        clip = view_projection @ [*point, 1.]
        native = (clip[:2] / clip[3] * [1, -1] + 1.) * np.asarray(size) * .5
        np.testing.assert_allclose(native, project(point, eye, size), atol=.2, rtol=0)


def rectangle_hits(panel, eye, horizontal, vertical):
    left, bottom, right, top = panel.bounds
    distance = eye[2] - panel.z
    x = eye[0] + distance * horizontal
    y = eye[1] + distance * vertical
    return (left <= x) & (x <= right) & (bottom <= y) & (y <= top)


def foliage_alpha(splat, pixels, eye, size):
    center = project(splat.position, eye, size)
    theta = splat.angle
    rotation = np.array([[math.cos(theta), -math.sin(theta), 0.],
                         [math.sin(theta), math.cos(theta), 0.], [0., 0., 1.]])
    x, y, z = np.asarray(splat.position) - eye
    depth = -z
    projection_jacobian = focal_length(size) * np.array(
        [[1 / depth, 0, x / depth**2], [0, -1 / depth, -y / depth**2]])
    jacobian = projection_jacobian @ rotation @ np.diag(splat.scale)
    delta = pixels - center
    radius2 = np.einsum('...i,ij,...j->...', delta, np.linalg.inv(jacobian @ jacobian.T), delta)
    return np.where(radius2 <= 9., splat.opacity * np.exp(-.5 * radius2), 0.)


def write_references(path, fixture, eye, size):
    width, height = size
    focal = focal_length(size)
    y, x = np.indices((height, width))
    x, y = x + .5, y + .5
    horizontal, vertical = (x - width / 2) / focal, (height / 2 - y) / focal
    ray_length = np.sqrt(1 + horizontal**2 + vertical**2)
    authored = np.zeros((height, width), dtype=np.uint8)
    design_depth = np.full((height, width), np.inf)
    opaque_depth = design_depth.copy()
    for panel in (fixture.glass, fixture.wall, *fixture.details):
        hits = rectangle_hits(panel, eye, horizontal, vertical)
        depth = (eye[2] - panel.z) * ray_length
        if panel.label != 1:
            opaque_depth = np.where(hits, np.minimum(opaque_depth, depth), opaque_depth)
        nearest = hits & (depth < design_depth)
        authored[nearest], design_depth[nearest] = panel.label, depth[nearest]

    capture_depth = np.full_like(design_depth, np.inf)
    capture_exit = np.full_like(design_depth, np.inf)
    if fixture.case == 'doorway':
        # Intersect the actual trained grid bounds, including rays entering through a side.
        lo = (*FIELD_BOUNDS[:2], FIELD_FAR)
        hi = (*FIELD_BOUNDS[2:], FIELD_NEAR)
        with np.errstate(divide='ignore', invalid='ignore'):
            slab0 = [(lo[axis] - eye[axis]) / ray for axis, ray in enumerate((horizontal, vertical, -1.))]
            slab1 = [(hi[axis] - eye[axis]) / ray for axis, ray in enumerate((horizontal, vertical, -1.))]
        front = np.maximum(0., np.maximum(np.maximum(np.minimum(slab0[0], slab1[0]),
                                                     np.minimum(slab0[1], slab1[1])), np.minimum(slab0[2], slab1[2])))
        back = np.minimum(np.minimum(np.maximum(slab0[0], slab1[0]), np.maximum(slab0[1], slab1[1])),
                          np.maximum(slab0[2], slab1[2]))
        np.copyto(capture_depth, front * ray_length, where=front < back)
        np.copyto(capture_exit, back * ray_length, where=front < back)
    else:
        pixels = np.stack((x, y), axis=-1)
        for splat in fixture.splats:
            alpha = foliage_alpha(splat, pixels, eye, size)
            footprint = alpha >= .05
            depth = (eye[2] - splat.position[2]) * ray_length
            capture_depth[footprint] = np.minimum(capture_depth[footprint], depth[footprint])
            capture_exit[footprint] = np.where(np.isfinite(capture_exit[footprint]),
                                               np.maximum(capture_exit[footprint], depth[footprint]), depth[footprint])
    # Reference mask legend: hole/no supported capture, in front of nearest
    # authored surface, behind transparent glazing, behind opaque geometry.
    participation = np.zeros_like(authored)
    supported = np.isfinite(capture_depth)
    participation[supported & (capture_depth < design_depth)] = 1
    participation[supported & (capture_depth >= design_depth) & (capture_depth < opaque_depth)] = 2
    participation[supported & (capture_depth >= opaque_depth)] = 3
    capture_back_support = supported & (authored == 1) & (capture_exit > design_depth) & (capture_depth < opaque_depth)
    np.savez_compressed(path.with_suffix('.npz'), authoredLabel=authored, captureParticipation=participation,
                        designDepthMetres=design_depth.astype('f4'), opaqueDepthMetres=opaque_depth.astype('f4'),
                        captureNearMetres=capture_depth.astype('f4'), captureFarMetres=capture_exit.astype('f4'),
                        captureSupportBehindGlass=capture_back_support)
    Image.fromarray(np.uint8([[24, 26, 34], [86, 165, 255], [238, 199, 145], [204, 207, 214]])[authored]).save(
        path.with_name(path.name + '-authored.png'))
    Image.fromarray(np.uint8([[24, 26, 34], [83, 201, 111], [86, 165, 255], [224, 99, 112]])[participation]).save(
        path.with_name(path.name + '-capture.png'))
    return authored, participation


def patch(frame, point, eye, radius=1):
    size = frame.shape[1], frame.shape[0]
    x, y = project(point, eye, size).astype(int)
    assert radius <= x < size[0] - radius and radius <= y < size[1] - radius, (point, eye, size)
    return frame[y - radius:y + radius + 1, x - radius:x + radius + 1]


def sample(frame, point, eye, radius=1):
    return patch(frame, point, eye, radius).mean(axis=(0, 1))


def sample_pixels(point, eye):
    x, y = project(point, eye).astype(int)
    xx, yy = np.meshgrid(np.arange(x - 1, x + 2) + .5, np.arange(y - 1, y + 2) + .5)
    return np.stack((xx, yy), axis=-1)


def check_color(actual, expected, tolerance, observation):
    error = float(np.max(np.abs(actual - expected)))
    assert error <= tolerance, f'{observation}: observed {actual}, expected {expected}, max channel error {error:.4f}'
    return error


def volume(rgb, transmittance):
    return rgb * transmittance + FIELD_COLOR * (1 - transmittance)


def transmittance(point, eye, entry, exit_):
    delta = (sample_pixels(point, eye) - np.asarray(SIZE) / 2) / FOCAL_LENGTH
    lengths = (entry - exit_) * np.sqrt(1 + (delta**2).sum(axis=-1))
    return np.exp(-FIELD_SIGMA * lengths)[..., None]


def doorway_checks(fixture, images, eye, reference):
    metrics = {}
    point = (0., eye[1], fixture.glass.z)
    base, glass, field, mixed = [patch(images[name], point, eye) for name in ('base', 'glass', 'field', 'mixed')]
    front = transmittance(point, eye, FIELD_NEAR, fixture.glass.z)
    back = transmittance(point, eye, fixture.glass.z, FIELD_FAR)
    assert patch(reference[0], point, eye).min() == 1
    assert patch(reference[1], point, eye).min() == 1
    metrics['uninterruptedFieldError'] = check_color(field, volume(base, front * back), .033, 'uninterrupted NeRF')
    expected = volume(glass + (1 - GLASS_ALPHA) * (volume(base, back) - base), front)
    metrics['doorwaySplitError'] = check_color(mixed, expected, .047, 'NeRF split at proposal glass')
    # A compositor that collapses the entire field before the pane or after
    # it can look plausible while getting a material contribution wrong.
    all_front = volume(glass, front * back)
    all_behind = glass + (1 - GLASS_ALPHA) * (volume(base, front * back) - base)
    metrics['wholeFieldBeforePaneError'] = float(np.max(np.abs(mixed - all_front)))
    metrics['wholeFieldBehindPaneError'] = float(np.max(np.abs(mixed - all_behind)))
    assert min(metrics['wholeFieldBeforePaneError'], metrics['wholeFieldBehindPaneError']) > .055, metrics

    point = (-1.43, eye[1], fixture.wall.z)
    base, mixed = [patch(images[name], point, eye) for name in ('base', 'mixed')]
    expected = volume(base, transmittance(point, eye, FIELD_NEAR, fixture.wall.z))
    metrics['ifcWallOcclusionError'] = check_color(mixed, expected, .034, 'opaque IFC wall depth')

    hole = (1.22, eye[1], fixture.glass.z)
    assert patch(reference[1], hole, eye).max() == 0, 'The hole witness no longer falls outside the trained grid.'
    metrics['holeError'] = check_color(sample(images['mixed'], hole, eye), sample(images['glass'], hole, eye),
                                       .012, 'scan hole with a visible proposal surface')
    return metrics


def outdoor_checks(fixture, images, eye, reference):
    metrics = {}
    for label, splat, participation in (('foregroundLeaf', FOLIAGE[0], 1), ('rearLeaf', FOLIAGE[1], 2)):
        point = splat.position
        assert np.all(patch(reference[1], point, eye) == participation), (label, eye)
        base, glass, field, mixed = [patch(images[name], point, eye) for name in ('base', 'glass', 'field', 'mixed')]
        alpha = foliage_alpha(splat, sample_pixels(point, eye), eye, SIZE)[..., None]
        assert np.max(np.abs(field - base)) > .21, (label, eye, field, base)
        in_front = field + (1 - alpha) * (glass - base)
        behind = glass + (1 - GLASS_ALPHA) * (field - base)
        expected, wrong = (in_front, behind) if participation == 1 else (behind, in_front)
        metrics[label + 'OrderError'] = check_color(mixed, expected, .042, label)
        metrics[label + 'ReversedError'] = float(np.max(np.abs(mixed - wrong)))
        assert metrics[label + 'ReversedError'] > .095, metrics

    for label, point, authored in (('ifcPost', (-1.43, 1.30, fixture.wall.z), 2),
                                   ('thinMullion', (.94, 1.42, .49), 3)):
        assert int(patch(reference[0], point, eye, 0).item()) == authored, (label, eye)
        assert int(patch(reference[1], point, eye, 0).item()) == 3, (label, eye)
        metrics[label + 'OcclusionError'] = check_color(sample(images['mixed'], point, eye, 0),
            sample(images['glass'], point, eye, 0), .025, label + ' rejects rear foliage')
    return metrics


def diagnostic_image(editor, mode, png, name=None):
    editor.command('hybrid-display', mode=mode)
    with Image.open(png(name or mode)) as image:
        decoded = decode_srgb(np.asarray(image.convert('RGB')) / 255.)
    editor.command('hybrid-display', mode='lit')
    return decoded


def diagnostic_checks(editor, fixture, eye, png):
    images = {}
    for mode in ('capture-coverage', 'capture-overlap'):
        images[mode] = diagnostic_image(editor, mode, png)

    def check(point, authored, captured, label):
        authored = np.broadcast_to(authored, (3, 3))
        captured = np.broadcast_to(captured, (3, 3))
        coverage = np.repeat(captured[..., None], 3, axis=2)
        overlap = np.stack((authored, captured, captured), axis=2)
        return max(check_color(patch(images['capture-coverage'], point, eye), coverage, .048, label + ' coverage'),
                   check_color(patch(images['capture-overlap'], point, eye), overlap, .048, label + ' overlap'))

    if fixture.case == 'doorway':
        point = (0., eye[1], fixture.glass.z)
        front = transmittance(point, eye, FIELD_NEAR, fixture.glass.z)[..., 0]
        back = transmittance(point, eye, fixture.glass.z, FIELD_FAR)[..., 0]
        return {
            'volumeAndGlazing': check(point, front * GLASS_ALPHA, 1 - front + front * (1 - GLASS_ALPHA) * (1 - back),
                                      'split volume and glazing'),
            'scanHole': check((1.22, eye[1], fixture.glass.z), GLASS_ALPHA, 0., 'scan hole'),
        }

    front, back = FOLIAGE[:2]
    near, far = (foliage_alpha(splat, sample_pixels(splat.position, eye), eye, SIZE) for splat in (front, back))
    return {
        'foregroundFoliage': check(front.position, (1 - near) * GLASS_ALPHA, near, 'foreground foliage'),
        'rearFoliage': check(back.position, GLASS_ALPHA, (1 - GLASS_ALPHA) * far, 'rear foliage'),
        'occludedFoliage': check((-1.43, eye[1], fixture.wall.z), 0., 0., 'foliage behind IFC post'),
    }


def occlusion_checks(editor, fixture, eye, png, masked=False):
    label = 'masked-capture-occlusion' if masked else 'capture-occlusion'
    image = diagnostic_image(editor, 'capture-occlusion', png, label)

    def check(point, hidden, exposed, witness):
        hidden = np.broadcast_to(hidden, (3, 3))
        exposed = np.broadcast_to(exposed, (3, 3))
        reference = np.stack((hidden, np.minimum(exposed + .5 * hidden, 1.), exposed), axis=2)
        return check_color(patch(image, point, eye), reference, .065, witness)

    if fixture.case == 'doorway':
        pane = (0., eye[1], fixture.glass.z)
        wall = (-1.43, eye[1], fixture.wall.z)
        return {
            'insideOpening': check(pane, 0.,
                1 - transmittance(pane, eye, fixture.glass.z if masked else FIELD_NEAR, FIELD_FAR)[..., 0],
                'capture remains exposed in doorway'),
            'insideWall': check(wall,
                1 - transmittance(wall, eye, fixture.wall.z, FIELD_FAR)[..., 0],
                1 - transmittance(wall, eye, FIELD_NEAR, fixture.wall.z)[..., 0],
                'capture straddles the opaque IFC wall'),
        }

    front, _, behind_post, _ = FOLIAGE
    front_opacity = foliage_alpha(front, sample_pixels(front.position, eye), eye, SIZE)
    post = (-1.43, eye[1], fixture.wall.z)
    behind_post_opacity = foliage_alpha(behind_post, sample_pixels(post, eye), eye, SIZE)
    return {
        'forefront': check(front.position, 0., 0. if masked else front_opacity, 'foreground foliage'),
        'behindPost': check(post, behind_post_opacity, 0., 'foliage behind the opaque IFC post'),
    }


def section_and_mask_checks(editor, fixture, eye, source_key, images, frame):
    editor.command('hybrid-section', enabled=True)
    section = frame('section')
    editor.command('hybrid-section', enabled=False)
    assert_pick(editor, fixture, eye, source_key)
    state = federation.wait_operation(editor, 'hybrid-exclusions', sourceKey=fixture.key, regions=[fixture.exclusion])
    assert federation.neural_layer(state, fixture.key)['exclusionRegions'] == [fixture.exclusion]
    assert state['selected']['sourceKey'] == source_key and state['selected']['guid'] == federation.WALL_GUID, state
    editor.command('clear-hybrid-pick')
    masked = frame('masked')
    point = (0., eye[1], fixture.glass.z) if fixture.case == 'doorway' else FOLIAGE[0].position
    base, glass, mixed = [patch(images[name], point, eye) for name in ('base', 'glass', 'mixed')]
    if fixture.case == 'doorway':
        front = transmittance(point, eye, FIELD_NEAR, fixture.glass.z)
        back = transmittance(point, eye, fixture.glass.z, FIELD_FAR)
        near_section_back = transmittance(point, eye, fixture.glass.z, 0.)
        near_section = glass + (1 - GLASS_ALPHA) * (volume(base, near_section_back) - base)
        check_color(patch(section, point, eye), volume(near_section, front), .045, 'section preserves pane and fronts')
        expected = glass + (1 - GLASS_ALPHA) * (volume(base, back) - base)
        check_color(patch(masked, point, eye), expected, .048, 'region removes the front interval')
    else:
        check_color(patch(section, point, eye), mixed, .018, 'section keeps foreground foliage')
        rear = FOLIAGE[1].position
        check_color(sample(section, rear, eye), sample(images['glass'], rear, eye), .023,
                    'section removes foliage behind its plane')
        check_color(patch(masked, point, eye), glass, .021, 'region removes foreground foliage')
        check_color(sample(masked, rear, eye), sample(images['mixed'], rear, eye), .02,
                    'region keeps outside foliage')
    assert np.abs(mixed - patch(masked, point, eye)).max() > .1
    return masked


def settings(work, fixture, technique):
    environment, flags = nerf.settings(work, SIZE, technique)
    flags[flags.index('--model') + 1] = str(fixture.design)
    return environment, [*flags, '--camera-fov', str(FOV)]


def aim(editor, eye, size=SIZE):
    editor.command('aim', eye=eye, yaw=90.)
    check_projection(editor.command('snapshot'), eye, size)


def assert_pick(editor, fixture, eye, key):
    target = (-1.43, eye[1], fixture.wall.z)
    x, y = project(target, eye)
    picked = editor.command('pick', x=float(x), y=float(y))
    selected = picked['selected']
    assert selected and (selected['sourceKey'], selected['sourceId'], selected['guid']) == (
        key, federation.WALL_SOURCE_ID, federation.WALL_GUID), selected
    federation.point(picked['pickedProjectMetres'], target, tolerance=.035)
    return picked['pickedProjectMetres']


def measure_wall(editor, fixture, eye):
    targets = [(-1.43, height, fixture.wall.z) for height in (.96, 1.52)]
    pixels = [project(target, eye).tolist() for target in targets]
    measured = editor.command('hybrid-measure', pixels=pixels)['hybridMeasurement']
    assert len(measured['anchors']) == 2, measured
    for anchor, target in zip(measured['anchors'], targets, strict=True):
        assert anchor['fromGeometry'], measured
        federation.point(anchor['position'], target, tolerance=.025)
    assert math.isclose(measured['value'], .56, abs_tol=.025), measured
    return measured['value']


def exercise(probe, work, fixture, technique, revision):
    work.mkdir(parents=True)
    options = settings(work, fixture, technique)
    workspace = work / 'hybrid.vsrfederation'
    receipt = {'case': fixture.case, 'technique': technique, 'viewport': SIZE, 'frames': []}

    def frame(editor, name, size=SIZE):
        return nerf.screenshot(editor, work / (name + '.exr'), size)

    def png(editor, name):
        path = work / (name + '.png')
        editor.command('screenshot', path=str(path))
        federation.wait_for_png(editor, path)
        return path

    with federation.running_editor(probe, work / 'editor', options, revision) as editor:
        added = federation.wait_operation(editor, 'add', name=fixture.wall.name, path=str(fixture.ifc))
        source_key = federation.source(added, fixture.wall.name)['key']
        state = federation.wait_operation(editor, 'register-neural-capture', path=str(fixture.manifest))
        layer = federation.neural_layer(state, fixture.key)
        assert layer['renderable'], layer

        def capture_visibility(value):
            federation.wait_operation(editor, 'neural-capture-visibility', sourceKey=fixture.key, visible=value)

        for index, eye in enumerate(EYES):
            label = f'pose-{index}'
            aim(editor, eye)
            images = {'mixed': frame(editor, label + '-mixed')}
            capture_visibility(False)
            images['glass'] = frame(editor, label + '-glass')
            editor.command('glass-visibility', visible=False)
            images['base'] = frame(editor, label + '-base')
            capture_visibility(True)
            images['field'] = frame(editor, label + '-capture')
            editor.command('glass-visibility', visible=True)
            reference = write_references(work / (label + '-reference'), fixture, eye, SIZE)
            check = doorway_checks if fixture.case == 'doorway' else outdoor_checks
            metrics = check(fixture, images, eye, reference)
            metrics.update(eye=eye, reference=label + '-reference.npz', color=label + '-mixed.exr')
            receipt['frames'].append(metrics)
            if index == 1:
                fixed = images

        eye = EYES[1]
        aim(editor, eye)
        png(editor, 'viewport')
        metrics = check_color(frame(editor, 'return-to-pose'), fixed['mixed'], .01, 'return to fixed viewport pose')
        receipt['returnToPoseMaxError'] = metrics
        # A second raster size holds camera pose/lens, world placement, visibility
        # and exposure constant. Compare linear color away from antialiased edges.
        high_size = tuple(value * 2 for value in SIZE)
        editor.command('resize-window', size=high_size)
        editor.state('supersampled framebuffer', lambda state: tuple(state['framebufferSize']) == high_size)
        aim(editor, eye, high_size)
        high = frame(editor, 'fixed-still', high_size)
        png(editor, 'fixed-still')
        write_references(work / 'fixed-still-reference', fixture, eye, high_size)
        scaled = high.reshape(SIZE[1], 2, SIZE[0], 2, 3).mean(axis=(1, 3))
        still_witnesses = [(0., eye[1], fixture.glass.z), (-1.43, eye[1], fixture.wall.z)]
        if fixture.case == 'outdoor':
            still_witnesses.extend(splat.position for splat in FOLIAGE[:2])
        receipt['stillWitnessMaxError'] = max(
            check_color(patch(scaled, point, eye), patch(fixed['mixed'], point, eye), .039, 'supersampled still')
            for point in still_witnesses)
        editor.command('resize-window', size=SIZE)
        editor.state('preview framebuffer', lambda state: tuple(state['framebufferSize']) == SIZE)
        aim(editor, eye)
        receipt['diagnosticMaxChannelErrors'] = diagnostic_checks(editor, fixture, eye, lambda name: png(editor, name))
        receipt['occlusionMaxChannelErrors'] = occlusion_checks(editor, fixture, eye, lambda name: png(editor, name))

        pick_before = assert_pick(editor, fixture, eye, source_key)
        original_measurement = measure_wall(editor, fixture, eye)
        editor.command('clear-hybrid-pick')
        masked = section_and_mask_checks(editor, fixture, eye, source_key, fixed, lambda name: frame(editor, name))
        receipt['maskedOcclusionMaxChannelErrors'] = occlusion_checks(
            editor, fixture, eye, lambda name: png(editor, name), masked=True)
        pick_after = assert_pick(editor, fixture, eye, source_key)
        np.testing.assert_allclose(pick_after, pick_before, rtol=0, atol=.002)
        receipt['ifcPickProjectMetres'] = pick_after
        receipt['ifcMeasurementMetres'] = measure_wall(editor, fixture, eye)
        assert math.isclose(receipt['ifcMeasurementMetres'], original_measurement, abs_tol=.002)
        federation.wait_operation(editor, 'save', path=str(workspace))

    saved = json.loads(workspace.read_bytes())
    binding, = [binding for binding in saved['site']['layers'] if binding['key'] == fixture.key]
    assert binding['neuralCapture']['exclusionRegions'] == [fixture.exclusion], binding
    assert saved['selection']['ifcGuid'] == federation.WALL_GUID, saved['selection']
    with federation.running_editor(probe, work / 'reopened', options, revision) as editor:
        state = federation.wait_operation(editor, 'open', path=str(workspace))
        assert state['selected']['guid'] == federation.WALL_GUID, state['selected']
        editor.command('clear-hybrid-pick')
        aim(editor, eye)
        receipt['reopenedMaskMaxError'] = check_color(frame(editor, 'reopened-masked'), masked, .015, 'reopened mask')
        federation.wait_operation(editor, 'hybrid-exclusions', sourceKey=fixture.key, regions=[])
        receipt['clearedMaskMaxError'] = check_color(frame(editor, 'reopened-unmasked'), fixed['mixed'], .015,
                                                     'cleared mask restores capture support')
    (work / 'evidence.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    print(f'{technique} {fixture.case} compositing checks passed in {work}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--probe-exe', type=Path)
    parser.add_argument('--expected-revision')
    parser.add_argument('--technique', choices=TECHNIQUES, action='append')
    parser.add_argument('--case', choices=CASES, action='append')
    parser.add_argument('--fixture-only', action='store_true', help='Write deterministic fixtures and references without Vulkan')
    args = parser.parse_args()
    if not args.fixture_only and (os.name != 'nt' or not (args.build_dir or args.probe_exe)):
        parser.error('Windows and either --build-dir or --probe-exe are required for native replay')
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix='bim-neural-compositing-', dir=args.output_dir.resolve()))
    print(f'Evidence {work}', flush=True)
    fixtures = [stage_fixture(work / case, case) for case in args.case or CASES]
    if args.fixture_only:
        for fixture in fixtures:
            for index, eye in enumerate(EYES):
                write_references(fixture.design.parent / f'pose-{index}-reference', fixture, eye, SIZE)
        return
    probe = args.probe_exe or build_probe(args.build_dir.resolve(strict=True), work)
    for technique in args.technique or TECHNIQUES:
        for fixture in fixtures:
            exercise(probe.resolve(strict=True), work / technique / fixture.case, fixture, technique, args.expected_revision)


if __name__ == '__main__':
    main()
