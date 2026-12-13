# Renderer launch options

The desktop executable, native capture worker and Python render queue share
a [common option table](../src/launch/LaunchRequest.cpp). Run
`VulkanSceneRenderer --help` for the common options and the feature-specific
switches supported by the application.

## Selecting a source

- A positional path supplies the model. A later `--model` replaces it.
  Supplying another positional path after a model is an error. Repeated
  settings use the last valid value, including `--taa` and `--no-taa`.
- With no explicit sources the desktop keeps its sample scene. An empty
  `--model` clears the sample. A standalone IFC, IFCX, dotBIM, USD or VDB
  model moves to the auxiliary slot and inherits the primary import scale
  unless `--bim-import-scale` was set. Explicit `--bim-model` preserves
  the primary slot.
- `--review-project` supplies the sources and excludes positional models,
  explicit model arguments and VDB volumes. See the [metadata policy](bounded-json.md)
  for opening a trusted project that exceeds the default JSON budget.

## Capturing a frame

`--hidden` hides the window. `--no-ui` disables the editor.
`--screenshot-offscreen` requests windowless PNG or EXR capture, disables the
editor and captures the viewport. `--visual-regression-capture` is an alias
for `--screenshot`. For example, from a staged runtime directory, run

```powershell
.\VulkanSceneRenderer.exe --model models/validation/cornell_box_local_light.gltf --render-technique path-tracing --screenshot-offscreen --screenshot frame.png
```

`--sensor-headless` requires a camera capture or a glTF label export.
A camera capture needs one BIM or glTF source and a new output directory.
glTF captures also need a label sidecar. Sensor capture uses lit deferred
rasterization at native resolution with one sample and TAA off.

## Compatibility

The parser rejects unknown technique names that previously fell back to
deferred rendering. The forward aliases remain valid. Recognition of a
technique does not guarantee a backend or device can run it. The deferred
renderer can draw site splats and radiance fields. The standalone names
`gaussian-splatting` and `radiance-field` remain reserved in the registry.

Path values must be nonempty except for the explicit empty model. A token
starting with `--` cannot serve as a value. Prefix a relative filename that
begins with two hyphens with `./`. Dimensions must fit positive signed
window dimensions. The frame loop needs room for a warmup increment and
an inclusive capture frame, so the largest warmup is 4,294,967,293 and the
largest capture frame is 4,294,967,294. Finite, nonpositive `--fixed-dt`
values retain the existing fallback. The runtime still chooses a supported
MSAA sample count.

## Maintaining the contract

[LaunchRequest.h](../include/Container/launch/LaunchRequest.h) represents
explicit values. The host owns defaults. `parse` returns the typed request
or throws a structured error carrying a kind and an option. `resolveSources`
combines the request with the host model and specialized inputs without
reading files. The application adapts successful requests to `AppConfig`.
Its feature dispatcher owns the remaining groups, including volume,
lighting, media and path-tracer controls.

Add the typed field, its descriptor and its application behavior together.
The table supplies help text, argument parsing, native argument generation
and the versioned [JSON description](../tools/renderer_launch_options.json).
The capture worker serializes its common fields through `arguments`. The
queue checks its arguments against the local description before starting a
renderer or writing output. Keep the description next to `render_queue.py`
when relocating the tool. A breaking change to the description needs a
schema version update and matching reader and package changes.

Regenerate the file from a configured CPU build and run the checks from
the repository root. Add the configuration subdirectory for multi-config
generators and use the platform's executable suffix.

```powershell
$b = "out/build/cpu-release"
cmake --build $b --target RendererLaunchOptions launch_request_tests
& "$b/RendererLaunchOptions.exe" --write tools/renderer_launch_options.json
ctest --test-dir $b --output-on-failure --no-tests=error -R '^(renderer_launch_description|launch_request_tests)$'
python -B tests/python/test_render_queue.py
```

The desktop validation profile also runs the linked launch and lighting
checks before application construction. See [build and test](build-and-test.md)
and [the installed capture API](local-capture-api.md).
