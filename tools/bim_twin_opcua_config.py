"""Validate OPC UA adapter settings and convert decoded readings without importing asyncua."""

import base64
from dataclasses import dataclass
from datetime import datetime, timezone
import math
from pathlib import Path, PureWindowsPath
from urllib.parse import urlsplit
from uuid import UUID

from bim_twin_adapter_config import (
    ConfigError,
    MAX_IDENTITY_BYTES,
    MAX_LABEL_BYTES,
    MAX_UINT64,
    choice,
    env_name,
    integer,
    load_bindings,
    object_fields,
    read_document,
    text,
)


CLOCK_ID = "unix-epoch"
_MAX_CONFIG_BYTES = 1 << 20
_MAX_NODES = 1024
_MAX_UINT32 = (1 << 32) - 1
_UNIX_EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)
_UA_NULL_TIME = datetime(1601, 1, 1, tzinfo=timezone.utc)
_BAD_NO_DATA = {0x80320000, 0x809B0000}  # BadWaitingForInitialData, BadNoData
_UA_INTEGERS = {"SByte", "Byte", "Int16", "UInt16", "Int32", "UInt32", "Int64", "UInt64"}
_UA_FLOATS = {"Float", "Double"}


class DataValueError(ValueError):
    """A decoded DataValue cannot be represented as a twin equipment reading."""

    def __init__(self, message):
        super().__init__(message)
        self.diagnostics = {}


@dataclass(frozen=True, slots=True)
class Security:
    mode: str
    policy: str
    certificate: Path
    private_key: Path
    server_certificate: Path
    private_key_password_env: str | None


@dataclass(frozen=True, slots=True)
class Endpoint:
    url: str
    application_uri: str | None
    timeout_seconds: int
    reconnect_min_seconds: int
    reconnect_max_seconds: int
    username_env: str | None
    password_env: str | None
    security: Security | None


@dataclass(frozen=True, slots=True)
class Clock:
    observation: str
    receipt: str


@dataclass(frozen=True, slots=True)
class Node:
    namespace_uri: str
    identifier_type: str
    identifier: int | str | UUID | bytes
    source: str
    channel: str
    unit: str
    measurement_type: str
    sampling_interval_ms: int
    monitor_queue_size: int
    true_value: str
    false_value: str


@dataclass(frozen=True, slots=True)
class Config:
    endpoint: Endpoint
    clock: Clock
    source_namespace: str
    binding_bytes: bytes
    publishing_interval_ms: int
    queue_capacity: int
    nodes: tuple[Node, ...]
    clock_id: str = CLOCK_ID


def _url(value):
    url = text(value, "endpoint.url", 4096)
    message = "endpoint.url must be an opc.tcp URL with a host and without credentials, query, or fragment"
    if any(char in url for char in "\\?#") or any(char.isspace() for char in url):
        raise ConfigError(message)
    try:
        parts = urlsplit(url)
        port = parts.port
        if (parts.scheme != "opc.tcp" or not parts.hostname or "@" in parts.netloc
                or parts.netloc.endswith(":") or port == 0):
            raise ConfigError(message)
    except ValueError:
        raise ConfigError(message) from None
    # asyncua passes the parsed port directly to the TCP socket.
    if port is None:
        parts = parts._replace(netloc=f"{parts.netloc}:4840")
    return parts.geturl()


def _uri(value, context):
    uri = text(value, context, MAX_IDENTITY_BYTES)
    try:
        parts = urlsplit(uri)
    except ValueError:
        raise ConfigError(f"{context} must be an absolute URI") from None
    if not parts.scheme or not (parts.path or parts.netloc) or any(char.isspace() for char in uri):
        raise ConfigError(f"{context} must be an absolute URI")
    return uri


def _env(row, field, context):
    return env_name(row[field], f"{context}.{field}") if field in row else None


def _security(row, directory):
    context = "endpoint.security"
    object_fields(row, ("mode", "certificate", "privateKey", "serverCertificate"),
                  ("policy", "privateKeyPasswordEnv"), context)

    def local_path(field):
        value = text(row[field], f"{context}.{field}", 4096)
        path = Path(value)
        if path.anchor or PureWindowsPath(value).anchor or ":" in value:
            raise ConfigError(f"{context}.{field} must be a local path relative to the configuration file")
        return directory / path

    return Security(
        mode=choice(row["mode"], ("sign", "sign-and-encrypt"), f"{context}.mode"),
        policy=choice(row.get("policy", "Basic256Sha256"),
                      ("Basic256Sha256", "Aes128Sha256RsaOaep", "Aes256Sha256RsaPss"), f"{context}.policy"),
        certificate=local_path("certificate"), private_key=local_path("privateKey"),
        server_certificate=local_path("serverCertificate"),
        private_key_password_env=_env(row, "privateKeyPasswordEnv", context),
    )


def _endpoint(row, directory):
    object_fields(row, ("url",), ("applicationUri", "timeoutSeconds", "reconnectMinSeconds", "reconnectMaxSeconds",
                                   "usernameEnv", "passwordEnv", "security"), "endpoint")
    username = _env(row, "usernameEnv", "endpoint")
    password = _env(row, "passwordEnv", "endpoint")
    if password is not None and username is None:
        raise ConfigError("endpoint.passwordEnv requires endpoint.usernameEnv")
    security = _security(row["security"], directory) if "security" in row else None
    if username is not None and (security is None or security.mode != "sign-and-encrypt"):
        raise ConfigError("endpoint.usernameEnv requires endpoint.security mode sign-and-encrypt")
    retry_min = integer(row.get("reconnectMinSeconds", 1), "endpoint.reconnectMinSeconds", 1, 3600)
    retry_max = integer(row.get("reconnectMaxSeconds", max(8, retry_min)),
                        "endpoint.reconnectMaxSeconds", retry_min, 3600)
    return Endpoint(
        url=_url(row["url"]),
        application_uri=_uri(row["applicationUri"], "endpoint.applicationUri") if "applicationUri" in row else None,
        timeout_seconds=integer(row.get("timeoutSeconds", 4), "endpoint.timeoutSeconds", 1, 300),
        reconnect_min_seconds=retry_min, reconnect_max_seconds=retry_max,
        username_env=username, password_env=password,
        security=security,
    )


def _identifier(value, kind, context):
    if kind == "numeric":
        return integer(value, context, 0, _MAX_UINT32)
    if kind == "opaque":
        encoded = text(value, context, 5464)
        try:
            decoded = base64.b64decode(encoded, validate=True)
        except ValueError:
            raise ConfigError(f"{context} must be a base64-encoded opaque NodeId") from None
        if not 1 <= len(decoded) <= 4096 or base64.b64encode(decoded).decode("ascii") != encoded:
            raise ConfigError(f"{context} must be a base64-encoded opaque NodeId of up to 4096 bytes")
        return decoded
    encoded = text(value, context, 4096 if kind == "string" else 36)
    if kind == "string":
        return encoded
    try:
        decoded = UUID(encoded)
    except ValueError:
        raise ConfigError(f"{context} must be a UUID") from None
    if str(decoded) != encoded.lower():
        raise ConfigError(f"{context} must be a hyphenated UUID")
    return decoded


def _node(row, channels, publishing_interval, context):
    object_fields(row, ("namespaceUri", "identifierType", "identifier", "source", "channel", "unit"),
                  ("samplingIntervalMs", "monitorQueueSize", "trueValue", "falseValue"), context)
    source = text(row["source"], f"{context}.source", MAX_LABEL_BYTES)
    channel = text(row["channel"], f"{context}.channel", MAX_IDENTITY_BYTES)
    unit = text(row["unit"], f"{context}.unit", MAX_LABEL_BYTES, allow_empty=True)
    binding = channels.get((source, channel))
    if binding is None:
        raise ConfigError(f"{context} has no matching source and channel binding")
    if binding[0] != unit:
        raise ConfigError(f"{context}.unit differs from the equipment binding unit")
    if binding[1] != "state" and ("trueValue" in row or "falseValue" in row):
        raise ConfigError(f"{context} Boolean values require a state binding")
    kind = choice(row["identifierType"], ("numeric", "string", "guid", "opaque"), f"{context}.identifierType")
    return Node(
        namespace_uri=_uri(row["namespaceUri"], f"{context}.namespaceUri"), identifier_type=kind,
        identifier=_identifier(row["identifier"], kind, f"{context}.identifier"),
        source=source, channel=channel, unit=unit, measurement_type=binding[1],
        sampling_interval_ms=integer(row.get("samplingIntervalMs", publishing_interval),
                                     f"{context}.samplingIntervalMs", 0, 3600000),
        monitor_queue_size=integer(row.get("monitorQueueSize", 8), f"{context}.monitorQueueSize", 1, 1024),
        true_value=text(row.get("trueValue", "true"), f"{context}.trueValue", MAX_LABEL_BYTES),
        false_value=text(row.get("falseValue", "false"), f"{context}.falseValue", MAX_LABEL_BYTES),
    )


def load_config(path: Path, bindings: Path) -> Config:
    """Load settings and verify every node's source, channel, and unit against its binding."""
    root, _ = read_document(path, _MAX_CONFIG_BYTES, 12, "OPC UA configuration file")
    object_fields(root, ("schema", "version", "endpoint", "clock", "nodes"), ("subscription",), "OPC UA configuration")
    if root["schema"] != "container.bim-twin-opcua" or type(root["version"]) is not int or root["version"] != 1:
        raise ConfigError("Expected version 1 OPC UA configuration")
    clock = object_fields(root["clock"], ("observation", "receipt"), (), "clock")
    subscription = object_fields(root.get("subscription", {}), (), ("publishingIntervalMs", "queueCapacity"),
                                 "subscription")
    publishing_interval = integer(subscription.get("publishingIntervalMs", 250),
                                  "subscription.publishingIntervalMs", 1, 3600000)
    node_rows = root["nodes"]
    if not isinstance(node_rows, list) or not 1 <= len(node_rows) <= _MAX_NODES:
        raise ConfigError(f"nodes must contain between 1 and {_MAX_NODES} subscriptions")
    endpoint = _endpoint(root["endpoint"], path.absolute().parent)
    source_namespace, channels, raw = load_bindings(bindings)
    nodes = tuple(_node(row, channels, publishing_interval, f"nodes[{index}]")
                  for index, row in enumerate(node_rows))
    if len({(node.namespace_uri, node.identifier_type, node.identifier) for node in nodes}) != len(nodes):
        raise ConfigError("OPC UA configuration repeats a NodeId subscription")
    if len({(node.source, node.channel) for node in nodes}) != len(nodes):
        raise ConfigError("OPC UA configuration repeats a source and channel binding")
    return Config(
        endpoint=endpoint,
        clock=Clock(choice(clock["observation"], ("source-or-server", "source", "server"), "clock.observation"),
                    choice(clock["receipt"], ("client-arrival", "server"), "clock.receipt")),
        source_namespace=source_namespace, binding_bytes=raw, publishing_interval_ms=publishing_interval,
        queue_capacity=integer(subscription.get("queueCapacity", 256), "subscription.queueCapacity", 1, 4096),
        nodes=nodes,
    )


def _timestamp(value, label):
    if value is None:
        return None
    if not isinstance(value, datetime) or value.utcoffset() is None:
        raise DataValueError(f"OPC UA {label} timestamp must be timezone aware")
    # A DateTime encoded as zero is null and asyncua decodes it as the FILETIME epoch.
    if value == _UA_NULL_TIME:
        return None
    delta = value - _UNIX_EPOCH
    nanoseconds = ((delta.days * 86400 + delta.seconds) * 1000000 + delta.microseconds) * 1000
    return integer(nanoseconds, f"OPC UA {label} timestamp in nanoseconds", 0, MAX_UINT64, DataValueError)


def _scalar(item, variant):
    if variant is None:
        return None
    value = variant.Value
    if variant.is_array or variant.Dimensions is not None or isinstance(value, (list, tuple)):
        raise DataValueError("OPC UA measurement must be a scalar")
    kind = variant.VariantType.name
    if kind == "Null" and value is None:
        return None
    if item.measurement_type == "state":
        if kind == "Boolean" and type(value) is bool:
            return item.true_value if value else item.false_value
        if kind == "String" and value is None:
            return None
        if kind == "String":
            return text(value, "OPC UA state measurement", MAX_LABEL_BYTES, error=DataValueError)
        raise DataValueError("OPC UA state binding requires a String or Boolean measurement")
    if kind in _UA_INTEGERS and isinstance(value, int) and not isinstance(value, bool):
        converted = float(value)
        if converted != value:
            raise DataValueError("OPC UA integer measurement cannot be represented exactly as a double")
        return converted
    if kind in _UA_FLOATS and isinstance(value, float) and math.isfinite(value):
        return float(value)
    raise DataValueError("OPC UA number binding requires a finite numeric measurement")


def translate(config: Config, item: Node, data_value, received_ns: int) -> tuple[dict, dict]:
    """Return a native reading with status and decoded source/server times for diagnostics."""
    diagnostics = {"statusCode": None, "sourceTimestampNanoseconds": None, "serverTimestampNanoseconds": None}
    try:
        status = data_value.StatusCode
        code = 0 if status is None else integer(status.value, "OPC UA status code", 0, _MAX_UINT32, DataValueError)
        diagnostics["statusCode"] = code
        timestamp_error = None
        for label in ("source", "server"):
            try:
                diagnostics[f"{label}TimestampNanoseconds"] = _timestamp(
                    getattr(data_value, f"{label.title()}Timestamp"), label)
            except DataValueError as exc:
                timestamp_error = timestamp_error or exc
        if timestamp_error is not None:
            raise timestamp_error
        observed_clock = config.clock.observation
        if observed_clock == "source-or-server":
            observed_clock = "source" if diagnostics["sourceTimestampNanoseconds"] is not None else "server"
        diagnostics["observationTimestampSource"] = observed_clock
        observed_ns = diagnostics[f"{observed_clock}TimestampNanoseconds"]
        if observed_ns is None:
            raise DataValueError(f"OPC UA {observed_clock} timestamp is required for observation time")
        if config.clock.receipt == "server":
            received_ns = diagnostics["serverTimestampNanoseconds"]
            if received_ns is None:
                raise DataValueError("OPC UA server timestamp is required for receipt time")
        else:
            received_ns = integer(received_ns, "Client arrival timestamp", 0, MAX_UINT64, DataValueError)

        value = None
        quality = "bad"
        if code & 0x80000000:
            if (code & 0xFFFF0000) in _BAD_NO_DATA:
                quality = "missing"
        else:
            value = _scalar(item, data_value.Value)
            if not code & 0x40000000:
                quality = "missing" if value is None else "good"
    except DataValueError as exc:
        exc.diagnostics = diagnostics
        raise
    except (AttributeError, OverflowError, TypeError, ValueError):
        error = DataValueError("OPC UA DataValue has an invalid decoded representation")
        error.diagnostics = diagnostics
        raise error from None

    return {"schema": "container.bim-twin-equipment-reading", "version": 1,
            "clockId": config.clock_id, "receivedTimestampNanoseconds": received_ns, "timestampNanoseconds": observed_ns,
            "source": item.source, "channel": item.channel, "quality": quality, "value": value}, diagnostics
