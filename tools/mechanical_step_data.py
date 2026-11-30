"""Shared mechanical STEP model in the CAD reader's millimetre frame."""

from __future__ import annotations

from dataclasses import dataclass, field


IDENTITY_TRANSFORM = (
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)


@dataclass
class StepPrimitive:
    positions: list[tuple[float, float, float]]
    indices: list[int]
    color: tuple[float, float, float, float] | None = None
    normals: list[tuple[float, float, float]] | None = None


@dataclass
class StepPart:
    key: str
    name: str
    primitives: list[StepPrimitive]
    source_entity: int | None = None


@dataclass
class StepNode:
    key: str
    source_label: str
    name: str
    # Column-major local placement. Only the translation uses millimetres.
    transform: tuple[float, ...] = IDENTITY_TRANSFORM
    part_key: str | None = None
    children: list[StepNode] = field(default_factory=list)
    color: tuple[float, float, float, float] | None = None
    source_entity: int | None = None


@dataclass
class StepAssembly:
    roots: list[StepNode]
    parts: dict[str, StepPart]
    source_units: list[str]
    warnings: list[str]


class StepImportError(Exception):
    def __init__(self, message, *, partial=False, source_units=(), warnings=()):
        super().__init__(message)
        self.partial = partial
        self.source_units = list(source_units)
        self.warnings = list(warnings)
