"""Encode a tessellated STEP assembly as a self-contained glTF 2.0 binary."""

from __future__ import annotations

from array import array
from dataclasses import dataclass, field
from hashlib import sha256
import json
import math
import re
import struct
import sys
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from mechanical_step_data import StepAssembly, StepPart, StepPrimitive

_Point = tuple[float, float, float]
_Color = tuple[float, float, float, float]
_Bounds = tuple[_Point, _Point]
_Matrix = tuple[float, ...]

_MM_TO_M = 0.001
_U32_MAX = (1 << 32) - 1
_FLOAT32_MAX = float.fromhex("0x1.fffffep+127")
_DEFAULT_COLOR = (0.7, 0.7, 0.7, 1.0)
_AFFINE_ROW = (0.0, 0.0, 0.0, 1.0)
_IDENTITY = (1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
             0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0)
_AXIS_ORDER = (0, 2, 1)
_AXIS_SIGN = (1.0, 1.0, -1.0)


def _numbers(values, size: int, what: str) -> tuple[float, ...]:
    try:
        result = tuple(map(float, values))
    except (TypeError, ValueError, OverflowError) as error:
        raise ValueError(f"{what} requires {size} finite numbers") from error
    if len(result) != size or not all(map(math.isfinite, result)):
        raise ValueError(f"{what} requires {size} finite numbers")
    return result


def _within_float32(values, what: str) -> None:
    if any(not math.isfinite(value) or abs(value) > _FLOAT32_MAX for value in values):
        raise ValueError(f"{what} exceeds the float32 coordinate range")


def _axis(x: float, y: float, z: float) -> _Point:
    # A proper rotation from right-handed STEP Z-up to glTF Y-up.
    return x, z, -y


def _unit_vector(values, what: str) -> _Point:
    x, y, z = values
    scale = max(abs(x), abs(y), abs(z))
    if scale == 0:
        raise ValueError(f"{what} has zero length")
    x, y, z = x / scale, y / scale, z / scale
    length = math.hypot(x, y, z)
    return x / length, y / length, z / length


def _color(values, what: str) -> _Color | None:
    if values is None:
        return None
    rgba = _numbers(values, 4, what)
    if any(value < 0 or value > 1 for value in rgba):
        raise ValueError(f"{what} must be in [0, 1]")
    return rgba


def _placement(values, what: str) -> _Matrix:
    source = _numbers(values, 16, what)
    if source[3::4] != _AFFINE_ROW:
        raise ValueError(f"{what} must be affine")
    basis = [_unit_vector(source[4 * column:4 * column + 3], what) for column in range(3)]
    for first, second in ((0, 1), (0, 2), (1, 2)):
        if abs(sum(a * b for a, b in zip(basis[first], basis[second]))) > 1e-6:
            raise ValueError(f"{what} contains shear that glTF cannot encode")
    # C * T * C^-1, with C applying the axis change and millimetre scale.
    result = tuple(
        _AXIS_SIGN[column] * _AXIS_SIGN[row] * source[4 * _AXIS_ORDER[column] + _AXIS_ORDER[row]]
        if row < 3 else 0.0
        for column in range(3) for row in range(4)
    ) + tuple(value * _MM_TO_M for value in _axis(*source[12:15])) + (1.0,)
    _within_float32(result, what)
    return result


def _multiply(parent: _Matrix, local: _Matrix) -> _Matrix:
    return tuple(
        sum(parent[4 * index + row] * local[4 * column + index] for index in range(4))
        for column in range(4) for row in range(4)
    )


def _check_world_bounds(world: _Matrix, bounds: _Bounds, what: str) -> None:
    low, high = bounds
    for row in range(3):
        extrema = [sorted((world[4 * column + row] * low[column], world[4 * column + row] * high[column]))
                   for column in range(3)]
        _within_float32((world[12 + row] + sum(axis[0] for axis in extrema),
                         world[12 + row] + sum(axis[1] for axis in extrema)), what)


def _part_id(source_sha256: str, part_key: str) -> str:
    key_digest = sha256(part_key.encode("utf-8")).hexdigest()
    return f"step:{source_sha256}:{key_digest}"


@dataclass
class _PartGeometry:
    primitives: list[dict]
    colors: tuple[_Color, ...]
    bounds: _Bounds
    variants: dict[tuple[_Color, ...], int] = field(default_factory=dict)


class _Glb:
    def __init__(self, source_sha256: str, source_units: list[str]):
        self.document = {
            "asset": {
                "version": "2.0",
                "generator": "VulkanSceneRenderer mechanical STEP converter",
                "extras": {"sourceSha256": source_sha256, "sourceUnits": source_units, "outputUnits": "metres"},
            },
            "scene": 0,
            "scenes": [{"nodes": []}],
            "nodes": [],
            "meshes": [],
            "materials": [],
            "accessors": [],
            "bufferViews": [],
        }
        self.binary = bytearray()
        self.materials: dict[_Color, int] = {}

    def _check_capacity(self, count: int, element_bytes: int) -> None:
        start = (len(self.binary) + 3) & ~3
        if start + count * element_bytes > _U32_MAX:
            raise ValueError("STEP geometry exceeds the GLB binary size limit")

    def _accessor(self, data: array, count: int, component_type: int, shape: str,
                  target: int, bounds: _Bounds | None = None) -> int:
        if sys.byteorder != "little":
            data.byteswap()
        self.binary.extend(b"\0" * (-len(self.binary) % 4))
        views = self.document["bufferViews"]
        accessors = self.document["accessors"]
        accessor = {"bufferView": len(views), "componentType": component_type, "count": count, "type": shape}
        if bounds is not None:
            accessor["min"], accessor["max"] = bounds
        views.append({"buffer": 0, "byteOffset": len(self.binary),
                      "byteLength": len(data) * data.itemsize, "target": target})
        self.binary.extend(memoryview(data).cast("B"))
        accessors.append(accessor)
        return len(accessors) - 1

    def _vectors(self, values, *, normal: bool, what: str) -> tuple[int, _Bounds | None]:
        self._check_capacity(len(values), 12)
        data = array("f")
        if data.itemsize != 4:
            raise ValueError("This Python platform does not expose 32-bit float arrays")
        low = [math.inf] * 3
        high = [-math.inf] * 3
        for value in values:
            converted = _axis(*_numbers(value, 3, what))
            if normal:
                data.extend(_unit_vector(converted, what))
            else:
                point = tuple(component * _MM_TO_M for component in converted)
                _within_float32(point, what)
                data.extend(point)
                # Accessor bounds describe the float32 values in the buffer.
                for axis in range(3):
                    component = data[len(data) - 3 + axis]
                    low[axis] = min(low[axis], component)
                    high[axis] = max(high[axis], component)
        bounds = None if normal else (tuple(low), tuple(high))
        return self._accessor(data, len(values), 5126, "VEC3", 34962, bounds), bounds

    def _indices(self, values: list[int], vertex_count: int, what: str) -> int:
        if not values or len(values) % 3:
            raise ValueError(f"{what} requires a nonempty triangle index list")
        largest = 0
        for value in values:
            if type(value) is not int or not 0 <= value < min(vertex_count, _U32_MAX):
                raise ValueError(f"{what} has a vertex index outside the position array or the glTF index range")
            largest = max(largest, value)
        # The maximum value of an index component type is reserved for restart.
        narrow = largest < 65535
        component_size = 2 if narrow else 4
        self._check_capacity(len(values), component_size)
        data = array("H" if narrow else "I", values)
        if data.itemsize != component_size:
            raise ValueError("This Python platform does not expose the required index component size")
        return self._accessor(data, len(values), 5123 if narrow else 5125, "SCALAR", 34963)

    def primitive(self, item: StepPrimitive, what: str) -> tuple[dict, _Color, _Bounds]:
        if len(item.positions) < 3:
            raise ValueError(f"{what} requires at least three positions")
        indices = self._indices(item.indices, len(item.positions), what)
        position, bounds = self._vectors(item.positions, normal=False, what=f"{what} position")
        attributes = {"POSITION": position}
        if item.normals is not None:
            if len(item.normals) != len(item.positions):
                raise ValueError(f"{what} normal count must match its position count")
            attributes["NORMAL"], _ = self._vectors(item.normals, normal=True, what=f"{what} normal")
        return {"attributes": attributes, "indices": indices, "mode": 4}, (
            _color(item.color, f"{what} color") or _DEFAULT_COLOR), bounds

    def material(self, rgba: _Color) -> int:
        if rgba not in self.materials:
            material = {"pbrMetallicRoughness": {
                "baseColorFactor": rgba, "metallicFactor": 0.0, "roughnessFactor": 0.65,
            }}
            if rgba[3] < 1.0:
                material["alphaMode"] = "BLEND"
            self.materials[rgba] = len(self.document["materials"])
            self.document["materials"].append(material)
        return self.materials[rgba]

    def mesh(self, part: StepPart, part_id: str, geometry: _PartGeometry, color: _Color | None) -> int:
        colors = geometry.colors if color is None else (color,) * len(geometry.primitives)
        if colors not in geometry.variants:
            meshes = self.document["meshes"]
            primitives = [dict(primitive, material=self.material(rgba))
                          for primitive, rgba in zip(geometry.primitives, colors, strict=True)]
            geometry.variants[colors] = len(meshes)
            meshes.append({"name": part.name, "primitives": primitives,
                           "extras": {"partId": part_id, "partKey": part.key, "sourceEntity": part.source_entity}})
        return geometry.variants[colors]

    def finish(self) -> bytes:
        self.document["buffers"] = [{"byteLength": len(self.binary)}]
        encoded = json.dumps(self.document, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode("utf-8")
        encoded += b" " * (-len(encoded) % 4)
        bin_length = (len(self.binary) + 3) & ~3
        total = 12 + 8 + len(encoded) + 8 + bin_length
        if total > _U32_MAX:
            raise ValueError("STEP assembly exceeds the total GLB size limit")
        return b"".join((struct.pack("<4sII", b"glTF", 2, total),
                         struct.pack("<I4s", len(encoded), b"JSON"), encoded,
                         struct.pack("<I4s", bin_length, b"BIN\0"), self.binary,
                         b"\0" * (bin_length - len(self.binary))))


def _require_key(value: str, what: str) -> None:
    if not isinstance(value, str) or not value:
        raise ValueError(f"{what} requires a nonempty identity key")


def _require_source_entity(value: int | None, what: str) -> None:
    if value is not None and (type(value) is not int or value < 1):
        raise ValueError(f"{what} has an invalid STEP entity number")


def build_glb(assembly: StepAssembly, source_sha256: str) -> tuple[bytes, dict]:
    """Return portable GLB bytes and report rows for parts and all scene occurrences.

    The adapter supplies right-handed Z-up geometry and placements in mm and
    linear RGBA colors. The nearest occurrence color overrides the part's
    primitive colors. Material variants share position, normal and index data.
    Only referenced parts are written. Mesh and node indices in the report
    refer to the corresponding arrays in the output GLB.
    """
    if not isinstance(source_sha256, str) or not re.fullmatch(r"[0-9a-f]{64}", source_sha256):
        raise ValueError("A lowercase SHA-256 source digest is required")
    if not assembly.roots:
        raise ValueError("STEP assembly has no root occurrences")

    output = _Glb(source_sha256, list(assembly.source_units))
    nodes = output.document["nodes"]
    roots = output.document["scenes"][0]["nodes"]
    geometry_by_part: dict[str, _PartGeometry] = {}
    parts: dict[str, dict] = {}
    occurrences = []
    seen_keys: set[str] = set()
    pending = [(node, None, _IDENTITY, None) for node in reversed(assembly.roots)]
    while pending:
        source, parent, parent_world, parent_color = pending.pop()
        _require_key(source.key, "STEP occurrence")
        if source.key in seen_keys:
            raise ValueError(f"Duplicate or cyclic STEP occurrence {source.key!r}")
        seen_keys.add(source.key)
        what = f"STEP occurrence {source.key!r}"
        _require_source_entity(source.source_entity, what)
        local = _placement(source.transform, f"{what} placement")
        world = local if parent is None else _multiply(parent_world, local)
        _within_float32(world, f"{what} world placement")
        color = _color(source.color, f"{what} color")
        if color is None:
            color = parent_color

        node_index = len(nodes)
        extras = {"occurrenceKey": source.key, "sourceLabel": source.source_label,
                  "sourceEntity": source.source_entity}
        node = {"name": source.name, "matrix": local, "extras": extras}
        nodes.append(node)
        if parent is None:
            roots.append(node_index)
        else:
            nodes[parent].setdefault("children", []).append(node_index)
        mesh_index = None
        part_id = None
        if source.part_key is not None:
            _require_key(source.part_key, what)
            part = assembly.parts.get(source.part_key)
            if part is None or part.key != source.part_key:
                raise ValueError(f"{what} references an unknown or mismatched part {source.part_key!r}")
            part_id = _part_id(source_sha256, part.key)
            if part.key not in geometry_by_part:
                _require_source_entity(part.source_entity, f"STEP part {part.key!r}")
                if not part.primitives:
                    raise ValueError(f"STEP part {part.key!r} has no tessellated primitives")
                primitives, colors, bounds = zip(*(output.primitive(
                    primitive, f"STEP part {part.key!r} primitive {index}")
                    for index, primitive in enumerate(part.primitives)), strict=True)
                low = tuple(min(bound[0][axis] for bound in bounds) for axis in range(3))
                high = tuple(max(bound[1][axis] for bound in bounds) for axis in range(3))
                geometry_by_part[part.key] = _PartGeometry(list(primitives), colors, (low, high))
                parts[part.key] = {"partKey": part.key, "partId": part_id, "name": part.name,
                                   "sourceEntity": part.source_entity, "meshIndices": [],
                                   "primitiveCount": len(part.primitives),
                                   "triangleCount": sum(len(item.indices) // 3 for item in part.primitives)}
            geometry = geometry_by_part[part.key]
            _check_world_bounds(world, geometry.bounds, f"{what} world bounds")
            mesh_index = output.mesh(part, part_id, geometry, color)
            node["mesh"] = mesh_index
            extras.update(partId=part_id, partKey=part.key)

        occurrences.append({
            **extras, "name": source.name, "parentOccurrenceKey": None if parent is None else occurrences[parent]["occurrenceKey"],
            "partKey": source.part_key, "partId": part_id, "nodeIndex": node_index, "meshIndex": mesh_index,
        })
        pending.extend((child, node_index, world, color) for child in reversed(source.children))

    if not parts:
        raise ValueError("STEP assembly has no tessellated parts")
    for part_key, report_part in parts.items():
        report_part["meshIndices"] = list(geometry_by_part[part_key].variants.values())
    return output.finish(), {"parts": list(parts.values()), "occurrences": occurrences}
