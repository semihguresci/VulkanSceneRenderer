# A2UI editor surfaces

**View → Assistant Surfaces** opens a dockable Dear ImGui panel.

## Measure a render pass

On **Live GPU timing**, select a **GPU pass** and choose **Measure GPU pass**.
The list comes from the latest retired GPU recording. The answer displays the
pass, timing source, render technique, model, render size and MSAA from the
measurement receipt. It shows sample progress as frames retire and displays
the median and range in milliseconds after the run completes.

**Cancel measurement** stops a pending run. If the scene geometry, active
model, render technique, render size, MSAA or timing source changes during
the run, the receipt retains its original context and the panel shows why
the run ended. Canceled and unavailable results show no timing figures.
The native panel runs locally without an assistant provider or an MCP listener.
It uses the same service as the [GPU measurement tools](renderer-mcp.md#measurements).

## Play a local replay

On **Offline replay**, enter the JSONL file and select **Open replay**.
**Next message** steps through it, and **Play** runs the messages in order.
**Restart replay** starts a fresh session. **Cancel replay** closes the current
surfaces.

```powershell
.\out\build\windows-release\VulkanSceneRenderer.exe --a2ui-replay tests/fixtures/a2ui/editor-surfaces.jsonl
.\out\build\windows-release\VulkanSceneRenderer.exe --a2ui-capabilities
```

In the example, **Synthetic recorded sample** moves from 8.4 ms to 7.6 ms. **Refresh GPU
timings** reads the latest retired GPU pass sum from renderer telemetry.
**Last retired GPU pass sum** displays the measurement when a sample is available.

## Supported catalog

The renderer advertises the [Editor v1 catalog](../tests/fixtures/a2ui/editor-catalog.json)
using the A2UI 1.0 renderer-capabilities envelope. The catalog ID is a protocol
identifier. The offline replay reads only the selected local JSONL file.

| Component | Behavior |
| --- | --- |
| Text | Literal or bound text and optional semantic description |
| Column, Row | Children in authored order, with rows wrapping in narrow docks |
| Value | Label, literal or bound scalar, and optional unit |
| Select | One declared option written to a writable model binding |
| Button | Local `refreshGpuTimings` action on user activation |

Messages create and delete surfaces, replace individual component definitions,
and patch the data model. The visible tree starts at `root`. Bindings use
absolute JSON Pointers and `/` identifies the whole data model. The editor owns
`/host/gpuPassSumMs` and reserves `/host` for host data. A surface ID can be
reused after deletion. Component controls keep their identity across updates
within a surface lifetime.

Invalid messages show a plain-text error and leave existing surfaces available.
The app's protocol core bounds the number of surfaces and components, model
size, tree depth, and replay sizes. Local action dispatch accepts the declared
GPU timing action from an activated button. Starting or canceling a session
invalidates its pending messages. Provider connectivity is tracked separately
in [#544](https://github.com/semihguresci/VulkanSceneRenderer/issues/544).

Keyboard navigation reaches the choice and timing controls with visible Dear
ImGui focus. Semantic descriptions remain in the component model and can
appear with the item in the editor. OS screen readers and accessibility bridges
have yet to be verified for this panel.

## Verification

The [pinned schemas and license](../tests/fixtures/a2ui/upstream) identify the
upstream A2UI commit. The [schema replay](../tests/validation/a2ui_surface_schema_regression.py)
uses a local schema registry. It checks the supported lifecycle and catalog
properties. Run it with Python and `jsonschema` 4.18 or newer.

```powershell
python -B tests/validation/a2ui_surface_schema_regression.py
cmake --build out/build/windows-release --target VulkanSceneRenderer a2ui_surface_tests gpu_timing_assistant_tests
ctest --test-dir out/build/windows-release --output-on-failure -R "^(a2ui_surface_tests|gpu_timing_assistant_tests)$"
python -B tests/validation/a2ui_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/a2ui-replay
```

The native replay requires a Windows Ninja Release build, the matching Visual
Studio developer shell, and the Khronos Vulkan validation layer. It links a
private instrumented renderer to drive the actual ImGui controls and observes
focus, data updates, local activation, fallback text, and viewport input. The CPU
tests also verify canceled and late messages, selection state, and surface reuse.
[A2UI 1.0 schemas](https://a2ui.org/specification/v1.0/schemas/) ·
[Catalog negotiation](https://a2ui.org/concepts/catalogs/)
