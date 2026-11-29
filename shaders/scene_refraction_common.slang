#pragma once
#include "temporal_common.slang"

[[vk::binding(28, 3)]] Texture2D<float4> gSceneRefractionColor;
#if defined(OIT_MULTISAMPLED_GATHER)
[[vk::binding(29, 3)]] Texture2DMS<float> gSceneRefractionDepthMsaa;
#endif

struct SceneRefractionInfo
{
    uint4 state; // x: the current frame has a valid opaque snapshot
};

[[vk::binding(30, 3)]] ConstantBuffer<SceneRefractionInfo> uSceneRefraction;

struct SceneRefractionRay
{
    float3 origin;
    float3 direction;
    float distanceInGlass;
    bool valid;
};

SceneRefractionRay MakeSceneRefractionRay(
    float3 position, float3 incident, float3 geometricNormal, float3 shadingNormal,
    float worldThickness, float ior, bool entering)
{
    SceneRefractionRay ray = {position, incident, 0.0, true};
    if (worldThickness <= 0.0)
        return ray;

    // A normal map changes the entry direction. Measure travel to the
    // approximate parallel exit plane along the geometric normal.
    if (dot(incident, geometricNormal) > 0.0)
    {
        geometricNormal = -geometricNormal;
        shadingNormal = -shadingNormal;
    }
    if (dot(incident, shadingNormal) >= 0.0)
        shadingNormal = geometricNormal;

    float eta = entering ? 1.0 / ior : ior;
    float3 refracted = refract(incident, shadingNormal, eta);
    if (!all(isfinite(refracted)) || dot(refracted, refracted) <= 1e-6)
    {
        ray.valid = false; // Total internal reflection has no transmitted ray.
        return ray;
    }
    float inward = -dot(refracted, geometricNormal);
    if (inward <= 1e-5)
    {
        refracted = refract(incident, geometricNormal, eta);
        inward = -dot(refracted, geometricNormal);
    }
    if (!all(isfinite(refracted)) || inward <= 1e-5)
    {
        ray.valid = false;
        return ray;
    }

    if (entering)
    {
        ray.distanceInGlass = worldThickness / inward;
        ray.origin += refracted * ray.distanceInGlass;
        // For parallel interfaces the emerging ray is parallel to the
        // incident ray. Only its origin shifts as it traverses the glass.
    }
    else
    {
        ray.direction = refracted;
    }
    ray.valid = all(isfinite(ray.origin)) && isfinite(ray.distanceInGlass);
    return ray;
}

float LoadSceneRefractionDepth(int2 pixel, uint sampleIndex)
{
#if defined(OIT_MULTISAMPLED_GATHER)
    return gSceneRefractionDepthMsaa.Load(pixel, int(sampleIndex));
#else
    return gSceneDepthTexture.Load(int3(pixel, 0));
#endif
}

bool SceneRefractionDepthBehind(float depth, float maximumDepth)
{
    return isfinite(depth) && depth > 0.0 && depth <= maximumDepth;
}

// Projected (UV, reverse depth) is a straight line between the endpoints
// after perspective division. Clip its parameter interval to the viewport.
bool ClipSceneRefractionSegment(float2 origin, float2 direction,
                                out float2 interval)
{
    interval = float2(0.0, 1.0);
    [unroll]
    for (uint axis = 0u; axis < 2u; ++axis)
    {
        if (abs(direction[axis]) < 1e-7)
        {
            if (origin[axis] < 0.0 || origin[axis] >= 1.0)
                return false;
            continue;
        }
        float2 edges = (float2(0.0, 1.0) - origin[axis]) / direction[axis];
        interval.x = max(interval.x, min(edges.x, edges.y));
        interval.y = min(interval.y, max(edges.x, edges.y));
    }
    return interval.x <= interval.y;
}

struct SceneRefractionHit
{
    float2 uv;
    float depth;
    float maximumDepth;
    bool valid;
};

SceneRefractionHit TraceSceneRefraction(SceneRefractionRay ray, float entryDepth,
                                       int2 extent, uint sampleIndex)
{
    SceneRefractionHit hit = {};
    float4 origin = mul(uCamera.viewProj, float4(ray.origin, 1.0));
    TemporalProjectedPoint start = temporalProjectSceneClip(origin);
    if (!start.valid)
        return hit;
    // A depth of zero is the reverse-Z clear value. Opaque samples at or in
    // front of the glass, including before the exit of a slab, are ineligible.
    hit.maximumDepth = min(start.reverseZDepth, entryDepth) - max(1e-7, entryDepth * 1e-5);
    if (hit.maximumDepth <= 0.0)
        return hit;

    float4 direction = mul(uCamera.viewProj, float4(ray.direction, 0.0));
    float4 farClip = direction;
    if (direction.z < 0.0)
        farClip = origin + direction * (-origin.z / direction.z);
    if (!all(isfinite(farClip)) || farClip.w <= 0.0)
        return hit;
    float2 farUv = temporalSceneNdcToUv(farClip.xy / farClip.w);
    float2 deltaUv = farUv - start.uv;
    float2 interval;
    if (!ClipSceneRefractionSegment(start.uv, deltaUv, interval))
        return hit;

    float2 span = abs(deltaUv) * float2(extent) * (interval.y - interval.x);
    const uint stepCount = uint(clamp(ceil(max(span.x, span.y)), 1.0, 32.0));
    float stepSize = (interval.y - interval.x) / float(stepCount);
    [loop]
    for (uint step = 0u; step < stepCount; ++step)
    {
        float segmentStart = interval.x + float(step) * stepSize;
        float segmentEnd = segmentStart + stepSize;
        float2 uv = start.uv + deltaUv * (segmentStart + 0.5 * stepSize);
        if (!temporalInsideImage(uv))
            continue;
        int2 pixel = min(int2(uv * float2(extent)), extent - 1);
        float depth = LoadSceneRefractionDepth(pixel, sampleIndex);
        if (!SceneRefractionDepthBehind(depth, hit.maximumDepth))
            continue;

        // Intersect the ray with the sampled depth plane and validate the
        // predicted texel. This avoids copying an unrelated silhouette into
        // the glass when the tracing step crosses a depth discontinuity.
        float t = 1.0 - depth / start.reverseZDepth;
        if (t < segmentStart - 1e-6 || t > segmentEnd + 1e-6)
            continue;
        float2 candidateUv = start.uv + deltaUv * t;
        if (!temporalInsideImage(candidateUv))
            continue;
        int2 candidatePixel = min(int2(candidateUv * float2(extent)), extent - 1);
        float candidateDepth = LoadSceneRefractionDepth(candidatePixel, sampleIndex);
        if (!SceneRefractionDepthBehind(candidateDepth, hit.maximumDepth) ||
            abs(candidateDepth - depth) > max(1e-7, depth * 0.001))
            continue;

        hit.uv = candidateUv;
        hit.depth = candidateDepth;
        hit.valid = true;
        break;
    }
    return hit;
}

float3 LoadSceneRefractionColor(int2 pixel, int2 extent, uint sampleIndex,
                                float maximumDepth, float3 fallback)
{
    if (any(pixel < 0) || any(pixel >= extent) ||
        !SceneRefractionDepthBehind(LoadSceneRefractionDepth(pixel, sampleIndex),
                                   maximumDepth))
        return fallback;
#if defined(OIT_MULTISAMPLED_GATHER)
    // HDR is already resolved. Reject a mixed foreground texel even when
    // the fragment's depth sample itself saw the background.
    uint width, height, sampleCount;
    gSceneRefractionDepthMsaa.GetDimensions(width, height, sampleCount);
    [loop]
    for (uint sample = 0u; sample < sampleCount; ++sample)
    {
        if (gSceneRefractionDepthMsaa.Load(pixel, int(sample)) > maximumDepth)
            return fallback;
    }
#endif
    return max(Finite3Or(gSceneRefractionColor.Load(int3(pixel, 0)).rgb, fallback),
               0.0.xxx);
}

float3 FilterSceneRefractionColor(float2 pixelCenter, int2 extent, uint sampleIndex,
                                  float maximumDepth, float3 fallback)
{
    float2 texel = pixelCenter - 0.5;
    int2 pixel = int2(floor(texel));
    float2 weight = frac(texel);
    float3 top = lerp(LoadSceneRefractionColor(pixel, extent, sampleIndex, maximumDepth, fallback),
                      LoadSceneRefractionColor(pixel + int2(1, 0), extent, sampleIndex, maximumDepth, fallback),
                      weight.x);
    float3 bottom = lerp(LoadSceneRefractionColor(pixel + int2(0, 1), extent, sampleIndex, maximumDepth, fallback),
                         LoadSceneRefractionColor(pixel + int2(1, 1), extent, sampleIndex, maximumDepth, fallback),
                         weight.x);
    return lerp(top, bottom, weight.y);
}

float3 SampleSceneRefraction(SceneRefractionRay ray, float entryDepth,
                             uint sampleIndex, float roughness, float ior,
                             float3 fallback)
{
    if (uSceneRefraction.state.x == 0u)
        return fallback;
    uint width, height;
    gSceneRefractionColor.GetDimensions(width, height);
    int2 extent = int2(width, height);
    SceneRefractionHit hit = TraceSceneRefraction(ray, entryDepth, extent, sampleIndex);
    if (!hit.valid)
        return fallback;

    float2 pixel = hit.uv * float2(extent);
    float3 color = FilterSceneRefractionColor(pixel, extent, sampleIndex,
                                              hit.maximumDepth, fallback);
    float blurRadius = 0.0;
    float3 background;
    if (roughness > 0.045 && TryReconstructWorldPosition(
            hit.uv, hit.depth, uCamera.inverseViewProj, background))
    {
        // The cone grows with the distance behind the surface. Index-matched
        // material has no transmission blur, and smooth sheets stay sharp.
        float travel = max(dot(background - ray.origin, ray.direction), 0.0);
        float radiusWorld = travel * roughness * roughness * saturate((ior - 1.0) * 2.0);
        float4 backgroundClip = mul(uCamera.viewProj, float4(background, 1.0));
        float pixelsPerUnit = 0.5 * float(height) * length(uCamera.viewProj[1].xyz) /
            max(backgroundClip.w, 1e-5);
        blurRadius = min(radiusWorld * pixelsPerUnit, 0.05 * float(min(width, height)));
    }
    if (blurRadius > 0.5)
    {
        const float2 offsets[8] = {
            float2(0.50, 0.00), float2(-0.50, 0.00), float2(0.00, 0.50), float2(0.00, -0.50),
            float2(0.70, 0.70), float2(-0.70, 0.70), float2(0.70, -0.70), float2(-0.70, -0.70)
        };
        color *= 2.0;
        [loop]
        for (uint tap = 0u; tap < 8u; ++tap)
            color += FilterSceneRefractionColor(pixel + offsets[tap] * blurRadius,
                                                extent, sampleIndex, hit.maximumDepth, fallback);
        color *= 0.1;
    }
    float2 edge = min(pixel, float2(extent) - pixel);
    return lerp(fallback, color, saturate(min(edge.x, edge.y) / 6.0));
}
