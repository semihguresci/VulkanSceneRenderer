"""Classify Vulkan loader and validation output from text or bounded binary reads."""

from dataclasses import dataclass
import io
import os
from pathlib import Path
import re
from typing import BinaryIO, Iterator


@dataclass(frozen=True)
class Diagnostic:
    category: str
    message: str
    line: int
    column: int

    def __str__(self):
        return f"{self.category} at line {self.line}, byte {self.column}: {self.message}"


@dataclass
class ValidationReport:
    first: Diagnostic | None = None
    instance_layer: bool = False
    device_layer: bool = False

    def failure(self, *, require_layers=False):
        reasons = [str(self.first)] if self.first else []
        if require_layers:
            missing = [stage for stage, active in (("instance", self.instance_layer),
                       ("device", self.device_layer)) if not active]
            if missing:
                reasons.append("Vulkan validation unavailable: missing VK_LAYER_KHRONOS_validation "
                               + " and ".join(missing) + " layer activation")
        return "\n".join(reasons) or None


# All tokens have a bounded length. Access and hazard can be arbitrarily
# far apart on one line, so the reader remembers the access separately.
_LOOKAHEAD = 256
_TOKEN = re.compile(
    rb'(?P<newline>\r\n?|\n)'
    rb'|(?P<instance>Insert instance layer "VK_LAYER_KHRONOS_validation")'
    rb'|(?P<device>Inserted device layer "VK_LAYER_KHRONOS_validation")'
    rb'|(?P<vuid>VUID-[\w-]{0,192})'
    rb'|(?P<storage>Undefined-Value-StorageImage-FormatMismatch-ImageView|undefined values to the whole image)'
    rb'|(?P<sync>SYNC-HAZARD[\w-]{0,192}|\bhazard detected\b)'
    rb'|(?P<access>\b(?:READ|WRITE)_AFTER_(?:READ|WRITE)\b)'
    rb'|(?P<hazard>\bhazard\b)'
    rb'|(?P<error>Validation Error)', re.IGNORECASE)


def _tokens(stream: BinaryIO, chunk_size: int) -> Iterator[tuple[str, str, int, int]]:
    """Keep one byte of left context for word boundaries and defer incomplete tokens."""
    data = b""
    start = offset = line_start = 0
    line = 1
    while True:
        chunk = stream.read(chunk_size)
        data += chunk
        end = len(data) - _LOOKAHEAD if chunk else len(data)
        if end <= start and chunk:
            continue
        for match in _TOKEN.finditer(data, start):
            if match.start() >= end:
                break
            start = match.end()
            token = match[0]
            if match.lastgroup == "error":
                # The generic prefix alone would hide the reason or following VUID.
                token = data[match.start():match.start() + 192].splitlines()[0]
            yield match.lastgroup, token.decode("utf-8", "replace"), line, offset + match.start() - line_start + 1
            if match.lastgroup == "newline":
                line += 1
                line_start = offset + start
        if not chunk:
            return
        consumed = max(start, end) - 1
        data = data[consumed:]
        offset += consumed
        start = 1


def scan(stream: BinaryIO, *, chunk_size=64 * 1024) -> ValidationReport:
    """Keep the first failure and independent layer evidence, regardless of record size."""
    if chunk_size < 1:
        raise ValueError("chunk_size must be positive")
    report = ValidationReport()
    access = None
    for kind, token, line, column in _tokens(stream, chunk_size):
        if kind == "instance":
            report.instance_layer = True
        elif kind == "device":
            report.device_layer = True
        elif report.first:
            continue
        elif kind == "newline":
            access = None
        elif kind == "access":
            access = Diagnostic("synchronization", token, line, column)
        elif kind == "hazard":
            if access:
                report.first = Diagnostic(access.category, f"{access.message} ... {token}", line, access.column)
        else:
            category = {"vuid": "vuid", "sync": "synchronization",
                        "storage": "undefined-storage-image", "error": "validation-error"}[kind]
            report.first = Diagnostic(category, token, line, column)
    return report


def validation_log_error(text: str) -> bool:
    """Compatibility predicate for callers that already have decoded renderer output."""
    return scan(io.BytesIO(text.encode("utf-8", "replace"))).first is not None


def validation_failure(log: Path, *, require_layers=False) -> str | None:
    with log.open("rb") as stream:
        return scan(stream).failure(require_layers=require_layers)


def require_validation(log: Path, *, require_layers=True):
    failure = validation_failure(log, require_layers=require_layers)
    if failure:
        raise ValueError(f"{log}: {failure}")


def validation_environment() -> dict[str, str]:
    environment = os.environ.copy()
    flags = environment.get("VK_LOADER_DEBUG", "")
    if not {"all", "layer"}.intersection(flags.lower().split(",")):
        environment["VK_LOADER_DEBUG"] = f"{flags},layer" if flags else "layer"
    return environment
