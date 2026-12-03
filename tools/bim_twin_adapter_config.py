"""Validate adapter documents and read channel metadata from twin equipment bindings."""

from decimal import Decimal, InvalidOperation
import json
import re


class ConfigError(ValueError):
    """The local adapter configuration or binding map is invalid."""


_MAX_BINDING_BYTES = 32 << 20  # The native equipment binding file limit.
MAX_LABEL_BYTES = 256  # The native twin ingest text limit.
MAX_IDENTITY_BYTES = 1024
MAX_UINT64 = (1 << 64) - 1
MAX_NUMBER_CHARS = 128
_ENV_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def parse_decimal(value):
    if len(value) > MAX_NUMBER_CHARS:
        raise ValueError("number exceeds the JSON limit")
    parsed = Decimal(value)
    if not parsed.is_finite() or abs(parsed.as_tuple().exponent) > 1024:
        raise ValueError("number exceeds the JSON limit")
    return parsed


def _int_token(value):
    if len(value) > MAX_NUMBER_CHARS:
        raise ValueError("integer exceeds the JSON limit")
    return int(value)


def _reject_constant(_):
    raise ValueError("non-finite JSON number")


def _unique_pairs(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError("duplicate JSON field")
        result[key] = value
    return result


def _check_json_depth(value, max_depth):
    # Check before decoding so deeply nested input cannot exhaust the JSON decoder stack.
    depth = 0
    quoted = escaped = False
    for char in value:
        if quoted:
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                quoted = False
        elif char == '"':
            quoted = True
        elif char in "[{":
            depth += 1
            if depth > max_depth:
                raise ValueError("JSON depth limit exceeded")
        elif char in "]}":
            depth -= 1
            if depth < 0:
                raise ValueError("unexpected JSON closing delimiter")


def decode_json(raw, max_depth, context, error):
    try:
        source = raw.decode("utf-8", errors="strict")
        _check_json_depth(source, max_depth)
        return json.loads(source, parse_int=_int_token, parse_float=parse_decimal,
                          parse_constant=_reject_constant, object_pairs_hook=_unique_pairs)
    except (UnicodeError, ValueError, InvalidOperation):
        # Decoder errors can contain arbitrary input. Never include a payload excerpt.
        raise error(f"{context} must be bounded UTF-8 JSON with unique keys and finite numbers") from None


def read_document(path, limit, max_depth, context):
    """Return parsed JSON and the exact bytes that passed validation."""
    try:
        if not path.is_file():
            raise ConfigError(f"{context} must be a regular file")
        with path.open("rb") as source:
            raw = source.read(limit + 1)
    except OSError:
        raise ConfigError(f"Could not read the {context}") from None
    if not raw or len(raw) > limit:
        raise ConfigError(f"{context} must contain between 1 and {limit} bytes")
    return decode_json(raw, max_depth, context, ConfigError), raw


def object_fields(value, required, optional, context):
    if not isinstance(value, dict):
        raise ConfigError(f"{context} must be an object")
    for field in required:
        if field not in value:
            raise ConfigError(f"{context}.{field} is required")
    if any(field not in required and field not in optional for field in value):
        raise ConfigError(f"{context} contains an unknown field")
    return value


def text(value, context, limit, *, allow_empty=False, error=ConfigError):
    if not isinstance(value, str):
        raise error(f"{context} must be text")
    if not value and allow_empty:
        return value
    try:
        encoded = value.encode("utf-8", errors="strict")
    except UnicodeError:
        raise error(f"{context} must be valid UTF-8 text") from None
    if not value.strip(" ") or len(encoded) > limit or any(byte < 32 or byte == 127 for byte in encoded):
        raise error(f"{context} must be nonempty text within {limit} bytes and without control characters")
    return value


def integer(value, context, minimum, maximum, error=ConfigError):
    if type(value) is not int or not minimum <= value <= maximum:
        raise error(f"{context} must be an integer between {minimum} and {maximum}")
    return value


def choice(value, choices, context):
    if not isinstance(value, str) or value not in choices:
        raise ConfigError(f"{context} must be one of {', '.join(choices)}")
    return value


def env_name(value, context):
    name = text(value, context, 128)
    if not _ENV_NAME.fullmatch(name):
        raise ConfigError(f"{context} must be an environment variable name")
    return name


def load_bindings(path):
    """Return the source namespace, channel metadata, and native binding bytes."""
    value, raw = read_document(path, _MAX_BINDING_BYTES, 8, "equipment bindings file")
    object_fields(value, ("schema", "version", "sourceNamespace", "bindings"), (), "equipment bindings")
    if value["schema"] != "container.bim-twin-equipment-bindings" or type(value["version"]) is not int or value["version"] != 1:
        raise ConfigError("Expected version 1 equipment bindings")
    namespace = text(value["sourceNamespace"], "equipment bindings sourceNamespace", MAX_IDENTITY_BYTES)
    if not isinstance(value["bindings"], list) or len(value["bindings"]) > 65536:
        raise ConfigError("equipment bindings must be a bounded array")
    channels = {}
    # The native ingest validates complete binding rows and resolves BIM occurrence identities.
    for row in value["bindings"]:
        if not isinstance(row, dict):
            raise ConfigError("Each equipment binding must be an object")
        source = text(row.get("source"), "equipment binding source", MAX_LABEL_BYTES)
        channel = text(row.get("channel"), "equipment binding channel", MAX_IDENTITY_BYTES)
        unit = text(row.get("unit"), "equipment binding unit", MAX_LABEL_BYTES, allow_empty=True)
        measurement_type = choice(row.get("type"), ("number", "state"), "equipment binding type")
        if (source, channel) in channels:
            raise ConfigError("Equipment bindings repeat a source and channel")
        channels[source, channel] = unit, measurement_type
    return namespace, channels, raw
