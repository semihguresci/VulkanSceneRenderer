# Mechanical STEP assembly import

Convert a self-contained mechanical STEP AP242 assembly to a portable GLB and
open it through the editor's normal **File → Open file…** workflow. The optional
converter uses Open CASCADE to read the CAD file. The editor opens the resulting
GLB with its built-in glTF loader, so the GLB can travel on its own to a machine
without the CAD SDK or the original STEP. [Open CASCADE STEP translator](https://occt3d.com/dev/doc/overview/html/occt_user_guides__step.html)

## Set up the offline converter

Use a Python environment with the pinned `cadquery-ocp-novtk` wheel. Download
the wheels on a connected machine with matching Python and platform, then copy
`wheelhouse` to the conversion machine. The renderer build has no dependency
on this environment. [cadquery-ocp-novtk 7.9.3.1.1 wheels](https://pypi.org/project/cadquery-ocp-novtk/7.9.3.1.1/)

```powershell
python -m pip download --only-binary=:all: --dest wheelhouse cadquery-ocp-novtk==7.9.3.1.1
```

```powershell
python -m venv .step-sdk
.\.step-sdk\Scripts\python.exe -m pip install --no-index --find-links wheelhouse cadquery-ocp-novtk==7.9.3.1.1
.\.step-sdk\Scripts\python.exe tools/convert_mechanical_step.py assembly.step out/assembly.glb `
  --linear-deflection-mm 0.05 --angular-deflection-degrees 15
```

The defaults are **0.05 mm absolute linear deflection** and **15° angular
deflection**. Smaller deflections generally produce more triangles on curved
surfaces. Measurements in the viewer use that tessellated surface. The tool
normalizes declared CAD units to millimetres for meshing and emits metre-scale,
Y-up glTF with the mapping `(x, y, z) → (x, z, -y) / 1000` from CAD millimetres.
Each shape representation needs an explicit length definition at a common
physical scale. The converter rejects missing or ambiguous length units.

## Supported assembly data

The supported subset is mechanical AP242 Part 21 (`.step` or `.stp`) with
transferable boundary-representation faces and rigid placements. The output
preserves available product and occurrence names, nested assembly placement,
shared part meshes, and supported surface colors. Where an occurrence needs a
different material, it can use a different glTF mesh while sharing geometry
buffers. Each occurrence remains separately selectable in the editor.

The tool reports unsupported data such as PMI, drawing annotations, CAD views,
and unrecognized records. An assembly that depends on external CAD files,
contains geometry the converter cannot tessellate, or fails to transfer
completely is rejected. Supply a self-contained AP242 export with B-rep geometry
for conversion.

## Conversion report

`assembly.conversion.json` sits beside `assembly.glb` by default. Use
`--report PATH` to choose another JSON destination. The report records the input
SHA-256 and byte size, application protocol, declared length units, tessellation
settings, warnings, and GLB checksum. The identity table maps XCAF definition
labels and occurrence paths to glTF mesh and node indices. The source hash
qualifies each generated `partId`, which the editor can use in the assembly
parts list. `sourceEntity` is null when the CAD reader supplies only an XCAF
label.

A failed conversion writes a JSON receipt to standard error with exit code `1`.
A partial transfer or tessellation writes a `partial` receipt with exit code
`3`. Both preserve the previous GLB and report. On success the converter stages
both files, installs the report, then replaces the GLB. If the GLB replacement
fails, the previous report is restored. Use the report's GLB checksum to verify
that the two files match after an interrupted publication.

## Verify a conversion

The [project fixture](../tests/fixtures/mechanical_step/shared-brackets-ap242.step)
contains two occurrences of a 20 × 8 × 5 mm bracket, one rotated 90° about CAD Z,
and a distinct spacer. Convert it with the command above, then open a copy of
only the GLB in the renderer. Pick each bracket independently and measure the
20 mm edge. The assembly parts list should group the two brackets into one part
with quantity two.

```powershell
python tests/validation/mechanical_step_glb_tests.py
.\.step-sdk\Scripts\python.exe tests/validation/mechanical_step_conversion_tests.py
```

The Windows runtime check uses a Ninja Release build and a Visual Studio
developer shell. It copies only the converted GLB into a deployment folder,
then picks, measures, saves, and reopens both rulers through the renderer.

```powershell
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
python tests/validation/mechanical_step_windows_runtime_regression.py `
  --build-dir out/build/windows-release --glb out/assembly.glb --output-dir out/step-review
```
