# Consolidation evidence

This is the 13 December 2026 review of [#983](https://github.com/semihguresci/VulkanSceneRenderer/issues/983) against
[04857132](https://github.com/semihguresci/VulkanSceneRenderer/tree/048571322646f9c9cd2278e414f77f63f66217d9).
The [capability map](capabilities.md) covers user and developer entry points.
The 6 December inventory and the [earlier design review](solid-separation-of-concerns-review.md)
are historical records. The review below preserves the original acceptance
text and uses merged changes and measured outcomes to assess coverage.

## Implementation record

P1 identifies milestone work. P2 covers continuing performance, maintainability
and evidence. The linked changes contain test procedures and results for their
own revisions. The benchmark is a subsequent measurement of the same packaged
candidate. For published downloads see the [release table](capabilities.md#build-and-release-availability).

| Component and priority | Issue and dependencies | Outcome and evidence |
| --- | --- | --- |
| SDK · P1 | [#984](https://github.com/semihguresci/VulkanSceneRenderer/issues/984) → [#985](https://github.com/semihguresci/VulkanSceneRenderer/issues/985) → [#986](https://github.com/semihguresci/VulkanSceneRenderer/issues/986) | [#1014](https://github.com/semihguresci/VulkanSceneRenderer/pull/1014) verifies the public version across translation units. [#1016](https://github.com/semihguresci/VulkanSceneRenderer/pull/1016) builds selected CPU modules without graphics dependencies. [#1017](https://github.com/semihguresci/VulkanSceneRenderer/pull/1017) runs an [installed consumer](../examples/cpu-sdk/main.cpp) after relocation. |
| Runtime · P1 | [#987](https://github.com/semihguresci/VulkanSceneRenderer/issues/987) follows the device boundary | [#1018](https://github.com/semihguresci/VulkanSceneRenderer/pull/1018) separates Vulkan setup and presentation. [#1029](https://github.com/semihguresci/VulkanSceneRenderer/pull/1029) tests the [scene host](adr/0002-vulkan-runtime-boundary.md) and compares desktop images. |
| Documents · P1 | [#988](https://github.com/semihguresci/VulkanSceneRenderer/issues/988) uses the installed ReviewProject component | [#1028](https://github.com/semihguresci/VulkanSceneRenderer/pull/1028) replays typed object commands and tests [undo and save scope](editor-history.md), occurrence identity and stale edits. |
| Persistence · P1 | [#989](https://github.com/semihguresci/VulkanSceneRenderer/issues/989) extends the native reader | [#1020](https://github.com/semihguresci/VulkanSceneRenderer/pull/1020) checks the [validator](review-project-format.md#read-only-validator), relocation and checkpoint recovery. See the draft decision below. |
| CI · P1 | [#990](https://github.com/semihguresci/VulkanSceneRenderer/issues/990) builds on shared diagnostics | [#1019](https://github.com/semihguresci/VulkanSceneRenderer/pull/1019) builds the final application and shaders and verifies [CPU and software media inventories](build-and-test.md), including missing and skipped test controls. |
| Package · P1 | [#991](https://github.com/semihguresci/VulkanSceneRenderer/issues/991) consumes [#990](https://github.com/semihguresci/VulkanSceneRenderer/issues/990) | [#1030](https://github.com/semihguresci/VulkanSceneRenderer/pull/1030) verifies the relocated [candidate](candidate-qualification.md) across review, raster rendering and capture. A changed shader hash fails preflight. |
| Performance · P2 | [#992](https://github.com/semihguresci/VulkanSceneRenderer/issues/992) consumes [#991](https://github.com/semihguresci/VulkanSceneRenderer/issues/991) | [#1031](https://github.com/semihguresci/VulkanSceneRenderer/pull/1031) measures the Release ZIP without validation. Three calibration runs and a fourth independent run on RTX 2080 SUPER yielded 39 passing comparisons. [Measured values](https://github.com/semihguresci/VulkanSceneRenderer/blob/4edeb04330962ea59e23f77e3d24c6dc84136b9f/tests/benchmarks/results/mixed-workflow-windows-nvidia.json). |
| Documentation · P2 | [#993](https://github.com/semihguresci/VulkanSceneRenderer/issues/993) uses the contracts above | [Architecture](architecture.md), [capabilities](capabilities.md) and this audit connect source, examples, tested configurations and availability. |
| Diagnostics · P1 | [#1006](https://github.com/semihguresci/VulkanSceneRenderer/issues/1006) supports [#990](https://github.com/semihguresci/VulkanSceneRenderer/issues/990) and [#991](https://github.com/semihguresci/VulkanSceneRenderer/issues/991) | [#1015](https://github.com/semihguresci/VulkanSceneRenderer/pull/1015) exercises shared [validation classification](../tools/vulkan_diagnostics.py) across queues and captures. |
| Shader interfaces · P2 | [#1007](https://github.com/semihguresci/VulkanSceneRenderer/issues/1007) extends [#990](https://github.com/semihguresci/VulkanSceneRenderer/issues/990) | [#1027](https://github.com/semihguresci/VulkanSceneRenderer/pull/1027) compares compiled layouts with production host declarations and [rejects incompatible variants](shader-interfaces.md). |
| Dependencies · P2 | [#1008](https://github.com/semihguresci/VulkanSceneRenderer/issues/1008) supports CI and packaging | [#1024](https://github.com/semihguresci/VulkanSceneRenderer/pull/1024) checks [selected runtime pins](selected-dependencies.md), overlays, installed headers and package provenance. |
| BIM analysis · P2 | [#1009](https://github.com/semihguresci/VulkanSceneRenderer/issues/1009) shares editor and CLI work | [#1025](https://github.com/semihguresci/VulkanSceneRenderer/pull/1025) checks [analysis cancellation](bim-analysis.md), stale results, replacement and matching CLI reports. |
| GPU edits · P2 | [#1010](https://github.com/semihguresci/VulkanSceneRenderer/issues/1010) complements [#988](https://github.com/semihguresci/VulkanSceneRenderer/issues/988) | [#1026](https://github.com/semihguresci/VulkanSceneRenderer/pull/1026) checks staged material and light publication across frame images. A rejected edit preserves the previous binding and image. |
| Metadata · P2 | [#1011](https://github.com/semihguresci/VulkanSceneRenderer/issues/1011) builds on [#989](https://github.com/semihguresci/VulkanSceneRenderer/issues/989) | [#1021](https://github.com/semihguresci/VulkanSceneRenderer/pull/1021) exercises the [bounded reader](bounded-json.md) and explicit trusted-project overrides. These budgets apply to metadata. |
| Files · P2 | [#1012](https://github.com/semihguresci/VulkanSceneRenderer/issues/1012) supports capture and export | [#1022](https://github.com/semihguresci/VulkanSceneRenderer/pull/1022) checks [staged publication](staged-publication.md) under competing writes and interrupted batches. |
| Launch · P2 | [#1013](https://github.com/semihguresci/VulkanSceneRenderer/issues/1013) serves editor and capture callers | [#1023](https://github.com/semihguresci/VulkanSceneRenderer/pull/1023) checks shared [option metadata](renderer-launch-options.md) against native and Python callers. |

## Selected closed issues and draft decisions

- **[#461](https://github.com/semihguresci/VulkanSceneRenderer/issues/461) · installed capture.** The three original acceptance items
  are covered by [#621](https://github.com/semihguresci/VulkanSceneRenderer/pull/621). The [client contract](local-capture-api.md)
  defines discovery, version negotiation, errors and cancellation. The
  [installed test](../tests/validation/installed_capture_api_regression.py)
  ran CLI, external C++ and Python against one recipe on Windows RTX and
  Linux lavapipe. Manifests, receipts and EXRs matched. It exercised resume,
  changed output, missing input, incompatible versions and missing Vulkan ICD.
  Clean offline installation remains a separate release check.
- **[#542](https://github.com/semihguresci/VulkanSceneRenderer/issues/542) and [#540](https://github.com/semihguresci/VulkanSceneRenderer/issues/540) · desktop.** The
  [shell implementation](https://github.com/semihguresci/VulkanSceneRenderer/commit/fc54b2dfc8af2e65be388cd808c5673474044491)
  and [BIM qualification](https://github.com/semihguresci/VulkanSceneRenderer/commit/6b9a8579e93463bac81a5c5de073ed82d75cf461)
  support the single-window Dear ImGui decision. See the
  [keyboard workflow](current-editor-controls.md#review-by-keyboard) and
  [native results](bim-editor-qualification.md) for snapping, selection,
  editing, undo, layout restore, preview uploads and timing. Win32 ran at
  150% and X11 at 100% and 150%. Windows 100%, mixed-DPI transitions,
  detached windows, native Wayland input and screen-reader access remain
  outside that evidence.
- **[#539](https://github.com/semihguresci/VulkanSceneRenderer/pull/539) · supersede the proposed format.** Preserve its JSON Schema,
  Python checker and inspection example as design history. The proposed
  `.vsrproj` assets and nodes use a different model. Follow the
  [canonical project contract](review-project-format.md) delivered by
  [#989](https://github.com/semihguresci/VulkanSceneRenderer/issues/989) and [#1020](https://github.com/semihguresci/VulkanSceneRenderer/pull/1020). There is no automatic conversion from that draft.
- **[#548](https://github.com/semihguresci/VulkanSceneRenderer/pull/548) · supersede the rollout plan and retain its comparison.**
  Preserve the RmlUi and Flutter trade-offs and mixed-DPI goals. The draft's
  three Basic catalog messages are an illustration. Use the
  [Editor v1 fixture](../tests/fixtures/a2ui/editor-surfaces.jsonl) from
  [#651](https://github.com/semihguresci/VulkanSceneRenderer/pull/651) and native GPU receipts from [#652](https://github.com/semihguresci/VulkanSceneRenderer/pull/652) for current replay.
- **[#982](https://github.com/semihguresci/VulkanSceneRenderer/pull/982) · merged independently.** [The merge](https://github.com/semihguresci/VulkanSceneRenderer/commit/6e23c0533ecd6252f80c39ac98178cbff1b20df4)
  provides `--screenshot-offscreen`. All 32 paired viewport PNG and
  scene-linear EXR images matched on RTX 2080 SUPER. This bypasses
  presentation and leaves the native clipping control below outstanding.

## Open qualification work

| Owner | State and remaining evidence |
| --- | --- |
| [#80](https://github.com/semihguresci/VulkanSceneRenderer/issues/80) · rendering | **Awaiting hardware.** Repeat DDGI and ray-query image, synchronization, performance and fallback checks on AMD, Intel and newer NVIDIA devices. |
| [#167](https://github.com/semihguresci/VulkanSceneRenderer/issues/167) · presentation | **Needs reproduction.** Use a native window system and driver where forcing `clipped=VK_TRUE` visibly damages the control. The tested Win32 control did not reproduce it. |
| [#226](https://github.com/semihguresci/VulkanSceneRenderer/issues/226) · Forward BIM | **Needs reproduction.** The [fixture](../tests/validation/bim_floor_plan_runtime_regression.py) and candidate checks pass. Preserve the request for the original scene, settings and viewport. |
| [#284](https://github.com/semihguresci/VulkanSceneRenderer/issues/284) · robotics | **Awaiting runtime.** Execute the [Isaac Sim and Isaac Lab checks](bim-isaac-smoke.md) against the exported BIM and verify semantic identities and scale. |
| [#455](https://github.com/semihguresci/VulkanSceneRenderer/issues/455) → [#470](https://github.com/semihguresci/VulkanSceneRenderer/issues/470) · release | **Awaiting a clean offline Windows GPU host.** Install, open the fixture, capture, export, reopen, upgrade and remove. Verify preserved recipes and output. A relocated development ZIP covers only part of this sequence. |
| [#538](https://github.com/semihguresci/VulkanSceneRenderer/issues/538) · video | **Awaiting hardware.** Exercise the [physical decode-only probe](bim-live-robot-sensors.md#decode-only-device-checks) with unmodified H.264 capabilities and confirm independent encoder rejection. |

Use these existing records for follow-up. The release part of [#983](https://github.com/semihguresci/VulkanSceneRenderer/issues/983)
remains tied to [#455](https://github.com/semihguresci/VulkanSceneRenderer/issues/455) and [#470](https://github.com/semihguresci/VulkanSceneRenderer/issues/470). A green build alone cannot
establish offline installation or availability of a new preview.
