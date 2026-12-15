# VulkanSceneRenderer documentation

Start with the [project overview](project-overview.md) or go straight to
[building from source](build-and-test.md#requirements). If you have a Windows
package, check [which features your build includes](capabilities.md#build-and-release-availability)
and follow the [installation guide](windows-package-quick-start.md#install-or-extract).

## Open a model and save your work

1. [Open a model](current-editor-controls.md#load-merge-and-save) with
   **File → Open file…** or choose **Open folder…** to search subfolders.
2. Select a surface to [edit its material](current-editor-controls.md#edit-materials)
   or [measure the geometry](current-editor-controls.md#measure-model-geometry).
3. Use **Save As** for an [edited glTF or GLB](gltf-scene-export.md#saving-from-the-application).
   To keep review notes and measurements with those edits, [reopen the export
   and save a review project](review-project-format.md#save-both-artifacts-and-reopen-the-review).
   [Collect Project](collect-project.md#prepare-a-folder) copies the saved review
   and its source files for another reviewer.

## Choose a workflow

| Task | Start here | Next step |
| --- | --- | --- |
| Inspect IFC floors | [Read a Rame Tower plan](ifc-import.md#read-a-floor-plan-in-rame-tower) | [Compare a plan with a cutaway](current-editor-controls.md#compare-a-floor-plan-and-a-section) |
| Coordinate IFC models | [Load several disciplines](ifc-import.md#review-several-ifc-disciplines-together) | [Track a clash across revisions](bim-coordination.md#save-and-rerun-a-check) or [compare wall quantities](ifc-quantity-takeoff.md#try-two-walls-with-the-same-globalid) |
| Validate model information | [Check a two-metre wall](bim-ids-validation.md#check-a-two-metre-wall) | [Compare numeric requirements across IFC units](bim-ids-validation.md#numeric-comparisons) |
| Inspect surveyed terrain | [Open the bundled Belval section](belval-site-section.md#open-the-example-offline) | [Explore the district](belval-district-map.md) or [check scan alignment](scan-to-bim-replay.md#measure-image-and-placement-agreement) |
| Walk through Belval | [Open the textured campus](belval-district-map.md#walk-through-the-campus) | [Compare the streamed terrain flight](gaussian-tile-manifest.md#reproduce-the-belval-flight) |
| Evaluate a neural capture | [Inspect visibility and clipping](neural-site-captures.md) | [Compare the baked grid with direct inference](neural-radiance-fields.md) |
| Render a still | [Path trace a Cornell room](reference-path-tracing.md#checking-the-camera-and-indirect-light) | [Export a graded PNG or linear EXR](display-and-image-export.md) |
| Review an animated camera | [Select a clip or camera](current-editor-controls.md#play-animation-or-choose-an-authored-camera) | [Check the rest pose](gltf-camera-authoring.md#comparing-the-clip-and-rest-pose) or [export a video](display-and-image-export.md#export-a-timestamped-video) |
| Record sensor data | [Run the inspection-room simulation](bim-live-robot-sensors.md#run-the-inspection-room-demo) | [Record a Windows dataset](bim-robotics-preview.md#record-a-dataset-on-windows) or [automate capture from Python](local-capture-api.md#call-from-python) |

## What to look for in the viewport

| [Compare service heights](images/readme/README.md#traced-bim-plans-and-elevations) | [Read the live robot sensors](bim-live-robot-sensors.md#read-the-preview) |
| --- | --- |
| ![Front elevation with amber conduit above a cyan water pipe](images/readme/bim-services-elevation-path.png) | ![Inspection-room viewport with a blue camera outline beside RGB and depth images](images/readme/robot-sensors-docked.png) |
| Enable **Service route overlay** and choose **Modeled heights** in the front elevation. The amber electrical centerline is 35 cm above the cyan water main. | Follow the blue camera outline through the opening. **Split** shows color and depth from the same simulated camera tick. |

## Develop and verify a change

- **Find the code.** Trace the [frame flow](architecture.md#frame-flow) and
  [component boundaries](architecture.md#ownership-boundaries). Check the
  [coordinate conventions](coordinate-conventions.md) before changing projection or culling.
- **Test the result.** [Run the relevant suites](build-and-test.md#tests),
  [compare rendered images](development-guide.md#compare-rendered-images)
  and [inspect GPU timings](renderer-telemetry.md#runtime-view).
- **Qualify a build.** [Verify the package](build-and-test.md#package-verification)
  and [read the candidate evidence](candidate-qualification.md#read-the-evidence).

## Historical results

The [workflow audit](workflow-audit.md), [feature validation history](feature-parity-progress.md)
and [consolidation review](consolidation-evidence.md) record results for specific
revisions. For current interfaces and release coverage, use the
[capability map](capabilities.md).
