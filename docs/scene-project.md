# Scene project format v1

A scene project is a directory containing a UTF-8 JSON file named `scene.vsrproj` and the files it references. Copy the directory to move the example. Version 1 describes scene content and its placement. The [schema](../schemas/scene-project-v1.schema.json), [example](../examples/scene-project/inspection/scene.vsrproj) and [offline validator](../tools/validate_scene_project.py) define and exercise the contract. Native editor open/save and annotation authoring are tracked in [#508](https://github.com/semihguresci/VulkanSceneRenderer/issues/508), [#530](https://github.com/semihguresci/VulkanSceneRenderer/issues/530) and [#531](https://github.com/semihguresci/VulkanSceneRenderer/issues/531).

## A complete example

| File relative to the example directory | Contents |
| --- | --- |
| `scene.vsrproj` | Project identity, imported asset references, model placements and editable scene features |
| `assets/lidar-corner.ifc` | Project-authored IFC building geometry in millimetres, copied from the repository’s [robotics fixture](../tests/fixtures/robotics/lidar-corner.ifc) |
| `assets/instrument.gltf` | Mesh and material with its geometry buffer embedded in the glTF |
| `assets/inspection-target.png` | An image shared by reference, displayed on the instrument as a 0.16 × 0.16 m panel |

The example places an instrument two metres along +X from the floor reference. Its sign and image are children of the instrument. A point, a two-metre line and a note identify an IFC slab in the building. Moving the instrument carries the sign and image with it; the floor annotations stay with the building.

## Assets and placed objects

`assets` lists source files once. Each has an asset ID, kind, project-relative path and SHA-256 of the exact file bytes. Paths are literal, slash-separated paths relative to the directory containing the manifest. The example is self-contained. For a source format with external dependencies, the source loader also needs its companion files in their expected locations. The v1 digest covers the named file only. Use embedded glTF buffers or a GLB for a single-file mesh input.

`nodes` records placed instances and project-authored features. An asset can be instantiated multiple times with independent node IDs, transforms and visibility. Asset and node IDs have separate namespaces. Each ID must be unique within its namespace and stable across renames, moves and ordinary saves. Array order has no identity or parenting meaning.

| Node type | Geometry or content in its local frame |
| --- | --- |
| `mesh` / `bim` | `assetId` resolves to a source of the matching kind. The source importer converts native coordinates and units into renderer coordinates before applying the project placement. |
| `point` | `position` is one 3D marker location. |
| `line` | `vertices` stores an ordered polyline with two or more points. Consecutive points define straight segments. |
| `sign` | `text` is displayed on the local XY plane at the node origin, upright along +Y and facing +Z. `sizeMeters` is the nominal text height before applying scale. |
| `image` | `assetId` resolves to an image. `sizeMeters` is the local width and height of the image plane, centered at the origin, with image top toward +Y and front facing +Z. |
| `note` | `text` stores the editable note, including line breaks. The node origin is its marker position. Text presentation belongs to the review UI. |

Runtime creation commits the object's type, stable ID, placement and content into `nodes`. Imported geometry stays in its source file. Selection highlights, temporary drawing previews and cached GPU objects have no entry in the manifest.

## Transform and attachment semantics

The fixed v1 project frame is right-handed, +Y up, with distances in metres. A node without `parentId` uses project coordinates. Children use the parent's local coordinate frame. For column vectors the world transform is `parentWorld × T × R × S`. Defaults are zero translation, quaternion `[0,0,0,1]` in XYZW order, and scale `[1,1,1]`. Quaternion rotations have unit length and scale components are nonzero. Negative scale permits mirrored occurrences. The importer applies the IFC millimetre-to-metre conversion once. [Renderer coordinate conventions](coordinate-conventions.md)

`visible` defaults to true and a hidden parent hides its descendants. An optional `color` is a linear RGBA display tint in the 0–1 range. Omission keeps the ordinary source or annotation appearance.

An optional `anchor` identifies a source element associated with a point, line, sign, image or note. It stores a placed model's `sourceNodeId` and an opaque `occurrenceId` understood by that model's importer. For an anchored node, `parentId` equals `sourceNodeId`. Geometry stays in the model root's metric frame. The occurrence identifies the target for inspection and rebinding; it contributes no additional transform. For example, the same IFC GlobalId in two different placed buildings has two distinct attachment targets. A change to source bytes or loss of an occurrence requires explicit review before rebinding. The source integrity check and stored coordinates make that decision reproducible.

## Checking a project

From the repository root, use Python 3.10 or newer and the Python `jsonschema` package (4.18 or newer).

```sh
python tools/validate_scene_project.py examples/scene-project/inspection/scene.vsrproj
```

The checker validates the schema, graph references, asset paths, file hashes and numeric geometry. Native model parsing determines whether an opaque occurrence ID resolves within a source. An editor may open an incomplete project for repair under #508; the offline checker reports a missing or changed asset as a validation failure.

Writers should stage new media before atomically replacing the manifest and retain the previous complete document if saving fails. Readers should report unsupported versions before making edits. This draft covers scene content. Saved review state and recovery have a separate implementation scope in #508 and #510.
