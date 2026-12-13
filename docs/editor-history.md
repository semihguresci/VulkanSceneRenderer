# Editor history and saving

**Edit** and **Scene Controls** show which history **Undo (Ctrl+Z)** and
**Redo (Ctrl+Y or Ctrl+Shift+Z)** will use. A focused text field handles its
own undo first. Otherwise, focus in **Authored objects** or the dataset recipe
editor selects that document's history. Other workspaces use the native scene.
Opening a menu or pressing the history toolbar keeps the previous scope.
An empty or busy history disables the action within that scope.

| Indicator | What to save |
| --- | --- |
| **Review \*** | **File → Save Project** writes the review metadata, source references, authored objects and camera layout. |
| **glTF \*** | **File → Save scene as...** exports the working model. The indicator tracks the native edit history and the default glTF scene selection. |

Both indicators can be present at once. Saving one artifact leaves the other
save point intact. For example, reopening a project that references the
original glTF resolves its attached notes against that original model.
Reopening the exported glTF shows the model edits. Export keeps the existing
format-specific limits on properties that can round-trip.

A successful native save ends gesture merging and records the history cursor.
Undoing back to that cursor clears the marker. If a new branch or eviction
removes the saved state, the marker stays until the next successful export
or document replacement. Switching between glTF scenes discards commands
specific to the previous view and preserves outstanding model changes.

## Authored objects

Edit properties in the inspector and use **Apply object edits** to commit one
action. **Reset edits** or **Esc** outside a text field cancels the draft.
Changing selection also discards it. Object history is disabled while editing.
If validation fails the draft stays visible. Reset a stale draft to load the
current object before editing again.

The [CPU SDK](cpu-sdk.md#reviewproject) exposes `ReviewObjectSession`. The
inspector and capture replay both send typed requests to this service. It
checks the document revision and selected persistent node ID, validates a
candidate document and its composed placements, then commits the change.
Attaching or rebinding compares the queued source revision, occurrence, model
instance, provider identity and transform with a fresh sample at dispatch.
Only the renderer resolves live sources and publishes changed visuals.
Assistant proposals still require the existing preview and approval flow.

- Undo and redo restore the snapshot's selection. Reparenting alone preserves
  world placement. Deleting a parent moves its children up a level and keeps
  their world transforms. Detaching preserves the last resolved position.
- A committed object change clears redo. Rejected, stale, canceled and
  unchanged requests preserve both stacks, revision and saved-state comparison.
  Each stack retains up to 24 snapshots with a 32 MiB estimated memory budget,
  evicting the oldest first and always retaining the newest. This budget only
  controls undo depth. Loading a project starts fresh histories.
- The camera workspace commits verified recording additions and replacements
  separately. Object undo and redo retain these assets, including a newer
  recording with the same ID. Changing an object's asset only releases its
  former image or model when the last reference disappears.
- A successful project save records the authored state. Following a moving
  occurrence changes the computed fallback position without creating an edit
  or a recovery checkpoint. A checkpoint for real edits keeps that position.
  Recovering an unsaved project leaves it pending a manual save.

### Replay and verification

In a `--capture-sequence` event, set `reviewObject` to an object containing
`action`. For example, these events create a note, change it and undo the edit.

```json
[
  {"frame": 3, "reviewObject": {"action": "createNote", "name": "Inspection", "text": "Check access"}},
  {"frame": 5, "reviewObject": {"action": "editNote", "text": "Access verified", "viaControls": true}},
  {"frame": 7, "reviewObject": {"action": "undo"}}
]
```

`update` accepts a column-major `localTransform` or a `parent` ID (zero
clears the parent). Use `duplicate`, `delete`, `attach`, `rebind`, `detach`,
`undo` and `redo` for the other object operations. Optional `expectedId`
and `expectedRevision` guard selected-object edits. Set `viaControls` to
enqueue the request through the editor. `addRecording` takes a local `path`,
and `saveProject` requires `--save-review-project`. These two actions use
the camera and project services directly. Inspect `authoredSceneObjects`
telemetry for the outcome, route, revision and dirty state.

Give each review action its own frame. To capture a geometry-bound distance,
load a scene with both endpoints visible, leave the two-point ruler idle and
provide world coordinates. The renderer projects each point to the viewport
and measures between the actual surface hits. Check the stored anchors,
units and measured value in the saved project.

```json
[
  {"frame": 4, "reviewObject": {"action": "measureDistance", "endpoints": [[1, 1, -2], [4, 1, -2]]}},
  {"frame": 6, "reviewObject": {"action": "saveProject"}}
]
```

For a missing source, send `inspectRelink` with its `sourceKey` and the
replacement `path`. On a later frame, send `confirmMatchingRelink` with the
same fields. Confirmation requires an identical source revision. A changed
source needs manual review. Check `reviewProject.sources` and
`reviewProject.measurements` before saving.

To restore a checkpoint, launch with `--review-project` and an explicit
`--review-recovery-dir`. Wait for discovery, then send `recoverCheckpoint`
with `checkpoint` set to the chosen `reviewRecovery.candidates[].id`.
The checkpoint must belong to the input project, and the session must be
clean. Allow time for asynchronous inspection and verify
`reviewRecovery.recovered` before sending `saveProject`. Choose a fresh
`--save-review-project` path because the initial launch also writes a copy
before the first capture event.

Run `review_project_tests` and `edit_history_tests` in the CPU build. On
Windows, the following PowerShell commands run the Vulkan replay with FFmpeg
on the path and the Khronos validation layer available. The second test
drives the actual panel, menu and keyboard in a private MSVC/Ninja build.

```powershell
$env:CONTAINER_RUN_GPU_REVIEW_COMMANDS = "1"
ctest --test-dir $build -C Release -R '^review_document_commands_gpu_regression$' --output-on-failure
python tests/validation/review_scene_objects_windows_runtime_regression.py --build-dir $build --output-dir "$build/review-ui"
```

## Native scene

The native history covers scene-node transforms, flags, reparenting and
procedural primitives, along with node, material, light and resource authoring.
It retains up to 128 committed actions and clears on scene replacement or
unload. An inspector or viewport drag previews live and commits one action when
it ends. An edit that changes the scene discards the redo branch. A drag that
returns to its starting matrix or is cancelled with **Esc** in the viewport
keeps the redo branch.

Undo restores exact local matrices, parentage and sibling/root order. Stored
matrices preserve imported affine transforms, including shear. Replaying an edit
uses the same physics/BIM validation as authoring it. Rejected replay keeps the
history cursor in place. Editing a dynamic body pauses simulation where required.
Selection cleared by a selectability or reparent edit returns when replay makes
the same node selectable again and the selection is still empty. Playback checks
node identities so a newly created node at a reused index cannot receive a stale
edit. A selected imported light follows its source binding as the visible lights
are reordered. Undo can restore its selection after an ancestor visibility edit
when the selection is still empty.

Undoing primitive creation removes the appended nodes from the hierarchy,
picking and renderable lists. Redo restores their original node IDs and
selection. Matching built-in primitive geometry stays resident until the
scene is replaced. Repeated adds and redo share that geometry, while each
node keeps its own transform, material, and selection identity. Starting a
new branch after undo can reuse the same mesh without reuploading its vertex
and index data. Detach any physics bodies attached after
creation before undoing that creation, so no collider/joint can reference a
removed node. External topology changes which cannot be safely reconciled
cause replay to refuse the operation.

Select a light in **Lights** or pick its viewport icon. Editing a field,
using a transform gizmo, or adding a manual light uses the same Undo and
Redo controls. A drag previews changes and becomes one action when released.
Press **Esc** to cancel a drag. A drag that returns to its starting value
keeps the existing redo branch.

Imported lights are edited as renderer overrides. Undoing the first override
reveals the imported light at the current animation time. Redo reapplies the
edited fields to the current light. **Save As** exports the visible light edits
with the scene.

`EditHistory` owns bounded command storage. `SceneEditHistory` validates and
records graph changes, retains the exact endpoints of an active transform
gesture, and detects graph replacement by identity. `RendererFrontendEdits`
connects replay with selection,
physics checks, object/provider refresh, asynchronous DDGI synchronization and
temporal invalidation. GPU publication occurs after frame readers retire;
input-time drags only queue publication.

### Material, resource and light edits

The renderer uses `PreparedRenderPublication` for both direct edits and history
replay. Each edit owns its detached manager resources until the render thread
has retired DDGI and device readers twice, once before staging dependent
resources and once before checking the final scene, provider and frame
bindings. A failed check or a stop request before commit discards the
candidate and leaves the history cursor in place. The gate accepts an
optional stop token. Interactive edits still run synchronously, and Esc
replays the original state of a gesture that has already been previewed.

After the final cancellation check, the renderer exchanges the prepared
resources without allocating or throwing. The detached owners then hold
the old resources. Both raster techniques and the active technique receive
the new bindings for every frame image. A light edit preserves geometry and
acceleration structures. A source-only resource change leaves sampled
bindings and temporal history intact. Edits that change rendered content
reset the relevant histories after the exchanges succeed.

`prepared_render_publication_tests` exercises cancellation and failure at
each phase in both build profiles. The desktop `resource_pipeline_registry_tests`
checks two-image binding exchanges with allocation denied. Run
`light_edit_generation_gpu_tests` with `CONTAINER_RUN_GPU_LIGHT_EDITS=1` to
verify that stale BIM readers and cancelled edits preserve both descriptor
sets and the original history command on the GPU.

### History validation

Build and run `edit_history_tests`, `scene_edit_history_tests`,
`scene_graph_edit_tests`, `scene_hierarchy_ui_tests`, and `physics_scene_tests`.
These cover branching/eviction, rejected commands, exact affine replay,
interleaved reparent/primitive redo, retained topology, real multi-frame ImGui
drags, graph replacement and prospective-parent physics validation.
The native `tests/validation/scene_node_history_runtime.py` and
`tests/validation/primitive_history_runtime.py` regressions cover forward and
deferred raster replay, selection, geometry reuse, and publication to TAA, DDGI
and ray acceleration. `tests/validation/physics_pending_edit_regression.py
--case transform-history` verifies a Jolt collider stays aligned with its node
through transform, reparent, replay and reload in a physics-enabled build.

The Windows x64 Release build at `d44d3c6` passed 1,276 cases in 42 suites and
378 native captures on an NVIDIA GeForce RTX 2080 SUPER with Jolt enabled.
The Khronos synchronization validation layer ran in all 54 capture processes.
The visibility sequence recorded one TAA epoch and one DDGI reset per direct
edit, undo and redo. Ray acceleration instance counts followed `3, 2, 3, 2`.
The additional node, material and resource authoring captures used deferred
raster. [Verification results](../tests/visual-regression/editor-history/windows-nvidia/editor-history-results.json)
