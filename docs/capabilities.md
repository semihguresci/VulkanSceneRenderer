# Capability and release map

Release evidence covers [source at 04857132](https://github.com/semihguresci/VulkanSceneRenderer/tree/048571322646f9c9cd2278e414f77f63f66217d9)
and was reviewed on 13 December 2026. The API and file format entries describe
the current checkout. Start with the [architecture](architecture.md)
for component ownership. [Consolidation evidence](consolidation-evidence.md)
links the backlog, design history and remaining qualification work.

## Build and release availability

| Distribution | Evidence and scope |
| --- | --- |
| [Windows TAA preview](https://github.com/semihguresci/VulkanSceneRenderer/releases/tag/v0.2.0-taa-preview) | Latest GitHub prerelease at the review date, source `dd3d6a58`. The [extracted ZIP checks](taa-validation.md#extracted-windows-preview) cover raster TAA. [The earlier preview](https://github.com/semihguresci/VulkanSceneRenderer/releases/tag/v0.1.0-preview.1) is a separate build. Neither establishes delivery of the December consolidation work. |
| [Robotics workflow run](https://github.com/semihguresci/VulkanSceneRenderer/actions/runs/46158536771) | Paired Windows sensor and Ubuntu Nav2 archives at `030d62c8`, listed to expire 26 February 2027 at 15:11 UTC. Sign in and follow the [download and checksum steps](bim-robotics-preview-release.md). These are temporary workflow artifacts. |
| [Local Windows candidate](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030) | Release `8a411e5f` on RTX 2080 SUPER, driver 610.88. All 18 [candidate operations](candidate-qualification.md) passed in one relocated ZIP. This local test package is unpublished. |
| [Current source builds](build-and-test.md) | Build and install the CPU SDK, scene runtime, capture tools or desktop from the chosen revision. The entries below describe source availability unless a package is explicitly identified above. |

## Choose an interface

**Implemented** means there is a source path for the operation. **Qualified**
covers only the linked configuration and steps. **Experimental** marks a
narrower integration whose coverage depends on the data or runtime. A test
recipe alone does not qualify a new host.

| Operation and owner | Guide and working example | Evidence and limits |
| --- | --- | --- |
| CPU libraries · [public version](../include/Container/ContainerCore.h) | [CPU SDK](cpu-sdk.md) · [installed example](../examples/cpu-sdk/main.cpp) | **Qualified** by the [relocated C++23 consumer](https://github.com/semihguresci/VulkanSceneRenderer/pull/1017). Foundation, ReviewProject, Clock and Drive run without graphics tooling. The CMake package exposes the documented header subset. |
| Offscreen scene host · [SceneRuntime](../include/Container/renderer/runtime/SceneRuntime.h) | [Runtime SDK](adr/0002-vulkan-runtime-boundary.md) · [external host](../examples/scene-runtime/main.cpp) | **Qualified** on Windows x64, MSVC 19.51 and RTX 2080 SUPER in [#1029](https://github.com/semihguresci/VulkanSceneRenderer/pull/1029). The local and installed hosts verified 16 diagnostic RGBA8 frames across four lifetimes. Use the desktop for full materials and editing. |
| Raster and temporal rendering · [techniques](../src/renderer/core/RenderTechnique.cpp), [history](../src/renderer/temporal/TemporalManager.cpp) | [TAA commands](temporal-rendering.md#running-taa) · [moving object](../models/validation/taa_object.json) | **Qualified** at 1× in Forward and Deferred on [Windows RTX 2080 SUPER](taa-validation.md). [FSR](fsr-upscaling.md#audit-results) and [DLSS](dlss-upscaling.md#raster-super-resolution) have separate optional SDK and device results. The local candidate disables both. |
| Tracing · [native pipeline](../src/renderer/pathtracing/NativeReferenceRayPipeline.cpp), [progressive pass](../src/renderer/pathtracing/ReferencePathTracePass.cpp) | [Path tracing controls](reference-path-tracing.md) · [BIM examples](images/readme/README.md#traced-bim-plans-and-elevations) | **Implemented** with hardware checks. See the [native regression](../tests/validation/native_vulkan_ray_tracing_runtime_regression.py) and the [4,096-sample Cornell comparison](https://github.com/semihguresci/VulkanSceneRenderer/pull/1029). The candidate plan checks cover raster only. |
| Import and scene · [primary model](../src/utility/SceneManager.cpp), [sidecars](../src/renderer/bim/BimManager.cpp) | [glTF coverage](gltf-capabilities.md) · [IFC limits](ifc-import.md) · [mixed model example](review-project-format.md#save-both-artifacts-and-reopen-the-review) | **Qualified** for the [IFC and glTF review](../tests/validation/candidate_review.py) and [dotBIM plans](../tests/validation/candidate_rendering.py) in [#1030](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030). [Gaussian site layers](neural-site-captures.md) draw in raster views. The standalone splat and radiance-field technique names are reserved. |
| Review and measurement · [serializer](../src/utility/ReviewProject.cpp), [session](../include/Container/utility/ReviewObjectSession.h), [snapping](../src/renderer/bim/BimMeasurementSnapping.cpp) | [Save both artifacts](editor-history.md) · [validate a project](review-project-format.md#read-only-validator) | **Qualified** for a 3 m ruler on a millimetre IFC, occurrence note, relocation, identical relink and recovery in [#1030](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030). Project save preserves references. Save native model edits separately. |
| Media · [decoder](../src/media/VideoDecoder.cpp), [playback](../src/media/VideoPlayback.cpp) | [Local review](display-and-image-export.md#review-a-local-video) · [generated clips](../tests/validation/video_pts_fixtures.py) | **Qualified** for [12 software cases](../tests/utility/video_decoder_tests.cpp) with FFmpeg 8.1.2 in [#1019](https://github.com/semihguresci/VulkanSceneRenderer/pull/1019). Encoding is a separate option. The local candidate verifies recording references with decoding off. Physical decode-only qualification awaits [#538](https://github.com/semihguresci/VulkanSceneRenderer/issues/538). |
| Robotics · [clock](../include/Container/robotics/SimClock.h), [collision world](../include/Container/robotics/BimCollisionWorld.h) | [Module boundaries](adr/0001-robotics-module-boundaries.md) · [doorway demonstrations](bim-robotics-preview.md) | **Qualified** for the [Windows dataset and Ubuntu Jazzy workflows](bim-robotics-preview-release.md#reproduce-the-demonstrations). Live collision uses optional Jolt. [Isaac integration](bim-isaac-smoke.md) is **experimental** pending external execution. |
| Calibrated capture · [local API](../include/Container/capture/LocalCapture.h) | [Client guide](local-capture-api.md) · [C++](../examples/local-capture/main.cpp) · [Python](../examples/local-capture/capture_example.py) · [recipe](../examples/dataset/capture.json) | **Qualified** for installed C++, CLI and Python parity on Windows RTX and Linux lavapipe in [#621](https://github.com/semihguresci/VulkanSceneRenderer/pull/621). [#1030](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030) adds candidate cancellation, resume, export and tamper checks. The clean offline lifecycle remains open. |
| Editor and assistant · [A2UI](../src/utility/GuiManagerA2ui.cpp), [MCP](../src/renderer/core/RendererMcpServer.cpp) | [Replay the local catalog](a2ui-editor-surfaces.md) · [JSONL example](../tests/fixtures/a2ui/editor-surfaces.jsonl) · [MCP setup](renderer-mcp.md) | **Qualified** for [docked BIM interactions](bim-editor-qualification.md), [local GPU measurements](https://github.com/semihguresci/VulkanSceneRenderer/pull/652) and the [Windows MCP run](../tests/visual-regression/renderer-mcp/windows-nvidia/renderer-mcp-results.json). The listener is opt-in. Live provider access requires separate configuration and evidence. |

## Match the right version

| Identifier | Compatibility decision |
| --- | --- |
| [SDK 1.0.0](../cmake/SdkPackage.cmake) | Select the required C++ components and a compatible package version. Same-major CMake selection does not guarantee binary interchangeability. Match architecture, compiler, runtime and configuration across the C++ boundary. |
| [Capture API v1](../include/Container/capture/LocalCapture.h) | Check `ContainerCapture version` and request `--api-version 1`. Recipe, batch and sample schema versions are checked independently. |
| [Review project](review-project-format.md) | `VulkanSceneRendererReviewProject` reads versions 1–15. The writer selects v3–15 from document content. Holding a recording's last frame requires at least v14. An IFC quantity takeoff requires v15. Use `ReviewProjectValidator` for a read-only check. |
| [Build evidence](candidate-qualification.md#read-the-evidence) | Identify the source commit, package, executables, shaders and fixtures by their recorded hashes. Match build options, compiler, device and driver before reusing a result. A product tag alone cannot identify those inputs. |
