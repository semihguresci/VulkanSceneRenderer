# Local capture API

ContainerCapture validates v1 sensor recipes, runs resumable batches, and
verifies committed results from a C++ application, a console command, or
Python. All three send the same calibrated camera specs to the renderer's
headless Vulkan capture path. The editor's Camera Placement workspace uses
the same camera coordinate conventions and Deferred readbacks. See the
[camera dataset guide](sensor-camera-datasets.md) for recipe and label formats.

## Install the SDK and runtime

Build the renderer and capture executable, then install the `Capture`
component. The example uses a Windows Release build directory.

```powershell
cmake --build out/build/windows-release --config Release --target ContainerCapture VulkanSceneRenderer
cmake --install out/build/windows-release --config Release --component Capture --prefix out/capture-sdk
```

The install includes the static C++ client, console command, Vulkan renderer,
compiled shaders, and both examples. A native consumer needs a compatible
C++23 compiler to build its executable and a Vulkan 1.4 runtime and device
to capture. The installed native client and renderer run independently of
Python. The Python interface uses the standard library and launches the
same installed console command. Existing navigation and Gymnasium modules
use their existing packages.

The renderer's common launch options are described in
`share/ContainerCapture/tools/renderer_launch_options.json` under the
default install prefix. CMake consumers can use
`ContainerCapture_LAUNCH_OPTIONS` after `find_package(ContainerCapture)`
to locate this file even when the SDK has moved.

## Use the installed console command

```text
ContainerCapture version
ContainerCapture validate capture.json --api-version 1
ContainerCapture run capture.json --output job
ContainerCapture inspect job --samples
ContainerCapture sample job assembly:0
ContainerCapture cancel job
ContainerCapture resume capture.json --output job
```

`version` reports the supported API protocol. Other commands accept
`--api-version 1` and reject unsupported versions before capture. The
recipe, sample receipts, and batch manifests still use their v1 disk schemas.
`run` and `resume` emit line-delimited JSON progress records. Use `inspect`
for the stored checkpoint and `sample` to recheck a committed sample's
output hashes before opening its EXR or metadata.

By default the native reader accepts up to 128 MiB for `batch.json` and
64 KiB for `progress.json`. Append `--trusted-metadata` to a native capture
command to lift those budgets for trusted input. Use it again when resuming
or inspecting a large batch. See [JSON limits and batch sizing](bounded-json.md)
for nesting, entry counts and guidance on splitting large batches.

The command resolves `VulkanSceneRenderer` beside its executable. Pass
`--renderer FILE` or set `CONTAINER_CAPTURE_RENDERER` to select an explicit
runtime. Keep the shader and material directories beside the renderer.
Captures use the offscreen target by default. `--windowed` selects the
legacy hidden-window route for an existing windowed batch. Run and resume
must use the batch's recorded target and input fingerprints.

Each sample directory is [published exclusively](staged-publication.md).
An existing destination, including an empty directory, blocks publication.
After an interruption, resume verifies the published sample before it
advances the checkpoint.

## Call from an external C++ project

Use the install prefix on `CMAKE_PREFIX_PATH` with the included
out-of-tree example.

```powershell
$sdk = (Resolve-Path out/capture-sdk).Path
cmake -S "$sdk/share/ContainerCapture/examples/local-capture" `
    -B out/capture-consumer "-DCMAKE_PREFIX_PATH=$sdk"
cmake --build out/capture-consumer --config Release
```

Link `ContainerCapture::Client` from `find_package(ContainerCapture 1
CONFIG REQUIRED)` and include `Container/capture/LocalCapture.h`. The package
exports `ContainerCapture_RENDERER` as a relocatable path for a CMake consumer
that runs outside the install directory.

`runBatch` owns its resources for the duration of a blocking call. Progress
callbacks run on the calling thread after the checkpoint is written. Copy any
fields you need after the callback returns. Request a stop through a
`std::stop_source`, or call `cancelBatch` from another process. Cancellation
finishes the active sample and returns 130. The next `resume` verifies
committed outputs before continuing. A cancellation accepted while recovering
an interrupted batch takes effect after verification, before the next render.
Errors throw `CaptureError` with a category and diagnostic text. Renderer logs
are stored beside the batch.

## Call from Python

The installed example loads its adjacent SDK module and works from a
separate working directory.

```text
python /prefix/share/ContainerCapture/examples/local-capture/capture_example.py validate capture.json
python /prefix/share/ContainerCapture/examples/local-capture/capture_example.py run capture.json --output job
python /prefix/share/ContainerCapture/examples/local-capture/capture_example.py sample job assembly:0
```

For application code, add the installed Python directory to the import path
and use `from container_capture import Client`. `Client` negotiates the API
version when it opens the console command. Supply an explicit executable or
set `CONTAINER_CAPTURE_CLI` for a custom install layout. `run` returns 0 or
130 and offers an `on_progress` callback. Use `inspect`, `sample`, and
`cancel` against the same batch directory. Failures raise `CaptureError`,
whose `code` matches the native console error category.
