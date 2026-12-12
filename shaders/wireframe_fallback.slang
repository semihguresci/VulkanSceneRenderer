#include "lighting_structs.slang"
#include "push_constants_common.slang"
#include "object_data_common.slang"
#include "material_data_common.slang"

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
[[vk::binding(1, 0)]] StructuredBuffer<ObjectBuffer> uObjects;
[[vk::binding(2, 0)]] SamplerState materialSamplers[];
[[vk::binding(3, 0)]] StructuredBuffer<GpuMaterial> uMaterials;
[[vk::binding(4, 0)]] StructuredBuffer<GpuTextureMetadata> uTextureMetadata;
[[vk::binding(5, 0)]] Texture2D materialTextures[MATERIAL_TEXTURE_DESCRIPTOR_COUNT];

#if defined(BIM_SECTION_GRID_DISPLAY_DEPTH)
[[vk::binding(6, 1)]] Texture2D<float> sectionGridSceneDepth;
#endif

#include "scene_clip_common.slang"
#include "object_index_common.slang"
#include "pbr_material_common.slang"
#if defined(BIM_ISSUE_MARKER_OIT)
#define OIT_WRITE_SET 1
#include "oit_write_common.slang"
[[vk::constant_id(1)]] const uint kOitNodeFlags = OIT_NODE_STANDARD_OVERLAY;
[[vk::constant_id(2)]] const uint kOitForceNearest = 0u;
#endif

[[vk::push_constant]]
ConstantBuffer<WireframePushConstants> pc;

struct VSInput
{
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(2)]] float2 inTexCoord;
    [[vk::location(3)]] float3 inNormal;
};

struct VSOutput
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos;
};

struct GSOutput
{
    float4 pos : SV_Position;
    noperspective [[vk::location(0)]] float3 bary;
    [[vk::location(1)]] float3 worldPos;
};

#if defined(OIT_MULTISAMPLED_GATHER)
struct PSInput
{
    float4 pos : SV_Position;
    noperspective [[vk::location(0)]] float3 bary;
    [[vk::location(1)]] sample float3 worldPos;
};
#endif

[shader("vertex")]
VSOutput vertMain(VSInput input, uint instanceID : SV_InstanceID,
                  uint startInstance : SV_StartInstanceLocation)
{
    VSOutput output;
    uint objectIndex = ResolveObjectIndex(pc.objectIndex, instanceID, startInstance);
    ObjectBuffer obj = uObjects[objectIndex];
    GpuMaterial material = uMaterials[obj.objectInfo.x];
    float3 objectPosition = ApplyHeightDisplacement(
        input.inPosition, input.inNormal, input.inTexCoord,
        material.heightTextureIndex, material.heightTextureTransform,
        material.heightScale,
        material.heightOffset);
    float4 worldPos = mul(obj.model, float4(objectPosition, 1.0));
    output.pos = mul((pc.viewFlags & kWireframeUnjitteredCamera) != 0u && uCamera.temporalInfo.w != 0u
                         ? uCamera.unjitteredViewProj : uCamera.viewProj, worldPos);
    output.worldPos = worldPos.xyz;
    return output;
}

[shader("geometry")]
[maxvertexcount(3)]
void geomMain(triangle VSOutput input[3], inout TriangleStream<GSOutput> stream)
{
    GSOutput out0;
    out0.pos = input[0].pos;
    out0.bary = float3(1.0, 0.0, 0.0);
    out0.worldPos = input[0].worldPos;
    stream.Append(out0);

    GSOutput out1;
    out1.pos = input[1].pos;
    out1.bary = float3(0.0, 1.0, 0.0);
    out1.worldPos = input[1].worldPos;
    stream.Append(out1);

    GSOutput out2;
    out2.pos = input[2].pos;
    out2.bary = float3(0.0, 0.0, 1.0);
    out2.worldPos = input[2].worldPos;
    stream.Append(out2);

    stream.RestartStrip();
}

#if defined(BIM_ISSUE_MARKER_OIT)
[earlydepthstencil]
#endif
[shader("fragment")]
#if defined(OIT_MULTISAMPLED_GATHER)
float4 fragMain(PSInput input, uint sampleIndex : SV_SampleIndex) : SV_Target0
#else
float4 fragMain(GSOutput input) : SV_Target0
#endif
{
#if defined(BIM_SECTION_GRID_DISPLAY_DEPTH)
    // The post-process pass compares against the prepass's resolved reverse-Z depth.
    if (input.pos.z + pc.floorPlanDepthTolerance <
        sectionGridSceneDepth.Load(int3(int2(input.pos.xy), 0)))
    {
        discard;
    }
#endif
    if (SceneClipPlanesClip(input.worldPos, pc.sectionPlaneEnabled, pc.sectionPlane))
    {
        discard;
    }

#if defined(OIT_MULTISAMPLED_GATHER)
    // Keep screen-space edge distances at the actual sample position. Some
    // Slang versions reject combining noperspective and sample on one field.
    float3 bary = EvaluateAttributeAtSample(input.bary, sampleIndex);
#else
    float3 bary = input.bary;
#endif
    float3 deriv = fwidth(bary);
    deriv = max(deriv, float3(1e-6, 1e-6, 1e-6));

    float widthPx = max(pc.lineWidth, 1.0);
    float3 edgeDistance = bary / deriv;
    float edgeMetric = min(min(edgeDistance.x, edgeDistance.y), edgeDistance.z);
    float edgeAlpha = 1.0 - smoothstep(0.0, widthPx, edgeMetric);
    float alpha = saturate(pc.colorIntensity.a) * saturate(edgeAlpha);
    if (alpha <= 0.001)
    {
        discard;
    }
    float4 color = float4(pc.colorIntensity.rgb, alpha);
#if defined(BIM_ISSUE_MARKER_OIT)
    uint2 pixel = uint2(input.pos.xy);
    uint nodeIndex = AllocateOitNode(pixel);
    if (nodeIndex != INVALID_NODE_INDEX)
    {
#if defined(OIT_MULTISAMPLED_GATHER)
        const float4x4 viewProj = (pc.viewFlags & kWireframeUnjitteredCamera) != 0u && uCamera.temporalInfo.w != 0u
            ? uCamera.unjitteredViewProj : uCamera.viewProj;
        const float4 sampleClipPosition = mul(viewProj, float4(input.worldPos, 1.0));
        const float nodeDepth = sampleClipPosition.z / sampleClipPosition.w;
        AppendOitNode(pixel, nodeIndex, kOitForceNearest != 0u ? 1.0 : nodeDepth, color,
                      kOitNodeFlags | OitSampleFlags(sampleIndex));
#else
        AppendOitNode(pixel, nodeIndex, kOitForceNearest != 0u ? 1.0 : input.pos.z, color, kOitNodeFlags);
#endif
    }
    return 0.0.xxxx;
#else
    return color;
#endif
}
