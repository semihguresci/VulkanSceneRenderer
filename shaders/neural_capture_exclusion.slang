#pragma once

struct NeuralCaptureExclusionRegion
{
    float4 low;
    float4 high;
};

bool NeuralCaptureExcludes(NeuralCaptureExclusionRegion* regions, uint count, float3 projectMetres)
{
    [loop] for (uint index = 0u; index < count; ++index)
    {
        const NeuralCaptureExclusionRegion region = regions[index];
        if (all(projectMetres >= region.low.xyz) && all(projectMetres <= region.high.xyz))
            return true;
    }
    return false;
}
