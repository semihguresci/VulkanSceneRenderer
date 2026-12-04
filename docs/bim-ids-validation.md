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

## Coverage

| Area | Implemented |
| --- | --- |
| IFC source | Native IFC2X3, IFC4, and IFC4X3 ADD2 STEP files. Exact IFC object-definition classes, including type objects, use their schema-specific metadata positions. |
| Entity facet | Exact class and predefined type, plus XML Schema string enumerations. Authored custom predefined types are case-sensitive. Occurrence and type assignments are resolved from IFC. |
| Property facet | Exact or enumerated set names and property names. Checks include presence, datatype, and supported scalar values on the occurrence and its assigned type. An occurrence's own property overrides the type property with the same set and name. |
| Supported scalar values | IFC text, label and identifier values, URI references, GlobalIds, date and time strings, durations, logical and Boolean values, integers, and real numbers. Real comparisons use the IDS tolerance. Recognized quantities support presence and datatype checks. |
| Cardinality | Required, optional and prohibited applicability. Property requirements support required, optional and prohibited cardinalities. Missing or unusable values are reported separately from mismatches. |
| Unsupported checks | Attribute, classification, material and part-of facets, XML Schema patterns and bounds, unit-dependent values, multi-valued or reference properties, and uncovered entity scopes. The report carries an unsupported reason whenever an input needs one of these checks. |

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
| Property | 44 | 30 | 2 |
| Total | 66 | 44 | 3 |

The [case matrix](../tests/fixtures/bim/ids/buildingsmart-v1.0.0-coverage.json)
identifies every unsupported and unpaired fixture. Project fixtures exercise
present, missing and wrong-valued properties, required and optional
specifications with zero targets, malformed IDS structure, and an unsupported
material facet.
