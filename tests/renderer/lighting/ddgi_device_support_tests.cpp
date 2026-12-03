#include "Container/renderer/lighting/DdgiDeviceSupport.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace container::renderer {
namespace {

constexpr std::array<VkFormatFeatureFlagBits, 5> atlasRequirements{
    VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT,
    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT,
    VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
};
constexpr VkFormatFeatureFlags atlasFeatures =
    VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
    VK_FORMAT_FEATURE_TRANSFER_DST_BIT;

constexpr VkPhysicalDeviceLimits minimumLimits() {
  VkPhysicalDeviceLimits limits{};
  limits.maxBoundDescriptorSets = 5;
  limits.maxPerStageResources = 4143;
  limits.maxPerStageDescriptorStorageBuffers = 13;
  limits.maxDescriptorSetStorageBuffers = 13;
  limits.maxPerStageDescriptorSampledImages = 4122;
  limits.maxDescriptorSetSampledImages = 4123;
  limits.maxPerStageDescriptorUniformBuffers = 10;
  limits.maxDescriptorSetUniformBuffers = 10;
  // Eight samplers serve the other renderer layouts. One remains for materials.
  limits.maxPerStageDescriptorSamplers = 9;
  limits.maxDescriptorSetSamplers = 9;
  return limits;
}

TEST(DdgiDeviceSupportTests, SupportsTracingAtTheExactLimits) {
  const auto support = evaluateDdgiDeviceSupport(minimumLimits(), {}, true, true,
                                                 atlasFeatures, atlasFeatures);
  EXPECT_TRUE(support.readSupported);
  EXPECT_TRUE(support.failure.empty()) << support.failure;
}

TEST(DdgiDeviceSupportTests, ReportsActualAndRequiredVulkanDescriptorLimits) {
  struct Boundary {
    std::string_view name;
    uint32_t VkPhysicalDeviceLimits::* field;
    uint32_t required;
    bool readSupported;
  };
  constexpr std::array boundaries{
      Boundary{"maxBoundDescriptorSets", &VkPhysicalDeviceLimits::maxBoundDescriptorSets, 5, false},
      Boundary{"maxPerStageResources", &VkPhysicalDeviceLimits::maxPerStageResources, 4143, false},
      Boundary{"maxPerStageDescriptorSampledImages",
               &VkPhysicalDeviceLimits::maxPerStageDescriptorSampledImages, 4122, false},
      Boundary{"maxDescriptorSetSampledImages",
               &VkPhysicalDeviceLimits::maxDescriptorSetSampledImages, 4123, false},
      Boundary{"maxPerStageDescriptorUniformBuffers",
               &VkPhysicalDeviceLimits::maxPerStageDescriptorUniformBuffers, 10, false},
      Boundary{"maxDescriptorSetUniformBuffers",
               &VkPhysicalDeviceLimits::maxDescriptorSetUniformBuffers, 10, false},
      Boundary{"maxPerStageDescriptorSamplers",
               &VkPhysicalDeviceLimits::maxPerStageDescriptorSamplers, 9, false},
      Boundary{"maxDescriptorSetSamplers", &VkPhysicalDeviceLimits::maxDescriptorSetSamplers, 9, false},
      Boundary{"maxPerStageDescriptorStorageBuffers",
               &VkPhysicalDeviceLimits::maxPerStageDescriptorStorageBuffers, 10, false},
      Boundary{"maxDescriptorSetStorageBuffers",
               &VkPhysicalDeviceLimits::maxDescriptorSetStorageBuffers, 10, false},
      Boundary{"maxPerStageDescriptorStorageBuffers",
               &VkPhysicalDeviceLimits::maxPerStageDescriptorStorageBuffers, 13, true},
      Boundary{"maxDescriptorSetStorageBuffers",
               &VkPhysicalDeviceLimits::maxDescriptorSetStorageBuffers, 13, true},
  };
  for (const auto& boundary : boundaries) {
    SCOPED_TRACE(boundary.name);
    auto limits = minimumLimits();
    limits.*boundary.field = boundary.required;
    EXPECT_TRUE(evaluateDdgiDeviceSupport(limits, {}, true, true, atlasFeatures,
                                         atlasFeatures).readSupported);
    const uint32_t actual = boundary.required - 1;
    limits.*boundary.field = actual;
    const auto support = evaluateDdgiDeviceSupport(limits, {}, true, true,
                                                   atlasFeatures, atlasFeatures);
    SCOPED_TRACE(support.failure);
    EXPECT_EQ(support.readSupported, boundary.readSupported);
    EXPECT_NE(support.failure.find(boundary.name), std::string::npos);
    EXPECT_NE(support.failure.find(std::to_string(actual)), std::string::npos);
    EXPECT_NE(support.failure.find(std::to_string(boundary.required)), std::string::npos);
  }
}

TEST(DdgiDeviceSupportTests, RayQueryDiagnosticTakesPrecedence) {
  const auto limited = evaluateDdgiDeviceSupport({}, "disabled by configuration", false, false, 0, 0);
  EXPECT_FALSE(limited.readSupported);
  EXPECT_EQ(limited.failure, "ray queries (disabled by configuration)");

  const auto availableLookup = evaluateDdgiDeviceSupport(
      minimumLimits(), "missing VK_KHR_ray_query", false, false, 0, 0);
  EXPECT_TRUE(availableLookup.readSupported);
  EXPECT_EQ(availableLookup.failure, "ray queries (missing VK_KHR_ray_query)");
}

TEST(DdgiDeviceSupportTests, ReportsMissingTraceFeaturesWithLookupAvailable) {
  const auto missingScene = evaluateDdgiDeviceSupport(minimumLimits(), {}, false, true,
                                                      atlasFeatures, atlasFeatures);
  EXPECT_TRUE(missingScene.readSupported);
  EXPECT_FALSE(missingScene.failure.empty());

  const auto missingExtended = evaluateDdgiDeviceSupport(minimumLimits(), {}, true, false,
                                                         atlasFeatures, atlasFeatures);
  EXPECT_TRUE(missingExtended.readSupported);
  EXPECT_NE(missingExtended.failure.find("shaderStorageImageExtendedFormats"),
            std::string::npos) << missingExtended.failure;
  EXPECT_NE(missingScene.failure, missingExtended.failure);
}

TEST(DdgiDeviceSupportTests, IdentifiesEachAtlasMissingARequiredFormatFeature) {
  for (const auto feature : atlasRequirements) {
    SCOPED_TRACE(static_cast<uint32_t>(feature));
    const auto incomplete = atlasFeatures & ~static_cast<VkFormatFeatureFlags>(feature);
    const auto missingIrradiance = evaluateDdgiDeviceSupport(minimumLimits(), {}, true, true,
                                                           incomplete, atlasFeatures);
    EXPECT_TRUE(missingIrradiance.readSupported);
    EXPECT_NE(missingIrradiance.failure.find("VK_FORMAT_R16G16B16A16_SFLOAT"),
              std::string::npos) << missingIrradiance.failure;

    const auto missingVisibility = evaluateDdgiDeviceSupport(minimumLimits(), {}, true, true,
                                                           atlasFeatures, incomplete);
    EXPECT_TRUE(missingVisibility.readSupported);
    EXPECT_NE(missingVisibility.failure.find("VK_FORMAT_R32G32_SFLOAT"),
              std::string::npos) << missingVisibility.failure;
  }
}

} // namespace
} // namespace container::renderer
