#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/utility/VulkanDevice.h"
#include "Container/utility/VulkanInstance.h"

#include <initializer_list>
#include <memory>
#include <vector>

namespace container::gpu {
class PresentationWindow;
}

namespace container::renderer {

// Name strings are borrowed until initialize() returns. A window always
// requests scene display features, as can an offscreen scene capture.
struct VulkanContextOptions {
  bool enableValidationLayers{};
  bool enableRayQueries{};
  bool experimentalOpacityMicromaps{};
  bool sceneDisplay{};
  std::vector<const char*> validationLayers{"VK_LAYER_KHRONOS_validation"};
  std::vector<const char*> additionalLayers;
  std::vector<const char*> deviceExtensions;
  std::vector<const char*> optionalDeviceExtensions;
};

// Output produced by VulkanContextInitializer::initialize().
struct VulkanContextResult {
  std::shared_ptr<container::gpu::VulkanInstance> instanceWrapper;
  vk::raii::DebugUtilsMessengerEXT ownedDebugMessenger{nullptr};
  vk::raii::SurfaceKHR ownedSurface{nullptr};
  std::shared_ptr<container::gpu::VulkanDevice>   deviceWrapper;
  VkInstance                                        instance{VK_NULL_HANDLE};
  VkDebugUtilsMessengerEXT                          debugMessenger{VK_NULL_HANDLE};
  VkSurfaceKHR                                      surface{VK_NULL_HANDLE};
  bool wireframeRasterModeSupported{false};
  bool wireframeWideLinesSupported{false};
  bool wireframeSupported{false};
};

// Handles Vulkan instance + device creation, debug messenger, surface.
class VulkanContextInitializer {
 public:
  explicit VulkanContextInitializer(VulkanContextOptions config = {});

  // Creates the instance, debug messenger and logical device. A window
  // selects the surface-backed path. Pass an empty extension list and a null
  // window to initialize an offscreen device without presentation support.
  VulkanContextResult initialize(
      const std::vector<const char*>& requiredWindowExtensions,
      const container::gpu::PresentationWindow* window) const;

  // Utility: find the first supported format from candidates.
  [[nodiscard]] static VkFormat findSupportedFormat(
      VkPhysicalDevice physicalDevice,
      std::initializer_list<VkFormat> candidates,
      VkImageTiling tiling,
      VkFormatFeatureFlags features);

  [[nodiscard]] static VkFormat findDepthStencilFormat(
      VkPhysicalDevice physicalDevice);

 private:
  VulkanContextOptions config_;
};

}  // namespace container::renderer
