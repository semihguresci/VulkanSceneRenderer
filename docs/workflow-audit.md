# BIM, editor, design, and rendering workflow audit

> **Historical snapshot.** The status and limitations below apply to this audit.
> See the [current architecture](architecture.md) and [capability map](capabilities.md) for shipped and tested behavior.

The audit used Windows 11, the MSVC Release renderer at `6463e46d0fa42654a9cb63278eda20fa0f39151b`, and a GeForce RTX 2080 SUPER. The executable SHA-256 was `988f441815c45ae699568e5df8f3bc95af7615316c84dcf3954838c99a3ba761`. The build includes OpenVDB and has physics disabled. The audit covers the Dear ImGui desktop workspace. [Tracking issue #444](https://github.com/semihguresci/VulkanSceneRenderer/issues/444) · [Editor controls](current-editor-controls.md)

**Verified** means the described interaction or capture worked on the pinned build. **Partial** means part of the workflow worked and a specific step or format lost information. **Missing** means the editor or output format has no implementation for the stated capability. **Unverified** means the source, fixture, or test could establish only a narrower result. Each row specifies the evidence and its scope.

## Models and setup

| Model | Role and identity |
| --- | --- |
| Tekla House IFCX | Live BIM review and fixed-camera captures. buildingSMART fixture at `1a63082ada967c683cfacee2005f8f749c8e1b79`, SHA-256 `c5a42d143554ac3505bc6f55ee2e4962cb257eeaca0a0f9c49958b4ba823c401`. |
| Tekla House STEP IFC | Model replacement control from the same buildingSMART revision, SHA-256 `1e0e087b7b5a9a8aaaccb2896ad9317c5a1cf1a86da30236b04a3ead8d9eac71`. |
| `render-setup.gltf` | Generated editable scene with three panels, two named authored cameras, and two named material variants. Its unlit materials make it suitable for camera and appearance preset tests. |
| `models/validation/taa_scene.gltf` | Editable lit glTF material control with opaque, alpha-mask, alpha-blend, and emissive surfaces. `Glass front` and `Glass back` are the names of alpha-blend surfaces in this fixture. |

[Pinned Tekla House sources](https://github.com/buildingSMART/IFC5-development/tree/1a63082ada967c683cfacee2005f8f749c8e1b79/examples/Tekla%20House) · [Editable fixture generator](../tests/validation/render_setup_runtime_regression.py) · [Lit glTF fixture](../models/validation/taa_scene.gltf)

## BIM review

| Workflow | Result and evidence |
| --- | --- |
| Load and replace a model | **Partial.** Tekla House IFCX loaded with 8,788 objects and 341,202 indices. The scripted editor load request in Forward replaced it with STEP IFC and reported 10,042 of 10,042 products imported. A missing IFC preserved the scene and its revisions. A subsequent request successfully installed the editable glTF. In the desktop session, pasting into **File → Open model… → Model path** produced GLFW error 65545 (`Failed to convert clipboard to string: Access is denied`), ImGui `Missing End()` and `Must call EndPopup()` diagnostics, and a closed window. The GLFW error callback throws. The exact clipboard contents are unverified. [GUI request evidence](images/workflow-audit/evidence.json) · [Error callback](../src/utility/WindowManager.cpp) |
| Inspect a property | **Verified.** In **Inspector → Go to → BIM → Property Browser**, selecting a roof member showed object 6464, `IfcBeam`, a GUID, and its source ID. The selected beam highlighted in the viewport. |
| Discipline visibility | **Partial.** **Discipline preset → MEP x-ray** hid Tekla House's surfaces while the selected-object mark remained. **No preset** restored the building. These Tekla files lack authored pipe, duct, cable, and electrical classes, so this verifies the preset switching and restoration, with positive MEP coverage still required. |
| Review plan linework through the building | **Verified for plan linework.** Toggle **Floor plan overlay**, turn off **Floor plan depth test**, then change **Floor plan elevation** from **Projected on ground** to **Source elevation**. In the live IFCX view, linework moved from below the building to source-derived levels. The camera menu's **Orthographic → Front** showed horizontal plan marks edge-on. Switching projection substantially zoomed the view. The dedicated **BIM Elevation View** exposes fixed directions and a fitted view separately. |
| Review water and electrical routes at their actual heights | **Missing in the floor-plan layer.** In the synthetic Front orthographic capture, the wall, water mesh, and electrical mesh bases projected to rows 348, 256, and 139. With all three on the same labelled storey, their magenta plan segments landed on rows 346–348. The extractor ignores native curves and points, and uses elevation and storey to select plan draws. The discipline filter applies to model surfaces. Native MEP geometry can be inspected where import supports it. Real water and electrical networks and discipline filtering of their model geometry remain **unverified** in this audit. [Synthetic capture](images/workflow-audit/mep-front.png) · [Floor-plan extraction](../src/renderer/bim/BimManager.cpp) |
| Cut a section | **Verified in Deferred.** In **Clip / Cap / Hatching**, **Section plane** with axis Y and offset `35.211` cut the front orthographic view. Unchecking it restored the lower geometry. The fixed-camera renderer comparison below measures geometry clipping and section graphics separately. |
| Save and restore a design review view | **Partial.** **Viewpoints → Capture viewpoint** stored the orthographic view and selected `IfcBeam`. After disabling the Y section, **Restore viewpoint** reported success and kept the selection, but the section stayed off. Viewpoint state also omits the box clip and floor-plan options. Record those settings and reapply them after switching views. [Stored viewpoint state](../include/Container/utility/GuiManager.h) |
| Hand off a view | **Partial.** **Viewpoints → Export current BCF** wrote a local `.bcfv`. The XML contained the orthographic camera and one selected IFCX component identity, with zero clipping planes despite the active section. The model path is stored for same-model identity checks. Rebinding selection and filters after relocating the same model, BCF archive exchange with another application, and independent drawing review are **unverified** here. **BIM Drawing Export → Export SVG** supports the storey-filtered plan. [Export evidence](images/workflow-audit/evidence.json) · [BIM workflows](ifc-import.md) |

The service-route overlay added after this audit is verified with a generated
IFC4 model. In front orthographic screenshots, both Forward and Deferred
measured the sloped water run at 1.182 m and 2.141 m at its endpoints. Both
measured the same-storey cable at 3.005 m along its length. The regression also
checks the right elevation, discipline toggles, clipping, storey filtering,
source selection in both projections, and exact restoration of the original
floor-plan image. Set `CONTAINER_RUN_GPU_BIM_SERVICE_ROUTES=1` and run
`bim_service_routes_gpu_regression` through CTest to reproduce the checks.
[IFC fixture and image checks](../tests/validation/bim_service_routes_runtime_regression.py)

## Editor and design

| Workflow | Result and evidence |
| --- | --- |
| Navigate the hierarchy and select an object | **Partial.** The scripted editor replay verified selection, hierarchy reparenting, and visibility in both raster engines. **View → Scene hierarchy** and **Scene Controls → Go to → Scene hierarchy** reach the same hierarchy. Rows expose visibility and focus. The **Selection** shortcut opens numeric transform controls. With the hierarchy focused and no active widget, F2 edits the selected row name and Escape cancels the draft. Manual hierarchy interaction on the glTF is unverified. [Hierarchy and selection](current-editor-controls.md#select-and-edit-objects) |
| Isolate one object while preserving the prior view | **Partial.** BIM has **Isolate selected**. glTF has per-row visibility and a focus action. A reversible solo action for the selected glTF subtree is missing. Use row visibility or a render setup for a planned presentation state. [Hierarchy controls](../src/utility/GuiManager.cpp) |
| Apply precise moves, rotation, and scale | **Partial.** The scripted replay verified translate, rotate, scale, cancel, undo, and redo across 37 captures per raster engine. The command bar provides **Select**, **Move**, **Rotate**, and **Scale**. **Tool settings → Snap transforms** uses increments of 0.25 scene units, 15°, and 0.1 for the respective tools. **Selection** exposes Position, Rotation, and Scale. Manual snapping and keyboard shortcut use remain unverified. [Precision controls](current-editor-controls.md#select-and-edit-objects) |
| Arrange and reopen the workspace | **Partial.** Resizing floating **Scene Controls** worked in the live IFCX window and wrote window position and size to `imgui.ini`. The build has no dockable workspace or named workspace serialization for the open scene, camera, selection, and panel layout. The floating panel's size after an independent restart is unverified. Reopen the model and use an authored camera, BCF viewpoint, or render setup to restore the relevant scene state. |
| Complete the workflow with the keyboard | **Partial.** The editor exposes F2, F5, Ctrl+S, Ctrl+Z, and Ctrl+Y or Ctrl+Shift+Z. Full Dear ImGui keyboard navigation is not enabled in the app initialization. The Windows accessibility snapshot of the focused Open model dialog returned only the top-level window, so it did not expose the focused path field. End-to-end keyboard-only completion is **unverified**. |
| Measure and annotate in units | **Partial.** **BIM → Measurements** computes selection bounds and two-point distances. Its X/Y/Z, Distance, and bounds volume readouts have no unit suffix. **Georeference and Units** exposes source scaling separately. Persistent unit-labelled measurement annotations and an equivalent glTF dimension tool are missing. [BIM editing controls](current-editor-controls.md) |
| Work in orthographic and authored camera views | **Verified.** The menu beside the orientation cube switched the live IFCX view to **Orthographic → Front**. The render-setup regression restored the glTF's authored perspective **Draft camera** and orthographic **Review camera** with matching camera matrices. Source confirms the other direction controls and the **Go to → Animation / authored cameras** route. [glTF camera authoring](gltf-camera-authoring.md) |
| Set up different looks and presentation layouts | **Partial.** **Go to → Material variants**, **Lights**, and **Render setups** expose model variants, light edits, and named view presets. Reopening the two saved looks reproduced pixel-identical previews, and Save As preserved the primary glTF's base material and visibility. Light edits, cancellation, undo and redo also passed across 22 captures per raster engine. Free-camera pose, arbitrary light overrides, capture size and format, and workspace layout live outside the sidecar. Save scene edits with **Save As**, use an authored camera, and retain export settings with the capture job. [Render setup fields](../include/Container/renderer/scene/RenderSetup.h) |

### Measurement review follow-up

The Windows Release checks below exercise the measurement and review tools
added after this audit. [Tracker #498](https://github.com/semihguresci/VulkanSceneRenderer/issues/498) · [Reproduction commands](build-and-test.md#measurement-review-release)

- The installed pickers measured the same sheet and box in millimetre IFC and
  metre glTF at 2× import scale. Both returned 2 m and 3 m ruler segments,
  a 90° edge and point angle, and 6 m² of open sheet with a 10 m boundary.
  The closed box had 52 m² of surface area, zero boundary loops, and
  24 m³ of enclosed material volume.
- One mixed-source project kept its geometry-bound 2 m IFC and glTF rulers
  through a folder move and a byte-identical IFC relink. An interrupted second
  checkpoint recovered the first complete edit. The saved recovery reopened
  with both sets of anchors, millimetre and centimetre display units, the
  selected IFC element, and its section. The source and manual-save hashes
  still matched. [Project recovery regression](../tests/validation/review_project_windows_runtime_regression.py)
- The keyboard-only Release check ran at native 144 DPI and restored a 2 m
  ruler after a 3 m correction. Its CSV and BCF exports confirmed the restored
  value, IFC selection, and 0.25 m clipping plane. [Keyboard review](build-and-test.md#windows-keyboard-review)
- In Forward and Deferred raster, the sectioned-view checks reopened relocated
  IFC and reproduced the restored cut. An independent Python reader verified
  the selected GUID, camera, and retained geometry for a section, reversed
  section, box, and unclipped view. A separate .NET schema check validated
  all 20 standard BCF viewpoint files. [BCF regression](../tests/validation/bim_bcf_section_viewpoint_runtime_regression.py)

## Rendering and capture

The viewport was 640 × 480 in Lit mode, using 1× MSAA, TAA and bloom off, manual exposure and the Khronos 1.4.363 synchronization validation layer. Tekla used camera `(90, 53, 50)` toward `(31, 13, −19)`, FOV 45°, exposure 0.25. The glTF material scene used `(0, 1.8, 6.5)` toward `(0, 0.8, 0)`, FOV 45°, exposure 1. Both reference engines used 4 samples per frame, 16 samples per pixel, seed 23, and 4 bounces. The receipts record image and sample settings. The evidence file contains the shared camera matrices.

### Fixed-camera Tekla House comparison

These four viewport PNGs show **frame 12** of the
[recorded sequence](images/workflow-audit/tekla-sequence.json) at revision
`6463e46d`. The audit used Tekla House **IFCX**. For the separate native
STEP IFC import, see the [structural views](ifc-import.md#inspect-a-native-step-ifc-model).

| Forward raster | Deferred raster |
| --- | --- |
| ![Forward raster with magenta plans spanning the Tekla House storeys](images/workflow-audit/tekla-forward-raster.png) | ![Deferred raster from the same camera with the plan lines visible through the structure](images/workflow-audit/tekla-deferred-raster.png) |
| **Vulkan ray tracing pipeline** | **Inline ray-query path tracing** |
| ![Vulkan ray tracing at 16 samples per pixel with bright magenta plan lines](images/workflow-audit/tekla-ray-tracing.png) | ![Inline path tracing at 16 samples per pixel with the same plan overlay](images/workflow-audit/tekla-path-tracing.png) |

The audit deliberately used **magenta** for the floor-plan lines, with full
opacity, a 2 px stroke and depth testing off. That makes even the far edges
visible through the building. Look along the front slab edge above the piles
to compare line placement. The reference captures still show sampling noise
in the shaded surfaces. For everyday review, [filter the plan by storey and
enable depth testing](current-editor-controls.md#compare-a-floor-plan-and-a-section).

The table compares each technique with its own previous frame in the
sequence. Turning on the plan changed 61,330 pixels in each case. This count
measures overlay coverage. The shaded images can differ between techniques.
The next step clipped geometry at Y = 13, then enabled the section visual,
cap, hatch and markers together. [Reproduce the comparison](#reproduce-the-capture-comparison).

| Active technique | PNG floor-plan toggle | PNG section graphics toggle | EXR geometry clip | Frame 12 settings |
| --- | ---: | ---: | ---: | --- |
| Forward raster | 61,330 | 1,135 | 10,577 | [Forward](images/workflow-audit/tekla-forward-raster.png.capture.json) |
| Deferred raster | 61,330 | 1,135 | 12,541 | [Deferred](images/workflow-audit/tekla-deferred-raster.png.capture.json) |
| Vulkan ray tracing pipeline | 61,330 | 0 | 17,478 | [Vulkan ray tracing](images/workflow-audit/tekla-ray-tracing.png.capture.json) |
| Inline ray-query path tracing | 61,330 | 0 | 17,478 | [Path tracing](images/workflow-audit/tekla-path-tracing.png.capture.json) |

**Viewport PNG is verified** for the listed modes with `source: viewport`, `colorSpace: sRGB`, and `includesUi: false`. The floor plan recorded one source-elevation draw on the presentation route. This confirms visible Forward linework for the pinned Tekla control, which does not establish the source or settings of the original Forward report. [Forward BIM report #226](https://github.com/semihguresci/VulkanSceneRenderer/issues/226)

**Scene-linear EXR is verified** for the listed modes with `source: raster-scene-composite` or `path-trace-mean`, `colorSpace: linear-sRGB`, and `includesUi: false`. The floor-plan toggle and the section graphics toggle each changed zero EXR pixels. Clipping geometry changed EXR pixels in every mode. The reference backend kept 16 samples per pixel across presentation changes and restarted accumulation for clipping. A composited viewport PNG is the handoff for linework and review graphics. [Image export](display-and-image-export.md)

**Section parity is partial.** Forward and Deferred drew the enabled section graphics as a group. Both reference backends clipped geometry and produced a pixel-identical PNG when the section graphics were enabled. The raster comparison measures the combined effect of cap, hatch, grid, and marker. [Reference overlay limits](reference-path-tracing.md)

**Material coverage is limited to the fixture.** The lit glTF exposed the masked geometry, alpha-blended panes over the opaque cube, and the emissive surface in the viewport captures. The dedicated refraction and material regressions provide their own optical-material and extension coverage. [Raster glass #439](https://github.com/semihguresci/VulkanSceneRenderer/issues/439) · [Reference rendering](reference-path-tracing.md)

**Device fallback is verified for the forced inline case.** Requesting `path-tracing --no-ray-query` logged that inline ray queries were unavailable, activated Deferred raster, and produced a raster viewport receipt without reference metadata. Native Vulkan ray tracing was available on the RTX 2080 SUPER. Its first pipeline compile took 157.5 seconds on this host. The two reference engines reported zero unsupported and rejected samples in the audited scenes. The run does not cover fallback behavior on another vendor's driver or on a device that lacks the native ray tracing pipeline. [Cross-vendor qualification #80](https://github.com/semihguresci/VulkanSceneRenderer/issues/80)

The capture matrix completed 17 validated executions and 41 captures. Telemetry confirmed identical unjittered camera matrices within each scene and the pinned revision for every capture. Synchronization validation reported zero errors. Each linked PNG has its matching `.png.capture.json` alongside it. [Capture evidence](images/workflow-audit/evidence.json)

### Lit floor-plan parity on native IFC and IFCX

The [native Tekla replay](../tests/validation/bim_native_floor_plan_raster_regression.py)
holds the camera fixed across live Deferred and Forward switches in Lit.
It checks the default dark 1 px projected plan at 85% opacity and a separate
source-elevation plan with depth testing enabled. Each overlay is measured
against its own engine's disabled frame. The test verifies the loaded file,
selected rendering technique, retained settings, and submitted draw pipeline.

| Tekla House format | Default projected line pixels in each engine | Depth-tested source line pixels in each engine |
| --- | ---: | ---: |
| STEP IFC | 34,350 | 23,132 |
| IFCX | 13,431 | 11,485 |

The projected masks matched pixel for pixel across both raster engines and
after toggling the Forward overlay off and on. These measurements used the
RTX 2080 SUPER, 640 × 480, 1× MSAA, TAA off, and Vulkan synchronization
validation. The original reported session still needs its build, model, and
overlay settings to reproduce it. [Forward BIM report #226](https://github.com/semihguresci/VulkanSceneRenderer/issues/226)

Set `$tekla` to the directory containing the two pinned models above. Run the
command with Python, NumPy, Pillow, and the Khronos Vulkan validation layer.

```powershell
$env:CONTAINER_RUN_GPU_BIM_FLOOR_PLAN = '1'
python -B tests/validation/bim_native_floor_plan_raster_regression.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --models $tekla --output out/tekla-floor-plan-replay
```

The replay writes matching viewport PNGs, capture sidecars, and `results.json`
under a new run directory. The report records both model hashes and the exact
renderer build.

A separate Windows replay used a temporary instrumented build to locate and
click the actual **Rendering Engine** and **Floor plan overlay** controls.
With the same Tekla IFCX model in Lit at 1440 × 1080, 4× MSAA, and TAA off,
the projected plan occupied 45,854 pixels in Deferred and 45,855 in Forward
with 99.9978% mask overlap. Toggling the plan off and on in Forward restored
its mask exactly, as did switching back to Deferred. Six viewport PNGs and
their sidecars confirmed the requested engine and overlay state with Vulkan
synchronization validation enabled.

### Reflections, transmissive glass, and service routes

The `bim_floor_plan_ssr_glass_gpu_regression` CTest checks a source-elevation
plan while screen-space reflections and glTF transmission are active at 4×
MSAA. It switches to Forward with depth testing retained and verifies the
submitted per-sample transparency route. The depth-disabled control must
show lines behind each covering surface. The depth-tested case must keep
the exposed lines and occlude the covered lines in both engines.

The [service-route regression](../tests/validation/bim_service_routes_runtime_regression.py)
also checks Front and Right orthographic views in both raster engines. In the
Right view, measured centerlines were within 1.3 cm of the authored water
route elevation and 0.6 cm of the electrical elevation in both engines.
The replay checks that each discipline can be hidden independently.

## Proposed follow-ups

Ranked by workflow impact, with validation dependencies called out where needed.

| Rank and area | Reproduction | Acceptance and dependencies |
| --- | --- | --- |
| 1. Editor usability · Clipboard errors can end the session | Put image data without a Unicode text representation on the Windows clipboard and paste into **File → Open model → Model path**. The audit observed the equivalent failed GLFW text conversion condition. Run a separate Windows check with a helper briefly holding the clipboard open. | Failed reads leave the process, dialog, draft path, and original scene intact. Logs distinguish the failed read without recording clipboard contents. A subsequent valid Unicode path paste loads a model. Keep API return-value checks for fatal window initialization errors. |
| 2. BIM support · Review water and electrical routes at authored elevation | Author a wall, a water run, and an electrical run on one storey at three known heights, including a native curve. Compare **Source elevation** in Front orthographic with the model geometry. Change discipline visibility. | A side-view capture places every route at its authored height within the stated tolerance. Plumbing and electrical visibility act independently with a separate control for the floor plan. Keep the existing projected plan and storey behavior. Use a labelled IFC/IFCX fixture containing both mesh and native curve representations. |
| 3. BIM support · Save and transfer sectioned review views | Capture a view with a Y section, box clip, floor-plan style, and selected element. Change all four and restore. Export/import the view again, first against the original path and then a byte-identical relocated model. | The in-session view and supported persisted fields reproduce the camera, selection, clipping, and overlays. Export a BCF clipping plane in the standard location. Define any renderer-specific data in the project's sidecar. A relocated compatible model resolves an unambiguous GUID and an unrelated model retains its safety check. Test a BCF round trip with an independent reader. |
| 4. Rendering parity · Show BIM section graphics in both reference engines | Fix the camera and section plane, then toggle section visual, cap fill, and hatching in the two raster and two reference modes. Repeat the display change with a raw EXR capture. | Each documented annotation has a distinguishable viewport PNG witness across engines. Changing presentation-only graphics preserves raw scene-linear pixels and reference accumulation. Actual geometry clipping still changes the raw export. Reuse the Vulkan backend and fixed-camera evidence in this audit. [Current reference overlay support](reference-path-tracing.md) |
| 5. Editor usability · Complete an editing workflow with the keyboard | From a fresh app, attempt to open a model, navigate its hierarchy, focus a numeric field, change a transform, undo, and save using only the keyboard. | Visible focus reaches menu, hierarchy, and field in a documented order. Text editing does not trigger viewport commands. Escape dismisses the active control and undo restores the exact transform. Inspect whether the Windows accessibility tree can expose useful identities as a separate validation path. |
| 6. Editor usability · Restore a workspace and isolate a glTF object | Arrange multiple panels, select a child, switch to orthographic, close the app, and reopen. Try soloing the child while another child is already hidden. | A user-saved workspace restores the panel layout and scene context after restart or gives a clear missing-model status. A glTF solo action restores the exact pre-isolation visibility state. Layout persistence and scene edits have distinct undo behavior. |
| 7. Design support · Preserve scale and measurement units | Switch the Tekla camera from Perspective to Front orthographic and measure a known span in equivalent metre and millimetre IFC models. Compare with a 1 m glTF fixture. | Projection conversion preserves the framed target within a documented tolerance or offers a visible fit action. Distance, area, and volume show explicit units and correct conversions. Repeat after reopening a measurement annotation. Add an orthographic side drawing witness if SVG elevation export is included. |
| 8. Design and delivery · Replay a presentation preset | Capture a free camera and a changed area light, export a PNG, then close and reopen the named render setup. | A named deliverable restores its camera, light, independent capture settings, and output route. Compare camera matrices, light values, size, and format receipts across sessions. Keep primary glTF export independent of preview-only state. [Prior glTF survey #121](https://github.com/semihguresci/VulkanSceneRenderer/issues/121) · [Light links #442](https://github.com/semihguresci/VulkanSceneRenderer/issues/442) |
| 9. Rendering tooling · Keep the capture schema in sync | Validate a capture event with `technique: "ray-tracing"` against the repository schema, then replay it. The schema enum omits the value that the parser and native backend regression accept. | All four canonical technique IDs pass schema and parser validation. An invalid ID fails both. Run the native backend switch regression alongside a schema fixture. [Capture schema](../tests/fixtures/rendering/temporal_capture.schema.json) · [Native backend regression](../tests/validation/native_vulkan_ray_tracing_runtime_regression.py) |

## Reproduce the capture comparison

Run this from the repository root in PowerShell. Point `$exe`, `$tekla`, and `$validationBin` at the built renderer, pinned IFCX file, and Khronos layer directory. The renderer writes the PNG/EXR, a `*.capture.json` receipt, and `*.telemetry.json` for each sample. The supplied [Tekla sequence](images/workflow-audit/tekla-sequence.json) maps frame 6 to base, 12 to plan, 18 to geometry clip, and 24 to section graphics.

```powershell
$sequence = (Resolve-Path '.\docs\images\workflow-audit\tekla-sequence.json').Path
$output = (New-Item -ItemType Directory -Force '.\out\workflow-audit').FullName
'khronos_validation.validate_sync = true' | Set-Content "$output/vk_layer_settings.txt"
$env:VK_LAYER_SETTINGS_PATH = $output
$env:VK_LAYER_PATH = $validationBin
$env:VK_INSTANCE_LAYERS = 'VK_LAYER_KHRONOS_validation'
$env:VK_LOADER_DEBUG = 'layer'
$common = @('--hidden', '--no-ui', '--validation', '--screenshot-viewport', '--import-scale', '1',
    '--width', '640', '--height', '480', '--msaa', '1', '--no-taa', '--no-bloom', '--no-ddgi',
    '--display-mode', 'lit', '--camera-fov', '45', '--environment-intensity', '1',
    '--directional-intensity', '2', '--fixed-dt', '.016666667', '--path-spp', '4',
    '--path-samples', '16', '--path-bounces', '4', '--path-seed', '23')
foreach ($mode in 'forward-raster', 'deferred-raster', 'ray-tracing', 'path-tracing') {
    foreach ($extension in 'png', 'exr') {
        & $exe @common --model $tekla --render-technique $mode --exposure '.25' `
            --camera-position 90 53 50 --camera-target 31 13 -19 --capture-sequence $sequence `
            --screenshot "$output/tekla-$mode-$extension.$extension" *> "$output/tekla-$mode-$extension.log"
        if ($LASTEXITCODE -ne 0) { throw "Capture failed for $mode ($extension)" }
    }
}
```

For the glTF material witness, repeat with `models/validation/taa_scene.gltf`, the material camera and exposure above, and `--capture-frame 6` in place of `--capture-sequence`. Compare `technique` and `camera.unjitteredViewProjColumns` in telemetry, `referencePath.backend` and sample diagnostics for reference modes, and `bimFloorPlanImageRoute` and `source` in receipts. Count differing RGB pixels between equal-sized decoded capture pairs. Keep the original linear values when comparing EXRs.

For the MEP side view, reuse `$common` with `--model mep-camera.gltf`, `--gltf-camera-node 4`, `--bim-model mep-heights.bim`, `--render-technique deferred-raster`, and `--capture-sequence mep-sequence.json`. Frame 4 supplies the geometry-only baseline and frame 8 enables the linework. The water mesh is on the left, the wall is in the center, and the electrical mesh is on the right. [Orthographic camera](images/workflow-audit/mep-camera.gltf) · [Same-storey meshes](images/workflow-audit/mep-heights.bim) · [Capture sequence](images/workflow-audit/mep-sequence.json)

Generate the editable camera and variant scene with `python -B tests/validation/render_setup_runtime_regression.py --renderer <exe> --output <new-folder> --generate-only`. To exercise capture, save, reopen, and preview restoration, set `CONTAINER_RUN_GPU_RENDER_SETUPS=1` and omit `--generate-only`. The eight CPU checks for this audit were `scene_edit_history_tests`, `scene_graph_edit_tests`, `camera_projection_controls_tests`, `camera_view_pose_controls_tests`, `bcf_viewpoint_tests`, `technique_debug_model_tests`, `scene_hierarchy_ui_tests`, and `light_edit_controls_tests`. Build those targets and pass their names as alternatives to `ctest --test-dir <build> --output-on-failure -R`. All eight passed.
