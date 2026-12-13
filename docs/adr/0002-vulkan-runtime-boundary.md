# ADR 0002 — Vulkan host and desktop responsibilities

Status — accepted for the Vulkan context, presentation adapter and first
offscreen scene host under [#987](https://github.com/semihguresci/VulkanSceneRenderer/issues/987).

## Decision

Use one runtime-owned Vulkan device per context. The desktop editor and the
installed scene library link the same `VulkanSceneRenderer_runtime` archive.
Both use scene-provider snapshots, the raster draw planner, the frame graph
and recorder, synchronization2 submission and screenshot readback. The
supported external interface is `VulkanSceneRenderer::Runtime`. The host
supplies meshes and a camera transform. The runtime creates its own instance,
device and queue. Importing an existing device is outside this API.

| Responsibility | Owner |
| --- | --- |
| Device, queues, command buffers and target lifetimes | `VulkanSceneRenderer_vulkan_context` and its device library |
| Scene extraction, GPU resources, techniques, frame execution and capture | `VulkanSceneRenderer_runtime` |
| Window events, surface creation and frame acquisition/presentation | `VulkanSceneRenderer_window` and `VulkanSceneRenderer_presentation` |
| Application configuration, input routing, ImGui, picking and document commands | `VulkanSceneRenderer_Core`, `VulkanSceneRenderer_renderer` and `VulkanSceneRenderer_ui` |
| Synchronous, offscreen indexed-mesh capture | `VulkanSceneRenderer_scene_runtime`, exported as `VulkanSceneRenderer::Runtime` |

* The Vulkan layer takes device features, layer names, extension names and a
  scene display capability request through `VulkanContextOptions`. Names must
  remain valid through initialization. A sensor can omit display capabilities.
  An offscreen scene capture can request them without enabling presentation.
* Presentation provides instance extensions and a borrowed `PresentationWindow`.
  The desktop window creates a surface and transfers ownership to the context.
  It reports framebuffer pixels, close requests and event waits. An empty
  extension list and a null window select offscreen mode. No surface or
  swapchain is created on that path. For a window, `FramePresentation` pairs
  the frame slot's acquire semaphore with the acquired image's completion
  semaphore and checks the swapchain generation before presentation.
* The desktop frontend adapts application settings, editor state and input
  into frame data. Render passes borrow the optional `RenderOverlay` interface
  for display choices and drawing on the recording thread. The desktop owns
  the implementation for the graph's lifetime. Project edits and history
  stay in the document services.

## Installed scene interface

Include `<Container/renderer/runtime/SceneRuntime.h>` and use
`container::renderer::SceneRuntime`. The external pass renders opaque,
double-sided, indexed triangles with reverse-Z depth and the editor's
`geometry_debug` shaders. Each object gets a color based on its draw index.
Treat colors as visual diagnostics. Draw order can change them, and they
provide no persistent source identity. The desktop retains its material,
BIM, lighting, path tracing, ray tracing and editor workflows. The installed
API exposes only the geometry pass.

1. Construct the runtime with the shader directory, nonzero pixel width and
   height, and an optional validation flag. Keep the two matching SPIR-V files
   available while the runtime lives. Resize can reload them. `device()`
   reports the adapter name, raw Vulkan driver version, validation state and
   whether a surface, presentation queue or swapchain exists.
2. Call `submit(meshes)` with a nonempty span of `RuntimeMesh` values. Each
   provides finite XYZ positions, complete triangles of zero-based 32-bit
   indices local to that mesh, and a finite column-major `worldFromLocal` matrix.
   The runtime copies the data before returning. The combined vertices and
   indices must fit the 32-bit draw range and the object table must fit the
   device storage-buffer range. The runtime checks each geometry buffer and
   RGBA readback against the selected device's maximum buffer size. Each
   accepted submission replaces the scene.
3. Call `render(viewProjection)` with a finite, column-major matrix. The
   default identity accepts clip-space geometry. Use a right-handed world
   with +Y up, camera forward along −Z, and reverse-Z depth from 1 at the
   near plane to 0 at the far plane. The renderer handles viewport orientation.
   The returned `RuntimeFrame` owns its tightly packed RGBA8 pixels in
   top-to-bottom rows, extent, frame number, scene revision and target generation.
   Pixel storage remains valid after another render, resize or teardown.
4. Call `resize(width, height)` between frames. The runtime prepares fresh
   color, depth, readback and pipeline resources before replacing the old
   target. Repeating the current size leaves the generation unchanged.
   Resizing preserves the scene. The host chooses the projection for the
   new aspect ratio.

## Lifetime and failure

Construct, use and destroy each `SceneRuntime` on one owning thread. Methods
reject access from another thread with `std::logic_error`. Serialize calls,
including destruction. The runtime uses a single frame slot and waits for
its fence before returning pixels. The caller needs no graphics handles,
event loop or additional wait before teardown.

Catch `std::exception` at the host boundary and report `what()`. Construction
unwinds owned resources on failure. Rendering before submitting a scene
raises a logic error. A rejected scene or failed target preparation preserves
the last published state. If a fence reset, queue submission or wait fails,
destroy and recreate the runtime. Teardown drains device work without waiting
on a fence that a rejected submission could leave unsignaled.

For the lower-level desktop path, run on the window thread and serialize
access to each queue. Keep the window alive until the surface and swapchain
are gone. Borrow handles from the context and keep it alive through all GPU work.
Construction throws on invalid inputs or Vulkan failures. Locally owned
objects unwind on failure, including when surface creation fails.

Record commands after retiring the previous use of the frame slot and target
image. Clear references to a retired fence before resetting it. Advance
upload and temporal state only after a successful submit. For asynchronous
GI, `FrameSubmission` carries optional timeline waits and signals alongside
the presentation semaphores. Publish readbacks after completion. Stop submitting
and drain affected frames before replacing targets. A minimized window waits for
events until a nonzero framebuffer or a close request. Offscreen resize uses
fresh targets after the previous submission completes. Stop producers and
drain work before destroying command buffers, synchronization, views and
images. Then release the device, surface, debug messenger and instance before
the native window. A failing host must also drain previously submitted work.

## Build and install the scene SDK

Use an x64 Visual Studio developer shell with a C++23 compiler, Ninja,
CMake 3.27+, Python 3.10+, a Vulkan 1.4 SDK, `slangc` and a bootstrapped
`VCPKG_ROOT`. Run from the repository root. The `runtime-release` preset
sets `CONTAINER_RUNTIME_ONLY=ON` before vcpkg runs, selecting the
`renderer` and `vulkan-context` features without GLFW or ImGui.

```powershell
cmake --preset runtime-release
$build = 'out/build/runtime-release'
cmake --build $build --target scene_runtime_host --parallel 4
ctest --test-dir $build -C Release -R '^(scene_runtime_boundaries|installed_scene_runtime)$' --no-tests=error --output-on-failure
$sdk = Join-Path $PWD 'out/install/runtime-release'
cmake --install $build --config Release --component RuntimeSdk --prefix $sdk
```

The package includes the shared library, C++ header, CMake targets,
`geometry_debug.vert.spv`, `geometry_debug.frag.spv` and example sources.
Keep the installation together when relocating it. Use a compatible compiler,
standard library, iterator debug level, architecture and runtime library on both sides of the
shared-library boundary. The interface passes C++ objects and exceptions
across that boundary. The example uses x64 MSVC Release with the DLL runtime.
Rebuild both sides when changing ABI.

## Run the installed example

For an existing CMake target `app`, select the `Runtime` component explicitly.
Pass `VulkanSceneRenderer_RUNTIME_SHADER_DIR` to the host or copy that
directory beside its executable, as the example does.

```cmake
find_package(VulkanSceneRenderer 1.0 CONFIG REQUIRED COMPONENTS Runtime)
target_link_libraries(app PRIVATE VulkanSceneRenderer::Runtime)
```

The consumer needs the installed SDK and a matching C++23 toolchain.
Execution requires a Vulkan 1.4 loader and compatible driver and GPU. Use a
fresh consumer build directory and set `$sdk` to the installed prefix.

```powershell
$hostBuild = Join-Path $env:TEMP 'vsr-scene-host'
cmake -S "$sdk/share/VulkanSceneRenderer/examples/scene-runtime" -B $hostBuild -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$sdk"
cmake --build $hostBuild
$env:PATH = "$sdk/bin;$env:PATH"
& "$hostBuild/scene_runtime_host.exe" "$hostBuild/spv_shaders" "$hostBuild/captures"
```

The example runs two complete device lifetimes. In each numbered output
directory compare `first.ppm` with `retained.ppm` after invalid updates,
`moved.ppm` after moving the foreground triangle, and `resized.ppm` after
changing the camera and target extent. The nearer triangle should occlude
the back panel. The program prints device details, frame counters and
`surface=none swapchain=none presentQueue=none`. Add `--validation` as the
last argument when the Khronos validation layer is available. This also
exercises a late resize failure by withholding a private copy of the fragment
shader in the output directory. The installed files stay untouched.

## Verify the runtime boundary

`scene_runtime_boundaries` walks the generated CMake File API graph, resolved
link libraries and transitive headers in both runtime-only and desktop builds.
It checks where production passes and desktop adapters compile. Negative
controls inject a window dependency, forbidden libraries, misplaced sources
and a desktop type. `installed_scene_runtime` relocates the installation and
builds the example against that prefix. Both checks can run without a GPU.

To compare the in-tree and installed hosts on a device with Khronos
validation available, use the runtime build directory above. CTest runs the
installation fixture automatically.

```powershell
$env:CONTAINER_RUN_GPU_SCENE_RUNTIME = '1'
ctest --test-dir $build -C Release -R '^scene_runtime_gpu$' --no-tests=error --output-on-failure -V
```

The runner clears display variables and requests synchronization validation.
It checks coverage and depth order in 16 captures across four device lifetimes,
including recovery after a failed resize. Both hosts must report the same
device and driver and produce identical image hashes. The runner prints
the paths to the host logs and `report.json`. Without the opt-in, CTest
reports a skip. The driver-dependent window clipping case in
[#167](https://github.com/semihguresci/VulkanSceneRenderer/issues/167)
requires a separate presentation run.

## Context-only profile

Use a Visual Studio developer shell with a C++23 compiler, Ninja, CMake 3.27+,
Python 3.10+, a Vulkan 1.4 SDK and a bootstrapped `VCPKG_ROOT`. The
`vulkan-context-release` preset selects `CONTAINER_VULKAN_CONTEXT_ONLY=ON`.
The manifest installs GLM, nlohmann/json, VMA, fmt and spdlog. The standalone
configuration uses the fallback implementations for optional desktop SDKs.
Use separate build directories for the desktop, context and CPU profiles.

```powershell
cmake --preset vulkan-context-release
$build = 'out/build/vulkan-context-release'
cmake --build $build --parallel 4
ctest --test-dir $build -R '^vulkan_context_boundaries$' --no-tests=error --output-on-failure
```

The host in `tests/platform/vulkan_context_lifecycle.cpp` links only
`VulkanSceneRenderer_vulkan_context`. The `vulkan_context_boundaries` check
walks CMake's generated target graph, resolved link libraries and public
headers. It also checks that the desktop renderer uses this context in a
desktop build. Negative controls inject an indirect window dependency and
two direct desktop link flags. Set `ENABLE_TESTS=OFF` for libraries alone.

To run the host, use a Vulkan 1.4 device supporting the renderer's features
and make the Khronos validation layer available to the loader. Set
`VK_LAYER_PATH` to the layer manifest directory for a portable SDK.

```powershell
$env:CONTAINER_RUN_GPU_VULKAN_CONTEXT = '1'
ctest --test-dir $build -R '^vulkan_context_lifecycle$' --output-on-failure -V
```

The runner in `tests/validation/vulkan_context_runtime_regression.py`
removes display variables and requests synchronization validation. It reports
the device, driver and log path. The example verifies every pixel of three
cleared frames across two sizes per cycle, checks rejected and interrupted
resize operations and releases the context twice. It fails on validation
errors or unexpected presentation objects. Without the opt-in the GPU test
reports a skip.
