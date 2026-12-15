# Refactoring validation record

Use [Architecture](architecture.md) for runtime ownership, the
[build profiles](build-and-test.md) for dependencies and the
[capability map](capabilities.md) for tested configurations. The
[2025 plan](https://github.com/semihguresci/VulkanSceneRenderer/blob/d99bd97f81c03cbc93b7e59c8aa55b2d53f2061f/docs/refactoring-plan.md)
records the original migration and dependency graph.

## Decisions and evidence

The split replaced aggregate dependencies with focused `Dep_*` groups and
subsystem targets. Public includes retain the `Container/` prefix and the
`container::` namespace. Keep ownership local to the manager responsible for
a resource. The renderer coordinates changes, techniques register passes
and the recorder executes the [render graph](../tests/renderer/core/render_graph_tests.cpp).
The shared ECS provides renderables, point lights and active camera state.

The namespace, header and frontend checkpoints each recorded 38 passing
tests. The final structural cleanup recorded eight suites with at least
78 tests passing. The [header audit](https://github.com/semihguresci/VulkanSceneRenderer/blob/d99bd97f81c03cbc93b7e59c8aa55b2d53f2061f/docs/refactoring-plan.md#L397-L414)
measured include counts. It left incremental build time unmeasured.

## Evidence still needed for the original targets

- Compare incremental rebuild times before and after the header changes with
  the same compiler, build options and modified header. Record both revisions.
- Verify the relevant GPU integration tests run in CI with a specified
  software Vulkan driver. Record device initialization, buffer allocation,
  shader compilation, pipeline configurations and render comparisons.
  List skipped or unsupported cases separately. See the
  [runtime test profile](build-and-test.md#offscreen-scene-runtime).
- Define the public API inventory, map tested entry points to it and report
  coverage against the original 80% target. The
  [installed CPU SDK test](../tests/validation/installed_cpu_sdk.py) checks
  one supported consumer profile.

These checks were left open in the original plan. Use dated results for any
claim about today's build speed, API coverage or CI support.
