#pragma once

#include "Container/utility/MaterialSamplerKey.h"
#include "Container/utility/SceneData.h"

#include <algorithm>
#include <array>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace container::renderer {

struct DdgiDeviceSupport {
  bool readSupported{};
  std::string failure;
};

struct RasterLightingResourceCounts {
  uint32_t sampledImages;
  uint32_t uniformBuffers;
  uint32_t storageResources;

  [[nodiscard]] constexpr uint32_t fragmentResources(uint32_t colorAttachmentCount) const {
    return sampledImages + uniformBuffers + storageResources + colorAttachmentCount;
  }
};

[[nodiscard]] constexpr RasterLightingResourceCounts rasterLightingResourceCounts(bool ddgiRead) {
  // The fragment layouts combine scene, light and frame lighting. Forward
  // uses seven storage buffers and one OIT storage image. Tiled lighting uses
  // eight storage buffers. Both reach the same total storage resource count.
  constexpr RasterLightingResourceCounts base{gpu::kMaterialTextureDescriptorCapacity + 3 + 21, 9, 8};
  if (ddgiRead)
    return {base.sampledImages + 2, base.uniformBuffers + 1, base.storageResources + 2};
  return base;
}

namespace ddgi_detail {

struct DescriptorRequirement {
  std::string_view name;
  uint32_t reported;
  uint32_t minimum;
};

[[nodiscard]] inline std::string descriptorFailure(
    std::string_view layout, std::span<const DescriptorRequirement> requirements) {
  const auto missing = std::ranges::find_if(requirements, [](const auto &limit) {
    return limit.reported < limit.minimum;
  });
  if (missing == requirements.end()) return {};
  return std::format("{} requires {} >= {} (device reports {})", layout,
                     missing->name, missing->minimum, missing->reported);
}

[[nodiscard]] inline std::string atlasFailure(std::string_view format,
                                              VkFormatFeatureFlags features) {
  constexpr std::array required{
      std::pair{VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, "storage images"},
      std::pair{VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, "sampled images"},
      std::pair{VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, "linear filtering"},
      std::pair{VK_FORMAT_FEATURE_TRANSFER_SRC_BIT, "transfer source"},
      std::pair{VK_FORMAT_FEATURE_TRANSFER_DST_BIT, "transfer destination"}};
  std::string missing;
  for (const auto &[bit, name] : required) {
    if (features & bit) continue;
    if (!missing.empty()) missing += ", ";
    missing += name;
  }
  if (missing.empty()) return {};
  return std::format("atlas format {} lacks {} with optimal tiling", format, missing);
}

} // namespace ddgi_detail

[[nodiscard]] inline DdgiDeviceSupport evaluateDdgiDeviceSupport(
    const VkPhysicalDeviceLimits &limits, std::string_view rayQueryFailure,
    bool raySceneSupported, bool extendedStorageImageFormats,
    VkFormatFeatureFlags irradianceFeatures, VkFormatFeatureFlags visibilityFeatures) {
  using ddgi_detail::DescriptorRequirement;

  constexpr auto readResources = rasterLightingResourceCounts(true);
  constexpr uint32_t sampledImages = readResources.sampledImages;
  constexpr uint32_t uniformBuffers = readResources.uniformBuffers;
  constexpr uint32_t storageBuffers = readResources.storageResources;
  constexpr uint32_t fragmentResources = readResources.fragmentResources(1);
  constexpr uint32_t minimumSamplers = material::kReservedMaterialPipelineSamplers + 1;
  const std::array readLimits{
      DescriptorRequirement{"maxBoundDescriptorSets", limits.maxBoundDescriptorSets, 5},
      DescriptorRequirement{"maxPerStageResources", limits.maxPerStageResources, fragmentResources},
      DescriptorRequirement{"maxPerStageDescriptorUniformBuffers", limits.maxPerStageDescriptorUniformBuffers, uniformBuffers},
      DescriptorRequirement{"maxDescriptorSetUniformBuffers", limits.maxDescriptorSetUniformBuffers, uniformBuffers},
      DescriptorRequirement{"maxPerStageDescriptorStorageBuffers", limits.maxPerStageDescriptorStorageBuffers, storageBuffers},
      DescriptorRequirement{"maxDescriptorSetStorageBuffers", limits.maxDescriptorSetStorageBuffers, storageBuffers},
      DescriptorRequirement{"maxPerStageDescriptorSamplers", limits.maxPerStageDescriptorSamplers, minimumSamplers},
      DescriptorRequirement{"maxDescriptorSetSamplers", limits.maxDescriptorSetSamplers, minimumSamplers},
      DescriptorRequirement{"maxPerStageDescriptorSampledImages", limits.maxPerStageDescriptorSampledImages, sampledImages},
      // The forward ray layout also includes one compute-stage depth image.
      DescriptorRequirement{"maxDescriptorSetSampledImages", limits.maxDescriptorSetSampledImages, sampledImages + 1}};
  auto readFailure = ddgi_detail::descriptorFailure("raster read layout", readLimits);
  const bool readSupported = readFailure.empty();
  if (!rayQueryFailure.empty())
    return {readSupported, std::format("ray queries ({})", rayQueryFailure)};
  if (!raySceneSupported)
    return {readSupported, "ray scene acceleration structures unavailable"};
  if (!readSupported)
    return {false, std::move(readFailure)};

  // Trace adds a total of 13 storage buffers across scene, light snapshot,
  // ray scene and compute sets. Its other counts fit within the read limits.
  const std::array traceLimits{
      DescriptorRequirement{"maxPerStageDescriptorStorageBuffers", limits.maxPerStageDescriptorStorageBuffers, 13},
      DescriptorRequirement{"maxDescriptorSetStorageBuffers", limits.maxDescriptorSetStorageBuffers, 13}};
  if (auto failure = ddgi_detail::descriptorFailure("trace layout", traceLimits); !failure.empty())
    return {true, std::move(failure)};
  if (!extendedStorageImageFormats)
    return {true, "shaderStorageImageExtendedFormats is not enabled"};
  if (auto failure = ddgi_detail::atlasFailure("VK_FORMAT_R16G16B16A16_SFLOAT", irradianceFeatures); !failure.empty())
    return {true, std::move(failure)};
  return {true, ddgi_detail::atlasFailure("VK_FORMAT_R32G32_SFLOAT", visibilityFeatures)};
}

} // namespace container::renderer
