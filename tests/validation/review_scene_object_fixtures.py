"""Portable fixtures for native review object and command replays."""

import base64
from hashlib import sha256
import json
import struct


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def fingerprint(path):
    contents = path.read_bytes()
    return {"sha256": sha256(contents).hexdigest(), "byteSize": len(contents)}


def fixture_gltf(path, name, half_extent, color, translation):
    # A self-contained, two-triangle unlit badge gives a well-defined viewport
    # sample while making a rewritten or separately imported asset detectable.
    h = half_extent
    positions = [(-h, -h, 0), (h, -h, 0), (h, h, 0), (-h, h, 0)]
    data = b"".join(struct.pack("<3f", *position) for position in positions)
    data += struct.pack("<6H", 0, 1, 2, 0, 2, 3)
    encoded = base64.b64encode(data).decode("ascii")
    write_json(path, {
        "asset": {"version": "2.0", "generator": "Authored object viewport fixture"},
        "extensionsUsed": ["KHR_materials_unlit"],
        "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"name": name, "mesh": 0, "translation": translation}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]}],
        "materials": [{
            "doubleSided": True, "extensions": {"KHR_materials_unlit": {}},
            "pbrMetallicRoughness": {"baseColorFactor": [*color, 1.0], "metallicFactor": 0, "roughnessFactor": 1},
        }],
        "buffers": [{"uri": "data:application/octet-stream;base64," + encoded, "byteLength": len(data)}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": 48, "target": 34962},
            {"buffer": 0, "byteOffset": 48, "byteLength": 12, "target": 34963},
        ],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
             "min": [-h, -h, 0], "max": [h, h, 0]},
            {"bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR"},
        ],
    })
