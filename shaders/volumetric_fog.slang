#include "brdf_common.slang"
#include "lighting_structs.slang"
#include "oit_common.slang"

#if defined(FOG_INJECT)
#define injectFog computeMain
#elif defined(FOG_INTEGRATE)
#define integrateFog computeMain
#elif defined(FOG_COMPOSITE)
#define compositeFog computeMain
#elif defined(FOG_COMPOSITE_MSAA)
#define compositeFogMsaa computeMain
#endif

struct FogFrameData
{
    CameraBuffer cameraData;
    column_major float4x4 previousViewProj;
    float4 previousPosition;
    float4 previousForward;
    uint4 grid;       // x, y, z slice counts, frame ordinal
    uint4 viewport;   // width, height, display mode, local light limit
    float4 medium;    // extinction, albedo, HG g, view-space distance limit
    float4 temporal;  // history blend, near plane, orthographic, transparent OIT active
};

[[vk::binding(0, 0)]] ConstantBuffer<FogFrameData> fog;
[[vk::binding(1, 0)]] Texture2D<float> sceneDepth;
[[vk::binding(2, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> sceneColor;
[[vk::binding(3, 0)]] StructuredBuffer<float4> previousFroxels;
[[vk::binding(4, 0)]] RWStructuredBuffer<float4> currentFroxels;
[[vk::binding(5, 0)]] RWStructuredBuffer<float4> cumulativeFroxels;
[[vk::binding(6, 0)]] [[vk::image_format("r32ui")]] RWTexture2D<uint> oitHeads;
[[vk::binding(7, 0)]] RWStructuredBuffer<TransparentNode> oitNodes;
[[vk::binding(8, 0)]] ConstantBuffer<OitMetadataBuffer> oitMetadata;
[[vk::binding(0, 1)]] ConstantBuffer<LightingBuffer> lighting;
[[vk::binding(1, 1)]] StructuredBuffer<PointLightData> pointLights;
[[vk::binding(2, 1)]] StructuredBuffer<AreaLightData> areaLights;

#if defined(FOG_COMPOSITE_MSAA)
#include "standard_msaa_locations.slang"
[[vk::binding(14, 0)]] Texture2DMS<float> opaqueDepthSamples;
#if defined(VOLUMETRIC_FOG_LAYERED_SAMPLES)
[[vk::binding(15, 0)]] Texture2DArray<float4> opaqueColorSamples;
#else
[[vk::binding(15, 0)]] Texture2DMS<float4> opaqueColorSamples;
#endif
#endif

#define OIT_SELECTION_NODES oitNodes
#include "oit_select_common.slang"
#undef OIT_SELECTION_NODES

static const uint kFogTransmittance = 3u;
static const uint kFogScattering = 4u;
static const uint kFogFroxels = 5u;

// Reuse the same raster-atlas visibility as the sparse-volume route. These
// helpers avoid surface-normal bias and use a four-tap reverse-Z comparison.
#define camera fog.cameraData
#include "openvdb_geometry_shadow.slang"
#undef camera
#include "volume_area_light_common.slang"

uint FroxelIndex(uint3 coordinate)
{
    return (coordinate.z * fog.grid.y + coordinate.y) * fog.grid.x + coordinate.x;
}

float FogSliceDepth(float z)
{
    float t = z / float(fog.grid.z);
    return fog.medium.w * t * t;
}

float FogSliceCoordinate(float depth)
{
    return sqrt(saturate(depth / fog.medium.w)) * float(fog.grid.z);
}

struct FogRay
{
    float3 origin;
    float3 direction;
    float distancePerViewDepth;
};

bool MakeFogRay(float2 uv, out FogRay ray)
{
    ray.origin = fog.cameraData.cameraWorldPosition.xyz;
    ray.direction = fog.cameraData.cameraForward.xyz;
    ray.distancePerViewDepth = 1.0;
    float3 nearPoint, middlePoint;
    if (!TryReconstructWorldPosition(uv, 1.0, fog.cameraData.inverseViewProj, nearPoint) ||
        !TryReconstructWorldPosition(uv, 0.5, fog.cameraData.inverseViewProj, middlePoint)) return false;
    ray.direction = SafeNormalize(middlePoint - nearPoint, ray.direction);
    float cosine = dot(ray.direction, fog.cameraData.cameraForward.xyz);
    if (!isfinite(cosine) || cosine < 1e-4) return false;
    ray.distancePerViewDepth = 1.0 / cosine;
    if (fog.temporal.z > 0.5)
        ray.origin = nearPoint - ray.direction * (fog.temporal.y * ray.distancePerViewDepth);
    return all(isfinite(ray.origin));
}

float FogPhase(float cosine)
{
    float g = fog.medium.z;
    float denominator = max(1.0 + g * g - 2.0 * g * clamp(cosine, -1.0, 1.0), 1e-4);
    return 0.07957747155 * (1.0 - g * g) * rsqrt(denominator) / denominator;
}

float3 FogAreaRadiance(float3 position, float3 viewRay)
{
    float3 result = 0.0.xxx;
    // Keep the quadrature budget proportional to the punctual-light budget.
    uint count = min(lighting.areaLightCount,
        min(VOLUME_MAX_AREA_LIGHTS, fog.viewport.w / VOLUME_AREA_LIGHT_SAMPLES));
    [loop] for (uint index = 0u; index < count; ++index)
    {
        AreaLightData light = areaLights[index];
        if (!AreaLightHasRenderableRadiance(light) || !all(isfinite(light.positionRange)) ||
            !all(isfinite(light.directionType)) || !all(isfinite(light.tangentHalfSize)) ||
            !all(isfinite(light.bitangentHalfSize))) continue;
        AreaLightFrame frame = BuildAreaLightFrame(light);
        if (!isfinite(frame.area) || frame.area <= 0.0) continue;
        float solidAngle = 0.0;
        float phaseMass = 0.0;
        [unroll] for (uint sample = 0u; sample < VOLUME_AREA_LIGHT_SAMPLES; ++sample)
        {
            float3 samplePosition = VolumeAreaSamplePosition(frame, sample);
            float3 towardLight;
            float weight = AreaLightPositionContributionWeight(light, frame, position, samplePosition,
                1.0 / float(VOLUME_AREA_LIGHT_SAMPLES), towardLight);
            if (!isfinite(weight) || weight <= 0.0) continue;
            solidAngle += weight;
            phaseMass += weight * FogPhase(dot(towardLight, viewRay));
        }
        if (!isfinite(solidAngle) || solidAngle <= 0.0 || !isfinite(phaseMass)) continue;
        // A planar emitter subtends at most a hemisphere. Bound unresolved
        // near-field quadrature and the integral of the normalized phase.
        phaseMass = saturate(phaseMass * min(1.0, (2.0 * PI) / solidAngle));
        float3 radiance = max(light.colorIntensity.rgb, 0.0.xxx) * max(light.colorIntensity.a, 0.0);
        result += radiance * phaseMass * VolumeAreaGeometryVisibility(position, index, light, frame);
    }
    return result;
}

float3 IncidentFogRadiance(float3 position, float3 viewRay)
{
    float3 lightDirection = SafeNormalize(-lighting.directionalDirection.xyz, float3(0.0, 1.0, 0.0));
    float3 directional = max(lighting.directionalColorIntensity.rgb, 0.0.xxx) *
                         max(lighting.directionalColorIntensity.a, 0.0);
    float3 radiance = 0.0.xxx;
    if (any(directional > 0.0.xxx))
        radiance += directional * FogPhase(dot(lightDirection, viewRay)) * VolumeDirectionalGeometryVisibility(position);

    uint lightCount = min(lighting.pointLightCount, fog.viewport.w);
    for (uint index = 0u; index < lightCount; ++index)
    {
        PointLightData light = pointLights[index];
        if (!PointLightHasRenderableIntensity(light)) continue;
        float3 delta = light.positionRadius.xyz - position;
        float distanceSq = dot(delta, delta);
        if (!isfinite(distanceSq) || distanceSq <= 1e-8 ||
            (PointLightHasFiniteRange(light.positionRadius.w) && distanceSq >= light.positionRadius.w * light.positionRadius.w))
            continue;
        float3 towardLight = delta * rsqrt(distanceSq);
        float attenuation = PointLightAttenuation(distanceSq, light.positionRadius.w) * LocalLightAngularIntensity(light, towardLight);
        if (!(attenuation > 0.0)) continue;
        float3 energy = max(light.colorIntensity.rgb, 0.0.xxx) * light.colorIntensity.a;
        radiance += energy * attenuation * FogPhase(dot(towardLight, viewRay)) * VolumeLocalGeometryVisibility(position, index, light);
    }
    radiance += FogAreaRadiance(position, viewRay);
    return all(isfinite(radiance)) ? radiance : 0.0.xxx;
}

float FogSampleOffset(uint3 coordinate)
{
    if (fog.temporal.x == 0.0) return 0.5;
    uint seed = FroxelIndex(coordinate) ^ (fog.grid.w * 0x9e3779b9u);
    seed = (seed ^ (seed >> 16u)) * 0x7feb352du;
    seed = (seed ^ (seed >> 15u)) * 0x846ca68bu;
    seed ^= seed >> 16u;
    return 0.2 + 0.6 * float(seed & 65535u) / 65535.0;
}

bool PreviousFogSample(float3 position, out float4 previous)
{
    previous = 0.0.xxxx;
    float4 clip = mul(fog.previousViewProj, float4(position, 1.0));
    if (!all(isfinite(clip)) || clip.w <= 1e-6) return false;
    float2 ndc = clip.xy / clip.w;
    float depth = dot(position - fog.previousPosition.xyz, fog.previousForward.xyz);
    if (any(abs(ndc) >= 1.0.xx) || depth <= 0.0 || depth >= fog.medium.w) return false;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float3 coordinate = clamp(float3(uv * float2(fog.grid.xy), FogSliceCoordinate(depth)) - 0.5.xxx,
                              0.0.xxx, float3(fog.grid.xyz - 1u));
    uint3 lo = uint3(coordinate);
    uint3 hi = min(lo + 1u, fog.grid.xyz - 1u);
    float3 w = frac(coordinate);
    float4 row0 = lerp(previousFroxels[FroxelIndex(uint3(lo.x, lo.y, lo.z))],
                       previousFroxels[FroxelIndex(uint3(hi.x, lo.y, lo.z))], w.x);
    float4 row1 = lerp(previousFroxels[FroxelIndex(uint3(lo.x, hi.y, lo.z))],
                       previousFroxels[FroxelIndex(uint3(hi.x, hi.y, lo.z))], w.x);
    float4 row2 = lerp(previousFroxels[FroxelIndex(uint3(lo.x, lo.y, hi.z))],
                       previousFroxels[FroxelIndex(uint3(hi.x, lo.y, hi.z))], w.x);
    float4 row3 = lerp(previousFroxels[FroxelIndex(uint3(lo.x, hi.y, hi.z))],
                       previousFroxels[FroxelIndex(uint3(hi.x, hi.y, hi.z))], w.x);
    previous = lerp(lerp(row0, row1, w.y), lerp(row2, row3, w.y), w.z);
    return all(isfinite(previous));
}

[shader("compute")]
[numthreads(4, 4, 4)]
void injectFog(uint3 id : SV_DispatchThreadID)
{
    if (any(id >= fog.grid.xyz)) return;
    FogRay ray;
    float4 cell = 0.0.xxxx;
    if (MakeFogRay((float2(id.xy) + 0.5.xx) / float2(fog.grid.xy), ray))
    {
        float depth = FogSliceDepth(float(id.z) + FogSampleOffset(id));
        float3 position = ray.origin + ray.direction * (depth * ray.distancePerViewDepth);
        float3 source = IncidentFogRadiance(position, ray.direction) * (fog.medium.x * fog.medium.y);
        float4 previous;
        if (fog.temporal.x > 0.0 && PreviousFogSample(position, previous))
        {
            // A lit history sample across a moving shadow edge is rejected
            // before it can linger. Small variations still average over time.
            float3 peak = max(max(source, previous.rgb), 0.003.xxx);
            float3 relative = abs(source - previous.rgb) / peak;
            float rejection = smoothstep(0.16, 0.55, max(relative.x, max(relative.y, relative.z)));
            source = lerp(source, previous.rgb, fog.temporal.x * (1.0 - rejection));
        }
        // Keep the source per world-space unit for reprojection, together with
        // the column ray's conversion from view depth to world distance.
        cell = float4(source, ray.distancePerViewDepth);
    }
    currentFroxels[FroxelIndex(id)] = cell;
}

float4 AdvanceFog(float4 accumulated, float4 cell, float viewStep)
{
    float stepLength = viewStep * cell.w;
    float opticalDepth = fog.medium.x * stepLength;
    float stepTransmittance = exp(-opticalDepth);
    float integratedLength = opticalDepth < 0.001 ? stepLength * (1.0 - 0.5 * opticalDepth) :
        (1.0 - stepTransmittance) / fog.medium.x;
    accumulated.rgb += accumulated.a * cell.rgb * integratedLength;
    accumulated.a *= stepTransmittance;
    return accumulated;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void integrateFog(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= fog.grid.xy)) return;
    float4 accumulated = float4(0.0, 0.0, 0.0, 1.0);
    for (uint z = 0; z < fog.grid.z; ++z)
    {
        uint index = FroxelIndex(uint3(id.xy, z));
        float viewStep = FogSliceDepth(float(z + 1u)) - FogSliceDepth(float(z));
        accumulated = AdvanceFog(accumulated, currentFroxels[index], viewStep);
        cumulativeFroxels[index] = accumulated;
    }
}

float FogOpacity(float opticalDepth, float transmittance)
{
    // Retain small optical depths when 1 - exp(-x) loses precision.
    return opticalDepth < 0.01 ? opticalDepth * (1.0 - opticalDepth * (0.5 - opticalDepth / 6.0)) :
        1.0 - transmittance;
}

float4 PartialFog(uint2 coordinate, uint z, float viewDepth, float viewStep)
{
    float4 accumulated = float4(0.0, 0.0, 0.0, 1.0);
    if (z > 0u) accumulated = cumulativeFroxels[FroxelIndex(uint3(coordinate, z - 1u))];
    float4 cell = currentFroxels[FroxelIndex(uint3(coordinate, z))];
    accumulated = AdvanceFog(accumulated, cell, viewStep);
    accumulated.a = FogOpacity(fog.medium.x * viewDepth * cell.w, accumulated.a);
    return accumulated;
}

float FogViewDepth(float2 uv, float depth)
{
    float3 position;
    if (depth > 0.0 && depth <= 1.0 && TryReconstructWorldPosition(uv, depth, fog.cameraData.inverseViewProj, position))
        return clamp(dot(position - fog.cameraData.cameraWorldPosition.xyz, fog.cameraData.cameraForward.xyz),
                     0.0, fog.medium.w);
    return fog.medium.w;
}

struct FogColumns
{
    uint2 lo;
    uint2 hi;
    float4 weights;
};

float LoadFogOpaqueDepth(uint2 pixel, uint sampleIndex)
{
#if defined(FOG_COMPOSITE_MSAA)
    return opaqueDepthSamples.Load(int2(pixel), int(sampleIndex));
#else
    return sceneDepth.Load(int3(pixel, 0));
#endif
}

float FogColumnDepth(uint2 column, uint sampleIndex)
{
    float2 center = (float2(column) + 0.5.xx) * float2(fog.viewport.xy) / float2(fog.grid.xy);
    uint2 pixel = min(uint2(center), fog.viewport.xy - 1u);
    float depth = LoadFogOpaqueDepth(pixel, sampleIndex);
    if (!(depth > 0.0 && depth <= 1.0)) return fog.medium.w;

    float viewDepth;
    if (fog.temporal.z > 0.5)
    {
        // Orthographic reverse-Z varies linearly with view depth and is 1 at the near plane.
        float depthPerViewUnit = -dot(fog.cameraData.viewProj[2].xyz, fog.cameraData.cameraForward.xyz);
        viewDepth = fog.temporal.y + (1.0 - depth) / depthPerViewUnit;
    }
    else
    {
        // Perspective clip W is view depth. The fourth inverse VP row gives its reciprocal
        // from NDC Z alone, including for infinite-far glTF lenses. Jitter only moves XY.
        float2 inverseDepth = fog.cameraData.inverseViewProj[3].zw;
        viewDepth = 1.0 / mad(depth, inverseDepth.x, inverseDepth.y);
    }
    return isfinite(viewDepth) && viewDepth >= 0.0 ? min(viewDepth, fog.medium.w) : fog.medium.w;
}

float4 FogOpaqueWeights(FogColumns columns, float viewDepth, uint sampleIndex)
{
    uint slice = min(uint(FogSliceCoordinate(viewDepth)), fog.grid.z - 1u);
    float sliceThickness = FogSliceDepth(float(slice + 1u)) - FogSliceDepth(float(slice));
    float4 depths = float4(FogColumnDepth(columns.lo, sampleIndex),
                           FogColumnDepth(uint2(columns.hi.x, columns.lo.y), sampleIndex),
                           FogColumnDepth(uint2(columns.lo.x, columns.hi.y), sampleIndex),
                           FogColumnDepth(columns.hi, sampleIndex));
    // Keep within-slice filtering and reject depths separated by two or
    // more slices' worth of distance. At sub-froxel geometry with no
    // compatible tap, still integrate to the pixel's exact stop depth.
    float4 weights = columns.weights * (1.0.xxxx -
        smoothstep(sliceThickness, 2.0 * sliceThickness, abs(depths - viewDepth)));
    float total = dot(weights, 1.0.xxxx);
    return total > 1e-5 ? weights / total : columns.weights;
}

float3 FroxelGridColor(float2 uv, float viewDepth)
{
    float2 gridPosition = uv * float2(fog.grid.xy);
    float2 edgePixels = abs(gridPosition - round(gridPosition)) *
        float2(fog.viewport.xy) / float2(fog.grid.xy);
    float edge = 1.0 - smoothstep(0.35, 1.15, min(edgePixels.x, edgePixels.y));
    uint slice = min(uint(FogSliceCoordinate(viewDepth)), fog.grid.z - 1u);
    float sliceFraction = float(slice) / float(fog.grid.z - 1u);
    float3 band = lerp(float3(0.035, 0.12, 0.24), float3(0.36, 0.16, 0.035), sliceFraction);
    band *= (slice & 1u) == 0u ? 0.7 : 1.0;
    return lerp(band, float3(0.05, 0.65, 0.85), edge);
}

float3 FoggedColor(float3 source, float viewDepth, float distancePerViewDepth,
                  FogColumns columns, float4 weights)
{
    float opticalDepth = fog.medium.x * viewDepth * distancePerViewDepth;
    float transmittance = exp(-opticalDepth);
    if (fog.viewport.z == kFogTransmittance) return transmittance.xxx;
    uint z = min(uint(FogSliceCoordinate(viewDepth)), fog.grid.z - 1u);
    float partialStep = max(viewDepth - FogSliceDepth(float(z)), 0.0);
    uint2 lo = columns.lo, hi = columns.hi;
    float4 integrated = PartialFog(lo, z, viewDepth, partialStep) * weights.x +
        PartialFog(uint2(hi.x, lo.y), z, viewDepth, partialStep) * weights.y +
        PartialFog(uint2(lo.x, hi.y), z, viewDepth, partialStep) * weights.z +
        PartialFog(hi, z, viewDepth, partialStep) * weights.w;
    float3 scatter = integrated.rgb;
    // Rescale the sampled scattering profile by the pixel ray's opacity.
    // This anchors uniform lighting to Beer-Lambert without another march.
    if (fog.temporal.z <= 0.5 && integrated.a > 0.0)
        scatter *= FogOpacity(opticalDepth, transmittance) / integrated.a;
    return fog.viewport.z == kFogScattering ? scatter : source * transmittance + scatter;
}

FogColumns FogColumnsAt(float2 uv)
{
    float2 coordinate = clamp(uv * float2(fog.grid.xy) - 0.5.xx, 0.0.xx, float2(fog.grid.xy - 1u));
    FogColumns columns;
    columns.lo = uint2(coordinate);
    columns.hi = min(columns.lo + 1u, fog.grid.xy - 1u);
    float2 weight = frac(coordinate);
    float2 remaining = 1.0.xx - weight;
    columns.weights = float4(remaining.x * remaining.y, weight.x * remaining.y,
                             remaining.x * weight.y, weight.x * weight.y);
    return columns;
}

float3 FogOpaqueColor(float3 source, float2 uv, float viewDepth, FogRay ray,
                     FogColumns columns, uint sampleIndex)
{
    if (fog.viewport.z == kFogFroxels)
        return FroxelGridColor(uv, viewDepth);
    float4 weights = fog.viewport.z == kFogTransmittance ? columns.weights :
        FogOpaqueWeights(columns, viewDepth, sampleIndex);
    return FoggedColor(source, viewDepth, ray.distancePerViewDepth, columns, weights);
}

float3 FogTransparentColor(TransparentNode node, float2 uv, FogRay ray, FogColumns columns)
{
    float nodeDepth = FogViewDepth(uv, node.depth);
    // Opaque depths do not identify a surface in the transparent list.
    // Keep this layer's own depth and the unmodified spatial weights.
    return fog.viewport.z == kFogFroxels ? FroxelGridColor(uv, nodeDepth) :
        FoggedColor(OitNodeLinearColor(node), nodeDepth, ray.distancePerViewDepth, columns, columns.weights);
}

#if !defined(FOG_COMPOSITE_MSAA)
[shader("compute")]
[numthreads(8, 8, 1)]
void compositeFog(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= fog.viewport.xy)) return;
    float2 uv = (float2(id.xy) + 0.5.xx) / float2(fog.viewport.xy);
    FogRay ray;
    if (!MakeFogRay(uv, ray)) return;
    FogColumns columns = FogColumnsAt(uv);
    float4 source = sceneColor[id.xy];
    float viewDepth = FogViewDepth(uv, LoadFogOpaqueDepth(id.xy, 0u));
    source.rgb = FogOpaqueColor(source.rgb, uv, viewDepth, ray, columns, 0u);
    sceneColor[id.xy] = source;

    if (fog.temporal.w == 0.0 || id.x >= oitMetadata.viewportWidth || id.y >= oitMetadata.viewportHeight)
        return;

    // Shade the same depth-sorted nodes the color resolve will composite.
    OitSortedNodes selected = SelectNearestOitNodes(oitHeads[id.xy], oitMetadata.nodeCapacity, true);
    [loop] for (uint i = 0u; i < selected.count; ++i)
    {
        uint index = selected.indices[i];
        TransparentNode node = oitNodes[index];
        float3 fogged = FogTransparentColor(node, uv, ray, columns);
        node.color.rgb = OitNodeUsesSrgb(node) ? OitEncodeSrgb(fogged) : fogged;
        oitNodes[index].color = node.color;
        oitNodes[index].fogSortRank = i + 1u;
    }
}
#else
float3 CompositeFogAuthoredColor(float3 opaque, OitSortedNodes selected, float2 uv,
                                 FogRay ray, FogColumns columns)
{
    float3 blended = all(isfinite(opaque)) ? opaque : 0.0.xxx;
    bool encoded = false;
    [loop] for (uint i = selected.count; i > 0u; --i)
    {
        const TransparentNode node = oitNodes[selected.indices[i - 1u]];
        const bool nextEncoded = OitNodeUsesSrgb(node);
        if (encoded != nextEncoded)
            blended = nextEncoded ? OitEncodeSrgb(blended) : OitDecodeSrgb(blended);
        encoded = nextEncoded;
        const float3 fogged = FogTransparentColor(node, uv, ray, columns);
        const float3 color = all(isfinite(fogged)) ? fogged : 0.0.xxx;
        const float alpha = isfinite(node.color.a) ? saturate(node.color.a) : 0.0;
        blended = lerp(blended, encoded ? OitEncodeSrgb(color) : color, alpha);
    }
    return encoded ? OitDecodeSrgb(blended) : blended;
}

float3 CompositeFogSample(uint2 pixel, uint samples, uint sampleIndex, uint head)
{
#if defined(VOLUMETRIC_FOG_LAYERED_SAMPLES)
    float3 opaque = opaqueColorSamples.Load(int4(pixel, sampleIndex, 0)).rgb;
#else
    float3 opaque = opaqueColorSamples.Load(int2(pixel), int(sampleIndex)).rgb;
#endif
    float2 uv = (float2(pixel) + StandardMsaaSampleLocation(samples, sampleIndex)) / float2(fog.viewport.xy);
    FogRay ray;
    if (!MakeFogRay(uv, ray)) return opaque;
    FogColumns columns = FogColumnsAt(uv);
    float viewDepth = FogViewDepth(uv, LoadFogOpaqueDepth(pixel, sampleIndex));
    opaque = FogOpaqueColor(opaque, uv, viewDepth, ray, columns, sampleIndex);

    // Shade the current sample's sorted layers in registers. Leaving the shared
    // list intact also leaves the transparent draw telemetry intact.
    OitSortedNodes selected = SelectNearestOitNodes(head, oitMetadata.nodeCapacity, true, OitSampleFlags(sampleIndex));
    float3 accumulated = 0.0.xxx;
    float revealage = 1.0;
    [loop] for (uint i = 0u; i < selected.count; ++i)
    {
        TransparentNode node = oitNodes[selected.indices[i]];
        if (OitNodeUsesSrgb(node))
            return CompositeFogAuthoredColor(opaque, selected, uv, ray, columns);
        float alpha = isfinite(node.color.a) ? saturate(node.color.a) : 0.0;
        float3 fogged = FogTransparentColor(node, uv, ray, columns);
        accumulated += revealage * alpha * (all(isfinite(fogged)) ? fogged : 0.0.xxx);
        revealage *= 1.0 - alpha;
    }
    return accumulated + revealage * (all(isfinite(opaque)) ? opaque : 0.0.xxx);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void compositeFogMsaa(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= fog.viewport.xy)) return;
    uint width, height, samples;
    opaqueColorSamples.GetDimensions(width, height, samples);
    if (id.x >= width || id.y >= height || !HasStandardMsaaSampleLocations(samples)) return;

    uint head = INVALID_NODE_INDEX;
    if (fog.temporal.w != 0.0 && id.x < oitMetadata.viewportWidth && id.y < oitMetadata.viewportHeight)
        head = oitHeads[id.xy];
    float3 resolved = 0.0.xxx;
    [loop] for (uint sampleIndex = 0u; sampleIndex < samples; ++sampleIndex)
        resolved += CompositeFogSample(id.xy, samples, sampleIndex, head);
    float alpha = sceneColor[id.xy].a;
    sceneColor[id.xy] = float4(clamp(resolved / float(samples), -65504.0.xxx, 65504.0.xxx), alpha);
}
#endif
