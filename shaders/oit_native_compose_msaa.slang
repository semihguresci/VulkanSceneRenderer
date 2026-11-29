#include "oit_common.slang"

[[vk::binding(0, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> sceneColor;
[[vk::binding(1, 0)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> headPointerImage;
[[vk::binding(2, 0)]] StructuredBuffer<TransparentNode> transparentNodes;
[[vk::binding(3, 0)]] ConstantBuffer<OitMetadataBuffer> uOit;
#if defined(OIT_OPAQUE_SAMPLE_ARRAY)
[[vk::binding(4, 0)]] Texture2DArray<float4> opaqueSamples;
#else
[[vk::binding(4, 0)]] Texture2DMS<float4> opaqueSamples;
#endif

float FiniteOr(float value, float fallback) { return isfinite(value) ? value : fallback; }
float3 FiniteColorOr(float3 value, float3 fallback) { return all(isfinite(value)) ? value : fallback; }
#include "oit_resolve_common.slang"

[shader("compute")]
[numthreads(8, 8, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel = id.xy;
    uint head = LoadOitHead(pixel);
    if (head == INVALID_NODE_INDEX)
        return;

    uint width, height, samples;
    opaqueSamples.GetDimensions(width, height, samples);
    if (pixel.x >= width || pixel.y >= height || samples == 0u)
        return;

    // The opaque resolve already exists for consumers on the single-sample
    // route. Pixels with OIT nodes must be recomposed over their actual
    // opaque samples before averaging the scene-linear results.
    float3 resolved = 0.0.xxx;
    [loop] for (uint sampleIndex = 0u; sampleIndex < samples; ++sampleIndex)
    {
#if defined(OIT_OPAQUE_SAMPLE_ARRAY)
        float3 opaque = opaqueSamples.Load(int4(int2(pixel), int(sampleIndex), 0)).rgb;
#else
        float3 opaque = opaqueSamples.Load(int2(pixel), int(sampleIndex)).rgb;
#endif
        resolved += ResolveOitList(head, opaque, true, OitSampleFlags(sampleIndex)).compositedColor;
    }
    sceneColor[pixel] = float4(clamp(resolved / float(samples), -65504.0.xxx, 65504.0.xxx), sceneColor[pixel].a);
}
