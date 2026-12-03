"""Validate MQTT adapter settings and convert broker payloads to twin readings."""

from collections.abc import Mapping
from dataclasses import dataclass
from decimal import Decimal, InvalidOperation
import math
from pathlib import Path
import re
from types import MappingProxyType

from bim_twin_adapter_config import (
    ConfigError,
    MAX_IDENTITY_BYTES as _MAX_IDENTITY_BYTES,
    MAX_LABEL_BYTES as _MAX_LABEL_BYTES,
    MAX_NUMBER_CHARS as _MAX_NUMBER_CHARS,
    MAX_UINT64 as _MAX_UINT64,
    choice as _choice,
    decode_json as _decode_json,
    env_name as _env_name,
    integer as _integer,
    load_bindings as _load_bindings,
    object_fields as _object,
    parse_decimal as _decimal,
    read_document as _read_document,
    text as _string,
)


class PayloadError(ValueError):
    """A broker message cannot be mapped to an equipment reading."""


_MAX_CONFIG_BYTES = 1 << 20
_MAX_PAYLOAD_BYTES = 256 << 10
_MAX_QUEUE_BYTES = 64 << 20
_MAX_TOPIC_COUNT = 1024
_NS_EXPONENT = {"ns": 0, "us": 3, "ms": 6, "s": 9}
_DECIMAL_TEXT = re.compile(r"-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?")


@dataclass(frozen=True, slots=True)
class Tls:
    ca_file: Path | None
    cert_file: Path | None
    key_file: Path | None


@dataclass(frozen=True, slots=True)
class Broker:
    host: str
    port: int
    client_id: str
    keepalive_seconds: int
    reconnect_min_seconds: int
    reconnect_max_seconds: int
    clean_start: bool
    session_expiry_seconds: int
    username_env: str | None
    password_env: str | None
    tls: Tls | None


@dataclass(frozen=True, slots=True)
class Fields:
    value: tuple[str, ...]
    timestamp: tuple[str, ...]
    quality: tuple[str, ...] | None
    received_timestamp: tuple[str, ...] | None
    unit: tuple[str, ...] | None


@dataclass(frozen=True, slots=True)
class Topic:
    source: str
    channel: str
    unit: str
    measurement_type: str
    qos: int
    fields: Fields
    timestamp_unit: str
    received_timestamp_unit: str


@dataclass(frozen=True, slots=True)
class Config:
    broker: Broker
    source_namespace: str
    binding_bytes: bytes
    clock_id: str
    receipt_policy: str
    topics: Mapping[str, Topic]
    queue_capacity: int
    max_payload_bytes: int


def _tls(settings, directory):
    _object(settings, (), ("caFile", "certFile", "keyFile"), "broker.tls")

    def path(field):
        if field not in settings:
            return None
        value = _string(settings[field], f"broker.tls.{field}", 4096)
        return directory / value

    result = Tls(path("caFile"), path("certFile"), path("keyFile"))
    if result.key_file is not None and result.cert_file is None:
        raise ConfigError("broker.tls.keyFile requires broker.tls.certFile")
    return result


def _broker(settings, directory):
    _object(settings, ("host", "clientId"),
            ("port", "keepAliveSeconds", "reconnectMinSeconds", "reconnectMaxSeconds", "cleanStart",
             "sessionExpirySeconds", "usernameEnv", "passwordEnv", "tls"), "broker")
    host = _string(settings["host"], "broker.host", _MAX_LABEL_BYTES)
    if any(char in host for char in "@/\\?#") or any(char.isspace() for char in host):
        raise ConfigError("broker.host must be a hostname or IP address")
    username = _env_name(settings["usernameEnv"], "broker.usernameEnv") if "usernameEnv" in settings else None
    password = _env_name(settings["passwordEnv"], "broker.passwordEnv") if "passwordEnv" in settings else None
    if password is not None and username is None:
        raise ConfigError("broker.passwordEnv requires broker.usernameEnv")
    clean_start = settings.get("cleanStart", True)
    if type(clean_start) is not bool:
        raise ConfigError("broker.cleanStart must be a boolean")
    retry_min = _integer(settings.get("reconnectMinSeconds", 1), "broker.reconnectMinSeconds", 1, 3600)
    retry_max = _integer(settings.get("reconnectMaxSeconds", max(8, retry_min)), "broker.reconnectMaxSeconds", retry_min, 3600)
    tls = _tls(settings["tls"], directory) if "tls" in settings else None
    return Broker(host=host,
                  port=_integer(settings.get("port", 8883 if tls else 1883), "broker.port", 1, 65535),
                  client_id=_string(settings["clientId"], "broker.clientId", _MAX_LABEL_BYTES),
                  keepalive_seconds=_integer(settings.get("keepAliveSeconds", 30), "broker.keepAliveSeconds", 1, 65535),
                  reconnect_min_seconds=retry_min, reconnect_max_seconds=retry_max, clean_start=clean_start,
                  session_expiry_seconds=_integer(settings.get("sessionExpirySeconds", 0), "broker.sessionExpirySeconds",
                                                  0, (1 << 32) - 1),
                  username_env=username, password_env=password, tls=tls)


def _pointer(value, context):
    pointer = _string(value, context, _MAX_IDENTITY_BYTES, allow_empty=True)
    if not pointer:
        return ()
    if not pointer.startswith("/") or re.search(r"~(?![01])", pointer):
        raise ConfigError(f"{context} must be a JSON pointer")
    parts = pointer[1:].split("/")
    if len(parts) > 16:
        raise ConfigError(f"{context} contains too many path components")
    return tuple(part.replace("~1", "/").replace("~0", "~") for part in parts)


def _topic(row, channels, receipt_policy, context):
    _object(row, ("topic", "source", "channel", "unit", "fields", "timestampUnit"),
            ("qos", "receivedTimestampUnit"), context)
    topic = _string(row["topic"], f"{context}.topic", _MAX_IDENTITY_BYTES)
    if any(char in topic for char in "+#"):
        raise ConfigError(f"{context}.topic must be an exact MQTT topic")
    source = _string(row["source"], f"{context}.source", _MAX_LABEL_BYTES)
    channel = _string(row["channel"], f"{context}.channel", _MAX_IDENTITY_BYTES)
    unit = _string(row["unit"], f"{context}.unit", _MAX_LABEL_BYTES, allow_empty=True)
    bound = channels.get((source, channel))
    if bound is None:
        raise ConfigError(f"{context} has no matching source and channel binding")
    if bound[0] != unit:
        raise ConfigError(f"{context}.unit differs from the equipment binding unit")

    fields = _object(row["fields"], ("value", "timestamp"), ("quality", "receivedTimestamp", "unit"),
                     f"{context}.fields")
    if receipt_policy == "payload" and "receivedTimestamp" not in fields:
        raise ConfigError(f"{context}.fields.receivedTimestamp is required for payload receipt time")
    if receipt_policy == "unix-epoch" and ("receivedTimestamp" in fields or "receivedTimestampUnit" in row):
        raise ConfigError(f"{context} cannot map receipt time when using system arrival time")

    def mapped(name):
        return _pointer(fields[name], f"{context}.fields.{name}") if name in fields else None

    paths = Fields(value=mapped("value"), timestamp=mapped("timestamp"), quality=mapped("quality"),
                   received_timestamp=mapped("receivedTimestamp"), unit=mapped("unit"))
    timestamp_unit = _choice(row["timestampUnit"], tuple(_NS_EXPONENT), f"{context}.timestampUnit")
    received_unit = _choice(row.get("receivedTimestampUnit", timestamp_unit), tuple(_NS_EXPONENT),
                            f"{context}.receivedTimestampUnit")
    return topic, Topic(source=source, channel=channel, unit=unit, measurement_type=bound[1],
                        qos=_integer(row.get("qos", 1), f"{context}.qos", 0, 2), fields=paths,
                        timestamp_unit=timestamp_unit, received_timestamp_unit=received_unit)


def load_config(path: Path, bindings: Path) -> Config:
    """Load settings and verify every MQTT topic's channel against its binding."""
    root, _ = _read_document(path, _MAX_CONFIG_BYTES, 12, "MQTT configuration file")
    _object(root, ("schema", "version", "broker", "clock", "topics"), ("limits",), "MQTT configuration")
    if root["schema"] != "container.bim-twin-mqtt" or type(root["version"]) is not int or root["version"] != 1:
        raise ConfigError("Expected version 1 MQTT configuration")
    clock = _object(root["clock"], ("id", "receipt"), (), "clock")
    clock_id = _string(clock["id"], "clock.id", _MAX_LABEL_BYTES)
    policy = _choice(clock["receipt"], ("unix-epoch", "payload"), "clock.receipt")
    if policy == "unix-epoch" and clock_id != "unix-epoch":
        raise ConfigError("System arrival time requires the unix-epoch clock id")
    limits = _object(root.get("limits", {}), (), ("queueCapacity", "maxPayloadBytes"), "limits")
    # MQTT 5 uses the same capacity as its uint16 Receive Maximum.
    capacity = _integer(limits.get("queueCapacity", 256), "limits.queueCapacity", 1, 65535)
    max_payload = _integer(limits.get("maxPayloadBytes", 65536), "limits.maxPayloadBytes", 1, _MAX_PAYLOAD_BYTES)
    if capacity * max_payload > _MAX_QUEUE_BYTES:
        raise ConfigError("The worst-case payload queue exceeds 64 MiB")
    if not isinstance(root["topics"], list) or not 1 <= len(root["topics"]) <= _MAX_TOPIC_COUNT:
        raise ConfigError(f"topics must contain between 1 and {_MAX_TOPIC_COUNT} subscriptions")
    broker = _broker(root["broker"], path.absolute().parent)
    source_namespace, channels, binding_bytes = _load_bindings(bindings)
    topics = {}
    for index, row in enumerate(root["topics"]):
        name, topic = _topic(row, channels, policy, f"topics[{index}]")
        if name in topics:
            raise ConfigError("MQTT configuration repeats a topic subscription")
        topics[name] = topic
    return Config(broker=broker, source_namespace=source_namespace, binding_bytes=binding_bytes,
                  clock_id=clock_id, receipt_policy=policy,
                  topics=MappingProxyType(topics), queue_capacity=capacity, max_payload_bytes=max_payload)


def _field(payload, pointer, name):
    value = payload
    for part in pointer:
        if isinstance(value, dict) and part in value:
            value = value[part]
        elif isinstance(value, list) and re.fullmatch(r"0|[1-9][0-9]{0,8}", part) and int(part) < len(value):
            value = value[int(part)]
        else:
            raise PayloadError(f"Missing mapped {name} field")
    return value


def _nanoseconds(value, unit, field):
    if type(value) is int or isinstance(value, Decimal):
        decimal = Decimal(value)
    elif isinstance(value, str) and len(value) <= _MAX_NUMBER_CHARS and _DECIMAL_TEXT.fullmatch(value):
        try:
            decimal = _decimal(value)
        except (ValueError, InvalidOperation):
            raise PayloadError(f"{field} exceeds the timestamp limit") from None
    else:
        raise PayloadError(f"{field} must be a decimal number or decimal text")
    sign, digits, exponent = decimal.as_tuple()
    coefficient = int("".join(str(digit) for digit in digits))
    if coefficient == 0:
        return 0
    if sign:
        raise PayloadError(f"{field} cannot be negative")

    # Shift the coefficient in integer arithmetic so a fractional ns never rounds away.
    shift = exponent + _NS_EXPONENT[unit]
    if shift >= 0:
        if len(digits) + shift > 20:
            raise PayloadError(f"{field} exceeds the uint64 nanosecond range")
        result = coefficient * 10**shift
    else:
        if -shift >= len(digits):
            raise PayloadError(f"{field} must represent a whole nanosecond")
        result, remainder = divmod(coefficient, 10**(-shift))
        if remainder:
            raise PayloadError(f"{field} must represent a whole nanosecond")
    if result > _MAX_UINT64:
        raise PayloadError(f"{field} exceeds the uint64 nanosecond range")
    return result


def _measurement(value, quality, measurement_type):
    if quality == "missing" and value is not None:
        raise PayloadError("A missing reading must have a null value")
    if value is None:
        if quality == "good":
            raise PayloadError("A good reading requires a value")
        return None
    if measurement_type == "state":
        return _string(value, "State value", _MAX_LABEL_BYTES, error=PayloadError)
    if type(value) is not int and not isinstance(value, Decimal):
        raise PayloadError("Numeric reading value must be a JSON number")
    result = float(value)
    if not math.isfinite(result) or (result == 0 and value != 0):
        raise PayloadError("Numeric reading value exceeds the finite double range")
    return result


def translate(config: Config, topic: str, payload: bytes, received_ns: int) -> dict:
    """Build a native typed observation without changing the configured unit or clock."""
    mapping = config.topics.get(topic)
    if mapping is None:
        raise PayloadError("No configuration matches the received topic")
    if not payload or len(payload) > config.max_payload_bytes:
        raise PayloadError("Payload exceeds its configured size limit or is empty")
    record = _decode_json(payload, 16, "Payload", PayloadError)
    fields = mapping.fields
    if fields.unit is not None and _field(record, fields.unit, "unit") != mapping.unit:
        raise PayloadError("Payload unit differs from the configured equipment unit")
    quality = _field(record, fields.quality, "quality") if fields.quality is not None else "good"
    if quality not in ("good", "missing", "bad"):
        raise PayloadError("Payload quality must be good, missing or bad")
    timestamp = _nanoseconds(_field(record, fields.timestamp, "timestamp"), mapping.timestamp_unit, "Source timestamp")
    if fields.received_timestamp is None:
        received = _integer(received_ns, "System arrival timestamp", 0, _MAX_UINT64, PayloadError)
    else:
        received = _nanoseconds(_field(record, fields.received_timestamp, "received timestamp"),
                                mapping.received_timestamp_unit, "Received timestamp")
    value = _measurement(_field(record, fields.value, "value"), quality, mapping.measurement_type)
    return {"schema": "container.bim-twin-equipment-reading", "version": 1,
            "clockId": config.clock_id, "receivedTimestampNanoseconds": received, "timestampNanoseconds": timestamp,
            "source": mapping.source, "channel": mapping.channel, "quality": quality, "value": value}
