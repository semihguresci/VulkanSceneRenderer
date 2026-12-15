# Check IFC information requirements with IDS

Open an IFC model and expand **IDS Validation** under **BIM inspection** in
Scene Controls. Browse to an IDS file or enter its path, then choose **Run
validation**. Search the findings by element, specification, expected value, or
reason. Use the status filter to find failures or unsupported checks.

Select a finding to read the requirement and its observed value. **Frame failed
element** locates the IFC occurrence in the viewport when it has drawable
geometry. Framing switches from a manually selected glTF camera to the viewport
camera. Deactivate a render setup that supplies the authored camera, or exit an
active camera preview, before framing. For a failed occurrence with a unique
IFC GlobalId, **Export BCF viewpoint** saves the selected element, the current
camera, and a finding pin. **Export JSON** saves all
findings and diagnostics, including results for invalid or unsupported IDS
files. The report records the SHA-256 and byte count of the IFC and IDS inputs.
The editor validates the same IFC bytes that were loaded into the viewport.

## Command line

Build the standalone checker using the same configuration as the editor.

```powershell
cmake --build out/build/windows-release --config Release --target BimIdsValidator
./out/build/windows-release/BimIdsValidator.exe model.ifc requirements.ids --report findings.json
```

When `--report` is omitted, the checker writes the JSON report to standard output.
It reads IFC metadata without starting the renderer, including objects without
tessellated geometry.

| Exit code | Outcome |
| --- | --- |
| 0 | All evaluated specifications pass. |
| 1 | One or more requirements fail or required applicability is empty. |
| 2 | The IDS file is invalid or the command line is invalid. |
| 3 | Evaluation is unsupported or incomplete. Review the reported reasons. |
| 4 | A source file, IFC model, or report destination could not be processed. |

## Check a two-metre wall

The [millimetre model](../tests/fixtures/bim/ids/numeric-millimetres.ifc)
contains a wall with a clear height of 2,000 mm. Its type gives 1,500 mm.
The occurrence supplies its own height, so that value takes precedence.
Run both checks from the repository root.

```powershell
$tool = './out/build/windows-release/BimIdsValidator.exe'
$inputs = 'tests/fixtures/bim/ids'
& $tool "$inputs/numeric-millimetres.ifc" "$inputs/numeric-ranges.ids" --report ranges.json
& $tool "$inputs/numeric-millimetres.ifc" "$inputs/numeric-tight.ids" --report tight.json
(Get-Content -Raw tight.json | ConvertFrom-Json).specifications[0].findings[0].numeric
```

The [first check](../tests/fixtures/bim/ids/numeric-ranges.ids) accepts
heights from 2 m inclusive to 2.5 m exclusive. All seven requirements pass.
The [second check](../tests/fixtures/bim/ids/numeric-tight.ids) requires
more than 2 m and at most 2.5 m. It exits with code 1. In `tight.json`,
`clear-height/requirement-1` identifies wall `#40` and reports
`property-below-minimum`. The table shows how the same test works across
three source files.

| IFC model | Authored clear height | Project factor | Normalized value | First check | Second check |
| --- | ---: | ---: | ---: | --- | --- |
| [Metres](../tests/fixtures/bim/ids/numeric-metres.ifc) | 2.0 m | 1 | 2 m | Pass | Fail |
| [Millimetres](../tests/fixtures/bim/ids/numeric-millimetres.ifc) | 2000.0 mm | 0.001 | 2 m | Pass | Fail |
| [Conversion unit](../tests/fixtures/bim/ids/numeric-foot.ifc) | 6.561679790026247 FOOT | 0.3048 | 2 m | Pass | Fail |

![The editor frames the west wall and shows 2000.0 mm converted to 2 m, below the required clear height](images/ids/clear-height.png)

The editor outlines the failed wall in orange. In **Selected finding**,
the open parenthesis at 2.0 excludes the measured height. The exported
BCF pin carries the same expected range and conversion. To reproduce
this view, pass `--capture-panel` to the
[Windows editor replay](../tests/validation/bim_ids_editor_windows_runtime_regression.py).

Use the `numeric` object for automation. It contains the original
`rawValue` as text, `dataType`, `rawUnit`, `unitSource`, `factor`,
`canonicalUnit`, `canonicalValue` and `diagnostic`. Each specified
`lower` or `upper` bound has a literal `value` and an `inclusive` flag.
The [unresolved example](../tests/fixtures/bim/ids/numeric-unresolved.ifc)
with the second check reports missing or unsupported units on two walls
and a definite failure on the third. The report exits with code 3.
An unavailable conversion has a null canonical value.

## Numeric comparisons

The validator applies the same comparisons to applicability and requirements.
An optional mismatch remains visible as a recommendation. A prohibited
property fails when its value matches. Missing conversion evidence leaves
the evaluation unsupported even for an optional or prohibited comparison.

- Use `xs:integer` for `IFCINTEGER` and `IFCPOSITIVEINTEGER`. Comparisons
  preserve integer precision. Use `xs:double` for `IFCREAL` and the
  supported measures. Simple values, enumerations and bounds are supported.
  An enumeration combined with bounds must satisfy both.
- Supply one or both ends with `minInclusive`, `minExclusive`,
  `maxInclusive` or `maxExclusive`. Duplicate ends, reversed ranges and
  mixed inclusive/exclusive ends at the same value are invalid. Two equal
  exclusive ends form a valid empty range. Non-finite real constraints
  are unsupported. [XML Schema bounds](https://www.w3.org/TR/xmlschema-2/#rf-maxInclusive)
- For a real target `x` the tolerance is `d = (abs(x) + 1) × 10⁻⁶`.
  The pinned examples include the outer edges of the equality band.
  An inclusive lower bound accepts values at or above `x − d`, and an
  exclusive lower bound starts at `x + d`. An inclusive upper bound
  accepts values at or below `x + d`, and an exclusive upper bound ends
  at `x − d`. Close calls use decimal digits to distinguish source
  literals that round to the same floating-point value.
  [Release tolerance examples](https://github.com/buildingSMART/IDS/tree/v1.0.0/Documentation/testcases/tolerance)
- Length covers `IFCLENGTHMEASURE`, `IFCPOSITIVELENGTHMEASURE` and
  `IFCNONNEGATIVELENGTHMEASURE`. Area and volume use `IFCAREAMEASURE`
  and `IFCVOLUMEMEASURE`. Scalar length, area and volume quantities use
  those same dimensions. IDS expects metres, square metres and cubic
  metres. [IDS 1.0 units](https://github.com/buildingSMART/IDS/blob/v1.0.0/Documentation/units.md)
- A property or quantity's explicit unit overrides the matching project
  unit. SI prefixes scale by dimension. For example, 4,000,000 mm² is 4 m²
  and 1,000,000,000 mm³ is 1 m³. A conversion-based unit needs compatible
  dimensions and a positive finite factor leading to a supported SI unit
  within 16 unit records. Offset, cyclic, ambiguous and unresolved units
  produce an unsupported comparison.

## Coverage

| Area | Implemented |
| --- | --- |
| IFC source | Native IFC2X3, IFC4, and IFC4X3 ADD2 STEP files. Exact IFC object-definition classes, including type objects, use their schema-specific metadata positions. |
| Entity facet | Exact class and predefined type, plus XML Schema string enumerations. Authored custom predefined types are case-sensitive. Occurrence and type assignments are resolved from IFC. |
| Property facet | Exact or enumerated set names and property names. Checks include presence, datatype, and supported scalar values on the occurrence and its assigned type. An occurrence's own property overrides the type property with the same set and name. |
| Supported scalar values | IFC text, label and identifier values, URI references, GlobalIds, date and time strings, durations, logical and Boolean values, integers, real numbers, and the length, area and volume measures above. Other recognized quantities support presence and datatype checks. |
| Cardinality | Required, optional and prohibited applicability. Property requirements support required, optional and prohibited cardinalities. Missing or unusable values are reported separately from mismatches. |
| Unsupported checks | Attribute, classification, material and part-of facets, XML Schema patterns, other unit dimensions, multi-valued or reference properties, and uncovered entity scopes. The report carries an unsupported reason whenever an input needs one of these checks. |

The IDS reader checks the supported IDS 1.0 structure and constraints locally.
It uses no external schemas or network requests at runtime. The XML input limit
is 4 MiB. Large model or finding sets that exhaust the evaluation limits produce
an explicit unsupported result.

The CLI regression can also run the upstream release fixtures from a local
checkout of buildingSMART IDS v1.0.0. Use tag commit
`1effec6f419798ce09617416d258a35bdc58320a`. The original fixture files are read
directly from that checkout. [buildingSMART IDS v1.0.0 test cases](https://github.com/buildingSMART/IDS/tree/v1.0.0/Documentation/testcases)

```powershell
python tests/validation/bim_ids_cli_regression.py `
  --exe out/build/windows-release/BimIdsValidator.exe `
  --official-dir C:/Fixtures/buildingSMART-IDS-v1.0.0
```

| Upstream group | Matched official outcome | Explicitly unsupported | IDS files without paired IFC |
| --- | ---: | ---: | ---: |
| Specification | 3 | 9 | 0 |
| Entity | 19 | 5 | 1 |
| Property | 46 | 28 | 2 |
| Tolerance | 36 | 0 | 0 |
| Total | 104 | 42 | 3 |

The [case matrix](../tests/fixtures/bim/ids/buildingsmart-v1.0.0-coverage.json)
identifies every unsupported and unpaired fixture. Project fixtures exercise
present, missing and wrong-valued properties, required and optional
specifications with zero targets, malformed IDS structure, and an unsupported
material facet.
