// Clustered light cull.
// One workgroup per screen tile and depth slice. Each group builds a compact
// light list for a 16x16xZ screen-space cluster.

#include "lighting_structs.slang"
#include "brdf_common.slang"
#include "push_constants_common.slang"

[[vk::push_constant]]
ConstantBuffer<TileCullPushConstants> pc;

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
#ifdef DEFERRED_MSAA_GBUFFER
[[vk::binding(1, 0)]] Texture2DMS<float> gDepthTexture;
#else
[[vk::binding(1, 0)]] Texture2D<float>             gDepthTexture;
#endif
[[vk::binding(0, 1)]] StructuredBuffer<PointLightData> uLights;
[[vk::binding(0, 2)]] RWStructuredBuffer<TileLightGrid> uTileGrid;
[[vk::binding(1, 2)]] RWStructuredBuffer<uint>          uLightIndexList;
[[vk::binding(2, 2)]] RWStructuredBuffer<uint>          uLightStats;

groupshared uint sharedVisiblePixelCount;
groupshared uint sharedLightCount;
groupshared uint sharedGlobalOffset;

bool SphereIntersectsAabb(float3 center, float radius, float3 aabbMin, float3 aabbMax)
{
    float3 closest = clamp(center, aabbMin, aabbMax);
    float3 diff = center - closest;
    return dot(diff, diff) <= radius * radius;
}

[shader("compute")]
[numthreads(TILE_SIZE, TILE_SIZE, 1)]
void computeMain(
    uint3 groupId    : SV_GroupID,
    uint3 localId    : SV_GroupThreadID,
    uint  localIndex : SV_GroupIndex)
{
    uint tileX = groupId.x;
    uint tileY = groupId.y;
    uint sliceZ = groupId.z;

    uint screenWidth = 0u;
    uint screenHeight = 0u;
#ifdef DEFERRED_MSAA_GBUFFER
    uint sampleCount;
    gDepthTexture.GetDimensions(screenWidth, screenHeight, sampleCount);
#else
    gDepthTexture.GetDimensions(screenWidth, screenHeight);
#endif

    uint safeDepthSliceCount = max(pc.depthSliceCount, 1u);
    if (pc.tileCountX == 0u || pc.tileCountY == 0u ||
        tileX >= pc.tileCountX || tileY >= pc.tileCountY ||
        sliceZ >= safeDepthSliceCount)
    {
        return;
    }

    uint clusterIndex =
        (sliceZ * pc.tileCountY + tileY) * pc.tileCountX + tileX;

    if (localIndex == 0)
    {
        sharedVisiblePixelCount = 0u;
        sharedLightCount = 0u;
        sharedGlobalOffset = clusterIndex * MAX_LIGHTS_PER_TILE;
        uTileGrid[clusterIndex].offset = sharedGlobalOffset;
        uTileGrid[clusterIndex].count = 0u;
        if (clusterIndex == 0u)
        {
            uLightStats[3] = pc.totalLights;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (pc.totalLights == 0u)
    {
        return;
    }

    uint2 pixel = uint2(tileX * TILE_SIZE + localId.x,
                        tileY * TILE_SIZE + localId.y);

    if (pixel.x < screenWidth && pixel.y < screenHeight)
    {
#ifdef DEFERRED_MSAA_GBUFFER
        // Count a pixel once if any occupied depth sample lies in this slice.
        // A MAX-resolved depth can hide samples in farther clusters.
        [loop] for (uint sampleIndex = 0u; sampleIndex < sampleCount; ++sampleIndex)
        {
            float depth = gDepthTexture.Load(int2(pixel), sampleIndex);
            if (isfinite(depth) && depth > 0.0 && depth <= 1.0 &&
                DepthToClusterSlice(depth, pc.cameraNear, pc.cameraFar,
                                    safeDepthSliceCount) == sliceZ)
            {
                uint ignored;
                InterlockedAdd(sharedVisiblePixelCount, 1u, ignored);
                break;
            }
        }
#else
        // G-buffer depth is a per-pixel classification input here; using Load
        // avoids filtering depth across geometry edges into the wrong cluster.
        float depth = gDepthTexture.Load(int3(pixel, 0));
        if (isfinite(depth) && depth > 0.0 && depth <= 1.0 &&
            DepthToClusterSlice(depth, pc.cameraNear, pc.cameraFar,
                                safeDepthSliceCount) == sliceZ)
        {
            uint ignored;
            InterlockedAdd(sharedVisiblePixelCount, 1u, ignored);
        }
#endif
    }
    GroupMemoryBarrierWithGroupSync();

    if (sharedVisiblePixelCount == 0u)
    {
        // No geometry from this depth slice touched the tile. Leave the light
        // list empty so deferred lighting can skip the cluster entirely.
        return;
    }

    // Scene framebuffer UV uses +Y down, but scene NDC uses +Y up because
    // graphics passes use a negative-height viewport. Build tile bounds in NDC.
    float tileLeft =
        float(tileX * TILE_SIZE) / float(max(screenWidth, 1u)) * 2.0 - 1.0;
    float tileRight =
        float(min((tileX + 1u) * TILE_SIZE, screenWidth)) /
            float(max(screenWidth, 1u)) * 2.0 - 1.0;
    float tileTop =
        -(float(tileY * TILE_SIZE) / float(max(screenHeight, 1u)) * 2.0 - 1.0);
    float tileBottom =
        -(float(min((tileY + 1u) * TILE_SIZE, screenHeight)) /
              float(max(screenHeight, 1u)) * 2.0 - 1.0);

    float sliceNearDepth = ClusterSliceBoundaryDepth(
        sliceZ, pc.cameraNear, pc.cameraFar, safeDepthSliceCount);
    float sliceFarDepth = ClusterSliceBoundaryDepth(
        sliceZ + 1u, pc.cameraNear, pc.cameraFar, safeDepthSliceCount);

    float4 corners[8];
    corners[0] = float4(tileLeft,  tileTop,    sliceNearDepth, 1.0);
    corners[1] = float4(tileRight, tileTop,    sliceNearDepth, 1.0);
    corners[2] = float4(tileLeft,  tileBottom, sliceNearDepth, 1.0);
    corners[3] = float4(tileRight, tileBottom, sliceNearDepth, 1.0);
    corners[4] = float4(tileLeft,  tileTop,    sliceFarDepth, 1.0);
    corners[5] = float4(tileRight, tileTop,    sliceFarDepth, 1.0);
    corners[6] = float4(tileLeft,  tileBottom, sliceFarDepth, 1.0);
    corners[7] = float4(tileRight, tileBottom, sliceFarDepth, 1.0);

    float3 worldCorners[8];
    bool clusterAabbValid = true;
    for (int c = 0; c < 8; ++c)
    {
        float3 worldCorner = 0.0.xxx;
        bool cornerValid = TryReconstructWorldPositionFromClip(
            corners[c], uCamera.inverseViewProj, worldCorner);
        worldCorners[c] = worldCorner;
        clusterAabbValid = clusterAabbValid && cornerValid;
    }

    float3 aabbMin = float3(-1.0e20, -1.0e20, -1.0e20);
    float3 aabbMax = float3(1.0e20, 1.0e20, 1.0e20);
    if (clusterAabbValid)
    {
        aabbMin = worldCorners[0];
        aabbMax = worldCorners[0];
        for (int c = 1; c < 8; ++c)
        {
            aabbMin = min(aabbMin, worldCorners[c]);
            aabbMax = max(aabbMax, worldCorners[c]);
        }
    }

    uint threadsPerCluster = TILE_SIZE * TILE_SIZE;
    for (uint i = localIndex; i < pc.totalLights; i += threadsPerCluster)
    {
        // AABB/sphere is conservative but cheap. The small radius inflation
        // avoids dropping lights near cluster boundaries after depth slicing.
        if (!PointLightHasRenderableIntensity(uLights[i]))
        {
            continue;
        }
        float3 lightPos = uLights[i].positionRadius.xyz;
        float lightRange = uLights[i].positionRadius.w;
        if (!all(isfinite(lightPos)) || !isfinite(lightRange) ||
            lightRange < UNBOUNDED_POINT_LIGHT_RANGE)
        {
            continue;
        }
        bool unboundedLight =
            lightRange == UNBOUNDED_POINT_LIGHT_RANGE;
        float lightRadius = lightRange * 1.03;

        if (unboundedLight || !clusterAabbValid ||
            SphereIntersectsAabb(lightPos, lightRadius, aabbMin, aabbMax))
        {
            uint idx;
            InterlockedAdd(sharedLightCount, 1u, idx);
            if (idx < MAX_LIGHTS_PER_TILE)
            {
                uLightIndexList[sharedGlobalOffset + idx] = i;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint lightCount = min(sharedLightCount, MAX_LIGHTS_PER_TILE);
    if (localIndex == 0)
    {
        uTileGrid[clusterIndex].count = lightCount;
        uint dropped = sharedLightCount > MAX_LIGHTS_PER_TILE
                           ? sharedLightCount - MAX_LIGHTS_PER_TILE
                           : 0u;
        uint ignored;
        InterlockedMax(uLightStats[0], lightCount, ignored);
        InterlockedAdd(uLightStats[1], dropped, ignored);
        InterlockedAdd(uLightStats[2], 1u, ignored);
    }
    GroupMemoryBarrierWithGroupSync();

}
