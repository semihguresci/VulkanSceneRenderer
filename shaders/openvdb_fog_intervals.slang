#pragma once

// Matches FogUniform and the froxel injection shader's FogFrameData ABI.
struct FogFrameData
{
    CameraBuffer cameraData;
    column_major float4x4 previousViewProj;
    float4 previousPosition;
    float4 previousForward;
    uint4 grid;
    uint4 viewport;
    float4 medium;
    float4 temporal;
};

[[vk::binding(0, 1)]] StructuredBuffer<float4> currentFogFroxels;
[[vk::binding(1, 1)]] ConstantBuffer<FogFrameData> volumeFog;

struct FogRayIntervals
{
    float nearDistance;
    float farDistance;
    float originViewDepth;
    float distancePerViewDepth;
    uint2 lowColumn;
    uint2 highColumn;
    float2 columnWeight;
    uint slice;
    float sliceEnd;
    float3 source;
};

float FogRayDistance(FogRayIntervals intervals, float viewDepth) {
    return (viewDepth - intervals.originViewDepth) * intervals.distancePerViewDepth;
}

float3 LoadVolumeFogSource(uint2 column, uint slice) {
    uint index = (slice * volumeFog.grid.y + column.y) * volumeFog.grid.x + column.x;
    return currentFogFroxels[index].rgb;
}

void SelectVolumeFogSlice(inout FogRayIntervals intervals, uint slice) {
    intervals.slice = slice;
    float fraction = float(slice + 1u) / float(volumeFog.grid.z);
    intervals.sliceEnd = slice + 1u == volumeFog.grid.z ? intervals.farDistance :
        min(intervals.farDistance, FogRayDistance(intervals, volumeFog.medium.w * fraction * fraction));
    uint2 lo = intervals.lowColumn, hi = intervals.highColumn;
    float wx = intervals.columnWeight.x, wy = intervals.columnWeight.y;
    float3 low = lerp(LoadVolumeFogSource(lo, slice), LoadVolumeFogSource(uint2(hi.x, lo.y), slice), wx);
    float3 high = lerp(LoadVolumeFogSource(uint2(lo.x, hi.y), slice), LoadVolumeFogSource(hi, slice), wx);
    float3 source = lerp(low, high, wy);
    // The injection pass stores source per world unit. The ray interval is
    // already measured in world units and needs no column distance scale.
    intervals.source = all(isfinite(source)) ? max(source, 0.0.xxx) : 0.0.xxx;
}

FogRayIntervals BuildVolumeFogIntervals(float2 uv, VolumeRay ray) {
    FogRayIntervals intervals = {};
    float3 forward = volumeFog.cameraData.cameraForward.xyz;
    float cosine = dot(ray.direction, forward);
    if (!isfinite(cosine) || cosine < 1e-4 || any(volumeFog.grid.xyz == 0u) ||
        !(volumeFog.medium.x > 0.0) || !(volumeFog.medium.w > 0.0))
        return intervals;

    // OpenVDB's orthographic ray starts at its near plane. Convert the fog's
    // view-space depth from the camera plane without moving the VDB lattice.
    intervals.originViewDepth = dot(ray.origin - volumeFog.cameraData.cameraWorldPosition.xyz, forward);
    intervals.distancePerViewDepth = 1.0 / cosine;
    float fogNear = FogRayDistance(intervals, 0.0);
    float fogFar = min(ray.stop, FogRayDistance(intervals, volumeFog.medium.w));
    if (!isfinite(fogNear) || !isfinite(fogFar) || fogFar <= fogNear)
        return intervals;
    intervals.nearDistance = fogNear;
    intervals.farDistance = fogFar;

    float2 coordinate = clamp(uv * float2(volumeFog.grid.xy) - 0.5.xx, 0.0.xx,
                              float2(volumeFog.grid.xy - 1u));
    intervals.lowColumn = uint2(coordinate);
    intervals.highColumn = min(intervals.lowColumn + 1u, volumeFog.grid.xy - 1u);
    intervals.columnWeight = frac(coordinate);
    SelectVolumeFogSlice(intervals, 0u);
    return intervals;
}

void IntegrateFogVolumeInterval(inout FogRayIntervals fog, float begin, float length, float extinction, float3 source,
                                float2 uv, float3 origin, float3 direction,
                                inout VolumeTransparentLayers layers, inout float3 integrated,
                                inout float transmittance, inout bool vdbContributes) {
    float end = begin + length;
    float fogStart = max(begin, fog.nearDistance);
    float fogEnd = min(end, fog.farDistance);
    if (fogEnd <= fogStart) {
        IntegrateVolumeLayeredInterval(begin, length, extinction, source, uv, origin, direction,
                                      layers, integrated, transmittance, vdbContributes);
        return;
    }
    if (begin < fogStart)
        IntegrateVolumeLayeredInterval(begin, fogStart - begin, extinction, source, uv, origin, direction,
                                      layers, integrated, transmittance, vdbContributes);

    // Preserve a single monotonic slice cursor across primary VDB steps. A
    // sparse jump can cross several slices, but each boundary is visited once.
    float cursor = fogStart;
    bool stepHasVdb = extinction > 0.0 || any(source > 0.0.xxx);
    [loop] while (cursor < fogEnd && transmittance > 0.0) {
        [loop] while (fog.sliceEnd <= cursor && fog.slice + 1u < volumeFog.grid.z)
            SelectVolumeFogSlice(fog, fog.slice + 1u);
        float next = min(fogEnd, fog.sliceEnd);
        if (next <= cursor) break;
        bool contributes = false;
        IntegrateVolumeLayeredInterval(cursor, next - cursor, extinction + volumeFog.medium.x, source + fog.source,
                                      uv, origin, direction, layers, integrated, transmittance, contributes);
        vdbContributes = vdbContributes || (stepHasVdb && contributes);
        cursor = next;
    }
    if (fogEnd < end)
        IntegrateVolumeLayeredInterval(fogEnd, end - fogEnd, extinction, source, uv, origin, direction,
                                      layers, integrated, transmittance, vdbContributes);
}
