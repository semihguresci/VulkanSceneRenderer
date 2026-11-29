// tiled_lighting.slang — Fullscreen pass that accumulates point light
// contributions using the tile light grid built by tile_light_cull.slang.
// Replaces the per-light stencil draw loop.

#include "brdf_common.slang"
#include "depth_normal_common.slang"
#include "lighting_structs.slang"
#include "material_data_common.slang"
#include "pbr_extended_deferred_common.slang"
#include "ddgi_lighting_common.slang"
#include "push_constants_common.slang"
#include "local_shadow_common.slang"
#define RAY_SHADOW_READ_SET 3
#include "ray_shadow_read.slang"
#include "screen_space_light_shadow_common.slang"

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> uCamera;
[[vk::binding(2, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gAlbedoTexture;
[[vk::binding(3, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gNormalTexture;
[[vk::binding(4, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialTexture;
[[vk::binding(5, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gEmissiveTexture;
[[vk::binding(6, 0)]] DEFERRED_GBUFFER_TEXTURE(float) gDepthTexture;
[[vk::binding(17, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gSpecularTexture;
[[vk::binding(18, 0)]] ConstantBuffer<LocalShadowBuffer> uLocalShadow;
[[vk::binding(19, 0)]] Texture2DArray<float> gLocalShadowAtlas;
[[vk::binding(20, 0)]] SamplerComparisonState gLocalShadowSampler;
[[vk::binding(21, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialLayersTexture;
[[vk::binding(22, 0)]] DEFERRED_GBUFFER_TEXTURE(float4) gMaterialSheenTexture;
[[vk::binding(27, 0)]] DEFERRED_GBUFFER_TEXTURE(uint) gReceiverIds;
// Bindings 7-9 remain reserved for directional shadow inputs.

// Set 1: tile resources.
[[vk::binding(0, 1)]] StructuredBuffer<PointLightData> uLights;
[[vk::binding(1, 1)]] StructuredBuffer<TileLightGrid> uTileGrid;
[[vk::binding(2, 1)]] StructuredBuffer<uint> uLightIndexList;
[[vk::binding(3, 1)]] ConstantBuffer<LightingBuffer> uLighting;
[[vk::binding(3, 2)]] StructuredBuffer<GpuMaterial> uMaterials;

[[vk::push_constant]]
ConstantBuffer<TiledLightingPushConstants> pc;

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

static const float LOCAL_CONTACT_SHADOW_RADIANCE_THRESHOLD = 1.0e-4;
static const float LOCAL_CONTACT_SHADOW_VISIBILITY_THRESHOLD = 0.02;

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

[shader("fragment")]
float4 fragMain(VSOutput input DEFERRED_GBUFFER_SAMPLE_INPUT) : SV_Target0
{
    if (RayDirectionalSelected() && uRayShadowRead.options.y != 0u) return 0.0.xxxx;
    uint width = 0u;
    uint height = 0u;
#if defined(DEFERRED_MSAA_GBUFFER)
    uint sampleCount;
    gDepthTexture.GetDimensions(width, height, sampleCount);
#else
    gDepthTexture.GetDimensions(width, height);
#endif
    uint2 pixelCoord = uint2(input.pos.xy);
    pixelCoord = min(pixelCoord, uint2(max(width, 1u) - 1u, max(height, 1u) - 1u));

    float depth = DEFERRED_GBUFFER_LOAD(gDepthTexture, pixelCoord);
    if (!isfinite(depth) || depth <= 0.0 || depth > 1.0)
    {
        return 0.0.xxxx;
    }

    // Look up the screen/depth cluster for this pixel.
    uint tileCountX = max(pc.tileCountX, 1u);
    uint tileCountY = max(pc.tileCountY, 1u);
    uint2 tileCoord = min(pixelCoord / TILE_SIZE,
                          uint2(tileCountX - 1u, tileCountY - 1u));
    uint safeDepthSliceCount = max(pc.depthSliceCount, 1u);
    uint sliceZ = DepthToClusterSlice(depth, pc.cameraNear, pc.cameraFar,
                                      safeDepthSliceCount);
    uint clusterIndex =
        (sliceZ * tileCountY + tileCoord.y) * tileCountX + tileCoord.x;
    TileLightGrid tile = uTileGrid[clusterIndex];
    uint lightCount = min(tile.count, MAX_LIGHTS_PER_TILE);
    if (lightCount == 0u)
    {
        return 0.0.xxxx;
    }

    float4 albedo = DEFERRED_GBUFFER_LOAD(gAlbedoTexture, pixelCoord);
    if (albedo.a <= 0.0)
    {
        return 0.0.xxxx;
    }

    float4 normalSample = DEFERRED_GBUFFER_LOAD(gNormalTexture, pixelCoord);
    float3 normal = SafeNormalize(normalSample.xyz * 2.0 - 1.0,
                                  float3(0.0, 1.0, 0.0));
    float4 material = DEFERRED_GBUFFER_LOAD(gMaterialTexture, pixelCoord);
    float4 specularSample = DEFERRED_GBUFFER_LOAD(gSpecularTexture, pixelCoord);
    uint materialIndex = DecodeGBufferMaterialIndex(material.w);
    GpuMaterial materialData = uMaterials[materialIndex];
    DeferredMaterialLayerTerms layerTerms =
        DecodeDeferredMaterialLayerTerms(materialData,
            DEFERRED_GBUFFER_LOAD(gMaterialLayersTexture, pixelCoord),
            DEFERRED_GBUFFER_LOAD(gMaterialSheenTexture, pixelCoord));
    float3 coatNormal = normal;
    [branch]
    if (layerTerms.clearcoatFactor > 0.0)
    {
        float coatNormalZ = DEFERRED_GBUFFER_LOAD(gEmissiveTexture, pixelCoord).a;
        coatNormal = DecodeDeferredClearcoatNormal(
            float3(normalSample.a, specularSample.a, coatNormalZ),
            layerTerms.clearcoatFactor, normal);
    }

    float2 sampleOffset = DEFERRED_GBUFFER_SAMPLE_OFFSET(input.pos.xy);
    float2 uv = (float2(pixelCoord) + sampleOffset) / float2(max(width, 1u), max(height, 1u));
    float3 worldPosition;
    if (!TryReconstructWorldPosition(uv, depth, uCamera.inverseViewProj,
                                     worldPosition))
    {
        return 0.0.xxxx;
    }
    float3 geometricNormal = ReconstructDepthGeometricNormal(
        pixelCoord, uint2(width, height), worldPosition, normal,
        gDepthTexture, uCamera.inverseViewProj DEFERRED_DEPTH_SAMPLE_ARGS);

    float metallic = saturate(material.x);
    float roughness = clamp(material.y, 0.045, 1.0);
    bool thinSurface = IsThinSurfaceGpuMaterial(materialData.flags);
    ExtendedPbrTerms extended = LoadDeferredExtendedPbrTerms(
        materialData, int2(pixelCoord), layerTerms.transmissionFactor DEFERRED_GBUFFER_SAMPLE_ARGS);
    float3 V = SafeNormalize(uCamera.cameraWorldPosition.xyz - worldPosition, float3(0.0, 0.0, 1.0));
    float bounceIntensity = pc.bounceIntensity;
    if (bounceIntensity > 0.0)
    {
        uint ddgiReceiverFlags = DecodeGBufferThinSurface(material.w) ?
            (kGpuMaterialFlagDoubleSided | kGpuMaterialFlagAlphaMask) : 0u;
        DdgiLookupResult ddgi = LookupDdgiDiffuseReceiver(materialData, ddgiReceiverFlags,
            layerTerms.transmissionFactor, worldPosition, geometricNormal, normal, V);
        bounceIntensity *= 1.0 - saturate(ddgi.coverage);
    }
    float NdotV = max(dot(normal, V), 0.0);
    float iridescenceThickness = layerTerms.iridescenceThickness;
    float3 F0 = EvaluateDeferredPbrF0FromDielectricColor(
        albedo.rgb, metallic, specularSample.rgb,
        layerTerms.iridescenceFactor, materialData.iridescenceIor,
        iridescenceThickness, NdotV);
    float transmissionWeight =
        saturate(layerTerms.transmissionFactor * (1.0 - metallic));

    float3 totalLighting = 0.0.xxx;
    uint receiverKey = uLighting.lightReceiverLinksReady != 0u
        ? DEFERRED_GBUFFER_LOAD(gReceiverIds, pixelCoord) : 0u;

    for (uint i = 0; i < lightCount; ++i)
    {
        uint lightIdx = uLightIndexList[tile.offset + i];
        PointLightData light = uLights[lightIdx];
        if (!PointLightHasRenderableIntensity(light) ||
            !LightAffectsReceiver(uLighting.lightReceiverLinks, uLighting.lightReceiverLinksReady,
                                  light.receiverCollection, receiverKey))
        {
            continue;
        }

        float3 lightVector = light.positionRadius.xyz - worldPosition;
        float lightRadius = light.positionRadius.w;
        float distanceSq = dot(lightVector, lightVector);
        if (PointLightHasFiniteRange(lightRadius) &&
            distanceSq >= lightRadius * lightRadius)
        {
            continue;
        }

        float invDistance = rsqrt(max(distanceSq, 1e-8));
        float3 L = lightVector * invDistance;
        float3 shadowNormal = ExtendedPbrDeferredShadowNormal(
            geometricNormal, normal, L, extended);
        float attenuation = PointLightAttenuation(distanceSq, lightRadius);
        float coneAttenuation = LocalLightAngularIntensity(light, L);
        float3 radiance =
            light.colorIntensity.rgb * light.colorIntensity.a * attenuation *
            coneAttenuation;
        float3 unshadowedRadiance = radiance;
        float lightVisibility = 1.0;
        bool useLocalShadowMap =
            LocalShadowMapsEnabled(pc.localShadowEnabled, uLocalShadow) &&
            PointLightHasLocalShadowLayers(light, uLocalShadow);
        if (!RayPointSelected(lightIdx) && useLocalShadowMap)
        {
            lightVisibility *= LocalPointLightShadowVisibility(
                light, worldPosition, shadowNormal, L, uLocalShadow,
                gLocalShadowAtlas, gLocalShadowSampler);
        }
        if (!RayPointSelected(lightIdx) && pc.contactVisibilityEnabled != 0u &&
            ShouldTracePointLightContactShadow(radiance, lightVisibility))
        {
            lightVisibility *= ScreenSpacePointLightContactVisibility(
                worldPosition, shadowNormal, light.positionRadius.xyz, gContactDepthTexture,
                gContactNormalTexture, uCamera.viewProj, uCamera.inverseViewProj);
        }
        if (RayPointSelected(lightIdx)) lightVisibility = RayShadowVisibility(input.pos, 1u + lightIdx);
        radiance *= lightVisibility;
        totalLighting += EvaluateExtendedPbrLayeredDirectLight(
            albedo.rgb, F0, metallic, roughness, normal, V, L, radiance,
            layerTerms.clearcoatFactor, layerTerms.clearcoatRoughness,
            layerTerms.sheenColor, layerTerms.sheenRoughness, extended,
            coatNormal);
        totalLighting += EvaluateDiffuseBounceLight(
            albedo.rgb * ExtendedPbrDiffuseReflectionWeight(extended), metallic,
            normal, geometricNormal, V, L, unshadowedRadiance,
            lightVisibility, saturate(material.z), bounceIntensity);
        if (extended.diffuseTransmissionFactor <= 0.0 &&
            (thinSurface || transmissionWeight > 0.0))
        {
            float transmissionAlpha =
                thinSurface ? lerp(albedo.a, 0.0, transmissionWeight) : 0.0;
            float transmissionScale = thinSurface ? 1.0 : transmissionWeight;
            totalLighting += EvaluateThinSurfaceTransmission(
                albedo.rgb, normal, V, L, radiance, transmissionAlpha, false) *
                transmissionScale;
        }
    }

    return float4(totalLighting, 1.0);
}
