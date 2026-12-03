#pragma once

// Inline-ray-query variant only. Keep the existing frame and diagnostic
// layouts shared by the independent reference integrators.
struct RestirFrameData
{
    column_major float4x4 previousViewProjection;
    uint4 offsetsMode; // previous record offset, current offset, mode, history valid
    uint4 settings; // submission sequence, local proposals, temporal M cap, spatial neighbors
};
struct RestirReservoir
{
    float4 positionWeight; // world sample position, normalized reservoir weight W
    float4 normalDepth; // oriented shading normal, primary ray depth
    uint4 selected; // light index, represented proposal count, material index, instance index
};
[[vk::binding(0, 3)]] ConstantBuffer<RestirFrameData> restirFrame;
[[vk::binding(1, 3)]] RWStructuredBuffer<RestirReservoir> restirReservoirs;
[[vk::binding(2, 3)]] RWStructuredBuffer<uint4> restirDiagnostics;

struct RestirPoint
{
    float3 direction;
    float distance;
    float3 contribution;
    float target;
};

struct RestirWorking
{
    RestirPoint point;
    float weightSum;
    uint index;
    uint proposals;
};

bool PtRestirEligible(PtHit hit, PtMaterial material, uint pointCount)
{
    if (pointCount == 0u || hit.hit == 0u || hit.ground != 0u ||
        material.unlit != 0u || material.volume != 0u ||
        any(material.transmission > 0.0.xxx) || any(material.diffuseTransmission > 0.0.xxx))
        return false;
    uint flags = hit.point.objectFlags | materials[hit.point.materialIndex].flags;
    return (flags & (kGpuMaterialFlagAlphaMask | kGpuMaterialFlagAlphaBlend)) == 0u;
}

RestirPoint PtRestirPoint(uint index, PtHit hit, PtMaterial material, float3 view,
                         float3 geometricNormal, inout uint fault)
{
    RestirPoint result = (RestirPoint)0;
    float3 radiance;
    if (!PtPointLight(index, hit.point, result.direction, radiance, result.distance, fault))
        return result;
    if (!PtValidDirection(result.direction) || !all(isfinite(radiance)) || any(radiance < 0.0.xxx))
    { fault = 2u; return result; }
    float3 local = PtLocal(material, result.direction);
    if (local.z <= 0.0 || dot(result.direction, geometricNormal) <= 0.0 || all(radiance == 0.0.xxx))
        return result;
    PtBsdfEvaluation evaluated = PtEvaluateSurface(material, PtLocal(material, view), local);
    if (evaluated.valid == 0u) { fault = 2u; return result; }
    result.contribution = radiance * evaluated.value * abs(dot(material.normal, result.direction));
    result.target = PtLuminance(result.contribution);
    if (!all(isfinite(result.contribution)) || !isfinite(result.target) || any(result.contribution < 0.0.xxx))
    { fault = 2u; return (RestirPoint)0; }
    return result;
}

float PtRestirRandom(uint pixel, uint sampleIndex, uint dimension)
{
    const uint seed = PtHash(frame.sampling.z ^ restirFrame.settings.x);
    return PtRandom(pixel, sampleIndex, 0u, dimension, seed);
}

void PtRestirUpdate(inout RestirWorking reservoir, RestirPoint point, uint index,
                   float weight, uint proposals, float random, inout uint fault)
{
    reservoir.proposals += proposals;
    if (weight <= 0.0) return;
    reservoir.weightSum += weight;
    if (!isfinite(reservoir.weightSum)) { fault = 2u; return; }
    if (random * reservoir.weightSum < weight)
    {
        reservoir.point = point;
        reservoir.index = index;
    }
}

float PtRestirNormalizedWeight(RestirWorking reservoir, inout uint fault)
{
    if (reservoir.point.target <= 0.0 || reservoir.proposals == 0u) return 0.0;
    float weight = (reservoir.weightSum / float(reservoir.proposals)) / reservoir.point.target;
    if (!isfinite(weight)) { fault = 2u; return 0.0; }
    return weight;
}

void PtRestirInitial(inout RestirWorking reservoir, PtHit hit, PtMaterial material, float3 view,
                    float3 geometricNormal, uint pointCount, uint pixel, uint sampleIndex, inout uint fault)
{
    const uint count = clamp(restirFrame.settings.y, 1u, 32u);
    InterlockedAdd(restirDiagnostics[0].x, count);
    for (uint candidate = 0u; candidate < count; ++candidate)
    {
        const uint dimension = 0x500u + 2u * candidate;
        const uint index = min(uint(PtRestirRandom(pixel, sampleIndex, dimension) * float(pointCount)), pointCount - 1u);
        const RestirPoint point = PtRestirPoint(index, hit, material, view, geometricNormal, fault);
        if (fault != 0u) return;
        // Uniform probability over this frame's discrete local lights.
        PtRestirUpdate(reservoir, point, index, point.target * float(pointCount), 1u,
            PtRestirRandom(pixel, sampleIndex, dimension + 1u), fault);
        if (fault != 0u) return;
    }
}

bool PtRestirCompatible(RestirReservoir neighbor, PtHit hit, PtMaterial material,
                        float3 geometricNormal, float footprint, uint pointCount, bool spatial)
{
    if (neighbor.selected.y == 0u || neighbor.selected.x >= pointCount ||
        neighbor.selected.z != hit.point.materialIndex || neighbor.selected.w != hit.instanceIndex ||
        !all(isfinite(neighbor.positionWeight)) || !all(isfinite(neighbor.normalDepth)) ||
        neighbor.positionWeight.w <= 0.0 || neighbor.normalDepth.w <= 0.0 ||
        dot(neighbor.normalDepth.xyz, material.normal) < 0.92)
        return false;
    const float3 separation = neighbor.positionWeight.xyz - hit.point.position;
    const float minimum = 4.0 * PtBias(hit.point.position);
    const float planeTolerance = max(minimum, 0.0025 * hit.distance);
    const float lateralTolerance = max(minimum, (spatial ? 8.0 : 2.5) * footprint);
    return abs(dot(separation, geometricNormal)) <= planeTolerance &&
        dot(separation, separation) <= lateralTolerance * lateralTolerance;
}

void PtRestirReuse(inout RestirWorking reservoir, RestirReservoir neighbor, PtHit hit, PtMaterial material,
                 float3 view, float3 geometricNormal, uint cap, float random, inout uint fault)
{
    const uint index = neighbor.selected.x;
    const uint proposals = min(neighbor.selected.y, cap);
    const RestirPoint point = PtRestirPoint(index, hit, material, view, geometricNormal, fault);
    if (fault != 0u) return;
    // Re-evaluate the selected light at the receiver. Its previous normalized
    // weight and represented count carry the source proposal's probability.
    PtRestirUpdate(reservoir, point, index, point.target * neighbor.positionWeight.w * float(proposals),
                   proposals, random, fault);
}

bool PtRestirPreviousAddress(float3 worldPosition, uint2 extent, out uint address)
{
    address = 0u;
    const float4 clip = mul(restirFrame.previousViewProjection, float4(worldPosition, 1.0));
    if (!all(isfinite(clip)) || clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w)
        return false;
    const float2 uv = (clip.xy / clip.w) * float2(0.5, -0.5) + 0.5.xx;
    if (any(uv < 0.0.xx) || any(uv >= 1.0.xx)) return false;
    const uint2 pixel = min(uint2(uv * float2(extent)), extent - 1u);
    address = pixel.x + pixel.y * extent.x;
    return true;
}

void restirPrepareMain(uint3 tid)
{
    const uint2 extent = frame.extentSamples.xy;
    if (any(tid.xy >= extent) || restirFrame.offsetsMode.z < 2u) return;
    const uint address = tid.x + tid.y * extent.x;
    const uint outputIndex = restirFrame.offsetsMode.y + address;
    restirReservoirs[outputIndex] = (RestirReservoir)0;
    if ((frame.limits.w & 8u) != 0u || frame.ground.x == PT_GROUND_MATTE) return;
    const uint4 counts = PtLightCounts();
    uint pointCapacity, areaCapacity, materialCapacity, stride;
    pointLights.GetDimensions(pointCapacity, stride);
    areaLights.GetDimensions(areaCapacity, stride);
    materials.GetDimensions(materialCapacity, stride);
    if (counts.z == 0u || counts.z > min(pointCapacity, MAX_CLUSTERED_LIGHTS) ||
        counts.w > min(areaCapacity, MAX_AREA_LIGHTS) || frame.limits.z > materialCapacity) return;
    const uint sampleIndex = frame.extentSamples.z;
    const float2 center = float2(tid.xy) + 0.5.xx;
    const bool orthographic = (frame.limits.w & 2u) != 0u;
    const PtCameraRay primary = PtGenerateCameraRay(center, extent, frame.inverseProjection,
        frame.inverseView, orthographic);
    if (primary.valid == 0u) return;
    RayDesc ray;
    ray.Origin = primary.origin;
    ray.Direction = primary.direction;
    ray.TMin = primary.minimum;
    ray.TMax = min(primary.maximum, frame.trace.y);
    if (ray.TMax <= ray.TMin) return;
    const PtHit hit = PtClosestSurface(ray, PtCoverageSeed(address, sampleIndex, 0u, 0u));
    if (hit.hit == 0u || hit.fault != 0u || hit.ground != 0u) return;
    const PtEmitterHit emitter = PtAreaHit(ray, counts.w, 0xffffffffu);
    if (emitter.hit != 0u && emitter.distance < hit.distance) return;

    const float2 pixelFootprint = PtCameraRayFootprint(center, extent, frame.inverseProjection,
        frame.inverseView, orthographic, primary.direction, 0.0.xxx, frame.trace.w);
    const RayCone cone = {pixelFootprint.x, pixelFootprint.y};
    const float3 view = -ray.Direction;
    const float footprint = RayConeWorldFootprint(cone, hit.distance, hit.point.geometricNormal, view);
    const PtMaterial material = PtResolveMaterial(hit, footprint * hit.point.texelDensity, view);
    if (material.fault != 0u || dot(material.normal, view) <= 0.0 ||
        !PtRestirEligible(hit, material, counts.z)) return;
    const float3 geometricNormal = hit.point.geometricNormal * (hit.point.frontFace != 0u ? 1.0 : -1.0);
    RestirWorking reservoir = (RestirWorking)0;
    uint fault = 0u;
    PtRestirInitial(reservoir, hit, material, view, geometricNormal, counts.z, address, sampleIndex, fault);
    if (fault != 0u) return;
    if (restirFrame.offsetsMode.w != 0u)
    {
        uint previousAddress;
        bool accepted = false;
        if (PtRestirPreviousAddress(hit.point.position, extent, previousAddress))
        {
            const RestirReservoir old = restirReservoirs[restirFrame.offsetsMode.x + previousAddress];
            if (PtRestirCompatible(old, hit, material, geometricNormal, footprint, counts.z, false))
            {
                PtRestirReuse(reservoir, old, hit, material, view, geometricNormal,
                    clamp(restirFrame.settings.z, 1u, 128u), PtRestirRandom(address, sampleIndex, 0x580u), fault);
                accepted = true;
            }
        }
        if (accepted) InterlockedAdd(restirDiagnostics[0].y, 1u);
        else InterlockedAdd(restirDiagnostics[0].z, 1u);
    }
    const float weight = PtRestirNormalizedWeight(reservoir, fault);
    if (fault != 0u || weight <= 0.0) return;
    RestirReservoir stored;
    stored.positionWeight = float4(hit.point.position, weight);
    stored.normalDepth = float4(material.normal, hit.distance);
    stored.selected = uint4(reservoir.index, reservoir.proposals, hit.point.materialIndex, hit.instanceIndex);
    restirReservoirs[outputIndex] = stored;
}

static const int2 PT_RESTIR_NEIGHBORS[8] = {
    int2(2, 0), int2(1, 1), int2(0, 2), int2(-1, 1),
    int2(-2, 0), int2(-1, -1), int2(0, -2), int2(1, -1)
};

float3 PtRestirShade(uint2 pixel, uint address, uint sampleIndex, PtHit hit, PtMaterial material,
                    float3 view, float3 geometricNormal, uint4 counts, RayCone cone, inout uint fault)
{
    InterlockedAdd(restirDiagnostics[1].w, 1u);
    RestirWorking reservoir = (RestirWorking)0;
    const uint mode = restirFrame.offsetsMode.z;
    if (mode >= 2u)
    {
        const uint base = restirFrame.offsetsMode.y;
        const RestirReservoir centre = restirReservoirs[base + address];
        if (PtRestirCompatible(centre, hit, material, geometricNormal, cone.width, counts.z, false))
            PtRestirReuse(reservoir, centre, hit, material, view, geometricNormal, 160u,
                PtRestirRandom(address, sampleIndex, 0x581u), fault);
        else
            InterlockedAdd(restirDiagnostics[1].z, 1u);
    }
    if (fault != 0u) return 0.0.xxx;
    // If the jittered hit falls on another surface or the staged record was
    // empty, give this receiver its own fresh proposals.
    if (reservoir.proposals == 0u)
        PtRestirInitial(reservoir, hit, material, view, geometricNormal, counts.z, address, sampleIndex, fault);
    if (fault != 0u) return 0.0.xxx;
    if (mode == 3u)
    {
        const uint2 extent = frame.extentSamples.xy;
        const uint base = restirFrame.offsetsMode.y;
        const uint rotation = min(uint(PtRestirRandom(address, sampleIndex, 0x582u) * 8.0), 7u);
        const uint neighborCount = min(restirFrame.settings.w, 8u);
        for (uint index = 0u; index < neighborCount; ++index)
        {
            const int2 neighborPixel = int2(pixel) + PT_RESTIR_NEIGHBORS[(rotation + 3u * index) % 8u];
            bool accepted = false;
            if (all(neighborPixel >= 0) && all(neighborPixel < int2(extent)))
            {
                const uint neighborIndex = uint(neighborPixel.x) + uint(neighborPixel.y) * extent.x;
                const RestirReservoir neighbor = restirReservoirs[base + neighborIndex];
                if (PtRestirCompatible(neighbor, hit, material, geometricNormal, cone.width, counts.z, true))
                {
                    // Spatial input is read-only and its result is not fed back
                    // into the next frame's temporal reservoir.
                    PtRestirReuse(reservoir, neighbor, hit, material, view, geometricNormal,
                        clamp(restirFrame.settings.y, 1u, 32u), PtRestirRandom(address, sampleIndex, 0x590u + index), fault);
                    accepted = true;
                }
            }
            if (accepted) InterlockedAdd(restirDiagnostics[0].w, 1u);
            else InterlockedAdd(restirDiagnostics[1].x, 1u);
            if (fault != 0u) return 0.0.xxx;
        }
    }

    const float weight = PtRestirNormalizedWeight(reservoir, fault);
    if (fault != 0u || weight <= 0.0) return 0.0.xxx;
    const RestirPoint point = reservoir.point;
    const PtMediumState emptyMedium = (PtMediumState)0;
    float3 transmittance;
    float nullPdf;
    // A previous visibility result could be stale even for a perfectly
    // matched receiver and light. Trace this selected connection now.
    InterlockedAdd(restirDiagnostics[1].y, 1u);
    if (!PtVisible(hit.point.position, geometricNormal, point.direction, point.distance, counts.w,
        0xffffffffu, PtCoverageSeed(address, sampleIndex, 0u, 5u), emptyMedium, true, 0xffffffffu,
        cone, 0xffffffffu, 0xffffffffu, transmittance, nullPdf, fault))
        return 0.0.xxx;
    return point.contribution * transmittance * weight;
}
