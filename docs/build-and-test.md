# Build and Test

Temporal anti-aliasing is opt-in with `--taa --msaa 1` for both raster techniques.
Build `temporal_convention_tests` and `temporal_capture_tests`; run CTest with
`-R "^temporal_"`. The metric CPU test requires Python Pillow and NumPy and gives
an explicit skip if they are unavailable. GPU tests stay opt-in:

```powershell
$env:CONTAINER_RUN_TAA_REGRESSION = '1'
python tests/validation/temporal_regression.py --exe out/build/visual-studio/Release/VulkanSceneRenderer.exe --suite all
```

The script enables synchronization validation and writes selected PNGs,
effective settings/timing/allocation sidecars and result JSON under
`out/taa-regression`. Use `--suite quality`, `stress`, or `performance` to narrow
the run, and `--analyze` to recompute metrics from existing captures.
Run `--suite mutations --slangc C:/Tools/slang/bin/slangc.exe` after
the quality suite to verify detection of deliberately inverted velocity, stale
history addressing and skipped invalidation. This temporarily replaces runtime
SPIR-V, restores it in `finally`, and must run without concurrent builds/captures.
See
[temporal contracts and capture controls](temporal-rendering.md) and
[measured validation](taa-validation.md).

## Public library version

`<Container/ContainerCore.h>` defines `container::kLibraryVersion` as the
authoritative product version. `ContainerCore::version()` returns that value
at compile time or runtime. The Vulkan application and engine defaults use
the same major, minor and patch numbers.

The local capture protocol uses its own `protocolVersion` (v1). Each
`.vsrproject` file carries a schema version for persistence compatibility.
The Git revision in build metadata identifies the source checkout used for
a particular binary. These identifiers evolve independently.

The standalone C++23 consumer checks both forms of access. Build the
`container_version_consumer` target and run `ctest -R '^container_version_consumer$'`,
or run it directly from the source root with only a C++ compiler installed.

```sh
c++ -std=c++23 -I include tests/core/version_consumer.cpp -o version_consumer
./version_consumer
```

## CPU components

The `cpu-release` preset builds project persistence, a dataset CLI and
selected robotics libraries on a host without a Vulkan SDK, Slang, GLFW,
ImGui or a display. Use a fresh build directory. Set `VCPKG_ROOT` to a
bootstrapped vcpkg checkout and use a C++23 compiler, Ninja, CMake 3.27+
and Python 3.10+. On Windows use the Visual Studio developer shell.

```sh
cmake --preset cpu-release
cmake --build out/build/cpu-release --parallel 4
ctest --test-dir out/build/cpu-release --output-on-failure --no-tests=error
```

The preset sets `CONTAINER_CPU_ONLY=ON` before vcpkg runs. Its manifest
selects GLM 1.0.3 and nlohmann/json 3.12.0. Tests add GoogleTest 1.18.0
and use system threads. Add `-DENABLE_TESTS=OFF` at configure time to omit
GoogleTest and the Python and CMake File API checks. No shaders, renderer
assets, sample models or desktop runtime libraries are staged.

| Targets | Supported operations |
| --- | --- |
| `VulkanSceneRenderer_fingerprint` | Content fingerprints, derived asset and pipeline cache records |
| `VulkanSceneRenderer_review_project` | Review files and recovery, construction schedules, inspection characteristics |
| `VulkanSceneRenderer_robotics_clock`, `VulkanSceneRenderer_robotics_drive` | Fixed ticks, kinematics and actuation |
| `VulkanSceneRenderer_robotics_scene`, `VulkanSceneRenderer_robotics_collision_geometry`, `VulkanSceneRenderer_robotics_usd` | Semantic entities and manifests from in-memory models, collision recipes, walkability and USD export |
| `VulkanSceneRenderer_robotics_sensors`, `VulkanSceneRenderer_robotics_dataset`, `VulkanSceneRenderer_robotics_twin` | Sensor calculations, dataset I/O, telemetry ingestion and replay |
| `BimRoboticsDataset` | Dataset command-line operations |
| [`ReviewProjectValidator`](review-project-format.md#read-only-validator) | Native project validation, local file inspection and [handoff collection and verification](collect-project.md) |

The test build compiles public headers separately, links a consumer that
round-trips an in-memory scene and checks the transitive CMake target graph.
Negative controls inject a renderer dependency and a Vulkan link into a
copy of that graph. The original source and build files stay unchanged.

The [CPU SDK](cpu-sdk.md) exports a selected subset for external projects.
The `installed_cpu_sdk` test installs it into a temporary directory, moves it
and builds the example with the same compiler as the producer.

Use the desktop presets for native IFC/IFCX and glTF import, asset
preprocessing, rendered sensors, the editor, OpenVDB and SQLite twin
history. The CPU profile excludes Jolt and URDF. In a separate desktop
build, `ENABLE_PHYSICS` and `ENABLE_ROBOTICS_URDF` independently select
Jolt simulation and TinyXML2-based URDF support. Enabling both adds
URDF physics bindings. The importer fixtures remain in the desktop suite.

## Offscreen scene runtime

Use `runtime-release` to build the shared C++23 scene library and its external
host. The host submits opaque indexed meshes and a view-projection matrix,
then reads back a depth-tested image with a diagnostic color per object.
The [runtime contract and installation guide](adr/0002-vulkan-runtime-boundary.md)
covers the public API, supported inputs, threading, failure recovery and how
to build a consumer from the installed example.

From the repository root in an x64 Visual Studio developer shell, use
CMake 3.27+, Ninja, Python 3.10+, a Vulkan 1.4 SDK, `slangc` and a bootstrapped
`VCPKG_ROOT`. Use a separate build directory for each profile. The preset
sets `CONTAINER_RUNTIME_ONLY=ON` before vcpkg runs and selects the
`vulkan-context` and `renderer` features. It omits GLFW, ImGui and the editor.

```powershell
cmake --preset runtime-release
$build = 'out/build/runtime-release'
cmake --build $build --target scene_runtime_host --parallel 4
ctest --test-dir $build -C Release -R '^(scene_runtime_boundaries|installed_scene_runtime)$' --no-tests=error --output-on-failure
cmake --install $build --config Release --component RuntimeSdk --prefix "$PWD/out/install/runtime-release"
```

These two checks run without a GPU. The
[boundary checker](../tests/platform/check_scene_runtime_boundary.py)
inspects the generated target graph, compiled source ownership, resolved
link dependencies and public includes. The installation check relocates
the package and builds the example from the new prefix.

On a compatible Vulkan device, make the Khronos validation layer available
and run the GPU regression. CTest also runs the installation fixture so
the test can compare captures from the in-tree and relocated hosts.

```powershell
$env:CONTAINER_RUN_GPU_SCENE_RUNTIME = '1'
ctest --test-dir $build -C Release -R '^scene_runtime_gpu$' --no-tests=error --output-on-failure -V
```

## Vulkan context without desktop dependencies

The [Vulkan host example](../tests/platform/vulkan_context_lifecycle.cpp)
submits offscreen frames with the desktop renderer's context and command
buffers. See [ADR 0002](adr/0002-vulkan-runtime-boundary.md#context-only-profile) for the build,
GPU checks, supported scope and lifetime rules. This profile requires Vulkan
1.4 and omits the editor, shader compiler and model importers.

## Requirements

The following requirements apply to the desktop build.

- CMake 3.23 or newer.
- Ninja on `PATH`, or an explicit `CMAKE_MAKE_PROGRAM`.
- A C++23 compiler.
- Vulkan 1.4 SDK, including `glslangValidator`, `slangc`, and validation layers.
- vcpkg with manifest dependencies from `vcpkg.json`.

Optional [OpenVDB import, volume rendering and voxel/SDF tools](openvdb.md)
are enabled with `-DENABLE_OPENVDB=ON`. CMake automatically selects the vcpkg
`openvdb` feature. Run the `openvdb_*` CPU and configuration tests after building
their targets.

Set `VCPKG_ROOT` before configuring. Keep machine-local overrides in an
untracked `CMakeUserPresets.json`.

Use the latest stable dependency releases, with pinned versions, hashes and
notices updated together after the relevant build and runtime checks pass.
An installed SDK or a reused cache can still select an older tool; this policy
does not mean every dependency in the current build has already been updated.
The scoped vcpkg overlays pin the [selected library releases](library-versions.md)
without changing the registry baseline for unrelated ports. Run
`cmake -P cmake/CheckSelectedDependencies.cmake` to check the selected
runtime ports offline. See the [catalog update procedure](selected-dependencies.md)
for the hash policies and scope.

GLM remains header-only with the project's existing matrix, radians and
depth definitions. CMake verifies the selected
headers and stages their notices from their actual package prefixes. For a
standalone upstream install, also copy its unmodified `copying.txt` to
`<prefix>/share/glm/copyright` or `LICENSE.txt` to
`<prefix>/share/vulkan-memory-allocator/copyright`, respectively.
Select a separately installed Slang compiler explicitly when configuring:

```powershell
cmake --preset windows-release "-DSLANGC_EXECUTABLE=C:/Tools/slang/bin/slangc.exe"
```

CMake logs the selected compiler and retains explicit or cached selections.
Without a selection, it searches `VULKAN_SDK` first, then normal program paths
including `PATH`. Choose a different compiler with `-DSLANGC_EXECUTABLE=...`,
or clear that cache entry with `-U SLANGC_EXECUTABLE` to repeat discovery.

For a portable Windows x64 package, optionally select LunarG's signed Vulkan
Runtime 1.4.363.0 component (also used by SDK 1.4.363.1):

```powershell
cmake --preset windows-release "-DCONTAINER_VULKAN_LOADER_ROOT=C:/Tools/VulkanRT-1.4.363.0/x64-portable"
```

That directory must contain the official `vulkan-1.dll` and
`VulkanRT-License.txt`. CMake checks both exact hashes and stages the loader and
notice beside each runtime; packaging checks them again and records the version
and hash. Nothing is downloaded or installed by this option. Without it, ordinary
development builds retain their existing OS or dependency-provided loader.

The optional portable SDK core selection is independent of that runtime loader:

```powershell
cmake --preset windows-release "-DCONTAINER_VULKAN_SDK_CORE_ROOT=C:/Tools/VulkanSDK-1.4.363.1-core"
```

This Windows x64 subset contains the official SDK's `Include/vulkan`,
`Include/vk_video` and `Lib/vulkan-1.lib`, plus the pinned header and loader
notices under `licenses/Vulkan-Headers-LICENSE.md` and
`licenses/Vulkan-Loader-LICENSE.txt`. CMake checks all 64 files, selects those
include/library paths and watches them for changes that require a new hash
check. Packaging retains both notices and records SDK 1.4.363.1/header 1.4.363.
The option does not install the SDK or change the physical device's API/features.

Slang 2026.21 emits storage-buffer nonuniform indexing in the shared bindless
material shaders as well as sampled-image nonuniform indexing. Device selection
checks both features before creating the device, and enables both explicitly.
Shader validation must therefore include a native run against the selected
device; standalone SPIR-V validation does not check enabled device features.

On Windows, use a Visual Studio Developer Command Prompt so MSVC, Windows SDK,
and Ninja are discoverable.

## Build

Windows release:

```powershell
cmake --preset windows-release
cmake --build out/build/windows-release --target VulkanSceneRenderer --config Release
```

Windows debug:

```powershell
cmake --preset windows-debug
cmake --build out/build/windows-debug --target VulkanSceneRenderer --config Debug
```

### Visual Studio

Open the repository folder in Visual Studio with the Desktop development with
C++ workload installed, and select `windows-debug` or `windows-release` from
the CMake configuration selector. Select `VulkanSceneRenderer.exe` as the
startup target. Remove an old `VulkanContainer.exe` startup entry from
`.vs/launch.vs.json` if an existing workspace still has that name.

To generate a native Visual Studio 2026 solution instead of using the Ninja
presets, use CMake 4.2 or newer in a Visual Studio Developer Command Prompt:

```powershell
cmake -S . -B out/build/visual-studio -G "Visual Studio 18 2026" -A x64 `
  "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build out/build/visual-studio --config Release --target VulkanSceneRenderer
```

The executable and runtime assets are staged in
`out/build/visual-studio/Release`. Debug uses its own `Debug` directory.
Multi-configuration builds stage assets on every build, including when only
shaders change. The TinyUSDZ MSVC compatibility header is guarded for C++ so
Visual Studio can also compile the dependency's C sources.

If CMake reuses a stale compiler path, refresh the configure cache:

```powershell
cmake --fresh --preset windows-release
```

Linux presets are also provided:

```sh
cmake --preset linux-release
cmake --build out/build/linux-release --target VulkanSceneRenderer
```

The build compiles Slang shaders and copies or generates runtime assets through
the `shaders`, `copy_materials`, `copy_hdr`, and `generate_models` targets.
`ENABLE_SAMPLE_MODEL_DOWNLOAD` controls the pinned glTF Sample Models archive
download used for gallery scenes such as Sponza. The default Cornell box scene
is included locally. `ENABLE_BIM_SAMPLE_MODEL_DOWNLOAD`
controls the buildingSMART IFC5-development and community sample fetches used by BIM importer tests
and manual IFC/IFCX validation. The BIM fetch checks the repository `main` ref
at build time and refreshes the local archive when that ref changes.
Community IFC samples come from
`buildingsmart-community/Community-Sample-Test-Files`; the previous
`buildingSMART/Sample-Test-Files` URL now redirects to certification datasets.
Archive extraction matches the resolved commit rather than a repository-name
prefix, so repository renames do not break the build.
`ENABLE_USD_SAMPLE_MODEL_DOWNLOAD` downloads the OpenUSD Kitchen Set and
PointInstancedMedCity archives into `models/OpenUSD-Sample-Assets` for USD
loader validation and follow-up work.
The glTF archive is large; if a slow connection still times out, increase
`GLTF_SAMPLE_MODELS_DOWNLOAD_TIMEOUT_SECONDS` while configuring. Stalled
transfers are controlled separately by
`GLTF_SAMPLE_MODELS_INACTIVITY_TIMEOUT_SECONDS`.

To download or refresh only the USD samples through CMake:

```powershell
cmake --build out/build/windows-release --target download_usd_models --config Release
```

Run the renderer with a BIM sidecar model:

```powershell
$bim = "models\buildingSMART-IFC5-development\examples\Hello Wall\hello-wall.ifcx"
.\out\build\windows-release\VulkanSceneRenderer.exe --bim-model $bim
```

Use `--bim-import-scale` when a BIM source needs a unit or scene scale override.
The same sidecar route accepts `.usd`, `.usda`, `.usdc`, and `.usdz` mesh files.
`ENABLE_TINYUSDZ_USD_LOADER` controls the TinyUSDZ-backed importer; when it is
disabled, the fallback loader only handles lightweight ASCII USD/USDA meshes and
stored text-root USDZ packages.

## Windows Release Package

Create the package on a Windows build machine with MSVC, CMake, Ninja,
vcpkg, and the Vulkan shader tools from the [requirements](#requirements)
above. First-time configuration may fetch dependencies and runtime assets.
Use a clean, committed checkout so the build manifest identifies the
packaged source. The offline installer also requires an Inno Setup
`ISCC.exe` distribution with its `license.txt` alongside the compiler.

```powershell
$env:VCPKG_ROOT = 'C:/Tools/vcpkg'
cmake --preset windows-release "-DVCPKG_TARGET_TRIPLET=x64-windows"
cmake --build out/build/windows-release --config Release --target VulkanSceneRenderer ContainerCapture BimRoboticsTwin

$package = @{
  Version = '0.1.0-preview.1'
  BuildDirectory = 'out/build/windows-release'
  RuntimeDirectory = 'out/build/windows-release'
  VcpkgInstalledDirectory = 'out/build/windows-release/vcpkg_installed'
  TinyUsdzSourceDirectory = 'out/build/windows-release/_deps/tinyusdz-src'
  OutputDirectory = 'out/packages/0.1.0-preview.1'
}
$iscc = 'C:/Program Files (x86)/Inno Setup 6/ISCC.exe'
.\cmake\package_windows.ps1 @package -InnoSetupCompiler $iscc
```

Run `.\cmake\package_windows.ps1 @package` for a ZIP-only build. Each version
uses a fresh staging directory, and distinct versions can share the package
output directory. For a native Visual Studio
solution, point `RuntimeDirectory` at the build's `Release` directory and
`BuildDirectory` at its CMake build root. Release links record the renderer
and capture CLI source revisions and executable SHA-256 hashes in
`release_identity/Release/renderer.json` and `release_identity/Release/capture-cli.json`.
The renderer receipt also records `catalogSha256`. This digest must match
both the [dependency inventory](selected-dependencies.md#what-the-hashes-cover)
and the checked-out catalog. The packager checks both receipts against the
clean checkout and the runtime executables, then checks the staged bytes
again. Rebuild both targets before
packaging a new commit. The capture diagnostic report includes the CLI's
compiled `captureApp.buildIdentity` and checks it against `build-info.json`.
Supply the actual vcpkg and TinyUSDZ
paths if the build uses shared dependencies. `TinyUsdzSourceDirectory` is
required when the CMake cache enables TinyUSDZ. Set
`OpenVdbInstalledDirectory` when an OpenVDB-enabled build uses a separate
dependency installation.

The script writes each ZIP beside its own `.zip.sha256` checksum and a staged
`build-info.json` with the source commit and hashes of the runtime payload.
For ordinary packages, `SHA256SUMS.txt` also records the most recently written
ZIP for compatibility with existing scripts.
With `-InnoSetupCompiler`, it additionally writes the per-user offline
installer, its `.sha256` checksum, and its `.exe.json` identity descriptor.
Both the installer and portable ZIP include `ContainerCapture.exe`, the
project-owned dataset example, and the annotation exporter. They also include
`BimRoboticsTwin.exe` and the [offline equipment replay example](../examples/equipment/README.md),
which uses PowerShell and the packaged executables. On the target, provision
the Vulkan 1.4 GPU driver and Microsoft C++ x64 redistributable before going offline.
Packages with `portable_vulkan_loader: false` also need an installed Vulkan
1.4 loader.
Python 3.10 or newer runs the exporter and test harness. The
[Windows package quick start](windows-package-quick-start.md) covers
prerequisites, installation, upgrades, uninstallation, and dataset capture.

### Package optional FFmpeg video support

Video support is opt-in. Set `CONTAINER_FFMPEG_ROOT` to the shared Windows
SDK and enable `ENABLE_VIDEO_DECODER`, `ENABLE_VIDEO_ENCODER`, or both. Rebuild the
Release executables. CMake records the selected DLL basenames and SHA-256
hashes in `third_party_licenses/ffmpeg-runtime.json` within the build tree.

For a media-enabled release, place `ffmpeg-redistribution.json`, the
provider notices, and corresponding-source archives in one directory and
pass it to `package_windows.ps1 -FfmpegRedistributionDirectory`. The
UTF-8 descriptor (up to 1 MiB) has schema `container.ffmpeg-redistribution`,
integer version `1`, and nonblank `provider` and `build` strings identifying
the distribution and exact build. Its `runtime`, `notices`, and
`sourceArchives` arrays each contain one or more objects with `file`
and a 64-digit hexadecimal `sha256`. Copy the configured index's entire
`runtime` array.
Optional `sourceUrl` is a credential-free absolute HTTP or HTTPS URL.
Use only the fields listed here.

Use nonempty regular notice and source files directly beside the
descriptor. Keep the bundle path free of junctions and symlinks. Each
Windows-safe basename must be unique regardless of case, start with an
ASCII letter or digit, and contain at most 128 ASCII letters, digits,
dots, underscores, plus signs, or hyphens. Replace the filenames in the
example with the publisher's files for your build.

```powershell
cmake --preset windows-release "-DVCPKG_TARGET_TRIPLET=x64-windows" `
  -DENABLE_VIDEO_DECODER=ON -DENABLE_VIDEO_ENCODER=ON "-DCONTAINER_FFMPEG_ROOT=C:/SDKs/ffmpeg-shared"
cmake --build $package.BuildDirectory --config Release --target VulkanSceneRenderer ContainerCapture BimRoboticsTwin

$bundle = (Resolve-Path 'C:/releases/ffmpeg-provider').Path
$index = Get-Content -Raw (Join-Path $package.BuildDirectory 'third_party_licenses/ffmpeg-runtime.json') | ConvertFrom-Json
$notices = @('FFmpeg-LICENSE.txt', 'provider-notices.txt')
$sources = @('ffmpeg-provider-corresponding-source.zip')
$hashFiles = {
  param([string[]]$names)
  foreach ($name in $names) {
    [ordered]@{
      file = $name
      sha256 = (Get-FileHash -LiteralPath (Join-Path $bundle $name) -Algorithm SHA256).Hash.ToLowerInvariant()
    }
  }
}
[ordered]@{
  schema = 'container.ffmpeg-redistribution'
  version = 1
  provider = '<distribution and release>'
  build = '<exact build and configuration>'
  runtime = $index.runtime
  notices = @(& $hashFiles $notices)
  sourceArchives = @(& $hashFiles $sources)
} | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $bundle 'ffmpeg-redistribution.json') -Encoding UTF8

$package.Version = '0.1.0-media-preview.1'
$package.OutputDirectory = 'out/packages/0.1.0-media-preview.1'
$package['FfmpegRedistributionDirectory'] = $bundle
.\cmake\package_windows.ps1 @package -InnoSetupCompiler $iscc
```

Packaging checks the descriptor against the CMake selection and verifies
the staged DLLs and evidence files by hash. Both ZIP and installer include
the descriptor, notices, and corresponding sources under
`THIRD_PARTY_LICENSES/ffmpeg/`. The packaging checks establish file
identity. The publisher reviews whether the supplied material corresponds
to the binaries and satisfies the distribution's terms. Omit the
redistribution parameter for a media-disabled build.
[FFmpeg package notices](third-party-notices.md#optional-ffmpeg-video)

### Package verification

Run the development-host check against a Release runtime with its staged
DLLs, shaders, and assets. This mode uses the checkout's dataset example
and exporter and labels the result `development-host`.

```powershell
python -B tests/validation/windows_dataset_package_smoke.py `
  --host-runtime out/build/windows-release `
  --output out/dataset-development-host
```

For release verification, use a clean Windows x64 GPU machine with the
runtime prerequisites and Python already installed. Transfer the package,
checksum, and repository checkout containing the smoke harness and its
helper modules before disconnecting. Run the harness from that checkout.
The archive mode verifies the payload hashes and runs from a separate
working directory after relocating the extracted runtime. It compares
capture source fingerprints and committed sample hashes, checks EXR and
annotation read-back, and starts the packaged editor with
`--review-dataset` and `--review-annotations` to reopen the sample
and its export. `results.json` records the device, review checks, and
diagnostic results for Windows DLL startup, a missing Vulkan ICD, and unwritable output.
To also test an installed ICD for an incompatible adapter, supply
`--unsupported-icd PATH`. To verify the outdated-loader diagnostic, supply a
Windows x64 Vulkan 1.3 loader with `--old-vulkan-loader PATH`. The harness
uses the supplied DLL only in a scratch copy of the renderer.

On Windows with Win32 long paths enabled, add `--deep-runtime-path` to the ZIP
check to run the packaged CLI and editor with shader file paths longer than
260 UTF-16 code units. The test starts both programs from a separate working
directory and exercises capture and dataset review. Keep the executable paths
within the Windows loader's launch limit.

```powershell
python -B tests/validation/windows_dataset_package_smoke.py `
  --archive out/packages/0.1.0-preview.1/VulkanSceneRenderer-0.1.0-preview.1-windows-x64.zip `
  --output out/dataset-offline-zip
```

#### Release installer lifecycle

On the clean offline Windows GPU machine, run the lifecycle with the two
ordinary `-setup.exe` release artifacts. Keep each installer with its
`.exe.json` descriptor, matching portable ZIP, and `.zip.sha256` checksum.
For builds that use `SHA256SUMS.txt`, keep each release in a separate directory
with its matching checksum file. Pass the newer installer's ZIP to `--archive`.
Both builds need the shipping Dataset Review commands described above.

For a transfer to another machine, prepare one qualification ZIP from the two
ordinary releases. The preparer verifies each Setup descriptor, archived
payload, and checksum, then includes the Python standard-library verifier
and a README with the command for those exact versions. On the offline
machine, extract the handoff to a short local path and run the README command
from its root.

```powershell
$older = 'out/packages/0.1.0-preview.1/VulkanSceneRenderer-0.1.0-preview.1-windows-x64'
$newer = 'out/packages/0.1.1-preview.1/VulkanSceneRenderer-0.1.1-preview.1-windows-x64'
python -B tests/validation/prepare_windows_dataset_qualification.py `
  --installer-v1 "$older-setup.exe" --installer-v2 "$newer-setup.exe" `
  --output out/dataset-offline-qualification.zip
```

In an existing checkout, run the same lifecycle directly against the release
artifacts.

```powershell
$older = 'out/packages/0.1.0-preview.1/VulkanSceneRenderer-0.1.0-preview.1-windows-x64'
$newer = 'out/packages/0.1.1-preview.1/VulkanSceneRenderer-0.1.1-preview.1-windows-x64'
python -B tests/validation/windows_dataset_package_smoke.py `
  --release-installers --archive "$newer.zip" `
  --installer-v1 "$older-setup.exe" --installer-v2 "$newer-setup.exe" `
  --output out/dataset-offline-release-installer
```

Run the check in a non-elevated Windows session. The normal setup temporarily
creates its HKCU uninstall registration and ordinary Start menu shortcuts.
The harness refuses to start if either the release or smoke AppId is already
registered, or if the ordinary Start menu folder exists in current-user or
common Programs. It creates fresh scratch application and project paths,
checks each setup executable against its descriptor, matches each installed
payload file to its ZIP, and checks that setup creates both shortcuts. The installed
editor reviews the same sample and annotation export before and after the
upgrade. Uninstall must remove the application files, registration and
shortcuts while preserving the external project and the test's user file in
the application directory.

#### Dedicated smoke installer lifecycle

For testing with an isolated AppId, build two increasing versions with
`-InstallerSmokeIdentity`. Keep each installer beside its `.exe.json`
descriptor and supply the newer version's portable ZIP to the harness.

```powershell
foreach ($version in '0.1.0', '0.1.1') {
  $package.Version = $version
  $package.OutputDirectory = "out/packages/smoke-$version"
  .\cmake\package_windows.ps1 @package -InnoSetupCompiler $iscc -InstallerSmokeIdentity
}

$older = 'out/packages/smoke-0.1.0/VulkanSceneRenderer-0.1.0-windows-x64'
$newer = 'out/packages/smoke-0.1.1/VulkanSceneRenderer-0.1.1-windows-x64'
python -B tests/validation/windows_dataset_package_smoke.py `
  --archive "$newer.zip" `
  --installer-v1 "$older-setup-smoke.exe" --installer-v2 "$newer-setup-smoke.exe" `
  --output out/dataset-offline-installer
```

The default lifecycle uses the smoke AppId and refuses an existing test
registration. It captures into a separate user project before upgrading and
checks that its files survive upgrade and uninstall. The upgraded CLI and
installed editor reopen the sample and annotation export.

To qualify an upgrade that removes an optional backend, enable the backend in
the older package and omit it from the newer package. The harness compares the
upgraded DLL and compiled shader inventories with the newer ZIP.
It also checks that obsolete FFmpeg notices and source archives from the old
package are removed. Setup retires omitted FFmpeg files when their hashes match
the previous package. Edited or user-created evidence in that directory survives
uninstall when the current package omitted it. Setup embeds its FFmpeg file list
at build time so uninstall works with a missing or restored `build-info.json`.
Exercise those cases with scratch packages using the same Inno Setup compiler.

```powershell
python -B tests/validation/windows_dataset_ffmpeg_upgrade.py `
  --compiler 'C:/Program Files (x86)/Inno Setup 6/ISCC.exe' `
  --output out/ffmpeg-upgrade-smoke
```

For a robotics-preview-to-ordinary smoke upgrade, add
`--expect-modified-preview-preservation`. The harness edits installed preview
files, checks that unchanged omissions retire, and verifies that the edited
files survive the ordinary uninstall at their original paths. Add
`--expect-locked-preview-preservation` to verify that uninstall stops and
restores any staged files when a retained file is locked.

To test switching from the bundled Vulkan loader to the system loader,
build the older package with `CONTAINER_VULKAN_LOADER_ROOT` set and the
newer package with that setting empty. Add
`--expect-vulkan-loader-retirement` to either lifecycle command. The harness
checks that the upgrade removes the old app-local DLL, that the installed
CLI can initialize Vulkan, and that an unrelated application-folder file
survives upgrade and uninstall. The machine needs a system Vulkan loader
and driver that meet the renderer requirements.

A system-loader upgrade stops before changing the installation if Setup
cannot verify an existing app-local `vulkan-1.dll` against the installed
package. Move that DLL out of the application directory and run Setup again.
Add `--expect-modified-vulkan-loader-collision` to the smoke AppId lifecycle
to verify the rejection and then test retirement of the original loader.

Add `--verify-system-loader-layout` for a system-loader ZIP to verify the
diagnostic for an unexpected app-local Vulkan loader. The harness verifies
and copies the installed x64 system loader alongside a scratch copy of the
package binaries. It uses `Sysnative` from 32-bit Python on Windows x64 so
the check exercises the same loader bytes as 64-bit Python. Diagnostics
must report the conflict before launching the renderer.

An ordinary-installer run on the development host can demonstrate the release
installer lifecycle. Record the clean offline Windows GPU-machine run
separately for release qualification. That qualification remains pending.
Before publishing, exercise the standard deferred renderer and
`--render-technique forward-raster --msaa 4`. Verify Vulkan errors with `--validation` on the
development machine. Publish the artifacts and checksums from the source
commit recorded in `build-info.json`.

## Tests

See [GFXReconstruct debugging](gfxreconstruct.md) for optional API capture,
replay, mapped-memory troubleshooting, and the opt-in GPU replay smoke test.

### Application and media CI

Every pull request and push to main runs two additional checks in the
[Windows robotics matrix](../.github/workflows/robotics-physics-validation.yml).
All four physics and URDF combinations retain their existing robotics
inventories. The separate Linux CPU workflow checks builds without graphics
packages and the installed SDK consumer.

| Windows job | Product check | What a pass establishes |
| --- | --- | --- |
| Full | Baseline application and CPU tests | The final renderer and capture CLI link. Each Slang output selected by CMake exists with a SPIR-V header. The executable hash, configuration and source revision match its Windows build identity. |
| URDF only | FFmpeg software decoding | The decoder reads generated MP4 and MKV clips, including reordered frames, rotation, seeking and duplicate timestamps. The runner requires all twelve selected cases. |
| Minimal | Vulkan context boundary | The host links without editor dependencies and both generated dependency graphs pass. |
| Physics only | Robotics and optional preview packaging | The preview configuration remains independent of the test-only FFmpeg SDK. |

The [product runner](../tests/validation/run_product_validation.ps1) lists
the required targets and CTests. The baseline uses 38 registrations,
including tests for native IFC quantity extraction, authored takeoffs, portable project collection,
the selected dependency inventory and Windows package preflight. Three [compiled shader interface checks](shader-interfaces.md) compare
raster modules with the host layout, compile incompatible variants and reject
stale evidence. The [launch contract](renderer-launch-options.md) checks cover the CPU parser,
the packaged option description, render technique registry, renderer and
lighting CLI behavior and the Python render queue. glTF
scene selection, instancing and provider extraction cover import and scene
handoff. Project persistence and recovery cover reopening work. History,
graph changes and gestures exercise undoable edits. Material binding and
texture references cover resource lifetime. Pipeline registration, screenshot
copying, diagnostics and recipe and batch tests cover capture preparation.
The version consumer and a relocated capture package exercise public APIs.
The existing robotics profiles also exercise IFC, IFCX and dotBIM import.

Use a Visual Studio developer shell. For the baseline, configure the desktop
build with tests enabled, optional video backends disabled and sample
downloads disabled. For media, configure a separate build with
`ENABLE_VIDEO_DECODER=ON` and `CONTAINER_FFMPEG_ROOT` pointing at a shared
Windows SDK. The fixture generator requires Pillow, ffprobe and an FFmpeg
CLI with libx264. Its output directory must be new.

```powershell
& ./tests/validation/run_product_validation.ps1 -BuildDirectory out/build/windows-release -Profile baseline
python -B tests/validation/video_pts_fixtures.py --encoder "$sdk/bin/ffmpeg.exe" --ffprobe "$sdk/bin/ffprobe.exe" --output out/video-fixtures
& ./tests/validation/run_product_validation.ps1 -BuildDirectory out/build/media -Profile media -VideoFixtures out/video-fixtures
```

Look in `product-validation/<profile>` under the build directory for the
revision, CMake options, inventory, build log, JUnit and GoogleTest reports.
The [packaged candidate profile](candidate-qualification.md) uses the baseline's
`artifacts.json` to check a single relocated Windows ZIP on a GPU. It exercises
mixed review, raster transitions and calibrated capture recovery separately
from the routine CI builds. Use the [mixed workflow benchmark](mixed-workflow-benchmark.md)
to measure the same qualified package separately with validation disabled.
CI exercises the comparison logic with synthetic samples.

The baseline adds hashes for the renderer and configured shaders, plus
`shader-abi/{inventory,host,coverage}.json` for the selected raster interfaces. Media adds
the input manifest and runtime DLL hashes. CI uploads these files and the
configure log as `product-validation-full` or `product-validation-urdf-only`.
The runner rejects missing registrations, skips, empty selections and stale
GoogleTest reports. Exercise its failure checks with
`tests/validation/required_ctests_tests.ps1 -WorkDirectory out/profile-controls`
and `python -B tests/validation/test_check_product_artifacts.py`.

The profiles reuse provisioned Windows jobs and their dependency cache. In
[the pre-expansion run](https://github.com/semihguresci/VulkanSceneRenderer/actions/runs/48990901769),
the full job took 48 minutes and URDF only took 14 minutes with cache hits.
On the Windows development build the original 20 CTests took 34 seconds and the
media cases took 8 seconds, excluding builds and provisioning. Measure both
cache states before adding a matrix job. Add one when a different dependency
or runtime contract cannot share an existing configuration.

These are compilation and CPU checks. Software Vulkan, physical GPU and
window-system runs require separate opt-ins. Hardware video decoding,
encoding, archive playback and GPU image quality remain outside this gate.

### Measurement review release

Run the Release checks from the repository root with a Vulkan-capable display
and the Khronos validation layer. The paired model check loads millimetre IFC
and metre glTF through the native scene controller and exercises installed
provider picking at a non-default import scale. It covers the ruler and angle
along with open-sheet and closed-solid quantities.

```powershell
$measurementBuild = 'out/build/windows-release'
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
cmake --build $measurementBuild --target VulkanSceneRenderer scene_controller_generation_gpu_tests
$env:CONTAINER_RUN_GPU_SCENE_CONTROLLER = '1'
& (Join-Path $measurementBuild 'tests/scene_controller_generation_gpu_tests.exe') `
  --gtest_filter=SceneControllerGenerationGpu.PairedIfcGltfReviewUsesEquivalentPhysicalGeometry `
  --gtest_output=xml:out/measurement-review/geometry.xml
```

The circular feature fixture has a tilted 20 mm inner rim and a 30 mm outer
rim. The native check uses repeated mesh instances in metre glTF and mapped
occurrences in millimetre IFC. For each occurrence, it fits both the selected
mesh boundary and picked rim points. The Windows Release regression also
saves both fit modes and reopens them to check fit quality, source identity,
and the directed source edges of each boundary. With the IFC unavailable,
the project preserves those last fits as unresolved and verifies the glTF fits.

```powershell
& (Join-Path $measurementBuild 'tests/scene_controller_generation_gpu_tests.exe') `
  --gtest_filter=SceneControllerGenerationGpu.FitsTiltedCircularRimsOnRepeatedIfcAndGltfOccurrences `
  --gtest_output=xml:out/measurement-review/circles.xml
python tests/validation/circle_measurement_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/circles
```

The directional thickness tests check a 4 mm slab at normal incidence and
a 5 mm oblique path, radial thickness in a hollow tube, nested voids,
mirroring, neighboring parts, and ambiguous or missing exits. The native
Windows replay picks the metre glTF and millimetre IFC fixtures and verifies
the saved entry face, exit face, and direction on reopen.

```powershell
ctest --test-dir $measurementBuild -R '^viewport_measurement_thickness_tests$' --output-on-failure
python tests/validation/thickness_measurement_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/thickness
```

The inspection sheet check covers the 20 mm bore tolerance boundaries,
including 20.104 mm, which displays as 20.10 mm at two decimal places. The
Windows replay attaches actual IFC and glTF picks and externally registered
survey observations, compares the exported CSV with the saved rules, and
reopens the project after removing the IFC source.

```powershell
ctest --test-dir $measurementBuild -R '^(inspection_characteristics_tests|review_project_tests)$' --output-on-failure
python tests/validation/inspection_sheet_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/inspection
```

The assembly alignment check picks the face of one of two brackets that share a
mesh, then picks a tilted plate. It measures the world-space normals and signed
gap after a flush fit and a +5 mm fit. It also checks the rotated parent,
sibling pose, cancellation, undo and redo, and a nonuniform parent that would
require shear.

```powershell
ctest --test-dir $measurementBuild -R '^(geometry_alignment_tests|scene_edit_history_tests)$' --output-on-failure
python tests/validation/assembly_alignment_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/alignment
```

The exploded assembly check uses nested brackets under a transformed root, two
fasteners that share a mesh, and a hidden child. It verifies CPU and GPU picks
at displaced positions, exact reset, named-view reopen, and reimport of the
assembled GLB saved during the preview.

```powershell
ctest --test-dir $measurementBuild -R '^review_project_tests$' --output-on-failure
python tests/validation/exploded_assembly_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/exploded-assembly
```

The parts-list check uses two identical branches with three shared fasteners
each and a differently identified fastener with the same display name. It
checks counts, viewport picks, numbered leaders, the exported CSV, and item
numbers after reopening the review project.

```powershell
ctest --test-dir $measurementBuild -R '^(assembly_parts_list_tests|review_project_tests)$' --output-on-failure
python tests/validation/assembly_parts_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/assembly-parts
```

Run the project check from the Visual Studio developer shell used for the Ninja
Release build. It saves geometry-bound IFC and glTF rulers, moves the project,
relinks a byte-identical IFC, and interrupts a hidden test editor just before
the second checkpoint is published. The check recovers the previous complete
checkpoint and reopens the resulting project in the Release executable.

```powershell
python tests/validation/review_project_windows_runtime_regression.py `
  --build-dir $measurementBuild --output-dir out/measurement-review/project
```

For the sectioned BCF exchange, the regression exports standard documents
and reads them independently of the editor. Its reader checks the selected
IFC GUID, projection and camera, and retained geometry for the section,
reversed section, box, and no-section cases. The capture checks verify what
the editor restores in Forward and Deferred raster. The script uses NumPy and
Pillow. For schema validation, install lxml and pass
`--bcf-schema` with a local `visinfo.xsd` beside `shared-types.xsd`.
[buildingSMART BCF 3.0 schemas](https://github.com/buildingSMART/BCF-XML/tree/release_3_0/Schemas)

```powershell
$env:CONTAINER_RUN_GPU_BIM_VIEWPOINTS = '1'
python tests/validation/bim_bcf_section_viewpoint_runtime_regression.py `
  --renderer (Join-Path $measurementBuild 'VulkanSceneRenderer.exe') `
  --validation-layer "$env:VK_LAYER_PATH" --output out/measurement-review/bcf
```

Add `--authored-camera-capture` to verify local, companion, and standard-only
restores from authored glTF cameras. This mode checks the camera matrices and
depth-tested floor-plan pixels with 4× MSAA in Forward and Deferred raster.

Run the [Windows keyboard review](#windows-keyboard-review) for a native
150% scale check of model opening, numeric ruler editing and CSV and BCF export.

### Windows keyboard review

Run this check from the Visual Studio developer shell on a Windows display set
to 150% scale. It uses a Ninja Release build and the Khronos validation layer.

```powershell
cmake --build out/build/windows-release --target VulkanSceneRenderer
$env:VK_LAYER_PATH = "$env:VULKAN_SDK/Bin"
python tests/validation/keyboard_review_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/keyboard-review
```

The check dispatches Windows key messages to a private hidden GLFW window and
verifies that the window uses 144 DPI and the editor uses 150% UI scaling. It
opens a BIM model, reads a selected element's property, places and corrects a
ruler, undoes the correction, restores a sectioned viewpoint, and exports the
measurement CSV and BCF view. The output directory contains the checked
evidence, screenshots, and measured results.

Add `--smoke-only` to check that **Ctrl+Shift+D** opens and refocuses Renderer
Diagnostics through the native GLFW window and captures its Overview.
Use `--diagnostics-workflow` to check keyboard navigation at wide and narrow
panel sizes, verify that held timing stays fixed as the renderer advances, and
copy a diagnostic report from a 235 × 125 panel.

The Windows Diagnostics replay sends native mouse button messages at test
coordinates in a hidden window. It checks the section picker and **Actions** in a
235 × 125 panel, inspects a pass, and expands the panel before resizing the
Windows client. It checks both Overview layouts, the **Window** summary and its
device disclosure, and verifies that a native borderless-window change appears
in the copied presentation history. It also verifies that
restoring and docking recover the previous placement and keep the selected pass
and search filter. It records the compact, floating, expanded, and docked layouts.

```powershell
python tests/validation/renderer_diagnostics_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/diagnostics-review
```

On Windows build 26300 at 144 DPI, the MSVC Release check read the selected
IFC element's `ReviewCheckRating` as `120 min`. It created a 2 m ruler,
corrected it to 3 m, and confirmed undo and CSV export restored 2 m. The final
BCF selected Anchor B and contained the restored section 0.25 m above the IFC
origin. The earlier export selected Anchor A and had no clipping plane.

The Windows IFC revision comparison replay loads model files authored in
millimetres and metres. It verifies an opening with unchanged outer bounds, a
moved wall, a property edit, and reordered equivalent triangles. It captures
the three overlay modes with a fixed camera and checks both source hashes in
the exported report.

```powershell
python tests/validation/bim_revision_compare_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/bim-revision-compare
```

See [BIM analysis ownership and cancellation](bim-analysis.md) for the CPU
and Vulkan tests covering clash, clearance, direct sun and IDS job lifetimes.

For IDS validation, build the renderer and `BimIdsValidator` in the same
Windows Release build. The editor replay checks cancellation, restart with
a different IDS file, request and source identity, finding selection, BCF
viewpoint export and JSON parity with the CLI.

```powershell
python tests/validation/bim_ids_editor_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/bim-ids-validation
```

The [IDS coverage table](bim-ids-validation.md#coverage) lists the tested
buildingSMART v1.0.0 cases and the command to replay them offline.

The Windows IFC federation replay checks surveyed alignment of millimetre and
metre IFC files, two viewport picks with the same GlobalId, a saved workspace
reopened in a fresh process, and a failed replacement that leaves the previous
geometry and selection available. The renderer and test fixtures must be built
from the same checkout.

The replay also checks picked coordinates at survey-scale eastings and
northings, registered layer units and axis order, and saved residuals across
reopen. It exercises compatible, incompatible and unknown height references
and a documented layer offset.

The survey deviation replay compares an analytic 20 mm offset against an IFC
wall authored in millimetres. It also checks an in-tolerance wall, an outlier,
ambiguous and unmatched samples, and a wall with unknown coverage. It captures
the tolerance and coverage layers and checks reproduction settings in the JSON
report. Run just this workflow from the same Windows Release build as the editor.

```powershell
python tests/validation/bim_ifc_federation_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/survey-deviation --survey-deviation-only
```

The survey section replay checks both corridor boundaries and endpoints, a
sample in a terrain NoData gap, and a station bin without survey evidence.
It verifies a 20 mm unsigned IFC deviation alongside a separate 207.5 mm
qualified terrain residual, then reopens the saved corridor and survey pose.

```powershell
python tests/validation/bim_ifc_federation_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/survey-section --survey-section-only
```

Run `geotiff_elevation_tests` and `terrain_surface_tests` to check tile reads,
sample-centre georeferencing, validity masks, and shared mesh boundaries.
The fixture generator can also make a larger raster locally.

```powershell
python tests/fixtures/terrain/make_elevation_fixture.py large-ramp.tif --profile large
```

Register `large-ramp.tif` as terrain and use first column **126**, first row
**60**, and an **8 × 8** window. In the Windows Release reader check, this
window of the 2048 × 2048 raster decoded two tiles. The reader-controlled
peak was 141,206 bytes, including crop, decoded cache, and decompression
buffers. **Raster settings** shows the active crop's read and memory metrics.
The Windows federation replay can run the terrain workflow on its own with
`--terrain-only`. Add `--large-terrain` to generate the larger fixture and
check the same crop through the editor.

```powershell
python tests/validation/bim_ifc_federation_windows_runtime_regression.py `
  --build-dir out/build/windows-release --output-dir out/ifc-federation
```

The frame-resource initialization regression checks startup, resize, and a
live 1× → 4× → 1× MSAA change with transparency and GPU picking in both raster
techniques. Run it with the Khronos validation layer available on a device
that supports 4× MSAA.

```powershell
$env:CONTAINER_RUN_GPU_FRAME_INITIALIZATION = '1'
ctest --test-dir out/build/windows-release -C Release -R '^frame_resource_initialization_gpu_regression$' --output-on-failure
```

To count the initialization submits and waits, run the same Forward fixture
under the LunarG API dump layer. Pass the directories that contain the
Khronos validation and LunarG API dump manifests.

```powershell
python tests/validation/frame_resource_initialization_api_trace.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --output out/frame-resource-initialization-trace `
  --validation-layer "$env:VULKAN_SDK/Bin" --api-dump-layer "$env:VULKAN_SDK/Bin" --batched
```

Omit `--batched` when tracing a build that predates the batch. The report
counts the initialization command buffers and their waits separately from
rendering, upload, and swapchain retirement work.

### Graphics frame overlap

The Release benchmark compares the default graphics policy and
`--serialize-graphics` using the same executable, scene, camera, and frame
slot count. It measures both raster techniques at one, two, and three slots.
Provide the Cornell Box glTF and Tekla House IFCX fixtures from your build's
runtime assets. You can pass either fixture to run only its cases.

```powershell
$renderer = 'out/build/windows-release/VulkanSceneRenderer.exe'
$models = 'out/build/windows-release/models'
python tests/validation/graphics_concurrency_benchmark.py `
  --renderer $renderer `
  --gltf "$models/validation/cornell_box_local_light.gltf" `
  --ifcx "$models/buildingSMART-IFC5-development/examples/Tekla House/TeklaHouse.ifcx" `
  --output out/graphics-concurrency
```

Use Python 3.11 or newer. Add `--validation-manifest` with the path to
`VkLayer_khronos_validation.json` for a separate synchronization validation run.
The report includes the selected policy, pending frame counts, CPU phase
statistics, submission-matched GPU timings and collection latency, and VMA
allocations on device-local heaps. The whole-graphics timestamp span includes
GPU waits within the command buffer. Presentation has its own CPU phase.
The final screenshot writes the telemetry and is excluded from the steady sample.
The benchmark disables editor input, so desktop cursor hover cannot insert a
synchronous pick readback into the measurement. Add `--visible` to measure
presentation with a visible window. On a ray-query device, `--width 1920
--height 1080 --soft-ray-samples 24` supplies a heavier graphics workload.

For glTF deformation, the native playback regression exercises skinning and
morph targets at the same three slot counts and compares the final pose with
independently baked geometry. The GPU test holds three image slots pending
while supplying different poses, then verifies both vertex streams for each
slot. Point `VK_LAYER_PATH` at a Khronos validation-layer installation.

```powershell
python tests/validation/gltf_deformation_lifecycle_regression.py `
  --renderer $renderer --output out/deformation-playback --suite playback
$env:CONTAINER_RUN_GPU_GLTF_DEFORMATION = '1'
ctest --test-dir out/build/windows-release -C Release -R '^gltf_deformation_gpu_tests$' --output-on-failure
```

CPU tests are enabled by default through `ENABLE_TESTS`. Window/Vulkan tests are
opt-in with `ENABLE_WINDOWED_TESTS=ON`.

The Windows swapchain retirement regression traces resize, minimize/restore,
and exit on a device with swapchain maintenance1. It also forces the base-WSI
path on the same device and verifies that older swapchains and their present
semaphores are reclaimed after the appropriate Vulkan fence signals.

```powershell
$env:CONTAINER_RUN_GPU_SWAPCHAIN_RETIREMENT = '1'
$env:CONTAINER_SWAPCHAIN_RETIREMENT_VALIDATION_LAYER_DIR = "$env:VULKAN_SDK/Bin"
$env:CONTAINER_SWAPCHAIN_RETIREMENT_API_DUMP_LAYER_DIR = "$env:VULKAN_SDK/Bin"
ctest --test-dir out/build/windows-release -C Release -R '^swapchain_retirement_gpu_regression$' --output-on-failure
```

The raster MSAA menu and `--msaa` use the sample counts supported by the
renderer’s shared color, integer pick ID, and depth/stencil attachments.
Requests use the highest supported count at or below the requested value.
Packed depth/stencil resolves prefer reverse-Z maximum depth and use a
common mode when the device requires depth and stencil to resolve together.
The opt-in capability test runs Forward and Deferred on the physical device,
then uses Khronos Profiles to require paired resolves and to limit integer
attachments to 1×. It checks the selected counts and modes at startup and
after live changes, as well as transparent object picking.

```powershell
$env:CONTAINER_RUN_GPU_MSAA_CAPABILITIES = '1'
$env:CONTAINER_MSAA_VALIDATION_LAYER = "$env:VULKAN_SDK/Bin"
$env:CONTAINER_MSAA_PROFILES_LAYER = "$env:VULKAN_SDK/Bin"
ctest --test-dir out/build/windows-release -C Release -R '^msaa_attachment_capabilities_gpu_regression$' --output-on-failure
```

Build and run the suite:

```powershell
cmake --build out/build/windows-release --config Release
ctest --test-dir out/build/windows-release --output-on-failure
```

Known Windows release status:

- `glm_tests`, `ecs_tests`, `scene_graph_tests`, `rendering_convention_tests`,
  `dotbim_loader_tests`, `ifc_tessellated_loader_tests`, and
  `ifcx_loader_tests`, `usd_loader_tests`, and `render_graph_tests` pass in the
  current Windows release build.
- Window/Vulkan tests require a working Vulkan runtime and display environment.

The helper script configures, builds, and optionally runs CTest:

```powershell
python rebuild.py --preset windows-release --run-tests
```
