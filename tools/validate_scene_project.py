#!/usr/bin/env python3
"""Validate a v1 scene-project manifest and verify its local asset files."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import sys

from jsonschema import Draft202012Validator
from jsonschema.exceptions import SchemaError


DEFAULT_SCHEMA = Path(__file__).resolve().parents[1] / "schemas" / "scene-project-v1.schema.json"
QUATERNION_TOLERANCE = 1e-6


def unique_keys(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate JSON property {key!r}")
        result[key] = value
    return result


def finite_float(token):
    value = float(token)
    if not math.isfinite(value):
        raise ValueError(f"non-finite JSON number {token!r}")
    return value


def read_json(path):
    with path.open(encoding="utf-8") as stream:
        return json.load(
            stream, object_pairs_hook=unique_keys, parse_float=finite_float,
            parse_constant=finite_float,
        )


def index_by_id(entries, kind):
    result = {}
    for entry in entries:
        identifier = entry["id"]
        if identifier in result:
            raise ValueError(f"duplicate {kind} ID {identifier!r}")
        result[identifier] = entry
    return result


def check_asset(asset, directory):
    relative = asset["path"]
    if "\\" in relative or ":" in relative or any(part in {"", ".", ".."} for part in relative.split("/")):
        raise ValueError(f"asset {asset['id']!r}: expected a portable relative path, got {relative!r}")
    # Check the resolved path as well: a valid relative path can follow a symlink.
    path = (directory / relative).resolve(strict=True)
    if not path.is_relative_to(directory) or not path.is_file():
        raise ValueError(f"asset {asset['id']!r}: {relative!r} must resolve to a file inside the project")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
    if digest.hexdigest() != asset["sha256"]:
        raise ValueError(f"asset {asset['id']!r}: SHA-256 mismatch for {relative!r}")


def check_node(node, nodes, assets):
    label = f"node {node['id']!r}"
    parent = node.get("parentId")
    if parent is not None and parent not in nodes:
        raise ValueError(f"{label}: unknown parent {parent!r}")

    if "assetId" in node:
        asset_id = node["assetId"]
        asset = assets.get(asset_id)
        if asset is None or asset["kind"] != node["type"]:
            raise ValueError(f"{label}: expected a {node['type']} asset at {asset_id!r}")

    if "anchor" in node:
        source = node["anchor"]["sourceNodeId"]
        if source != parent or nodes[parent]["type"] not in {"mesh", "bim"}:
            raise ValueError(f"{label}: anchor source {source!r} must be its mesh or BIM parent")

    transform = node.get("transform", {})
    if "rotation" in transform:
        rotation = transform["rotation"]
        # Reject out-of-range components first, including unbounded JSON integers.
        if any(abs(component) > 1 + QUATERNION_TOLERANCE for component in rotation) or not math.isclose(
            math.hypot(*rotation), 1.0, rel_tol=0.0, abs_tol=QUATERNION_TOLERANCE
        ):
            raise ValueError(f"{label}: rotation quaternion must have unit length")
    if 0 in transform.get("scale", ()):
        raise ValueError(f"{label}: scale components must be nonzero")

    if node["type"] == "line":
        vertices = node["vertices"]
        for index in range(1, len(vertices)):
            if vertices[index] == vertices[index - 1]:
                raise ValueError(f"{label}: coincident vertices at segment {index - 1}")


def check_parent_chains(nodes):
    checked = set()
    for node_id in nodes:
        chain = set()
        current = node_id
        while current is not None and current not in checked:
            if current in chain:
                raise ValueError(f"cycle in node hierarchy at {current!r}")
            chain.add(current)
            current = nodes[current].get("parentId")
        checked.update(chain)


def validate(manifest_path, schema_path):
    schema = read_json(schema_path)
    Draft202012Validator.check_schema(schema)
    project = read_json(manifest_path)
    error = next(Draft202012Validator(schema).iter_errors(project), None)
    if error is not None:
        raise ValueError(f"{error.json_path}: {error.message}")

    assets = index_by_id(project["assets"], "asset")
    nodes = index_by_id(project["nodes"], "node")
    for node in nodes.values():
        check_node(node, nodes, assets)
    check_parent_chains(nodes)
    directory = manifest_path.resolve(strict=True).parent
    for asset in assets.values():
        check_asset(asset, directory)
    return len(assets), len(nodes)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="path to the scene-project JSON file")
    parser.add_argument("--schema", type=Path, default=DEFAULT_SCHEMA, help="path to the v1 schema")
    args = parser.parse_args()
    try:
        asset_count, node_count = validate(args.manifest, args.schema)
    except (ValueError, OSError, RuntimeError, SchemaError) as error:
        print(f"{args.manifest}: {error}", file=sys.stderr)
        return 1
    print(f"Valid scene project: {asset_count} assets, {node_count} nodes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
