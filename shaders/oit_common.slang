#pragma once

static const uint INVALID_NODE_INDEX = 0xffffffffu;
static const uint MAX_OIT_NODES_PER_PIXEL = 64u;
static const uint OIT_COUNTER_STRIPE_COUNT = 64u;
static const uint OIT_COUNTER_OVERFLOW_INDEX = OIT_COUNTER_STRIPE_COUNT;
static const uint OIT_NODE_DISPLAY_OVERLAY = 1u;
// Bit zero filters display overlays in diagnostic views. The next three bits
// order cap fill, hatch, ordinary overlays and selection from back to front.
static const uint OIT_NODE_OVERLAY_PRIORITY_MASK = 0xeu;
static const uint OIT_NODE_STANDARD_OVERLAY = OIT_NODE_DISPLAY_OVERLAY | (3u << 1u);
// Zero denotes the single-sample list. Tags 1 through 64 identify an MSAA
// sample without changing the node stride or consuming overlay priority bits.
static const uint OIT_NODE_SAMPLE_MASK = 0x7f0u;
static const uint OIT_NODE_SRGB_GAUSSIAN = 1u << 11u;
static const uint OIT_NODE_NEURAL_GAUSSIAN = 1u << 12u;
static const uint OIT_NODE_NEURAL_RADIANCE_FIELD = 1u << 13u;
static const uint OIT_NODE_MESH_TRANSPARENCY = 1u << 14u;

uint OitSampleFlags(uint sampleIndex)
{
    return (sampleIndex + 1u) << 4u;
}

struct TransparentNode
{
    float4 color;
    float depth;
    uint next;
    uint flags;
    uint fogSortRank;
};

float3 OitEncodeSrgb(float3 linear)
{
    const float3 magnitude = abs(linear);
    const float3 encoded = select(magnitude <= 0.0031308,
        12.92 * magnitude, 1.055 * pow(magnitude, 1.0 / 2.4) - 0.055);
    return sign(linear) * encoded;
}

float3 OitDecodeSrgb(float3 encoded)
{
    const float3 magnitude = abs(encoded);
    const float3 linear = select(magnitude <= 0.04045,
        magnitude / 12.92, pow((magnitude + 0.055) / 1.055, 2.4));
    return sign(encoded) * linear;
}

bool OitNodeUsesSrgb(TransparentNode node)
{
    return (node.flags & OIT_NODE_SRGB_GAUSSIAN) != 0u;
}

float3 OitNodeLinearColor(TransparentNode node)
{
    return OitNodeUsesSrgb(node) ? OitDecodeSrgb(node.color.rgb) : node.color.rgb;
}

bool OitNodePrecedes(TransparentNode a, TransparentNode b)
{
    float aDepth = isfinite(a.depth) ? a.depth : 0.0;
    float bDepth = isfinite(b.depth) ? b.depth : 0.0;
    if (aDepth != bDepth)
        return aDepth > bDepth;
    // Preserve the overlay layer order at equal reverse-Z depth.
    uint aPriority = a.flags & OIT_NODE_OVERLAY_PRIORITY_MASK;
    uint bPriority = b.flags & OIT_NODE_OVERLAY_PRIORITY_MASK;
    if (aPriority != bPriority)
        return aPriority > bPriority;

    // Fog changes the selected nodes' RGB. Retain their pre-fog ordering
    // and membership when the color resolve selects from the same list.
    if (a.fogSortRank != b.fogSortRank)
        return a.fogSortRank != 0u && (b.fogSortRank == 0u || a.fogSortRank < b.fogSortRank);

    // Coincident surfaces have no depth order. Prefer greater coverage, then
    // use color to make equal-coverage blending independent of insertion order.
    float aAlpha = isfinite(a.color.a) ? saturate(a.color.a) : 0.0;
    float bAlpha = isfinite(b.color.a) ? saturate(b.color.a) : 0.0;
    if (aAlpha != bAlpha)
        return aAlpha > bAlpha;

    float3 aRgb = all(isfinite(a.color.rgb)) ? a.color.rgb : 0.0.xxx;
    float3 bRgb = all(isfinite(b.color.rgb)) ? b.color.rgb : 0.0.xxx;
    if (aRgb.r != bRgb.r)
        return aRgb.r > bRgb.r;
    if (aRgb.g != bRgb.g)
        return aRgb.g > bRgb.g;
    if (aRgb.b != bRgb.b)
        return aRgb.b > bRgb.b;
    // Identical numeric triples in different transfer spaces are different colors.
    return OitNodeUsesSrgb(a) && !OitNodeUsesSrgb(b);
}

struct OitMetadataBuffer
{
    uint nodeCapacity;
    uint viewportWidth;
    uint viewportHeight;
    uint counterLimit;
};
