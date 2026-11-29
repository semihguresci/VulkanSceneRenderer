#ifndef SCREEN_REFLECTION_MSAA
#define SCREEN_REFLECTION_MSAA 0
#endif
#ifndef SCREEN_REFLECTION_FORWARD
#define SCREEN_REFLECTION_FORWARD 0
#endif

#if SCREEN_REFLECTION_MSAA
#define DEFERRED_MSAA_GBUFFER 1
#include "standard_msaa_locations.slang"
#define REFLECTION_LOAD(texture, pixel, sample) texture.Load(int2(pixel), int(sample.index))
#else
#define REFLECTION_LOAD(texture, pixel, sample) texture.Load(int3(pixel, 0))
#endif

#include "brdf_common.slang"
#include "lighting_structs.slang"
#include "material_data_common.slang"
#include "pbr_extended_deferred_common.slang"
#include "temporal_common.slang"
#if SCREEN_REFLECTION_FORWARD
#include "forward_reflection_inputs.slang"
#endif

#ifndef SCREEN_REFLECTION_RAY_QUERY
#define SCREEN_REFLECTION_RAY_QUERY 0
#endif

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> camera;
#if !SCREEN_REFLECTION_FORWARD
[[vk::binding(2, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) albedoImage;
[[vk::binding(3, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) normalImage;
[[vk::binding(4, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) materialImage;
#endif
[[vk::binding(11, 0)]] TextureCube<float4> environmentSpecular;
[[vk::binding(12, 0)]] Texture2D<float2> brdfLut;
[[vk::binding(13, 0)]] SamplerState environmentSampler;
[[vk::binding(14, 0)]] SamplerState brdfSampler;
#if !SCREEN_REFLECTION_FORWARD
[[vk::binding(15, 0)]] Texture2D<float> ambientOcclusion;
[[vk::binding(16, 0)]] SamplerState aoSampler;
[[vk::binding(17, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) specularImage;
[[vk::binding(21, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) materialLayers;
[[vk::binding(22, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) materialSheen;
#endif
[[vk::binding(0, 1)]] ConstantBuffer<LightingBuffer> lights;
[[vk::binding(3, 2)]] StructuredBuffer<GpuMaterial> materials;
[[vk::binding(0, 3)]] DEFERRED_GBUFFER_TEXTURE(float4) opaqueColor;
[[vk::binding(1, 3)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> sceneColor;
[[vk::binding(2, 3)]] DEFERRED_GBUFFER_TEXTURE(float) sceneDepth;
[[vk::binding(8, 3)]] Texture2D<uint4> previousReflection;
[[vk::binding(9, 3)]] [[vk::image_format("rgba32ui")]] RWTexture2D<uint4> currentReflection;
#if SCREEN_REFLECTION_MSAA
[[vk::binding(12, 3)]] [[vk::image_format("rgba16f")]] RWTexture2DArray<float4> reflectedSamples;
#endif
[[vk::binding(10, 3)]] Texture2D<float2> depthIntervals;
#if SCREEN_REFLECTION_FORWARD
[[vk::binding(13, 3)]] DEFERRED_GBUFFER_TEXTURE(float4) forwardNormalAndDirection;
[[vk::binding(14, 3)]] DEFERRED_GBUFFER_TEXTURE(float4) forwardSpecularWeightRoughness;
[[vk::binding(15, 3)]] DEFERRED_GBUFFER_TEXTURE(float4) forwardOriginalSpecularLobe;
[[vk::binding(16, 3)]] DEFERRED_GBUFFER_TEXTURE(uint2) forwardSurfaceIds;
#else
[[vk::binding(11, 3)]] DEFERRED_GBUFFER_TEXTURE(uint) opaqueObjectIds;
#endif

struct ScreenReflectionConstants
{
    uint2 extent;
    uint maxSteps;
    uint debugView;
    uint4 history; // save, reproject, virtual depth mip count (zero uses the linear trace), opaque IDs available
#if SCREEN_REFLECTION_RAY_QUERY
    uint4 rayLimits;
    float4 sectionPlane;
#endif
};
[[vk::push_constant]] ConstantBuffer<ScreenReflectionConstants> settings;

static const float kMaxDistance = 40.0;
static const float kMaxRoughness = 0.55;

#if SCREEN_REFLECTION_RAY_QUERY
#include "depth_normal_common.slang"
#include "screen_reflections_ray_common.slang"
#endif

struct ReflectionHit
{
    int2 pixel;
    float distance;
    float confidence;
    uint reason;
};

struct ReflectionSample
{
    uint index;
    uint count;
    float2 offset;
};

static const uint kReflectionHit = 0u;
static const uint kReflectionIneligible = 1u;
static const uint kReflectionInvalidRay = 2u;
static const uint kReflectionScreenExit = 3u;
static const uint kReflectionNoDepth = 4u;
static const uint kReflectionThickness = 5u;
static const uint kReflectionBackFace = 6u;
static const uint kReflectionBudget = 7u;

float3 reflectionReasonColor(uint reason)
{
    return float3(reason & 1u, (reason >> 1u) & 1u, (reason >> 2u) & 1u);
}

#if SCREEN_REFLECTION_MSAA
uint centerNearestReflectionSample(uint samples)
{
    uint nearest = 0u;
    float nearestDistanceSquared = 1.0;
    for (uint i = 0u; i < samples; ++i)
    {
        float2 delta = StandardMsaaSampleLocation(samples, i) - 0.5.xx;
        float distanceSquared = dot(delta, delta);
        if (distanceSquared < nearestDistanceSquared)
        {
            nearest = i;
            nearestDistanceSquared = distanceSquared;
        }
    }
    return nearest;
}
#endif

float2 reflectionPixelUv(int2 pixel, ReflectionSample sample)
{
    return (float2(pixel) + sample.offset) / float2(settings.extent);
}

float3 reflectionNormal(int2 pixel, ReflectionSample sample)
{
#if SCREEN_REFLECTION_FORWARD
    return DecodeForwardReflectionDirection(REFLECTION_LOAD(forwardNormalAndDirection, pixel, sample).xy);
#else
    return SafeNormalize(REFLECTION_LOAD(normalImage, pixel, sample).xyz * 2.0 - 1.0,
        float3(0.0, 1.0, 0.0));
#endif
}

uint reflectionObjectId(int2 pixel, ReflectionSample sample)
{
#if SCREEN_REFLECTION_FORWARD
    return REFLECTION_LOAD(forwardSurfaceIds, pixel, sample).x;
#else
    return REFLECTION_LOAD(opaqueObjectIds, pixel, sample);
#endif
}

uint reflectionMaterialIndex(int2 pixel, ReflectionSample sample)
{
#if SCREEN_REFLECTION_FORWARD
    return REFLECTION_LOAD(forwardSurfaceIds, pixel, sample).y;
#else
    return DecodeGBufferMaterialIndex(REFLECTION_LOAD(materialImage, pixel, sample).w);
#endif
}

bool reflectionPosition(int2 pixel, ReflectionSample sample, out float3 world)
{
    float depth = REFLECTION_LOAD(sceneDepth, pixel, sample);
    return depth > 0.0 && depth <= 1.0 &&
        TryReconstructWorldPosition(reflectionPixelUv(pixel, sample), depth,
            camera.inverseViewProj, world);
}

float reflectionViewDepth(float3 world)
{
    return dot(world - camera.cameraWorldPosition.xyz, camera.cameraForward.xyz);
}

uint reflectionHash(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

float3 sampleRoughDirection(float3 direction, float roughness, uint2 pixel)
{
    if (settings.history.x == 0u || settings.history.w == 0u || roughness <= 0.12)
        return direction;
    uint seed = reflectionHash(pixel.x + pixel.y * settings.extent.x) ^ camera.temporalInfo.y;
    float2 noise = float2(reflectionHash(seed) & 0xffffu, reflectionHash(seed ^ 0x934ff631u) & 0xffffu) / 65536.0;
    float angle = noise.x * 6.28318531;
    float radius = roughness * roughness * 0.45 * sqrt(noise.y) * smoothstep(0.12, 0.24, roughness);
    float3 axis = abs(direction.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0);
    float3 tangent = normalize(cross(axis, direction));
    return normalize(direction + radius * (cos(angle) * tangent + sin(angle) * cross(direction, tangent)));
}

uint packReflectionNormal(float3 normal, uint sampleIndex)
{
#if SCREEN_REFLECTION_MSAA
    // Store the position of the representative history sample without
    // increasing the frame's history allocation. 2x through 16x use four bits.
    uint3 quantized = uint3(round(saturate(normal * 0.5 + 0.5) * 15.0));
    return quantized.x | (quantized.y << 4u) | (quantized.z << 8u) | (sampleIndex << 12u);
#else
    uint3 quantized = uint3(round(saturate(normal * 0.5 + 0.5) * 31.0));
    return quantized.x | (quantized.y << 5u) | (quantized.z << 10u);
#endif
}

float3 unpackReflectionNormal(uint bits)
{
#if SCREEN_REFLECTION_MSAA
    float3 components = float3(bits & 15u, (bits >> 4u) & 15u, (bits >> 8u) & 15u);
    return SafeNormalize(components * (2.0 / 15.0) - 1.0, float3(0, 1, 0));
#else
    float3 components = float3(bits & 31u, (bits >> 5u) & 31u, (bits >> 10u) & 31u);
    return SafeNormalize(components * (2.0 / 31.0) - 1.0, float3(0, 1, 0));
#endif
}

uint reflectionHistoryFingerprint(uint2 receiver, uint2 screen, uint2 ray, float rayShare)
{
    uint key = reflectionHash(0xd9f5a1dbu ^ receiver.x);
    key = reflectionHash(key ^ receiver.y);
    key = reflectionHash(key ^ screen.x);
    key = reflectionHash(key ^ screen.y);
    key = reflectionHash(key ^ ray.x);
    key = reflectionHash(key ^ ray.y);
    return reflectionHash(key ^ uint(round(saturate(rayShare) * 8.0)));
}

// History stores the signed correction per unit of replacement confidence.
// Only the current sample determines how much of the base lobe is replaced.
float3 filterReflection(int2 pixel, ReflectionSample sample, float3 world, float3 normal, uint fingerprint,
    float hitDistance, float roughness, float confidence, float3 correction, out bool accepted,
    out uint4 stored)
{
    accepted = false;
    stored = uint4(0);
    if (confidence < 0.01)
        return correction;
    float depth = REFLECTION_LOAD(sceneDepth, pixel, sample);
    if (depth < 1e-5)
        return correction;

    uint distanceCode = uint(round(saturate(log2(1.0 + hitDistance) / log2(1.0 + kMaxDistance)) * 255.0));
    if (settings.history.y != 0u)
    {
        TemporalProjectedPoint projected = temporalProjectSceneClip(mul(camera.previousJitteredViewProj, float4(world, 1.0)));
        if (projected.valid && all(projected.uv >= 0.0) && all(projected.uv < 1.0))
        {
            int2 address = int2(projected.uv * settings.extent);
            ReflectionSample previousSample = sample;
            uint4 past = previousReflection.Load(int3(address, 0));
#if SCREEN_REFLECTION_MSAA
            previousSample.index = past.z >> 28u;
            previousSample.offset = StandardMsaaSampleLocation(sample.count,
                min(previousSample.index, sample.count - 1u));
#endif
            float previousConfidence = float((past.y >> 16u) & 255u) / 255.0;
            float2 previousCorrectionZAndDepth = unpackHalf2x16ToFloat((past.y & 0xffffu) | (past.z << 16u));
            float previousDepth = previousCorrectionZAndDepth.y;
            float3 previousWorld;
            if (previousSample.index < sample.count && previousConfidence > 0.0 &&
                abs(previousConfidence - confidence) < 0.25 &&
                past.w == fingerprint &&
                abs(float(past.y >> 24u) - float(distanceCode)) <= 2.0 + 12.0 * roughness &&
                dot(unpackReflectionNormal(past.z >> 16u), normal) > 0.94 &&
                TryReconstructWorldPosition(reflectionPixelUv(address, previousSample), previousDepth,
                    camera.previousInverseViewProj, previousWorld) &&
                distance(world, previousWorld) < 0.02 + 0.012 * reflectionViewDepth(world))
            {
                float3 old = float3(unpackHalf2x16ToFloat(past.x), previousCorrectionZAndDepth.x);
                // Large changes indicate moving reflected content or lighting.
                // Clamp smaller stochastic deviations before accumulating.
                float3 magnitude = max(abs(correction), abs(old));
                float peak = max(magnitude.x, max(magnitude.y, magnitude.z));
                if (all(abs(old - correction) <= 0.015 + 0.4 * peak))
                {
                    float clip = 0.01 + 0.20 * peak;
                    float weight = lerp(0.45, 0.8, smoothstep(0.12, 0.5, roughness));
                    correction = lerp(correction, clamp(old, correction - clip, correction + clip), weight);
                    accepted = true;
                }
            }
        }
    }

    correction = clamp(correction, -65504.0.xxx, 65504.0.xxx);
    uint confidenceCode = uint(round(saturate(confidence) * 255.0));
    // Pack binary16 values via 32-bit operations so the history can run on
    // logical devices without Float16 or Int16 shader arithmetic.
    uint correctionZAndDepth = packHalf2x16(float2(correction.z, depth));
    stored = uint4(packHalf2x16(correction.xy),
        (correctionZAndDepth & 0xffffu) | (confidenceCode << 16u) | (distanceCode << 24u),
        (correctionZAndDepth >> 16u) | (packReflectionNormal(normal, sample.index) << 16u), fingerprint);
    return correction;
}

// Bound the projected ray to the Vulkan clip volume before dividing by W.
// Interpolating world distance then uses the reciprocal of each endpoint W.
float reflectionClipLimit(float start, float end)
{
    return end < 0.0 ? max(start, 0.0) / max(start - end, 1e-7) : 1.0;
}

float reflectionRayDistance(float fraction, float startW, float endW, float limit)
{
    float startWeight = (1.0 - fraction) / startW;
    float endWeight = fraction / endW;
    return limit * endWeight / (startWeight + endWeight);
}

struct ProjectedReflectionRay
{
    float3 origin;
    float3 direction;
    float2 startPixel;
    float2 delta;
    float2 clipW;
    float2 reverseDepth;
    float startDepth;
    float depthSlope;
    float limit;
    ReflectionSample sample;
};

float traceDistance(ProjectedReflectionRay ray, float fraction)
{
    return reflectionRayDistance(fraction, ray.clipW.x, ray.clipW.y, ray.limit);
}

float traceShiftedDepth(ProjectedReflectionRay ray, float fraction, float2 clipOffset, float fallback)
{
    float inverseW = lerp(1.0 / ray.clipW.x, 1.0 / ray.clipW.y, fraction);
    float shiftedW = 1.0 + clipOffset.y * inverseW;
    if (shiftedW <= 1e-7)
        return fallback;
    return (lerp(ray.reverseDepth.x, ray.reverseDepth.y, fraction) + clipOffset.x * inverseW) / shiftedW;
}

bool testReflectionHit(ProjectedReflectionRay ray, int2 pixel, float reverseDepth,
    float fraction, float2 cellInterval, bool boundToCell, inout ReflectionHit hit)
{
    float3 surface;
    if (reverseDepth <= 0.0 || reverseDepth > 1.0 || !isfinite(reverseDepth) ||
        !TryReconstructWorldPosition(reflectionPixelUv(pixel, ray.sample), reverseDepth, camera.inverseViewProj, surface))
        return false;

    float t = traceDistance(ray, fraction);
    float surfaceDepth = reflectionViewDepth(surface);
    float thickness = 0.024 + min(surfaceDepth, 40.0) * 0.0025;
    // Check the continuous ray against the pixel's depth plane. At mip 0 the
    // cell interval bounds the closest approach to that plane.
    if (abs(ray.depthSlope) > 1e-4)
    {
        float intersection = (surfaceDepth - ray.startDepth) / ray.depthSlope;
        if (boundToCell)
        {
            t = clamp(intersection, traceDistance(ray, cellInterval.x), traceDistance(ray, cellInterval.y));
        }
        else if (intersection > thickness && intersection < ray.limit)
        {
            float4 projected = mul(camera.viewProj, float4(ray.origin + ray.direction * intersection, 1.0));
            float2 projectedPixel = temporalSceneNdcToUv(projected.xy / projected.w) * settings.extent;
            if (all(abs(projectedPixel - (float2(pixel) + ray.sample.offset)) < 0.85))
                t = intersection;
        }
    }
    float offset = ray.startDepth + t * ray.depthSlope - surfaceDepth;
    if (offset < -thickness * 0.25 || offset > thickness || t <= thickness)
    {
        if (hit.reason != kReflectionBackFace)
            hit.reason = kReflectionThickness;
        return false;
    }
#if SCREEN_REFLECTION_FORWARD
    // Depth can be present from the prepass even where no Forward color was shaded.
    if (reflectionObjectId(pixel, ray.sample) == 0u)
        return false;
#endif
    if (dot(reflectionNormal(pixel, ray.sample), ray.direction) >= -0.015)
    {
        hit.reason = kReflectionBackFace;
        return false;
    }

    float2 uv = reflectionPixelUv(pixel, ray.sample);
    float2 edge = min(uv, 1.0 - uv);
    hit.pixel = pixel;
    hit.distance = t;
    hit.confidence = smoothstep(0.0, 0.045, min(edge.x, edge.y)) *
        (1.0 - smoothstep(0.70, 1.0, t / kMaxDistance));
    hit.reason = kReflectionHit;
    return true;
}

ReflectionHit traceLinearReflection(ProjectedReflectionRay ray, float span, uint exitReason)
{
    ReflectionHit hit = {};
    hit.reason = exitReason;
    // A full pixel stride catches narrow geometry at close range. On longer
    // projections the fixed ray budget caps the total texture fetch count.
    float stride = max(1.0, span / float(settings.maxSteps));
    for (uint step = 0; step < settings.maxSteps; ++step)
    {
        float at = 1.5 + float(step) * stride;
        if (at > span)
            return hit;
        float fraction = at / span;
        int2 pixel = int2(floor(ray.startPixel + ray.delta * fraction));
        if (any(pixel < 0) || any(pixel >= int2(settings.extent)))
            return hit;
        if (testReflectionHit(ray, pixel, REFLECTION_LOAD(sceneDepth, pixel, ray.sample),
                              fraction, 0.0.xx, false, hit))
            return hit;
    }
    if (1.5 + float(settings.maxSteps) * stride <= span)
        hit.reason = kReflectionBudget;
    return hit;
}

ReflectionHit traceHiZReflection(ProjectedReflectionRay ray, float span, float roughness, uint exitReason)
{
    ReflectionHit hit = {};
    hit.reason = exitReason;
    float roughnessFraction = smoothstep(0.12, kMaxRoughness, roughness);
    uint budget = uint(ceil(float(settings.maxSteps) * lerp(1.0, 0.55, roughnessFraction)));
    // Reserve most visits for descent and final hit checks. A fixed 16-pixel
    // seed cannot cross a long, empty reflection at higher resolutions.
    uint spanMip = uint(ceil(log2(max(1.0, 4.0 * span / float(budget)))));
    uint maxMip = min(settings.history.z - 1u, max(spanMip, 4u + uint(2.0 * roughnessFraction)));
    // Start at the receiver's native pixels to avoid descending through the
    // whole pyramid just to leave the surface that emitted the ray.
    uint mip = 0u;
    float fraction = 1.5 / span;
    float parentExit = 0.0;
    bool leftReceiver = false;
    uint advancedCells = 0u;
    // Keep a separate bound on refinement and on leaving the biased emitter.
    // Neither should consume the interval budget for tracing the reflection.
    uint visitLimit = budget + 2u * maxMip;
    // A tiny ownership probe selects the next cell on a shared edge. The
    // actual interval still begins at the boundary for depth and hit tests.
    float fractionEpsilon = 0.001 / span;
    // The maximum rear tolerance is .024 + 40 * .0025 m, and the front
    // tolerance is one quarter of that. Move the respective ray endpoints
    // into those tolerances before rejecting a cell's full depth interval.
    float2 depthDirection = mul(camera.viewProj, float4(camera.cameraForward.xyz, 0.0)).zw;
    for (uint visit = 0u; visit < visitLimit && advancedCells < budget && fraction < 1.0; ++visit)
    {
        uint mipWidth = settings.extent.x;
        uint mipHeight = settings.extent.y;
        if (mip != 0u)
        {
            uint mipCount;
            depthIntervals.GetDimensions(mip - 1u, mipWidth, mipHeight, mipCount);
        }
        float2 mipSize = float2(mipWidth, mipHeight);
        float2 probe = ray.startPixel + ray.delta * min(fraction + fractionEpsilon, 1.0);
        int2 cell = int2(floor(probe * mipSize / float2(settings.extent)));
        if (any(cell < 0) || any(cell >= int2(mipWidth, mipHeight)))
            return hit;

        float2 boundary = (float2(cell) + step(0.0.xx, ray.delta)) * float2(settings.extent) / mipSize;
        float2 exitAt = float2(
            abs(ray.delta.x) > 1e-6 ? (boundary.x - ray.startPixel.x) / ray.delta.x : 1.0,
            abs(ray.delta.y) > 1e-6 ? (boundary.y - ray.startPixel.y) / ray.delta.y : 1.0);
        float exitFraction = min(1.0, min(exitAt.x, exitAt.y));
        if (exitFraction <= fraction)
        {
            fraction += fractionEpsilon;
            ++advancedCells;
            continue;
        }

        float2 depth;
        if (mip == 0u)
        {
            float leaf = REFLECTION_LOAD(sceneDepth, cell, ray.sample);
            depth = isfinite(leaf) && leaf > 0.0 && leaf <= 1.0 ? leaf.xx : float2(0.0, 1.0);
        }
        else
            depth = depthIntervals.Load(int3(cell, mip - 1u));

        float farFraction = ray.depthSlope >= 0.0 ? exitFraction : fraction;
        float nearFraction = ray.depthSlope >= 0.0 ? fraction : exitFraction;
        float deepest = traceShiftedDepth(ray, farFraction, depthDirection * 0.031, 0.0);
        float closest = traceShiftedDepth(ray, nearFraction, depthDirection * -0.124, 1.0);
        if (depth.x > 0.0 && deepest <= depth.x + 1e-6 && closest >= depth.y - 1e-6)
        {
            if (mip > 0u)
            {
                parentExit = exitFraction;
                --mip;
                continue;
            }
            if (testReflectionHit(ray, cell, depth.x, (fraction + exitFraction) * 0.5,
                float2(fraction, exitFraction), true, hit))
                return hit;
        }
        else
            leftReceiver = true;
        fraction = exitFraction;
        if (leftReceiver)
        {
            ++advancedCells;
            // This ray interval was already selected for descent. Visit its
            // remaining child cells before testing a coarser interval again.
            if (fraction >= parentExit)
                mip = min(mip + 1u, maxMip);
        }
    }
    if (fraction < 1.0)
        hit.reason = kReflectionBudget;
    return hit;
}

ReflectionHit traceScreenReflection(float3 origin, float3 direction, float roughness, ReflectionSample sample)
{
    ReflectionHit hit = {};
    hit.reason = kReflectionInvalidRay;
    float4 start = mul(camera.viewProj, float4(origin, 1.0));
    float4 end = mul(camera.viewProj, float4(origin + direction * kMaxDistance, 1.0));
    if (!all(isfinite(start)) || !all(isfinite(end)) || start.w <= 1e-5)
        return hit;
    float clipFraction = min(reflectionClipLimit(start.z, end.z),
        reflectionClipLimit(start.w - start.z, end.w - end.z));
    clipFraction = min(clipFraction, reflectionClipLimit(start.w + start.x, end.w + end.x));
    clipFraction = min(clipFraction, reflectionClipLimit(start.w - start.x, end.w - end.x));
    clipFraction = min(clipFraction, reflectionClipLimit(start.w + start.y, end.w + end.y));
    clipFraction = min(clipFraction, reflectionClipLimit(start.w - start.y, end.w - end.y));
    end = lerp(start, end, clipFraction * 0.9999);
    if (end.w <= 1e-5)
        return hit;

    // Scene draws use a negative-height viewport. Convert both endpoints to
    // pixel coordinates before stepping along the dominant screen axis.
    float3 startNdc = start.xyz / start.w;
    float3 endNdc = end.xyz / end.w;
    float2 startPixel = temporalSceneNdcToUv(startNdc.xy) * settings.extent;
    float2 delta = temporalSceneNdcToUv(endNdc.xy) * settings.extent - startPixel;
    float span = max(abs(delta.x), abs(delta.y));
    if (!isfinite(span) || span < 2.0)
        return hit;

    // The depth samples indexed by this trace form a grid shifted relative to
    // pixel centers. March in that grid so its leaf cells line up with samples.
    ProjectedReflectionRay ray = {origin, direction, startPixel + (0.5.xx - sample.offset),
        delta, float2(start.w, end.w),
        float2(startNdc.z, endNdc.z), reflectionViewDepth(origin), dot(direction, camera.cameraForward.xyz),
        kMaxDistance * clipFraction * 0.9999, sample};
    uint exitReason = clipFraction < 1.0 ? kReflectionScreenExit : kReflectionNoDepth;
    if (settings.history.z == 0u)
        return traceLinearReflection(ray, span, exitReason);
    return traceHiZReflection(ray, span, roughness, exitReason);
}

float3 roughReflectionColor(ReflectionHit hit, float roughness, ReflectionSample sample)
{
    float3 result = REFLECTION_LOAD(opaqueColor, hit.pixel, sample).rgb;
    int radius = int(round(roughness * roughness * min(12.0, 2.0 + hit.distance)));
    if (radius == 0)
        return result;
    float3 center;
    if (!reflectionPosition(hit.pixel, sample, center))
        return result;
    bool hasOpaqueIds = SCREEN_REFLECTION_FORWARD || settings.history.w != 0u;
    uint centerObject = hasOpaqueIds ? reflectionObjectId(hit.pixel, sample) : 0u;
    if (hasOpaqueIds && centerObject == 0u)
        return result;
    float centerDepth = reflectionViewDepth(center);
    float3 centerNormal = reflectionNormal(hit.pixel, sample);
    uint centerMaterial = reflectionMaterialIndex(hit.pixel, sample);
    float weight = 1.0;
    const int2 offsets[4] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1)};
    for (uint i = 0; i < 4; ++i)
    {
        int2 pixel = hit.pixel + offsets[i] * radius;
        if (any(pixel < 0) || any(pixel >= int2(settings.extent)))
            continue;
        if (hasOpaqueIds && reflectionObjectId(pixel, sample) != centerObject)
            continue;
        float3 world;
        if (!reflectionPosition(pixel, sample, world) ||
            abs(reflectionViewDepth(world) - centerDepth) > 0.03 + centerDepth * 0.01 ||
            dot(reflectionNormal(pixel, sample), centerNormal) < 0.85 ||
            reflectionMaterialIndex(pixel, sample) != centerMaterial)
            continue;
        result += REFLECTION_LOAD(opaqueColor, pixel, sample).rgb * 0.5;
        weight += 0.5;
    }
    return result / weight;
}

float4 shadeReflection(int2 pixel, ReflectionSample sample, out uint4 stored)
{
    const uint sampleIndex = sample.index;
    const float2 sampleOffset = sample.offset;
    float4 base = REFLECTION_LOAD(opaqueColor, pixel, sample);
    float4 result = settings.debugView != 0 ? float4(0.0, 0.0, 0.0, base.a) : base;
    if (settings.debugView == 6u)
        result.rgb = reflectionReasonColor(kReflectionIneligible);
    stored = uint4(0);
    float3 world;
#if SCREEN_REFLECTION_FORWARD
    float4 weightAndRoughness = REFLECTION_LOAD(forwardSpecularWeightRoughness, pixel, sample);
    if (weightAndRoughness.w < kMaxRoughness && reflectionObjectId(pixel, sample) != 0u &&
        reflectionPosition(pixel, sample, world))
    {
        float roughness = clamp(weightAndRoughness.w, 0.045, 1.0);
        float4 normalAndDirection = REFLECTION_LOAD(forwardNormalAndDirection, pixel, sample);
        float3 normal = DecodeForwardReflectionDirection(normalAndDirection.xy);
        float3 direction = DecodeForwardReflectionDirection(normalAndDirection.zw);
        const bool replacesBaseLobe = true;
#else
    float4 albedo = REFLECTION_LOAD(albedoImage, pixel, sample);
    float4 parameters = REFLECTION_LOAD(materialImage, pixel, sample);
    if (albedo.a > 0.0 && parameters.y < kMaxRoughness &&
        reflectionPosition(pixel, sample, world))
    {
        float roughness = clamp(parameters.y, 0.045, 1.0);
        float metallic = saturate(parameters.x);
        uint materialIndex = reflectionMaterialIndex(pixel, sample);
        GpuMaterial material = materials[materialIndex];
        DeferredMaterialLayerTerms layers = DecodeDeferredMaterialLayerTerms(material,
            REFLECTION_LOAD(materialLayers, pixel, sample), REFLECTION_LOAD(materialSheen, pixel, sample));
        ExtendedPbrTerms extended = LoadDeferredExtendedPbrTerms(material, pixel, layers.transmissionFactor
            DEFERRED_GBUFFER_SAMPLE_ARGS);
        float3 normal = reflectionNormal(pixel, sample);
        float3 view = SafeNormalize(camera.cameraWorldPosition.xyz - world, float3(0.0, 0.0, 1.0));
        bool orthographic = all(camera.viewProj[3].xyz == 0.0);
        float3 traceView = orthographic ? -camera.cameraForward.xyz : view;
        float3 direction = reflect(-traceView, ExtendedPbrIblNormal(normal, traceView, roughness, extended));
        const bool replacesBaseLobe = layers.transmissionFactor <= 0.0;
#endif
        direction = sampleRoughDirection(direction, roughness, uint2(pixel));
        // Opaque/alpha-masked base lobes only. With aerial perspective the HDR
        // input contains distance-dependent eye-path in-scattering.
        if (replacesBaseLobe && lights.aerialGeometry.w <= 0.0 && dot(normal, direction) > 0.0)
        {
            ReflectionHit hit = traceScreenReflection(world + normal * 0.008, direction, roughness, sample);
            if (settings.debugView == 5u || settings.debugView == 6u)
            {
                if (settings.debugView == 5u && hit.reason == kReflectionHit)
                {
                    float2 texelCenterUv = (float2(hit.pixel) + 0.5.xx) / float2(settings.extent);
                    result.rgb = float3(texelCenterUv, hit.distance);
                }
                if (settings.debugView == 6u)
                    result.rgb = reflectionReasonColor(hit.reason);
                return result;
            }
            float roughnessWeight = 1.0 - smoothstep(0.30, kMaxRoughness, roughness);
            hit.confidence = roughnessWeight * saturate(hit.confidence);
            float fallbackConfidence = 0.0;
            float fallbackDistance = 0.0;
            uint fallbackMaterial = 0u;
            uint fallbackInstance = 0u;
#if SCREEN_REFLECTION_RAY_QUERY
            ReflectionRayHit rayHit = {};
            float remainingConfidence = roughnessWeight - hit.confidence;
            if (remainingConfidence > 0.0)
            {
                // The normal map steers the ray, but it can bend the direction
                // below the actual surface and cause a hit on the receiver.
                float3 geometricNormal = ReconstructDepthGeometricNormal(uint2(pixel), settings.extent,
                    world, normal, sceneDepth, camera.inverseViewProj DEFERRED_DEPTH_SAMPLE_ARGS);
                if (dot(geometricNormal, direction) > 0.0)
                    rayHit = traceFallbackReflection(world, geometricNormal, direction, roughness);
            }
            fallbackConfidence = remainingConfidence * saturate(rayHit.confidence);
            fallbackDistance = rayHit.distance;
            fallbackMaterial = rayHit.materialIndex;
            fallbackInstance = rayHit.instanceIndex;
#endif
            float replacementConfidence = hit.confidence + fallbackConfidence;
            if (settings.debugView == 1)
                result.rgb = replacementConfidence.xxx;
            else if (settings.debugView == 2)
                result.rgb = ((fallbackConfidence > hit.confidence ? fallbackDistance : hit.distance) / kMaxDistance).xxx;
            else if (settings.debugView == 3)
                result.rgb = float3(0.0, hit.confidence, fallbackConfidence);
            else if (replacementConfidence > 0.0)
            {
                // Replace precisely the base specular IBL already in the HDR
                // input. Direct, diffuse, clearcoat, and sheen remain intact.
#if SCREEN_REFLECTION_FORWARD
                float rayShare = fallbackConfidence / replacementConfidence;
                float3 reflected = 0.0.xxx;
                if (hit.confidence > 0.0)
                    reflected += (1.0 - rayShare) * max(Finite3Or(
                        roughReflectionColor(hit, roughness, sample), 0.0.xxx), 0.0.xxx);
#if SCREEN_REFLECTION_RAY_QUERY
                if (fallbackConfidence > 0.0)
                    reflected += rayShare * rayHit.radiance;
#endif
                float3 correction = reflected * weightAndRoughness.rgb -
                    REFLECTION_LOAD(forwardOriginalSpecularLobe, pixel, sample).rgb;
#else
                float nDotV = max(dot(normal, view), 0.0);
                float3 dielectric = REFLECTION_LOAD(specularImage, pixel, sample).rgb;
                float3 f0 = EvaluateDeferredPbrF0FromDielectricColor(albedo.rgb, metallic,
                    dielectric, layers.iridescenceFactor, material.iridescenceIor,
                    layers.iridescenceThickness, nDotV);
                float2 brdf = max(brdfLut.SampleLevel(brdfSampler, float2(nDotV, roughness), 0.0), 0.0.xx);
                float3 fallbackDirection = reflect(-view, ExtendedPbrIblNormal(normal, view, roughness, extended));
                float3 fallback = environmentSpecular.SampleLevel(environmentSampler,
                    RotateEnvironmentDirection(fallbackDirection, lights.environmentOrientation.xy),
                    roughness * max(float(lights.prefilteredMipCount) - 1.0, 0.0)).rgb *
                    max(lights.environmentIntensity, 0.0);
                float ao = saturate(FiniteScalarOr(parameters.z, 1.0));
                if (lights.gtaoEnabled != 0u)
                    ao *= saturate(FiniteScalarOr(
                        ambientOcclusion.SampleLevel(aoSampler, reflectionPixelUv(pixel, sample), 0.0), 1.0));
                float scale = SpecularIblOcclusion(nDotV, roughness, ao) *
                    DeferredClearcoatBaseEnergyScale(layers.clearcoatFactor) *
                    DeferredSheenBaseEnergyScale(layers.sheenColor);
                float3 originalRadiance = max(Finite3Or(fallback, 0.0.xxx), 0.0.xxx);
                // Mix the two signed deltas independently of the amount of
                // the original lobe that this frame will replace.
                float rayShare = fallbackConfidence / replacementConfidence;
                float3 change = 0.0.xxx;
                if (hit.confidence > 0.0)
                    change += (1.0 - rayShare) * (max(Finite3Or(
                        roughReflectionColor(hit, roughness, sample), 0.0.xxx), 0.0.xxx) - originalRadiance);
#if SCREEN_REFLECTION_RAY_QUERY
                if (fallbackConfidence > 0.0)
                    change += rayShare * (rayHit.radiance - originalRadiance);
#endif
                float3 correction = change * SpecularIblReflectance(f0, brdf) * scale;
#endif
                if (all(isfinite(correction)))
                {
                    bool accepted = false;
                    if (settings.history.x != 0u && settings.history.w != 0u)
                    {
                        uint2 receiverKey = uint2(reflectionObjectId(pixel, sample),
                            reflectionMaterialIndex(pixel, sample));
                        uint2 screenKey = uint2(0u);
                        if (hit.confidence > 0.0)
                        {
                            screenKey = uint2(reflectionObjectId(hit.pixel, sample),
                                reflectionMaterialIndex(hit.pixel, sample));
                        }
                        if (receiverKey.x != 0u && (hit.confidence <= 0.0 || screenKey.x != 0u))
                        {
                            uint2 rayKey = fallbackConfidence > 0.0
                                ? uint2(fallbackInstance + 1u, fallbackMaterial) : uint2(0u);
                            uint fingerprint = reflectionHistoryFingerprint(receiverKey, screenKey, rayKey, rayShare);
                            bool fromRay = fallbackConfidence > hit.confidence;
                            correction = filterReflection(pixel, sample, world, normal, fingerprint,
                                fromRay ? fallbackDistance : hit.distance, roughness,
                                replacementConfidence, correction, accepted, stored);
                        }
                    }
                    result.rgb = settings.debugView == 4u ? float(accepted).xxx :
                        clamp(base.rgb + correction * replacementConfidence, 0.0.xxx, 65504.0.xxx);
                }
            }
        }
    }
    return result;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= settings.extent))
        return;
    int2 pixel = int2(id.xy);
    uint4 stored = uint4(0);
#if SCREEN_REFLECTION_MSAA
    uint width, height, samples;
    opaqueColor.GetDimensions(width, height, samples);
    if (id.x >= width || id.y >= height || !HasStandardMsaaSampleLocations(samples))
        return;

    // A distance, hit coordinate or reason must describe one actual trace.
    // Share that payload with the compositors while retaining per-sample alpha.
    const bool representativeDiagnostic =
        settings.debugView == 2u || settings.debugView == 5u || settings.debugView == 6u;
    const uint firstSample = representativeDiagnostic ? centerNearestReflectionSample(samples) : 0u;
    float3 diagnosticColor = 0.0.xxx;
    float4 resolved = 0.0.xxxx;
    [loop] for (uint i = 0u; i < samples; ++i)
    {
        uint index = i + firstSample;
        if (index >= samples)
            index -= samples;
        ReflectionSample sample = {index, samples, StandardMsaaSampleLocation(samples, index)};
        float4 color;
        if (representativeDiagnostic && i != 0u)
            color = float4(diagnosticColor, REFLECTION_LOAD(opaqueColor, pixel, sample).a);
        else
        {
            uint4 sampleHistory;
            color = shadeReflection(pixel, sample, sampleHistory);
            if (representativeDiagnostic)
                diagnosticColor = color.rgb;
            if (((stored.y >> 16u) & 255u) == 0u && ((sampleHistory.y >> 16u) & 255u) != 0u)
                stored = sampleHistory;
        }
        reflectedSamples[uint3(id.xy, index)] = color;
        resolved += color;
    }
    resolved /= float(samples);
    if (representativeDiagnostic)
        resolved.rgb = diagnosticColor;
    sceneColor[pixel] = resolved;
#else
    ReflectionSample sample = {0u, 1u, 0.5.xx};
    sceneColor[pixel] = shadeReflection(pixel, sample, stored);
#endif
    if (settings.history.x != 0u)
        currentReflection[pixel] = stored;
}
