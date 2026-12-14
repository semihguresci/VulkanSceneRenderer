"""Validate the GPU timing A2UI fixture against local upstream schemas.
Requires jsonschema >= 4.18 and its referencing dependency.
"""

import argparse
import hashlib
import json
from pathlib import Path
from urllib.parse import urljoin

from jsonschema import Draft202012Validator, ValidationError
from referencing import Registry, Resource


UPSTREAM = "36725eee042da90c526f469f94246f96e16fdc35"
FIXTURE = Path(__file__).resolve().parents[1] / "fixtures/a2ui/gpu-timing.jsonl"
PINNED = {
    "specification/v1_0/json/agent_to_renderer.json": "2f575f783fdda0e4d175fe5d331661655e4a4901613262322792dae7e823761d",
    "specification/v1_0/json/common_types.json": "c4e78305be1de73eecb37f8179ba169730250611703683af291b18135a6430dc",
    "catalogs/basic/v1/catalog.json": "d4ce11f8fff2da8d5fd0b2793db524f6aa7eef541eefb6fe2b71f0efc17cbfa9",
}


def read_pinned(checkout, name):
    # Normalize checkout line endings before comparing to the upstream file.
    data = (checkout / name).read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(data).hexdigest() != PINNED[name]:
        raise ValueError(f"{name} differs from the schema pinned at {UPSTREAM}")
    return json.loads(data)


def verify(checkout, fixture):
    wire = read_pinned(checkout, "specification/v1_0/json/agent_to_renderer.json")
    common = read_pinned(checkout, "specification/v1_0/json/common_types.json")
    catalog = read_pinned(checkout, "catalogs/basic/v1/catalog.json")

    # The wire schema resolves catalog.json against the negotiated surface catalog.
    # The Basic Catalog references common_types.json relative to its own ID.
    resources = {
        wire["$id"]: wire,
        common["$id"]: common,
        catalog["$id"]: catalog,
        urljoin(wire["$id"], "catalog.json"): catalog,
        urljoin(catalog["$id"], "common_types.json"): common,
    }
    registry = Registry().with_resources(
        (uri, Resource.from_contents(schema)) for uri, schema in resources.items()
    )
    validator = Draft202012Validator(wire, registry=registry)
    messages = [json.loads(line) for line in fixture.read_text(encoding="utf-8").splitlines()]
    for message in messages:
        validator.validate(message)

    create, draw, update = messages
    surface = create["createSurface"]
    tree = draw["updateComponents"]
    patch = update["updateDataModel"]
    if surface["catalogId"] != catalog["catalogId"] or not (
        surface["surfaceId"] == tree["surfaceId"] == patch["surfaceId"]
    ):
        raise ValueError("expected one surface using the v1 Basic Catalog")

    components = {component["id"]: component for component in tree["components"]}
    if len(tree["components"]) != 3 or set(components) != {"root", "title", "sample"}:
        raise ValueError("expected three distinct component IDs")
    root = components["root"]
    if root["component"] != "Column" or root["children"] != ["title", "sample"]:
        raise ValueError("invalid root or child references")
    if components["title"]["text"] != "GPU frame time (synthetic fixture)":
        raise ValueError("the title must identify the synthetic measurement")
    binding = components["sample"]["text"]["@path"]
    if binding != "/timing/gpuFrameTime" or patch["path"] != binding:
        raise ValueError("the update does not target the displayed data binding")
    if surface["dataModel"]["timing"]["gpuFrameTime"] != "8.40 ms" or patch["value"] != "7.60 ms":
        raise ValueError("unexpected GPU timing fixture values")

    components["title"]["unknownFixtureProperty"] = True
    if validator.is_valid(draw):
        raise ValueError("the negative control passed; unknown component properties must fail")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, help=f"local a2ui-project/a2ui checkout at {UPSTREAM}")
    parser.add_argument("--fixture", type=Path, default=FIXTURE, help="alternative JSONL fixture")
    args = parser.parse_args()
    try:
        verify(args.checkout, args.fixture)
    except (OSError, ValueError, KeyError, TypeError, ValidationError) as error:
        parser.exit(1, f"Invalid A2UI fixture or schema input: {error}\n")
    print("Valid: 3 A2UI 1.0 messages, 3 catalog components, synthetic timing 8.40 ms -> 7.60 ms.")
