#include "lighting_structs.slang"
#include "neural_capture_exclusion.slang"
#define SCENE_CLIP_SET 2
#include "scene_clip_common.slang"
#undef SCENE_CLIP_SET
#define OIT_WRITE_SET 1
#include "oit_write_common.slang"
#undef OIT_WRITE_SET
#define OIT_SELECTION_NODES transparentNodes
#include "oit_select_common.slang"
#undef OIT_SELECTION_NODES

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> camera;
[[vk::binding(0, 2)]] Texture2D<float> opaqueDepth;

struct RadianceFieldConstants
{
    column_major float4x4 gridFromWorld;
    float* samples;
    NeuralCaptureExclusionRegion* exclusions;
    uint4 dimensions;
    float3 trainingExtent;
    // Bits 0 through 2 are orthographic, section and opaque occlusion inspection.
    // Bits 8–15 count SH coefficients, bits 16–31 count capture exclusion boxes.
    uint flags;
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
    const uint coefficientCount = (field.flags >> 8u) & 0xffu;
    const uint stride = 1u + 3u * coefficientCount;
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
        for (uint coefficient = 0u; coefficient < coefficientCount; ++coefficient)
        {
            const uint channel = 1u + 3u * coefficient;
            sampleValue.rgb += (mix * basis.weights[coefficient]) *
                float3(sampleData[channel], sampleData[channel + 1u], sampleData[channel + 2u]);
        }
    }
    return sampleValue;
}

// Bound extra storage per pixel and leave space for the layers already selected
// by the resolve. A full list retains the original one-layer volume estimate.
static const uint kMaxRadianceFieldCuts = 7u;

struct RadianceFieldCuts
{
    float distances[kMaxRadianceFieldCuts];
    float depths[kMaxRadianceFieldCuts];
    uint count;
};

RadianceFieldCuts SelectRadianceFieldCuts(uint head, float2 ndc, float3 origin,
                                         float3 direction, float entry, float exit)
{
    RadianceFieldCuts cuts;
    cuts.count = 0u;
    if (head == INVALID_NODE_INDEX)
        return cuts;

    // Radiance fields gather against the single-sample list. A nearly full
    // list has no room for splits, so avoid sorting dense splat footprints.
    uint sceneLayers = 0u;
    [loop] for (uint node = head; node < uOit.nodeCapacity; node = transparentNodes[node].next)
    {
        if (++sceneLayers >= MAX_OIT_NODES_PER_PIXEL - 1u)
            return cuts;
    }
    const OitSortedNodes layers = SelectNearestOitNodes(head, uOit.nodeCapacity, true);
    const uint maxCuts = min(kMaxRadianceFieldCuts, MAX_OIT_NODES_PER_PIXEL - layers.count - 1u);
    // Keep authored transparent surfaces when splat footprints fill the list.
    [loop] for (uint source = 0u; source < 2u && cuts.count < maxCuts; ++source)
    {
        [loop] for (uint i = 0u; i < layers.count && cuts.count < maxCuts; ++i)
        {
            const TransparentNode node = transparentNodes[layers.indices[i]];
            if ((node.flags & (OIT_NODE_DISPLAY_OVERLAY | OIT_NODE_NEURAL_RADIANCE_FIELD)) != 0u ||
                !(node.depth > 0.0 && node.depth <= 1.0) || !(node.color.a > 0.0))
                continue;
            const uint sourceFlags = source == 0u ? OIT_NODE_MESH_TRANSPARENCY :
                OIT_NODE_NEURAL_GAUSSIAN | OIT_NODE_SRGB_GAUSSIAN;
            if ((node.flags & sourceFlags) == 0u)
                continue;
            const float distance = dot(WorldAtDepth(ndc, node.depth) - origin, direction);
            if (!(distance > entry && distance < exit))
                continue;

            uint insertion = 0u;
            [loop] while (insertion < cuts.count && cuts.distances[insertion] < distance)
                ++insertion;
            if (insertion < cuts.count && cuts.distances[insertion] == distance)
                continue;
            [loop] for (uint move = cuts.count; move > insertion; --move)
            {
                cuts.distances[move] = cuts.distances[move - 1u];
                cuts.depths[move] = cuts.depths[move - 1u];
            }
            cuts.distances[insertion] = distance;
            cuts.depths[insertion] = node.depth;
            ++cuts.count;
        }
    }
    return cuts;
}

struct RadianceFieldIntegral
{
    float3 premultiplied;
    float coverage;
    float hit;
};

void IntegrateRadianceFieldPiece(float4 sampleValue, float trainingLength, float fraction,
                                 inout RadianceFieldIntegral integral)
{
    if (!(trainingLength > 0.0) || !(sampleValue.a > 0.0))
        return;
    const float opticalDepth = min(sampleValue.a * trainingLength, 80.0);
    const float alpha = opticalDepth < 1.0e-3
        ? opticalDepth * (1.0 - 0.5 * opticalDepth)
        : 1.0 - exp(-opticalDepth);
    const float weight = (1.0 - integral.coverage) * alpha;
    integral.premultiplied += weight * max(sampleValue.rgb, 0.0.xxx);
    integral.coverage += weight;
    integral.hit += weight * fraction;
}

void EmitRadianceFieldInterval(uint2 pixel, float3 origin, float3 direction, float entry, float span,
                               float nearDepth, float farDepth, RadianceFieldIntegral integral)
{
    if (integral.coverage <= 1.0e-5 || !all(isfinite(integral.premultiplied)))
        return;

    const float estimatedDistance = entry + span * (integral.hit / integral.coverage);
    const float4 clip = mul(camera.viewProj, float4(origin + direction * estimatedDistance, 1.0));
    float depth = clip.z / clip.w;
    // Keep this representative depth strictly on the integrated side of a
    // surface when projection to the hardware depth format rounds to a tie.
    const float minDepth = farDepth > 0.0 ? asfloat(asuint(farDepth) + 1u) : 0.0;
    const float maxDepth = nearDepth < 1.0 ? asfloat(asuint(nearDepth) - 1u) : 1.0;
    if (minDepth <= maxDepth)
        depth = clamp(depth, minDepth, maxDepth);

    const uint node = AllocateOitNode(pixel);
    if (node != INVALID_NODE_INDEX)
        AppendOitNode(pixel, node, depth,
                      float4(integral.premultiplied / integral.coverage, integral.coverage),
                      OIT_NODE_NEURAL_RADIANCE_FIELD);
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
    const float3 trainingDirection = gridDirection * field.trainingExtent;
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
    const bool inspectOcclusion = (field.flags & 4u) != 0u;
    const bool hasOpaqueDepth = depth > 0.0 && depth <= 1.0;
    const float opaqueDistance = hasOpaqueDepth ? dot(WorldAtDepth(ndc, depth) - origin, direction) : exit;
    if (!inspectOcclusion && hasOpaqueDepth)
        exit = min(exit, opaqueDistance);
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
    RadianceFieldCuts cuts;
    if (inspectOcclusion)
    {
        cuts.count = 0u;
        // Preserve independent front and hidden opacity even when the visible
        // part of the ray is already opaque. This view needs only the wall cut.
        if (hasOpaqueDepth && opaqueDistance > entry && opaqueDistance < exit)
        {
            cuts.distances[0] = opaqueDistance;
            cuts.depths[0] = depth;
            cuts.count = 1u;
        }
    }
    else
        cuts = SelectRadianceFieldCuts(headPointerImage[pixel], ndc, origin, direction, entry, exit);
    const uint exclusionCount = field.flags >> 16u;
    RadianceFieldIntegral integral = {};
    float remaining = 1.0;
    float stepBegin = entry;
    float nearDepth = 1.0;
    uint cut = 0u;
    [loop]
    for (uint i = 0u; i < steps && (inspectOcclusion || remaining * (1.0 - integral.coverage) > 0.0005); ++i)
    {
        const float fraction = (float(i) + 0.5) / float(steps);
        const float distance = entry + fraction * span;
        const float3 world = origin + distance * direction;
        const bool excluded = (box.invert != 0u && BoxClipPlanesClip(world, box)) ||
            NeuralCaptureExcludes(field.exclusions, exclusionCount, world);
        const float4 sampleValue = excluded ? 0.0.xxxx : SampleGrid(gridOrigin + distance * gridDirection, basis);
        const float stepEnd = i + 1u == steps ? exit : entry + float(i + 1u) * stepMetres;
        float pieceBegin = stepBegin;
        // Keep the original sample lattice. A surface divides the current
        // optical thickness between two conditional-alpha intervals.
        [loop] while (cut < cuts.count)
        {
            const float boundary = cuts.distances[cut];
            if (boundary > stepEnd)
                break;
            const float length = max(boundary - pieceBegin, 0.0);
            IntegrateRadianceFieldPiece(sampleValue, length * trainingPerMetre,
                                       (pieceBegin - entry + 0.5 * length) / span, integral);
            EmitRadianceFieldInterval(pixel, origin, direction, entry, span, nearDepth, cuts.depths[cut], integral);
            remaining *= 1.0 - integral.coverage;
            integral = {};
            nearDepth = cuts.depths[cut];
            pieceBegin = boundary;
            ++cut;
        }
        if (pieceBegin == stepBegin)
            IntegrateRadianceFieldPiece(sampleValue, stepTraining, fraction, integral);
        else
        {
            const float length = max(stepEnd - pieceBegin, 0.0);
            IntegrateRadianceFieldPiece(sampleValue, length * trainingPerMetre,
                                       (pieceBegin - entry + 0.5 * length) / span, integral);
        }
        stepBegin = stepEnd;
    }
    float farDepth = 0.0;
    if (cut < cuts.count)
        farDepth = cuts.depths[cut];
    EmitRadianceFieldInterval(pixel, origin, direction, entry, span, nearDepth, farDepth, integral);
}
