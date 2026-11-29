#pragma once
#include "oit_common.slang"

[[vk::binding(0, OIT_WRITE_SET)]] RWTexture2D<uint> headPointerImage;
[[vk::binding(1, OIT_WRITE_SET)]] RWStructuredBuffer<TransparentNode> transparentNodes;
[[vk::binding(2, OIT_WRITE_SET)]] RWStructuredBuffer<uint> nodeCounter;
[[vk::binding(3, OIT_WRITE_SET)]] ConstantBuffer<OitMetadataBuffer> uOit;

bool OitPixelCanReserve(uint2 pixel)
{
    return pixel.x < uOit.viewportWidth && pixel.y < uOit.viewportHeight &&
        uOit.nodeCapacity != 0u && !IsHelperLane();
}

uint OitReservedNodeIndex(uint stripe, uint ordinal)
{
    // Check before multiplying. A valid counter ordinal may still be too
    // large to represent its node index as a uint.
    const uint stripeCapacity = (uOit.nodeCapacity - 1u - stripe) / OIT_COUNTER_STRIPE_COUNT + 1u;
    if (ordinal < stripeCapacity)
        return ordinal * OIT_COUNTER_STRIPE_COUNT + stripe;
    // One fragment per stripe is sufficient to flag any dropped nodes.
    if (ordinal == stripeCapacity)
        InterlockedOr(nodeCounter[OIT_COUNTER_OVERFLOW_INDEX], 1u);
    return INVALID_NODE_INDEX;
}

uint AllocateOitNode(uint2 pixel)
{
    if (!OitPixelCanReserve(pixel))
        return INVALID_NODE_INDEX;

    // Interleave neighboring pixels across independent counters. Saturation
    // preserves overflow demand without ever reusing an index in this frame.
    const uint stripe = (pixel.x + 23u * pixel.y) % min(OIT_COUNTER_STRIPE_COUNT, uOit.nodeCapacity);
    const uint stripeLimit = (uOit.counterLimit - 2u - stripe) / OIT_COUNTER_STRIPE_COUNT + 2u;
    uint ordinal;
    InterlockedAdd(nodeCounter[stripe], 0u, ordinal);
    [loop]
    while (ordinal < stripeLimit)
    {
        uint previousCount;
        InterlockedCompareExchange(nodeCounter[stripe], ordinal, ordinal + 1u, previousCount);
        if (previousCount == ordinal)
            break;
        ordinal = previousCount;
    }
    return OitReservedNodeIndex(stripe, ordinal);
}

uint AllocateBoundedOitNode(uint2 pixel)
{
    if (uOit.nodeCapacity < OIT_COUNTER_STRIPE_COUNT)
        return AllocateOitNode(pixel);
    if (!OitPixelCanReserve(pixel))
        return INVALID_NODE_INDEX;

    // The splat pass bounds its entire raster workload before opting in,
    // so a counter cannot wrap even after exhausting its stripe.
    const uint stripe = (pixel.x + 23u * pixel.y) % OIT_COUNTER_STRIPE_COUNT;
    uint ordinal;
    InterlockedAdd(nodeCounter[stripe], 1u, ordinal);
    return OitReservedNodeIndex(stripe, ordinal);
}

void AppendOitNode(uint2 pixel, uint nodeIndex, float depth, float4 color,
                   uint flags = 0u)
{
    TransparentNode node;
    node.color = float4(color.rgb, saturate(color.a));
    node.depth = saturate(depth);
    node.flags = flags;
    node.fogSortRank = 0u;
    uint previousHead = INVALID_NODE_INDEX;
    InterlockedExchange(headPointerImage[pixel], nodeIndex, previousHead);
    node.next = previousHead;
    transparentNodes[nodeIndex] = node;
}
