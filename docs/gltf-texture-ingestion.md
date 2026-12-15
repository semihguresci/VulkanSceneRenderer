# glTF image sources and typed textures

Scene import retains original encoded image bytes and selects each texture's
source before GPU upload. Enabled BasisU sources take precedence over DDS,
WebP and the ordinary core fallback. A required unavailable decoder rejects the
asset; an optional unavailable alternate uses its valid core fallback. Selected
missing images, invalid source indices and malformed buffer views produce an
image-specific error before scene replacement.

The reader handles external files, data URIs and GLB buffer views. New container
MIME types reach the image decoder without corrupting base64 `+` characters.
Compressed image views wait for checked meshopt normalization.

## Loading a large texture set

The renderer has no default aggregate limit for decoded glTF textures.
Leave `--texture-memory-mb` unset or use `0` to let the scene use available
memory. A positive value caps decoded preparation per load. For example,
`--texture-memory-mb 2048` allows 2 GiB. Sizes on disk can be misleading.
A 4096 × 4096 texture decoded to RGBA8 takes 64 MiB before mipmaps even
when the JPEG occupies only a few megabytes.

Scene publication sizes its CPU tracking allowance from the actual image
records and GLB ranges retained for the original and evaluated scenes.
The cap above does not reserve VRAM. A scene also needs CPU working space
and Vulkan allocations for geometry, mipmaps, render targets and other
resources. The renderer queries Vulkan for the device's maximum image
extent, buffer size, allocation size and supported formats. Decoder input
ranges, the shader's 4,096 material image slots, explicit asset caps and
editor transaction storage still apply. The standalone CPU decoder and remote
requests retain separate checks for untrusted input.

The [Belval campus](belval-district-map.md#walk-through-the-campus) has 370
distinct JPEG atlases. Their decoded RGBA8 data takes about 1,160 MiB.
The [single-image regression](../tests/validation/large_texture_runtime_regression.py)
also exercises one uncompressed PNG above 256 MiB. On an RTX 2080 SUPER,
the 16,385 × 4,096 case loaded by default and failed under an explicit
256 MiB cap. Run it on a device with a sufficient 2D extent.

```powershell
python tests/validation/large_texture_runtime_regression.py --wide `
  --exe out/build/windows-release/VulkanSceneRenderer.exe --output-dir build/wide-texture
```

## Image roles and encoding

`LoadOptions::retainEncodedImages` selects the retained-byte contract. Ordinary
source-only callers keep the existing decoded PNG/JPEG contract by default;
`decodeImages=false` leaves image payloads empty. The scene renderer opts into
retention so authored mips, HDR values and 16-bit precision reach the typed
decoder and Vulkan uploader unchanged.

Texture preparation determines color and data roles from authored material
slots, including unused variant materials. One glTF texture can have separate
color and data resources. Sampler policies can share the same uploaded image;
content identity includes role, format, component mapping and every authored
mip. Material color slots resolve their original source texture IDs directly,
including the packed specular/glossiness alpha alias. Data-resource deduplication
cannot redirect a color slot to another source texture.

Color conversion happens once. Color PNG16 is converted to linear floating
point without eight-bit truncation; normal/scalar data retains its linear
interpretation. Authored zero factors and black colors remain zero/black when
a texture is present. Sampling uses the [dense sampler scene
consumer](material-sampler-publication.md).

Replacement prepares image roles and validates decoding before retiring live
assets. Initial import, replacement and default-scene appends use the same typed
producer. Invalid retained images and invalid sampler indices reject without
changing the live scene. See [portable scene export](gltf-scene-export.md)
for how edited textures travel with a saved scene.

## Replacing a mask texture during rendering

| Original texture · frame 13 | Zero-alpha replacement · frame 26 |
| --- | --- |
| ![Green panel on the right casting a dark rectangular shadow on the gray receiver](images/gltf/alpha-covered.png) | ![The receiver is lit after both panel coverage and shadow disappear](images/gltf/alpha-uncovered.png) |

Watch the shadow on the gray surface as well as the green panel. With the
original texture, material alpha × vertex alpha × texture alpha is
`0.8 × 0.5 × 1 = 0.4`, above the `MASK` cutoff of `0.3`. Importing the
replacement PNG makes the product zero. The raster pass discards the panel
and the shadow ray reaches the light. A failed import at frame 39 leaves this
state intact. Undo restores the first appearance at frame 52.

The [ray resource test](../tests/validation/gltf_material_ray_resources_runtime_regression.py)
generated these deferred raster captures at `428b6acc`. All 1,024 sampled
receiver pixels matched the corresponding unedited reference in each frame.
The test uses hard Vulkan ray-query shadows and runs DDGI with zero intensity
to isolate direct visibility. It does not measure indirect lighting quality.

Run from the repository root with a Windows Release build, Python, NumPy,
Pillow, Vulkan validation layers and a GPU that supports ray queries and DDGI.

```powershell
python -B tests/validation/gltf_material_ray_resources_runtime_regression.py `
  --renderer out/build/windows-release/VulkanSceneRenderer.exe `
  --output out/validation/gltf-rays --managed-output --technique deferred-raster
```

The printed run directory contains `deferred-raster-history.frame-0013.png`,
`deferred-raster-history.frame-0026.png` and the per-frame telemetry.

## Import paths and validation

Primary glTF loading and editor merge use the scene capability gate.
`LoadOptions::unavailableRuntimeExtensions` lets other consumers restrict
that catalog. The stock diagnostic scene keeps static geometry and materials
but omits features such as named variants. The BIM glTF fallback and OpenVDB
mesh input skip image decoding. See [runtime capabilities](gltf-capabilities.md)
for the required-extension errors and optional fallback rules.

Optional meshoptimizer and Draco decoding uses pinned dependencies and retains
their MIT and Apache-2.0 notices. Draco runs in a bounded worker with checked
protocol, process-memory/time limits and exact integer attribute transport.
Building the viewer builds its required worker. Windows packages include that
worker, its runtime dependencies and both enabled decoder notices; missing
required payloads reject packaging.

Run `gltf_image_sources_tests`, `gltf_texture_resources_tests`,
`gltf_capabilities_tests`, `materialx_integration_tests` and the compression/
accessor/deformation reference suites for CPU verification. The real Vulkan
scene sampler tests include malformed retained-image replacement. Native
`gltf_texture_formats_runtime_regression.py` compares generated formats against
independent PNG/float references and deliberately dropped/truncated controls,
including authored mips, PNG16, HDR, BasisU and WebP alpha through ray/DDGI
traversal. Save/reload options require the full editor's separate export path.
`gltf_texture_role_runtime_regression.py` renders one texture shared by emission
and normal slots. Analytic linear emission and independent floating-point normal
references check both roles; deliberately wrong gamma/linear controls must
produce a visible difference.
