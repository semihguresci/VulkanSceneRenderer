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

## Explain a measured pass

After completing a GPU timing run, open **Live assistant**. Select **Local
llama.cpp** or **Gemini**, enter a model ID, and choose **Text** or **A2UI
panel**. The tab previews the completed receipt's pass ID, sample count, and
median, minimum and maximum in milliseconds. Use **Run local inference** or
**Send timing to Gemini** to send that snapshot. The editor sends the fixed
timing question and the previewed fields. Models, file paths, camera frames,
notes and project metadata stay in the editor.

The renderer supplies the measured values directly to the answer panel. The
provider chooses a short explanation from the allowed `summary` values for
this timing workflow. The editor invokes its typed renderer APIs itself. Live
providers receive the completed receipt and return one structured answer.
Canceling a request leaves the viewport available for editing.

| Mode | Endpoint and response |
| --- | --- |
| **Offline replay** | Local A2UI JSONL with step and playback controls |
| **Local llama.cpp** | Loopback chat completions with a schema-constrained, buffered response |
| **Gemini** | Gemini Developer API `generateContent` with a schema-constrained, buffered response |

### Connect a provider

For local inference, start a model in llama.cpp on IPv4 loopback. Enter the
same model alias and port in **Live assistant**. The editor uses
`http://127.0.0.1:<port>/v1/chat/completions`. The Windows validation used
llama.cpp b12948 with Qwen2.5-0.5B-Instruct Q4_K_M.
[llama.cpp server documentation](https://github.com/ggml-org/llama.cpp/tree/master/tools/server) ·
[Qwen model](https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF)

```powershell
llama-server -m .\qwen2.5-0.5b-instruct-q4_k_m.gguf --alias renderer-fixture --host 127.0.0.1 --port 8080
```

For Gemini, set `CONTAINER_GEMINI_API_KEY` in your user environment before
starting the renderer, then enter an available model ID that supports structured
output. The renderer sends the credential in the authentication header over
HTTPS. Provider and model settings apply to the current editor session. The credential stays out of
project manifests, replay files, error messages and logs.
[Gemini API keys](https://ai.google.dev/gemini-api/docs/api-key) ·
[Gemini structured output](https://ai.google.dev/gemini-api/docs/structured-output)

Live provider requests use WinHTTP on Windows and libcurl 7.68 or newer when
available on other platforms. GPU timing and offline replay work independently
of live provider support.

## Propose a light intensity edit

Select an editable light in **Lights** or pick its icon in the viewport. Open
**View → Assistant Surfaces → Light editor**. The inspector shows the selected
light and its current intensity. Enter a proposed value and choose
**Preview change** to see the before and after values with their units.
The form accepts renderer intensity values from 0 to 100,000. IES lights show
the same range as a photometric multiplier.

Use **Revise preview** to review another value, **Reject preview** to discard
the change, or **Apply change** to commit it. The editor checks the selected
light and scene revisions again at commit time. When a preview goes stale,
create a new one from the current inspector. Closing Assistant Surfaces
discards its pending preview.
The local form works offline.

Apply records one **Light intensity** action in the same history used by the
manual **Lights** inspector. Use **Ctrl+Z** to undo and **Ctrl+Y** to redo.
The edit lives in the scene override and can be exported through **Save As**.
[Scene edit history](editor-history.md)

## Review inspection results and camera evidence

Open **View → Assistant Surfaces → Inspection**. Use **Out of tolerance** to
find checks that exceed their saved limits, **Selected occurrence** to find
checks attached to the selected model element, or **All checks** to see stale
and indeterminate results. Choose a check to see its measurement ID, units,
recorded value, and source revision. **Open saved measurement** selects it in
Measurements. **Focus model element** frames an available source occurrence.

To link a recording, open a finalized session in **Camera player**, add the
camera, and pause it on the frame you want. Choose the paused camera tile under
**Camera evidence** for the selected check and select **Link recording**. Save
the review project to keep the link. Checks that share the same saved
measurement share its recording link. Move the project and its session folder
together to keep relative paths usable.

**Open recorded frame** shows that frame in a temporary Camera player preview.
It preserves the other tiles' playback positions. The details show the clock
domain, time mapping, available interval and recorded PTS. A gap, changed
recording, or unmapped session time is shown as unavailable. A camera with no
session mapping can still play evidence linked to its independent media clock.
Both the query and the video stay in the local editor.
[Camera sessions and portability](bim-live-robot-sensors.md#save-camera-layouts-and-place-recorded-video)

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
invalidates its pending messages.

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
cmake --build out/build/windows-release --target VulkanSceneRenderer a2ui_surface_tests gpu_timing_assistant_tests assistant_session_tests assistant_light_edit_tests
ctest --test-dir out/build/windows-release --output-on-failure -R "^(a2ui_surface_tests|gpu_timing_assistant_tests|assistant_session_tests|assistant_light_edit_tests)$"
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

The [native light edit regression](../tests/validation/assistant_light_edit_windows_runtime_regression.py)
drives the local form and checks actual light values, the history cursor,
selection and target invalidation, and the original source files.

```powershell
python -B tests/validation/assistant_light_edit_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/a2ui-light-edit
```

The assistant tests compare recorded local and Gemini responses against the
same synthetic GPU receipt. They verify the outgoing fields, structured answer,
timing bindings, cancellation, timeout, missing key and quota handling.
For a real local request, start the llama.cpp example above and run the test
with these variables.

```powershell
$env:CONTAINER_TEST_LOCAL_ASSISTANT_PORT = '8080'
$env:CONTAINER_TEST_LOCAL_ASSISTANT_MODEL = 'renderer-fixture'
ctest --test-dir out/build/windows-release --output-on-failure -R '^assistant_session_tests$'
python -B tests/validation/a2ui_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/a2ui-local-inference `
  --assistant-local-port 8080 --assistant-local-model renderer-fixture
```

The optional Gemini test sends the same synthetic receipt to the configured
Gemini model. To opt in, set `CONTAINER_TEST_GEMINI=1` and
`CONTAINER_TEST_GEMINI_MODEL`, supply `CONTAINER_GEMINI_API_KEY` through your
user environment, and run the same test. This request uses your Gemini quota.
