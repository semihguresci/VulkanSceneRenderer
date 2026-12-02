#include "lighting_structs.slang"
#define SCENE_CLIP_SET 2
#include "scene_clip_common.slang"
#undef SCENE_CLIP_SET
#define OIT_WRITE_SET 1
#include "oit_write_common.slang"
#undef OIT_WRITE_SET

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> camera;
[[vk::binding(0, 2)]] Texture2D<float> opaqueDepth;

struct RadianceFieldConstants
{
    column_major float4x4 gridFromWorld;
    float* samples;
    uint coefficientCount;
    uint flags; // bit 0: orthographic, bit 1: section plane enabled
    uint4 dimensions;
    float4 trainingExtent;
    float4 sectionPlane;
};
[[vk::push_constant]] ConstantBuffer<RadianceFieldConstants> field;

[shader("vertex")]
float4 vertMain(uint vertex : SV_VertexID) : SV_Position
{
    return float4(vertex == 1u ? 3.0 : -1.0, vertex == 2u ? 3.0 : -1.0, 0.0, 1.0);
}

bool IntersectGrid(float3 origin, float3 direction, inout float entry, inout float exit)
{
    [unroll]
    for (uint axis = 0u; axis < 3u; ++axis)
    {
        if (direction[axis] == 0.0)
        {
            if (origin[axis] < 0.0 || origin[axis] > 1.0)
                return false;
        }
        else
        {
            const float a = -origin[axis] / direction[axis];
            const float b = (1.0 - origin[axis]) / direction[axis];
            entry = max(entry, min(a, b));
            exit = min(exit, max(a, b));
        }
    }
    return exit > entry;
}

float3 WorldAtDepth(float2 ndc, float depth)
{
    const float4 point = mul(camera.inverseViewProj, float4(ndc, depth, 1.0));
    return point.xyz / point.w;
}

bool ClipRayAgainstPlane(float4 plane, float3 origin, float3 direction, inout float entry, inout float exit)
{
    const float distance = dot(plane.xyz, origin) + plane.w;
    const float slope = dot(plane.xyz, direction);
    if (slope == 0.0)
        return distance >= 0.0;
    const float crossing = -distance / slope;
    if (slope > 0.0)
        entry = max(entry, crossing);
    else
        exit = min(exit, crossing);
    return exit > entry;
}

struct RadianceBasis
{
    float weights[9];
};

RadianceBasis ViewBasis(float3 direction)
{
    const float x = direction.x, y = direction.y, z = direction.z;
    RadianceBasis basis;
    basis.weights[0] = 1.0; // The baked DC coefficient stores linear RGB directly.
    basis.weights[1] = -0.4886025119 * y;
    basis.weights[2] = 0.4886025119 * z;
    basis.weights[3] = -0.4886025119 * x;
    basis.weights[4] = 1.0925484306 * x * y;
    basis.weights[5] = -1.0925484306 * y * z;
    basis.weights[6] = 0.3153915653 * (2.0 * z * z - x * x - y * y);
    basis.weights[7] = -1.0925484306 * x * z;
    basis.weights[8] = 0.5462742153 * (x * x - y * y);
    return basis;
}

float4 SampleGrid(float3 uvw, RadianceBasis basis)
{
    const uint3 cells = field.dimensions.xyz - 1u;
    const float3 coordinate = saturate(uvw) * float3(cells);
    const uint3 lo = uint3(floor(coordinate));
    const uint3 hi = min(lo + 1u, cells);
    const float3 fraction = coordinate - float3(lo);
    const uint stride = 1u + 3u * field.coefficientCount;
    float4 sampleValue = 0.0.xxxx;
    [unroll]
    for (uint corner = 0u; corner < 8u; ++corner)
    {
        const uint3 index = uint3((corner & 1u) != 0u ? hi.x : lo.x,
                                 (corner & 2u) != 0u ? hi.y : lo.y,
                                 (corner & 4u) != 0u ? hi.z : lo.z);
        const float3 weights = float3((corner & 1u) != 0u ? fraction.x : 1.0 - fraction.x,
                                      (corner & 2u) != 0u ? fraction.y : 1.0 - fraction.y,
                                      (corner & 4u) != 0u ? fraction.z : 1.0 - fraction.z);
        const float mix = weights.x * weights.y * weights.z;
        if (mix == 0.0)
            continue;
        const uint offset = stride * (index.x + field.dimensions.x * (index.y + field.dimensions.y * index.z));
        let sampleData = field.samples + offset;
        sampleValue.a += mix * sampleData[0];
        [loop]
        for (uint coefficient = 0u; coefficient < field.coefficientCount; ++coefficient)
        {
            const uint channel = 1u + 3u * coefficient;
            sampleValue.rgb += (mix * basis.weights[coefficient]) *
                float3(sampleData[channel], sampleData[channel + 1u], sampleData[channel + 2u]);
        }
    }
    return sampleValue;
}

[shader("fragment")]
void fragMain(float4 position : SV_Position)
{
    const uint2 pixel = uint2(position.xy);
    if (!OitPixelCanReserve(pixel))
        return;
    const float2 ndc = position.xy * camera.renderExtent.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    const float3 nearPoint = WorldAtDepth(ndc, 1.0);
    const bool orthographic = (field.flags & 1u) != 0u;
    const float3 origin = orthographic ? nearPoint : camera.cameraWorldPosition.xyz;
    const float3 direction = normalize(WorldAtDepth(ndc, 0.5) - origin);
    const float3 gridOrigin = mul(field.gridFromWorld, float4(origin, 1.0)).xyz;
    const float3 gridDirection = mul(field.gridFromWorld, float4(direction, 0.0)).xyz;
    const float3 trainingDirection = gridDirection * field.trainingExtent.xyz;
    const float trainingPerMetre = length(trainingDirection);
    if (!all(isfinite(gridOrigin)) || !all(isfinite(gridDirection)) ||
        !isfinite(trainingPerMetre) || trainingPerMetre <= 0.0)
        return;

    float entry = max(0.0, dot(nearPoint - origin, direction));
    const float4 farPoint = mul(camera.inverseViewProj, float4(ndc, 0.0, 1.0));
    float exit = farPoint.w > 0.0 && all(isfinite(farPoint))
        ? dot(farPoint.xyz / farPoint.w - origin, direction) : 1.0e30;
    if (!IntersectGrid(gridOrigin, gridDirection, entry, exit))
        return;
    const float depth = opaqueDepth.Load(int3(pixel, 0));
    if (depth > 0.0)
        exit = min(exit, dot(WorldAtDepth(ndc, depth) - origin, direction));
    if (exit <= entry)
        return;
    if ((field.flags & 2u) != 0u && !ClipRayAgainstPlane(field.sectionPlane, origin, direction, entry, exit))
        return;
    const BoxClipState box = MakeSceneBoxClipState(uSceneClip);
    if (box.enabled != 0u && box.invert == 0u)
    {
        [loop]
        for (uint plane = 0u; plane < min(box.planeCount, 6u); ++plane)
            if (!ClipRayAgainstPlane(box.planes[plane], origin, direction, entry, exit))
                return;
    }

    const float span = exit - entry;
    const float3 crossedCells = abs(gridDirection * span) * float3(field.dimensions.xyz - 1u);
    const float longest = max(crossedCells.x, max(crossedCells.y, crossedCells.z));
    const uint steps = uint(clamp(ceil(longest * 2.0), 1.0, float(field.dimensions.w)));
    const float stepMetres = span / float(steps);
    const float stepTraining = stepMetres * trainingPerMetre;
    if (stepTraining <= 0.0)
        return;
    const RadianceBasis basis = ViewBasis(trainingDirection / trainingPerMetre);
    float3 premultiplied = 0.0.xxx;
    float coverage = 0.0;
    float hit = 0.0;
    [loop]
    for (uint i = 0u; i < steps && coverage < 0.9995; ++i)
    {
        const float fraction = (float(i) + 0.5) / float(steps);
        const float distance = entry + fraction * span;
        const float3 world = origin + distance * direction;
        if (box.invert != 0u && BoxClipPlanesClip(world, box))
            continue;
        const float4 sampleValue = SampleGrid(gridOrigin + distance * gridDirection, basis);
        if (sampleValue.a <= 0.0)
            continue;
        const float opticalDepth = min(sampleValue.a * stepTraining, 80.0);
        const float alpha = opticalDepth < 1.0e-3
            ? opticalDepth * (1.0 - 0.5 * opticalDepth)
            : 1.0 - exp(-opticalDepth);
        const float weight = (1.0 - coverage) * alpha;
        premultiplied += weight * max(sampleValue.rgb, 0.0.xxx);
        coverage += weight;
        hit += weight * fraction;
    }
    if (coverage <= 1.0e-5 || !all(isfinite(premultiplied)))
        return;

    // OIT expects straight linear color. The integrated coverage and weighted
    // hit position let the existing compositor sort this volume as one layer.
    const float estimatedDistance = entry + span * (hit / coverage);
    const float4 clip = mul(camera.viewProj, float4(origin + direction * estimatedDistance, 1.0));
    const uint node = AllocateOitNode(pixel);
    if (node != INVALID_NODE_INDEX)
        AppendOitNode(pixel, node, clip.z / clip.w, float4(premultiplied / coverage, coverage));
}
