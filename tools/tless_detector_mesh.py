"""Read official T-LESS CAD polygon files and build a labelled glTF capture scene."""

import json
from pathlib import Path

import numpy as np


_PLY_TYPES = {"char": "i1", "uchar": "u1", "short": "i2", "ushort": "u2", "int": "i4", "uint": "u4",
              "float": "f4", "double": "f8", "int8": "i1", "uint8": "u1", "int16": "i2", "uint16": "u2",
              "int32": "i4", "uint32": "u4", "float32": "f4", "float64": "f8"}


def _read(stream, count):
    payload = stream.read(count)
    if len(payload) != count:
        raise ValueError("truncated PLY mesh")
    return payload


def _line(stream):
    line = stream.readline(4097)
    if not line or len(line) > 4096:
        raise ValueError("missing or oversized PLY line")
    return line.decode("ascii").split()


def _header(stream):
    if _line(stream) != ["ply"]:
        raise ValueError("expected a PLY CAD mesh")
    format_row = _line(stream)
    if format_row not in (["format", "ascii", "1.0"], ["format", "binary_little_endian", "1.0"],
                          ["format", "binary_big_endian", "1.0"]):
        raise ValueError("unsupported PLY storage format")
    elements = {}
    properties = None
    for _ in range(128):
        row = _line(stream)
        if row == ["end_header"]:
            break
        if not row or row[0] in ("comment", "obj_info"):
            continue
        if len(row) == 3 and row[0] == "element" and row[1] not in elements:
            count = int(row[2])
            if not 1 <= count <= 2_000_000:
                raise ValueError("invalid PLY mesh element count")
            properties = []
            elements[row[1]] = (count, properties)
        elif row[0] == "property" and properties is not None:
            properties.append(row[1:])
        else:
            raise ValueError("invalid PLY mesh header")
    else:
        raise ValueError("oversized PLY mesh header")
    if list(elements) != ["vertex", "face"]:
        raise ValueError("expected PLY vertex and face elements in storage order")
    return format_row[1], elements["vertex"], elements["face"]


def _triangulate(polygons, vertex_count):
    triangles = []
    for polygon in polygons:
        if len(polygon) < 3 or min(polygon) < 0 or max(polygon) >= vertex_count:
            raise ValueError("PLY face has invalid vertex indices")
        triangles.extend((polygon[0], a, b) for a, b in zip(polygon[1:], polygon[2:]))
    return np.asarray(triangles, dtype=np.int64)


def _read_mesh(stream):
    storage, (vertex_count, vertex_properties), (face_count, face_properties) = _header(stream)
    if any(len(prop) != 2 or prop[0] not in _PLY_TYPES for prop in vertex_properties):
        raise ValueError("unsupported PLY vertex properties")
    names = [name for _, name in vertex_properties]
    if len(names) != len(set(names)) or not {"x", "y", "z"} <= set(names):
        raise ValueError("PLY vertices must have unique x, y and z coordinates")
    if len(face_properties) != 1 or len(face_properties[0]) != 4:
        raise ValueError("expected a single PLY face index list")
    list_marker, count_type, index_type, field = face_properties[0]
    if (list_marker != "list" or field not in ("vertex_indices", "vertex_index") or
            any(_PLY_TYPES.get(kind, "")[0:1] not in ("u", "i") for kind in (count_type, index_type))):
        raise ValueError("unsupported PLY face index format")

    if storage == "ascii":
        coordinates = [names.index(axis) for axis in ("x", "y", "z")]
        vertices = np.empty((vertex_count, 3), dtype=np.float64)
        for i in range(vertex_count):
            row = _line(stream)
            if len(row) != len(names):
                raise ValueError("invalid PLY vertex row")
            vertices[i] = [float(row[axis]) for axis in coordinates]

        def polygons():
            for _ in range(face_count):
                row = _line(stream)
                if not row or int(row[0]) != len(row) - 1:
                    raise ValueError("invalid PLY face row")
                yield [int(index) for index in row[1:]]
    else:
        order = "<" if storage == "binary_little_endian" else ">"
        vertex_dtype = np.dtype([(name, order + _PLY_TYPES[kind]) for kind, name in vertex_properties])
        packed = np.frombuffer(_read(stream, vertex_count * vertex_dtype.itemsize), dtype=vertex_dtype)
        vertices = np.column_stack([packed[name] for name in ("x", "y", "z")]).astype(np.float64)
        count_dtype = np.dtype(order + _PLY_TYPES[count_type])
        index_dtype = np.dtype(order + _PLY_TYPES[index_type])

        def polygons():
            for _ in range(face_count):
                size = int(np.frombuffer(_read(stream, count_dtype.itemsize), dtype=count_dtype)[0])
                if not 3 <= size <= 1024:
                    raise ValueError("invalid PLY polygon size")
                yield np.frombuffer(_read(stream, size * index_dtype.itemsize), dtype=index_dtype).tolist()

    if not np.isfinite(vertices).all():
        raise ValueError("PLY mesh contains nonfinite coordinates")
    return vertices[_triangulate(polygons(), vertex_count)]


def load_cad(path: Path) -> np.ndarray:
    """Return triangles in metres in glTF Y-up, centred in their bounding box."""
    try:
        with path.open("rb") as stream:
            triangles = _read_mesh(stream)
        triangles = triangles[..., [0, 2, 1]] * (0.001, 0.001, -0.001)
        vertices = triangles.reshape(-1, 3)
        low, high = vertices.min(axis=0), vertices.max(axis=0)
        if not 0 < float(max(high - low)) <= 2:
            raise ValueError("expected a T-LESS CAD part measured in millimetres")
        return triangles - (low + high) / 2
    except (OSError, ValueError) as error:
        raise ValueError(f"{path}: {error}") from error


def cube_triangles():
    corners = np.array([[-.5, -.5, -.5], [.5, -.5, -.5], [.5, .5, -.5], [-.5, .5, -.5],
                        [-.5, -.5, .5], [.5, -.5, .5], [.5, .5, .5], [-.5, .5, .5]])
    quads = [(0, 3, 2, 1), (4, 5, 6, 7), (0, 4, 7, 3), (1, 2, 6, 5), (0, 1, 5, 4), (3, 7, 6, 2)]
    return corners[np.asarray([(i, j, k) for a, b, c, d in quads for i, j, k in ((a, b, c), (a, c, d))])]


class Scene:
    def __init__(self):
        self.data = bytearray()
        self.views = []
        self.accessors = []
        self.nodes = []
        self.meshes = []
        self.materials = []
        self._variants = {}

    def _accessor(self, values, *, component=5126, kind="VEC3", bounds=False):
        start = len(self.data)
        self.data += values.tobytes()
        self.views.append({"buffer": 0, "byteOffset": start, "byteLength": len(self.data) - start})
        record = {"bufferView": len(self.views) - 1, "componentType": component, "count": len(values), "type": kind}
        if bounds:
            record.update({"min": values.min(axis=0).tolist(), "max": values.max(axis=0).tolist()})
        self.accessors.append(record)
        return len(self.accessors) - 1

    def geometry(self, triangles):
        normals = np.cross(triangles[:, 1] - triangles[:, 0], triangles[:, 2] - triangles[:, 0])
        lengths = np.linalg.norm(normals, axis=1)
        valid = lengths > 1e-16
        if not valid.any():
            raise ValueError("CAD mesh has no non-degenerate triangles")
        positions = triangles[valid].reshape(-1, 3).astype("<f4")
        normals = np.repeat(normals[valid] / lengths[valid, None], 3, axis=0).astype("<f4")
        return (self._accessor(positions, bounds=True), self._accessor(normals),
                self._accessor(np.arange(len(positions), dtype="<u4"), component=5125, kind="SCALAR"))

    def material(self, name, color, roughness=.65, metallic=0):
        self.materials.append({"name": name, "pbrMetallicRoughness": {
            "baseColorFactor": [*color, 1], "roughnessFactor": roughness, "metallicFactor": metallic}})
        return len(self.materials) - 1

    def node(self, name, geometry, material, translation, scale=(1, 1, 1), yaw=0):
        key = geometry, material
        if key not in self._variants:
            position, normal, indices = geometry
            self._variants[key] = len(self.meshes)
            self.meshes.append({"primitives": [{"attributes": {"POSITION": position, "NORMAL": normal},
                                                "indices": indices, "material": material}]})
        node = {"name": name, "mesh": self._variants[key], "translation": list(map(float, translation)),
                "scale": list(map(float, scale)), "rotation": [0, float(np.sin(yaw / 2)), 0, float(np.cos(yaw / 2))]}
        self.nodes.append(node)
        return len(self.nodes) - 1

    def write(self, path: Path):
        binary = path.with_suffix(".bin")
        binary.write_bytes(self.data)
        document = {"asset": {"version": "2.0", "generator": "Container T-LESS CAD benchmark"}, "scene": 0,
                    "scenes": [{"nodes": list(range(len(self.nodes)))}], "nodes": self.nodes, "meshes": self.meshes,
                    "materials": self.materials, "buffers": [{"byteLength": len(self.data), "uri": binary.name}],
                    "bufferViews": self.views, "accessors": self.accessors}
        path.write_text(json.dumps(document, indent=2, allow_nan=False) + "\n", encoding="utf-8", newline="\n")
        return binary
