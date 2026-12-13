#pragma once

#include <Container/renderer/lighting/LightPushConstants.h>
#include <Container/utility/SceneData.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

namespace shader_abi {
namespace host_detail {

using Json = nlohmann::json;

template<class T>
constexpr const char* scalarName() {
  static_assert(std::is_same_v<T, float> || std::is_same_v<T, std::uint32_t> ||
                std::is_same_v<T, std::uint64_t>, "Unsupported raster storage type");
  if constexpr (std::is_same_v<T, float>) return "float32";
  if constexpr (std::is_same_v<T, std::uint32_t>) return "uint32";
  // Physical addresses (IES profiles and light receiver links) use uint64_t.
  return "uint64";
}

template<class T>
Json shape(std::type_identity<T>) {
  return {{"type", scalarName<T>()}};
}

template<glm::length_t N, class T, glm::qualifier Q>
Json shape(std::type_identity<glm::vec<N, T, Q>>) {
  return {{"type", scalarName<T>()}, {"components", N}};
}

template<glm::length_t C, glm::length_t R, class T, glm::qualifier Q>
Json shape(std::type_identity<glm::mat<C, R, T, Q>>) {
  // GLM indexes matrices by column, then row. Uploads copy the matrix as-is.
  using Matrix = glm::mat<C, R, T, Q>;
  static_assert(sizeof(Matrix) == C * sizeof(typename Matrix::col_type));
  return {{"type", scalarName<T>()}, {"rows", R}, {"columns", C},
          {"matrixStride", sizeof(typename Matrix::col_type)}, {"major", "column"}};
}

template<class T, std::size_t N>
Json shape(std::type_identity<T[N]>) {
  auto element = shape(std::type_identity<T>{});
  element["arrayCount"] = N;
  element["arrayStride"] = sizeof(T);
  return element;
}

// AtmosphereLut stores shader vector elements in contiguous std::array rows.
template<class T, std::size_t Components, std::size_t N>
Json shape(std::type_identity<std::array<std::array<T, Components>, N>>) {
  return {{"type", scalarName<T>()}, {"components", Components},
          {"arrayCount", N}, {"arrayStride", sizeof(std::array<T, Components>)}};
}

template<class Field>
void member(Json& fields, std::string name, std::size_t offset) {
  if constexpr (std::is_same_v<Field, container::gpu::GpuTextureTransform>) {
    static_assert(std::is_standard_layout_v<Field>);
    member<decltype(Field::row0)>(fields, name + ".row0", offset + offsetof(Field, row0));
    member<decltype(Field::row1)>(fields, name + ".row1", offset + offsetof(Field, row1));
  } else {
    auto field = shape(std::type_identity<Field>{});
    field["offset"] = offset;
    field["size"] = sizeof(Field);
    fields[std::move(name)] = std::move(field);
  }
}

template<class Record>
Json& members(Json& types, const char* shader, const char* host) {
  static_assert(std::is_standard_layout_v<Record>);
  auto& block = types[shader];
  block = {{"host", host}, {"size", sizeof(Record)}, {"alignment", alignof(Record)},
           {"members", Json::object()}};
  return block.at("members");
}

} // namespace host_detail

// The inventory selects production members by name. Their types and storage
// locations come from the compiler, including nested transform row offsets.
inline nlohmann::json hostTypes() {
  auto types = nlohmann::json::object();
#define ABI_MEMBER(name) host_detail::member<decltype(T::name)>(fields, #name, offsetof(T, name))
  {
    using T = container::gpu::CameraData;
    auto& fields = host_detail::members<T>(types, "CameraBuffer", "CameraData");
    ABI_MEMBER(viewProj);
    ABI_MEMBER(inverseViewProj);
    ABI_MEMBER(cameraWorldPosition);
    ABI_MEMBER(cameraForward);
    ABI_MEMBER(unjitteredViewProj);
    ABI_MEMBER(previousViewProj);
    ABI_MEMBER(previousJitteredViewProj);
    ABI_MEMBER(previousInverseViewProj);
    ABI_MEMBER(jitterUv);
    ABI_MEMBER(temporalInfo);
    ABI_MEMBER(renderExtent);
  }
  {
    using T = container::gpu::ObjectData;
    auto& fields = host_detail::members<T>(types, "ObjectBuffer", "ObjectData");
    ABI_MEMBER(model);
    ABI_MEMBER(normalMatrix0);
    ABI_MEMBER(normalMatrix1);
    ABI_MEMBER(normalMatrix2);
    ABI_MEMBER(objectInfo);
    ABI_MEMBER(boundingSphere);
    ABI_MEMBER(previousModel);
    ABI_MEMBER(temporalInfo);
  }
  {
    using T = container::gpu::GpuMaterial;
    auto& fields = host_detail::members<T>(types, "GpuMaterial", "GpuMaterial");
    ABI_MEMBER(color);
    ABI_MEMBER(emissiveColor);
    ABI_MEMBER(emissiveStrength);
    ABI_MEMBER(metallicRoughness);
    ABI_MEMBER(alphaCutoff);
    ABI_MEMBER(normalTextureScale);
    ABI_MEMBER(occlusionStrength);
    ABI_MEMBER(baseColorTextureIndex);
    ABI_MEMBER(normalTextureIndex);
    ABI_MEMBER(occlusionTextureIndex);
    ABI_MEMBER(emissiveTextureIndex);
    ABI_MEMBER(metallicRoughnessTextureIndex);
    ABI_MEMBER(roughnessTextureIndex);
    ABI_MEMBER(metalnessTextureIndex);
    ABI_MEMBER(specularTextureIndex);
    ABI_MEMBER(heightTextureIndex);
    ABI_MEMBER(opacityTextureIndex);
    ABI_MEMBER(transmissionTextureIndex);
    ABI_MEMBER(specularColorTextureIndex);
    ABI_MEMBER(clearcoatTextureIndex);
    ABI_MEMBER(clearcoatRoughnessTextureIndex);
    ABI_MEMBER(clearcoatNormalTextureIndex);
    ABI_MEMBER(thicknessTextureIndex);
    ABI_MEMBER(sheenColorTextureIndex);
    ABI_MEMBER(sheenRoughnessTextureIndex);
    ABI_MEMBER(iridescenceTextureIndex);
    ABI_MEMBER(iridescenceThicknessTextureIndex);
    ABI_MEMBER(flags);
    ABI_MEMBER(opacityFactor);
    ABI_MEMBER(specularFactor);
    ABI_MEMBER(heightScale);
    ABI_MEMBER(heightOffset);
    ABI_MEMBER(transmissionFactor);
    ABI_MEMBER(ior);
    ABI_MEMBER(dispersion);
    ABI_MEMBER(clearcoatFactor);
    ABI_MEMBER(clearcoatRoughnessFactor);
    ABI_MEMBER(clearcoatNormalTextureScale);
    ABI_MEMBER(thicknessFactor);
    ABI_MEMBER(attenuationDistance);
    ABI_MEMBER(sheenRoughnessFactor);
    ABI_MEMBER(iridescenceFactor);
    ABI_MEMBER(iridescenceIor);
    ABI_MEMBER(iridescenceThicknessMinimum);
    ABI_MEMBER(iridescenceThicknessMaximum);
    ABI_MEMBER(specularColorFactor);
    ABI_MEMBER(attenuationColor);
    ABI_MEMBER(sheenColorFactor);
    ABI_MEMBER(baseColorTextureTransform);
    ABI_MEMBER(normalTextureTransform);
    ABI_MEMBER(occlusionTextureTransform);
    ABI_MEMBER(emissiveTextureTransform);
    ABI_MEMBER(metallicRoughnessTextureTransform);
    ABI_MEMBER(roughnessTextureTransform);
    ABI_MEMBER(metalnessTextureTransform);
    ABI_MEMBER(specularTextureTransform);
    ABI_MEMBER(heightTextureTransform);
    ABI_MEMBER(opacityTextureTransform);
    ABI_MEMBER(transmissionTextureTransform);
    ABI_MEMBER(specularColorTextureTransform);
    ABI_MEMBER(clearcoatTextureTransform);
    ABI_MEMBER(clearcoatRoughnessTextureTransform);
    ABI_MEMBER(clearcoatNormalTextureTransform);
    ABI_MEMBER(thicknessTextureTransform);
    ABI_MEMBER(sheenColorTextureTransform);
    ABI_MEMBER(sheenRoughnessTextureTransform);
    ABI_MEMBER(iridescenceTextureTransform);
    ABI_MEMBER(iridescenceThicknessTextureTransform);
    ABI_MEMBER(anisotropyDiffuseFactors);
    ABI_MEMBER(diffuseTransmissionColorFactor);
    ABI_MEMBER(anisotropyTextureIndex);
    ABI_MEMBER(diffuseTransmissionTextureIndex);
    ABI_MEMBER(diffuseTransmissionColorTextureIndex);
    ABI_MEMBER(extendedPadding);
    ABI_MEMBER(anisotropyTextureTransform);
    ABI_MEMBER(diffuseTransmissionTextureTransform);
    ABI_MEMBER(diffuseTransmissionColorTextureTransform);
    ABI_MEMBER(experimentalFactors);
    ABI_MEMBER(scatterColorFactor);
    ABI_MEMBER(experimentalTextures);
    ABI_MEMBER(retroreflectionTextureTransform);
    ABI_MEMBER(scatterStrengthTextureTransform);
    ABI_MEMBER(scatterColorTextureTransform);
    ABI_MEMBER(specularGlossinessDiffuse);
    ABI_MEMBER(specularGlossinessSpecular);
  }
  {
    using T = container::gpu::GpuTextureMetadata;
    auto& fields = host_detail::members<T>(types, "GpuTextureMetadata", "GpuTextureMetadata");
    ABI_MEMBER(samplerIndex);
    ABI_MEMBER(samplerCount);
    ABI_MEMBER(padding1);
    ABI_MEMBER(padding2);
  }
  {
    using T = container::gpu::LightingData;
    auto& fields = host_detail::members<T>(types, "LightingBuffer", "LightingData");
    ABI_MEMBER(directionalDirection);
    ABI_MEMBER(directionalColorIntensity);
    ABI_MEMBER(pointLightCount);
    ABI_MEMBER(shadowEnabled);
    ABI_MEMBER(gtaoEnabled);
    ABI_MEMBER(tileCullEnabled);
    ABI_MEMBER(prefilteredMipCount);
    ABI_MEMBER(environmentIntensity);
    ABI_MEMBER(areaLightCount);
    ABI_MEMBER(localShadowEnabled);
    ABI_MEMBER(bounceIntensity);
    ABI_MEMBER(localContactVisibility);
    ABI_MEMBER(areaLightingMode);
    ABI_MEMBER(areaLightSampleCount);
    ABI_MEMBER(environmentOrientation);
    ABI_MEMBER(environmentBackground);
    ABI_MEMBER(environmentSunDirection);
    ABI_MEMBER(environmentSunRadiance);
    ABI_MEMBER(aerialGeometry);
    ABI_MEMBER(aerialDensity);
    ABI_MEMBER(atmosphereLut);
    ABI_MEMBER(lightReceiverLinks);
    ABI_MEMBER(directionalReceiverCollection);
    ABI_MEMBER(lightReceiverLinksReady);
  }
  {
    using T = container::gpu::PointLightData;
    auto& fields = host_detail::members<T>(types, "PointLightData", "PointLightData");
    ABI_MEMBER(positionRadius);
    ABI_MEMBER(colorIntensity);
    ABI_MEMBER(directionInnerCos);
    ABI_MEMBER(coneOuterCosType);
    ABI_MEMBER(iesTangent);
    host_detail::member<decltype(T::iesProfileAddress)>(fields, "iesProfile", offsetof(T, iesProfileAddress));
    ABI_MEMBER(receiverCollection);
    ABI_MEMBER(receiverPadding);
  }
  {
    using T = container::gpu::AreaLightData;
    auto& fields = host_detail::members<T>(types, "AreaLightData", "AreaLightData");
    ABI_MEMBER(positionRange);
    ABI_MEMBER(colorIntensity);
    ABI_MEMBER(directionType);
    ABI_MEMBER(tangentHalfSize);
    ABI_MEMBER(bitangentHalfSize);
    ABI_MEMBER(receiverCollection);
    // The shader names the individual scalar lanes of the host padding array.
    using Padding = decltype(T::receiverPadding);
    for (std::size_t i = 0; i < std::tuple_size_v<Padding>; ++i)
      host_detail::member<Padding::value_type>(fields, "receiverPadding" + std::to_string(i),
          offsetof(T, receiverPadding) + i * sizeof(Padding::value_type));
  }
  {
    using T = container::gpu::SceneClipState;
    auto& fields = host_detail::members<T>(types, "SceneClipState", "SceneClipState");
    ABI_MEMBER(boxClipEnabled);
    ABI_MEMBER(boxClipInvert);
    ABI_MEMBER(boxClipPlaneCount);
    ABI_MEMBER(padding0);
    ABI_MEMBER(boxClipPlanes);
  }
  {
    using T = container::gpu::BindlessPushConstants;
    auto& fields = host_detail::members<T>(types, "BindlessPushConstants", "BindlessPushConstants");
    ABI_MEMBER(objectIndex);
    ABI_MEMBER(sectionPlaneEnabled);
    ABI_MEMBER(semanticColorMode);
    ABI_MEMBER(padding0);
    ABI_MEMBER(sectionPlane);
  }
  {
    using T = container::renderer::LightPushConstants;
    auto& fields = host_detail::members<T>(types, "LightPushConstants", "LightPushConstants");
    ABI_MEMBER(positionRadius);
    ABI_MEMBER(colorIntensity);
    ABI_MEMBER(directionInnerCos);
    ABI_MEMBER(coneOuterCosType);
    ABI_MEMBER(contactVisibilityEnabled);
    ABI_MEMBER(localShadowEnabled);
    ABI_MEMBER(bounceIntensity);
    ABI_MEMBER(padding2);
  }
#undef ABI_MEMBER
  return types;
}

} // namespace shader_abi
