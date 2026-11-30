"""Optional OCCT/XCAF adapter for self-contained mechanical STEP assemblies."""

from __future__ import annotations

from io import BytesIO
import math
from pathlib import Path

from OCP.BRep import BRep_Tool
from OCP.BRepLib import BRepLib_ToolTriangulatedShape
from OCP.BRepMesh import BRepMesh_IncrementalMesh
from OCP.IFSelect import IFSelect_RetDone
from OCP.IMeshData import IMeshData_Status
from OCP.Quantity import Quantity_ColorRGBA
from OCP.STEPCAFControl import STEPCAFControl_Reader
from OCP.STEPConstruct import STEPConstruct_ExternRefs
from OCP.StepBasic import (
    StepBasic_ConversionBasedUnitAndLengthUnit,
    StepBasic_LengthUnit,
    StepBasic_SiUnitAndLengthUnit,
    StepBasic_SiUnitName,
)
from OCP.StepRepr import StepRepr_NextAssemblyUsageOccurrence
from OCP.StepShape import StepShape_ShapeRepresentation
from OCP.StepVisual import StepVisual_TessellatedShapeRepresentation
from OCP.TCollection import TCollection_AsciiString, TCollection_ExtendedString
from OCP.TDataStd import TDataStd_Name
from OCP.TDF import TDF_Label, TDF_LabelSequence, TDF_Tool
from OCP.TDocStd import TDocStd_Document
from OCP.TopAbs import TopAbs_EDGE, TopAbs_FACE, TopAbs_FORWARD, TopAbs_REVERSED, TopAbs_VERTEX
from OCP.TopExp import TopExp_Explorer
from OCP.TopLoc import TopLoc_Location
from OCP.TopoDS import TopoDS
from OCP.XCAFDoc import XCAFDoc_ColorGen, XCAFDoc_ColorSurf, XCAFDoc_DocumentTool, XCAFDoc_ShapeTool

from mechanical_step_data import StepAssembly, StepImportError, StepNode, StepPart, StepPrimitive


_LENGTH_TYPES = (StepBasic_LengthUnit, StepBasic_SiUnitAndLengthUnit, StepBasic_ConversionBasedUnitAndLengthUnit)
_SI_PREFIXES = {name.capitalize(): factor for name, factor in (
    ('exa', 1e18), ('peta', 1e15), ('tera', 1e12), ('giga', 1e9), ('mega', 1e6), ('kilo', 1e3),
    ('hecto', 1e2), ('deca', 1e1), ('deci', 1e-1), ('centi', 1e-2), ('milli', 1e-3),
    ('micro', 1e-6), ('nano', 1e-9), ('pico', 1e-12), ('femto', 1e-15), ('atto', 1e-18),
)}
_BAD_MESH_STATUS = sum(int(getattr(IMeshData_Status, 'IMeshData_' + code)) for code in (
    'OpenWire', 'SelfIntersectingWire', 'Failure', 'UserBreak', 'TooFewPoints', 'UnorientedWire',
))


def _length_unit(unit, depth=0):
    """Return the declared name and its physical factor in millimetres."""
    if isinstance(unit, StepBasic_SiUnitAndLengthUnit) and unit.Name() == StepBasic_SiUnitName.StepBasic_sunMetre:
        prefix = unit.Prefix().name.removeprefix('StepBasic_sp') if unit.HasPrefix() else ''
        if not prefix:
            return 'metre', 1000.0
        if prefix in _SI_PREFIXES:
            return prefix.lower() + 'metre', 1000.0 * _SI_PREFIXES[prefix]
    if isinstance(unit, StepBasic_ConversionBasedUnitAndLengthUnit) and depth < 8:
        conversion = unit.ConversionFactor()
        name = unit.Name()
        if conversion is not None and name is not None:
            _, base = _length_unit(conversion.UnitComponent().NamedUnit(), depth + 1)
            factor = conversion.ValueComponent() * base
            if math.isfinite(factor) and factor > 0 and name.ToCString().strip():
                return name.ToCString().strip(), factor
    raise ValueError('length unit is unqualified or uses an unsupported conversion')


def _inspect_model(model, warnings):
    """FileUnits reports the transfer roots. Check child representation contexts too."""
    units = []
    unsupported = set()
    component_count = 0
    for index in range(1, model.NbEntities() + 1):
        entity = model.Value(index)
        if isinstance(entity, StepRepr_NextAssemblyUsageOccurrence):
            component_count += 1
        kind = type(entity).__name__
        if model.IsUnknownEntity(index):
            unsupported.add('Unrecognized STEP entity types were not translated.')
        if (kind.startswith(('StepDimTol_', 'StepVisual_Draughting', 'StepVisual_Annotation', 'StepVisual_Camera')) or
                kind in ('StepShape_DimensionalSize', 'StepShape_DimensionalLocation',
                         'StepVisual_TessellatedAnnotationOccurrence', 'StepAP242_DraughtingModelItemAssociation')):
            unsupported.add('PMI, drawing annotations, and CAD views are not included in the GLB.')
        if kind == 'StepRepr_SpecifiedHigherUsageOccurrence':
            unsupported.add('Colors scoped to a specified higher-usage occurrence path (SHUO) are not included.')
        if isinstance(entity, StepVisual_TessellatedShapeRepresentation):
            raise StepImportError('Pre-tessellated STEP shape representations cannot be rebuilt at the requested tolerance.',
                                  partial=True, warnings=warnings)
        if not isinstance(entity, StepShape_ShapeRepresentation):
            continue
        context = entity.ContextOfItems()
        try:
            if context is None or not hasattr(context, 'NbUnits'):
                raise ValueError('no explicit length unit in its representation context')
            lengths = [unit for i in range(1, context.NbUnits() + 1)
                       if isinstance(unit := context.UnitsValue(i), _LENGTH_TYPES)]
            if len(lengths) != 1:
                raise ValueError('expected exactly one explicitly declared length unit')
            units.append(_length_unit(lengths[0]))
        except ValueError as error:
            raise StepImportError(f'STEP shape representation {index} has {error}.', warnings=warnings) from error
    warnings.extend(sorted(unsupported))
    if not units:
        raise StepImportError('No shape representation contains an explicitly declared STEP length unit.', warnings=warnings)
    names = sorted({name for name, _ in units})
    first = units[0][1]
    if any(not math.isclose(first, factor, rel_tol=1e-12) for _, factor in units):
        raise StepImportError('STEP shape representations use different length scales. This conversion requires '
                              'one common declared length scale.', source_units=names, warnings=warnings)
    return names, component_count


def _collect_checks(checks, warnings, stage):
    checks.Start()
    failures = 0
    count = 0
    while checks.More():
        check = checks.Value()
        entity = checks.Number()
        failures += check.NbFails()
        for size, message in ((check.NbFails(), check.CFail), (check.NbWarnings(), check.CWarning)):
            for index in range(1, min(size, max(0, 32 - count)) + 1):
                warnings.append(f'OCCT {stage}, model entity {entity}: {message(index)}')
            count += size
        checks.Next()
    if count > 32:
        warnings.append(f'OCCT {stage}: {count - 32} further diagnostic messages omitted.')
    return failures


def _label_entry(label):
    entry = TCollection_AsciiString()
    TDF_Tool.Entry_s(label, entry)
    return entry.ToCString()


def _label_name(label):
    attribute = TDataStd_Name()
    if label.FindAttribute(TDataStd_Name.GetID_s(), attribute):
        name = attribute.Get().ToExtString()
        if name.strip():
            return name
    return None


def _sequence(labels):
    return (labels.Value(i) for i in range(1, labels.Length() + 1))


def _rigid_matrix(location):
    transform = location.Transformation()
    if transform.IsNegative() or not math.isclose(transform.ScaleFactor(), 1.0, rel_tol=1e-12):
        raise ValueError('a placement is not a proper rigid transform')
    matrix = tuple(transform.Value(row, column) if row < 4 else float(column == 4)
                   for column in range(1, 5) for row in range(1, 5))
    if not all(math.isfinite(entry) for entry in matrix):
        raise ValueError('a placement is not finite')
    return matrix


def _zero_area(positions, triangle):
    a, b, c = (positions[i] for i in triangle)
    u = tuple(q - p for p, q in zip(a, b))
    v = tuple(q - p for p, q in zip(a, c))
    cross = (u[1]*v[2] - u[2]*v[1], u[2]*v[0] - u[0]*v[2], u[0]*v[1] - u[1]*v[0])
    if not all(math.isfinite(x) for x in cross):
        raise ValueError('a triangle is outside the finite coordinate range')
    return all(x == 0 for x in cross)


class _AssemblyReader:
    def __init__(self, document, linear_mm, angular_degrees, units, warnings):
        self.shapes = XCAFDoc_DocumentTool.ShapeTool_s(document.Main())
        self.colors = XCAFDoc_DocumentTool.ColorTool_s(document.Main())
        self.linear = linear_mm
        self.angular = math.radians(angular_degrees)
        self.units = units
        self.warnings = warnings
        self.parts = {}
        self.component_entries = set()

    def _partial(self, message):
        raise StepImportError(message, partial=True, source_units=self.units, warnings=self.warnings)

    def _color(self, label):
        for kind in (XCAFDoc_ColorSurf, XCAFDoc_ColorGen):
            rgba = Quantity_ColorRGBA()
            if self.colors.GetColor_s(label, kind, rgba):
                rgb = rgba.GetRGB()
                return rgb.Red(), rgb.Green(), rgb.Blue(), rgba.Alpha()
        return None

    def _triangulate(self, label, key, name):
        shape = self.shapes.GetShape_s(label)
        if shape.IsNull() or not TopExp_Explorer(shape, TopAbs_FACE).More():
            self._partial(f'Part {name!r} ({key}) has no tessellatable faces.')
        if TopExp_Explorer(shape, TopAbs_EDGE, TopAbs_FACE).More() or TopExp_Explorer(shape, TopAbs_VERTEX, TopAbs_EDGE).More():
            self._partial(f'Part {name!r} ({key}) also contains standalone curves or points that GLB import would lose.')
        mesher = BRepMesh_IncrementalMesh(shape, self.linear, False, self.angular, False)
        status = mesher.GetStatusFlags()
        if not mesher.IsDone() or status & _BAD_MESH_STATUS:
            self._partial(f'OCCT failed to tessellate all faces of {name!r} ({key}), mesher status {status}.')

        default_color = self._color(label)
        unplace = shape.Location().Inverted()
        primitives = {}
        omitted_triangles = 0
        faces = TopExp_Explorer(shape, TopAbs_FACE)
        face_number = 0
        while faces.More():
            face_number += 1
            face = TopoDS.Face_s(faces.Current())
            faces.Next()
            location = TopLoc_Location()
            mesh = BRep_Tool.Triangulation_s(face, location)
            if mesh is None or mesh.NbNodes() < 3 or mesh.NbTriangles() == 0:
                self._partial(f'Face {face_number} of {name!r} ({key}) has no triangulation.')
            if face.Orientation() not in (TopAbs_FORWARD, TopAbs_REVERSED):
                self._partial(f'Face {face_number} of {name!r} ({key}) has an unsupported face orientation.')

            transform = unplace.Multiplied(location).Transformation()
            reverse = face.Orientation() == TopAbs_REVERSED
            mirror = transform.IsNegative()
            BRepLib_ToolTriangulatedShape.ComputeNormals_s(face, mesh)
            positions = [mesh.Node(i).Transformed(transform).Coord() for i in range(1, mesh.NbNodes() + 1)]
            normals = [mesh.Normal(i).Transformed(transform).Coord() for i in range(1, mesh.NbNodes() + 1)]
            if reverse:
                normals = [tuple(-component for component in normal) for normal in normals]
            if any(not math.isfinite(value) for xyz in positions + normals for value in xyz):
                self._partial(f'Face {face_number} of {name!r} ({key}) contains nonfinite tessellated coordinates.')
            triangles = []
            for i in range(1, mesh.NbTriangles() + 1):
                a, b, c = (index - 1 for index in mesh.Triangle(i).Get())
                if not all(0 <= index < len(positions) for index in (a, b, c)):
                    self._partial(f'Face {face_number} of {name!r} ({key}) contains invalid tessellation indices.')
                if _zero_area(positions, (a, b, c)):
                    omitted_triangles += 1
                    continue
                triangles.extend((a, c, b) if reverse != mirror else (a, b, c))
            if not triangles:
                self._partial(f'Face {face_number} of {name!r} ({key}) produced only degenerate triangles.')

            face_label = TDF_Label()
            color = self._color(face_label) if self.shapes.FindSubShape(label, face, face_label) else None
            if color is None:
                color = default_color
            if color not in primitives:
                primitives[color] = StepPrimitive([], [], color, [])
            primitive = primitives[color]
            base = len(primitive.positions)
            primitive.positions.extend(positions)
            primitive.normals.extend(normals)
            primitive.indices.extend(base + index for index in triangles)
        if omitted_triangles:
            self.warnings.append(f'{name!r} ({key}): omitted {omitted_triangles} zero-area mesh triangles.')
        return StepPart(key, name, list(primitives.values()))

    def _node(self, label, parent_key='', active=frozenset(), inherited_override=None, inherited_default=None):
        entry = _label_entry(label)
        key = f'{parent_key}/{entry}' if parent_key else entry
        definition = TDF_Label()
        reference = self.shapes.GetReferredShape_s(label, definition)
        if reference and parent_key:
            self.component_entries.add(entry)
        if not reference:
            if self.shapes.IsReference_s(label):
                self._partial(f'XCAF occurrence {key} has an unresolved definition.')
            definition = label
        part_key = _label_entry(definition)
        if part_key in active:
            self._partial(f'XCAF occurrence {key} introduces a recursive assembly reference.')
        shape = self.shapes.GetShape_s(label)
        if shape.IsNull():
            self._partial(f'XCAF occurrence {key} has no transferred shape.')
        display_name = _label_name(label) or _label_name(definition) or f'Shape {entry}'
        try:
            node = StepNode(key, entry, display_name, transform=_rigid_matrix(shape.Location()))
        except ValueError as error:
            self._partial(f'XCAF occurrence {key}: {error}.')
        # GetInstanceColor falls back to the definition and would flatten explicit face colors.
        override = (self._color(label) if reference else None) or inherited_override
        if self.shapes.IsAssembly_s(definition):
            components = TDF_LabelSequence()
            if not self.shapes.GetComponents_s(definition, components) or components.Length() == 0:
                self._partial(f'XCAF assembly {key} has no transferred components.')
            color = self._color(definition) or inherited_default
            node.children = [self._node(child, key, active | {part_key}, override, color)
                             for child in _sequence(components)]
        else:
            if part_key not in self.parts:
                self.parts[part_key] = self._triangulate(definition, part_key, _label_name(definition) or display_name)
            node.part_key = part_key
            node.color = override
            if override is None and inherited_default is not None:
                colors = [primitive.color for primitive in self.parts[part_key].primitives]
                if all(color is None for color in colors):
                    node.color = inherited_default
                elif any(color is None for color in colors):
                    warning = 'Assembly default colors cannot fill individual uncolored faces beside explicit face colors.'
                    if warning not in self.warnings:
                        self.warnings.append(warning)
        return node

    def build(self, expected_components):
        roots = TDF_LabelSequence()
        self.shapes.GetFreeShapes(roots)
        if roots.Length() == 0:
            self._partial('OCCT did not produce an assembly or part.')
        nodes = [self._node(label) for label in _sequence(roots)]
        # A partial root transfer can report success while silently losing a STEP child.
        if len(self.component_entries) < expected_components:
            self._partial(f'OCCT retained {len(self.component_entries)} of {expected_components} explicitly authored '
                          'STEP assembly occurrences. At least one occurrence was lost during transfer.')
        if not self.parts:
            self._partial('OCCT did not produce tessellated geometry.')
        return StepAssembly(nodes, self.parts, self.units, self.warnings)


def read_step(path: Path, linear_mm: float, angular_degrees: float) -> StepAssembly:
    if not math.isfinite(linear_mm) or linear_mm <= 0 or not math.isfinite(angular_degrees) or angular_degrees <= 0:
        raise StepImportError('Tessellation requires positive finite linear and angular deflections.')
    source_units = []
    warnings = []
    transferred = False
    try:
        reader = STEPCAFControl_Reader()
        # Reading a byte stream preserves Unicode filesystem paths independently of OCCT's narrow filename API.
        if reader.ReadStream(path.name, BytesIO(path.read_bytes())) != IFSelect_RetDone:
            raise StepImportError('OCCT could not read the STEP document.')
        low_level = reader.ChangeReader()
        session = low_level.WS()
        model = low_level.StepModel()
        source_units, expected_components = _inspect_model(model, warnings)
        ext_refs = STEPConstruct_ExternRefs(session)
        ext_refs.LoadExternRefs()
        if ext_refs.NbExternRefs():
            raise StepImportError('The STEP assembly references external documents. Supply a self-contained STEP file.',
                                  partial=True, source_units=source_units, warnings=warnings)
        if _collect_checks(session.ModelCheckList(False), warnings, 'read'):
            raise StepImportError('OCCT reported malformed STEP records before transfer.',
                                  source_units=source_units, warnings=warnings)
        root_count = low_level.NbRootsForTransfer()
        if not root_count:
            raise StepImportError('OCCT found no STEP shapes to transfer.', source_units=source_units, warnings=warnings)
        reader.SetColorMode(True)
        reader.SetNameMode(True)
        reader.SetSHUOMode(True)
        reader.SetGDTMode(False)
        reader.SetViewMode(False)
        document = TDocStd_Document(TCollection_ExtendedString('BinXCAF'))
        XCAFDoc_DocumentTool.SetLengthUnit_s(document, 0.001)  # XCAF document length unit in metres.
        success = reader.Transfer(document)
        n_shapes = low_level.NbShapes()
        transferred = n_shapes > 0
        failures = _collect_checks(session.TransferReader().LastCheckList(), warnings, 'transfer')
        if not success or n_shapes != root_count or failures:
            raise StepImportError(f'OCCT transferred {n_shapes} of {root_count} STEP roots with {failures} failures.',
                                  partial=transferred, source_units=source_units, warnings=warnings)
        return _AssemblyReader(document, linear_mm, angular_degrees, source_units, warnings).build(expected_components)
    except StepImportError:
        raise
    except (OSError, RuntimeError, ValueError) as error:
        raise StepImportError(f'Open CASCADE reader failed: {error}', partial=transferred,
                              source_units=source_units, warnings=warnings) from error
