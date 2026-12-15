#include "lighting_structs.slang"
#include "brdf_common.slang"
#include "shadow_common.slang"
#include "neural_capture_exclusion.slang"
#define SCENE_CLIP_SET 2
#include "scene_clip_common.slang"
#undef SCENE_CLIP_SET

[[vk::binding(0, 0)]] ConstantBuffer<CameraBuffer> camera;
[[vk::binding(7, 0)]] ConstantBuffer<ShadowBuffer> uShadow;
[[vk::binding(8, 0)]] Texture2DArray<float> shadowAtlas;
[[vk::binding(9, 0)]] SamplerComparisonState shadowSampler;
[[vk::binding(10, 0)]] TextureCube<float4> irradianceMap;
[[vk::binding(11, 0)]] TextureCube<float4> specularMap;
[[vk::binding(12, 0)]] Texture2D<float2> brdfLut;
[[vk::binding(13, 0)]] SamplerState environmentSampler;
[[vk::binding(14, 0)]] SamplerState brdfSampler;
[[vk::binding(0, 3)]] ConstantBuffer<LightingBuffer> lighting;
#define OIT_WRITE_SET 1
#include "oit_write_common.slang"
#undef OIT_WRITE_SET

struct GaussianSplat
{
    float4 centerOpacity;
    float4 rotation;
    float4 scale;
};

struct GaussianSplatDraw
{
    column_major float4x4 worldFromField;
    GaussianSplat* splats;
    float* coefficients;
    uint coefficientCount;
    uint colorFlags;
    uint boundedOitRows;
    uint footprintFilter;
    NeuralCaptureExclusionRegion* exclusions;
    uint exclusionCount;
    uint relightable;
    float4 sectionPlane;
};

[[vk::push_constant]] GaussianSplatDraw draw;

// Matches GaussianSplatFootprintFilter::Pixel. The projected covariance is in
// physical scene framebuffer pixels, including after a resize or DPI change.
static const uint kPixelFootprintFilter = 1u;
static const float kPixelFilterVariance = 0.1;
static const uint kGaussianSplatMaterialFloatCount = 8u;
static const uint kAllOitRows = 0xffffffffu;

struct SplatVertex
{
    float4 position : SV_Position;
#if defined(OIT_MULTISAMPLED_GATHER)
    [[vk::location(0)]] sample float2 gaussian;
#else
    [[vk::location(0)]] noperspective float2 gaussian;
#endif
    [[vk::location(1)]] nointerpolation float4 colorOpacity;
    [[vk::location(2)]] nointerpolation float distanceFromCamera;
    [[vk::location(3)]] nointerpolation float4 normalRoughness;
    [[vk::location(4)]] nointerpolation float metallic;
    [[vk::location(5)]] nointerpolation uint2 oitWindowOrigin;
};

float3 RotateSplatAxis(float4 rotation, float3 axis)
{
    return axis + 2.0 * cross(rotation.xyz, cross(rotation.xyz, axis) + rotation.w * axis);
}

float3 LoadSplatCoefficient(float* coefficients, uint index)
{
    const uint offset = index * 3u;
    return float3(coefficients[offset], coefficients[offset + 1u], coefficients[offset + 2u]);
}

// Real spherical harmonics with the Condon–Shortley phase and the training
// bias defined by KHR_gaussian_splatting, ordered by degree then order.
float3 EvaluateSplatColor(float* coefficients, uint count, float3 direction)
{
    const float x = direction.x, y = direction.y, z = direction.z;
    const float xx = x * x, yy = y * y, zz = z * z;
    float3 color = 0.5.xxx + LoadSplatCoefficient(coefficients, 0u) * 0.2820947918;
    if (count >= 4u)
    {
        color += LoadSplatCoefficient(coefficients, 1u) * (-0.4886025119 * y);
        color += LoadSplatCoefficient(coefficients, 2u) * ( 0.4886025119 * z);
        color += LoadSplatCoefficient(coefficients, 3u) * (-0.4886025119 * x);
    }
    if (count >= 9u)
    {
        color += LoadSplatCoefficient(coefficients, 4u) * ( 1.0925484306 * x * y);
        color += LoadSplatCoefficient(coefficients, 5u) * (-1.0925484306 * y * z);
        color += LoadSplatCoefficient(coefficients, 6u) * ( 0.3153915653 * (2.0 * zz - xx - yy));
        color += LoadSplatCoefficient(coefficients, 7u) * (-1.0925484306 * x * z);
        color += LoadSplatCoefficient(coefficients, 8u) * ( 0.5462742153 * (xx - yy));
    }
    if (count >= 16u)
    {
        color += LoadSplatCoefficient(coefficients, 9u) * (-0.5900435899 * y * (3.0 * xx - yy));
        color += LoadSplatCoefficient(coefficients, 10u) * (2.8906114426 * x * y * z);
        color += LoadSplatCoefficient(coefficients, 11u) * (-0.4570457995 * y * (4.0 * zz - xx - yy));
        color += LoadSplatCoefficient(coefficients, 12u) * (0.3731763326 * z * (2.0 * zz - 3.0 * xx - 3.0 * yy));
        color += LoadSplatCoefficient(coefficients, 13u) * (-0.4570457995 * x * (4.0 * zz - xx - yy));
        color += LoadSplatCoefficient(coefficients, 14u) * (1.4453057213 * z * (xx - yy));
        color += LoadSplatCoefficient(coefficients, 15u) * (-0.5900435899 * x * (xx - 3.0 * yy));
    }
    return max(color, 0.0.xxx);
}

float2 ProjectCovarianceAxis(float4 clipAxis, float2 centerNdc, float inverseW)
{
    return (clipAxis.xy - centerNdc * clipAxis.w) * inverseW * camera.renderExtent.xy * 0.5;
}

bool OutsideGaussianPlane(float centerDistance, float3 deviations)
{
    return centerDistance < 0.0 && -centerDistance > 3.0 * length(deviations);
}

[shader("vertex")]
SplatVertex vertMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    SplatVertex output;
    output.position = float4(2.0, 2.0, 0.0, 1.0);
    output.gaussian = 0.0.xx;
    output.colorOpacity = 0.0.xxxx;
    output.distanceFromCamera = 0.0;
    output.normalRoughness = 0.0.xxxx;
    output.metallic = 0.0;
    output.oitWindowOrigin = uint2(0u, 0u);
    const GaussianSplat splat = draw.splats[instance];
    const float4 worldCenter = mul(draw.worldFromField, float4(splat.centerOpacity.xyz, 1.0));
    const float4 clip = mul(camera.viewProj, worldCenter);
    if (!all(isfinite(clip)) || clip.w <= 1e-6 || clip.z < 0.0 || clip.z > clip.w ||
        splat.centerOpacity.w <= 0.0 || any(camera.renderExtent.xy <= 0.0.xx))
        return output;

    const float3x3 basis = (float3x3)draw.worldFromField;
    const float inverseW = rcp(clip.w);
    const float2 center = clip.xy * inverseW;
    const float4 clipX = mul(camera.viewProj, float4(mul(basis, RotateSplatAxis(splat.rotation, float3(splat.scale.x, 0, 0))), 0.0));
    const float4 clipY = mul(camera.viewProj, float4(mul(basis, RotateSplatAxis(splat.rotation, float3(0, splat.scale.y, 0))), 0.0));
    const float4 clipZ = mul(camera.viewProj, float4(mul(basis, RotateSplatAxis(splat.rotation, float3(0, 0, splat.scale.z))), 0.0));
    const bool pixelFilter = draw.footprintFilter == kPixelFootprintFilter;
    if (any(abs(clip.xy) > clip.w.xx))
    {
        // Test the three-sigma ellipsoid in homogeneous clip space before
        // the perspective Jacobian stretches off-screen, near-plane splats.
        const float3 w = float3(clipX.w, clipY.w, clipZ.w);
        const float3 x = float3(clipX.x, clipY.x, clipZ.x);
        const float3 y = float3(clipX.y, clipY.y, clipZ.y);
        const float2 filterMargin = pixelFilter
            ? 6.0 * sqrt(kPixelFilterVariance) * (clip.w + 3.0 * length(w)) * camera.renderExtent.zw
            : 0.0.xx;
        if (OutsideGaussianPlane(clip.w + clip.x + filterMargin.x, w + x) ||
            OutsideGaussianPlane(clip.w - clip.x + filterMargin.x, w - x) ||
            OutsideGaussianPlane(clip.w + clip.y + filterMargin.y, w + y) ||
            OutsideGaussianPlane(clip.w - clip.y + filterMargin.y, w - y))
            return output;
    }
    const float2 axisX = ProjectCovarianceAxis(clipX, center, inverseW);
    const float2 axisY = ProjectCovarianceAxis(clipY, center, inverseW);
    const float2 axisZ = ProjectCovarianceAxis(clipZ, center, inverseW);
    const float3 screenX = float3(axisX.x, axisY.x, axisZ.x);
    const float3 screenY = float3(axisX.y, axisY.y, axisZ.y);
    const float xx = dot(screenX, screenX), yy = dot(screenY, screenY), xy = dot(screenX, screenY);
    const float halfTrace = 0.5 * (xx + yy);
    const float radial = length(float2(0.5 * (xx - yy), xy));
    float majorVariance = halfTrace + radial;
    if (!isfinite(majorVariance) || majorVariance <= 0.0)
        return output;
    const float3 covarianceArea = cross(screenX, screenY);
    float minorVariance;
    if (pixelFilter)
    {
        // The cross product estimates the determinant without subtracting
        // nearly equal terms. Divide out the major standard deviation before
        // squaring to avoid inflating the intermediate range on long splats.
        const float3 scaledArea = covarianceArea * rsqrt(majorVariance);
        minorVariance = dot(scaledArea, scaledArea);
    }
    else
    {
        minorVariance = dot(covarianceArea, covarianceArea) / majorVariance;
    }
    if (!isfinite(minorVariance) || minorVariance <= 0.0)
        return output;

    float opacity = splat.centerOpacity.w;
    if (pixelFilter)
    {
        // Convolving with an isotropic Gaussian adds its variance to both
        // eigenvalues. The product of the two per-axis width ratios preserves
        // the integral of the opacity profile as the ellipse grows.
        const float2 originalVariance = float2(majorVariance, minorVariance);
        const float2 filteredVariance = originalVariance + kPixelFilterVariance;
        const float2 widthRatio = sqrt(originalVariance / filteredVariance);
        opacity *= widthRatio.x * widthRatio.y;
        if (opacity <= 0.0)
            return output;
        majorVariance = filteredVariance.x;
        minorVariance = filteredVariance.y;
    }
    const float angle = radial > 0.0 ? 0.5 * atan2(2.0 * xy, xx - yy) : 0.0;
    const float2 major = float2(cos(angle), sin(angle)) * sqrt(majorVariance);
    const float2 minor = float2(-sin(angle), cos(angle)) * sqrt(minorVariance);
    const float2 corner = float2((vertex & 1u) != 0u ? 3.0 : -3.0, (vertex & 2u) != 0u ? 3.0 : -3.0);
    const float2 offsetNdc = (major * corner.x + minor * corner.y) * 2.0 * camera.renderExtent.zw;
    output.position = float4(clip.xy + offsetNdc * clip.w, clip.zw);
    output.gaussian = corner;
    if (draw.boundedOitRows != 0u && draw.boundedOitRows != kAllOitRows)
    {
        const float2 uv = saturate(center * float2(0.5, -0.5) + 0.5);
        const uint2 pixel = uint2(uv * camera.renderExtent.xy);
        const uint2 halfWindow = uint2(OIT_COUNTER_STRIPE_COUNT, draw.boundedOitRows) / 2u;
        output.oitWindowOrigin = pixel - min(pixel, halfWindow);
    }

    const float3 view = worldCenter.xyz - camera.cameraWorldPosition.xyz;
    output.distanceFromCamera = length(view);
    const uint shFloats = draw.coefficientCount * 3u;
    if (draw.relightable != 0u)
    {
        float* material = draw.coefficients + instance * (shFloats + kGaussianSplatMaterialFloatCount) + shFloats;
        const float3 localNormal = float3(material[0], material[1], material[2]);
        const float3 x = mul(basis, float3(1, 0, 0));
        const float3 y = mul(basis, float3(0, 1, 0));
        const float3 z = mul(basis, float3(0, 0, 1));
        const float3 cofactorX = cross(y, z);
        const float3 transformedNormal = cofactorX * localNormal.x + cross(z, x) * localNormal.y +
                                         cross(x, y) * localNormal.z;
        const float orientation = dot(x, cofactorX) < 0.0 ? -1.0 : 1.0;
        output.normalRoughness = float4(SafeNormalize(orientation * transformedNormal, float3(0, 1, 0)), material[3]);
        output.colorOpacity = float4(material[4], material[5], material[6], opacity);
        output.metallic = material[7];
        return output;
    }
    const float3 worldDirection = view / max(output.distanceFromCamera, 1e-8);
    // Applying inverse node rotation to the viewing direction is equivalent
    // to rotating the SH coefficients. Column lengths remove authored scale.
    const float3 localDirection = float3(
        dot(worldDirection, normalize(mul(basis, float3(1, 0, 0)))),
        dot(worldDirection, normalize(mul(basis, float3(0, 1, 0)))),
        dot(worldDirection, normalize(mul(basis, float3(0, 0, 1)))));
    const float3 color = EvaluateSplatColor(draw.coefficients + instance * shFloats,
                                           draw.coefficientCount, localDirection);
    output.colorOpacity = float4(color, opacity);
    return output;
}

float2 GaussianFragmentNdc(float2 position)
{
    return position * camera.renderExtent.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
}

bool GaussianClippingEnabled()
{
    return draw.exclusionCount != 0u || uSceneClip.boxClipEnabled != 0u || any(draw.sectionPlane != 0.0.xxxx);
}

float3 RelightGaussian(SplatVertex input, float3 world)
{
    const float3 albedo = input.colorOpacity.rgb;
    const float metallic = input.metallic;
    const float roughness = clamp(input.normalRoughness.w, 0.045, 1.0);
    const float3 cameraForward = SafeNormalize(camera.cameraForward.xyz, float3(0, 0, -1));
    const float3 V = all(camera.viewProj[3].xyz == 0.0)
        ? -cameraForward : SafeNormalize(camera.cameraWorldPosition.xyz - world, -cameraForward);
    float3 N = input.normalRoughness.xyz;
    if (dot(N, V) < 0.0)
        N = -N;
    const float3 F0 = lerp(0.04.xxx, albedo, metallic);
    const float2 envOrientation = lighting.environmentOrientation.xy;
    const float environmentIntensity = max(lighting.environmentIntensity, 0.0);
    const float3 diffuse = LambertIrradiance(irradianceMap.SampleLevel(environmentSampler,
        RotateEnvironmentDirection(N, envOrientation), 0.0).rgb) * albedo;
    const float mip = roughness * max(float(lighting.prefilteredMipCount) - 1.0, 0.0);
    const float3 reflected = specularMap.SampleLevel(environmentSampler,
        RotateEnvironmentDirection(reflect(-V, N), envOrientation), mip).rgb;
    const float2 brdf = brdfLut.SampleLevel(brdfSampler, float2(saturate(dot(N, V)), roughness), 0.0);
    const float3 specular = SpecularIblReflectance(F0, brdf);
    float3 result = environmentIntensity * (DiffuseIblWeight(specular, metallic) * diffuse + specular * reflected);

    if (LightAffectsReceiver(lighting.lightReceiverLinks, lighting.lightReceiverLinksReady,
                            lighting.directionalReceiverCollection, 0u))
    {
        const float3 L = SafeNormalize(-lighting.directionalDirection.xyz, float3(0, 1, 0));
        const float3 radiance = lighting.directionalColorIntensity.rgb * lighting.directionalColorIntensity.a;
        float visibility = 1.0;
        if (lighting.shadowEnabled != 0u && dot(N, L) > 0.0 && any(radiance > 0.0.xxx))
        {
            const float viewDepth = max(dot(world - camera.cameraWorldPosition.xyz, cameraForward), 0.0);
            visibility = ComputeShadowFactor(world, N, lighting.directionalDirection.xyz, viewDepth,
                                             uShadow, shadowAtlas, shadowSampler);
        }
        result += EvaluatePbrDirectLight(albedo, F0, metallic, roughness, N, V, L, visibility * radiance);
    }
    return max(result, 0.0.xxx);
}

float CameraDistanceDepth(float4 position, float distanceFromCamera)
{
    const float clipWPerUnit = mul(camera.viewProj, float4(camera.cameraForward.xyz, 0.0)).w;
    if (abs(clipWPerUnit) <= 1e-6)
        return position.z;

    // Express the center's radial distance as reverse-Z depth along this
    // pixel ray, allowing ordinary transparent geometry to share the sort.
    const float2 ndc = GaussianFragmentNdc(position.xy);
    const float4 nearPoint = mul(camera.inverseViewProj, float4(ndc, 1.0, 1.0));
    const float3 cameraOrigin = camera.cameraWorldPosition.xyz;
    const float3 ray = normalize(nearPoint.xyz / nearPoint.w - cameraOrigin);
    const float4 projected = mul(camera.viewProj, float4(cameraOrigin + ray * distanceFromCamera, 1.0));
    return projected.w > 0.0 && isfinite(projected.z) ? saturate(projected.z / projected.w) : position.z;
}

[shader("fragment")]
[earlydepthstencil]
void fragMain(SplatVertex input
#if defined(OIT_MULTISAMPLED_GATHER)
              , uint sampleIndex : SV_SampleIndex
#endif
              )
{
    const float squaredRadius = dot(input.gaussian, input.gaussian);
    if (squaredRadius > 9.0 || !all(isfinite(input.colorOpacity)))
        return;
    const float alpha = input.colorOpacity.a * exp(-0.5 * squaredRadius);
    if (alpha <= 0.0)
        return;
    const bool siteCapture = (draw.colorFlags & OIT_NODE_NEURAL_GAUSSIAN) != 0u;
    const bool clipping = siteCapture && GaussianClippingEnabled();
    const bool relightable = draw.relightable != 0u;
    float3 color = input.colorOpacity.rgb;
    if (clipping || relightable)
    {
        // Use the same billboard depth for project clipping, shadows and the OIT sort.
        const float4 homogeneous = mul(camera.inverseViewProj,
            float4(GaussianFragmentNdc(input.position.xy), input.position.z, 1.0));
        if (all(isfinite(homogeneous)) && abs(homogeneous.w) > 1e-8)
        {
            const float3 world = homogeneous.xyz / homogeneous.w;
            if (clipping && (SceneClipPlanesClip(world, 1u, draw.sectionPlane) ||
                NeuralCaptureExcludes(draw.exclusions, draw.exclusionCount, world)))
                return;
            if (relightable)
                color = RelightGaussian(input, world);
        }
        else if (relightable)
            return;
    }
    const uint2 pixel = uint2(input.position.xy);
    // At most one pixel per stripe in each window row. Large footprints
    // still contribute outside the window via saturating reservations.
    const uint2 window = uint2(OIT_COUNTER_STRIPE_COUNT, draw.boundedOitRows);
    const bool bounded = draw.boundedOitRows == kAllOitRows ||
        (all(pixel >= input.oitWindowOrigin) && all(pixel - input.oitWindowOrigin < window));
    uint index;
    if (bounded)
        index = AllocateBoundedOitNode(pixel);
    else
        index = AllocateOitNode(pixel);
    if (index == INVALID_NODE_INDEX)
        return;
    uint flags = draw.colorFlags;
    if (siteCapture && (flags & OIT_NODE_SRGB_GAUSSIAN) != 0u)
    {
        color = OitDecodeSrgb(color);
        flags &= ~OIT_NODE_SRGB_GAUSSIAN;
    }
#if defined(OIT_MULTISAMPLED_GATHER)
    flags |= OitSampleFlags(sampleIndex);
#endif
    const float depth = siteCapture ? input.position.z : CameraDistanceDepth(input.position, input.distanceFromCamera);
    AppendOitNode(pixel, index, depth, float4(color, alpha), flags);
}
