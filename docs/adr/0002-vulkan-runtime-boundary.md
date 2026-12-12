# ADR 0002 — Vulkan host and desktop responsibilities

Status — accepted for context creation and capture. Scene hosting remains in
progress under [#987](https://github.com/semihguresci/VulkanSceneRenderer/issues/987).

## Decision

Use one runtime-owned Vulkan device per context. The first host builds from
source and uses the same instance, queue selection, synchronization, image
ownership, command buffers and screenshot copy code as the desktop application.
Importing foreign devices and installing the scene runtime are outside this
first interface.

* The Vulkan layer takes device features, layer names, extension names and a
  scene display capability request through `VulkanContextOptions`. Names must
  remain valid through initialization. A sensor can omit display capabilities.
  An offscreen scene capture can request them without enabling presentation.
* Presentation provides instance extensions and a borrowed `PresentationWindow`.
  The desktop window creates a surface and transfers ownership to the context.
  It reports framebuffer pixels, close requests and event waits. An empty
  extension list and a null window select offscreen mode. No surface or
  swapchain is created on that path.
* Desktop code interprets application flags, selects layers, owns GLFW input
  and ImGui panels and routes document and session commands. The longer-term
  scene interface will accept scene snapshots, camera state and render
  settings. Document mutation belongs to #988. The current `RendererFrontend`
  still includes desktop dependencies and is outside the standalone target.

## Lifetime and failure

Initialize, render, resize and shut down on the host's window thread, or one
dedicated thread for an offscreen context. Serialize access to each queue.
Keep the window alive until the surface and swapchain are gone. Use the
context's handles as borrows and keep the context alive through all GPU work.
Construction throws on invalid inputs or Vulkan failures. Locally owned
objects unwind on failure, including when surface creation fails.

Publish completed work only after its fence signals. Stop submitting and
drain affected frames before replacing targets. A minimized window waits for
events until a nonzero framebuffer or a close request. Offscreen resize uses
fresh targets after the previous submission completes. Stop producers and
drain work before destroying command buffers, synchronization, views and
images. Then release the device, surface, debug messenger and instance before
the native window. A failing host must also drain previously submitted work.

The host exercises device initialization, offscreen commands, capture and
teardown. This does not qualify WSI clipping (#167), scene submission, editing,
or an installed renderer SDK (#986).

## Build and verify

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

The [host](../../tests/platform/vulkan_context_lifecycle.cpp) links only
`VulkanSceneRenderer_vulkan_context`. The [dependency check](../../tests/platform/check_vulkan_context_boundary.py)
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

The [runner](../../tests/validation/vulkan_context_runtime_regression.py)
removes display variables and requests synchronization validation. It reports
the device, driver and log path. The example verifies every pixel of three
cleared frames across two sizes per cycle, checks rejected and interrupted
resize operations and releases the context twice. It fails on validation
errors or unexpected presentation objects. Without the opt-in the GPU test
reports a skip.
