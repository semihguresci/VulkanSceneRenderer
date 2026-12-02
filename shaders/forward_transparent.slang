#include "brdf_common.slang"
#include "aerial_perspective.slang"
#include "area_light_common.slang"
#include "area_light_ltc.slang"
#include "local_shadow_common.slang"
#include "shadow_common.slang"
#include "screen_space_light_shadow_common.slang"
#define OIT_WRITE_SET 2
#include "oit_write_common.slang"
#include "push_constants_common.slang"

#include "object_data_common.slang"
#include "material_data_common.slang"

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

#include "scene_clip_common.slang"
#include "object_index_common.slang"
#include "pbr_material_common.slang"
#include "surface_normal_common.slang"
#include "pbr_extended_sampling_common.slang"
#include "alpha_mask_common.slang"
#include "scene_refraction_common.slang"

[[vk::push_constant]]
ConstantBuffer<BindlessPushConstants> pc;

static const uint kObjectFlagAlphaCutoff = 0x1u;
static const uint kObjectFlagTransparentOnly = 0x2u;
static const uint kObjectFlagDoubleSided = 0x4u;
static const float DIRECTIONAL_CONTACT_SHADOW_LIT_THRESHOLD = 0.02;
static const float DIRECTIONAL_CONTACT_SHADOW_RADIANCE_THRESHOLD = 1.0e-4;

float TransparentFiniteOr(float value, float fallback)
{
    return isfinite(value) ? value : fallback;
}

float2 TransparentFinite2Or(float2 value, float2 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

float3 TransparentFinite3Or(float3 value, float3 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

static const float kTransparentAmbientFloor = 0.025;

float3 ComputeTransparentAmbientFloor(float3 baseColor,
                                      float occlusion,
                                      float environmentIntensity,
                                      float bounceIntensity)
{
    float environmentFloorScale =
        saturate(max(TransparentFiniteOr(environmentIntensity, 0.0), 0.0));
    float bounceFloorScale =
        saturate(max(TransparentFiniteOr(bounceIntensity, 0.0), 0.0));
    float ambientFloorScale = max(environmentFloorScale, bounceFloorScale);
    float diffuseOcclusion = saturate(TransparentFiniteOr(occlusion, 1.0));
    return max(TransparentFinite3Or(baseColor, 0.0.xxx), 0.0.xxx) *
        (kTransparentAmbientFloor * ambientFloorScale * diffuseOcclusion);
}

float3 SampleGlassTransmission(SceneRefractionRay ray, GpuMaterial material,
                               float ior, float depth, uint sampleIndex,
                               float roughness, float maxMipLevel,
                               float environmentIntensity)
{
    if (!ray.valid)
        return 0.0.xxx;
    float3 fallback = max(TransparentFinite3Or(
        gPrefilteredCubemap.SampleLevel(envSampler,
            RotateEnvironmentDirection(ray.direction, uLighting.environmentOrientation.xy),
            roughness * maxMipLevel).rgb, 0.0.xxx), 0.0.xxx) * environmentIntensity;
    float3 transmitted = SampleSceneRefraction(ray, depth, sampleIndex, roughness,
                                                ior, fallback);
    if (ray.distanceInGlass <= 0.0 || material.attenuationDistance <= 0.0 ||
        !isfinite(material.attenuationDistance) || !all(isfinite(material.attenuationColor.rgb)))
        return transmitted;

    float3 attenuation = saturate(material.attenuationColor.rgb);
    float distanceRatio = min(ray.distanceInGlass / material.attenuationDistance, 1e30);
    float3 throughput = exp(log(max(attenuation, 1e-30.xxx)) * distanceRatio);
    return transmitted * select(attenuation > 0.0, throughput, 0.0.xxx);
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

#if defined(OIT_MULTISAMPLED_GATHER)
#define OIT_SAMPLE_INTERPOLATION sample
#else
#define OIT_SAMPLE_INTERPOLATION
#endif

struct VSOutput
{
    float4 pos : SV_Position;
    [[vk::location(0)]] OIT_SAMPLE_INTERPOLATION float4 baseColor;
    [[vk::location(1)]] OIT_SAMPLE_INTERPOLATION float2 texCoord;
    [[vk::location(2)]] uint baseColorTextureIndex;
    [[vk::location(3)]] uint normalTextureIndex;
    [[vk::location(4)]] uint occlusionTextureIndex;
    [[vk::location(5)]] uint emissiveTextureIndex;
    [[vk::location(6)]] uint metallicRoughnessTextureIndex;
    [[vk::location(7)]] OIT_SAMPLE_INTERPOLATION float3 emissiveColor;
    [[vk::location(8)]] OIT_SAMPLE_INTERPOLATION float emissiveStrength;
    [[vk::location(9)]] OIT_SAMPLE_INTERPOLATION float2 metallicRoughness;
    [[vk::location(10)]] OIT_SAMPLE_INTERPOLATION float3 worldPos;
    [[vk::location(11)]] OIT_SAMPLE_INTERPOLATION float untexturedMaskDistance;
    [[vk::location(12)]] OIT_SAMPLE_INTERPOLATION float normalTextureScale;
    [[vk::location(13)]] OIT_SAMPLE_INTERPOLATION float occlusionStrength;
    [[vk::location(14)]] uint flags;
    [[vk::location(15)]] OIT_SAMPLE_INTERPOLATION float3 worldNormal;
    [[vk::location(16)]] OIT_SAMPLE_INTERPOLATION float4 worldTangent;
    [[vk::location(17)]] uint roughnessTextureIndex;
    [[vk::location(18)]] uint metalnessTextureIndex;
    [[vk::location(19)]] uint specularTextureIndex;
    [[vk::location(20)]] uint opacityTextureIndex;
    [[vk::location(21)]] uint transmissionTextureIndex;
    [[vk::location(22)]] nointerpolation float flatVertexAlpha;
    [[vk::location(23)]] OIT_SAMPLE_INTERPOLATION float specularFactor;
    [[vk::location(24)]] OIT_SAMPLE_INTERPOLATION float transmissionFactor;
    [[vk::location(25)]] uint objectIndex;
    [[vk::location(26)]] OIT_SAMPLE_INTERPOLATION float2 texCoord1;
};

#undef OIT_SAMPLE_INTERPOLATION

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

[earlydepthstencil]
[shader("fragment")]
float4 fragMain(VSOutput vertIn, bool isFrontFace : SV_IsFrontFace
#if defined(OIT_MULTISAMPLED_GATHER)
    , uint sampleIndex : SV_SampleIndex
#endif
    ) : SV_Target0
{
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

    // A surviving MASK fragment is fully covered before optical transmission.
    baseAlpha = alphaMasked ? 1.0 : baseAlpha;
    if (baseAlpha <= 0.01)
    {
        discard;
    }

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
    const bool unlit = (vertIn.flags & kPbrObjectFlagUnlit) != 0u;
    float transmissionWeight = unlit ? 0.0 : saturate(transmissionFactor * (1.0 - metallic));
    const bool hasExtendedPbr = HasExtendedPbrEffect(extendedTerms);
    float3 diffuseBaseColor = baseColor;
    if (hasExtendedPbr)
        diffuseBaseColor *= ExtendedPbrDiffuseReflectionWeight(extendedTerms);
    else if (transmissionWeight > 0.0)
        diffuseBaseColor *= 1.0 - transmissionFactor;
    // Extended PBR splits its own diffuse input. For the base BRDF pass a
    // reduced albedo, keeping the independently evaluated reflection F0.
    float3 directBaseColor = hasExtendedPbr ? baseColor : diffuseBaseColor;
    float3 areaBaseColor = transmissionWeight > 0.0 ? diffuseBaseColor : baseColor;
    float3 V = SafeNormalize(uCamera.cameraWorldPosition.xyz - vertIn.worldPos,
                             float3(0.0, 0.0, 1.0));
    if (transmissionWeight > 0.0 && all(uCamera.viewProj[3].xyz == 0.0))
        V = -SafeNormalize(uCamera.cameraForward.xyz, float3(0.0, 0.0, -1.0));
    float NdotV = max(dot(surfaceNormal.shadingNormal, V), 0.0);
    float3 iridescenceTint = ApproximateIridescenceTint(
        iridescence, material.iridescenceIor, iridescenceThickness, NdotV);
    float3 F0 = EvaluatePbrF0WithDielectricTint(
        baseColor, metallic, specularFactor, specularColor,
        material.ior, iridescenceTint);

    float environmentIntensity =
        max(TransparentFiniteOr(uLighting.environmentIntensity, 0.0), 0.0);
    float3 irradiance = LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
        RotateEnvironmentDirection(surfaceNormal.shadingNormal, uLighting.environmentOrientation.xy)).rgb) *
        environmentIntensity;
    float3 R = reflect(-V, ExtendedPbrIblNormal(
        surfaceNormal.shadingNormal, V, roughness, extendedTerms));
    float maxMipLevel = max(float(uLighting.prefilteredMipCount) - 1.0, 0.0);
    float3 prefilteredColor =
        TransparentFinite3Or(
            gPrefilteredCubemap.SampleLevel(envSampler, RotateEnvironmentDirection(R, uLighting.environmentOrientation.xy),
                                            roughness * maxMipLevel).rgb,
            0.0.xxx) *
        environmentIntensity;
    float2 brdf = max(
        TransparentFinite2Or(
            gBrdfLUT.Sample(brdfSampler, float2(NdotV, roughness)),
            0.0.xx),
        0.0.xx);
    float3 specularReflectance = SpecularIblReflectance(F0, brdf);
    float3 diffuseWeight = DiffuseIblWeight(specularReflectance, metallic);
    float diffuseAO = saturate(TransparentFiniteOr(occlusion, 1.0));
    float specularOcclusion = SpecularIblOcclusion(NdotV, roughness, diffuseAO);
    float3 diffuseIBL = irradiance * diffuseBaseColor * diffuseAO;
    float3 ambientFloor = ComputeTransparentAmbientFloor(
        diffuseBaseColor, occlusion, environmentIntensity, uLighting.bounceIntensity);
    float3 lighting = diffuseWeight * max(diffuseIBL, ambientFloor) +
        max(prefilteredColor, 0.0.xxx) * specularReflectance * specularOcclusion;
    if (extendedTerms.diffuseTransmissionFactor > 0.0)
    {
        float3 backsideIrradiance = LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
            RotateEnvironmentDirection(-surfaceNormal.shadingNormal, uLighting.environmentOrientation.xy)).rgb) *
            environmentIntensity;
        // Visible-side AO does not describe occlusion behind this thin surface.
        lighting += diffuseWeight * backsideIrradiance *
            extendedTerms.diffuseTransmissionColor *
            ExtendedPbrDiffuseTransmissionWeight(extendedTerms);
    }

    if (unlit)
        lighting = baseColor;

    float3 directLighting = 0.0.xxx;
    float3 directionalL = SafeNormalize(-uLighting.directionalDirection.xyz,
                                        float3(0.0, 1.0, 0.0));
    float3 directionalRadiance =
        uLighting.directionalColorIntensity.rgb * uLighting.directionalColorIntensity.a;
    const bool thinSurface = IsThinSurfaceGpuMaterial(vertIn.flags);
    const bool useLegacyThinTransmission = thinSurface && transmissionWeight <= 0.0 &&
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
        if (uLighting.shadowEnabled != 0u &&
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
        float directShadowVisibility = shadowFactor * contactVisibility;
        directLighting += EvaluateExtendedPbrLayeredDirectLight(
            directBaseColor, F0, metallic, roughness, surfaceNormal.shadingNormal, V,
            directionalL, directionalRadiance * directShadowVisibility,
            clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
            extendedTerms, clearcoatNormal);
        directLighting += EvaluateDiffuseBounceLight(
            diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
            surfaceNormal.geometricNormal, V, directionalL,
            directionalRadiance, shadowFactor, occlusion,
            uLighting.bounceIntensity);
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
            if (LocalShadowMapsEnabled(uLighting, uLocalShadow))
            {
                lightVisibility *= LocalPointLightShadowVisibility(
                    light, vertIn.worldPos, pointShadowNormal, L,
                    uLocalShadow, gLocalShadowAtlas, gLocalShadowSampler);
            }
            radiance *= lightVisibility;
            directLighting += EvaluateExtendedPbrLayeredDirectLight(
                directBaseColor, F0, metallic, roughness, surfaceNormal.shadingNormal,
                V, L, radiance, clearcoat, clearcoatRoughness, sheenColor,
                sheenRoughness, extendedTerms, clearcoatNormal);
            directLighting += EvaluateDiffuseBounceLight(
                diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
                surfaceNormal.geometricNormal, V, L, unshadowedRadiance,
                lightVisibility, occlusion, uLighting.bounceIntensity);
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
            AreaLightFrame frame = BuildAreaLightFrame(light);
            float areaShadowVisibility = 1.0;
            uint areaShadowRef = PackedLocalShadowAreaRef(uLocalShadow, i);
            if (LocalShadowMapsEnabled(uLighting, uLocalShadow) &&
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
            AreaLightLtcTerms ltcTerms;
            bool useLtc = TryEvaluateAreaLightLtc(uLighting, light, frame,
                vertIn.worldPos, areaBaseColor, F0, metallic, roughness,
                surfaceNormal.shadingNormal, V, clearcoat, clearcoatRoughness,
                sheenColor, sheenRoughness,
                thinSurface || transmissionFactor > 0.0 || hasExtendedPbr,
                ltcTerms, clearcoatNormal);
            bool correctDiffuseFresnel = useLtc && any(ltcTerms.diffuseCorrectionScale > 0.0.xxx);
            bool sampleDirectTerms = useLtc &&
                (ltcTerms.stableWeight < 1.0 || ltcTerms.fresnelWeight < 1.0);
            if (useLtc && !sampleDirectTerms && uLighting.bounceIntensity <= 0.0 && !correctDiffuseFresnel)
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
                        directBaseColor, F0, metallic, roughness,
                        surfaceNormal.shadingNormal, V, L, directRadiance,
                        clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
                        extendedTerms, clearcoatNormal);
                else if (sampleDirectTerms)
                {
                    AreaLightDirectTerms sample = EvaluateAreaLightSampledDirectTerms(
                        areaBaseColor, F0, metallic, roughness,
                        surfaceNormal.shadingNormal, V, L, directRadiance,
                        clearcoat, clearcoatRoughness, sheenColor, sheenRoughness,
                        clearcoatNormal);
                    sampledTerms.stable += sample.stable;
                    sampledTerms.fresnel += sample.fresnel;
                }
                if (uLighting.bounceIntensity > 0.0)
                    directLighting += EvaluateDiffuseBounceLight(
                        diffuseBaseColor, metallic, surfaceNormal.shadingNormal,
                        surfaceNormal.geometricNormal, V, L, radiance,
                        lightVisibility, occlusion, uLighting.bounceIntensity);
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
                            frame, vertIn.worldPos, integrationSampleCount, areaBaseColor,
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
            float3 clearcoatPrefiltered = TransparentFinite3Or(
                gPrefilteredCubemap.SampleLevel(
                    envSampler, RotateEnvironmentDirection(clearcoatR, uLighting.environmentOrientation.xy),
                    clearcoatRoughness * maxMipLevel).rgb,
                0.0.xxx) *
                environmentIntensity;
            float2 clearcoatBrdf =
                max(TransparentFinite2Or(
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
        }

        float sheenWeight = MaxComponent(sheenColor);
        if (sheenWeight > 0.0)
        {
            float grazing = pow(1.0 - NdotV, 2.0);
            float sheenScale = grazing * (1.0 - 0.35 * sheenRoughness);
            lighting = lighting * (1.0 - saturate(sheenWeight * 0.25)) +
                       sheenColor * irradiance * sheenScale * 0.35;
        }
        lighting += directLighting;
    }

    lighting += emissive;

    float3 surfaceColor = ApplyAerialPerspective(lighting, vertIn.worldPos, uCamera, uLighting);
    if (transmissionWeight > 0.0)
    {
        float3x3 model = (float3x3)uObjects[vertIn.objectIndex].model;
        float worldThickness = volumeThickness *
            length(mul(transpose(model), surfaceNormal.geometricNormal));
        const bool dispersive = worldThickness > 0.0 && material.dispersion > 0.0;
        float3 iors = GpuMaterialChannelIors(material);
        float4 entryClip = mul(uCamera.viewProj, float4(vertIn.worldPos, 1.0));
        float depth = entryClip.z / entryClip.w;
        uint refractionSample = 0u;
#if defined(OIT_MULTISAMPLED_GATHER)
        refractionSample = sampleIndex;
#endif
        float3 transmitted = 0.0.xxx;
        // Compute one ray for non-dispersive surfaces. Dispersive volumes
        // trace the authored RGB indices independently.
        [loop]
        for (uint channel = 0u; channel < (dispersive ? 3u : 1u); ++channel)
        {
            float ior = dispersive ? iors[channel] : iors.g;
            SceneRefractionRay ray = MakeSceneRefractionRay(
                vertIn.worldPos, -V, surfaceNormal.geometricNormal,
                surfaceNormal.shadingNormal, worldThickness, ior, isFrontFace);
            float3 color = SampleGlassTransmission(ray, material, ior, depth,
                refractionSample, roughness, maxMipLevel, environmentIntensity);
            if (dispersive)
                transmitted[channel] = color[channel];
            else
                transmitted = color;
        }
        float3 dielectricF0 = EvaluatePbrF0WithDielectricTint(baseColor, 0.0, specularFactor,
            specularColor, material.ior, iridescenceTint);
        float3 throughFresnel = 1.0.xxx - saturate(SpecularIblReflectance(dielectricF0, brdf));
        float throughCoat = 1.0 - clearcoat *
            FresnelSchlick(saturate(dot(clearcoatNormal, V)), IorToF0(1.5).xxx).x;
        // OIT still uses authored coverage. Adding the shifted opaque scene to
        // the covered fragment replaces that portion of the unshifted scene.
        surfaceColor += transmitted * baseColor * throughFresnel * (transmissionWeight * throughCoat);
    }

    uint2 pixelCoord = uint2(vertIn.pos.xy);
    uint nodeIndex = AllocateOitNode(pixelCoord);
    if (nodeIndex == INVALID_NODE_INDEX)
        return 0.0.xxxx;

#if defined(OIT_MULTISAMPLED_GATHER)
    const uint sampleFlags = OitSampleFlags(sampleIndex);
    // Intersecting surfaces can change order inside a pixel. Project the
    // sample-interpolated position to get the depth of this fragment sample.
    const float4 samplePosition = mul(uCamera.viewProj, float4(vertIn.worldPos, 1.0));
    const float nodeDepth = samplePosition.z / samplePosition.w;
#else
    const uint sampleFlags = 0u;
    const float nodeDepth = vertIn.pos.z;
#endif
    AppendOitNode(pixelCoord, nodeIndex, nodeDepth,
                  float4(surfaceColor, baseAlpha),
                  sampleFlags | OIT_NODE_MESH_TRANSPARENCY);
    return 0.0.xxxx;
}
