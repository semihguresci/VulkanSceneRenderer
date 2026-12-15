# Review project format

A **`.vsrproject`** is a UTF-8 JSON document with `"format": "VulkanSceneRendererReviewProject"`.
It stores a review and references the files needed to reconstruct it. Keep the
models, external buffers, textures, annotations and recordings with the project.
The [native reader and writer](../src/utility/ReviewProject.cpp) and
[project types](../include/Container/utility/ReviewProject.h) define this contract.

## Save both artifacts and reopen the review

1. Open a glTF model in the editor and make a visible material or mesh edit.
   Enter `review/room.glb` in **Save path** and click **Save As**. Check the
   [glTF export scope](gltf-scene-export.md) for the edits you want to keep.
   **Save scene** and **Ctrl+S** reuse the last successful scene destination.
2. **Open the exported GLB** as the primary model. This makes the saved bytes
   the source for the review. For a mixed project, put an IFC in the same folder
   and launch `VulkanSceneRenderer --model review/room.glb --bim-model review/structure.ifc`.
   Verify the material or mesh edit before adding review data.
3. Set the camera and a section, select an occurrence and save a measurement.
   Add a **Create → Note**, select it in **View → Authored objects** and use
   **Occurrence attachment → Attach to selected occurrence**. Optionally add
   a local BCF archive via **Project sources → Attach BCF reference…**.
4. Choose **File → Save Project As…** and write `review/design.vsrproject`.
   **Save Project** updates review metadata. Native glTF edits require their
   own scene save. The editor can require an exported scene to be reopened
   before it can record a verified source.
5. Close the editor. Move the entire `review` directory, preserving relative
   paths. Use **File → Open Project…** or launch with
   `--review-project moved/design.vsrproject` if the new folder is `moved`.
   Check **Project sources**, the exported edit, camera, section, measurement
   status and note attachment. An attached note alone raises the project to v11.

See [Review projects](current-editor-controls.md#review-projects) for controls.
The desktop editor has one primary glTF/GLB slot and one IFC/dotBIM slot.
It marks additional base sources of the same kind unsupported. Authored model
instances have separate identities. Close an active IFC federation workspace
before opening a review project.

## Versions and compatibility

`LoadReviewProject` accepts integer **versions 1 through 16**. The project
version is independent of the engine, package, capture API and recording
formats. The reader rejects unknown versions, duplicate keys, unexpected
fields and unsupported field combinations. Opening a document leaves its
bytes unchanged. A consumer that cannot handle a version should preserve the
file and report the unsupported version.

Every version includes `format`, `version`, `sources`, `viewpointXml`,
`viewpointStateXml`, `selection` and `annotationPaths`. Here is a minimal v3
**parser fixture**. The editor also needs a valid native viewpoint to reopen a
scene. Use the workflow above to generate one.

```json
{
  "format": "VulkanSceneRendererReviewProject",
  "version": 3,
  "sources": [],
  "viewpointXml": "",
  "viewpointStateXml": "",
  "selection": null,
  "annotationPaths": [],
  "measurements": []
}
```

| Version | Change and reader requirements |
| --- | --- |
| 1 | Seven base fields only. Loads with no measurements. |
| 2 | Adds the required `measurements` array. Legacy records lack shape definitions. Area and volume values marked verified reopen as unverified. |
| 3 | Measurements gain `loopVertexCounts`, `plane` and nullable `regionBox`. Current writer minimum. |
| 4 | Allows `circle` measurements with a circle definition. |
| 5 | Allows `thickness` measurements with a thickness definition. |
| 6 | Adds the required `inspectionChecks` array. |
| 7 | Adds the required `explosionViews` array. |
| 8 | Adds the required `assemblyParts` array. |
| 9 | Requires `constructionSchedule` in v9. Optional from v10. |
| 10 | Adds `sceneObjects` with `assets` and `nodes`. At least one array must be nonempty. Required in v10 and v11, optional from v12. |
| 11 | Allows node `attachment`. At least one attachment is required in v11. |
| 12 | Adds `cameraLayout`, recording assets and video nodes. Requires a layout or recorded media in v12. |
| 13 | Requires a nonempty `inspectionEvidence` table in v13. Optional from v14. |
| 14 | Requires a camera layout with at least one archive tile holding its last frame in v14. Optional from v15. |
| 15 | Requires the `takeoff` object for one [IFC quantity takeoff](#ifc-quantity-takeoff). Optional from v16. |
| 16 | Requires a nonempty `coordinationChecks` array of [named coordination checks](#named-coordination-checks). |

The required arrays introduced in v2, v6, v7 and v8 remain required at all
higher versions, even when empty. On explicit save, `EncodeReviewProject`
starts at v3 and selects the highest version needed by the features present.
For example, an empty inspections array in a v12 camera project does not
force v6 after removing the cameras. Without other features, the result is
v3. Removing the last held frame from a v14 project with evidence yields v13.
Changing only the version number can produce an invalid document. When
extending the format, gate new fields on a new version, preserve the older
read paths and test both the new feature and its removal.

`SaveReviewProject` validates the data and guards against overwriting a source,
asset, recorded dependency or linked annotation. It writes normalized JSON
with two-space indentation and a trailing newline using atomic replacement.
Paths can change spelling on save. Compare the represented state for a round
trip. The optional file fingerprint covers exact file bytes, while
`FingerprintReviewProject` hashes a compact encoding of the in-memory state.
Keep an original copy when working with an older reader.

## What validation establishes

1. **Structure.** The document must parse within the size and nesting limits.
   Each record has a version-specific field set, types and array lengths.
   Enum strings are case sensitive. Numeric values must be finite. A field
   with an explicit `null` value still counts as a field.
2. **Semantics.** Native validation checks identities in their owning scopes,
   links between records, units, geometry, playback settings and combinations
   of fields. A missing parent node invalidates the document. An attachment
   whose target disappeared can remain in the document for repair.
3. **Optional local inspection.** A valid manifest can reference changed,
   missing or unreadable files. `InspectReviewProjectSource` compares the main
   file and then its dependencies, reporting the first problem path. The
   [local checks](../src/utility/ReviewProjectLocalInspection.cpp) also cover
   authored assets, attachment targets and revisions, and the availability of
   linked annotations. `annotationPaths` identifies external BCF files. A
   coordination finding can also record a topic GUID. Matching files and revision
   references still require the editor to import the model, resolve a unique
   occurrence and verify geometry.

### Read-only validator

For folder previews, collection and offline verification, see
[Collect Project](collect-project.md). Only the explicit `--collect-handoff`
operation writes a new folder. The validation modes below remain read-only.

The [CLI](../tools/review_project_validator.cpp) and the installed SDK's
`container::util::ValidateReviewProjectFile(path, inspectLocal)` share the
native reader with `LoadReviewProject`. Build from the repository root with
the [CPU preset](build-and-test.md#cpu-components). This needs no Vulkan SDK,
renderer, display or running service.

```sh
cmake --preset cpu-release
cmake --build out/build/cpu-release --target ReviewProjectValidator
cmake --install out/build/cpu-release --component ProjectTools --prefix out/project-tools
out/project-tools/bin/ReviewProjectValidator review/design.vsrproject
out/project-tools/bin/ReviewProjectValidator --inspect-local review/design.vsrproject
out/project-tools/bin/ReviewProjectValidator --trusted-metadata review/large.vsrproject
```

By default the validator reads only the project. It checks structure first
and then semantics. Validation stops at the first manifest error. Local
inspection runs only on a valid project. It opens files for reading and
never relinks, saves, updates a recovery descriptor or requests a URL.
Use trusted local storage. The tool rejects symlinks, Windows reparse points,
remote Windows drives and network path spellings. POSIX mount locality
remains the host's responsibility. The preflight checks assume that paths
and mounts stay fixed during a run.

| Exit | Meaning |
| --- | --- |
| 0 | Manifest valid. Any requested file checks succeeded. |
| 1 | Manifest valid. At least one local file or attachment needs attention. |
| 2 | Structural or semantic error, including an unsupported version. |
| 3 | Input file unavailable, redirected or unreadable. |
| 64 | Invalid arguments. Usage is written to standard error. |

Each validation writes one UTF-8 JSON object to standard output. For example,
a future version produces the following result with exit 2.

```json
{
  "schema": "container.review-project-validation",
  "version": 1,
  "projectVersion": 17,
  "manifestValid": false,
  "inspected": false,
  "checks": [],
  "diagnostics": [
    {
      "phase": "structure",
      "pointer": "/version",
      "message": "Review project: unsupported project version, expected 1 through 16"
    }
  ]
}
```

`version` describes the report. `projectVersion` is null until the reader
decodes the project's version. Branch on the exit code and diagnostic
`phase` (`input`, `structure`, `semantic` or `dependency`). The `pointer` is
a JSON Pointer to a field or enclosing record. The empty pointer denotes
the root, including syntax errors. Messages are intended for people.

With `--inspect-local`, `checks` has one result per source, authored asset,
attachment, annotation path, inspection evidence row, recorded takeoff input
and source in each coordination check's latest run. Each includes its pointer, status, message
and the affected file path when known. A source or asset reports the first
failed file in its recorded dependency list after checking its own bytes.
`identical` means the saved revision matches. `available` means a readable
annotation file. `changed`, `missing`, `unreadable` and `unresolved` also
produce dependency diagnostics. An attachment check compares the owning
source or placed asset and revision. It cannot certify a geometric pick.
Video and annotation file checks do not decode their contents.

The [installed example](../examples/cpu-sdk/main.cpp) saves an edited native
camera and its project separately, then reopens both. The
[CLI tests](../tests/validation/review_project_validator_tests.py) also
compare source and project bytes, file identities and modification times
before and after validation.

### Bounds

Limits apply per project unless a smaller scope is indicated. Text limits
count UTF-8 bytes. The default serialized document budget is 32 MiB.
For trusted files, pass `--trusted-metadata` to the editor or validator
to lift that budget. Use the same option when reopening or recovering
an oversized project. It applies to every file opened during that launch.
See [native JSON input limits](bounded-json.md) for parser event counting
and the separate limits on referenced camera archives.

| Data | Limit |
| --- | --- |
| JSON | Parser event depth at most 11, 18 keys per object, 64 bytes per key |
| Paths and files | 32,768 bytes per path, 1,024 sources, 1,024 authored assets, 65,536 dependencies across both, 4,096 annotation paths |
| Measurements | 16,384 measurements, 65,536 anchors in total, 4,096 planar vertices or circle samples and 16,384 mesh faces per measurement |
| Inspections | 16,384 checks, at most one camera evidence row per saved measurement |
| Exploded views | 128 views, 4,096 rules per view, 16,384 rules in total |
| Assembly parts | 128 scopes, 16,384 mappings, 65,536 item numbers |
| Construction | 16,384 tasks, 4,096 bindings per task, 65,536 bindings in total |
| Takeoff | 4,096 bytes each per set, name and filter, 128 per source key, 1,024 each per STEP ID and GlobalId |
| Authored nodes | 8,192 nodes, depth 256, 4,096 vertices per node, 65,536 vertices in total |
| Authored text | 512 bytes per node name, 16,384 bytes of text per node, 4 MiB of text in total, 4,096 bytes per occurrence identifier |
| Images | Positive width and height up to 8,192 each and at most 16,777,216 pixels |
| Camera layout | Up to 8 tiles, 1–4 columns, playback speed 0.125–8× |

## Sources, paths and identity

Each `sources` entry has a unique nonempty `key` of up to 128 bytes, `kind`
(`primaryGltf` or `bimModel`), `path`, `fingerprint`, `dependencies`, positive
`importScale`, nullable positive `metresPerSourceUnit`, a three-number
`placementTranslation`, nullable `gltfScene` and nullable `placementMatrix`.
Only glTF sources can set the scene index and 16-number column-major affine
matrix. The editor saves placement and camera in the same renderer frame.
`viewpointXml` holds BCF visualization XML. `viewpointStateXml` carries the
native camera and section state. The project reader treats both as strings.

Source paths, authored asset paths and `annotationPaths` resolve relative to
the project directory. The writer uses relative paths where possible.
Each dependency has a `path` and `fingerprint`. Relative dependency paths
start at the directory containing their owning source or asset. Normalized
dependency paths must be unique within that owner. Two models can each have
a `textures/base.png`. A foreign absolute path may need manual relinking.

A file fingerprint contains `sha256` (64 lowercase hexadecimal characters)
and `byteSize` (unsigned 64-bit integer). `ReviewProjectSourceRevision` returns
the file fingerprint for a source without dependencies. Otherwise it hashes
the primary fingerprint plus sorted normalized dependency paths and their
fingerprints. `ReviewSceneAssetRevision` also incorporates the asset kind,
unit scale, scene index and pixel dimensions. Moving an intact directory
preserves these revisions. Changing a texture can change a revision even
when the main file is identical.

`selection` is null or a snapshot of `sourceKey`, revision `fingerprint`,
`ifcGuid`, `ifcSourceId`, `gltfSourceNode`, `gltfPrimitive`, `gltfInstance` and
`gltfScene`. The key must name a base source of the corresponding kind.
BIM uses a GUID, source ID or both and null glTF indices. glTF uses an authored
node index, optional primitive, instance and scene indices, and empty BIM IDs.
The same IFC GUID in two sources identifies two possible objects. Resolve
within the named source and revision. The editor restores selection only
when it finds one matching occurrence.

Named exploded views bind movement rules to glTF scene occurrences. Projects
reopen assembled. Assembly parts use one scope per glTF source key and scene,
with a saved revision, mesh mappings, item numbers and callout visibility.
A construction schedule binds tasks to a BIM source key and revision, with
planned or actual dates, IFC bindings and install, remove or temporary actions.
Historical revisions remain meaningful after a model changes. Reapplying
these records requires matching geometry and revision.

## IFC quantity takeoff

The `takeoff` object, introduced in v15, records the calculation inputs. The editor can
rebuild the table from matching source files. Keep the CSV or JSON export
for an independent snapshot of values and totals. A
[federation workspace](ifc-import.md#review-several-ifc-disciplines-together)
uses the same object starting at workspace v13.

| Required field | Contents |
| --- | --- |
| `definition` | Exact quantity `set` and `name`, `kind` (`length`, `area`, `volume`, `count`), `grouping` (`source`, `class`, `type`, `storey`), search text `filter` and `selected` product array. An empty selection includes all products matching the filter. |
| `revisions` | One `sourceKey` and `fingerprint` per input at the last computation. Each fingerprint includes a lowercase SHA-256 digest and positive byte count. |
| `occurrences` | In-scope products from those inputs, including products with missing or invalid quantities. |
| `unresolved` | Earlier products without a unique match. These can survive removal of every source. |

Each product has a `sourceKey`, STEP `sourceId` such as `#40` and `guid`
(empty if unavailable). Each triple occurs at most once per array. Current
products also require a unique STEP ID within their source. The same
GlobalId in two sources represents two products. An unresolved reference
can coincide with a current row when the available identifiers cannot
establish continuity across revisions.

Replacing or removing a source preserves the saved record. A different input
set or revision makes the table stale until recomputation. The read-only
validator checks the record and can compare recorded revisions with local
inputs. Verifying the quantities and resolving occurrences requires loading
the IFC in the editor. Removing the takeoff restores the lowest project
version that supports the remaining content.

## Named coordination checks

Saving one or more [named coordination checks](bim-coordination.md) selects
project v16 or IFC federation workspace v14. Both formats use the same
`coordinationChecks` array. Deleting the last check restores the lowest
version that supports the remaining content.

| Field | Contents |
| --- | --- |
| `id`, `name` | Stable check identity and editable display name. Duplicating a check assigns a new ID and starts an empty history. |
| `definition` | The `first` and `second` groups, `algorithm` (`hardClash` or `minimumClearance`), `minimumClearanceMeters` (null for hard clashes) and `toleranceMeters`. Each group stores a category and source keys or explicit occurrence members. |
| `latest` | Most recent attempt, including cancellations and failures. Null until the first run. |
| `lastComplete` | Previous complete run when the latest attempt is incomplete and a baseline exists. Otherwise null. |
| `findings` | Per-pair evidence, comparison state, review history and any linked BCF topic GUID. |

Each run records its revision, definition, source fingerprints, placement
revision digests, resolved members and detector output. `checkedPairs`
counts narrow-phase calls. Bounds can also rule out a clash. Inspect
`skipped`, `failedPairs`, `diagnostics` and the `cancelled`, `limited` and
`failed` flags before interpreting coverage. The validator can compare the
latest input fingerprints with local files. Rechecking placement and
geometry requires rerunning the check.

Within a check, resolve each pair by its two source keys and GlobalIds in
either order. STEP IDs can change across revisions. Findings retain
`before` and `current` evidence where available, including the measured
volume in cubic metres, clearance in metres and renderer-space witnesses.
The `lifecycle` value is `new`, `persistent`, `resolved` or `notRechecked`.
Only a covered pair can resolve. A review records its `disposition`, `note`
and the evidence the reviewer saw. Check `needsReview` before relying on
a prior decision. A nonempty `topicGuid` identifies a BCF topic. Keep the
corresponding BCF archive with the review to retain its contents.

The JSON report uses `format` equal to `VulkanSceneRendererCoordinationReport`
and `version` 1. Its `check` object matches the saved record. `complete`
describes coverage of the latest attempt. `counts` groups findings by
lifecycle and separately counts those requiring review.

## Measurements and inspections

Measurements have unique positive 32-bit IDs, names, visibility, kind,
anchors, verification status, calibration and units. Anchors retain renderer
positions and can carry source occurrence and local face evidence. On reopen
the editor rechecks that evidence. Changed, missing or ambiguous geometry can
leave the last value visible pending new picks.

`known` or `declared` calibration requires a positive `metersPerRendererUnit`.
`unknown` and `incompatible` use null. Canonical lengths, areas and volumes use
`m`, `m^2` and `m^3` when calibrated, or `scene units`, `scene units^2` and
`scene units^3` otherwise. Angles use `rad`. Changing `displayUnit` (`m`, `cm`,
`mm`, `deg` or `rad`) preserves the canonical value. For example, an IFC model
using millimetres can have `metresPerSourceUnit` of 0.001 while a glTF model
uses 1.0. Account for each placement and import scale before comparing picks.

**View → Inspection sheet** stores a nominal value, unit, signed deviations,
inclusive or exclusive limits and optional baseline provenance per check.
Each check can reference a measurement or contain a registered survey
observation. The sheet compares unrounded values in canonical units. Missing
or unverified observations and incompatible units yield **Indeterminate**.
The original baseline survives attaching a new observation. Project inspection
units use `^2` and `^3` for powers. The separate
[registered survey input](current-editor-controls.md#check-dimensions-against-tolerances)
uses codes such as `mm2`.

## Authored objects and attachments

`sceneObjects.assets` stores shared files with unique string IDs of up to
128 bytes, kind, path, fingerprint, dependencies, unit scale, scene index and
pixel dimensions. A base source key and an asset ID can use the same string.
A `model` node uses a `gltf` or `bim` asset, an
`image` uses an image asset and a `video` uses a recording. Duplicating a
model can share the asset while keeping separate transforms and identities.

Each node has a unique positive 64-bit `id`, `name`, `kind`, `visible`,
nullable `parent` and `asset`, `localTransform`, `vertices`, `text` and positive
two-number `dimensions`. A `point` allows at most one vertex. A `polyline`
needs at least two local vertices with distinct adjacent positions. Only
`sign` and `note` can carry text. Local and fallback transforms are invertible
column-major affine matrices. The local transform maps into the parent,
attached occurrence or world frame. Authored coordinates are bounded in
magnitude by 10¹².
Parent and attachment chains must be acyclic.

An unparented overlay can carry an `attachment`. With `instance` null,
`sourceKey` identifies a base model. Otherwise `instance` identifies an
authored model node and `sourceKey` identifies its asset. The binding also
stores `revision`, `occurrence` and `fallbackWorld`. A present target node must
be a model. A missing target leaves the overlay **Unresolved**. A revision
mismatch gives **Stale revision**. The local pose and last known world pose
survive. Use **Rebind to selected occurrence** after checking the new target
or **Detach from occurrence** to keep a free overlay.

## Cameras and inspection evidence

`cameraLayout` records ordered `tiles`, `columns`, `visible`, nullable
`pinnedTile` and `sessionAsset`, `sessionPositionNs`, `sessionSpeed` and
`capturePolicy` of `operatorUi`. Tile IDs are unique positive 64-bit integers.
The pin must name a tile. Positions are signed 64-bit nanoseconds.

| Tile source | Stored identity and playback |
| --- | --- |
| `live` | Robot and camera IDs, null asset, position zero and speed one. Endpoints and credentials stay in the local configuration. Missing profiles show **Disconnected**. |
| `file` | Standalone `videoFile` asset, independent playback, empty robot and camera IDs. Requires local MP4 or MKV with no dependencies. |
| `archive` | The layout's `cameraSession` asset plus robot and camera IDs. Uses a local `session.json` and dependencies inside its folder. Can follow the session clock or play independently. |

Recordings reopen paused. A v14 tile with `holdLastFrameAtEnd` true must be
an independent archive tile at a positive position. The flag distinguishes a
held final frame from an ordinary seek. A placed `video` node stores its own
`positionNs`, `sessionTime`, `speed`, robot and camera IDs and `capturePolicy` of
`reviewOverlay`. Calibrated camera outputs exclude both the operator layout
and these overlays. Live connections, decoder state and undo history are
runtime state. [Camera controls](bim-live-robot-sensors.md#save-camera-layouts-and-place-recorded-video)
describe how to place a recording.

Each `inspectionEvidence` row links a distinct existing `measurementId` to a
`sessionAsset`, its recorded `revision`, `robotId`, `cameraId`, nonnegative
`timeNs` and the `sessionTime` clock flag. True selects the shared session clock.
False selects the track's independent timeline. A saved evidence revision can
differ from the current asset. Preserve the recorded reference for review.

## Relinking and recovery

- For base models, open **Project sources → Relink source** and inspect the
  replacement. Matching bytes can restore the selection. **Use as new revision**
  explicitly accepts different content and keeps old references for review.
- For authored images or models, use **Relink shared asset → Inspect replacement**.
  **Relink matching asset** affects every instance using that asset. Check
  attachments if you deliberately accept a new revision.
- For recordings, keep complete session directories including receipts. Use
  **Relink media → Relink matching media** on a tile. Save the project after
  any relink to keep the new location.
- For interrupted work, use **File → Project Recovery…**. Local checkpoints
  have a [separate recovery workflow](current-editor-controls.md#recover-unsaved-reviews).

## Compatibility evidence and historical proposal

The [native tests](../tests/utility/review_project_tests.cpp) construct v1 and
v2 documents, relocate mixed glTF/IFC sources and attached overlays, and
exercise camera layouts with independent video and inspection evidence.
See `OpensVersionTwoMeasurementsWithNoShapeDefinition`,
`AttachmentsRemainLoadableAfterRecordedTargetsChangeOrDisappear`,
`CameraLayoutAndAttachedVideoSurviveRelativeRelocation` and
`InspectionEvidencePreservesExplicitClockAndRevisionAcrossRelocation`.

[Draft #539](https://github.com/semihguresci/VulkanSceneRenderer/pull/539)
on `features/scene-project-v1-format` proposed a separate `scene.vsrproj` v1
format. Its [historical snapshot](https://github.com/semihguresci/VulkanSceneRenderer/tree/f36b5f80c2ec273448028fe4de6c687e70057de4)
includes an example, JSON Schema and `tools/validate_scene_project.py`.
Those artifacts apply only to the proposal. Its `container.scene-project`
schema places `assets` and `nodes` at the root and fixes the frame to
`RH_Y_UP_METRES`. The current writer uses the native format marker,
`sceneObjects` and per-source unit metadata. The native reader has no
`.vsrproj` support or automatic migration from that draft. Use the current
`.vsrproject` reader and reproduce the desired placements and attachments
in the editor when translating an old example.
