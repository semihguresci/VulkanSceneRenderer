#pragma once

#if defined(DEBUG_OVERLAY_OIT)
#define OIT_WRITE_SET 1
#include "oit_write_common.slang"

void AppendDebugOverlayOit(float4 position, float4 color, float depth)
{
    if (color.a <= 0.0)
        return;

    uint2 pixel = uint2(position.xy);
    uint nodeIndex = AllocateOitNode(pixel);
    if (nodeIndex != INVALID_NODE_INDEX)
        AppendOitNode(pixel, nodeIndex, depth, color, OIT_NODE_STANDARD_OVERLAY);
}
#endif
