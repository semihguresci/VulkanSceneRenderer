# Compare calibrated camera positions

Open **View → Camera Placement** with a directly loaded glTF or GLB assembly or
a saved IFC site workspace. Use Lit Deferred raster at native resolution, with
1× MSAA and TAA disabled. This preview uses the opaque and alpha-mask triangle
passes from calibrated capture.

## Compare a glTF assembly

1. In **Files**, open the assembly's glTF sensor label sidecar. Use
   `--write-sensor-gltf-labels` to create one and assign named classes and
   instance IDs before opening it.
2. In **3D overview**, position the perspective viewport and choose
   **Add viewport camera**. Repeat from a second position, or use
   **Add authored camera…** to copy an active glTF perspective camera.
   **Calibration** edits the candidate's name, pinhole intrinsics, and near and
   far distances. Use a new viewport candidate to try a different pose.
3. Select the labelled targets. The overview marks the selected occurrences
   and shows each candidate's calibrated viewing volume. Choose **Camera
   image** for the clean calibrated render. **3D overview** restores the
   saved editor viewpoint and selection outlines.
4. Select a candidate and choose **Evaluate visibility**. Repeat for the
   other candidates to compare their counts in the same panel. Rendered
   counts cover the full framebuffer. Docked controls can cover a part of
   the displayed image, and the framebuffer dimensions determine the
   evaluated pixel grid. If the calibrated image size differs, focal lengths
   and principal point coordinates scale in each dimension to preserve the
   image rays. Evaluate again after resizing or changing the scene.

### Read glTF visibility results

The **Visible px** column counts exact instance ID samples from the calibrated
raster after depth testing at pixel centres. Repeated glTF occurrences retain
their individual IDs across triangles, camera views and captures. An unlabelled
opaque surface can still hide a target and supply occlusion depth.

| Result | Evidence |
| --- | --- |
| Visible | At least one rendered pixel carries the target instance ID. The count can fall when only part of the target is visible. |
| Outside range | The target geometry misses the calibrated near and far depth interval. |
| Out of frame | The in-range target geometry falls outside the image rays. |
| Occluded | The target has zero labelled pixels, at least four candidate pixel centres, and a closer valid depth sample at every potential centre. |
| Ambiguous | Available evidence leaves a boundary case open. Causes include a small or grazing projection, a depth tie or missing sample, hidden geometry, and the geometry analysis limit. |

Depth is positive distance along the optical axis. To classify occlusion,
the nearest rendered surface must be closer than the target by more than
0.1 mm or 20 parts per million of target depth, whichever is greater. A zero
pixel count alone leaves the target's visibility unresolved.

## Evaluate outdoor IFC coverage

Open a saved IFC federation workspace. Under **IFC Sources**, use the same
projected site reference for the model, DTM and optional DSM. Use matching
height datums or a documented surveyed elevation offset. Register the ground
elevations as **Ground (DTM)** and the elevations that include canopy and
roof surfaces as **Surface (DSM)**, then save the workspace. [Register terrain in an IFC workspace](ifc-import.md#open-a-terrain-elevation-window)

Use Lit Deferred raster at native resolution, with 1× MSAA and TAA disabled.

Under **Terrain scenarios**, select the **Ground DTM**. For canopy and rooftop
checks, choose a **Surface model** and use **Apply survey date** to enter its
acquisition date. Enter `YYYY`, `YYYY-MM` or `YYYY-MM-DD` according to the
precision of the original source. **Include surface model** switches between
the scenarios while retaining the selected DSM and survey date.

Use **Add viewport camera** at each proposed mounting point, select the IFC
targets and choose **Evaluate visibility** for each candidate. The analysis
uses the selected registered terrain crops independently of their viewport
visibility. **Camera image** shows the model and the terrain layers currently
visible in **IFC Sources**. Match the visible terrain layers to the analysis
scenario when comparing the preview and the results.

For each projected target ray, the analysis combines opaque model depth with
intersections on the selected elevation grids. A DSM alongside IFC buildings
can hide the rays that cross either surface. Each ray has one coverage result
even when both surfaces overlap. A coincident intersection at the target
surface is within the depth tolerance. A separate canopy or roof surface
closer to the camera can block the ray. The result can report an obstruction
from the model, ground or surface, with its location in project metres.

| Outdoor result | Evidence |
| --- | --- |
| Visible | One or more labelled model pixels have a clear sightline through the selected terrain. |
| Occluded | At least four projected samples have a conclusive closer obstruction and all projected samples are blocked. A verified blocker can establish occlusion across a ray with a missing elevation segment. |
| Unknown | Missing samples, a ray outside the retained raster crop or an analysis limit leaves visibility unresolved. |
| Ambiguous | The projection or model depth leaves an unresolved boundary case, such as a small target or a depth tie. |

The outdoor **Visible px** count includes the labelled model pixels that pass
the selected elevation checks.

Set **Camera budget** after evaluating the mounting positions and choose
**Optimize layout**. The ranking uses the same visibility results as the
manual inspection. Each step selects the camera that covers the most remaining
verified targets, with ties resolved in candidate order. A target counts once.
Unknown and ambiguous targets remain uncovered and can be investigated in the
candidate results. Changing the BIM visibility filters clears earlier results
and requires a fresh evaluation.

### Save an outdoor comparison

Save the current IFC workspace before using **Files → Save recipe**. The
version-2 JSON recipe records the exact workspace fingerprint, registered DTM
and optional DSM crop fingerprints, survey date, active terrain scenario,
camera budget, target instance IDs and calibrated poses. It stores a relative
workspace path when possible. Keep the workspace, its source files and the
recipe in the same relative arrangement when moving the package. Open the
matching workspace before choosing **Open recipe**. A changed workspace or
terrain revision requires a current comparison.

Select a candidate and choose **Export camera spec** to save its calibrated
pose. When available, the export uses the exact evaluated framebuffer lens.

### Verify the outdoor workflow

Run the Windows replay from a Visual Studio developer shell with a Ninja
Release build and the Vulkan validation layer available. The generated IFC
fixture compares a flat DTM, a ridge at two camera heights, a NoData window
and a dated DSM. Its receipts report the classification alongside rendered
target IDs and camera depth.

```powershell
python -B tests/validation/bim_outdoor_camera_coverage_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/outdoor-camera-coverage-proof
```

## Save and capture a glTF comparison

In **Files**, save the camera placement recipe to JSON. It stores the named
candidate poses and calibrations, selected instance IDs, and the canonical
label-map SHA-256. Reopen it against the same glTF source and labels to
continue the comparison. Stored `worldFromCamera` matrices use column-major
REP-103 metres, with camera axes +X right, +Y up and −Z forward.

Select a candidate and use **Export camera spec** to write a
`container.sensor-camera` file. The export uses the evaluated framebuffer
calibration when available and can be passed directly to `--sensor-camera`.
Use the same asset, scene, import scale, variant, and label sidecar for a
matching capture. If you edit the geometry or materials, save the updated
asset and refresh its label map before capturing it from the CLI.
`--sensor-output` takes a new directory.

```powershell
& $renderer --model assembly.gltf --sensor-camera clear-camera.json `
    --sensor-gltf-labels assembly-labels.json --sensor-output out/clear-camera `
    --render-technique deferred-raster --msaa 1 --no-taa
```

The project-owned Windows replay opens the docked tool with native input and
compares the clear and occluded views against exported EXR instance planes.
Run it in the Visual Studio developer shell with a Ninja Release build and
the Vulkan validation layer available.

```powershell
python -B tests/validation/camera_placement_windows_runtime_regression.py `
    --build-dir out/build/windows-release --output-dir out/camera-placement-proof
```
