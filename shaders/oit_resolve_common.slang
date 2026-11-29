#pragma once
#define OIT_SELECTION_NODES transparentNodes
#include "oit_select_common.slang"
#undef OIT_SELECTION_NODES

float4 CompositeAuthoredColor(float3 sceneColor, uint sortedIndices[MAX_OIT_NODES_PER_PIXEL], uint nodeCount,
                               out float3 transparentColor, out float revealage)
{
    float3 blended = sceneColor;
    transparentColor = 0.0.xxx;
    revealage = 1.0;
    bool encoded = false;
    [loop] for (uint i = nodeCount; i > 0u; --i)
    {
        const TransparentNode node = transparentNodes[sortedIndices[i - 1u]];
        const bool nextEncoded = OitNodeUsesSrgb(node);
        if (encoded != nextEncoded)
        {
            blended = nextEncoded ? OitEncodeSrgb(blended) : OitDecodeSrgb(blended);
            transparentColor = nextEncoded ? OitEncodeSrgb(transparentColor) : OitDecodeSrgb(transparentColor);
            encoded = nextEncoded;
        }
        const float alpha = saturate(FiniteOr(node.color.a, 0.0));
        const float3 color = FiniteColorOr(node.color.rgb, 0.0.xxx);
        blended = lerp(blended, color, alpha);
        transparentColor = lerp(transparentColor, color, alpha);
        revealage *= 1.0 - alpha;
    }
    transparentColor = FiniteColorOr(encoded ? OitDecodeSrgb(transparentColor) : transparentColor, 0.0.xxx);
    return float4(FiniteColorOr(encoded ? OitDecodeSrgb(blended) : blended, sceneColor), 1.0);
}

float4 CompositeFrontToBack(float3 sceneColor, uint sortedIndices[MAX_OIT_NODES_PER_PIXEL], uint nodeCount,
                            out float3 transparentColor, out float revealage)
{
    // Transparent nodes are already sorted nearest-to-farthest by the caller.
    // Front-to-back compositing lets revealage track how much opaque scene
    // color remains visible through the accumulated alpha.
    float3 safeSceneColor = FiniteColorOr(sceneColor, 0.0.xxx);
    float3 accumColor = 0.0.xxx;
    float accumAlpha = 0.0;

    for (uint i = 0u; i < nodeCount; ++i)
    {
        TransparentNode node = transparentNodes[sortedIndices[i]];
        if (OitNodeUsesSrgb(node))
            return CompositeAuthoredColor(safeSceneColor, sortedIndices, nodeCount, transparentColor, revealage);
        float alpha = saturate(FiniteOr(node.color.a, 0.0));
        float weight =
            saturate(FiniteOr((1.0 - accumAlpha) * alpha, 0.0));
        accumColor += FiniteColorOr(node.color.rgb, 0.0.xxx) * weight;
        accumAlpha = saturate(FiniteOr(accumAlpha + weight, accumAlpha));
    }

    transparentColor = FiniteColorOr(accumColor, 0.0.xxx);
    revealage = saturate(FiniteOr(1.0 - accumAlpha, 1.0));
    return float4(FiniteColorOr(accumColor + safeSceneColor * revealage,
                                safeSceneColor),
                  1.0);
}

struct OitResolveResult
{
    float3 compositedColor;
    float3 transparentColor;
    float revealage;
};

uint LoadOitHead(uint2 pixelCoord)
{
    if (pixelCoord.x >= uOit.viewportWidth || pixelCoord.y >= uOit.viewportHeight)
        return INVALID_NODE_INDEX;
    return headPointerImage.Load(int2(pixelCoord));
}

OitResolveResult ResolveOitList(uint head, float3 sceneColor,
                                bool includeDisplayOverlays, uint sampleFlags = 0u)
{
    OitResolveResult result;
    result.compositedColor = FiniteColorOr(sceneColor, 0.0.xxx);
    result.transparentColor = 0.0.xxx;
    result.revealage = 1.0;

    if (head == INVALID_NODE_INDEX)
        return result;

    OitSortedNodes selected = SelectNearestOitNodes(head, uOit.nodeCapacity, includeDisplayOverlays, sampleFlags);
    if (selected.count > 0u)
    {
        float4 composited = CompositeFrontToBack(
            sceneColor, selected.indices, selected.count,
            result.transparentColor, result.revealage);
        result.compositedColor = composited.rgb;
    }
    return result;
}

OitResolveResult ResolveOitPixel(uint2 pixelCoord, float3 sceneColor,
                                 bool includeDisplayOverlays)
{
    return ResolveOitList(LoadOitHead(pixelCoord), sceneColor, includeDisplayOverlays);
}

