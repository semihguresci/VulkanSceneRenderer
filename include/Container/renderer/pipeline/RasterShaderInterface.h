#pragma once

#include "Container/renderer/lighting/LightPushConstants.h"
#include "Container/utility/SceneData.h"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <span>

namespace container::renderer::raster {

// These are the declarations used to create Vulkan layouts. They are also
// available to the shader interface check without a device or Vulkan loader.
enum class Pipeline { GBuffer, ForwardOpaque, DeferredLighting };
enum class Set { Scene, Light, Lighting, Oit, Empty, DdgiRead };

[[nodiscard]] inline std::span<const Set> sets(Pipeline pipeline, bool ddgi) {
  static constexpr std::array scene{Set::Scene};
  static constexpr std::array forward{Set::Scene, Set::Light, Set::Oit, Set::Lighting, Set::DdgiRead};
  // Both lighting paths reserve set 4 for DDGI. Deferred has no set 3 payload.
  static constexpr std::array deferred{Set::Lighting, Set::Light, Set::Scene, Set::Empty, Set::DdgiRead};
  switch (pipeline) {
  case Pipeline::GBuffer: return scene;
  case Pipeline::ForwardOpaque: return std::span{forward}.first(ddgi ? 5 : 4);
  case Pipeline::DeferredLighting: return std::span{deferred}.first(ddgi ? 5 : 3);
  }
  return {};
}

[[nodiscard]] constexpr VkPushConstantRange pushRange(Pipeline pipeline) {
  const auto size = pipeline == Pipeline::DeferredLighting
                        ? sizeof(LightPushConstants)
                        : sizeof(gpu::BindlessPushConstants);
  return {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, static_cast<uint32_t>(size)};
}

// Samplers use a device-budgeted count. The material texture array has a
// fixed capacity, checked against the device limits by SceneManager.
[[nodiscard]] constexpr auto sceneBindings(uint32_t samplerCapacity, bool rayTracing = false) {
  constexpr VkShaderStageFlags stages =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  constexpr VkShaderStageFlags withGeometry = stages | VK_SHADER_STAGE_GEOMETRY_BIT;
  const VkShaderStageFlags materialStages =
      rayTracing ? stages | VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_ANY_HIT_BIT_KHR : stages;
  return std::array<VkDescriptorSetLayoutBinding, 7>{{
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, withGeometry, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, nullptr},
      {2, VK_DESCRIPTOR_TYPE_SAMPLER, samplerCapacity, materialStages, nullptr},
      {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, materialStages, nullptr},
      {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, materialStages, nullptr},
      {5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, gpu::kMaterialTextureDescriptorCapacity, materialStages, nullptr},
      {6, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, withGeometry, nullptr},
  }};
}

[[nodiscard]] constexpr auto lightBindings(bool rayTracing = false) {
  VkShaderStageFlags stages = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
  if (rayTracing) stages |= VK_SHADER_STAGE_RAYGEN_BIT_KHR;
  return std::array<VkDescriptorSetLayoutBinding, 8>{{
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stages, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, nullptr},
      {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {7, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
  }};
}

inline constexpr uint32_t kOpaqueReceiverIdBinding = 27;
inline constexpr uint32_t kSceneRefractionColorBinding = 28;
inline constexpr uint32_t kSceneRefractionDepthBinding = 29;
inline constexpr uint32_t kSceneRefractionAvailabilityBinding = 30;

[[nodiscard]] constexpr auto lightingBindings() {
  constexpr VkShaderStageFlags fragment = VK_SHADER_STAGE_FRAGMENT_BIT;
  constexpr VkShaderStageFlags shared = fragment | VK_SHADER_STAGE_COMPUTE_BIT;
  return std::array<VkDescriptorSetLayoutBinding, 31>{{
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, shared | VK_SHADER_STAGE_VERTEX_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, fragment, nullptr},
      {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {7, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, fragment, nullptr},
      {8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {9, VK_DESCRIPTOR_TYPE_SAMPLER, 1, fragment, nullptr},
      // IBL and ambient occlusion
      {10, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {13, VK_DESCRIPTOR_TYPE_SAMPLER, 1, shared, nullptr},
      {14, VK_DESCRIPTOR_TYPE_SAMPLER, 1, shared, nullptr},
      {15, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {16, VK_DESCRIPTOR_TYPE_SAMPLER, 1, shared, nullptr},
      {17, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr}, // specular/F0
      // Local light shadows
      {18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, fragment, nullptr},
      {19, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {20, VK_DESCRIPTOR_TYPE_SAMPLER, 1, fragment, nullptr},
      // Material layers, sheen, anisotropy and diffuse transmission
      {21, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {22, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {23, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {24, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, shared, nullptr},
      {25, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr}, // resolved contact depth
      {26, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr}, // resolved contact normal
      {kOpaqueReceiverIdBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {kSceneRefractionColorBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {kSceneRefractionDepthBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, fragment, nullptr},
      {kSceneRefractionAvailabilityBinding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, fragment, nullptr},
  }};
}

// Raster DDGI reads share the same resources and binding numbers as compute.
[[nodiscard]] constexpr VkDescriptorType ddgiDescriptorType(uint32_t binding) {
  switch (binding) {
  case 0: return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  case 1: case 2: case 9: return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
  case 3: case 10: return VK_DESCRIPTOR_TYPE_SAMPLER;
  case 7: case 8: return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  default: return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  }
}

[[nodiscard]] constexpr auto ddgiReadBindings() {
  constexpr std::array indices{0u, 1u, 2u, 3u, 4u, 11u};
  std::array<VkDescriptorSetLayoutBinding, indices.size()> result{};
  for (size_t i = 0; i < indices.size(); ++i)
    result[i] = {indices[i], ddgiDescriptorType(indices[i]), 1,
                 VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_VERTEX_BIT, nullptr};
  return result;
}

} // namespace container::renderer::raster
