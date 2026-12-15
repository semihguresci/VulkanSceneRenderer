"""Build the Belval street example from ACT 2020 leaf tiles (CC0 1.0).

Requires Python 3.11+, NumPy, Pillow, pyproj and curl. Downloads only missing
inputs. For data sources and camera poses see docs/belval-district-map.md.
"""

from concurrent.futures import ThreadPoolExecutor
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import struct
import subprocess

import numpy as np
from PIL import Image
from pyproj.transformer import TransformerGroup


Y_UP_TO_Z_UP = np.array(((1, 0, 0, 0), (0, 0, -1, 0), (0, 1, 0, 0), (0, 0, 0, 1)))
COMPONENTS = {5123: np.dtype('<u2'), 5125: np.dtype('<u4'), 5126: np.dtype('<f4')}
ELEMENTS = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3}


def sha256(path):
    with path.open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def read_b3dm(path, receipt):
    raw = path.read_bytes()
    if len(raw) != receipt['byteSize'] or hashlib.sha256(raw).hexdigest() != receipt['sha256']:
        raise ValueError(f'ACT source fingerprint mismatch: {path}')
    magic, version, length, *tables = struct.unpack_from('<4s6I', raw)
    if (magic, version, length) != (b'b3dm', 1, len(raw)) or any(tables):
        raise ValueError('Expected the ACT legacy b3dm wrapper with empty metadata tables')
    glb = memoryview(raw)[28:]
    magic, version, length, json_length, json_type = struct.unpack_from('<4s4I', glb)
    if (magic, version, length, json_type) != (b'glTF', 1, len(glb), 0):
        raise ValueError('Expected ACT binary glTF 1.0')
    document = json.loads(bytes(glb[20:20 + json_length]))
    binary = glb[20 + json_length:]
    if len(document['meshes']) != 1 or len(document['images']) != 1:
        raise ValueError('Expected one ACT textured block mesh and its embedded image')
    return document, binary


def read_accessor(source, binary, name):
    access = source['accessors'][name]
    view = source['bufferViews'][access['bufferView']]
    dtype = COMPONENTS[access['componentType']]
    size = ELEMENTS[access['type']]
    stride = access['byteStride']
    if stride < size * dtype.itemsize or access['count'] < 1:
        raise ValueError('Invalid ACT accessor stride or count')
    offset = view['byteOffset'] + access['byteOffset']
    last_element_end = offset + (access['count'] - 1) * stride + size * dtype.itemsize
    if not view['byteOffset'] <= offset < last_element_end <= view['byteOffset'] + view['byteLength'] <= len(binary):
        raise ValueError('ACT accessor exceeds its binary buffer view')
    return np.ndarray((access['count'], size), dtype, binary, offset, (stride, dtype.itemsize))


def read_mesh(source, binary, primitive):
    if primitive['mode'] != 4:
        raise ValueError('Expected ACT triangle geometry')
    attributes = primitive['attributes']
    position = read_accessor(source, binary, attributes['POSITION']).astype(np.float64)
    normals = read_accessor(source, binary, attributes['NORMAL']).astype(np.float64)
    texcoord = read_accessor(source, binary, attributes['TEXCOORD_0'])
    indices = read_accessor(source, binary, primitive['indices']).reshape(-1, 3)
    if (len(position) != len(normals) or len(position) != len(texcoord) or indices.max() >= len(position) or
            not np.isfinite(position).all() or not np.isfinite(normals).all() or not np.isfinite(texcoord).all()):
        raise ValueError('Invalid ACT mesh attributes')
    texture_name = source['materials'][primitive['material']]['values']['diffuse']
    texture = source['textures'][texture_name]
    image = source['images'][texture['source']]['extensions']['KHR_binary_glTF']
    view = source['bufferViews'][image['bufferView']]
    offset = view['byteOffset']
    texture_data = bytes(binary[offset:offset + view['byteLength']])
    with Image.open(io.BytesIO(texture_data)) as bitmap:
        if image['mimeType'] != 'image/jpeg' or bitmap.format != 'JPEG' or not all(0 < size <= 4096 for size in bitmap.size):
            raise ValueError('Invalid ACT embedded image')
        bitmap.verify()
    return position, normals, texcoord, indices, texture_data


def frame(source):
    scene = source['scenes'][source['scene']]
    root_id, = scene['nodes']
    root = source['nodes'][root_id]
    mesh_node_id, = root['children']
    mesh_node = source['nodes'][mesh_node_id]
    if len(mesh_node['meshes']) != 1 or mesh_node['children']:
        raise ValueError('Unexpected ACT glTF node tree')
    root_matrix = np.array(root['matrix']).reshape(4, 4, order='F')
    mesh_matrix = np.array(mesh_node['matrix']).reshape(4, 4, order='F')
    # 3D Tiles consumes glTF Y-up data as Z-up. The ACT root performs the
    # inverse rotation so the geometry shares the ECEF axes of CESIUM_RTC.
    linear = Y_UP_TO_Z_UP @ root_matrix @ mesh_matrix
    if not np.allclose(linear, np.identity(4), atol=1e-8, rtol=0):
        raise ValueError('Unexpected ACT glTF local-to-ECEF adapter')
    center = source['extensions']['CESIUM_RTC']['center']
    if len(center) != 3 or not 6.3e6 < np.linalg.norm(center) < 6.5e6:
        raise ValueError('Invalid ACT ECEF center')
    return np.asarray(center, dtype=np.float64)


def in_local_frame(transformer, cartesian, origin):
    east, north, height = transformer.transform(*cartesian.T, errcheck=True)
    return np.stack((east - origin[0], height - origin[2], origin[1] - north), axis=-1)


def local_mesh(source, binary, primitive, transformer, origin):
    positions, normals, uv, indices, texture = read_mesh(source, binary, primitive)
    center = frame(source)
    local = in_local_frame(transformer, positions + center, origin)
    if not np.isfinite(local).all() or np.max(np.abs(local[:, 1])) > 150:
        raise ValueError('ACT coordinates are outside Belval district relief bounds')
    derivatives = in_local_frame(transformer, np.vstack((center, center + np.identity(3))), origin)
    normal_matrix = np.linalg.inv((derivatives[1:] - derivatives[0]).T)
    normals = normals @ normal_matrix
    triangles = local[indices]
    triangle_normals = np.cross(triangles[:, 1] - triangles[:, 0], triangles[:, 2] - triangles[:, 0])
    keep = np.linalg.norm(triangle_normals, axis=1) > 1e-10
    indices = indices[keep]
    if not len(indices):
        raise ValueError('No valid triangles in tile')
    used, remapped = np.unique(indices.flatten(), return_inverse=True)
    # A few authored normals are zero. Derive a normal from visible incident
    # faces for those vertices and preserve the other source normals.
    normals = normals[used]
    missing = np.flatnonzero(np.linalg.norm(normals, axis=1) < 1e-8)
    for index in missing:
        candidates = triangle_normals[keep][(indices == used[index]).any(axis=1)]
        blended = candidates.sum(axis=0)
        normals[index] = blended if np.linalg.norm(blended) > 1e-8 else candidates[0]
    normals /= np.linalg.norm(normals, axis=1, keepdims=True)
    index_dtype = '<u2' if len(used) <= 65536 else '<u4'
    return (local[used].astype('<f4'), normals.astype('<f4'), uv[used].astype('<f4'),
            remapped.astype(index_dtype), texture)


class Scene:
    def __init__(self):
        self.chunks = []
        self.byte_length = 0
        self.views = []
        self.accessors = []
        self.primitives = []
        self.images = []
        self.materials = []
        self.minimum = np.full(3, np.inf)
        self.maximum = np.full(3, -np.inf)
        self.vertices = self.triangles = 0

    def add_view(self, payload, target=None):
        view = {'buffer': 0, 'byteOffset': self.byte_length, 'byteLength': len(payload)}
        if target is not None:
            view['target'] = target
        index = len(self.views)
        self.views.append(view)
        aligned = payload + bytes(-len(payload) % 4)
        self.chunks.append(aligned)
        self.byte_length += len(aligned)
        return index

    def accessor(self, data, kind, component, bounds=False):
        target = 34963 if kind == 'SCALAR' else 34962
        view = self.add_view(data.tobytes(), target)
        index = len(self.accessors)
        values = {'bufferView': view, 'componentType': component, 'count': len(data), 'type': kind}
        if bounds:
            values['min'] = data.min(axis=0).tolist()
            values['max'] = data.max(axis=0).tolist()
        self.accessors.append(values)
        return index

    def add_tile(self, name, geometry):
        position, normal, uv, indices, jpeg = geometry
        texture_index = len(self.images)
        self.images.append({'name': name, 'bufferView': self.add_view(jpeg), 'mimeType': 'image/jpeg'})
        self.materials.append({'name': name, 'extensions': {'KHR_materials_unlit': {}},
                               'pbrMetallicRoughness': {'baseColorTexture': {'index': texture_index}, 'metallicFactor': 0}})
        self.primitives.append({'mode': 4, 'material': texture_index,
                                'attributes': {'POSITION': self.accessor(position, 'VEC3', 5126, bounds=True),
                                               'NORMAL': self.accessor(normal, 'VEC3', 5126),
                                               'TEXCOORD_0': self.accessor(uv, 'VEC2', 5126)},
                                'indices': self.accessor(indices, 'SCALAR', 5123 if indices.itemsize == 2 else 5125)})
        self.minimum = np.minimum(self.minimum, position.min(axis=0))
        self.maximum = np.maximum(self.maximum, position.max(axis=0))
        self.vertices += len(position)
        self.triangles += len(indices) // 3

    def save(self, output, origin):
        gltf = {'asset': {'version': '2.0', 'generator': 'ACT 2020 Belval bounded photomesh export'},
                'scene': 0, 'scenes': [{'nodes': [0]}], 'nodes': [{'mesh': 0, 'name': 'ACT 2020 Belval district'}],
                'meshes': [{'primitives': self.primitives}], 'accessors': self.accessors,
                'buffers': [{'byteLength': self.byte_length}], 'bufferViews': self.views,
                'extensionsUsed': ['KHR_materials_unlit'], 'materials': self.materials, 'images': self.images,
                'samplers': [{'magFilter': 9729, 'minFilter': 9987, 'wrapS': 33071, 'wrapT': 33071}],
                'textures': [{'sampler': 0, 'source': index} for index in range(len(self.images))],
                'extras': {'source': 'Luxembourg ACT 2020 national aerial photomesh', 'license': 'CC0-1.0',
                           'horizontalReference': 'EPSG:2169', 'verticalReference': 'EPSG:9895',
                           'localOriginEastNorthHeightMetres': origin, 'localAxisConvention': 'eastUpSouth',
                           'metresPerUnit': 1.0}}
        data = json.dumps(gltf, separators=(',', ':'), allow_nan=False).encode('utf-8')
        data += b' ' * (-len(data) % 4)
        with output.open('wb') as file:
            file.write(struct.pack('<4sII', b'glTF', 2, 28 + len(data) + self.byte_length))
            file.write(struct.pack('<I4s', len(data), b'JSON'))
            file.write(data)
            file.write(struct.pack('<I4s', self.byte_length, b'BIN\x00'))
            for block in self.chunks:
                file.write(block)


BASE = "https://acts3.geoportail.lu/3d-data/3d-tiles/mesh3D/mesh3D_2020_v2/Cesium/"
BLOCKS = ("Tile-79-57-1-1", "Tile-79-58-1-1", "Tile-80-57-1-1", "Tile-80-58-1-1")
ORIGIN = (64131.0, 63317.0, 300.0)


def fetch(path, relative):
    file = path / relative
    if not file.exists():
        file.parent.mkdir(exist_ok=True, parents=True)
        tmp = file.with_suffix(file.suffix + ".partial")
        subprocess.run(["curl", "--disable", "--fail", "--silent", "--show-error", "--proto", "=https",
                        "--retry", "2", "--max-time", "50", "--max-filesize", "8388608",
                        "--output", str(tmp), BASE + relative], check=True)
        tmp.replace(file)
    if not 0 < file.stat().st_size <= 8388608:
        raise ValueError(f"Unexpected tile size at {file}")
    return {"path": relative, "sha256": sha256(file), "byteSize": file.stat().st_size}


def leaves(tile):
    if tile.get("children"):
        for child in tile["children"]:
            yield from leaves(child)
    else:
        filename = tile["content"]["uri"]
        if not re.fullmatch(r"m-[0-9]{5}\.b3dm", filename):
            raise ValueError(f"Unexpected legacy leaf {filename}")
        yield filename


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cache", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    paths = []
    indexes = []
    for block in BLOCKS:
        index = fetch(args.cache, block + "/tileset.json")
        indexes.append(index)
        root = json.loads((args.cache / index["path"]).read_bytes())["root"]
        paths.extend(block + "/" + file for file in leaves(root))
    paths = sorted(set(paths))
    if len(paths) != 370:
        raise ValueError(f"Expected 370 survey tiles, got {len(paths)}")
    print(f"Preparing {len(paths)} leaf tiles", flush=True)
    with ThreadPoolExecutor(max_workers=5) as pool:
        tiles = list(pool.map(lambda p: fetch(args.cache, p), paths))
    group = TransformerGroup(4978, 9895, always_xy=True)
    transformer = next(item for item in group.transformers if "Inverse of LUREF to WGS 84 (3)" in item.description)
    scene = Scene()
    for tile in tiles:
        path = args.cache / tile["path"]
        src, binary = read_b3dm(path, tile)
        mesh, = src["meshes"].values()
        for part, primitive in enumerate(mesh["primitives"]):
            geometry = local_mesh(src, binary, primitive, transformer, ORIGIN)
            scene.add_tile(f"{path.parent.name}-{path.stem}-{part}", geometry)
    args.output.mkdir(parents=True, exist_ok=True)
    model = args.output / "belval-campus-street.glb"
    scene.save(model, ORIGIN)
    report = {"base": BASE, "source": "Luxembourg ACT summer 2020, CC0 1.0", "origin": ORIGIN,
              "file": model.name, "byteSize": model.stat().st_size, "sha256": sha256(model),
              "triangles": scene.triangles, "vertices": scene.vertices, "tiles": tiles, "indexes": indexes,
              "atlasCount": len(scene.images)}
    (args.output / "street-mesh.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print({k: v for k,v in report.items() if k not in ("tiles", "indexes")}, flush=True)


if __name__ == "__main__":
    main()
