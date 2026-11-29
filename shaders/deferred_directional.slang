#include "brdf_common.slang"
#include "depth_normal_common.slang"
#include "area_light_common.slang"
#include "area_light_ltc.slang"
#include "material_data_common.slang"
#include "pbr_extended_deferred_common.slang"
#include "ddgi_lighting_common.slang"
#include "local_shadow_common.slang"
#include "screen_space_light_shadow_common.slang"
#include "shadow_common.slang"
#include "environment_sky_common.slang"
#include "aerial_perspective.slang"
#include "ray_shadow_read.slang"

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
[[vk::binding(2, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gAlbedoTexture;
[[vk::binding(3, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gNormalTexture;
[[vk::binding(4, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialTexture;
[[vk::binding(5, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gEmissiveTexture;
[[vk::binding(6, 0)]] DEFERRED_GBUFFER_TEXTURE(float) gDepthTexture;
[[vk::binding(7, 0)]] ConstantBuffer<ShadowBuffer> uShadow;
[[vk::binding(8, 0)]] Texture2DArray<float> gShadowAtlas;
[[vk::binding(9, 0)]] SamplerComparisonState gShadowSampler;
[[vk::binding(10, 0)]] TextureCube<float4> gIrradianceCubemap;
[[vk::binding(11, 0)]] TextureCube<float4> gPrefilteredCubemap;
[[vk::binding(12, 0)]] Texture2D<float2> gBrdfLUT;
[[vk::binding(13, 0)]] SamplerState envSampler;
[[vk::binding(14, 0)]] SamplerState brdfSampler;
[[vk::binding(15, 0)]] Texture2D<float> gAOTexture;
[[vk::binding(16, 0)]] SamplerState aoSampler;
[[vk::binding(17, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gSpecularTexture;
[[vk::binding(18, 0)]] ConstantBuffer<LocalShadowBuffer> uLocalShadow;
[[vk::binding(19, 0)]] Texture2DArray<float> gLocalShadowAtlas;
[[vk::binding(20, 0)]] SamplerComparisonState gLocalShadowSampler;
[[vk::binding(21, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialLayersTexture;
[[vk::binding(22, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialSheenTexture;
[[vk::binding(27, 0)]] DEFERRED_GBUFFER_TEXTURE(uint) gReceiverIds;
[[vk::binding(0, 1)]] ConstantBuffer<LightingBuffer> uLighting;
[[vk::binding(2, 1)]] StructuredBuffer<AreaLightData> uAreaLights;
[[vk::binding(3, 2)]] StructuredBuffer<GpuMaterial> uMaterials;

float DeferredFiniteOr(float value, float fallback)
{
    return isfinite(value) ? value : fallback;
}

float2 DeferredFinite2Or(float2 value, float2 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

float3 DeferredFinite3Or(float3 value, float3 fallback)
{
    return all(isfinite(value)) ? value : fallback;
}

static const float kDiffuseAmbientFloor = 0.04;
static const float DIRECTIONAL_CONTACT_SHADOW_LIT_THRESHOLD = 0.02;
static const float DIRECTIONAL_CONTACT_SHADOW_RADIANCE_THRESHOLD = 1.0e-4;

float3 ComputeDiffuseAmbientFloor(float3 albedo,
                                  float occlusion,
                                  float ssao,
                                  float environmentIntensity,
                                  float bounceIntensity)
{
    float environmentFloorScale =
        saturate(max(DeferredFiniteOr(environmentIntensity, 0.0), 0.0));
    float bounceFloorScale =
        saturate(max(DeferredFiniteOr(bounceIntensity, 0.0), 0.0));
    float ambientFloorScale = max(environmentFloorScale, bounceFloorScale);
    float diffuseOcclusion =
        saturate(DeferredFiniteOr(occlusion, 1.0)) *
        lerp(1.0, saturate(DeferredFiniteOr(ssao, 1.0)), 0.65);
    return max(DeferredFinite3Or(albedo, 0.0.xxx), 0.0.xxx) *
        (kDiffuseAmbientFloor * ambientFloorScale * diffuseOcclusion);
}

bool DeferredValidSceneDepth(float depth)
{
    return isfinite(depth) && depth > 0.0 && depth <= 1.0;
}

struct VSOutput
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float2 texCoord;
};

[shader("vertex")]
VSOutput vertMain(uint vertexIndex : SV_VertexID)
{
    static const float2 kPositions[3] = {
        float2(-1.0, -1.0),
        float2(3.0, -1.0),
        float2(-1.0, 3.0),
    };

    static const float2 kTexCoords[3] = {
        float2(0.0, 0.0),
        float2(2.0, 0.0),
        float2(0.0, 2.0),
    };

    VSOutput output;
    output.pos = float4(kPositions[vertexIndex], 0.0, 1.0);
    output.texCoord = kTexCoords[vertexIndex];
    return output;
}

float3 SampleBackgroundSky(float2 uv, float environmentIntensity)
{
    return SampleEnvironmentBackground(uv, uCamera.inverseViewProj,
        environmentIntensity, uLighting.environmentOrientation,
        uLighting.environmentBackground, uLighting.prefilteredMipCount,
        uLighting.environmentSunDirection, uLighting.environmentSunRadiance.rgb,
        gPrefilteredCubemap, envSampler);
}

float3 EvaluateDeferredAreaLight(uint areaIndex, AreaLightData light,
                                 float3 albedo,
                                 float3 F0, float metallic, float roughness,
                                 float3 geometricNormal, float3 normal,
                                 float3 coatNormal, float3 V,
                                 float3 worldPosition,
                                 DeferredMaterialLayerTerms layerTerms,
                                 ExtendedPbrTerms extended,
                                 bool thinSurface, float alpha,
                                 float occlusion, float bounceIntensity, float4 pixelPosition)
{
    if (!AreaLightHasRenderableRadiance(light)) return 0.0.xxx;
    AreaLightFrame frame = BuildAreaLightFrame(light);
    float3 directLighting = 0.0.xxx;
    float areaShadowVisibility = 1.0;
    uint areaShadowRef = PackedLocalShadowAreaRef(uLocalShadow, areaIndex);
    if (!RayAreaSelected(areaIndex) && LocalShadowMapsEnabled(uLighting, uLocalShadow) &&
        areaShadowRef != 0u)
    {
        // Integrate visibility from the emitter origins rendered into cube maps.
        // The budget determines how many emitter samples are available.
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
                light, frame, worldPosition, samplePosition,
                1.0 / float(visibilitySampleCount),
                visibilitySurfaceToLight);
            if (weight <= 0.0)
            {
                continue;
            }
            areaShadowVisibility += weight * LocalAreaLightShadowVisibility(
                areaIndex, light, worldPosition,
                ExtendedPbrDeferredShadowNormal(geometricNormal, normal,
                    visibilitySurfaceToLight, extended), visibilitySample,
                uLocalShadow, gLocalShadowAtlas, gLocalShadowSampler);
            visibilityWeightSum += weight;
        }
        areaShadowVisibility =
            visibilityWeightSum > 1.0e-4
                ? areaShadowVisibility / visibilityWeightSum
                : 1.0;
    }

    if (RayAreaSelected(areaIndex))
        areaShadowVisibility = RayShadowVisibility(pixelPosition, 5u + areaIndex);
    float transmissionWeight =
        saturate(DeferredFiniteOr(layerTerms.transmissionFactor, 0.0) *
                 (1.0 - metallic));

    AreaLightLtcTerms ltcTerms;
    bool useLtc = TryEvaluateAreaLightLtc(uLighting, light, frame,
        worldPosition, albedo, F0, metallic, roughness, normal, V,
        layerTerms.clearcoatFactor, layerTerms.clearcoatRoughness,
        layerTerms.sheenColor, layerTerms.sheenRoughness,
        thinSurface || transmissionWeight > 0.0 || HasExtendedPbrEffect(extended),
        ltcTerms, coatNormal);
    bool correctDiffuseFresnel = useLtc && any(ltcTerms.diffuseCorrectionScale > 0.0.xxx);
    bool sampleDirectTerms = useLtc &&
        (ltcTerms.stableWeight < 1.0 || ltcTerms.fresnelWeight < 1.0);
#ifdef CONTAINER_PROFILE_LTC_PATHS
    if (useLtc)
    {
        if (sampleDirectTerms)
            areaLtcPathMask |= LTC_PROFILE_SAMPLED_BLEND;
        if (correctDiffuseFresnel)
            areaLtcPathMask |= LTC_PROFILE_DIFFUSE_FRESNEL;
        if (correctDiffuseFresnel || ltcTerms.fresnelWeight < ltcTerms.stableWeight)
            areaLtcPathMask |= LTC_PROFILE_MATERIAL_RESIDUAL;
    }
    else if (uLighting.areaLightingMode == AREA_LIGHTING_MODE_LTC)
        areaLtcPathMask |= LTC_PROFILE_SAMPLED_FALLBACK;
#endif
    if (useLtc && !sampleDirectTerms && bounceIntensity <= 0.0 && !correctDiffuseFresnel)
    {
        directLighting += (ltcTerms.lighting.stable + ltcTerms.lighting.fresnel) *
            areaShadowVisibility;
        return directLighting;
    }

    uint integrationSampleCount = AreaLightIntegrationSampleCount(uLighting);
    float3 diffuseCorrection = 0.0.xxx;
    AreaLightDirectTerms sampledTerms;
    sampledTerms.stable = 0.0.xxx;
    sampledTerms.fresnel = 0.0.xxx;
    [loop]
    for (uint sampleIndex = 0u;
         sampleIndex < integrationSampleCount; ++sampleIndex)
    {
        float3 L;
        float3 radiance = EvaluateAreaLightSampleRadiance(
            light, frame, worldPosition, sampleIndex, integrationSampleCount, L);
        float lightVisibility = areaShadowVisibility;
        float3 directRadiance = radiance * lightVisibility;
        if (!useLtc)
            directLighting += EvaluateExtendedPbrLayeredDirectLight(
                albedo, F0, metallic, roughness, normal, V, L, directRadiance,
                layerTerms.clearcoatFactor, layerTerms.clearcoatRoughness,
                layerTerms.sheenColor, layerTerms.sheenRoughness, extended,
                coatNormal);
        else if (sampleDirectTerms)
        {
            AreaLightDirectTerms sample = EvaluateAreaLightSampledDirectTerms(
                albedo, F0, metallic, roughness, normal, V, L, directRadiance,
                layerTerms.clearcoatFactor, layerTerms.clearcoatRoughness,
                layerTerms.sheenColor, layerTerms.sheenRoughness, coatNormal);
            sampledTerms.stable += sample.stable;
            sampledTerms.fresnel += sample.fresnel;
        }
        if (bounceIntensity > 0.0)
            directLighting += EvaluateDiffuseBounceLight(
                albedo * ExtendedPbrDiffuseReflectionWeight(extended), metallic,
                normal, geometricNormal, V, L, radiance,
                lightVisibility, occlusion, bounceIntensity);
        if (correctDiffuseFresnel)
            diffuseCorrection += EvaluateAreaLightDiffuseFresnelCorrection(
                ltcTerms.diffuseCorrectionScale, normal, V, L, directRadiance);

        if (extended.diffuseTransmissionFactor <= 0.0 &&
            (thinSurface || transmissionWeight > 0.0))
        {
            float transmissionAlpha =
                thinSurface ? lerp(alpha, 0.0, transmissionWeight) : 0.0;
            float transmissionScale = thinSurface ? 1.0 : transmissionWeight;
            directLighting += EvaluateThinSurfaceTransmission(
                albedo, normal, V, L, directRadiance, transmissionAlpha, false) *
                transmissionScale;
        }
    }

    if (useLtc)
    {
        float3 ltcContribution;
        if (!TryCombineAreaLightLtcTerms(ltcTerms, areaShadowVisibility,
                diffuseCorrection, sampledTerms, ltcContribution))
        {
#ifdef CONTAINER_PROFILE_LTC_PATHS
            areaLtcPathMask |= LTC_PROFILE_SAMPLED_FALLBACK;
#endif
            // A coarse quadrature correction must not remove more energy
            // than the analytic diffuse term. Recover the sampled BRDF.
            ltcContribution = sampleDirectTerms ?
                sampledTerms.stable + sampledTerms.fresnel :
                EvaluateAreaLightSampledLayeredDirect(light,
                    frame, worldPosition, integrationSampleCount, albedo, F0,
                    metallic, roughness, normal, V, layerTerms.clearcoatFactor,
                    layerTerms.clearcoatRoughness, layerTerms.sheenColor,
                    layerTerms.sheenRoughness, coatNormal) * areaShadowVisibility;
        }
        directLighting += max(Finite3Or(ltcContribution, 0.0.xxx), 0.0.xxx);
    }

    return directLighting;
}

[shader("fragment")]
float4 fragMain(VSOutput input DEFERRED_GBUFFER_SAMPLE_INPUT) : SV_Target0
{
    uint width = 0u;
    uint height = 0u;
#if defined(DEFERRED_MSAA_GBUFFER)
    uint sampleCount;
    gDepthTexture.GetDimensions(width, height, sampleCount);
#else
    gDepthTexture.GetDimensions(width, height);
#endif
    // Use integer pixel loads for the G-buffer to avoid filtering material IDs,
    // normal encodings, and depth across geometry edges.
    uint2 pixelCoord = uint2(input.pos.xy);
    pixelCoord = min(pixelCoord, uint2(max(width, 1u) - 1u, max(height, 1u) - 1u));
    float2 sampleOffset = DEFERRED_GBUFFER_SAMPLE_OFFSET(input.pos.xy);
    float2 uv = (float2(pixelCoord) + sampleOffset) / float2(max(width, 1u), max(height, 1u));

    float depth = DEFERRED_GBUFFER_LOAD(gDepthTexture, pixelCoord);
    float environmentIntensity =
        max(DeferredFiniteOr(uLighting.environmentIntensity, 0.0), 0.0);
    float bounceIntensity =
        max(DeferredFiniteOr(uLighting.bounceIntensity, 0.0), 0.0);
    float4 emissiveSample = DEFERRED_GBUFFER_LOAD(gEmissiveTexture, pixelCoord);
    float3 emissive = DeferredFinite3Or(emissiveSample.rgb, 0.0.xxx);

    if (!DeferredValidSceneDepth(depth))
    {
        float3 skyColor = SampleBackgroundSky(uv, environmentIntensity);
        return float4(skyColor + emissive, 1.0);
    }

    float4 albedo = DEFERRED_GBUFFER_LOAD(gAlbedoTexture, pixelCoord);
    if (RayDirectionalSelected() && uRayShadowRead.options.y != 0u)
        return float4(RayShadowDebug(input.pos), 1.0);
    albedo.rgb = max(DeferredFinite3Or(albedo.rgb, 0.0.xxx), 0.0.xxx);
    albedo.a = saturate(DeferredFiniteOr(albedo.a, 0.0));
    if (albedo.a <= 0.0)
    {
        float3 skyColor = SampleBackgroundSky(uv, environmentIntensity);
        return float4(skyColor + emissive, 1.0);
    }

    float4 normalSample = DEFERRED_GBUFFER_LOAD(gNormalTexture, pixelCoord);
    float3 normal = SafeNormalize(normalSample.xyz * 2.0 - 1.0,
                                  float3(0.0, 1.0, 0.0));
    float4 material = DEFERRED_GBUFFER_LOAD(gMaterialTexture, pixelCoord);
    float4 specularSample = DEFERRED_GBUFFER_LOAD(gSpecularTexture, pixelCoord);
    material.xyz = DeferredFinite3Or(material.xyz, float3(0.0, 1.0, 1.0));
    material.w = DeferredFiniteOr(material.w, 0.0);
    specularSample.rgb = DeferredFinite3Or(specularSample.rgb, 0.04.xxx);
    uint materialIndex = DecodeGBufferMaterialIndex(material.w);
    GpuMaterial materialData = uMaterials[materialIndex];
    DeferredMaterialLayerTerms layerTerms =
        DecodeDeferredMaterialLayerTerms(materialData,
            DEFERRED_GBUFFER_LOAD(gMaterialLayersTexture, pixelCoord),
            DEFERRED_GBUFFER_LOAD(gMaterialSheenTexture, pixelCoord));
    layerTerms.transmissionFactor =
        saturate(DeferredFiniteOr(layerTerms.transmissionFactor, 0.0));
    layerTerms.clearcoatFactor =
        saturate(DeferredFiniteOr(layerTerms.clearcoatFactor, 0.0));
    float3 coatNormal = DecodeDeferredClearcoatNormal(
        float3(normalSample.a, specularSample.a, emissiveSample.a),
        layerTerms.clearcoatFactor, normal);
    layerTerms.clearcoatRoughness =
        clamp(DeferredFiniteOr(layerTerms.clearcoatRoughness, 1.0),
              0.045, 1.0);
    layerTerms.sheenColor =
        max(DeferredFinite3Or(layerTerms.sheenColor, 0.0.xxx), 0.0.xxx);
    layerTerms.sheenRoughness =
        clamp(DeferredFiniteOr(layerTerms.sheenRoughness, 1.0), 0.045, 1.0);
    layerTerms.iridescenceFactor =
        saturate(DeferredFiniteOr(layerTerms.iridescenceFactor, 0.0));
    ExtendedPbrTerms extended = LoadDeferredExtendedPbrTerms(
        materialData, int2(pixelCoord), layerTerms.transmissionFactor DEFERRED_GBUFFER_SAMPLE_ARGS);
    float diffuseReflectionWeight = ExtendedPbrDiffuseReflectionWeight(extended);

    float metallic = saturate(DeferredFiniteOr(material.x, 0.0));
    float roughness = clamp(DeferredFiniteOr(material.y, 1.0), 0.045, 1.0);
    float occlusion = saturate(DeferredFiniteOr(material.z, 1.0));
    bool thinSurface = IsThinSurfaceGpuMaterial(materialData.flags);
    float3 worldPosition;
    if (!TryReconstructWorldPosition(uv, depth, uCamera.inverseViewProj,
                                     worldPosition))
    {
        return float4(emissive, 1.0);
    }
    float3 geometricNormal = ReconstructDepthGeometricNormal(
        pixelCoord, uint2(width, height), worldPosition, normal,
        gDepthTexture, uCamera.inverseViewProj DEFERRED_DEPTH_SAMPLE_ARGS);
    float3 V = SafeNormalize(uCamera.cameraWorldPosition.xyz - worldPosition, float3(0.0, 0.0, 1.0));
    // GBuffer metadata also retains thin flags authored on the object.
    uint ddgiReceiverFlags = DecodeGBufferThinSurface(material.w) ?
        (kGpuMaterialFlagDoubleSided | kGpuMaterialFlagAlphaMask) : 0u;
    DdgiLookupResult ddgi = LookupDdgiDiffuseReceiver(materialData, ddgiReceiverFlags,
        layerTerms.transmissionFactor, worldPosition, geometricNormal, normal, V);
    float ddgiCoverage = saturate(ddgi.coverage);
    bounceIntensity *= 1.0 - ddgiCoverage;
    float3 L = SafeNormalize(-uLighting.directionalDirection.xyz, float3(0.0, 1.0, 0.0));
    float3 lightColor =
        max(DeferredFinite3Or(uLighting.directionalColorIntensity.rgb, 0.0.xxx),
            0.0.xxx) *
        max(DeferredFiniteOr(uLighting.directionalColorIntensity.a, 0.0), 0.0);
    uint receiverKey = uLighting.lightReceiverLinksReady != 0u
        ? DEFERRED_GBUFFER_LOAD(gReceiverIds, pixelCoord) : 0u;
    bool receivesDirectional = LightAffectsReceiver(uLighting.lightReceiverLinks,
        uLighting.lightReceiverLinksReady, uLighting.directionalReceiverCollection, receiverKey);
    float directionalRadiance = max(max(lightColor.r, lightColor.g), lightColor.b);
    float NdotV = max(dot(normal, V), 0.0);

    // Positive view-axis depth selects the cascade. Camera forward is uploaded
    // once per frame; reconstructing it here would cost two matrix transforms
    // for every lit pixel.
    float3 cameraForward =
        SafeNormalize(uCamera.cameraForward.xyz, float3(0.0, 0.0, -1.0));
    float viewDepth =
        max(dot(worldPosition - uCamera.cameraWorldPosition.xyz, cameraForward), 0.0);

    // Shadow evaluation.
    float shadowFactor = 1.0;
    float contactVisibility = 1.0;
    float3 shadowNormal = ExtendedPbrDeferredShadowNormal(
        geometricNormal, normal, L, extended);
    float NdotLForShadow = dot(shadowNormal, L);
    bool coatFacesLight = layerTerms.clearcoatFactor > 0.0 &&
        dot(coatNormal, V) > 0.0 && dot(coatNormal, L) > 0.0;
    if (receivesDirectional && !RayDirectionalSelected() && uLighting.shadowEnabled != 0u &&
        (NdotLForShadow > 0.0 || thinSurface || coatFacesLight))
    {
        shadowFactor = ComputeShadowFactor(
            worldPosition, shadowNormal, uLighting.directionalDirection.xyz,
            viewDepth, uShadow, gShadowAtlas, gShadowSampler);
        if (shadowFactor > DIRECTIONAL_CONTACT_SHADOW_LIT_THRESHOLD &&
            directionalRadiance > DIRECTIONAL_CONTACT_SHADOW_RADIANCE_THRESHOLD &&
            ShadowFiniteOr(uShadow.contactShadowSettings.x, 0.0) > 0.0)
        {
            contactVisibility = ScreenSpaceDirectionalContactVisibility(
                worldPosition, shadowNormal, L,
                uShadow.contactShadowSettings.y,
                uShadow.contactShadowSettings.z,
                uShadow.contactShadowSettings.w,
                gContactDepthTexture, gContactNormalTexture,
                uCamera.viewProj, uCamera.inverseViewProj);
        }
    }

    float iridescenceThickness = layerTerms.iridescenceThickness;
    float3 F0 = EvaluateDeferredPbrF0FromDielectricColor(
        albedo.rgb, metallic, specularSample.rgb,
        layerTerms.iridescenceFactor, materialData.iridescenceIor,
        iridescenceThickness, NdotV);
    if (receivesDirectional && RayDirectionalSelected()) shadowFactor = RayShadowVisibility(input.pos, 0u);
    float directShadowVisibility = shadowFactor * contactVisibility;
    float3 directLighting = 0.0.xxx;
    if (receivesDirectional)
    {
        directLighting = EvaluateExtendedPbrLayeredDirectLight(
            albedo.rgb, F0, metallic, roughness, normal, V, L, lightColor,
            layerTerms.clearcoatFactor, layerTerms.clearcoatRoughness,
            layerTerms.sheenColor, layerTerms.sheenRoughness, extended,
            coatNormal) * directShadowVisibility;
        directLighting += EvaluateDiffuseBounceLight(
            albedo.rgb * diffuseReflectionWeight, metallic,
            normal, geometricNormal, V, L, lightColor,
            shadowFactor, occlusion, bounceIntensity);
    }

    float transmissionWeight =
        saturate(DeferredFiniteOr(layerTerms.transmissionFactor, 0.0) *
                 (1.0 - metallic));
    if (receivesDirectional && extended.diffuseTransmissionFactor <= 0.0 &&
        (thinSurface || transmissionWeight > 0.0))
    {
        float transmissionAlpha =
            thinSurface ? lerp(albedo.a, 0.0, transmissionWeight) : 0.0;
        float transmissionScale = thinSurface ? 1.0 : transmissionWeight;
        directLighting += EvaluateThinSurfaceTransmission(
            albedo.rgb, normal, V, L, lightColor, transmissionAlpha, false) *
            transmissionScale * directShadowVisibility;
    }

#ifdef CONTAINER_PROFILE_LTC_PATHS
    areaLtcPathMask = 0u;
#endif
    uint areaLightCount = min(uLighting.areaLightCount, MAX_AREA_LIGHTS);
    for (uint areaIndex = 0u; areaIndex < areaLightCount; ++areaIndex)
    {
        AreaLightData light = uAreaLights[areaIndex];
        if (!LightAffectsReceiver(uLighting.lightReceiverLinks, uLighting.lightReceiverLinksReady,
                                  light.receiverCollection, receiverKey))
            continue;
        directLighting += EvaluateDeferredAreaLight(
            areaIndex, light, albedo.rgb, F0, metallic, roughness,
            geometricNormal, normal, coatNormal, V, worldPosition,
            layerTerms, extended, thinSurface,
            albedo.a, occlusion, bounceIntensity, input.pos);
    }

    // Use the same directional specular reflectance for both split-sum lobes.
    float3 irradiance =
        LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
            RotateEnvironmentDirection(normal, uLighting.environmentOrientation.xy)).rgb) *
        environmentIntensity;
    irradiance = lerp(irradiance, DdgiDiffuseIrradiance(ddgi), ddgiCoverage);
    float3 diffuseIBL = irradiance * albedo.rgb * diffuseReflectionWeight;

    float3 baseSpecularR = reflect(-V,
        ExtendedPbrIblNormal(normal, V, roughness, extended));
    float maxMipLevel = max(float(uLighting.prefilteredMipCount) - 1.0, 0.0);
    float3 prefilteredColor =
        DeferredFinite3Or(
            gPrefilteredCubemap.SampleLevel(envSampler, RotateEnvironmentDirection(baseSpecularR, uLighting.environmentOrientation.xy),
                                            roughness * maxMipLevel).rgb,
            0.0.xxx) *
        environmentIntensity;
    float2 brdf = max(
        DeferredFinite2Or(gBrdfLUT.Sample(brdfSampler, float2(NdotV, roughness)),
                          0.0.xx),
        0.0.xx);
    float3 specularReflectance = SpecularIblReflectance(F0, brdf);
    float3 specularIBL = max(prefilteredColor, 0.0.xxx) * specularReflectance;
    float3 kD_ibl = DiffuseIblWeight(specularReflectance, metallic);

    // Screen-space AO (GTAO).
    float ssao = 1.0;
    if (uLighting.gtaoEnabled != 0u)
    {
        ssao = saturate(DeferredFiniteOr(gAOTexture.Sample(aoSampler, uv), 1.0));
    }

    float diffuseAO = occlusion * ssao;
    float specularOcclusion = SpecularIblOcclusion(NdotV, roughness, diffuseAO);
    float3 diffuseFloor = ComputeDiffuseAmbientFloor(
        albedo.rgb, occlusion, ssao, environmentIntensity, bounceIntensity) *
        ((1.0 - ddgiCoverage) * diffuseReflectionWeight);
    float3 ambientLighting = kD_ibl * max(diffuseIBL * diffuseAO, diffuseFloor) +
        specularIBL * specularOcclusion;
    if (extended.diffuseTransmissionFactor > 0.0)
    {
        // Incident light from the other hemisphere has independent probe
        // coverage and uses the opposite environment direction. Front AO is
        // not a measurement of occlusion behind a thin transmitting surface.
        DdgiLookupResult backDdgi = LookupDdgiDiffuseBackReceiver(
            materialData, ddgiReceiverFlags, layerTerms.transmissionFactor,
            extended.diffuseTransmissionFactor, worldPosition,
            geometricNormal, normal, V);
        float3 backIrradiance = LambertIrradiance(gIrradianceCubemap.Sample(envSampler,
            RotateEnvironmentDirection(-normal, uLighting.environmentOrientation.xy)).rgb) *
            environmentIntensity;
        backIrradiance = lerp(backIrradiance,
            DdgiDiffuseIrradiance(backDdgi), saturate(backDdgi.coverage));
        ambientLighting += kD_ibl * backIrradiance *
            extended.diffuseTransmissionColor *
            ExtendedPbrDiffuseTransmissionWeight(extended);
    }
    // Layer the environment response exactly once, using the geometry pass's
    // sampled factors. Direct lighting already evaluates these layers above.
    if (layerTerms.clearcoatFactor > 0.0)
    {
        float clearcoatRoughness = layerTerms.clearcoatRoughness;
        float3 coatReflection = reflect(-V, coatNormal);
        float coatNdotV = max(dot(coatNormal, V), 0.0);
        float3 clearcoatPrefiltered = DeferredFinite3Or(
            gPrefilteredCubemap.SampleLevel(envSampler, RotateEnvironmentDirection(coatReflection, uLighting.environmentOrientation.xy),
                clearcoatRoughness * maxMipLevel).rgb, 0.0.xxx) * environmentIntensity;
        float2 clearcoatBrdf = max(DeferredFinite2Or(
            gBrdfLUT.Sample(brdfSampler, float2(coatNdotV, clearcoatRoughness)),
            0.0.xx), 0.0.xx);
        float3 clearcoatIbl = EvaluateSpecularIblMultipleScattering(
            clearcoatPrefiltered, IorToF0(1.5).xxx, clearcoatBrdf);
        ambientLighting = ambientLighting *
            DeferredClearcoatBaseEnergyScale(layerTerms.clearcoatFactor) +
            clearcoatIbl * layerTerms.clearcoatFactor;
    }
    if (MaxComponent3(layerTerms.sheenColor) > 0.0)
    {
        float sheenScale = pow(1.0 - NdotV, 2.0) *
            (1.0 - 0.35 * layerTerms.sheenRoughness);
        ambientLighting = ambientLighting *
            DeferredSheenBaseEnergyScale(layerTerms.sheenColor) +
            layerTerms.sheenColor * irradiance * sheenScale * 0.35;
    }
    float3 finalColor =
        DeferredFinite3Or(ambientLighting + directLighting + emissive, 0.0.xxx);

#ifdef CONTAINER_PROFILE_LTC_PATHS
    float sceneAlpha = float(LTC_PROFILE_MARKER + areaLtcPathMask);
    return float4(ApplyAerialPerspective(finalColor, worldPosition, uCamera, uLighting), sceneAlpha);
#else
    return float4(ApplyAerialPerspective(finalColor, worldPosition, uCamera, uLighting), 1.0);
#endif
}
