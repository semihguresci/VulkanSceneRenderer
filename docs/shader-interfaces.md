# Compiled raster shader interfaces

A successful Slang build can still leave the renderer and a shader reading
different bytes. The `shader_interfaces` target compares the production
SPIR-V and Slang reflection with a C++ probe built from the same headers and
Vulkan layout declarations as the renderer. It runs without a GPU or a display.

## Run locally

Use a [desktop build](build-and-test.md) configured with `ENABLE_TESTS=ON`,
a Python 3 interpreter and the project's Slang compiler. Run in a developer
shell with the same configuration for the build and CTest.

```powershell
$build = 'out/build/windows-release'
cmake --build $build --config Release --target shader_interfaces
ctest --test-dir $build -C Release -L '^shader-abi$' --no-tests=error --output-on-failure
```

The first command builds the probe and the selected production modules.
The tests repeat the comparison, compile two unchanged controls and eight
deliberately incompatible shaders in isolation, and exercise stale or incomplete
inputs. For example, swapping two 64-byte camera matrices must report a member
offset mismatch even though the block size stays the same.

## What is compared

The [inventory](../tests/validation/shader_abi/inventory.json) maps each
module to its source, entry point, stage, variant defines and pipeline.
Its resource labels follow **declaration order** in
[the production layouts](../include/Container/renderer/pipeline/RasterShaderInterface.h).
The probe supplies the actual binding numbers, counts, types, stage visibility,
descriptor set order and push ranges. DDGI's sixth read declaration uses
binding 11.

| Path | Compiled variants |
| --- | --- |
| G-buffer | Vertex and fragment |
| Forward opaque | Vertex, fragment with and without DDGI |
| Deferred directional | Single-sample and MSAA fragments, each with and without DDGI |
| Deferred point light | Fragments with and without DDGI |

The ten covered blocks are `CameraBuffer`, `ObjectBuffer`, `GpuMaterial`,
`GpuTextureMetadata`, `SceneClipState`, `LightingBuffer`, `PointLightData`,
`AreaLightData`, `BindlessPushConstants` and `LightPushConstants`. They
include the section plane, box clip planes and nested material transforms.
The probe derives sizes, alignment, offsets and shapes from C++ types.
The checker compares effective offsets, scalar and vector representation,
array counts and strides, matrix strides and major order. Push constants
are copied as bytes, so their host address alignment may differ. The range,
stage visibility and complete byte layout must still agree.

For these Slang shaders the physical SPIR-V matrix type is transposed.
Its `RowMajor` decoration represents a column-major host upload. The checker
normalizes that representation before comparing with GLM. No viewport,
projection or upload conventions change.

## Coverage and provenance

The SPIR-V entry point determines active resources. Each variant must match
its required active set exactly. Extra Slang parameters omitted from that
entry point are recorded as inactive. An active covered block must expose
its complete layout, including unused members. This checks storage and
does not establish which individual fields are read at runtime.

The build records compiler and library hashes, arguments, source, include
fingerprints and lookup paths with each module and reflection file. The
probe records its executable, C++ settings, production inputs and shader
recipes. The checker verifies the originating CMake build and configuration
before comparing layouts. Missing facts, changed lookups, foreign evidence
and unsupported reflection formats fail qualification. The reader currently
supports Slang reflection 1.1 and SPIR-V 1.6. Rebuild the target after
changing inputs. A CPU-only build or an unavailable compiler or backend
provides no qualification.

Inspect `shader-abi/Release/coverage.json` in the build tree for per-entry
identities, normalized layouts, inactive names and exclusions. The baseline
[product runner](../tests/validation/run_product_validation.ps1) checks the
module hashes against the renderer's shader inventory and publishes the
report alongside `host.json` and `inventory.json` in
`product-validation/baseline/shader-abi/`.

The runtime sampler array is checked as an unsized array with a positive
host capacity. Device-specific capacity still needs a Vulkan check. Shadow,
DDGI, ray-read and environment descriptors are checked where active, with
their internal payloads excluded. Other stages and variants, including
tiled lighting, transparency, OIT, forward SSR and ray queries, compute,
path tracing and hardware ray tracing remain outside this inventory.

A matching interface cannot establish correct rendering math. Keep the
coordinate convention tests, numerical GPU readbacks and image regressions.
Runtime reload also retains its own compatibility and include-lookup checks
against the currently installed shader generation.
