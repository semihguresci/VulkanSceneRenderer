#include "brdf_common.slang"
#include "aerial_perspective.slang"
#include "area_light_common.slang"
#include "area_light_ltc.slang"
#include "local_shadow_common.slang"
#include "ray_shadow_read.slang"
#include "shadow_common.slang"
#include "screen_space_light_shadow_common.slang"
#include "push_constants_common.slang"

#include "object_data_common.slang"
#include "material_data_common.slang"
#include "ddgi_lighting_common.slang"
#ifndef FORWARD_SSR_INPUTS
#define FORWARD_SSR_INPUTS 0
#endif
#if FORWARD_SSR_INPUTS
#include "forward_reflection_inputs.slang"
#endif

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
[[vk::binding(1, 0)]] StructuredBuffer<ObjectBuffer> uObjects;
[[vk::binding(2, 0)]] SamplerState materialSamplers[];
[[vk::binding(3, 0)]] StructuredBuffer<GpuMaterial> uMaterials;
[[vk::binding(4, 0)]] StructuredBuffer<GpuTextureMetadata> uTextureMetadata;
[[vk::binding(5, 0)]] Texture2D materialTextures[MATERIAL_TEXTURE_DESCRIPTOR_COUNT];
[[vk::binding(0, 1)]] ConstantBuffer<LightingBuffer> uLighting;
[[vk::binding(1, 1)]] StructuredBuffer<PointLightData> uPointLights;
[[vk::binding(2, 1)]] StructuredBuffer<AreaLightData> uAreaLights;
[[vk::binding(7, 3)]] ConstantBuffer<ShadowBuffer> uShadow;
[[vk::binding(8, 3)]] Texture2DArray<float> gShadowAtlas;
[[vk::binding(9, 3)]] SamplerComparisonState gShadowSampler;
[[vk::binding(10, 3)]] TextureCube<float4> gIrradianceCubemap;
[[vk::binding(11, 3)]] TextureCube<float4> gPrefilteredCubemap;
[[vk::binding(12, 3)]] Texture2D<float2> gBrdfLUT;
[[vk::binding(13, 3)]] SamplerState envSampler;
[[vk::binding(14, 3)]] SamplerState brdfSampler;
[[vk::binding(18, 3)]] ConstantBuffer<LocalShadowBuffer> uLocalShadow;
[[vk::binding(19, 3)]] Texture2DArray<float> gLocalShadowAtlas;
[[vk::binding(20, 3)]] SamplerComparisonState gLocalShadowSampler;
[[vk::binding(6, 3)]] Texture2D<float> gSceneDepthTexture;

#ifdef FORWARD_RAY_QUERY
#define RAY_SCENE_SET 2
#include "ray_visibility_common.slang"
#include "ray_shadow_receiver_common.slang"
#endif

#include "scene_clip_common.slang"
#include "object_index_common.slang"
#include "pbr_material_common.slang"
#include "surface_normal_common.slang"
#include "pbr_extended_sampling_common.slang"
#include "alpha_mask_common.slang"

[[vk::push_constant]]
ConstantBuffer<BindlessPushConstants> pc;

static const uint kObjectFlagAlphaCutoff = 0x1u;
static const uint kObjectFlagTransparentOnly = 0x2u;
static const uint kObjectFlagDoubleSided = 0x4u;
static const float DIRECTIONAL_CONTACT_SHADOW_LIT_THRESHOLD = 0.02;
static const float DIRECTIONAL_CONTACT_SHADOW_RADIANCE_THRESHOLD = 1.0e-4;
static const float LOCAL_CONTACT_SHADOW_RADIANCE_THRESHOLD = 1.0e-4;
static const float LOCAL_CONTACT_SHADOW_VISIBILITY_THRESHOLD = 0.02;

float ForwardReceiverDepthTolerance(float depth)
{
    return max(abs(depth) * 2.0e-6, 1.0e-12);
}

#ifdef FORWARD_RAY_QUERY
bool ForwardTraceReceiver(float2 pixelPosition, out uint instanceId,
                          out float3 hit, out float depth)
{
    instanceId = 0xffffffffu;
    hit = 0.0.xxx;
    depth = 0.0;
    float2 uv = pixelPosition * uCamera.renderExtent.zw;
    // Reverse-Z scene projection and negative-height scene viewport.
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 nearClip = mul(uCamera.inverseViewProj, float4(ndc, 1.0, 1.0));
    float4 farClip = mul(uCamera.inverseViewProj, float4(ndc, 0.0, 1.0));
    if (!all(isfinite(nearClip)) || !all(isfinite(farClip)) ||
        abs(nearClip.w) <= 1e-20 || abs(farClip.w) <= 1e-20)
        return false;
    float3 nearWorld = nearClip.xyz / nearClip.w;
    float3 farWorld = farClip.xyz / farClip.w;
    float3 delta = farWorld - nearWorld;
    float distance = length(delta);
    if (!isfinite(distance) || distance <= 1e-5) return false;
    RayDesc ray;
    ray.Origin = nearWorld;
    ray.Direction = delta / distance;
    ray.TMin = 0.0;
    ray.TMax = distance;
    // Camera rays use the scene's front-face policy. Unlike visibility rays,
    // they need the closest accepted hit, so traversal must not end at the first.
    RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES> query;
    query.TraceRayInline(gRayScene, RAY_FLAG_NONE, 0xffu, ray);
    float ambiguousDistance = distance;
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        RayInstanceData instance = uRayInstances[query.CandidateInstanceID()];
        float candidateDistance = query.CandidateTriangleRayT();
        float3 candidateHit = ray.Origin + ray.Direction * candidateDistance;
        if (SectionPlaneClips(candidateHit, uRayTrace.frame.z, uRayTrace.sectionPlane) ||
            BoxClipPlanesClip(candidateHit, uRayTrace.boxClip)) continue;
        GpuMaterial material = uMaterials[instance.info.y];
        uint flags = instance.info.z | material.flags;
        if ((flags & kObjectFlagTransparentOnly) != 0u || material.transmissionFactor > 0.0)
            continue;
        // Raster alpha coverage uses derivatives/dithering, and vertex height
        // displacement has no TLAS representation. Neither can prove identity.
        if ((flags & kObjectFlagAlphaCutoff) != 0u ||
            (material.heightTextureIndex != 0xffffffffu && abs(material.heightScale) > 1e-7))
        {
            ambiguousDistance = min(ambiguousDistance, candidateDistance);
            continue;
        }
        query.CommitNonOpaqueTriangleHit();
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT ||
        ambiguousDistance <= query.CommittedRayT()) return false;
    instanceId = query.CommittedInstanceID();
    hit = ray.Origin + ray.Direction * query.CommittedRayT();
    float4 clip = mul(uCamera.viewProj, float4(hit, 1.0));
    if (!all(isfinite(clip)) || clip.w <= 0.0) return false;
    depth = clip.z / clip.w;
    return isfinite(depth) && depth > 0.0;
}

bool ForwardVerifyMsaaReceiver(float4 position, float3 world,
                               float3 geometricNormal, float resolvedDepth)
{
    uint samples = uRayTrace.read.options.w & 0xffu;
    if ((samples != 2u && samples != 4u && samples != 8u && samples != 16u) ||
        dot(geometricNormal, geometricNormal) < 0.5) return false;
    float planeTolerance = RayShadowReceiverPlaneTolerance(world, uCamera);
    uint centerInstance;
    float3 centerHit;
    float centerDepth;
    if (!ForwardTraceReceiver(position.xy, centerInstance, centerHit, centerDepth) ||
        abs(centerDepth - position.z) > ForwardReceiverDepthTolerance(position.z))
        return false;
    if (length(centerHit - world) > planeTolerance) return false;
    float expectedResolvedDepth = 0.0;
    bool sampleZeroResolve = (uRayTrace.read.options.w & 0x100u) != 0u;
    for (uint i = 0u; i < samples; ++i)
    {
        uint sampleInstance;
        float3 sampleHit;
        float sampleDepth;
        float2 samplePosition = floor(position.xy) + RayShadowStandardSampleLocation(samples, i);
        if (!ForwardTraceReceiver(samplePosition, sampleInstance, sampleHit, sampleDepth) ||
            sampleInstance != centerInstance ||
            abs(dot(sampleHit - world, geometricNormal)) > planeTolerance)
            return false;
        if (!sampleZeroResolve || i == 0u)
            expectedResolvedDepth = max(expectedResolvedDepth, sampleDepth);
    }
    // Query identity and the raster triangle plane must agree at every sample,
    // and reproduce the actual depth resolve. A slope bound alone would admit
    // another close parallel surface in a mixed pixel.
    return abs(expectedResolvedDepth - resolvedDepth) <=
           ForwardReceiverDepthTolerance(resolvedDepth);
}

bool ForwardHasRenderableSelectedArea()
{
    for (uint i = 0u; i < uRayTrace.read.limits.z; ++i)
    {
        float4 colorIntensity = uAreaLights[i].colorIntensity;
        if (all(isfinite(colorIntensity)) && colorIntensity.a > 0.0 &&
            any(colorIntensity.rgb > 0.0.xxx)) return true;
    }
    return false;
}
#endif

bool ForwardRayReceiverMatches(float4 position, float3 world,
                               float3 geometricNormal, out bool depthMatches)
{
    depthMatches = false;
    float resolvedDepth = gSceneDepthTexture.Load(int3(uint2(position.xy), 0));
    // Reverse-Z MSAA depth resolves to the nearest sample. Visibility traced
    // for that surface must not shadow a different primitive in this pixel.
    // A slope-based allowance can admit another nearby primitive. Only allow
    // numerical depth error; the query variant traces unmatched fragments.
    if (!isfinite(resolvedDepth) || resolvedDepth <= 0.0) return false;
    depthMatches = abs(resolvedDepth - position.z) <= ForwardReceiverDepthTolerance(position.z);
#ifdef FORWARD_RAY_QUERY
    if (RayShadowHasStandardMsaa(uRayTrace.read.options.w))
    {
        bool reconstructionReliable;
        float2 resolvedOffset;
        float3 tracedWorld = RayShadowReceiverWorld(uint2(position.xy), resolvedDepth,
            gSceneDepthTexture, uCamera, uRayTrace.read.options.w,
            reconstructionReliable, resolvedOffset);
        // This is the exact compute/filter origin. Require its receiver plane
        // for every shared MSAA lookup, including the numeric-depth fast path.
        // Uncertain edge gradients use per-fragment rays for hard lights too.
        if (!reconstructionReliable || dot(geometricNormal, geometricNormal) < 0.5 ||
            abs(dot(tracedWorld - world, geometricNormal)) >
                RayShadowReceiverPlaneTolerance(world, uCamera))
        {
            depthMatches = false;
            return false;
        }
        // Binary visibility belongs to a point, not just its receiver plane.
        // A MAX-depth tie on a flat surface can select a sample away from the
        // fragment centre and miss a thin blocker. Require the raster address
        // as well as the world position to agree; world precision tolerances
        // must not admit a deliberate subpixel shift. Filtered soft visibility
        // keeps its independent plane/coverage verification below.
        float2 tracedPosition = floor(position.xy) + resolvedOffset;
        depthMatches = depthMatches &&
            all(abs(tracedPosition - position.xy) <= 1e-4.xx) &&
            length(tracedWorld - world) <=
                RayShadowReceiverPlaneTolerance(world, uCamera);
    }
    if (uRayTrace.read.options.x != 0u && uRayTrace.read.options.z != 0u &&
        RayShadowHasStandardMsaa(uRayTrace.read.options.w) && ForwardHasRenderableSelectedArea())
        return ForwardVerifyMsaaReceiver(position, world, geometricNormal, resolvedDepth);
#endif
    return depthMatches;
}

float ForwardSelectedRayVisibility(float4 position, float3 world,
    float3 geometricNormal, float3 direction, float distance, uint layer,
    bool receiverMatches)
{
#ifdef FORWARD_RAY_QUERY
    if (!receiverMatches)
        return TraceRayVisibility(world, geometricNormal, direction, distance);
#endif
    return RayShadowVisibility(position, layer);
}

float ForwardSelectedAreaRayVisibility(float4 position, AreaLightData light,
    float3 world, float3 geometricNormal, uint layer, bool receiverMatches)
{
#ifdef FORWARD_RAY_QUERY
    if (!receiverMatches)
        return TraceAreaRayVisibility(light, world, geometricNormal,
                                      uint2(position.xy), layer);
#endif
    return RayShadowVisibility(position, layer);
}

bool ShouldTracePointLightContactShadow(float3 radiance, float lightVisibility)
{
    float3 finiteRadiance =
        all(isfinite(radiance)) ? max(radiance, 0.0.xxx) : 0.0.xxx;
    float radianceMagnitude =
        max(max(finiteRadiance.x, finiteRadiance.y), finiteRadiance.z);
    return isfinite(lightVisibility) &&
        radianceMagnitude > LOCAL_CONTACT_SHADOW_RADIANCE_THRESHOLD &&
        lightVisibility > LOCAL_CONTACT_SHADOW_VISIBILITY_THRESHOLD;
}

float ForwardFiniteOr(float value, float fallback)
{
    return isfinite(value) ? value : fallback;
}

float2 ForwardFinite2Or(float2 value, float2 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

float3 ForwardFinite3Or(float3 value, float3 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

static const float kForwardAmbientFloor = 0.025;

float3 ComputeForwardAmbientFloor(float3 baseColor,
                                  float occlusion,
                                  float environmentIntensity,
                                  float bounceIntensity)
{
    float environmentFloorScale =
        saturate(max(ForwardFiniteOr(environmentIntensity, 0.0), 0.0));
    float bounceFloorScale =
        saturate(max(ForwardFiniteOr(bounceIntensity, 0.0), 0.0));
    float ambientFloorScale = max(environmentFloorScale, bounceFloorScale);
    float diffuseOcclusion = saturate(ForwardFiniteOr(occlusion, 1.0));
    return max(ForwardFinite3Or(baseColor, 0.0.xxx), 0.0.xxx) *
        (kForwardAmbientFloor * ambientFloorScale * diffuseOcclusion);
}

struct VSInput
{
    [[vk::location(0)]] float3 inPosition;
    [[vk::location(1)]] float3 inColor;
    [[vk::location(2)]] float2 inTexCoord;
    [[vk::location(3)]] float3 inNormal;
    [[vk::location(4)]] float4 inTangent;
    [[vk::location(5)]] float2 inTexCoord1;
    [[vk::location(8)]] float inColorAlpha;
};

struct VSOutput
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 baseColor;
    [[vk::location(1)]] float2 texCoord;
    [[vk::location(2)]] uint baseColorTextureIndex;
    [[vk::location(3)]] uint normalTextureIndex;
    [[vk::location(4)]] uint occlusionTextureIndex;
    [[vk::location(5)]] uint emissiveTextureIndex;
    [[vk::location(6)]] uint metallicRoughnessTextureIndex;
    [[vk::location(7)]] float3 emissiveColor;
    [[vk::location(8)]] float emissiveStrength;
    [[vk::location(9)]] float2 metallicRoughness;
    [[vk::location(10)]] float3 worldPos;
    [[vk::location(11)]] float untexturedMaskDistance;
    [[vk::location(12)]] float normalTextureScale;
    [[vk::location(13)]] float occlusionStrength;
    [[vk::location(14)]] uint flags;
    [[vk::location(15)]] float3 worldNormal;
    [[vk::location(16)]] float4 worldTangent;
    [[vk::location(17)]] uint roughnessTextureIndex;
    [[vk::location(18)]] uint metalnessTextureIndex;
    [[vk::location(19)]] uint specularTextureIndex;
    [[vk::location(20)]] uint opacityTextureIndex;
    [[vk::location(21)]] uint transmissionTextureIndex;
    [[vk::location(22)]] nointerpolation float flatVertexAlpha;
    [[vk::location(23)]] float specularFactor;
    [[vk::location(24)]] float transmissionFactor;
    [[vk::location(25)]] uint objectIndex;
    [[vk::location(26)]] float2 texCoord1;
};

[shader("vertex")]
VSOutput vertMain(VSInput input, uint instanceID : SV_InstanceID,
                  uint startInstance : SV_StartInstanceLocation)
{
    VSOutput output;
    uint objectIndex = ResolveObjectIndex(pc.objectIndex, instanceID, startInstance);
    ObjectBuffer obj = uObjects[objectIndex];
    GpuMaterial material = uMaterials[obj.objectInfo.x];
    float2 heightTexCoord = ApplyGpuTextureTransform(
        input.inTexCoord, input.inTexCoord1, material.heightTextureTransform);

    float3 objectPosition = ApplyHeightDisplacement(
        input.inPosition, input.inNormal, heightTexCoord,
        material.heightTextureIndex, material.heightTextureTransform,
        material.heightScale,
        material.heightOffset);
    float4 worldPos = mul(obj.model, float4(objectPosition, 1.0));
    float3x3 modelMatrix = (float3x3)obj.model;
    float3 normalVector =
        obj.normalMatrix0.xyz * input.inNormal.x +
        obj.normalMatrix1.xyz * input.inNormal.y +
        obj.normalMatrix2.xyz * input.inNormal.z;
    float3 worldNormal = SafeNormalize(normalVector, float3(0.0, 1.0, 0.0));
    float4 worldTangent = BuildWorldTangent(modelMatrix, worldNormal, input.inTangent);

    output.pos = mul(uCamera.viewProj, worldPos);
    output.baseColor = material.color * float4(input.inColor, input.inColorAlpha);
    output.texCoord = input.inTexCoord;
    output.texCoord1 = input.inTexCoord1;
    output.baseColorTextureIndex = material.baseColorTextureIndex;
    output.normalTextureIndex = material.normalTextureIndex;
    output.occlusionTextureIndex = material.occlusionTextureIndex;
    output.emissiveTextureIndex = material.emissiveTextureIndex;
    output.metallicRoughnessTextureIndex =
        material.metallicRoughnessTextureIndex;
    output.emissiveColor = material.emissiveColor;
    output.emissiveStrength = material.emissiveStrength;
    output.metallicRoughness = material.metallicRoughness;
    output.worldPos = worldPos.xyz;
    output.untexturedMaskDistance = UntexturedAlphaMaskDistance(input.inColorAlpha, material);
    output.normalTextureScale = material.normalTextureScale;
    output.occlusionStrength = material.occlusionStrength;
    output.flags = material.flags | obj.objectInfo.y;
    output.worldNormal = worldNormal;
    output.worldTangent = worldTangent;
    output.roughnessTextureIndex = material.roughnessTextureIndex;
    output.metalnessTextureIndex = material.metalnessTextureIndex;
    output.specularTextureIndex = material.specularTextureIndex;
    output.opacityTextureIndex = material.opacityTextureIndex;
    output.transmissionTextureIndex = material.transmissionTextureIndex;
    output.flatVertexAlpha = input.inColorAlpha;
    output.specularFactor = material.specularFactor;
    output.transmissionFactor = material.transmissionFactor;
    output.objectIndex = objectIndex;
    return output;
}

[shader("fragment")]
#if FORWARD_SSR_INPUTS
ForwardReflectionOutputs fragMain(VSOutput vertIn, bool isFrontFace : SV_IsFrontFace)
#else
float4 fragMain(VSOutput vertIn, bool isFrontFace : SV_IsFrontFace) : SV_Target0
#endif
{
    float3 rayReceiverNormal = 0.0.xxx;
#ifdef FORWARD_RAY_QUERY
    // World-position derivatives describe the raster triangle, including
    // smooth-shaded meshes. Evaluate them before discards or light divergence;
    // zero tangents request the shared conservative ray-direction bias.
    float3 receiverDx = SafeNormalize(ddx(vertIn.worldPos), 0.0.xxx);
    float3 receiverDy = SafeNormalize(ddy(vertIn.worldPos), 0.0.xxx);
    rayReceiverNormal = SafeNormalize(cross(receiverDx, receiverDy), 0.0.xxx);
#endif
    if ((vertIn.flags & kObjectFlagTransparentOnly) != 0u)
    {
        discard;
    }

    if (SceneClipPlanesClip(vertIn.worldPos, pc.sectionPlaneEnabled, pc.sectionPlane))
    {
        discard;
    }

    uint4 objectInfo = uObjects[vertIn.objectIndex].objectInfo;
    GpuMaterial material = uMaterials[objectInfo.x];
    uint receiverKey = LightReceiverKey(objectInfo.z, vertIn.objectIndex);
    float2 baseColorTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.baseColorTextureTransform);
    float2 normalTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.normalTextureTransform);
    float2 occlusionTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.occlusionTextureTransform);
    float2 emissiveTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.emissiveTextureTransform);
    float2 metallicRoughnessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.metallicRoughnessTextureTransform);
    float2 roughnessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.roughnessTextureTransform);
    float2 metalnessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.metalnessTextureTransform);
    float2 specularTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.specularTextureTransform);
    float2 opacityTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.opacityTextureTransform);
    float2 transmissionTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.transmissionTextureTransform);
    float2 specularColorTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.specularColorTextureTransform);
    float2 clearcoatTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.clearcoatTextureTransform);
    float2 clearcoatRoughnessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.clearcoatRoughnessTextureTransform);
    float2 clearcoatNormalTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.clearcoatNormalTextureTransform);
    float2 thicknessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.thicknessTextureTransform);
    float2 sheenColorTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.sheenColorTextureTransform);
    float2 sheenRoughnessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.sheenRoughnessTextureTransform);
    float2 iridescenceTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.iridescenceTextureTransform);
    float2 iridescenceThicknessTexCoord = ApplyGpuTextureTransform(
        vertIn.texCoord, vertIn.texCoord1,
        material.iridescenceThicknessTextureTransform);

    float3 baseColor = vertIn.baseColor.rgb;
    float baseAlpha = RasterBaseAlpha(vertIn.baseColor.a, vertIn.flatVertexAlpha, material);

    if (vertIn.baseColorTextureIndex != 0xffffffff)
    {
        float4 texColor = SamplePbrTexture(
            vertIn.baseColorTextureIndex, baseColorTexCoord, 1.0.xxxx);
        baseColor *= texColor.rgb;
        baseAlpha *= texColor.a;
    }
    baseAlpha = EvaluateOpacity(
        baseAlpha, vertIn.opacityTextureIndex, material.opacityFactor,
        opacityTexCoord, material.opacityTextureTransform);
    baseAlpha = ResolveGpuMaterialAlpha(baseAlpha, material.flags);

    const bool alphaMasked = (vertIn.flags & kObjectFlagAlphaCutoff) != 0u;
    if (alphaMasked && !AlphaMaskPass(baseAlpha, vertIn.untexturedMaskDistance, material, vertIn.pos))
    {
        discard;
    }

    baseAlpha = alphaMasked ? 1.0 : baseAlpha;
    if (baseAlpha <= 0.01)
    {
        discard;
    }

    bool rayReceiverDepthMatches = false;
    bool rayReceiverMatches = (vertIn.flags & kPbrObjectFlagUnlit) == 0u &&
        RayDirectionalSelected() &&
        ForwardRayReceiverMatches(vertIn.pos, vertIn.worldPos, rayReceiverNormal,
                                  rayReceiverDepthMatches);
    bool useRayVisibility = RayDirectionalSelected();
#ifndef FORWARD_RAY_QUERY
    useRayVisibility = useRayVisibility && rayReceiverMatches;
#endif

    float sampledMetallic = EvaluateMetalness(
        vertIn.metallicRoughness.x, vertIn.metallicRoughnessTextureIndex,
        vertIn.metalnessTextureIndex, metallicRoughnessTexCoord,
        metalnessTexCoord, material.metalnessTextureTransform);
    float sampledRoughness = EvaluateRoughness(
        vertIn.metallicRoughness.y, vertIn.metallicRoughnessTextureIndex,
        vertIn.roughnessTextureIndex, metallicRoughnessTexCoord,
        roughnessTexCoord, material.roughnessTextureTransform, vertIn.flags);
    float specularFactor = EvaluateSpecularFactor(
        vertIn.specularFactor, vertIn.specularTextureIndex, specularTexCoord,
        material.specularTextureTransform);
    float transmissionFactor = EvaluateTransmissionFactor(
        vertIn.transmissionFactor, vertIn.transmissionTextureIndex,
        transmissionTexCoord, material.transmissionTextureTransform);
    float3 specularColor = EvaluateSpecularColor(
        material.specularColorFactor.rgb, material.specularColorTextureIndex,
        specularColorTexCoord, vertIn.specularTextureIndex, specularTexCoord);
    float clearcoat = EvaluateClearcoatFactor(
        material.clearcoatFactor, material.clearcoatTextureIndex,
        clearcoatTexCoord, material.clearcoatTextureTransform);
    float clearcoatRoughness = EvaluateClearcoatRoughness(
        material.clearcoatRoughnessFactor,
        material.clearcoatRoughnessTextureIndex, clearcoatRoughnessTexCoord,
        material.clearcoatRoughnessTextureTransform);
    float3 sheenColor = EvaluateSheenColor(
        material.sheenColorFactor.rgb, material.sheenColorTextureIndex,
        sheenColorTexCoord);
    float sheenRoughness = EvaluateSheenRoughness(
        material.sheenRoughnessFactor, material.sheenRoughnessTextureIndex,
        sheenRoughnessTexCoord, material.sheenRoughnessTextureTransform);
    float iridescence = EvaluateIridescenceFactor(
        material.iridescenceFactor, material.iridescenceTextureIndex,
        iridescenceTexCoord, material.iridescenceTextureTransform);
    float iridescenceThickness = EvaluateIridescenceThickness(
        material.iridescenceThicknessMinimum,
        material.iridescenceThicknessMaximum,
        material.iridescenceThicknessTextureIndex, iridescenceThicknessTexCoord,
        material.iridescenceThicknessTextureTransform);
    float volumeThickness = EvaluateThickness(
        material.thicknessFactor, material.thicknessTextureIndex,
        thicknessTexCoord, material.thicknessTextureTransform);

    float faceSign =
        ((vertIn.flags & kObjectFlagDoubleSided) != 0u && !isFrontFace)
            ? -1.0 : 1.0;
    SurfaceNormalState surfaceNormal = EvaluateSurfaceNormal(
        vertIn.worldNormal, vertIn.worldTangent, normalTexCoord,
        vertIn.normalTextureIndex, vertIn.normalTextureScale, faceSign);

    float occlusion = 1.0;
    if (vertIn.occlusionTextureIndex != 0xffffffff)
    {
        float sampledOcclusion = SamplePbrTexture(
            vertIn.occlusionTextureIndex, occlusionTexCoord, 1.0.xxxx).r;
        occlusion = lerp(1.0, sampledOcclusion, saturate(vertIn.occlusionStrength));
    }

    float3 emissive = vertIn.emissiveColor;
    if (vertIn.emissiveTextureIndex != 0xffffffff)
    {
        emissive *= SamplePbrTexture(
            vertIn.emissiveTextureIndex, emissiveTexCoord, 1.0.xxxx).rgb;
    }
    emissive *= vertIn.emissiveStrength;

    float metallic = sampledMetallic;
    float roughness = sampledRoughness;
    if (pc.semanticColorMode != kBimSemanticColorModeOff)
    {
        baseColor = EvaluateBimSemanticColor(
            uObjects[vertIn.objectIndex].objectInfo.w, pc.semanticColorMode);
        metallic = 0.0;
        roughness = 0.74;
        emissive = 0.0.xxx;
        transmissionFactor = 0.0;
        clearcoat = 0.0;
        sheenColor = 0.0.xxx;
        iridescence = 0.0;
        volumeThickness = 0.0;
    }
    // Coat and base normals are evaluated independently in the same tangent frame.
    float3 clearcoatNormal = surfaceNormal.geometricNormal;
    ExtendedPbrTerms extendedTerms = MakeExtendedPbrTerms(
        surfaceNormal.tangent, 0.0, 1.0.xxx, 0.0, transmissionFactor);
    if (pc.semanticColorMode == kBimSemanticColorModeOff &&
        (vertIn.flags & kPbrObjectFlagUnlit) == 0u)
    {
        if (material.clearcoatFactor > 0.0 &&
            material.clearcoatNormalTextureIndex != kInvalidMaterialTexture)
        {
            clearcoatNormal = EvaluateSurfaceNormal(
                vertIn.worldNormal, vertIn.worldTangent, clearcoatNormalTexCoord,
                material.clearcoatNormalTextureIndex,
                material.clearcoatNormalTextureScale, faceSign).shadingNormal;
        }
        extendedTerms = SampleExtendedPbrTerms(
            material, surfaceNormal, vertIn.worldTangent,
            vertIn.texCoord, vertIn.texCoord1, transmissionFactor);
    }
    const bool hasExtendedPbr = HasExtendedPbrEffect(extendedTerms);
    float3 diffuseBaseColor = baseColor;
    if (hasExtendedPbr)
        diffuseBaseColor *= ExtendedPbrDiffuseReflectionWeight(extendedTerms);
    float3 V = SafeNormalize(uCamera.cameraWorldPosition.xyz - vertIn.worldPos,
                             float3(0.0, 0.0, 1.0));
    float NdotV = max(dot(surfaceNormal.shadingNormal, V), 0.0);
    float3 iridescenceTint = ApproximateIridescenceTint(
        iridescence, material.iridescenceIor, iridescenceThickness, NdotV);
    float3 F0 = EvaluatePbrF0WithDielectricTint(
        baseColor, metallic, specularFactor, specularColor,
        material.ior, iridescenceTint);

    DdgiLookupResult ddgi = LookupDdgiDiffuseReceiver(material, vertIn.flags,
        transmissionFactor, vertIn.worldPos, surfaceNormal.geometricNormal,
        surfaceNormal.shadingNormal, V);
    float ddgiCoverage = saturate(ddgi.coverage);
    float bounceIntensity = max(ForwardFiniteOr(uLighting.bounceIntensity, 0.0), 0.0) *
        (1.0 - ddgiCoverage);

    float environmentIntensity =
        max(ForwardFiniteOr(uLighting.environmentIntensity, 0.0), 0.0);
    float3 irradiance = LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
        RotateEnvironmentDirection(surfaceNormal.shadingNormal, uLighting.environmentOrientation.xy)).rgb) *
        environmentIntensity;
    irradiance = lerp(irradiance, DdgiDiffuseIrradiance(ddgi), ddgiCoverage);
    float3 R = reflect(-V, ExtendedPbrIblNormal(
        surfaceNormal.shadingNormal, V, roughness, extendedTerms));
    float maxMipLevel = max(float(uLighting.prefilteredMipCount) - 1.0, 0.0);
    float3 prefilteredColor =
        ForwardFinite3Or(
            gPrefilteredCubemap.SampleLevel(envSampler, RotateEnvironmentDirection(R, uLighting.environmentOrientation.xy),
                                            roughness * maxMipLevel).rgb,
            0.0.xxx) *
        environmentIntensity;
    float2 brdf = max(
        ForwardFinite2Or(
            gBrdfLUT.Sample(brdfSampler, float2(NdotV, roughness)),
            0.0.xx),
        0.0.xx);
    float3 specularReflectance = SpecularIblReflectance(F0, brdf);
    float3 diffuseWeight = DiffuseIblWeight(specularReflectance, metallic);
    float diffuseAO = saturate(ForwardFiniteOr(occlusion, 1.0));
    float specularOcclusion = SpecularIblOcclusion(NdotV, roughness, diffuseAO);
    float3 diffuseIBL = irradiance * diffuseBaseColor * diffuseAO;
    float3 ambientFloor = ComputeForwardAmbientFloor(
        diffuseBaseColor, occlusion, environmentIntensity, bounceIntensity) *
        (1.0 - ddgiCoverage);
    float3 lighting = diffuseWeight * max(diffuseIBL, ambientFloor) +
        max(prefilteredColor, 0.0.xxx) * specularReflectance * specularOcclusion;
#if FORWARD_SSR_INPUTS
    float3 baseSpecularWeight = specularReflectance * specularOcclusion;
#endif
    if (extendedTerms.diffuseTransmissionFactor > 0.0)
    {
        float3 backsideIrradiance = LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
            RotateEnvironmentDirection(-surfaceNormal.shadingNormal, uLighting.environmentOrientation.xy)).rgb) *
            environmentIntensity;
        DdgiLookupResult backsideDdgi = LookupDdgiDiffuseBackReceiver(
            material, vertIn.flags, transmissionFactor,
            extendedTerms.diffuseTransmissionFactor, vertIn.worldPos,
            surfaceNormal.geometricNormal, surfaceNormal.shadingNormal, V);
        backsideIrradiance = lerp(backsideIrradiance,
            DdgiDiffuseIrradiance(backsideDdgi), saturate(backsideDdgi.coverage));
        // Front AO/DDGI describe the visible hemisphere. Neither is evidence
        // of backside occlusion; the opposite-normal query has its own coverage.
        lighting += diffuseWeight * backsideIrradiance *
            extendedTerms.diffuseTransmissionColor *
            ExtendedPbrDiffuseTransmissionWeight(extendedTerms);
    }

    if ((vertIn.flags & kPbrObjectFlagUnlit) != 0u)
    {
        lighting = baseColor;
        baseAlpha *= lerp(1.0, 0.35, transmissionFactor);
    }

    float3 directLighting = 0.0.xxx;
    float3 directionalL = SafeNormalize(-uLighting.directionalDirection.xyz,
                                        float3(0.0, 1.0, 0.0));
    float3 directionalRadiance =
        uLighting.directionalColorIntensity.rgb * uLighting.directionalColorIntensity.a;
    const bool thinSurface = IsThinSurfaceGpuMaterial(vertIn.flags);
    const bool useLegacyThinTransmission = thinSurface &&
        extendedTerms.diffuseTransmissionFactor <= 0.0;
    float shadowFactor = 1.0;
    float contactVisibility = 1.0;
    if ((vertIn.flags & kPbrObjectFlagUnlit) == 0u &&
        LightAffectsReceiver(uLighting.lightReceiverLinks, uLighting.lightReceiverLinksReady,
                             uLighting.directionalReceiverCollection, receiverKey))
    {
        float3 cameraForward =
            SafeNormalize(uCamera.cameraForward.xyz, float3(0.0, 0.0, -1.0));
        float viewDepth =
            max(dot(vertIn.worldPos - uCamera.cameraWorldPosition.xyz,
                    cameraForward), 0.0);
        float NdotLForShadow = dot(surfaceNormal.geometricNormal, directionalL);
        const bool coatReceivesDirectionalLight = clearcoat > 0.0 &&
            dot(clearcoatNormal, V) > 0.0 && dot(clearcoatNormal, directionalL) > 0.0;
        float3 directionalShadowNormal = ExtendedPbrShadowBiasNormal(
            surfaceNormal.geometricNormal, directionalL, extendedTerms);
        if (!useRayVisibility && uLighting.shadowEnabled != 0u &&
            (NdotLForShadow > 0.0 || coatReceivesDirectionalLight || thinSurface ||
             extendedTerms.diffuseTransmissionFactor > 0.0))
        {
            shadowFactor = ComputeShadowFactor(
                vertIn.worldPos, directionalShadowNormal,
                uLighting.directionalDirection.xyz, viewDepth,
                uShadow, gShadowAtlas, gShadowSampler);
            float directionalRadianceMagnitude =
                max(max(directionalRadiance.r, directionalRadiance.g),
                    directionalRadiance.b);
            if (shadowFactor > DIRECTIONAL_CONTACT_SHADOW_LIT_THRESHOLD &&
                directionalRadianceMagnitude >
                    DIRECTIONAL_CONTACT_SHADOW_RADIANCE_THRESHOLD &&
                ShadowFiniteOr(uShadow.contactShadowSettings.x, 0.0) > 0.0)
            {
                contactVisibility = ScreenSpaceDirectionalContactVisibilityDepthOnly(
                    vertIn.worldPos, directionalShadowNormal,
                    directionalL, uShadow.contactShadowSettings.y,
                    uShadow.contactShadowSettings.z,
                    uShadow.contactShadowSettings.w, gSceneDepthTexture,
                    uCamera.viewProj, uCamera.inverseViewProj);
            }
        }
        if (useRayVisibility)
            shadowFactor = any(directionalRadiance > 0.0.xxx)
                ? ForwardSelectedRayVisibility(vertIn.pos, vertIn.worldPos,
                    ExtendedPbrShadowBiasNormal(rayReceiverNormal,
                        directionalL, extendedTerms), directionalL, 1e20, 0u,
                    rayReceiverDepthMatches)
                : 1.0;
        float directShadowVisibility = shadowFactor * contactVisibility;
        directLighting += EvaluateExtendedPbrLayeredDirectLight(
            baseColor, F0, metallic, roughness, surfaceNormal.shadingNormal, V,
            directionalL, directionalRadiance * directShadowVisibility,
            clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
            extendedTerms, clearcoatNormal);
        directLighting += EvaluateDiffuseBounceLight(
            diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
            surfaceNormal.geometricNormal, V, directionalL,
            directionalRadiance, shadowFactor, occlusion,
            bounceIntensity);
        if (useLegacyThinTransmission)
        {
            directLighting += EvaluateThinSurfaceTransmission(
                baseColor, surfaceNormal.shadingNormal, V, directionalL,
                directionalRadiance * directShadowVisibility, saturate(baseAlpha),
                !isFrontFace);
        }
    }

    if ((vertIn.flags & kPbrObjectFlagUnlit) == 0u)
    {
        for (uint i = 0; i < uLighting.pointLightCount && i < MAX_CLUSTERED_LIGHTS; ++i)
        {
            PointLightData light = uPointLights[i];
            if (!LightAffectsReceiver(uLighting.lightReceiverLinks, uLighting.lightReceiverLinksReady,
                                      light.receiverCollection, receiverKey))
                continue;
            bool rayPointSelected = useRayVisibility && RayPointSelected(i);
            float3 lightVector = light.positionRadius.xyz - vertIn.worldPos;
            float lightRadius = light.positionRadius.w;
            float distanceSq = dot(lightVector, lightVector);
            if (PointLightHasFiniteRange(lightRadius) &&
                distanceSq >= lightRadius * lightRadius)
            {
                continue;
            }

            float invDistance = rsqrt(max(distanceSq, 1e-8));
            float3 L = lightVector * invDistance;
            float3 pointShadowNormal = ExtendedPbrShadowBiasNormal(
                surfaceNormal.geometricNormal, L, extendedTerms);
            float attenuation = PointLightAttenuation(distanceSq, lightRadius);
            float coneAttenuation = LocalLightAngularIntensity(light, L);
            float3 radiance =
                light.colorIntensity.rgb * light.colorIntensity.a * attenuation *
                coneAttenuation;
            float3 unshadowedRadiance = radiance;
            float lightVisibility = 1.0;
            if (!rayPointSelected && LocalShadowMapsEnabled(uLighting, uLocalShadow))
            {
                lightVisibility *= LocalPointLightShadowVisibility(
                    light, vertIn.worldPos, pointShadowNormal, L,
                    uLocalShadow, gLocalShadowAtlas, gLocalShadowSampler);
            }
            if (!rayPointSelected && uLighting.localContactVisibility != 0u &&
                ShouldTracePointLightContactShadow(radiance, lightVisibility))
            {
                lightVisibility *= ScreenSpacePointLightContactVisibilityDepthOnly(
                    vertIn.worldPos, pointShadowNormal,
                    light.positionRadius.xyz, gSceneDepthTexture,
                    uCamera.viewProj, uCamera.inverseViewProj);
            }
            if (rayPointSelected)
                lightVisibility = PointLightHasRenderableIntensity(light) &&
                    distanceSq > 1e-10 && any(radiance > 0.0.xxx)
                    ? ForwardSelectedRayVisibility(vertIn.pos, vertIn.worldPos,
                        ExtendedPbrShadowBiasNormal(rayReceiverNormal,
                            L, extendedTerms), L, sqrt(distanceSq), 1u + i,
                        rayReceiverDepthMatches)
                    : 1.0;
            radiance *= lightVisibility;
            directLighting += EvaluateExtendedPbrLayeredDirectLight(
                baseColor, F0, metallic, roughness, surfaceNormal.shadingNormal,
                V, L, radiance, clearcoat, clearcoatRoughness, sheenColor,
                sheenRoughness, extendedTerms, clearcoatNormal);
            directLighting += EvaluateDiffuseBounceLight(
                diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
                surfaceNormal.geometricNormal, V, L, unshadowedRadiance,
                lightVisibility, occlusion, bounceIntensity);
            if (useLegacyThinTransmission)
            {
                directLighting += EvaluateThinSurfaceTransmission(
                    baseColor, surfaceNormal.shadingNormal, V, L, radiance,
                    saturate(baseAlpha), !isFrontFace);
            }
        }
    }

    if ((vertIn.flags & kPbrObjectFlagUnlit) == 0u)
    {
        uint areaLightCount = min(uLighting.areaLightCount, MAX_AREA_LIGHTS);
        for (uint i = 0u; i < areaLightCount; ++i)
        {
            AreaLightData light = uAreaLights[i];
            if (!AreaLightHasRenderableRadiance(light) ||
                !LightAffectsReceiver(uLighting.lightReceiverLinks, uLighting.lightReceiverLinksReady,
                                      light.receiverCollection, receiverKey))
                continue;
            bool rayAreaSelected = useRayVisibility && RayAreaSelected(i);
            AreaLightFrame frame = BuildAreaLightFrame(light);
            float areaShadowVisibility = 1.0;
            uint areaShadowRef = PackedLocalShadowAreaRef(uLocalShadow, i);
            if (!rayAreaSelected && LocalShadowMapsEnabled(uLighting, uLocalShadow) &&
                areaShadowRef != 0u)
            {
                // Integrate the emitter samples backed by rendered cube maps.
                areaShadowVisibility = 0.0;
                float visibilityWeightSum = 0.0;
                uint visibilitySampleCount =
                    LocalAreaShadowSampleCount(areaShadowRef, uLocalShadow);
                [loop]
                for (uint visibilitySample = 0u;
                     visibilitySample < visibilitySampleCount;
                     ++visibilitySample)
                {
                    float3 samplePosition = LocalAreaShadowSamplePosition(
                        areaShadowRef, visibilitySample, uLocalShadow);
                    float3 visibilitySurfaceToLight;
                    float weight = AreaLightPositionContributionWeight(
                        light, frame, vertIn.worldPos, samplePosition,
                        1.0 / float(visibilitySampleCount),
                        visibilitySurfaceToLight);
                    if (weight <= 0.0)
                    {
                        continue;
                    }
                    areaShadowVisibility += weight * LocalAreaLightShadowVisibility(
                        i, light, vertIn.worldPos,
                        ExtendedPbrShadowBiasNormal(surfaceNormal.geometricNormal,
                            visibilitySurfaceToLight, extendedTerms),
                        visibilitySample, uLocalShadow, gLocalShadowAtlas,
                        gLocalShadowSampler);
                    visibilityWeightSum += weight;
                }
                areaShadowVisibility =
                    visibilityWeightSum > 1.0e-4
                        ? areaShadowVisibility / visibilityWeightSum
                        : 1.0;
            }
            if (rayAreaSelected)
                areaShadowVisibility = ForwardSelectedAreaRayVisibility(
                    vertIn.pos, light, vertIn.worldPos,
                    ExtendedPbrShadowBiasNormal(rayReceiverNormal,
                        frame.position - vertIn.worldPos, extendedTerms),
                    5u + i, rayReceiverMatches);
            AreaLightLtcTerms ltcTerms;
            bool useLtc = TryEvaluateAreaLightLtc(uLighting, light, frame,
                vertIn.worldPos, baseColor, F0, metallic, roughness,
                surfaceNormal.shadingNormal, V, clearcoat, clearcoatRoughness,
                sheenColor, sheenRoughness,
                thinSurface || transmissionFactor > 0.0 || hasExtendedPbr,
                ltcTerms, clearcoatNormal);
            bool correctDiffuseFresnel = useLtc && any(ltcTerms.diffuseCorrectionScale > 0.0.xxx);
            bool sampleDirectTerms = useLtc &&
                (ltcTerms.stableWeight < 1.0 || ltcTerms.fresnelWeight < 1.0);
            if (useLtc && !sampleDirectTerms && bounceIntensity <= 0.0 && !correctDiffuseFresnel)
            {
                directLighting += (ltcTerms.lighting.stable + ltcTerms.lighting.fresnel) *
                    areaShadowVisibility;
                continue;
            }
            uint integrationSampleCount = AreaLightIntegrationSampleCount(uLighting);
            float3 diffuseCorrection = 0.0.xxx;
            AreaLightDirectTerms sampledTerms;
            sampledTerms.stable = 0.0.xxx;
            sampledTerms.fresnel = 0.0.xxx;
            [loop]
            for (uint sampleIndex = 0u;
                 sampleIndex < integrationSampleCount;
                 ++sampleIndex)
            {
                float3 L;
                float3 radiance = EvaluateAreaLightSampleRadiance(
                    light, frame, vertIn.worldPos, sampleIndex,
                    integrationSampleCount, L);
                float lightVisibility = areaShadowVisibility;
                float3 directRadiance = radiance * lightVisibility;
                if (!useLtc)
                    directLighting += EvaluateExtendedPbrLayeredDirectLight(
                        baseColor, F0, metallic, roughness,
                        surfaceNormal.shadingNormal, V, L, directRadiance,
                        clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
                        extendedTerms, clearcoatNormal);
                else if (sampleDirectTerms)
                {
                    AreaLightDirectTerms sample = EvaluateAreaLightSampledDirectTerms(
                        baseColor, F0, metallic, roughness,
                        surfaceNormal.shadingNormal, V, L, directRadiance,
                        clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
                        clearcoatNormal);
                    sampledTerms.stable += sample.stable;
                    sampledTerms.fresnel += sample.fresnel;
                }
                if (bounceIntensity > 0.0)
                    directLighting += EvaluateDiffuseBounceLight(
                        diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
                        surfaceNormal.geometricNormal, V, L, radiance,
                        lightVisibility, occlusion, bounceIntensity);
                if (correctDiffuseFresnel)
                    diffuseCorrection += EvaluateAreaLightDiffuseFresnelCorrection(
                        ltcTerms.diffuseCorrectionScale, surfaceNormal.shadingNormal,
                        V, L, directRadiance);
                if (useLegacyThinTransmission)
                {
                    directLighting += EvaluateThinSurfaceTransmission(
                        baseColor, surfaceNormal.shadingNormal, V, L,
                        directRadiance, saturate(baseAlpha), !isFrontFace);
                }
            }
            if (useLtc)
            {
                float3 ltcContribution;
                if (!TryCombineAreaLightLtcTerms(ltcTerms, areaShadowVisibility,
                        diffuseCorrection, sampledTerms, ltcContribution))
                {
                    ltcContribution = sampleDirectTerms ?
                        sampledTerms.stable + sampledTerms.fresnel :
                        EvaluateAreaLightSampledLayeredDirect(light,
                            frame, vertIn.worldPos, integrationSampleCount, baseColor,
                            F0, metallic, roughness, surfaceNormal.shadingNormal, V,
                            clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
                            clearcoatNormal) *
                            areaShadowVisibility;
                }
                directLighting += max(Finite3Or(ltcContribution, 0.0.xxx), 0.0.xxx);
            }
        }
    }

    if ((vertIn.flags & kPbrObjectFlagUnlit) == 0u)
    {
        if (clearcoat > 0.0)
        {
            float clearcoatNdotV = max(dot(clearcoatNormal, V), 0.0);
            float3 clearcoatF0 = IorToF0(1.5).xxx;
            float3 clearcoatR = reflect(-V, clearcoatNormal);
            float3 clearcoatPrefiltered = ForwardFinite3Or(
                gPrefilteredCubemap.SampleLevel(
                    envSampler, RotateEnvironmentDirection(clearcoatR, uLighting.environmentOrientation.xy),
                    clearcoatRoughness * maxMipLevel).rgb,
                0.0.xxx) *
                environmentIntensity;
            float2 clearcoatBrdf =
                max(ForwardFinite2Or(
                        gBrdfLUT.Sample(
                            brdfSampler,
                            float2(clearcoatNdotV, clearcoatRoughness)),
                        0.0.xx),
                    0.0.xx);
            float3 clearcoatIbl =
                EvaluateSpecularIblMultipleScattering(
                    clearcoatPrefiltered, clearcoatF0, clearcoatBrdf);
            lighting = lighting * (1.0 - clearcoat * 0.04) +
                       clearcoatIbl * clearcoat;
#if FORWARD_SSR_INPUTS
            baseSpecularWeight *= 1.0 - clearcoat * 0.04;
#endif
        }

        float sheenWeight = MaxComponent(sheenColor);
        if (sheenWeight > 0.0)
        {
            float grazing = pow(1.0 - NdotV, 2.0);
            float sheenScale = grazing * (1.0 - 0.35 * sheenRoughness);
            lighting = lighting * (1.0 - saturate(sheenWeight * 0.25)) +
                       sheenColor * irradiance * sheenScale * 0.35;
#if FORWARD_SSR_INPUTS
            baseSpecularWeight *= 1.0 - saturate(sheenWeight * 0.25);
#endif
        }
        lighting += directLighting;
    }

    lighting += emissive;

    float transmissionWeight = saturate(transmissionFactor * (1.0 - metallic));
    if (transmissionWeight > 0.0)
    {
        float3 transmittedColor = 0.0.xxx;
        if (volumeThickness > 0.0)
        {
            float3 iors = GpuMaterialChannelIors(material);
            float etaR = isFrontFace ? (1.0 / iors.r) : iors.r;
            float etaG = isFrontFace ? (1.0 / iors.g) : iors.g;
            float etaB = isFrontFace ? (1.0 / iors.b) : iors.b;
            float3 refrR = refract(-V, surfaceNormal.shadingNormal, etaR);
            float3 refrG = refract(-V, surfaceNormal.shadingNormal, etaG);
            float3 refrB = refract(-V, surfaceNormal.shadingNormal, etaB);
            bool refrRValid = dot(refrR, refrR) > 1e-6 && all(isfinite(refrR));
            bool refrGValid = dot(refrG, refrG) > 1e-6 && all(isfinite(refrG));
            bool refrBValid = dot(refrB, refrB) > 1e-6 && all(isfinite(refrB));
            if (refrRValid)
            {
                transmittedColor.r = ForwardFiniteOr(
                    gPrefilteredCubemap.SampleLevel(
                        envSampler, RotateEnvironmentDirection(refrR, uLighting.environmentOrientation.xy), roughness * maxMipLevel).r,
                    0.0);
            }
            if (refrGValid)
            {
                transmittedColor.g = ForwardFiniteOr(
                    gPrefilteredCubemap.SampleLevel(
                        envSampler, RotateEnvironmentDirection(refrG, uLighting.environmentOrientation.xy), roughness * maxMipLevel).g,
                    0.0);
            }
            if (refrBValid)
            {
                transmittedColor.b = ForwardFiniteOr(
                    gPrefilteredCubemap.SampleLevel(
                        envSampler, RotateEnvironmentDirection(refrB, uLighting.environmentOrientation.xy), roughness * maxMipLevel).b,
                    0.0);
            }
        }
        else
        {
            transmittedColor = ForwardFinite3Or(
                gPrefilteredCubemap.SampleLevel(
                    envSampler, RotateEnvironmentDirection(-V, uLighting.environmentOrientation.xy), roughness * maxMipLevel).rgb,
                0.0.xxx);
        }
        transmittedColor *= environmentIntensity;

        if (dot(transmittedColor, transmittedColor) > 0.0 &&
            all(isfinite(transmittedColor)))
        {
            transmittedColor = ApplyBeerLambert(
                transmittedColor * baseColor, material.attenuationColor.rgb,
                material.attenuationDistance, volumeThickness);
            if (hasExtendedPbr)
            {
                // The diffuse base was already reduced by (1-t)(1-d). Add
                // refracted environment without attenuating reflection twice.
                lighting += transmittedColor * (transmissionWeight * 0.75);
            }
            else
            {
                lighting = lerp(lighting, transmittedColor + emissive,
                                transmissionWeight * 0.75);
            }
        }
        baseAlpha *= lerp(1.0, 0.35, transmissionWeight);
    }

    if (RayDirectionalSelected() && uRayShadowRead.options.y != 0u)
#if FORWARD_SSR_INPUTS
        return EmptyForwardReflectionOutputs(float4(RayShadowDebug(vertIn.pos), 1.0));

    ForwardReflectionOutputs output = EmptyForwardReflectionOutputs(float4(
        ApplyAerialPerspective(lighting, vertIn.worldPos, uCamera, uLighting), 1.0));
    output.normalAndDirection.xy = EncodeForwardReflectionDirection(surfaceNormal.shadingNormal);
    output.surfaceIds = uint2(objectInfo.z | (vertIn.objectIndex + 1u), objectInfo.x);
    // All opaque geometry can be hit. Only lit opaque base lobes receive reflections.
    if ((vertIn.flags & kPbrObjectFlagUnlit) == 0u && transmissionFactor <= 0.0 &&
        uLighting.aerialGeometry.w <= 0.0)
    {
        // The environment lobe uses V. Screen-space rays are parallel for an orthographic camera.
        bool orthographic = all(uCamera.viewProj[3].xyz == 0.0);
        float3 traceDirection = orthographic ? reflect(uCamera.cameraForward.xyz,
            ExtendedPbrIblNormal(surfaceNormal.shadingNormal, -uCamera.cameraForward.xyz,
                roughness, extendedTerms)) : R;
        output.normalAndDirection.zw = EncodeForwardReflectionDirection(traceDirection);
        output.specularWeightRoughness = float4(baseSpecularWeight, roughness);
        output.originalSpecularLobe.rgb = min(max(prefilteredColor, 0.0.xxx) * baseSpecularWeight,
                                             65504.0.xxx);
    }
    return output;
#else
        return float4(RayShadowDebug(vertIn.pos), 1.0);
    return float4(ApplyAerialPerspective(lighting, vertIn.worldPos, uCamera, uLighting), 1.0);
#endif
}
