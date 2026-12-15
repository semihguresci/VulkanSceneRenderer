# Current editor controls

Use **Inspector** to open Scene Controls. From there you can
[load a model](#load-merge-and-save), [edit materials](#edit-materials),
[compare storeys](#compare-a-floor-plan-and-a-section),
[check service heights](#read-service-heights-from-the-side) or
[inspect triangle edges and normals](#inspect-triangle-edges-and-normals).
The [UI/UX design guide](ui-ux-design-guide.md) covers proposed changes.

## Find a tool

![Tekla House in the viewport with cyan plan lines, the orientation cube and Scene Controls docked on the right](images/readme/editor-docked.png)

In this [Tekla House STEP IFC capture](images/readme/README.md#docked-editor-captures),
**Select** is active on the command bar. Use the camera menu beside the cube
to change the view, then **Go to** in the right dock to jump to a tool.
The cyan lines show the plans at their source elevations. The status bar
identifies **Path tracing** as the active engine.

In **Rendering Engine**, select **Vulkan ray tracing** for the native Vulkan
pipeline or **Path tracing** for inline Vulkan ray queries. Both progressively
accumulate samples on supported hardware. Hover over either entry for backend
details. Unavailable engines show the reason. The status line shows attempted
samples and unsupported/numerical diagnostics. Camera, scene, material and light
edits restart accumulation. Exposure remains a display control. See the guide
for supported surfaces and command-line sample and bounce settings.
[Reference path tracing](reference-path-tracing.md)

Alpha-blend opacity and double-sided alpha masks are supported in path tracing,
including shadow rays. Thin-walled optical transmission supports tint, roughness,
textures and multiple panes. Closed homogeneous solid glass supports refraction
and distance-based absorption, including nested volumes and cameras inside them.
Dispersive solids bend red, green, and blue paths differently. See
[reference path tracing](reference-path-tracing.md) for topology and material limits.
Use **Reload Shaders (F5)** to load rebuilt shader files into an open editor.

The editor uses the same **File**, **Edit**, **View**, and **Render** menus and
command bar when robot sensors are active. **Inspector** on the command bar
shows or hides **Scene Controls**. Drag panel tabs to dock or float Scene
Controls, Folder Assets, Dataset Recipe, Capture Jobs, Dataset Review,
Assistant Surfaces, Renderer Diagnostics, Robot Sensors, Camera player, BIM Equipment, and BIM
Twin Replay.
Choose **View → Reset workspace layout** to rebuild the default docks.
The arrangement is saved in `imgui.ini`, separately from the scene or review
project. The desktop editor normally uses `%LOCALAPPDATA%/VulkanSceneRenderer`
on Windows and `$XDG_CONFIG_HOME/VulkanSceneRenderer` or
`~/.config/VulkanSceneRenderer` on Linux. An existing `imgui.ini` in the
working directory continues to support portable layouts. Hidden and scripted
captures use their working directory. Launch with `--editor-layout FILE.ini`
to choose a named layout independently of the launch directory.
[Live robot sensors](bim-live-robot-sensors.md)

Open **View → Video review**, then choose **View → Dock Video below Scene
Controls** to keep both panels visible beside the Vulkan viewport. Drag the
splitter to resize them. The dock placement is restored when Video review is
opened again in the saved workspace. Open a recording from Video review. Its
preview stays at the top of the panel. Scroll down to reach the seek controls
and stream details in a short dock. [Local video playback](display-and-image-export.md#review-a-local-video)

The [Windows replay](../tests/validation/editor_shell_windows_runtime_regression.py)
and [Linux X11 replay](../tests/validation/docked_editor_shell_x11_runtime_regression.py)
use the same [local model and video fixture](../tests/validation/editor_shell_fixture.py).
They exercise docking, selection, undo, resize, model replacement and layout
restore through native window events. Run the Windows replay from a Visual
Studio developer shell and the Linux replay on an isolated X11 display with
Xvfb and `xdotool`. Each writes PNGs and a JSON report.

Open **View → Camera player** to display live cameras and recorded tracks
together. Adjust **Columns**, pin a tile, or use the shared session timeline
for archives with a clock mapping. [Camera player controls](bim-live-robot-sensors.md#play-live-and-recorded-cameras-together)

Use the menu beside the viewport orientation cube to switch between
**Perspective** and **Orthographic**. The switch keeps the camera in place
and matches the view scale at the selected object, or at the scene centre
when nothing is selected. Switching back to Perspective after zooming in
Orthographic adjusts the perspective field of view to match that scale.

Press **F** to frame the selection or **Home** to reset to the scene bounds.
Click a compass axis or choose a **Direction** preset beside the orientation
cube to look from a fixed direction. With a directly selected glTF camera,
these actions and projection changes copy its current position, orientation,
and lens into the viewport camera before applying the requested action.
Deactivate a render setup that supplies the authored camera or exit an active
camera preview to use these controls.

The **Scene Controls** panel has its own navigation shortcuts.

- **Go to** scrolls to an existing section and opens its main header where needed. It does not switch renderers, change selection or change the scene.
- **Selection** jumps directly to the selected object's controls and opens its transform section.
- **Material** jumps directly to the material inspector, including Assign and Make unique.

The rest of Scene Controls remains one scrollable panel. Resize or move it as
needed. Go to remains available while scrolling. Unavailable glTF scene,
material-variant and BIM routes explain what must be loaded.

Resize recreates the Vulkan presentation targets. The renderer retains the
scene and layout while it retires the old GPU work. Closing **Video review**
releases its preview textures after their render fences retire. Viewport-only
PNG includes the whole scene view, while a capture with editor UI includes
the video panel. A lost Vulkan device terminates the renderer with a restart
message. Reopen the saved project and layout after restarting.
[Capture options](display-and-image-export.md)

**View → Renderer Diagnostics** or **Ctrl+Shift+D** opens and focuses the
dockable debug window. Open **Actions** in the panel to float it, dock it,
expand it to the editor work area, or restore its previous placement. These
commands are also in **View**. Narrow docks use a section picker beside
**Actions**. **Overview** shows viewport state and alerts beside frame timings
and history when the panel is wide enough. If a debug view is active, choose **Return to Lit** or
**Return to Beauty**. Use **Blocked passes** or **Warnings and errors** to jump
to the corresponding filtered list. **Window** shows native window state,
display and refresh rate, UI scale, Vulkan present mode, and current client,
framebuffer, and back-buffer sizes. **View changes** jumps from the latest
event to the full history. Use **Back to summary** to return to the top.
Expand the headers for device, display, Windows window DPI, and Vulkan details.
Use **Actions → Copy window details** to copy these fields. In **Timing**,
use **Pause timing** to inspect one frame and its history while rendering
continues. **Actions** also copies live frame details or saves a text report
using the system file picker. [Renderer Diagnostics](renderer-telemetry.md)

**View → Assistant Surfaces** replays local A2UI 1.0 messages as docked forms and
results. The GPU timing example shows model updates and reads live renderer
telemetry when you activate its timing button. **Inspection** shows saved
tolerance results and opens explicitly linked recording frames in Camera
player. [A2UI editor surfaces](a2ui-editor-surfaces.md#review-inspection-results-and-camera-evidence)

Open **View → Camera Placement** to compare perspective cameras against
labelled targets in a glTF assembly or targets in an IFC model or federation.
For a weighted BIM layout, set target requirements for image density, distinct
views, and surface coverage. Evaluate the eligible cameras, set a budget, and
choose **Optimize layout** to see gains and unmet targets. Outdoor coverage uses
a registered ground DTM and an optional dated surface DSM. Switch between the
calibrated image and the overlay in **3D overview**. Save the recipe or export
the chosen calibrated camera specs for capture.
[Camera placement](camera-placement.md)

Open **View → Dataset Recipe** to label a glTF assembly for calibrated
capture. Select occurrences in the viewport or hierarchy, then assign them
to classes in the dock. Set the camera, variation ranges, seed and sample
count before rendering a preview. The editor saves the same portable recipe
and label files used by the capture CLI. [Author and preview a dataset recipe](sensor-camera-datasets.md#author-a-recipe-in-the-editor)

Open **View → Capture Jobs** to start a saved recipe, see committed samples,
cancel after the active sample, or reopen a batch for recovery. **Review
frames** opens **Dataset Review**. Inspect the recorded pixels, switch sensor
channels, and load exported masks and boxes on the same image grid.
[Monitor a capture and review annotations](sensor-camera-datasets.md#monitor-a-capture-and-review-annotations)

Open **View → BIM Equipment** to bind gateway channels to a selected IFC
occurrence and inspect their values, units, timestamps and quality. Open the
recording from the same dock and use **BIM Twin Replay** to review outages and
recovery. [Bind equipment channels](bim-twin-ingest.md#bind-equipment-channels)

## Review by keyboard

The GLFW window collects native input and Dear ImGui updates panel capture
before the viewport tool processes that event batch. **F4** returns focus to
the viewport. Picking converts logical cursor coordinates to the current
framebuffer scale for the Vulkan view. Selection and undo belong to the scene
editor. Foreground UI actions enter the same renderer request paths as the
rest of the editor. Model and video workers publish results to their owners
before the editor submits a new frame.

Use **Tab** and **Shift+Tab** to move between controls. Use the arrow keys in
menus and result lists, and **Enter** to activate the focused control. The
focus outline shows where the next keystroke goes. Finish or leave a text or
numeric field before using an editor shortcut. **F4** returns keyboard focus
to the viewport for camera and tool controls.

| Shortcut | Action |
| --- | --- |
| **F10** | Open the File menu |
| **Ctrl+O** | Open a model by typing its file path |
| **Ctrl+F** | Find a BIM element by name, type, or GUID |
| **Ctrl+Shift+P** | Inspect the selected BIM element's properties |
| **Ctrl+Shift+M** | Open Measurements and focus available ruler coordinates |
| **Ctrl+Shift+V** | Open BIM Viewpoints at the BCF file field |
| **Ctrl+Shift+E** | Open image export |

Type a model path and press **Enter**. After a BIM model loads, type an element
query in **Find BIM element**, use **Up** or **Down** to change the result, then
press **Enter** to select it. Open **BIM properties** to read the selected
element's metadata and search its extended properties when available.

## Load, merge and save

**File → Open file…** uses the system file picker. **File → Open folder…**
searches subfolders and shows supported files in **Folder Assets**. Search by
name or subfolder, then double-click a row to open the model. **Merge glTF** adds
the selected glTF or GLB to an open glTF scene. The recursive scan and filtering
leave the current scene open while you browse. To enter a path manually, use
**File → Open by path…**, or enter a directory in **Folder Assets** and click
**Scan**.

Open **Go to → Import / save**.

1. Set **Import scale** before loading. Choose a **Sample model**, or enter **Model path** and click **Load model**. Load replaces the primary model; **Reload Default** and **Unload model** operate on that primary model too.
2. To add content to the current scene, use **Import / Merge glTF...**. Enter a `.gltf` or `.glb` path, choose a parent name, and use the file's default scene or enter a scene index starting at zero. Click **Import**.
3. Enter a `.glb` or `.gltf` path in **Save path** and click **Save As**. After a successful save, **Save scene** or **Ctrl+S** saves to that destination.

**Model path** accepts an absolute path to an existing IFC/IFCX model, including
models under another build directory. Testing an existing model needs no copy.
Raw scene-linear EXR export excludes editor selection/inspection annotations;
display image captures retain the normal editor presentation.

Scene export covers all scenes in the primary asset. BIM/USD/VDB sidecars, physics setup and renderer settings use their own formats. Read status/error messages after an operation; a format limitation or failed save is not a successful export.

Use **Go to → glTF scenes** to select a scene from a loaded glTF asset. That chooser is unavailable when no scene list is supplied by the current asset.

In Forward and Deferred raster, `MSFT_lod` switches authored geometry and
material tiers as their projected coverage changes. Picking an alternate tier
selects the original authored node. In **Renderer Diagnostics → Asset streaming**,
the **Geometry LOD** viewport markers show the active geometry tier. The
`geometryLod.authored` entries in PNG capture telemetry also report material
tiers. Save As preserves the authored tier chain and its coverage hints.

The same section has read-only **glTF asset metadata** and **glTF scene metadata** trees. For an imported selection, the Selection and Material sections show separate XMP packets for the node, mesh and current material. Open **Raw packet JSON** for the complete packet, including the namespace context. Missing or invalid references show a message in their own tree. XMP remains separate from the BIM property inspector.

### Review projects

See the [review project format and read-only validator](review-project-format.md)
for supported versions, file checks and a mixed-model reopen example.

Use **File → Save Project As…** to save a `.vsrproject` and **File → Open
Project…** to reopen it. The project records source files, import scales,
placements, active glTF scene, camera, section settings, selection, and review
annotation references. **Save Project** updates the project. **Save scene**,
**Save As** and **Ctrl+S** handle native glTF or GLB edits.

A review can contain a primary glTF or GLB and an IFC or dotBIM source. To start
with both, run the renderer with `--model room.gltf --bim-model structure.ifc`
and then save the project. To open a project directly from the command line, use
`--review-project design.vsrproject`.

For a trusted review with large metadata, start the editor with
`--trusted-metadata --review-project design.vsrproject`. This applies to
all opens, saves and recovery in that launch. Start a fresh session before
opening untrusted input. See [trusted metadata and default limits](bounded-json.md).

Use **Create → Point**, **Polyline**, **Sign**, **Image**, **Note**, or **Model**
to add an object to the review. Open **View → Authored objects** to edit the
object's name, parent, visibility, and local placement, then choose **Apply
object edits**. A parent-only change keeps the object's world placement.
Polyline vertices use the object's local coordinates. Signs and images use
world dimensions and images preserve their source aspect ratio. Notes retain
line breaks. Use the panel's **Duplicate**, **Delete**, **Undo**, and **Redo**
controls for authored edits. Duplicates get separate IDs and placement. Model
and image duplicates share the same project asset.

**Save Project** writes authored objects and verified asset references to the
`.vsrproject`. Keep the model dependencies and images with the project when
moving the folder. Authored models contribute native mesh or BIM geometry to
the review scene. Saved ruler and area measurements keep their calibration
and measurement types.

#### Camera layouts and recorded video panels

**Save Project** stores the **Camera player** layout and recording positions
with the review. Recordings reopen paused. Live tiles reconnect through the
local `--live-cameras FILE` configuration and show **Disconnected** if their
profile is unavailable.

Choose **Place in scene** on a recording tile to add a video panel. Use
**Authored objects** to set its placement and dimensions, attach it to a model
occurrence, or control its own playback under **Recorded video**. Both the
Camera player dock and the positioned overlay are excluded from calibrated
camera outputs.
[Save, move, or relink camera media](bim-live-robot-sensors.md#save-camera-layouts-and-place-recorded-video)

#### Attach review overlays and relink their assets

A point, polyline, sign, image, note, or recorded video panel can be placed
freely or attached to a specific model occurrence. Select a mesh or BIM
occurrence in the viewport, then select the overlay in **Authored objects**.
Open **Occurrence attachment** and choose **Attach to selected occurrence**.
The inspector shows the binding and lets you edit the overlay in the
occurrence's local frame.

The binding records the authored model instance or project source key, its
verified revision, and the occurrence identifier. Two instances can contain the
same occurrence identifier. If the source or occurrence is missing, the
attachment shows **Unresolved**. If the source revision differs, it shows
**Stale revision**. The project keeps the overlay's content, local coordinates,
and last known world placement. To choose another target, select it in the
viewport and use **Rebind to selected occurrence**. Use **Detach from
occurrence** to return the overlay to free placement.

In the image or model inspector, open **Relink shared asset** and use **Browse
replacement…** or enter a local file path. Choose **Inspect replacement**.
Choose **Relink matching asset** if the replacement has the recorded content
and dependencies. Choose **Use as new revision** to deliberately accept changed
content. Relinking updates every object that shares that asset. Attachments
that refer to a previous model revision need review before rebinding.
**Save Project** to keep the updated reference. When you move the project
directory, keep relative paths to models, their dependencies, and images intact.

[Review overlays and calibrated capture](sensor-camera-datasets.md#review-overlays-and-dataset-geometry)

#### Project sources

In **Project sources**, use **Attach BCF reference…** to link a local `.bcf`
or `.bcfzip` archive. **Save Project** records the link. Use the BCF Topics
panel to open the archive.

To move a saved review, choose **File → Collect Project…**. Select whether to
include recordings, preview the files and collect into a new folder. Use
**Verify folder** at the destination, then open `review.vsrproject`. See
[Collect Project](collect-project.md) for missing files and offline checks.
The project stores relative paths where possible and verifies source bytes on
open. **Project sources** lists unavailable files and
unresolved selections.
Choose **Relink source** and inspect the replacement. Matching bytes can restore
the saved selection. A changed source requires **Use as new revision** and keeps
the original object reference marked for review. Save the project to keep the
new source location or revision.

### Recover unsaved reviews

The editor periodically checkpoints unsaved review changes, including
measurements, review annotations, camera and sections, to a local recovery
directory. Untitled reviews with authored objects or verified Camera Player
recordings also get checkpoints. Manual project saves and source assets have
their own files. A normal close with unsaved changes records a final checkpoint.
A manual save retires that session's checkpoints.

On restart, **Project Recovery** shows the newest complete checkpoint for
each interrupted or unsaved session, with its timestamp. Choose **Inspect**
to see changed or unavailable source files and the status of the last manual
save. If a newer checkpoint was interrupted or damaged, the center shows the
older complete checkpoint. **Recover** opens the checkpoint as unsaved work.
Use **Save Project As** when the manual revision has changed or is unavailable.
**Discard** removes the selected session's checkpoints. Reopen the center
with **File → Project Recovery…**.

## Select and edit objects

Open **Go to → Scene hierarchy**. For IFC, expand **BIM Hierarchy** to browse the project's authored spatial structure and products. Select a product to inspect it, use **Focus** to frame it, or use **Reveal selected** to locate the viewport selection in the tree. Search by name, IFC type or source ID to show matching rows and their parents. Products without drawable geometry remain in the tree.

For glTF, select a row in **Scene Hierarchy** to inspect it. The visibility, selectability and hoverability controls have different meanings; parent state can affect a child.

Choose **Isolate selection** in the hierarchy or use the row's context menu to
inspect one glTF occurrence and its descendants. The hierarchy names the active
subtree and distinguishes inherited visibility from rows outside isolation.
Local **Visible** flags still apply. Select another row and invoke **Isolate
selection** again to switch subtrees. **Exit isolation** restores the full view
with each row's authored visibility. Deleting the isolated row, switching or
replacing the scene, or activating a **Render Setup** also exits isolation.
**Save As** writes the scene's authored visibility. The isolated viewport uses
source geometry for drawing and picking.

- Press **F2** on a selected hierarchy item for inline rename; Enter commits and Escape cancels. The context menu also offers **Rename...**.
- Use the context menu for **Add empty child...**, **Duplicate subtree...** and **Delete subtree...**. **Add empty node** is also available in the hierarchy panel.
- Hierarchy dialogs close when the active scene changes or the hierarchy changes while the dialog is open. Reopen the action on the current node to continue.
- Use the parent chooser for reparenting. Use the row's focus action to frame an object.
- **Add Primitive**, near the import/animation controls, creates a quad, plane, cube, sphere, triangular prism, pyramid or torus.

Click **Selection** for the selected node's numeric transform. The **Mesh** chooser selects a renderable node. **Go to → Camera / scene transforms** exposes camera and whole-scene transforms.

The command bar provides **Select**, **Move**, **Rotate**, **Scale**, and **Measure**. **Tool
settings** opens local and world space, axis constraints, snapping, and the
Revit and Blender navigation presets. Hover the navigation control for the
mouse gestures.

Use **Undo (Ctrl+Z)** and **Redo (Ctrl+Y)** at the top of Scene Controls for recorded edits. Hover their buttons to see the action names. Simulation transport and renderer quality settings are separate from scene-edit history.

### Align components by geometry

1. Select the editable glTF occurrence you want to move. Open **View → Align
   components**, or choose **Align components…** below its transform in
   **Selection**. In the alignment panel beside Scene Controls, click **Start
   alignment**.
2. Choose **Points**, **Straight edges**, or **Planar faces** under **Reference
   type**. Click **Pick moving geometry** and pick on the named occurrence.
   Click **Pick fixed geometry** and pick on a different glTF or BIM occurrence
   outside the moving component. For faces, click inside a planar mesh facet.
3. Inspect the two references and the preview. The viewport shows the moved
   bounds as a wire outline and the panel shows the world translation and
   rotation. Choose **Apply alignment** to commit one **Align assembly** undo
   step. **Cancel** or closing the panel discards the draft. **Esc** in the
   viewport cancels the current pick.

**Points** translates the picked points into coincidence and keeps the original
rotation. **Straight edges** matches the picked edge directions by default.
**Planar faces** mates opposing geometric normals by default. Use **Reverse edge
direction** or **Reverse normal** to flip that orientation. Edge and face modes
use the shortest rotation and place the picked moving point at the fixed point
plus any offset. A 180° turn uses a deterministic perpendicular axis.

The signed offset uses metres, centimetres, or millimetres and requires a shared
physical calibration. Uncalibrated translation previews use renderer units.
A positive offset follows the fixed edge's direction or the fixed face's
winding normal, regardless of reversal. Edge direction runs from the smaller to
the larger endpoint by world X, then Y, then Z. Leave the offset
at zero for a flush face alignment. Changing the display units preserves the
offset. Changing the reference type clears both picks.

The moving occurrence retains its scale, and separate occurrences sharing its
mesh keep their placements. For GPU-instanced geometry, select one editable
instance of a single-primitive mesh. Use **Make Editable** on a read-only
linked moving asset. The panel reports invalid picks and transforms that would
introduce local shear or change the moving occurrence's scale under its parent.

### Exploded assembly views

Open **View → Exploded assembly**. Select a part in the viewport or select a
subassembly in the scene hierarchy, then choose **Add selected**. Set the
world direction and distance in renderer units and choose **Apply offset**.
A rule moves its selected occurrence and descendants together. An additional
rule on a nested branch adds that branch's displacement. Drag **Explosion
factor** to scale all rules or choose **Reset to zero** to see the assembled
model with the same visibility and selection.

Enter a name and choose **Save view**, then use **Save Project** to keep it in
the `.vsrproject` file. Projects reopen assembled. Choose **Load view** to
apply a named layout from the same glTF source revision and scene. Projects
containing named exploded views use project format version 7.

Separated parts remain selectable. Saved dimensions refer to the assembled
source geometry. Reset the explosion before measuring or aligning parts.
**Save scene** and **Save As** write the assembled model while the preview is
on screen.

### Assembly parts list

Open **View → Assembly parts** for a glTF or GLB assembly. The flat list shows
each part's total and visible quantities. The hierarchy shows each branch's
descendant counts and the parts directly below it. Hidden parts count toward
quantity. A mesh with several primitives counts once per occurrence, and GPU
instances count individually.

The editor reads `extras.partId` and `extras.partNumber` from the glTF node,
then from its mesh. Display names do not determine part identity. Occurrences
without a declared ID stay separate until you select one and map its mesh to
a part ID. The mapping applies to other undeclared occurrences of that mesh.

Select a row to highlight its visible occurrences, or pick an occurrence in the
viewport to find its row. Turn on **Show callouts** to see numbered leaders.
The leaders follow the displayed parts while an exploded view is active.
**Export CSV** writes each part's item number, ID, total and visible quantities,
and its assembly paths and occurrence references.

Use **Save Project** to preserve mappings, item numbers and callout visibility
for the current scene. Sorting the list leaves each assigned number intact.
If the source revision changes, review the new list before restarting numbering.
Projects containing a parts list use project format version 8.

### Measure model geometry

Choose **Measure** in the command bar or press **M** with the viewport active.
The **Measurements** panel can dock alongside Scene Controls. In **Two-point ruler**
mode, pick a start point and hover over a second point on the same occurrence or
another one. The viewport previews the line, snap, and distance before you
click to place the end point. In **Chained ruler** mode, keep clicking to add segments.
The panel shows each segment, the total length, and the straight-line distance,
horizontal projection, and elevation difference between the end points.

Choose **Undo last point** or press **Backspace** while the viewport has focus.
Select an anchor and choose **Pick replacement** to move it onto another surface,
or enter X, Y and Z coordinates and choose **Use coordinates**. **Finish** or
**Enter** creates an annotation. Choose **Cancel** or press **Esc** from the
viewport to discard a draft.

To place a ruler by keyboard, open **Measurements** with **Ctrl+Shift+M**.
Enter the start coordinates and tab to **Add point**. After **Enter**, focus
moves to the end coordinates. Add the end point and press **Enter** on
**Finish**. From the selected saved ruler, tab to **Edit saved measurement**.
The end coordinate is ready to edit. Choose **Use coordinates**, then
**Finish** to save the correction, or **Undo annotation** after saving to
restore the prior value. **Escape** first reverts an active numeric field.
Press it again to cancel the ruler edit and return to the saved annotation.
A ruler can show **Unverified** when its anchors have no source geometry
binding. Its value still uses the available scene scale.

**Visible surface hit** measures the geometry under the pointer. Choose **Mesh
vertex**, **Mesh edge**, **Mesh edge midpoint** or **Face interior** to pick mesh
features. **Bounds center** and **Bounds corner** measure the occurrence's box.
The snap radius uses display pixels and is independent of the renderer's internal
resolution scale.

Coordinates are in the renderer's local, Y-up frame. IFC's source Z axis maps
to the project up direction in this frame, and glTF uses Y up. Measurements use
canonical mesh positions with the occurrence's transforms applied. Physical
readouts use the IFC length unit or glTF's metre convention and account for the
import scale. Use **Display units** to show metres, centimetres, or millimetres
at millimetre precision.
When the scale is unknown, enter **Metres per renderer unit** to obtain a physical
readout. If sources in one measurement use different calibrations, declare a
shared scale for their common renderer frame. Distances use double-precision
local differences before any displayed BIM origin offset is added. Changing the
display unit preserves the full-precision measurement and calibration.

[glTF coordinate system and units](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html#coordinate-system-and-units)

Under **Measurement type**, choose an angle mode for IFC or glTF geometry.

- **Three-point angle** measures the interior angle from 0° to 180°. Pick A, B,
  and C in order. The diamond at B marks the vertex. Picks at the vertex cannot
  define an arm.
- **Edge angle** measures the smaller angle between two straight mesh edges,
  from 0° to 90°. The viewport highlights both source edges and shows their
  directions at the first pick.
- **Face angle** measures the smaller angle between two planar mesh facets,
  from 0° to 90°. The arc compares their normals. On a curved surface, choose
  the individual facet that defines the plane you want to compare.

The viewport shows an arc and a degree readout once the picks define an angle.
The tool applies each occurrence's world transform, including nonuniform scale,
before computing directions. To revise an angle, select an anchor and choose
**Pick replacement**. Save angles as annotations with the same **Finish** and
**Cancel** controls as the ruler.

### Measure a circular rim

Choose **Fitted circle** under **Measurement type** and pick at least three
distinct points on the rim. Pick widely spaced vertices and add samples around
the rim to check circularity. Choose **Finish** to save the fitted dimension.

For a mesh boundary, use **Surface selection** to select the planar faces
around the rim. A **Connected patch** pick on a planar lip can expose the rim of a bore
in a solid. Choose **Fit circular boundary**, select a loop, and choose **Save
circle annotation**. Each loop belongs to its selected occurrence, including
repeated instances of the same mesh.

The result shows the radius, diameter, center, plane axis, and number of
distinct samples. It labels the result as a fit to tessellated geometry and
reports root-mean-square radial residual, maximum radial deviation, maximum
plane deviation, and angular coverage. The fit allows maximum deviations of
1% of the radius radially and 0.5% out of plane. Rim picks need at least 90°
of coverage. A closed boundary needs at least six samples, 270° of coverage,
and one traversal of the rim. The editor withholds the diameter when the
samples fail those checks, including elliptical, nonplanar, or poorly
constrained selections.

Saved circle annotations keep their source anchors, fit quality, and
calibration when the review project reopens. A boundary annotation becomes
unresolved if its source is missing or its edges no longer form a closed loop.
The editor preserves the last fit for review. Use **Edit saved measurement**
to revise rim picks or **Re-anchor circle boundary** to choose a new source loop.
Projects containing circles use project format version 4. The editor can
still open projects in versions 1 through 3.

### Measure directional local thickness

Choose **Directional local thickness** under **Measurement type** and click
inside a face on a closed IFC or glTF solid. **Inward geometric normal** probes
perpendicular to the picked surface. Choose **Explicit world direction** to
enter an X/Y/Z vector for an oblique path. The editor normalizes that vector.

The value is the distance through the first continuous interval of material
in the picked solid. The viewport marks **Entry** and **Exit** and shows the
probe direction. The panel identifies the source occurrence and reports the
distance in the selected units. A cavity terminates that interval, and an
independent neighboring part cannot supply the exit. An open or invalid solid,
a grazing direction, or an ambiguous physical edge produces a diagnostic
instead of a thickness.

Choose **Finish** to save the direction and both source faces. On reopen, the
editor repeats the probe. If the original source faces cannot support the
result, the last verified value remains visible with unresolved status.
**Repeat probe** starts a new measurement with the saved direction settings.
**Re-probe saved measurement** updates the existing annotation with a new pick.
Projects containing thickness measurements use project format version 5.

### Check dimensions against tolerances

Open **View → Inspection sheet**, or select **Check tolerance** on a saved
measurement. Add a named characteristic with a nominal value, units, and
signed lower and upper deviations. Both limits are inclusive by default.
Clear **Include lower limit** or **Include upper limit** to make equality at
that limit fail. For example, 20 mm with −0.05 mm and +0.10 mm allows
19.95 through 20.10 mm with the default rule.

Attach a saved geometry measurement, including a fitted diameter or local
thickness. The sheet shows the measured value, signed deviation, allowed
range, and outcome. It compares unrounded values converted to metres,
square metres, cubic metres, or radians. An unresolved unit, a missing
measurement, or an observation with stale or ambiguous anchors is
**Indeterminate**.

The first source evidence remains the baseline when you attach a verified
measurement from an updated part. The original rule continues to apply, and
the sheet shows the baseline and current source revisions. Save the review
project to keep the sheet. Projects containing characteristics use format
version 6. **Export CSV** writes the rules, outcomes, canonical values, and
both sets of source evidence.

To attach a value from an externally registered survey, open its observation
JSON with **Attach registered survey**. Use the reference for the measured
feature, the registration identifier, and the lowercase SHA-256 and byte
count of the survey dataset. The project records the hash of the observation
JSON alongside the dataset revision. The captured observation travels with
the project. An observation declared unverified remains indeterminate.

```json
{
  "format": "container.registered-survey-observation",
  "version": 1,
  "reference": "Bore A",
  "registration": "Registered scan R12",
  "datasetRevision": {
    "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
    "byteSize": 12000
  },
  "value": 20.104,
  "unit": "mm",
  "verified": true
}
```

The survey unit codes are `m`, `cm`, `mm`, `m2`, `cm2`, `mm2`,
`m3`, `cm3`, `mm3`, `deg`, and `rad`.

### Save and share measurement annotations

Select an annotation in **Measurements** to name it, change its visibility,
edit its anchors, or delete it. Use the annotation undo and redo controls to
recover edits. Visible annotations show their names and unit-labelled values in
the viewport. **File → Save Project** stores annotations with their source
references in the `.vsrproject`.

On reopen or relink, the renderer verifies picks on source faces against the
recorded revision and local triangle. Missing, changed, or ambiguous geometry
leaves the last verified value and positions visible with a review status.
Edit the annotation and pick replacement anchors to verify it against the
current geometry. Bounds snaps retain their captured coordinates and show
**Unverified**. Coordinates entered directly use the project's renderer frame.

Export the measurement table from the **Measurements** dock for a CSV with
units, canonical values, verification status, source faces, outline loop
counts, projection, and box settings.

Use **Save area annotation** after closing the outer planar loop and all holes.
**Edit saved outline** restores the loops, projection, and calibration for
editing. In **Surface selection**, use **Annotate surface area**,
**Annotate projected area**, or **Annotate material volume** to save a quantity
from the current faces. After **Measure inside box**, save its area or volume
with the corresponding annotation button. Box annotations store the center,
rotation, and full dimensions in the project's renderer frame.

**Re-anchor selection** restores verified faces for editing. For a changed or
missing source, select replacement faces and choose **Update annotation**.
The viewport shows the retained geometry and its status while a replacement
is pending. A planar outline supports up to 4,096 vertices, and each saved mesh
quantity supports up to 16,384 source faces.

### Select source surfaces

Choose **Measure → Measurement type → Surface selection**. Click a visible IFC
or glTF face to start the selection. **Triangle** selects the picked triangle,
**Connected patch** follows shared edges within the configured world-space
**Crease angle**, and **Connected shell** selects the full edge-connected source
component. **Shell filter** limits picks to open or closed source components.
An open patch can belong to a closed source shell, so the panel reports both.

Use **Replace**, **Add**, or **Remove** to apply each pick. **Grow** extends the
selection by one layer across shared edges within the crease angle. **Shrink**
removes one boundary layer. A fully selected closed shell has no boundary to
shrink from. **Clear** removes the selection and **Undo** or **Backspace** restores
the last selection. The selection follows instance transforms and stays selected
when you orbit the camera. Replacing source geometry clears the selection history.

The viewport highlights the selected surface through foreground geometry. Gold
edges mark the selected boundary, and red edges warn where more than two source
faces share an edge. A boundary loop is counted when its boundary edges form a
closed, unbranched circuit. The panel also counts disconnected selected components
and reports whether each source component is open, closed, or non-manifold.

Connectivity is evaluated within one occurrence. IFC source point IDs and glTF
vertex indices shared through the same `POSITION` accessor carry across render
or material splits. Within an already connected source component, a unique pair
of boundary edges with exactly matching endpoints and opposite directions can
reconnect a UV or index seam. Fully detached pieces retain separate topology even
when they touch. Closure describes the surface edge counts. Solid validity and
enclosed volume require further geometric checks.

### Select a measurement region

In **Surface selection**, set **Region** to **Rectangle**, **Lasso**, or
**3D box**, then choose **Faces** or **Whole occurrences** under **Target**.
For a rectangle or lasso, drag from the viewport and release to apply the
selection. The lasso closes on release and uses the even-odd rule if it crosses
itself. **Through** includes faces whose projected geometry touches or crosses
the outline. **Visible only** selects the front source face at each covered
framebuffer pixel, using geometric depth and face sidedness before texture alpha
and blending. Screen regions respect the active section and clip box.

Choose **Fit box to model** to place a box around eligible source geometry.
Drag the center in the view plane, drag a square to resize against its opposite
face, or drag a diamond along its arc to rotate around the corresponding local
axis. You can enter the center, rotation, and dimensions numerically. The box
volume describes the region itself. Choose **Intersects** or **Fully contained**
and use **Select from box** or **Enter** to apply the selection. Full containment
of a whole occurrence checks all its source faces. The spatial box operates on
eligible source geometry independently of the viewport section and clip box.

**Replace**, **Add**, and **Remove** apply the region in one step. **Undo**
restores the previous selection, and **Clear** empties it. The highlights and
surface diagnostics use the resulting source face IDs, so they follow the
geometry as you orbit or edit the camera.

### Measure surface and planar area

**Surface selection** reports the true 3D area of the selected mesh triangles
and the length of each closed boundary loop. Each face contributes once within
its occurrence. If you choose an XY, XZ, or YZ projection, the panel also shows
the sum of the projected face areas on that world plane. Overlapping face
projections contribute individually. Display units apply to both square areas
and linear boundary lengths. For a selection with unknown or incompatible source
scales, use renderer units or declare a shared number of metres per renderer unit.

For a floor outline, wall opening, or footprint, choose **Planar area**. Place
the outer vertices and close the loop, then add and close any hole loops. Select
a loop or vertex to revise its picks or enter coordinates. The panel reports the
area inside the outer loop after subtracting the holes, along with the outer and
hole perimeters. The viewport fills valid closed areas and keeps the holes clear.

**As drawn** uses a plane established by the outer picks. Points must be within
`1e-6 × extent` of that plane. XY, XZ, and YZ project all picks onto the named
world plane through the first outer pick. Extent is the greatest distance from
that first pick to another outer point, measured in the chosen plane for an
explicit projection. Closing a loop joins its last point to its first. A repeated
last point within `1e-9 × extent` of the first is treated as the same endpoint.
The same tolerance applies to edge contact. A self-crossing loop, a touching or
nested hole, or a hole outside the outer boundary prevents an area result until
the picks are edited.

### Measure enclosed material volume

In **Surface selection**, use **Shell** to pick a connected surface. To include
all the shell boundaries of an occurrence, use a region with **Occurrences** as
its target. **Enclosed material volume** lists each solid in cubic display units.
**Volume (bounds)** in BIM inspection remains the product's bounding-box volume.
**Selection box volume** describes the dimensions of the region tool.

The calculation uses selected triangles after their world transforms, including
nonuniform scale and reflection. It normalizes orientable winding before
measuring. The volume check can join unique, exactly coincident, oppositely
directed boundary edges within a selection, including edges split by hard
normals or materials. The panel reports these seam matches. Open, non-manifold,
degenerate and self-intersecting components show
why a solid volume is unavailable. Their surface area remains available. Gold
marks open boundaries, red marks non-manifold edges and magenta identifies
other offending geometry where the calculation can locate it.

Disjoint selected shells within one occurrence use an even-odd containment
rule. An outer shell encloses material, its direct inner shells subtract cavities,
and a solid within a cavity adds material again. Include the inner shell faces
to subtract their voids. Touching or crossing shells and ambiguous containment
are reported. Each occurrence is measured independently. The displayed sum
adds individual solids, so overlapping occurrences contribute separately.

### Measure quantities inside an oriented box

Select the source faces or complete shells you want to measure. In **Surface
selection**, choose the **3D box** region, position its center and adjust its
angles and dimensions, then choose **Measure inside box**. **Select from box** remains
the selection operation for faces or occurrences. The box gizmo shows its local
X, Y and Z axes. The controls show the numeric bounds along those axes.

Cyan preview triangles and **Surface area inside box** cover the parts of
selected source faces inside the box. A selected open sheet can contribute
surface area. **Material volume inside box** intersects each validated solid
with the box, including its cavities. The violet preview shows the boundary of
the resulting solid, including the cut faces on the box. A box completely
inside a solid can have enclosed material volume and zero clipped source area.
The readout uses the selected display units and adds independent solids
individually when they overlap. BIM display filters control which selected
occurrences appear in the preview. The quantities follow the selected geometry.

Each box plane snaps points within `64 × double precision epsilon × local
half-extent` to its boundary. The panel reports the maximum axis tolerance,
including the Boolean solver's effective tolerance when used, and
shows empty results, unavailable volume for invalid shells, and preview limits.
Editing the box, the selection, or the source geometry marks the result stale.
Choose **Measure inside box** again to update the quantities and previews.

For a linked asset, right-click a placement or a node inside it and choose
**Make Editable**. This detaches its shared placement family in one history
step alongside earlier scene edits. **Undo** restores the read-only links
for the family, and **Redo** makes the placements editable again. **Save Linked As**
writes detached content inline and records the external references for linked
families. **Save As** writes a portable editable copy. [glTF scene export](gltf-scene-export.md#current-scope)

## Edit materials

Select an object, then click **Material**. For an object/group with several renderable surfaces, choose the intended **Surface** first.

Drag a bounded slider for a viewport preview, then release to commit one undo
step. Press Escape during a drag to restore the previous value. Ctrl+click a
slider to type an exact value. Physical parameters such as thickness and IOR
have numeric fields. Texture-dependent factors become available when their map
is bound in **Texture slots**. Use **Advanced shading** for optional material
extensions and **Material assignment** to change which material a surface uses.

- The inspector states how many surfaces share the material. Changing its factors, name, alpha mode, sidedness or material features affects every surface using that definition.
- To reuse another definition, choose it in **Assign material**, then click **Assign**. This changes the selected surface binding.
- To edit only this surface, click **Make unique**, then edit the new material. For an animated source material, this creates a copy of its current appearance without copying its animation tracks.
- Numeric fields support dragging and exact entry. **Reset** restores that property's schema default. **Material features** exposes the supported extension toggles.
- Animated factors show authored rest and current evaluated values. Editing the rest value does not rewrite the animation curve; playback can continue to drive that factor. An extension referenced by animation cannot be removed unsafely.

Some procedural or implicit materials initially have no editable source definition. Make unique is available only when the application can prove their texture/source bindings. Unsupported or stale provenance can leave it disabled or cause the operation to report an error. Assign remains a separate operation.

Expand **Texture slots** under **Material**, then open a slot. Rows show its file/source identity and **sRGB color** or **Linear data** role. Enter a full local path in **Image path**, then click **Import image** for an empty slot or **Replace from file** for a bound slot. Alternatively, choose a retained source in **Existing image** and click **Use selected texture**. **Clear slot** removes that material's binding while preserving other uses of the image. Changes affect every surface sharing the material; use **Make unique** first to edit only the selected surface. Maps work alongside the material's factors, alpha mode and enabled features.

Under **UV mapping**, edit **Coordinates** (UV0/UV1), **Offset**, **Scale** and **Rotation (radians)**. **Channel** appears only for bindings with editable channels; standard slots keep their defined channels. **Apply mapping** publishes the draft, **Cancel mapping** discards it, and **Reset mapping** applies mapping defaults. Under **Sampler**, edit **Minification**, **Magnification**, **Wrap U** and **Wrap V**, then use **Apply sampler** or **Cancel sampler**. To restore sampler defaults, select **Default (trilinear)**, **Default (linear)** and **Repeat** for both wraps, then apply. Mapping and sampler settings require a bound texture.

Successful actions enter the existing **Undo (Ctrl+Z)** / **Redo (Ctrl+Y)** history. Undo/redo uses the current animation clock. Export the edited primary asset through **Save As**; **Save scene** and Ctrl+S reuse the last successful save path. Rejected texture edits report an error beside **Texture slots**. Correct the path/settings and retry.

Assign and base normal-map UV edits prepare the tangent frame for each affected glTF surface within geometry, work, and memory limits. The requested coordinates must exist on every affected surface, including retained default and variant uses. Static and skin-only surfaces split shared vertices where the selected UV needs different tangents on each side of a seam. Saving preserves the split geometry and its skin weights for the edited binding. Morphing surfaces regenerate tangents as the pose changes. If pose-time MikkTSpace runs out of work or scratch memory, animation continues with tangents calculated per triangle from the current pose and the selected UVs.

Specular-glossiness materials expose one shared specular/glossiness source, labeled **sRGB color / linear alpha**: RGB supplies specular color and alpha supplies glossiness. Their dormant metallic-roughness slot is disabled with an explanation. A separate legacy roughness map retains its **Linear data** role. Clearing a binding does not delete unused images or texture records from the resource catalog.

For authored alternatives, open **Go to → Material variants** and select a variant. **Default** or **Restore default materials** restores the default bindings. This chooser requires an asset containing variants; variants and manual Assign are different operations.

To remove an unused definition, open **Material → Material catalog**, choose the
material, and click **Delete unused material**. This chooser also works without
an object selected and includes runtime materials. The button explains why a
material is protected or still referenced. Defaults, retained scene bindings,
variants, animation targets and external provider/BIM references can prevent
deletion. Hidden objects still count as users.

**Undo** restores the definition; **Redo** deletes it again. Other material IDs
stay stable in the editing session, and retired rows disappear from Assign and
catalog choices. Save As writes a dense material table and remaps surviving
references. Deleting a material retains its images and textures for other uses
and history. Use **Resource catalog** and **Delete unused resource** to remove
an unused texture or image and its proved orphan resources. The panel explains
which live references prevent deletion. Resource deletion supports Undo/Redo.

## Play animation or choose an authored camera

Open **Go to → Animation / authored cameras**. Choose a **Clip**, then use **Play/Pause**, **Loop**, **Speed** and **Time**. Negative speed plays backwards. Choose **Rest pose** to leave clip playback.

If the asset contains cameras, use **Camera** in this section to choose one, or return to **Viewport camera**. Open **Animation diagnostics** when the asset reports messages.

To author camera motion, select the destination camera, switch to **Viewport
camera**, and pause playback. Frame the first shot, then open **Camera motion**
and choose **Create clip from viewport**. The clip starts with a key at zero
seconds. Navigate to the next view and set **Key time (s)** or choose **Use
playhead** to follow the animation timeline. **Capture viewport key** inserts
a key. **Update key from viewport** replaces the key at that time.

Use the **Key** selector to go to, move, or delete a key. Undo and Redo
restore key poses and times. Reselect the authored camera to preview its
clip with **Play** or **Time**. The camera interpolates translation and
rotation between keys. Saving to glTF or GLB preserves the clip alongside
the asset's existing animations. A draft with no keys stays available in
the session and is omitted from export.

An authored camera selection also exposes **Projection**, **Vertical FOV
(degrees)**, automatic/fixed aspect, near/far or **Infinite far**, and separate
orthographic horizontal/vertical magnitudes. Click **Apply camera edit** to
record one Undo/Redo action. Shared camera definitions show their use count.
Lens edits change authored defaults while active animation continues to control
the sampled projection. Undo/Redo keeps the current playback time. Projection
type changes and removing animated optional fields remain restricted when they
would invalidate clip targets. Both save paths retain the lens and its authored rest.

To move an authored camera from the free view, select it in **Camera**, verify
**Camera pose → Destination**, then choose **Viewport camera**. Navigate and
click **Write viewport pose as default**. The write changes the node's authored
default pose, keeps you in the free viewport and preserves its lens. Choose the
authored camera again to see its current framing. Only that node and its
attached children are affected, under the same parent; other nodes sharing its
lens keep their poses.

Selected-node translation, rotation and scale targets are supported in selected
or unselected clips. Active keys keep controlling their components; edited
untargeted defaults appear immediately. Choose **Rest pose**, or a clip without
those targets, to see the other edited defaults. The action keeps the original
curve keys and does not create keyframes.

One changed write is one **Write viewport camera default** Undo/Redo action,
even when the visible sampled pose stays unchanged. Replay restores defaults
against today's parent pose and samples today's clip at the current clock.
The destination can expire after reload or node replacement; reselect it if it
disappears. A genuinely sheared local result that cannot be stored as animated
TRS rejects atomically. Unsupported matrix/quaternion-component animation,
active edit conflicts and physics/provider ownership can also block a write,
with a reason in the panel. Read-only linked assets require **Make Editable**.
See
[Authored camera editing](gltf-camera-authoring.md) for the complete workflow
and supported scope.

Selected-node TRS default writing passed 43 isolated CPU cases with GLM 1.0.3
and Vulkan 1.4.363 headers (23 planner, 20 rest). Thirteen main manager cases and
54 native captures also pass, including current-clock undo/redo, atomic shear
rejection and source-independent GLTF/GLB reload. The native receipt is
`build/codex-gltf-validation/camera-pose-animation-v7-native/results.json`.

Saving an animated scene keeps its current pose as the file's defaults while retaining its clips and original keys. Clearing playback after reload returns to those saved defaults. The playback clock itself is not saved. See [glTF scene export](gltf-scene-export.md) for the full export contract.

## Physics, volumes and BIM

**Physics:** open **Go to → Physics**. Select an object, choose its motion/body settings, then use **Attach body**, **Replace body** or **Detach body**. The panel has its own Play/Pause, Single step, Reset, Clear bodies and Create demo controls. **Joints** provides the supported body/world connection, limits and motor controls. Availability and attachment restrictions are shown in the panel; physics can be disabled in the build. Its playback is independent of glTF clip playback.

**Volumes:** open **Go to → Volumes / OpenVDB tools**, even when no volume is loaded. Choose an existing operation and fill its typed inputs/settings, then use its run/output controls. Feature availability depends on the build and selected operation; inspect its status and result. The current operation list and limits are authoritative. See [OpenVDB feature status](openvdb-feature-status.md) for capability boundaries.

When a volume is loaded, **OpenVDB volume** exposes visibility, geometry shadows, density/scattering, emission and ray-step settings. Temperature controls require temperature data. Available sequences expose their own frame, pause, loop, speed and loading/cache state.

**BIM:** load a supported BIM model, then use **Go to → BIM**. Its existing sections include elements, spatial/storey browsing, search/filters, properties/IFC relationships, schedules/quantities, model comparison, selection sets, phases, layers, clipping, measurements, viewpoints/BCF and drawing export. Expand the relevant section. Controls depend on the loaded metadata and selection; unavailable data is reported in place. BIM measurements/drawing exports and primary glTF scene export have different scopes.

Open **View → IFC quantity takeoff** to select an authored quantity set and
name, filter products, inspect a group's contributions and export CSV or
JSON. The separate schedule tables show bounding-box estimates in renderer
units. [IFC quantity takeoff](ifc-quantity-takeoff.md)

Open **Construction Schedule** beside **Phase Timeline** to import a dated
task CSV and compare planned and actual IFC visibility. **Exit playback** restores
the underlying review view. [BIM construction schedule playback](bim-construction-schedule.md)

The selected BIM mesh outline stays visible through transparent geometry in
Lit and in Overview's Lit tile in both Forward and Deferred raster.

Open **Hard Clashes and Clearance** and choose a category or a saved selection set for each
group. Run the check to find pairs of closed solids that overlap by a positive
volume. The panel lists overlap in cubic metres and reports skipped geometry
and checks that failed. Select a result to frame both elements. In Forward and
Deferred raster, the clash marker appears through scene geometry in Lit and in
Overview's Lit tile. Use **Save BCF viewpoint** to share the selected pair and camera.

Choose **Clearance** and enter a minimum gap in millimetres to check spacing
between the two groups. Select a finding to see the closest surface points and
share the witness line through BCF. [BIM clearance review](bim-clearance.md)

For repeated comparisons, enter a name and choose **Save named check**.
Open **View → Coordination checks** to rerun it, filter findings, inspect
changes in clearance or volume and save a review note. A partial run
identifies skipped members. Save the project or IFC workspace to retain
the history and any linked BCF topics. [Review a worked example](bim-coordination.md)

Use **BIM inspection → Model Compare** to capture an IFC baseline, load a
revision, and inspect placement, shape, and property findings. Review them
with before and after overlays and export a report that identifies both IFC
files. [Compare IFC revisions](bim-revision-comparison.md)

Use **BIM inspection → IDS Validation** to check a loaded IFC against an IDS
file. Filter the findings, frame a failed element, and export a JSON report or a
BCF viewpoint for that finding. [Check IFC information requirements](bim-ids-validation.md)

Open **View → Site Map** to inspect a north-up plan of the IFC site frame,
registered terrain crops, orthophotos and vector overlays. Scroll to zoom, drag
with the middle mouse button to pan, and click to locate a point in the 3D
viewport. A terrain pick in the viewport locates the corresponding point on the
map. Use the layer stack to control visibility, opacity and draw order.
[Register and inspect site overlays](ifc-import.md#open-the-linked-site-map)

Open **View → Survey Registration** to register measured XYZ samples to a
placed IFC source. Supply a pose or fit landmark pairs, review held-out
checks, and use **Point inspector** to read original samples and frame them
in the viewport. Save the alignment as a `.vsrsurvey` sidecar.
[Register measured survey points](ifc-import.md#register-measured-survey-points)

After aligning a survey, open its **Deviations** tab to compare measured
points with IFC surfaces. Inspect tolerance, ambiguous matches, and unknown
coverage by occurrence. Frame a measured point and its matched design position
or export the result as JSON.
[Compare measured points with IFC surfaces](ifc-import.md#compare-measured-points-with-ifc-surfaces)

Use **View → IFC Sources → Site frame → Site section** to create an A–B line
across a registered terrain crop and IFC geometry. Click the profile to locate a
station in the viewport or select an IFC occurrence. Save the workspace to keep
the section and its terrain reference. When a survey is registered, set a
corridor half-width under **Section line** to inspect and export measured
observations. The section keeps survey-to-terrain residuals separate from IFC
surface distances. [Inspect survey observations in a site section](ifc-import.md#inspect-survey-observations-in-a-site-section)

In **Viewpoints**, use **Capture viewpoint** after setting the camera, selecting
an IFC element, and positioning a cut. **Restore viewpoint** reapplies the
projection, selected element, clipping, and BIM review settings. **Export
current BCF** and **Export selected BCF** write a BCF 3.0 `.bcfv` plus a
`.bcfv.container.xml` companion. Keep both files together to retain floor-plan
style, service-route visibility and projection, cap and hatching settings,
layer choices, and the BIM source fingerprint when reopening in this editor.
A standard `.bcfv` on its own restores camera,
selection, component visibility, and the represented cut.

For keyboard review, press **Ctrl+Shift+V**, enter a `.bcfv` path, and press
**Enter** to focus **Import BCF**. Activate it, then activate **Restore
viewpoint**. To write the restored selection and cut, open **Viewpoints** again,
enter the destination path, and press **Tab** twice to reach **Export current
BCF**. Export ruler values from **Measurements → Export annotations**.

The standard file stores positions and orthographic view height in metres in
the IFC model's local Z-up axes. Its clipping directions point toward the
removed half-space. The editor supports a section plane, an axis-aligned box,
and their intersection. An inverted box is available in the editor and must be
changed to a representable cut before BCF export. For imports with undeclared
length units, BCF exchange treats the source coordinate unit as a metre. The
renderer import scale is removed when writing the standard view. [buildingSMART BCF 3.0 visualization format](https://github.com/buildingSMART/BCF-XML/blob/release_3_0/Documentation/README.md#clippingplanes-optional)

If an authored glTF camera is active, capture and export use its evaluated
position, viewing direction, up direction, and lens. Restoring opens the
saved view as an editable viewport camera. Keep the companion file to retain
the authored camera's clipping distances and exact lens aspect ratio. A
standard `.bcfv` carries the viewing direction and up direction, including
camera roll. The editor fits its frustum to the viewport and uses the
viewport's clipping distances.

External viewers that resolve only IFC GUIDs may treat IFCX occurrences that
share a GUID as one product for visibility.

A viewpoint with a source fingerprint works with a byte-identical model at a
different path, including its composed source layers. An incompatible revision
is flagged before the view is applied. Use **Clear all BIM filters** to remove
component visibility applied by a standard viewpoint.

Under **Viewpoints → BCF Topics**, enter a `.bcfzip` path and choose **Load
topic archive**. Pick an **Archived topic**, then choose a **Topic viewpoint**
if the topic contains several views. **Restore archived topic viewpoint**
applies the camera and resolves the referenced selection against the loaded
model. The archive also carries the section and its editor companion when
available. To package topics together, mark each with **Include in archive export**
or use **Mark all for export**, enter the destination archive path, and choose
**Export selected topics**.

Use **File → Merge BCF review archives** or **Merge review archives** under
**BCF Topics** to combine two returned archives. Browse to each `.bcfzip` or
`.bcf` file and choose **Preview merge**. The preview lists additions and
unchanged entries and shows both versions of each conflicting field. Choose
**Use first** or **Use second** for every conflict, address any unresolved
issues shown, and choose a new path for **Export merged archive**. Opening a
BIM model is optional for this workflow.

Open **Sun Hours** to study direct sunlight on a horizontal grid. Fit the
grid to the BIM model or edit its world coordinates and elevation. Set the
location, date, UTC offset, and local study window. Model north starts at
world +Z and rotates toward +X for positive angles. Each cell accumulates the
unblocked daylight intervals sampled at its center. Open geometry can cast a
shadow. Use the heatmap legend and click a cell to read its hours, toggle the
grid in the viewport, or export cell centers, hours, and study settings to CSV.
In Overview, the heatmap appears in the **Lit** tile. **Transparency**,
**Revealage**, and the capture diagnostics hide the heatmap. The study stays
available until you load another model or change its placement.

In **Overview**, select BIM and mesh objects in the **Lit** tile. The
other tiles show rendering diagnostics.

### Compare a floor plan and a section

| Top view · Path tracing | Vertical cut · Vulkan ray tracing |
| --- | --- |
| ![Orthographic pavilion plan with teal outlines around the stair opening and furniture](images/readme/bim-level-plan-path.png) | ![Cutaway of both storeys with teal linework at separate heights and hatching on the cut slabs](images/readme/bim-section-ray.png) |

Both views use the [same pavilion](images/readme/scenes/bim-section-pavilion.bim).
Follow the stair opening on the right from the top view into the cutaway.

1. In **BIM**, enable **Floor plan overlay** and set **Floor plan elevation**
   to **Source elevation** to keep each plan at its own height. **Projected
   on ground** puts the lines together on one plane.
2. Under **Clip / Cap / Hatching**, enable **Section plane**. For the plan,
   use an orthographic top view and cut horizontally below the roof. The
   example uses a horizontal plane at Y = 4.35.
3. Switch to a perspective view and move the cut to a vertical plane to
   expose the stairs and slab edges. Keep **Source elevation** selected.
   The linework stays at the same heights as you orbit the model.

Both captures used 512 samples per pixel and teal lines at 98% opacity with
depth testing off. The [capture instructions](images/readme/README.md#traced-bim-plans-and-elevations)
include both cameras and section planes. The [floor-plan overlay](reference-path-tracing.md#bim-floor-plan-overlay)
also works in Deferred raster and Forward rendering.

Depth testing lets model surfaces and terrain hide floor-plan lines. Turn
off **Floor plan depth test** to draw the plan over those surfaces in **Lit**
or in Overview's **Lit** tile. The linework keeps its selected elevation and
uses the chosen color and opacity without scene exposure or tone mapping.

For IFC, choose **Spatial Browser → Plan** beside a storey to apply the
filter and section and enable **Source elevation**. The renderer uses
the storey's horizontal placement when available. It can follow a parent
stair's level to include its flights and landings. See the
[Rame Tower comparison](ifc-import.md#read-a-floor-plan-in-rame-tower).

**Storey filter** limits both elevation modes and SVG drawing export to the
selected storey. **Show storey only** and **Plan slice preset** apply that same
filter. When several floors have the same name, choose a source-qualified
entry to inspect one floor or the plain name to include them together.
BIM visibility filters also apply to plan linework in the viewport and SVG.
A shared edge stays visible while at least one of its owners is visible in the
selected storey. The mesh draw budget applies to mesh rendering.
If the floor-plan controls report no linework for the current
selection, switch elevations or choose **All storeys** to check the full plan.

### Read service heights from the side

![Front elevation of the service room with the amber electrical main above the cyan water pipe](images/readme/bim-services-elevation-path.png)

In the [service-room IFC](images/readme/scenes/bim-service-elevation.ifc), the
water main's centerline is **2.45 m** above the finished floor. The electrical
main runs at **2.80 m**. The 35 cm difference is the vertical distance between
centerlines. For the free space between the outside surfaces, use a
[clearance check](bim-coordination.md#save-and-rerun-a-check).

1. Enable **BIM → Service route overlay** and choose **Route projection →
   Modeled heights**. **Projected plan** flattens the routes onto the ground.
2. Open **BIM Elevation View**, enable **Force orthographic** and select
   **Front elevation**. Try **Right elevation** to check a route running
   toward the front of the room.
3. Toggle **Plumbing routes (cyan)** and **Electrical routes (amber)**
   independently to follow bends and drops. The image uses the
   [bundled camera and capture sequence](images/readme/README.md#traced-bim-plans-and-elevations)
   with 1,024 path-traced samples per pixel.

Captured viewpoints and native review projects retain the overlay toggle,
elevation mode, and both discipline toggles.

In Forward and Deferred raster, the service overlay draws over the model in
**Lit** and in Overview’s **Lit** tile. The reference renderers show it in
**Beauty**. The overlay follows the BIM storey filter, section plane, and box
clip. Click a visible route to select its source occurrence. In Overview,
click within the **Lit** tile. A click in **Projected plan** reports the
corresponding point at the route's modeled height for site coordinates and
control checks. The **Service route** row in the Property
Browser identifies a supported authored centerline or reports when one is
unavailable. The **Floor plan overlay** and drawing export retain their own
settings.

### Export a plan, elevation or section

**BIM Drawing Export** saves SVG linework in the paper size you specify.
Choose **Plan** for the existing top-down layout. Enable **Use print scale
for plan** to center it on the sheet and use a physical scale. The
**Model units / paper mm** control remains available for the original
plan layout or files with unknown units.
Plan SVG export clips lines at the selected plan elevation using the active
section plane and **Box clip**, including **Invert box clip**. Print-scale
export centers the remaining linework on the sheet.

Choose **Elevation** after applying a front or side view under
**BIM Elevation View**. Applying the preset switches a selected glTF camera
to the viewport camera. Deactivate a render setup that supplies the authored
camera, or exit an active camera preview, before applying the preset.
For **Active section**, enable and position a section plane in an orthographic
view. The section drawing follows the cut through the model, including
openings, and uses the current storey and visibility filters. Both options use
**Print scale (1:N)** and the camera position to frame the drawing. At 1:50, a 2 m edge
measures 40 mm on the SVG sheet at every viewport zoom level.

In **BIM Elevation View**, choose **Technical** or **Hidden line** under
**Technical style**, then select **Apply elevation view**. **Hidden line**
always uses depth. In **Technical**, turn off **Depth-tested lines** to show
X-ray contours through foreground geometry.

Vulkan ray tracing and Path tracing show these contours in **Lit** and in
Viewport PNG and Window PNG captures. Depth-tested contours are hidden by
opaque and alpha-masked geometry and remain visible through blended surfaces.
In Forward and Deferred raster, blended foreground surfaces dim depth-tested
contours in **Lit** and in Overview's **Lit** tile.

## Rendering, lighting and diagnostics

The Forward and Deferred raster resolve keeps the nearest 64 stored
transparent fragments per pixel. At equal depth it respects overlay priority,
then places higher-opacity fragments first and uses color to resolve remaining
ties consistently. The **Transparency** and **Revealage** views
exclude display overlays before selecting those fragments. All views share the
renderer’s global fragment pool.

Open **Render Setups** in Scene Controls to capture a named look for the
primary glTF or GLB scene. A setup records the selected authored camera,
material variant, node visibility, HDR panorama, and display grade. A setup
with no authored camera or panorama uses the base viewport camera or sky.
Save the collection as a JSON sidecar and open it alongside the same source
asset and glTF scene. Move the referenced HDR files with the sidecar when it
uses relative paths.

Activate a named setup to preview it. Switch to another setup or choose
**Deactivate preview** to restore the camera, material assignments, visibility,
environment, and grade present before the first activation. Missing HDR files
and stale node references are reported before switching. Saving the scene
from a preview exports the base visibility and materials. Deactivate the
preview before editing node visibility, authored cameras, or color grading.

| Go to destination | What to use there |
| --- | --- |
| **Rendering / display / overlays** | Choose **Deferred raster**, **Forward rendering**, **Vulkan ray tracing**, or **Path tracing** in **Rendering Engine**. Set display visualization, Editor/Render Preview mode, MSAA, vertex/light overlays, normal validation and wireframe settings. |
| **Lights** | Add/select directional, point, spot or area lights and edit the selected light. Field and gizmo drags each create one Undo action on release. **Esc** cancels an active drag. **Lighting Settings** includes directional/environment/bounce intensity and area-light integration/quality. |
| **Shadows** | Choose supported Raster, Ray hard or Ray soft visibility and tune the existing quality/bias/budget settings. The panel reports ray-query support/effective status. |
| **Global illumination (DDGI)** | Inspect support/activity, enable or pause probe GI, adjust tracing and volume settings, and use the existing volume Apply/Cancel/fit controls. Keep unapplied volume drafts distinct from active settings. |
| **Exposure / anti-aliasing / bloom** | Edit manual/automatic exposure, TAA and bloom. TAA requires MSAA 1x; use **Reset temporal history** when needed. DDGI sits between the TAA and bloom sections in the existing scroll layout. |
| **Diagnostics / render passes** | Open the searchable **Passes** tab. Select a pass to see its execution state, blocker and available timings. Optional passes can be toggled here. **F8** freezes the culling camera. |
| **Renderer telemetry** | Open the **Timing** tab in Renderer Diagnostics for CPU phases, workload, culling, and synchronization. GPU timings describe completed work and may have limited coverage. |

Use `--bounce-intensity F` in `[0,2]` to override the artistic raster fill at
startup and across scene reloads. `--bounce-intensity 0` removes that fill while
retaining the configured environment and direct lighting. Without the flag,
the existing viewer and authored-light scene defaults remain in effect.

### Read the render targets

Choose **Deferred raster** in **Rendering Engine**, then set **Display** to
**Overview** under **Go to → Rendering / display / overlays**. Switch to a
single display mode for a closer look.

![Archived Flight Helmet Overview showing lit shading, base color and encoded normals across the top row](images/readme/debug-render-targets.jpg)

*Archived Deferred raster capture, 4 October 2026. Flight Helmet by Gary Hsu,
CC0. [Source and capture settings](images/readme/README.md#archived-captures).*

Read the top row of this older layout from left to right. **Lit** shows the
finished result, **Albedo** isolates base color and **Normals** encodes surface
direction as color. If a dark patch is already in Albedo, check the material
and texture first. If it only appears under lighting, inspect the normals on
the same patch. A dark buffer can be expected when the scene contributes
nothing to that channel.

### Inspect triangle edges and normals

Use **Deferred raster** or **Forward rendering** and set **Viewport Mode**
to **Editor**. **Render Preview** disables the editor overlay controls.

1. Under **Wireframe Debug**, turn on **Wireframe Enabled**. Use **Overlay**
   to line up triangle edges with a shading defect. Choose **Full** to examine
   triangle density and connectivity without surface shading.
2. Keep **Wireframe Depth Test** on to see the exposed edges. Turn it off
   to inspect edges behind the surface. Adjust **Wireframe Color** and
   **Wireframe Intensity** for contrast. The panel identifies the backend as
   **Native raster line** or **Shader fallback**. On devices without wide
   lines, **Wireframe Line Width** and **Normal line width** stay at one pixel.
3. Disable wireframe and enable **Normal validation** and **Normal validation
   face fill**. Blue marks the expected raster facing and red the opposite
   facing. The check accounts for flipped winding and accepts both faces of
   double-sided draws. Reduce **Normal face alpha** to see the material
   underneath. Orbit the model before diagnosing a reversed triangle.
4. Turn off the face fill to isolate the lines extending from triangle centers.
   Adjust **Normal line length** for model scale and **Normal line offset**
   when lines disappear into the surface. Degenerate triangles have no
   geometric normal to draw. A normal map can change shading without changing
   the direction of the face lines.

These controls leave the mesh unchanged. See [topology and winding](development-guide.md#inspect-topology-and-winding)
for the shader paths and regression tests.

### Link a light to specific receivers

Open **Lights → Receiver Collections**, enter a collection name, and click
**Create collection**. Select a scene node or BIM element and click **Add
selection**. Adding a scene group includes its descendants. For a BIM room,
storey, or discipline, filter the BIM model and use **Add filtered BIM elements**
to collect the matching elements. **Add BIM model** collects the whole auxiliary
BIM model.

Select an imported or manually placed light and choose the collection in
**Receivers**. **All receivers** restores the default illumination. An empty
collection receives no direct light. The scene's shadow settings determine which
geometry casts a shadow on a linked receiver. Collection edits and light
assignments use **Undo** and **Redo**.

**Save As** preserves collection members and assignments in the glTF or GLB.
Open it together with the referenced BIM model to resolve BIM members. When
moving both files, keep the BIM model at the same relative path. The same links
apply in Forward, Deferred, Vulkan ray tracing, and Path tracing.

**Vulkan runtime capture** reports capture status. Capture must be armed before Vulkan instance creation; this section is not a live Record switch.

**GPU hierarchy transforms** near the top of Scene Controls enables the optional compute path. CPU state remains current for editing, picking and physics. The CPU path is the default; see [behavior and current limits](gpu-hierarchy-transforms.md).

**glTF Animation → Behavior graph** appears when the primary asset supplies an
interactivity graph. It pauses, resumes, and resets the graph and sends authored
custom events. [Behavior graph controls and limits](gltf-interactivity.md)

If a control is disabled, hover it and read the adjacent status. The navigation menu exposes existing controls; it does not bypass their asset, device, provenance or build requirements.
