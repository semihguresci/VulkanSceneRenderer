# Collect Project

Use **File → Collect Project…** to make a local copy of a saved
[`.vsrproject`](review-project-format.md) that another reviewer can open
without the original directory layout. The project keeps its selections,
measurements, attachments, takeoff definition and source revisions.

## Prepare a folder

1. Save your review. Collection uses the **last saved** project. Export
   native model edits separately and update the project first if needed.
2. Open **File → Collect Project… → Collect files**. Enter a new folder
   path or use **Browse parent…** and edit the suggested name. The parent
   must exist. Collection never replaces an existing folder.
3. Choose whether to **Include recorded videos and camera sessions**.
   The desktop and CLI include recordings by default. Select **Preview files**.
4. Check the destination, file count and total size. Hover over a row to
   inspect paths, byte counts, SHA-256 digests and any diagnostic. Resolve
   required files before collecting. If the project changed on disk,
   reopen it. If an asset changed, check its revision under **Project
   sources**, save the review and preview again.
5. Choose **Collect project** or **Collect without recordings**.
   **Cancel** stops work before publication. Keep the whole folder together
   when transferring it.

A handoff without recordings is **partial** when the review references
them. The project keeps its recorded camera tiles, video nodes, evidence
and timestamps. Omitted media point to absent paths in the new folder,
so the recipient can see which inputs are unavailable.

## Check the copy

Choose **Verify collected folder** after collection, or open **File →
Collect Project… → Verify folder**, choose the received folder and select
**Verify files**. Verification works without a loaded scene. If verification
passes, check for omissions and open `review.vsrproject` from that folder.
Save later edits as a separate review if the original receipt must stay valid.

The verifier uses the local project to rebuild the expected dependency list,
checks each included file and compares the resulting hashes with
`handoff.json`. It reports a missing or changed file, a changed review,
a redirected reference or a conflicting receipt. It never uses receipt
paths to find files outside the handoff. The receipt supports integrity
checks and carries no digital signature. Verify the sender separately.

## Included files

| Reference | What collection does |
| --- | --- |
| Primary and authored glTF/GLB | Keeps the original file and recorded relative buffers, textures, linked files and IES profiles. Embedded resources travel in the model. |
| BIM | Copies local IFC and dotBIM files. Authored IFCX assets include recorded layers and referenced local material images. |
| Authored images | Copies the original image with its recorded fingerprint. |
| Attached BCF | Copies archives intact. For loose `.bcf` markup, follows local viewpoint and snapshot references and includes native sidecars when present in the topic folder. |
| Recorded media | Includes or omits recorded video files and camera sessions together. Included sessions retain committed segment receipts, media, track directories and referenced local telemetry. Transient recordings and live streams are outside the saved project. |

Each source, authored asset and annotation gets a separate numbered
directory. Equal filenames can refer to different bytes. Shared inputs
can appear in more than one directory. The preview counts each copy.
Relative dependency strings participate in model revision hashes. The
collector preserves them, including parent links, by retaining enough
parent folders inside each source directory. Absolute owner paths can
be rebased. An absolute or external dependency that needs a model edit
blocks collection. Use a portable source revision and save the review again.

Use direct local files on trusted storage. Links, redirected paths,
unavailable files, ambiguous destinations and unresolved saved revisions
require review. Keep folders and mounts fixed during collection. The
collector hashes the input stream, checks a staged copy, rechecks the
originals and publishes the folder with a single no-replace rename.
A failed copy leaves the final destination unpublished. A filesystem
without exclusive directory publication cannot host the destination.

## Command line

The [CPU project tools](review-project-format.md#read-only-validator) can
preview, collect and verify without Vulkan. The CLI includes recordings by
default. Supply `--exclude-media` before the action for an explicit omission.

```sh
ReviewProjectValidator --preview-handoff design.vsrproject
ReviewProjectValidator --collect-handoff design.vsrproject ReviewCopy
ReviewProjectValidator --verify-handoff ReviewCopy
ReviewProjectValidator --exclude-media --collect-handoff design.vsrproject SmallerCopy
```

These modes print JSON. Exit 0 means the requested operation succeeded.
Exit 1 reports a problem and exit 64 indicates incorrect arguments.
A successful partial copy has `complete: false`. Preview and collection
report `ready`. Offline verification reports `valid`. Check `diagnostics`
and the per-file status for details. See [metadata limits](bounded-json.md)
for trusted large inputs.

The receipt uses `container.review-handoff` version 1. Its `projectVersion`
is the version written by the native project writer. `files` records logical
references, relative destinations, inclusion, requirement and fingerprints.
`omissions` lists excluded references with reasons. `totalBytes` counts
included payloads and the rewritten review. It excludes the receipt itself.
The preview shows the original review fingerprint. The receipt records the
new review fingerprint. Original machine paths stay out of the receipt.

## Regression checks

The [mixed CLI test](../tests/validation/review_handoff_tests.py) relocates
full and partial folders and checks each file against the receipt.
The [native replay](../tests/validation/review_handoff_runtime_regression.py)
uses Vulkan with Khronos validation and a local FFmpeg command. In a Windows
Release build with tests enabled, set `$build` to the build directory.

```powershell
$env:CONTAINER_RUN_GPU_REVIEW_HANDOFF = '1'
$env:CONTAINER_REVIEW_FFMPEG = (Get-Command ffmpeg).Source
ctest --test-dir $build -C Release -R '^review_handoff(_cli_tests|_tests|_gpu_regression)$' -V
```

The native test checks the relocated selection, a measured 3 m span,
the attached note, rendered texture and image colors, a BCF viewpoint
and the recorded camera status. It keeps PNGs, telemetry and a JSON report
under the directory printed in the test log.
