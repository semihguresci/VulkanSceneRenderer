# VulkanSceneRenderer CPU SDK

The 1.0.0 SDK provides four static C++23 libraries through an installed CMake
package. They run without a renderer, Vulkan SDK, window system, shaders or
sample downloads. Use the separate
[ContainerCapture::Client package](https://github.com/semihguresci/VulkanSceneRenderer/blob/main/docs/local-capture-api.md)
for rendered captures and its documented runtime.

## Install and run the external example

Build the SDK from the repository root with the CPU profile. Set `VCPKG_ROOT`
to a bootstrapped vcpkg checkout. Use CMake 3.27 or newer, Ninja and a C++23
compiler. On Windows, run from a Visual Studio developer shell.

```sh
cmake --preset cpu-release -DENABLE_TESTS=OFF
cmake --build out/build/cpu-release --parallel 4
cmake --install out/build/cpu-release --prefix "$HOME/vsr-sdk" --component CpuSdk
```

The example uses all four components. Replace `$HOME/vsr-deps` with the
prefix containing the GLM and nlohmann_json CMake packages listed below.
Run these commands from an empty directory outside the checkout.

```sh
cmake -S "$HOME/vsr-sdk/share/VulkanSceneRenderer/examples/cpu-sdk" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_PREFIX_PATH=$HOME/vsr-sdk;$HOME/vsr-deps"
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

The test writes a camera-height edit to `raised-camera.gltf` and saves the
selection in `inspection.vsrproject`. It validates the saved files with
`ValidateReviewProjectFile`, reopens both artifacts, checks that a rejected
edit leaves the project intact and simulates one metre of travel in four
ticks. Its files stay in `build/cpu-sdk-data`. The [standalone validator](review-project-format.md#read-only-validator)
is available separately through the `ProjectTools` install component.

To relocate the SDK, move the whole prefix, update both SDK paths in the
configure command and use a fresh consumer build directory. The consumer
requires no producer checkout or build tree. Source-tree integration via
`add_subdirectory` is unsupported.

## Select components

For an existing CMake target named `app`, list the components you use and
link their imported targets. Each header path in the table starts at
`Container/`, for example `#include <Container/robotics/SimClock.h>`.

```cmake
find_package(VulkanSceneRenderer 1.0 CONFIG REQUIRED COMPONENTS Foundation ReviewProject Clock Drive)
target_link_libraries(app PRIVATE
    VulkanSceneRenderer::Foundation VulkanSceneRenderer::ReviewProject
    VulkanSceneRenderer::Clock VulkanSceneRenderer::Drive)
```

| Component | Public headers under `Container/` | Additional requirements |
| --- | --- | --- |
| `Foundation` | `ContainerCore.h`, `utility/ContentFingerprint.h`, `utility/ModelImportCancellation.h` | None |
| `ReviewProject` | `utility/ReviewProject.h`, `utility/ReviewObjectSession.h`, `utility/ReviewHandoff.h`, `utility/BimConstructionSchedule.h`, `utility/BimTakeoff.h`, `utility/BimCoordination.h`, `utility/BimCoordinationReport.h`, `utility/InspectionCharacteristics.h` | Foundation and nlohmann_json 3.12.0 |
| `Clock` | `robotics/SimClock.h` | None |
| `Drive` | `robotics/DifferentialDrive.h` | GLM 1.0.3 with `glm::glm-header-only` |

Omitting `COMPONENTS` selects Foundation alone. ReviewProject brings in
Foundation automatically. CMake looks up the exact dependency versions
only for components that need them. Missing required components fail
configuration. For components requested with `OPTIONAL_COMPONENTS`, check
`VulkanSceneRenderer_<component>_FOUND` before linking.

## Ownership and errors

Calls and callbacks run synchronously on the calling thread without UI
thread affinity. The SDK borrows inputs, callbacks and output pointers for
the call. Serialize shared mutations and writes to the same destination.
Results own their data except for label views into static text. Pointers and
views into project strings and vectors follow standard C++ invalidation
rules. Normal object destruction suffices. There is no SDK shutdown.

### Foundation

`container::ContainerCore::version()` returns the header version.
The `container::util` fingerprint functions return a lowercase SHA-256
digest and byte count. The `FingerprintFileWhileReading` callback borrows a
binary stream and must read it to EOF. An unreadable file or incomplete read
can throw `std::invalid_argument`. Callback exceptions propagate.

Fingerprinting, `InspectReviewProjectSource` and `ComputeBimTakeoff` accept
a `std::stop_token`.
Requesting a stop is cooperative. A check that observes the request throws
`container::util::ModelImportCancelled`. A stream read can instead set
`badbit` and surface as a read error. A stop request cannot interrupt blocked
I/O or callback code. Wait for the call to return or unwind before releasing
inputs. Other operations have no cancellation protocol.

### ReviewProject

`LoadReviewProject` resolves source paths. On save, relative
source paths use the project directory and relative dependencies use their
source directory. Optional fingerprint outputs describe the bytes actually
read or saved. Use `FingerprintReviewProject` for in-memory change detection.
`InspectReviewProjectSource` reports `Identical`, `Missing`, `Changed` or
`Unreadable` without modifying the project. Invalid project data can throw
`std::invalid_argument`. Malformed schedule CSV throws `std::runtime_error`.
Handle filesystem and I/O exceptions separately from inspection results.
For an `Indeterminate` inspection, check the returned reason before exporting
measurements or inspection results to CSV.

For [portable review folders](collect-project.md), call
`PreviewReviewHandoff(path, includeMedia, stop, expected)`. The optional
`expected` fingerprint guards the saved project revision. Inspect the
returned files and diagnostics. Pass the unchanged plan to
`CollectReviewHandoff(plan, newFolder, stop, progress)` when `ready` is true.
The callback runs on the calling thread during copy. The function returns
the new project path after verification and publication. Use
`VerifyReviewHandoff(folder)` to check a relocated copy. Check both `valid`
and `complete` before relying on every recorded asset being present.

`ReviewObjectSession` owns the authored objects on one calling thread. Use
`restore(project.sceneObjects)` on open, `select(id)` to target a node and
`apply(command)` with the revision observed when preparing the edit. Revisions
are local to the running process. Check the returned outcome, selection and
revision. Copy `document()` into the project before saving, then call
`markSaved()` only after a successful write. The
[history contract](editor-history.md#authored-objects) describes recording
preservation, stale targets and undo. The installed example exercises this
API without a graphics device or editor.

For [IFC quantity takeoff](https://github.com/semihguresci/VulkanSceneRenderer/blob/main/docs/ifc-quantity-takeoff.md),
include `<Container/utility/BimTakeoff.h>`. The caller supplies
`BimTakeoffSource` records with source keys, fingerprints and parsed product
quantities. STEP parsing lives in the desktop geometry library.
Call `ComputeBimTakeoff` with the
definition, sources and optional prior record. Check `coverage.included`
before using `total`. Store the returned `record` in `ReviewProject::takeoff`.
Use `BimTakeoffStale` with freshly verified input revisions before reusing a
result. `ExportBimTakeoffCsv` and `ExportBimTakeoffJson` return strings.
`SaveBimTakeoff` writes a new file and refuses to replace an existing one.

For named clash and clearance checks, include `<Container/utility/BimCoordination.h>`.
Use `CreateBimCoordinationCheck` on `ReviewProject::coordinationChecks`. Each
run needs the available source keys, content fingerprints and placement
revision digests. Call `ResolveBimCoordinationGroups` with one record per
product, including products outside the requested categories. The SDK
matches occurrences and compares findings. The caller supplies detector
results, including skipped products, failed pairs and interruption flags.
Use metres for clearance and tolerance, cubic metres for overlap volume
and renderer coordinates for the witness points.

Call `RecordBimCoordinationRun` for each attempt, including incomplete ones.
Check `BimCoordinationRunComplete` before relying on coverage. Use
`ReviewBimCoordinationFinding` to append a disposition and note against
current evidence. Save the project to preserve this history. A project with
named checks uses version 16. Include `<Container/utility/BimCoordinationReport.h>`
to export the recorded comparison with `ExportBimCoordinationJson` or write
a new JSON file with `SaveBimCoordinationReport`. Exporting a saved check
does not rerun detection or verify the current scene.

### Clock

A caller-owned `container::robotics::SimClock` executes fixed ticks.
`advance` retains excess ticks beyond its batch limit. `step` runs one tick
even while paused. Both callbacks receive a tick index and step duration in
seconds. If `execute` throws, the tick remains uncommitted. If `afterTick`
throws, the tick stays committed. Exceptions propagate. Pass zero elapsed
time to `advance` to drain pending ticks after resuming. Invalid arguments,
tick overflow and recursive advance, step or reset throw
`std::invalid_argument`, `std::overflow_error` and `std::logic_error`,
respectively.

### Drive

`differentialWheelRates` converts local linear and angular speeds
in m/s and rad/s into wheel rates in rad/s, scaling both together at the
limit. `differentialYawRate` returns rad/s. Pass wheel **travel in metres**
to `integrateWheelTravel` to obtain a new pose. Inputs must be finite.
Wheel radius, track width and maximum wheel speed must be positive.
Invalid inputs or non-finite results throw `std::invalid_argument`.

## Compatibility

The CMake package follows `container::kLibraryVersion` and uses
`SameMajorVersion`. A request for 1.0 accepts a 1.x release at least that
new. Use `1.0.0 EXACT` to pin this release. Only the listed headers and
targets form the public SDK. Version 1.0.0 has no deprecated interfaces.
Check the installed headers and release notes for deprecations before
upgrading. There is no fixed removal schedule.

Use matching headers and archives. Rebuild consumers when upgrading.
Version checks do not establish C++ binary compatibility. Match the compiler
toolset, architecture, standard library, runtime and build configuration.
The Windows x64 Release producer and external consumer were tested with
MSVC 19.51, the DLL runtime (`/MD`), CMake 4.2 and Ninja. The Linux workflow
uses Ubuntu 24.04 with the distribution C++ compiler, CMake and Ninja. Its
consumer job receives only the installed files and header dependencies.
