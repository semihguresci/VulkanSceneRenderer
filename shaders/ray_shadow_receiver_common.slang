#pragma once
#include "ray_shadow_data.slang"
#include "standard_msaa_locations.slang"

bool RayShadowHasStandardMsaa(uint policy)
{
    return HasStandardMsaaSampleLocations(policy & 0xffu);
}

float2 RayShadowStandardSampleLocation(uint samples, uint index)
{
    return StandardMsaaSampleLocation(samples, index);
}

float RayShadowReceiverDepthTolerance(float depth)
{
    return max(abs(depth) * 2.0e-6, 1.0e-12);
}

bool RayShadowResolvedSampleOffset(uint2 pixel, float depth, float4 neighbours,
                                   uint2 extent, uint policy, out float2 offset)
{
    offset = 0.5.xx;
    if (!RayShadowHasStandardMsaa(policy)) return false;
    uint samples = policy & 0xffu;
    if ((policy & 0x100u) != 0u)
    {
        offset = RayShadowStandardSampleLocation(samples, 0u);
        return true;
    }
    // On a planar receiver reverse-Z raster depth is affine in framebuffer XY.
    // The MAX resolve preserves its slope, allowing us to select its sample.
    // Both sides must agree numerically; edges/background do not prove a slope.
    if (any(pixel == 0u) || any(pixel + 1u >= extent) ||
        !all(isfinite(neighbours)) || any(neighbours <= 0.0.xxxx)) return false;
    float2 negativeSlope = depth.xx - neighbours.xz;
    float2 positiveSlope = neighbours.yw - depth.xx;
    float tolerance = RayShadowReceiverDepthTolerance(depth) * 2.0;
    if (any(abs(negativeSlope - positiveSlope) > tolerance.xx)) return false;
    float2 slope = (negativeSlope + positiveSlope) * 0.5;
    float best = -1e30;
    for (uint i = 0u; i < samples; ++i)
    {
        float2 sample = RayShadowStandardSampleLocation(samples, i);
        float projectedDepth = dot(sample - 0.5.xx, slope);
        if (projectedDepth > best)
        {
            best = projectedDepth;
            offset = sample;
        }
    }
    return true;
}

float3 RayShadowWorldAtSample(uint2 pixel, float2 offset, float depth,
                              CameraBuffer camera)
{
    float2 uv = (float2(pixel) + offset) * camera.renderExtent.zw;
    // Reverse-Z scene depth and the negative-height scene viewport.
    float4 world = mul(camera.inverseViewProj,
        float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    return world.xyz / world.w;
}

float3 RayShadowReceiverWorld(uint2 pixel, float depth, Texture2D<float> depths,
                              CameraBuffer camera, uint policy,
                              out bool reliable, out float2 offset)
{
    if (!RayShadowHasStandardMsaa(policy) || (policy & 0x100u) != 0u)
    {
        reliable = RayShadowHasStandardMsaa(policy);
        offset = reliable ? RayShadowStandardSampleLocation(policy & 0xffu, 0u) : 0.5.xx;
        return RayShadowWorldAtSample(pixel, offset, depth, camera);
    }
    uint2 extent = uint2(camera.renderExtent.xy);
    int2 p = int2(pixel), end = int2(extent) - 1;
    float4 neighbours = float4(
        depths.Load(int3(clamp(p + int2(-1, 0), int2(0), end), 0)),
        depths.Load(int3(clamp(p + int2(1, 0), int2(0), end), 0)),
        depths.Load(int3(clamp(p + int2(0, -1), int2(0), end), 0)),
        depths.Load(int3(clamp(p + int2(0, 1), int2(0), end), 0)));
    reliable = RayShadowResolvedSampleOffset(pixel, depth, neighbours, extent, policy, offset);
    return RayShadowWorldAtSample(pixel, offset, depth, camera);
}

float3 RayShadowReceiverWorld(uint2 pixel, float depth, Texture2D<float4> surfaces,
                              CameraBuffer camera, uint policy, out bool reliable)
{
    if (!RayShadowHasStandardMsaa(policy) || (policy & 0x100u) != 0u)
    {
        reliable = RayShadowHasStandardMsaa(policy);
        float2 offset = reliable ? RayShadowStandardSampleLocation(policy & 0xffu, 0u) : 0.5.xx;
        return RayShadowWorldAtSample(pixel, offset, depth, camera);
    }
    uint2 extent = uint2(camera.renderExtent.xy);
    int2 p = int2(pixel), end = int2(extent) - 1;
    float4 neighbours = float4(
        surfaces.Load(int3(clamp(p + int2(-1, 0), int2(0), end), 0)).w,
        surfaces.Load(int3(clamp(p + int2(1, 0), int2(0), end), 0)).w,
        surfaces.Load(int3(clamp(p + int2(0, -1), int2(0), end), 0)).w,
        surfaces.Load(int3(clamp(p + int2(0, 1), int2(0), end), 0)).w);
    float2 offset;
    reliable = RayShadowResolvedSampleOffset(pixel, depth, neighbours, extent, policy, offset);
    return RayShadowWorldAtSample(pixel, offset, depth, camera);
}

float RayShadowReceiverPlaneTolerance(float3 world, CameraBuffer camera)
{
    float scale = max(max(max(abs(world.x), abs(world.y)), abs(world.z)),
                      length(world - camera.cameraWorldPosition.xyz));
    return max(1e-6, scale * 2e-6);
}
