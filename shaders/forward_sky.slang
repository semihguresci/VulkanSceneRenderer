#include "lighting_structs.slang"
#include "environment_sky_common.slang"

#ifndef FORWARD_SSR_INPUTS
#define FORWARD_SSR_INPUTS 0
#endif

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
[[vk::binding(0, 1)]] ConstantBuffer<LightingBuffer> uLighting;
[[vk::binding(11, 3)]] TextureCube<float4> environment;
[[vk::binding(13, 3)]] SamplerState environmentSampler;

struct VSOutput { float4 pos : SV_Position; };
[shader("vertex")]
VSOutput vertMain(uint vertexIndex : SV_VertexID)
{
    static const float2 positions[3] = {
        float2(-1, -1), float2(3, -1), float2(-1, 3)
    };
    VSOutput output;
    // Clear reverse-Z depth is zero. The pipeline tests equality per MSAA
    // sample and never writes depth, preserving covered opaque samples.
    output.pos = float4(positions[vertexIndex], 0, 1);
    return output;
}
#if FORWARD_SSR_INPUTS
#include "forward_reflection_inputs.slang"
#endif
[shader("fragment")]
#if FORWARD_SSR_INPUTS
ForwardReflectionOutputs fragMain(VSOutput input)
#else
float4 fragMain(VSOutput input) : SV_Target0
#endif
{
    float2 uv = (floor(input.pos.xy) + 0.5.xx) * uCamera.renderExtent.zw;
    float4 color = float4(SampleEnvironmentBackground(uv, uCamera.inverseViewProj,
        uLighting.environmentIntensity, uLighting.environmentOrientation,
        uLighting.environmentBackground, uLighting.prefilteredMipCount,
        uLighting.environmentSunDirection, uLighting.environmentSunRadiance.rgb,
        environment, environmentSampler), 1);
#if FORWARD_SSR_INPUTS
    return EmptyForwardReflectionOutputs(color);
#else
    return color;
#endif
}
