#!/usr/bin/env python3
"""Verify the frozen A2UI wire schemas, editor catalog, and offline replay fixtures."""

import copy
import hashlib
import json
import re
import sys
from pathlib import Path

try:
    from jsonschema import Draft202012Validator
    from referencing import Registry, Resource
except ImportError:
    sys.exit("Install jsonschema 4.18 or newer to run the offline A2UI schema regression.")


FIXTURES = Path(__file__).resolve().parents[1] / "fixtures" / "a2ui"
REVISION = "36725eee042da90c526f469f94246f96e16fdc35"
UPSTREAM_SCHEMA_ROOT = "https://a2ui.org/specification/v1_0/"
CATALOG_ID = "https://vulkanscenerenderer.dev/a2ui/catalogs/editor/v1/catalog.json"
COMPONENTS = {"Text", "Row", "Column", "Value", "Select", "Button"}
VENDORED_SCHEMAS = {
    "agent_to_renderer.json",
    "catalog_definition.json",
    "common_types.json",
    "renderer_capabilities.json",
    "renderer_to_agent.json",
}


def load_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def frozen_schemas():
    directory = FIXTURES / "upstream"
    pin = load_json(directory / "pin.json")
    check(pin["revision"] == REVISION and pin["license"] == "Apache-2.0"
          and pin["protocolVersion"] == "1.0", "Unexpected upstream source pin")
    check(pin["repository"] == "https://github.com/a2ui-project/A2UI", "Unexpected upstream repository")
    names = [entry["file"] for entry in pin["files"]]
    check(len(names) == len(set(names)) and set(names) == VENDORED_SCHEMAS | {"LICENSE"},
          "Unexpected upstream asset set")
    schemas = {}
    for entry in pin["files"]:
        name = entry["file"]
        expected_path = "LICENSE" if name == "LICENSE" else f"specification/v1_0/json/{name}"
        check(entry["upstreamPath"] == expected_path, f"{name}: unexpected upstream path")
        raw = (directory / name).read_bytes()
        check(hashlib.sha256(raw).hexdigest() == entry["sha256"], f"{name}: SHA-256 mismatch")
        blob = f"blob {len(raw)}\0".encode("ascii") + raw
        check(hashlib.sha1(blob).hexdigest() == entry["gitBlob"], f"{name}: upstream Git blob mismatch")
        if name != "LICENSE":
            schema = json.loads(raw)
            check(schema["$id"] == UPSTREAM_SCHEMA_ROOT + name, f"{name}: unexpected schema ID")
            # The pinned extension-name schema uses ECMAScript Unicode
            # property escapes, which the Python regex format checker rejects.
            # The editor profile does not use extension-bearing messages.
            Draft202012Validator.check_schema(schema, format_checker=None)
            schemas[name] = schema
    return schemas


def create_validators():
    schemas = frozen_schemas()
    catalog = load_json(FIXTURES / "editor-catalog.json")
    # The upstream templates resolve catalog.json relative to their published
    # schema IDs. Register that alias locally alongside the app-owned ID.
    by_id = {schema["$id"]: schema for schema in schemas.values()}
    by_id[CATALOG_ID] = catalog
    by_id[UPSTREAM_SCHEMA_ROOT + "catalog.json"] = catalog
    registry = Registry().with_resources(
        (identifier, Resource.from_contents(schema)) for identifier, schema in by_id.items()
    )
    validators = {
        name: Draft202012Validator(schema, registry=registry) for name, schema in schemas.items()
    }
    validators["catalog_definition.json"].validate(catalog)
    check(catalog["catalogId"] == catalog["$id"] == CATALOG_ID and
          catalog["protocolVersion"] == "1.0", "Unexpected editor catalog identity")
    check(set(catalog["components"]) == COMPONENTS, "Unexpected supported component family")
    check(set(catalog["functions"]) == {"refreshGpuTimings"}, "Unexpected supported action set")
    action = catalog["functions"]["refreshGpuTimings"]
    check(action["requiresUserActivation"] is True and action["allowedCallers"] == "rendererOnly"
          and action["returnType"] == "void", "Refresh capabilities changed")
    advertised = load_json(FIXTURES / "renderer-capabilities.json")
    validators["renderer_capabilities.json"].validate(advertised)
    check(advertised == {"1.0": {"supportedCatalogIds": [CATALOG_ID]}},
          "Capabilities must advertise exactly the versioned app catalog")
    return validators["agent_to_renderer.json"]


class FixtureRejection(ValueError):
    def __init__(self, category, detail):
        super().__init__(detail)
        self.category = category


def check_tree(components):
    visited = set()
    visiting = set()

    def visit(identifier):
        if identifier in visiting or identifier not in components:
            raise FixtureRejection("invalid-state", f"Missing or cyclic component {identifier}")
        if identifier in visited:
            return
        visiting.add(identifier)
        for child in components[identifier].get("children", []):
            visit(child)
        visiting.remove(identifier)
        visited.add(identifier)

    visit("root")


def update_data_model(model, payload):
    path = payload.get("path", "/")
    value = copy.deepcopy(payload["value"])
    if path == "/":
        if not isinstance(value, dict):
            raise FixtureRejection("invalid-state", "Root update must be an object")
        if "host" in value:
            raise FixtureRejection("read-only", "Root update supplies the host namespace")
        return value

    if re.fullmatch(r"/(?:[^/~]|~[01])+(?:/(?:[^/~]|~[01])+)*", path) is None:
        raise FixtureRejection("invalid-state", "Invalid model path")
    tokens = [token.replace("~1", "/").replace("~0", "~") for token in path[1:].split("/")]
    if tokens[0] == "host":
        raise FixtureRejection("read-only", "Cannot modify host values")
    parent = model
    for key in tokens[:-1]:
        parent = parent.setdefault(key, {})
        if not isinstance(parent, dict):
            raise FixtureRejection("invalid-state", "Model path crosses a value")
    if value is None:
        parent.pop(tokens[-1], None)
    else:
        parent[tokens[-1]] = value
    return model


def apply_fixture(surfaces, message, validator):
    error = next(validator.iter_errors(message), None)
    if error is not None:
        raise FixtureRejection("schema", error.message)
    operation = next(key for key in message if key != "version")
    payload = message[operation]
    if operation not in {"createSurface", "updateComponents", "updateDataModel", "deleteSurface"}:
        raise FixtureRejection("unsupported-operation", operation)
    identifier = payload["surfaceId"]
    if operation == "createSurface":
        if payload.get("catalogId") != CATALOG_ID:
            raise FixtureRejection("unknown-catalog", "Only the editor catalog is available")
        if identifier in surfaces:
            raise FixtureRejection("invalid-state", "Surface already exists")
        model = update_data_model({}, {"value": payload.get("dataModel", {})})
        components = {component["id"]: component for component in payload.get("components", [])}
        if components:
            check_tree(components)
        surfaces[identifier] = {"dataModel": model, "components": components}
    elif identifier not in surfaces:
        raise FixtureRejection("invalid-state", "Surface does not exist")
    elif operation == "deleteSurface":
        del surfaces[identifier]
    elif operation == "updateComponents":
        surface = surfaces[identifier]
        components = surface["components"].copy()
        components.update((component["id"], component) for component in payload["components"])
        check_tree(components)
        surface["components"] = components
    else:
        surface = surfaces[identifier]
        surface["dataModel"] = update_data_model(copy.deepcopy(surface["dataModel"]), payload)


def check_replay(messages, validator):
    surfaces = {}
    prior_states = [copy.deepcopy(surfaces)]
    for number, message in enumerate(messages, 1):
        try:
            apply_fixture(surfaces, message, validator)
        except FixtureRejection as exc:
            raise AssertionError(f"Positive fixture line {number}: {exc.category}: {exc}") from exc
        prior_states.append(copy.deepcopy(surfaces))

    original = prior_states[2]["timings"]
    check({entry["component"] for entry in original["components"].values()} == COMPONENTS,
          "Positive fixture must exercise each component type")
    check(original["components"]["hostValue"]["value"] == {"@path": "/host/gpuPassSumMs"},
          "Positive fixture must bind the read-only timing value")
    check(original["dataModel"]["local"]["gpuPassSumMs"] == 8.4, "Missing initial sample")
    check(set(prior_states[4]) == {"timings", "review"}, "Surfaces must coexist")
    check(prior_states[5]["timings"]["dataModel"]["local"]["gpuPassSumMs"] == 7.6,
          "The bound fixture timing must change")
    updated = prior_states[6]["timings"]
    check(updated["components"]["fixtureValue"]["label"] == "Synthetic recorded sample (updated)" and
          updated["components"]["metric"] == original["components"]["metric"] and
          updated["dataModel"]["local"]["metric"] == "passes",
          "Incremental component update must preserve the selection and unrelated controls")
    check(prior_states[7]["review"]["dataModel"]["local"]["status"] == "Review active",
          "Second surface update must be independent")
    check("timings" not in prior_states[8] and "review" in prior_states[8], "Deletion must be scoped")
    check(set(surfaces) == {"timings"} and set(surfaces["timings"]["components"]) == {"root"},
          "Reused surface ID must have a fresh component tree")
    check(surfaces["timings"]["dataModel"] == {"local": {"status": "New timing surface"}},
          "Reused surface ID must have a fresh model")
    return prior_states


def check_rejections(cases, prior_states, validator):
    for case in cases:
        starting_state = prior_states[case["afterMessages"]]
        surfaces = copy.deepcopy(starting_state)
        try:
            apply_fixture(surfaces, case["message"], validator)
        except FixtureRejection as exc:
            check(exc.category == case["rejection"],
                  f"{case['name']}: expected {case['rejection']}, got {exc.category}: {exc}")
            check(surfaces == starting_state, f"{case['name']}: rejection changed fixture state")
        else:
            raise AssertionError(f"{case['name']}: unexpectedly accepted")


def main():
    validator = create_validators()
    source = FIXTURES / "editor-surfaces.jsonl"
    messages = [json.loads(line) for line in source.read_text(encoding="utf-8").splitlines()]
    cases = load_json(FIXTURES / "negative-cases.json")
    prior_states = check_replay(messages, validator)
    check_rejections(cases, prior_states, validator)
    print(f"A2UI 1.0 offline schema replay passed ({len(messages)} messages, {len(cases)} rejection cases).")


if __name__ == "__main__":
    main()
