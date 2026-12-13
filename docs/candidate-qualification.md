# Windows candidate qualification

Use this profile on a Windows machine with a display and a Vulkan GPU before
claiming support for the workflows below. It runs three journeys against one
relocated ZIP. The [routine product checks](build-and-test.md) verify the
build and exercise the profile's negative controls without requiring a GPU.

## Prepare a candidate

Use a clean checkout, an x64 Visual Studio developer shell, PowerShell 7,
Python 3.10+ with NumPy, Pillow and OpenCV with OpenEXR support, a Vulkan
1.4 driver and the Khronos validation layer. Install the build dependencies
described in the [build guide](build-and-test.md). Have an FFmpeg CLI with
the MPEG-4 encoder and `testsrc2` available to create the recording fixture.
The baseline build keeps the renderer's optional video backends disabled.

For a new Ninja Release build, run these commands from the repository root.
Choose an unused package version or output directory. Set `$runtime` to
the directory containing the Release executable for a multi-config build.

```powershell
$build = 'out/build/windows-release'
$runtime = $build
$version = '0.1.0-candidate.1'
$packages = Join-Path $PWD 'out/packages'
cmake --preset windows-release -DENABLE_TESTS=ON -DENABLE_VIDEO_DECODER=OFF -DENABLE_VIDEO_ENCODER=OFF -DENABLE_BIM_SAMPLE_MODEL_DOWNLOAD=OFF -DENABLE_TINYUSDZ_USD_LOADER=OFF
if ($LASTEXITCODE) { throw 'Configure failed' }
& ./tests/validation/run_product_validation.ps1 -BuildDirectory $build -Profile baseline
cmake --build $build --config Release --target BimRoboticsTwin OpenVdbTransportRender --parallel 4
if ($LASTEXITCODE) { throw 'Tool build failed' }
& ./cmake/package_windows.ps1 -Version $version -RuntimeDirectory $runtime `
    -BuildDirectory $build -VcpkgInstalledDirectory "$build/vcpkg_installed" -OutputDirectory $packages
```

The packager reads `product-artifacts/Release/inventory.txt`, verifies the
runtime copies against the configured SPIR-V files and stages just those
modules. Reconfigure older builds to generate this inventory. Keep the
ZIP, its `.zip.sha256` sidecar, and the matching baseline `artifacts.json`.
The latter independently identifies the renderer, revision, dependency
catalog and every expected shader.

## Run on hardware

Keep the output path short and use a **new** directory for each run. A
portable validation installation can set `VK_LAYER_PATH` to its manifest
directory. Use the same driver checkout as the packaged revision. Supply
the FFmpeg executable by absolute path if it is outside `PATH`.

```powershell
$zip = "$packages/VulkanSceneRenderer-$version-windows-x64.zip"
$ffmpeg = (Get-Command ffmpeg.exe).Source
python -B ./tests/validation/qualify_candidate.py `
    --archive $zip --product "$build/product-validation/baseline/artifacts.json" `
    --ffmpeg $ffmpeg --output out/qualification/run-1
if ($LASTEXITCODE) { throw 'Inspect the qualification index and failure log' }
```

The [runner](../tests/validation/qualify_candidate.py) verifies the archive
checksum and packaged manifest, checks the baseline identity and executes
from a fresh extraction. It removes development search paths and capture
overrides, records process launches, checks the protected payload after each
journey and compares native build, device UUID and driver telemetry across
journeys. Keep Python assertions enabled. Renderer replays request Vulkan
validation. Dataset Review also exercises its existing shipping mode with
validation disabled for that window.

| Journey | Required evidence |
| --- | --- |
| [Mixed review](../tests/validation/candidate_review.py) | A geometry-bound 3 m ruler on an IFC in millimetres, a note attached to a glTF occurrence and a local recording survive separate native and project saves. Move the bundle, reopen both files, observe an unresolved IFC, relink identical bytes and recover an unsaved note to a separate file. Verify units, fingerprints, anchors, placements, camera tile and a clean final reopen. |
| [Rendering](../tests/validation/candidate_rendering.py) | Toggle projected and source-elevation plans on a dotBIM wall. Switch deferred → forward → deferred and resize 320×240 → 400×240 → 320×240. Both raster backends must draw the plan in the viewport. The same overlay must leave scene-linear EXR pixels unchanged within a backend and extent. Verify the camera, model bounds, submitted overlay route and projected line positions at eleven checkpoints per output. |
| [Capture and recovery](../tests/validation/candidate_capture.py) | Use the packaged assembly and calibration for two samples. Cancel after the first commit, reject the pending sample, move the recipe, resume and compare with an uninterrupted batch. Check camera poses, frame times, labels, depth, hashes, RGB, COCO and YOLO exports. Reopen Dataset Review and reject a modified EXR. |

## Read the evidence

Publish the generated `release-notes.md` with `index.json` and the supporting
files, keeping their relative locations. Check paths for local information
before external distribution. The index records the package SHA-256,
build and shader identities, enabled options, fixture SHA-256 values, device,
capabilities and the hash of each journey receipt. The receipts list steps
in order, sources, backends, launches and diagnostic files relative to the
journey directory. Some inputs are deliberately moved or replaced during a
journey. The receipt preserves their identities at the point of use.

An interrupted run stays unqualified. A failure records the operation and
`failure.log`. Check the named receipt and its native log or frame telemetry.
Missing steps, skipped launches, inconsistent hardware and changed package
files fail qualification. Rerun all three journeys on a fresh extraction
after a fix.

These checks cover the tested Windows configuration. They leave BIM overlays
in ray and path tracing and video decoding unqualified. Track cross-vendor GPU
coverage in [#80](https://github.com/semihguresci/VulkanSceneRenderer/issues/80),
native clipping in [#167](https://github.com/semihguresci/VulkanSceneRenderer/issues/167),
the original Forward case in [#226](https://github.com/semihguresci/VulkanSceneRenderer/issues/226),
Isaac execution in [#284](https://github.com/semihguresci/VulkanSceneRenderer/issues/284),
offline installation in [#470](https://github.com/semihguresci/VulkanSceneRenderer/issues/470)
and physical decode-only hardware in [#538](https://github.com/semihguresci/VulkanSceneRenderer/issues/538).
