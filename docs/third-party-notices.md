# Third-party Notices for Windows Packages

VulkanSceneRenderer is distributed under the MIT license in `LICENSE`.

The packaged dataset example in `examples/dataset` is authored by
VulkanSceneRenderer contributors and uses the repository's MIT license.
Its files are fingerprinted in `build-info.json`. Other assets and
datasets retain the terms of their sources.
Installer builds include the Inno Setup distribution's license file as
`THIRD_PARTY_LICENSES/Inno-Setup.txt`.

The package includes compiled code from EnTT, fmt, GLFW, GLM, Dear ImGui,
Mapbox Earcut, Manifold, Clipper2, MaterialX, MikkTSpace, miniz, nlohmann/json, spdlog, stb, TinyEXR, TinyGLTF,
Vulkan headers/loader and Vulkan Memory Allocator. Enabled TinyUSDZ builds also
include its code. Copies of the
dependency license notices from the build are in `THIRD_PARTY_LICENSES`.
Slang compiler notices are included alongside those of the shader dependencies.
SPZ decoding uses Zstandard. Its installed notice is packaged as
`THIRD_PARTY_LICENSES/Zstandard-copyright.txt`.
The pinned GLM 1.0.3 and VMA 3.5.0 notices come from the selected imported-target
prefixes as `GLM-1.0.3-LICENSE.txt` and `VMA-3.5.0-LICENSE.txt`. Builds using the
optional portable Vulkan SDK core also include the actual 1.4.363 header and
loader notices. Those build headers and the separately selected Vulkan runtime
loader are recorded independently.
Live glTF tangent generation also compiles a modified MikkTSpace implementation
with work and scratch budgets. Its source revision and zlib notice are in
`THIRD_PARTY_LICENSES/MikkTSpace-bounded-zlib.txt`.
The eleven other selected runtime libraries have versioned notices from their
actual package prefixes. `THIRD_PARTY_LICENSES/selected-dependencies.json` and
`build-info.json` retain their exact versions, notice hashes and compatibility
metadata. TinyGLTF 3.1.0 uses its deprecated bundled C++ 2.9-family header;
TinyEXR 3.4.0 uses its retained C++ v1 interface. These selections do not claim
that the application has migrated to their new C APIs. MaterialX's notice also
retains the MIT notice embedded in its compiled PugiXML implementation.

## Editor components and fonts

| Component | Selected source and SPDX identifier | Package notice |
| --- | --- | --- |
| Dear ImGui core, GLFW and Vulkan backends, and C++ string helpers | [v1.93.0-docking at `b916186`](https://github.com/ocornut/imgui/tree/b916186e66aa3c02b72c6ca17455516512ed8049), `MIT` | `THIRD_PARTY_LICENSES/imgui-1.93.0-NOTICES.txt` |
| GLFW windowing and input | [3.5.1 at `d9d6f0f`](https://github.com/glfw/glfw/tree/d9d6f0f1f967807ffade6598ea9a631ebaf37a56), `Zlib` | `THIRD_PARTY_LICENSES/glfw3-3.5.1-NOTICES.txt` |
| Embedded ProggyClean and minimal ProggyForever | [Font data and upstream attributions in the pinned ImGui source](https://github.com/ocornut/imgui/blob/b916186e66aa3c02b72c6ca17455516512ed8049/imgui_draw.cpp), `MIT` | Font attributions in `THIRD_PARTY_LICENSES/imgui-1.93.0-NOTICES.txt` |

The editor loads Segoe UI from the Windows Fonts directory or DejaVu Sans
from the Linux system fonts directory when available. The host supplies
those fonts. The embedded ProggyForever font is the fallback.
[Segoe UI](https://learn.microsoft.com/en-us/typography/font-list/segoe-ui) ·
[DejaVu Fonts license](https://github.com/dejavu-fonts/dejavu-fonts/blob/master/LICENSE) ·
[Dear ImGui font selection](https://github.com/ocornut/imgui/blob/v1.93.0-docking/docs/FONTS.md)

ImGuizmo, ImPlot, Native File Dialog Extended, and Lucide are optional
design candidates. The current editor uses its own controls and platform
file pickers. The repository's native tests drive Win32 and X11 directly.
The separately licensed Dear ImGui Test Engine is outside the build,
test and package dependencies.
[UI dependency choices](ui-ux-design-guide.md#2-permissive-library-architecture) ·
[Dear ImGui Test Engine license](https://github.com/ocornut/imgui_test_engine/blob/main/imgui_test_engine/LICENSE.txt)

## Other graphics, simulation, and asset dependencies

The display pass adapts Filmic, Uncharted 2, the minimal AgX fit, and
CMCCAT2000 white balance from
[`nvpro_core2`](https://github.com/nvpro-samples/nvpro_core2/blob/7cfe3ca9dc53ab23aeb8b55787fa676f1ff6c3d0/nvshaders/tonemap_functions.h.slang),
copyright 2022–2026 NVIDIA Corporation, and PBR Neutral from
[Khronos ToneMapping](https://github.com/KhronosGroup/ToneMapping/blob/180b1a7bddec33f73fe41712a2963cc3ad8e5547/PBR_Neutral/pbrNeutral.glsl),
copyright 2024 The Khronos Group, Inc. The shader adapts the curves to a
display-linear output before Vulkan's sRGB conversion. The Apache 2.0 license
is in `docs/tone-curves-Apache-2.0.txt` and packaged as
`THIRD_PARTY_LICENSES/ToneCurves-Apache-2.0.txt`.
The LTC fitter and polygon integration adapt
[selfshadow/ltc_code](https://github.com/selfshadow/ltc_code), Copyright 2017
Eric Heitz, Jonathan Dupuy, Stephen Hill and David Neubelt. Its permissive license
requires retention of its notice and a citation to *Real-Time Polygonal-Light
Shading with Linearly Transformed Cosines*, ACM SIGGRAPH 2016. The complete
notice is included with the fitted assets in `materials/ltc/LICENSE.txt`.
The lookup tables are regenerated for this renderer's BRDF; they are not the
original Smith-GGX fit. See [LTC area lighting](ltc-area-lighting.md).
TinyUSDZ is Apache 2.0 licensed and contains additional third-party code;
enabled builds include its license files and bundled dependency notices separately.

Builds with `ENABLE_PHYSICS=ON` also include statically linked Jolt Physics
5.6.0, Copyright 2021 Jorrit Rouwe, under the MIT license. Its complete upstream
notice is included as `THIRD_PARTY_LICENSES/Jolt-MIT.txt`. No Jolt code is linked
when physics is disabled. See [the physics integration](physics-integration.md)
for the pinned source and available simulation features.

Builds with `ENABLE_OPENVDB=ON` also include OpenVDB under Apache-2.0, plus
its oneTBB, Boost, Imath, OpenEXR, Blosc and compression dependencies. The
package includes their installed notices as
`THIRD_PARTY_LICENSES/openvdb-dependency-*.txt`. Disabled builds do not link
OpenVDB. See [OpenVDB integration](openvdb.md) for the supported import,
volume rendering and voxel/SDF workflows.

Native sparse and `ENABLE_NANOVDB_IO` builds also use portable NanoVDB headers from OpenVDB 12.0.1
(Copyright Contributors to the OpenVDB Project, Apache-2.0). Their upstream
license is included as `THIRD_PARTY_LICENSES/NanoVDB-Apache-2.0.txt`. This path
uses Vulkan shader traversal or portable CPU file tools and does not ship or
require CUDA. Optional native ZIP/BLOSC codecs include their installed provider
and compression dependency notices in `openvdb-dependency-*.txt`, including
native-only packages when those providers are enabled.

Manifold 3.5.4 (Copyright 2021 The Manifold Authors) is Apache-2.0 licensed.
Its vcpkg build uses Clipper2 2.0.1 (Copyright Angus Johnson 2010-2025),
licensed under Boost Software License 1.0. Their license texts are included as
`Manifold-Apache-2.0.txt` and `Clipper2-Boost-1.0.txt`. Mapbox Earcut 3.2.4 is
ISC licensed and its notice is included as `Earcut-ISC.txt`. Manifold's shared
library is staged beside Windows executables and included in release packages.

The HDR environment `hdr/citrus_orchard_road_puresky_4k.exr` is
[Citrus Orchard Road (Pure Sky)](https://polyhaven.com/a/citrus_orchard_road_puresky)
from Poly Haven, distributed under
[CC0](https://polyhaven.com/license). Local validation scenes and generated
cube/triangle assets come from this repository. Downloaded Khronos,
buildingSMART, and OpenUSD sample collections are not included in the package.

The Microsoft Visual C++ runtime is a separate prerequisite, available from
[Microsoft](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist).
No Microsoft redistributable installer is bundled.

Optional `ENABLE_TWIN_HISTORY` builds using the Microsoft toolchain link to
the operating system's `winsqlite3.dll`. Other toolchains use the SQLite
development package selected by CMake. Upstream SQLite is dedicated to the
public domain. [SQLite copyright](https://www.sqlite.org/copyright.html)

Optional `ENABLE_GLTF_DRACO` builds include Draco 1.5.9 (Apache-2.0) only in the
adjacent bounded worker. `ENABLE_GLTF_MESHOPT` includes meshoptimizer 1.3 (MIT).
Their notices are staged as `Draco-Apache-2.0.txt` and `meshoptimizer-MIT.txt`.

Optional `ENABLE_TEXTURE_KTX` builds include KTX-Software 4.4.2 and its Basis
Universal, ASTC, Zstd, DFD and uthash components. Upstream license/notice files
are staged under `THIRD_PARTY_LICENSES/KTX`, or the installed package's aggregate
notice is retained. The restricted Ericsson ETC unpacker is disabled. Optional
`ENABLE_TEXTURE_WEBP` builds include libwebp 1.6.0; both COPYING and PATENTS are
retained. These options default off. Package build-info records each enabled
backend, and packaging fails if its required upstream notices are missing. See
[typed texture dependencies](texture-image-data.md) for exact pinned sources.

Optional reference denoising builds statically link NVIDIA's
[vk_oidn 0.2.0](https://github.com/nvpro-samples/vk_oidn/releases/tag/v0.2.0),
Copyright 2026 NVIDIA Corporation, under Apache 2.0. The SDK includes the
Open Image Denoise network weights. Its complete LICENSE and NOTICE are staged
as `vk_oidn-LICENSE.txt` and `vk_oidn-NOTICE.txt` in `THIRD_PARTY_LICENSES`.

Optional OptiX reference denoising builds compile against NVIDIA's
OptiX 9.1.0 SDK headers.
The runtime libraries come from the installed NVIDIA display driver. The
Windows package records the optional backend and includes the SDK license
and BSD-3-Clause notices for both compiled stub headers, plus the SDK
license-info file, in `THIRD_PARTY_LICENSES`. Redistribution of an
OptiX-enabled executable follows NVIDIA's SDK license terms.
[OptiX 9.1.0 SDK](https://github.com/NVIDIA/optix-dev/tree/v9.1.0) · [NVIDIA SDK license](https://github.com/NVIDIA/optix-dev/blob/v9.1.0/LICENSE.txt)

## Optional FFmpeg video

Windows packages built with `ENABLE_VIDEO_DECODER` or
`ENABLE_VIDEO_ENCODER` dynamically link to shared FFmpeg DLLs selected
from `CONTAINER_FFMPEG_ROOT`. The selected distribution's build
configuration and bundled dependencies determine its license terms.

`THIRD_PARTY_LICENSES/ffmpeg/` contains the distributor's
`ffmpeg-redistribution.json`, applicable notices, and corresponding-source
archives. The publisher supplies these files for the exact build, including
applicable notices and sources for bundled libraries. The package's
`build-info.json` records the enabled video features and the provider,
build, and DLL hashes. The packaging check verifies the identity of the
staged files. The publisher reviews source completeness and redistribution
terms for the build.
[FFmpeg distribution guidance](https://ffmpeg.org/legal.html) ·
[Windows package instructions](https://github.com/semihguresci/VulkanSceneRenderer/blob/main/docs/build-and-test.md#package-optional-ffmpeg-video-support)

# AMD FSR SDK

Windows x64 packages built with optional Vulkan FSR upscaling include the signed
`amd_fidelityfx_loader_vk.dll` and `amd_fidelityfx_upscaler_vk.dll` from AMD FSR SDK
2.4.0. The SDK license explicitly lists both DLLs under its MIT terms. The package
includes the full SDK license as `AMD-FSR-SDK-2.4.0-LICENSE.txt` and third-party
notices as `AMD-FSR-SDK-2.4.0-THIRD-PARTY-NOTICES.md` in `THIRD_PARTY_LICENSES`.
[Pinned SDK license](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/Kits/FidelityFX/docs/license.md)

# NVIDIA DLSS SDK

Windows packages built with optional Vulkan DLSS Super Resolution or Ray
Reconstruction include the corresponding signed `nvngx_dlss.dll` or
`nvngx_dlssd.dll` release runtime from NVIDIA DLSS SDK 310.9.16. The SDK
license and the SDK programming guide's third-party notices are included as
`DLSS-310.9.16-LICENSE.txt` and `DLSS-310.9.16-THIRD-PARTY-NOTICES.txt` in
`THIRD_PARTY_LICENSES`.
[Pinned SDK license](https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt) · [NVIDIA DLSS programming guide](https://github.com/NVIDIA/DLSS/blob/v310.9.16/doc/DLSS_Programming_Guide_Release.pdf)
