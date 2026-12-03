"""Prepare paired lighting proxies from the ETH3D Pipes scan and ACT Belval DTM."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import shutil
import struct

import cv2
import numpy as np
from PIL import Image


SH0 = 0.2820947918
ROUGHNESS = 0.72
PROPOSAL_COLOR = [0.27, 0.40, 0.47]
PROPOSAL_GUID = '4000000000000000000127'
# Source X, Y, Z metric laser coordinates become project X, Y-up, Z-back.
PROJECT_FROM_LASER = np.array([[1., 0., 0.], [0., 0., 1.], [0., -1., 0.]])
PIPES_RECEIPTS = {
    'occlusion/surface_mesh.ply': '94bce7c397d4727504301e59b2a39fae09551646e56e25e916a69dba4ea123dd',
    'dslr_calibration_undistorted/cameras.txt': 'c578c441c9fe0aa0624cca280eaa6881e48d7a8df1a106fe27482da80636aecc',
    'dslr_calibration_undistorted/images.txt': '52313d210be6c18191fea051655a41f6b67a365e4ef3d99b8bc8940c63eb1256',
}
BELVAL_RECEIPTS = {
    'belval-dtm2024.tif': '24be40729610c6a6c634a431389fda10a003c5d68647a513e0524311c0c3be76',
    'belval-ortho2025.png': 'be41a646362a0c3e9b6386f39c50ee2fba60a05e96c03f82c9db4eb7dbc586dc',
    'belval-ortho2025.pgw': '4bda49a1d49e96b6023859bf47cb556428be4811ac48f4fb98f7c7817138064b',
}


def fingerprint(path):
    with path.open('rb') as stream:
        return {'byteSize': path.stat().st_size, 'sha256': hashlib.file_digest(stream, 'sha256').hexdigest()}


def verify_inputs(folder, receipts):
    result = {name: fingerprint(folder / name) for name in receipts}
    for name, digest in receipts.items():
        if result[name]['sha256'] != digest:
            raise ValueError(f'Unexpected input SHA-256 for {folder / name}')
    return result


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + '\n', encoding='utf-8')


def normalized(data):
    length = np.linalg.norm(data, axis=-1, keepdims=True)
    return np.divide(data, length, out=np.zeros_like(data), where=length > 1e-12)


def face_cross(positions, faces):
    triangle = positions[faces].astype(np.float64)
    return np.cross(triangle[:, 1] - triangle[:, 0], triangle[:, 2] - triangle[:, 0])


def vertex_normals(positions, faces):
    cross = face_cross(positions, faces)
    normals = np.zeros(positions.shape, dtype=np.float64)
    for column in range(3):
        np.add.at(normals, faces[:, column], cross)
    normals = normalized(normals)
    normals[np.all(normals == 0., axis=1)] = [0., 1., 0.]
    return normals


def compact_faces(positions, colors, faces):
    # Remove triangles collapsed by clustering and compact vertices after cropping.
    faces = faces[np.linalg.norm(face_cross(positions, faces), axis=1) > 1e-9]
    if not len(faces):
        raise ValueError('The selected crop contains no nondegenerate faces')
    used, remapped = np.unique(faces, return_inverse=True)
    return positions[used], colors[used], remapped.reshape(-1, 3).astype('<u4')


def read_pipes_geometry(path):
    with path.open('rb') as stream:
        lines = [stream.readline().strip() for _ in range(13)]
        if lines[0:3] != [b'ply', b'format binary_little_endian 1.0', b'comment PCL generated'] or lines[-1] != b'end_header':
            raise ValueError('Expected the verified ETH3D binary laser occlusion mesh')
        offset = stream.tell()
    vertex_count = int(lines[3].split()[-1])
    face_count = int(lines[10].split()[-1])
    vertices = np.memmap(path, mode='r', offset=offset, shape=(vertex_count,),
                         dtype=[('xyz', '<f4', 3), ('rgb', 'u1', 3)])
    triangles = np.memmap(path, mode='r', offset=offset + vertices.nbytes, shape=(face_count,),
                          dtype=[('count', 'u1'), ('ids', '<i4', 3)])
    if not (np.all(triangles['count'] == 3) and np.all(triangles['ids'] >= 0)
            and np.all(triangles['ids'] < vertex_count)):
        raise ValueError('Expected valid triangular laser geometry')
    positions = vertices['xyz'] @ PROJECT_FROM_LASER.T
    # Keep a corridor window and omit the ceiling to expose the controlled light rig.
    lower = np.array([-5.4, -1.16, -2.0])
    upper = np.array([2.6, .94, 1.35])
    inside = np.all((positions >= lower) & (positions <= upper), axis=1)
    selected = np.flatnonzero(inside)
    # Retain geometry from the laser mesh with a deterministic 4 cm vertex-cluster proxy.
    bins = np.floor((positions[selected] - lower) / .04).astype(np.int32)
    ids = np.ravel_multi_index(bins.T, bins.max(axis=0) + 1)
    _, clusters, counts = np.unique(ids, return_inverse=True, return_counts=True)
    def averages(data):
        return np.column_stack([np.bincount(clusters, weights=column) / counts for column in data.T])

    proxy_positions = averages(positions[selected])
    proxy_rgb = averages(vertices['rgb'][selected]) / 255.
    cluster_by_source = np.full(vertex_count, -1, dtype=np.int32)
    cluster_by_source[selected] = clusters
    faces = cluster_by_source[triangles['ids']]
    return compact_faces(proxy_positions, proxy_rgb, faces[np.all(faces >= 0, axis=1)])


def read_belval_geometry(folder):
    ground = cv2.imread(str(folder / 'belval-dtm2024.tif'), cv2.IMREAD_UNCHANGED)
    if ground is None or ground.shape != (1000, 1000) or ground.dtype != np.float64:
        raise ValueError('Expected the verified 1000 × 1000 Float64 DTM')
    with Image.open(folder / 'belval-ortho2025.png') as image:
        if image.size != (2000, 2000):
            raise ValueError('Expected the verified 2000 × 2000 Belval orthophoto')
        rgb = np.asarray(image.convert('RGB')).reshape(1000, 2, 1000, 2, 3).mean(axis=(1, 3)) / 255.
    # ACT source pixel centres are −249.75 m from the project origin at the west/north edge.
    rows = np.arange(245, 587, 2)
    columns = np.arange(241, 559, 2)
    xx, zz = np.meshgrid(.5 * columns - 249.75, .5 * rows - 249.75)
    crop = ground[np.ix_(rows, columns)]
    valid = np.isfinite(crop) & (crop != -9999.)
    offsets = np.arange(crop.size).reshape(crop.shape)
    nw, ne, sw, se = (offsets[:-1, :-1], offsets[:-1, 1:], offsets[1:, :-1], offsets[1:, 1:])
    faces = np.vstack((np.stack((nw, sw, ne), axis=-1).reshape(-1, 3),
                       np.stack((ne, sw, se), axis=-1).reshape(-1, 3)))
    positions = np.stack((xx, crop - 300., zz), axis=-1).reshape(-1, 3)
    colors = rgb[np.ix_(rows, columns)].reshape(-1, 3)
    return compact_faces(positions, colors, faces[np.all(valid.ravel()[faces], axis=1)])


def reflectance_proxies(name, positions, color):
    red, green, blue = color.T
    if name == 'pipes':
        albedo = np.tile([.57, .54, .48], (len(positions), 1))
        albedo[np.max(color, axis=1) < .34] = [.15, .16, .17]
        albedo[(red > 1.32 * green) & (green > 1.20 * blue)] = [.65, .21, .075]
        albedo[positions[:, 1] < -.88] = [.27, .33, .22]
    else:
        albedo = np.tile([.38, .36, .34], (len(positions), 1))
        albedo[(green > 1.12 * red) & (green > 1.16 * blue)] = [.19, .28, .13]
        albedo[np.max(color, axis=1) < .37] = [.21, .20, .19]
    return albedo


def write_glb(path, positions, colors, faces, roughness=ROUGHNESS, metallic=0.):
    positions = np.asarray(positions, dtype='<f4')
    colors = np.asarray(colors, dtype='<f4')
    normals = vertex_normals(positions, faces).astype('<f4')
    faces = np.asarray(faces, dtype='<u4')
    arrays = [positions, normals, colors, faces]
    targets = [34962, 34962, 34962, 34963]
    views = []
    payload = bytearray()
    for index, array in enumerate(arrays):
        views.append({'buffer': 0, 'byteOffset': len(payload), 'byteLength': array.nbytes, 'target': targets[index]})
        payload.extend(array.tobytes())
    accessors = [
        {'bufferView': 0, 'componentType': 5126, 'count': len(positions), 'type': 'VEC3',
         'min': positions.min(axis=0).tolist(), 'max': positions.max(axis=0).tolist()},
        {'bufferView': 1, 'componentType': 5126, 'count': len(positions), 'type': 'VEC3'},
        {'bufferView': 2, 'componentType': 5126, 'count': len(positions), 'type': 'VEC3'},
        {'bufferView': 3, 'componentType': 5125, 'count': faces.size, 'type': 'SCALAR'},
    ]
    model = {'asset': {'version': '2.0', 'generator': 'VulkanSceneRenderer relightable-site examples'},
             'scene': 0, 'scenes': [{'nodes': [0]}], 'nodes': [{'mesh': 0, 'name': path.stem}],
             'materials': [{'name': 'Surface reflectance proxy', 'doubleSided': True,
                            'pbrMetallicRoughness': {'roughnessFactor': roughness, 'metallicFactor': metallic}}],
             'meshes': [{'primitives': [{'attributes': {'POSITION': 0, 'NORMAL': 1, 'COLOR_0': 2},
                                        'indices': 3, 'material': 0}]}],
             'buffers': [{'byteLength': len(payload)}], 'bufferViews': views, 'accessors': accessors}
    encoded = json.dumps(model, separators=(',', ':'), allow_nan=False).encode('utf-8')
    encoded += b' ' * (-len(encoded) % 4)
    with path.open('wb') as stream:
        stream.write(struct.pack('<4sII', b'glTF', 2, 28 + len(encoded) + len(payload)))
        stream.write(struct.pack('<I4s', len(encoded), b'JSON'))
        stream.write(encoded)
        stream.write(struct.pack('<I4s', len(payload), b'BIN\0'))
        stream.write(payload)


def surface_samples(positions, colors, albedo, faces, spacing):
    cross = face_cross(positions, faces)
    weights = .5 * np.linalg.norm(cross, axis=1)
    cumulative = np.cumsum(weights)
    count = min(90_000, math.ceil(cumulative[-1] / spacing ** 2))
    rng = np.random.default_rng(617)
    chosen = np.searchsorted(cumulative, cumulative[-1] * (np.arange(count) + .5) / count)
    roots = np.sqrt(rng.random(count))
    split = rng.random(count)
    bary = np.column_stack((1. - roots, roots * (1. - split), roots * split))
    triangles = faces[chosen]
    def blend(data):
        return np.einsum('nk,nkj->nj', bary, data[triangles])
    return blend(positions), normalized(cross[chosen]), blend(colors), blend(albedo), math.sqrt(cumulative[-1] / count)


def srgb(linear):
    return np.where(linear <= .0031308, 12.92 * linear, 1.055 * np.power(linear, 1. / 2.4) - .055)


def write_splats(path, positions, normals, colors, albedo, spacing, relightable=False):
    rotation = np.column_stack((1. + normals[:, 1], normals[:, 2], np.zeros(len(normals)), -normals[:, 0]))
    rotation[np.linalg.norm(rotation, axis=1) < 1e-8] = [0., 1., 0., 0.]
    rotation = normalized(rotation)
    names = ['x', 'y', 'z', 'f_dc_0', 'f_dc_1', 'f_dc_2', 'opacity',
             'scale_0', 'scale_1', 'scale_2', 'rot_0', 'rot_1', 'rot_2', 'rot_3']
    scales = np.broadcast_to(np.log(spacing * np.array([.70, .075, .70])), positions.shape)
    opacity = np.full((len(positions), 1), math.log(.90 / .10))
    columns = [positions, (colors - .5) / SH0, opacity, scales, rotation]
    if relightable:
        names += ['nx', 'ny', 'nz', 'albedo_0', 'albedo_1', 'albedo_2', 'roughness', 'metallic']
        columns += [normals, albedo, np.tile([ROUGHNESS, 0.], (len(positions), 1))]
    header = ['ply', 'format binary_little_endian 1.0']
    if relightable:
        header.append('comment VSR_relightable_1')
    header += [f'element vertex {len(positions)}', *[f'property float {name}' for name in names], 'end_header']
    with path.open('wb') as stream:
        stream.write(('\n'.join(header) + '\n').encode('ascii'))
        stream.write(np.column_stack(columns).astype('<f4').tobytes())


def stage_proposal(folder, frame, center, size):
    x, y, z = center
    width, height, depth = size
    minimum = np.array([x - .5 * width, y, z - .5 * depth])
    maximum = minimum + size
    corners = np.array([[a, b, c] for c in (minimum[2], maximum[2])
                        for b in (minimum[1], maximum[1]) for a in (minimum[0], maximum[0])])
    quads = [[0, 2, 3, 1], [4, 5, 7, 6], [0, 4, 6, 2], [1, 3, 7, 5], [0, 1, 5, 4], [2, 6, 7, 3]]
    positions = corners[np.array(quads).ravel()]
    faces = (4 * np.arange(6)[:, None, None] + np.array([[0, 1, 2], [0, 2, 3]])).reshape(-1, 3)
    write_glb(folder / 'proposal.glb', positions, np.tile(PROPOSAL_COLOR, (len(positions), 1)), faces, .25, 0.)
    template = (Path(__file__).resolve().parents[1] / 'examples/belval/belval-test-sill.ifc').read_text(encoding='ascii')
    # IFC engineering axes are X east, Y north, Z height before project conversion.
    east, north, elevation = frame['originMetres']
    template = template.replace('Project-authored test sill near the Belval Auditoires waypoint', 'Project-authored relighting proposal')
    template = template.replace('belval-test-sill.ifc', 'proposal.ifc')
    template = template.replace('(-58.75,51.25,8.45)', f'({x:.9f},{-z:.9f},{y:.9f})')
    template = template.replace('2.4,1.0', f'{width:.9f},{depth:.9f}').replace('#5,0.35', f'#5,{height:.9f}')
    template = template.replace('IFCSLAB(', 'IFCWALL(').replace('.LANDING.', '.STANDARD.')
    template = template.replace('Project-authored test sill', 'Project-authored relief panel')
    template = template.replace('Demonstration geometry at 308.80 m; source-sample-relative', 'Removable lighting witness')
    template = template.replace('EPSG:2169', frame['horizontalReference']).replace('EPSG:9895', frame['verticalReference'])
    template = template.replace("'LUREF','", "$,'").replace("'Luxembourg TM'", '$')
    template = template.replace('64131.,63317.,300.', f'{east:.9f},{north:.9f},{elevation:.9f}')
    red, green, blue = PROPOSAL_COLOR
    style = (f'#70=IFCCOLOURRGB($,{red},{green},{blue});\n'
             '#71=IFCSURFACESTYLERENDERING(#70,0.,$,$,$,$,$,$,.NOTDEFINED.);\n'
             "#72=IFCSURFACESTYLE('Illustrative finish',.BOTH.,(#71));\n"
             '#73=IFCSTYLEDITEM(#24,(#72),$);\n')
    template = template.replace('ENDSEC;\nEND-ISO', style + 'ENDSEC;\nEND-ISO')
    (folder / 'proposal.ifc').write_text(template, encoding='ascii')


def colmap_rotation(components):
    w, x, y, z = normalized(np.asarray(components, dtype=np.float64))
    return np.array([[1. - 2. * (y*y + z*z), 2. * (x*y - z*w), 2. * (x*z + y*w)],
                     [2. * (x*y + z*w), 1. - 2. * (x*x + z*z), 2. * (y*z - x*w)],
                     [2. * (x*z - y*w), 2. * (y*z + x*w), 1. - 2. * (x*x + y*y)]])


def pipes_poses(source, folder, size):
    calibration = source / 'dslr_calibration_undistorted'
    intrinsics, = [line.split() for line in (calibration / 'cameras.txt').read_text().splitlines()
                   if line.strip() and not line.startswith('#')]
    _, model, width, height, fx, fy, cx, cy = intrinsics
    if model != 'PINHOLE':
        raise ValueError('Expected the ETH3D undistorted PINHOLE camera')
    width, height, fx, fy, cx, cy = map(float, (width, height, fx, fy, cx, cy))
    poses, references = [], []
    heldout = ('DSC_0639', 'DSC_0640', 'DSC_0641')
    for line in (calibration / 'images.txt').read_text().splitlines():
        if not line.endswith('.JPG'):
            continue
        data = line.split()
        image_name = Path(data[-1])
        if image_name.stem not in heldout:
            continue
        transform = colmap_rotation(list(map(float, data[1:5]))).T
        eye = PROJECT_FROM_LASER @ (-transform @ np.asarray(data[5:8], dtype=np.float64))
        forward = PROJECT_FROM_LASER @ transform[:, 2]
        label = f'camera-{image_name.stem[-4:]}'
        poses.append({'name': label, 'eye': eye.tolist(), 'target': (eye + forward).tolist()})
        photo = source / 'images' / image_name
        output = folder / f'{label}-source.jpg'
        with Image.open(photo) as image:
            # Centre the pinhole for the editor replay while retaining the native capture ray scale.
            pixel_width = width - 2. * abs(cx - width * .5)
            pixel_height = pixel_width * size[1] / size[0]
            if pixel_height > height - 2. * abs(cy - height * .5):
                pixel_height = height - 2. * abs(cy - height * .5)
                pixel_width = pixel_height * size[0] / size[1]
            image.transform(tuple(size), Image.Transform.EXTENT, (cx - .5 * pixel_width, cy - .5 * pixel_height,
                            cx + .5 * pixel_width, cy + .5 * pixel_height), Image.Resampling.BICUBIC).save(output, quality=94)
        matrix = np.eye(4)
        matrix[:3, :3] = PROJECT_FROM_LASER @ transform
        matrix[:3, 3] = eye
        references.append({'pose': label, 'image': output.name, 'sourceImageName': photo.name,
                           'originalPhotoSha256': fingerprint(photo)['sha256'],
                           'sourceCamera': {'sourceFromCamera': matrix.T.ravel().tolist(), 'width': int(width),
                                            'height': int(height), 'fx': fx, 'fy': fy, 'cx': cx, 'cy': cy},
                           'sourceCompatibility': 'Baked source lighting. Downsampled centered crop. The editor approximates camera roll.'})
    if len(poses) != len(heldout):
        raise ValueError('Missing ETH3D calibration frames')
    return sorted(poses, key=lambda pose: pose['name']), sorted(references, key=lambda ref: ref['pose']), math.degrees(2. * math.atan(pixel_height / (2. * fy)))


def stage_case(folder, key, frame, location, positions, source_rgb, faces, capture, pose_settings,
               far_metres, proposal, diagnostics, provenance):
    folder.mkdir(parents=True, exist_ok=True)
    size, fov, poses, references = pose_settings
    albedo = reflectance_proxies(key, positions, source_rgb)
    centres, normals, baked, intrinsic, spacing = surface_samples(positions, source_rgb, albedo, faces, capture)
    write_glb(folder / 'proxy.glb', positions, albedo, faces)
    write_splats(folder / 'relightable.ply', centres, normals, baked, intrinsic, spacing, relightable=True)
    write_splats(folder / 'baked.ply', centres, normals, baked, intrinsic, spacing)
    write_splats(folder / 'proxy-colors.ply', centres, normals, srgb(intrinsic), intrinsic, spacing)
    stage_proposal(folder, frame, *proposal)
    for mode in ('relightable', 'baked'):
        asset = folder / f'{mode}.ply'
        write_json(folder / f'{mode}.site.json', {
            'format': 'VulkanSceneRendererNeuralCapture', 'version': 1, 'key': f'{key}-{mode}',
            'name': f'{provenance["title"]} {mode}', 'representation': 'gaussianSplats', 'sourceAxes': 'yUp',
            'sourceUnits': 'metres', 'sourceOrigin': [0., 0., 0.],
            'source': {'path': asset.name, 'fingerprint': fingerprint(asset)},
            'horizontalReference': frame['horizontalReference'], 'verticalReference': frame['verticalReference'],
            'axisOrder': 'eastingNorthingHeight', 'metresPerSurveyUnit': 1.,
            'surveyTransform': {'origin': frame['originMetres'], 'surveyFromRebasedSource': np.eye(4).ravel().tolist()},
            'provenance': {'captureId': f'{key}-{mode}', 'method': 'Geometry proxy surface sampling',
                           'capturedAt': provenance['capturedAt'], 'producer': provenance['producer'],
                           'notes': provenance['notes']}, 'cameras': [], 'dependencies': [], 'controls': [],
        })
    provenance['proxy'] = {'vertices': len(positions), 'triangles': len(faces), 'splats': len(centres),
                           'nominalSurfaceSampleSpacingMetres': spacing,
                           'baseColor': 'Illustrative piecewise palette with source RGB classification. Values are scene-linear reflectance proxies.',
                           'roughness': ROUGHNESS, 'metallic': 0., 'learnedWeights': False}
    write_json(folder / 'case.json', {'format': 'VulkanSceneRendererRelightingReplay', 'version': 1,
               'name': provenance['title'], 'siteFrame': frame,
               'siteLocation': {'latitudeDegrees': location[0], 'longitudeDegrees': location[1]},
               'assets': {'referenceMesh': 'proxy.glb', 'proposal': ['proposal.ifc'], 'proposalMesh': 'proposal.glb',
                          'relightableCapture': 'relightable.site.json', 'bakedCapture': 'baked.site.json',
                          'vendorIntrinsicSplats': 'proxy-colors.ply', 'vendorBakedSplats': 'baked.ply'},
               'camera': {'size': size, 'verticalFovDegrees': fov, 'nearMetres': .1,
                          'farMetres': far_metres, 'poses': poses},
               'lighting': [dict(name=name, localDate='2025-06-21', localTime=time, utcOffsetMinutes=120,
                                 exposure=1., environmentIntensity=.36, solarIrradiance=irradiance)
                            for name, time, irradiance in [('morning', '09:45', 3.), ('afternoon', '15:45', 3.)]],
               'export': {'width': 2 * size[0], 'height': 2 * size[1], 'samples': 16, 'samplesPerFrame': 4,
                          'bounces': 3, 'seed': 617, 'toneMap': 'aces'},
               'validation': diagnostics, 'references': references, 'provenance': provenance})


def build_pipes(source, output):
    fingerprints = verify_inputs(source, PIPES_RECEIPTS)
    output.mkdir(parents=True, exist_ok=True)
    positions, rgb, faces = read_pipes_geometry(source / 'occlusion/surface_mesh.ply')
    size = [640, 426]
    poses, references, fov = pipes_poses(source, output, size)
    frame = {'horizontalReference': 'EPSG:25832', 'verticalReference': 'EPSG:5783',
             'originMetres': [450_000., 5_410_000., 25.], 'projectXAngleDegrees': 0.}
    proposal = ([-2.30, -1.021, -.20], [.12, .68, .48])
    diagnostics = {'pick': {'pose': 'camera-0640', 'position': [-2.235, -.63, -.20], 'guid': PROPOSAL_GUID},
                   'witnesses': [{'name': 'floorWestOfPanel', 'pose': 'camera-0640', 'position': [-2.76, -1.01972, -.488]},
                                 {'name': 'unobstructedFloor', 'pose': 'camera-0640', 'position': [-2.344, -1.02098, .072]},
                                 {'name': 'panelFace', 'pose': 'camera-0640', 'position': [-2.235, -.63, -.20]}],
                   'comparisons': [{'name': 'westFloorToOpen', 'first': 'floorWestOfPanel', 'second': 'unobstructedFloor'}],
                   'expectedDirectShadow': {'morning': ['floorWestOfPanel'], 'afternoon': []}}
    provenance = {'title': 'ETH3D Pipes', 'producer': 'ETH3D stereo benchmark', 'capturedAt': '',
                  'license': 'CC-BY-NC-SA-4.0', 'sourceUrl': 'https://eth3d.ethz.ch/datasets',
                  'archives': [{'url': 'https://eth3d.ethz.ch/data/pipes_dslr_occlusion.7z',
                                'byteSize': 61422646, 'sha256': 'bec657bd53be072ecc8997a2332593f12fce3563e5e3427c8df2050e4fb51a78'},
                               {'url': 'https://eth3d.ethz.ch/data/pipes_dslr_undistorted.7z',
                                'byteSize': 145321540, 'sha256': '718981351c14e84759fcc73215e7251fce93d6e9ea1fe24f9e15f1028232c12c'}],
                  'notes': 'Laser-derived Poisson mesh with four-centimetre vertex clustering. '
                           'Metric local scene, synthetic survey origin and sun station. '
                           'The cropped corridor omits its ceiling to provide a controlled lighting opening. '
                           'Source photographs are references for the original source lighting only.',
                  'sourceFiles': fingerprints}
    stage_case(output, 'pipes', frame, [47.3769, 8.5417], positions, rgb, faces, .042,
               (size, fov, poses, references), 30., proposal, diagnostics, provenance)


def build_belval(source, output):
    fingerprints = verify_inputs(source, BELVAL_RECEIPTS)
    positions, rgb, faces = read_belval_geometry(source)
    frame = {'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
             'originMetres': [64131., 63317., 300.], 'projectXAngleDegrees': 0.}
    proposal = ([-58.75, 8.43, -51.25], [5., 3., .26])
    poses = [{'name': 'approach-west', 'eye': [-72., 18., -29.], 'target': [-58.75, 9.2, -51.25]},
             {'name': 'approach-centre', 'eye': [-59., 16., -25.], 'target': [-58.75, 9.2, -51.25]},
             {'name': 'approach-east', 'eye': [-46., 15., -31.], 'target': [-58.75, 9.2, -51.25]}]
    diagnostics = {'pick': {'pose': 'approach-centre', 'position': [-58.75, 10.1, -51.11], 'guid': PROPOSAL_GUID},
                   'witnesses': [{'name': 'groundWestOfPanel', 'pose': 'approach-centre', 'position': [-61.47, 8.50685, -51.625]},
                                 {'name': 'groundEastOfPanel', 'pose': 'approach-centre', 'position': [-56.01, 8.5181, -51.885]},
                                 {'name': 'unobstructedGround', 'pose': 'approach-centre', 'position': [-58.74, 8.5189, -50.65]},
                                 {'name': 'panelFace', 'pose': 'approach-centre', 'position': [-58.75, 10.1, -51.11]}],
                   'comparisons': [{'name': 'westGroundToOpen', 'first': 'groundWestOfPanel', 'second': 'unobstructedGround'},
                                   {'name': 'eastGroundToOpen', 'first': 'groundEastOfPanel', 'second': 'unobstructedGround'}],
                   'expectedDirectShadow': {'morning': ['groundWestOfPanel'], 'afternoon': ['groundEastOfPanel']}}
    provenance = {'title': 'Belval entrance terrain', 'producer': 'Administration du cadastre et de la topographie',
                  'capturedAt': 'LiDAR 2024 and orthophoto 2025-05', 'license': 'CC0-1.0',
                  'sourceUrl': 'https://data.public.lu/en/datasets/lidar-2024-releve-3d-du-territoire-luxembourgeois/',
                  'notes': 'ACT bare-earth survey in EPSG:2169 and EPSG:9895 with 2025 aerial RGB. '
                           'The terrain probe uses every second source sample within the crop. '
                           'The orthophoto retains illumination from its 2025 acquisition.', 'sourceFiles': fingerprints}
    stage_case(output, 'belval', frame, [49.5046, 5.9488], positions, rgb, faces, 1.,
               ([640, 360], 43., poses, []), 250., proposal, diagnostics, provenance)
    shutil.copyfile(source / 'belval-ortho2025.png', output / 'act-ortho2025-source.png')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pipes', type=Path, help='ETH3D Pipes directory with extracted occlusion and undistorted archives')
    parser.add_argument('--belval', type=Path, help='Verified ACT Belval campus data directory')
    parser.add_argument('--out', required=True, type=Path)
    args = parser.parse_args()
    if not (args.pipes or args.belval):
        parser.error('provide at least one source directory')
    if args.pipes:
        build_pipes(args.pipes, args.out / 'pipes')
    if args.belval:
        build_belval(args.belval, args.out / 'belval')


if __name__ == '__main__':
    main()
