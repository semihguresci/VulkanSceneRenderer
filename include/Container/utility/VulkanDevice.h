#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/common/VulkanTypes.h"
#include "Container/utility/AsyncComputeQueue.h"
#include "Container/utility/RayQuerySupport.h"
#include "Container/utility/VulkanInstance.h"

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace container::gpu {

struct DeviceCreateInfo {
  std::vector<const char*> requiredExtensions{};
  std::vector<const char*> optionalExtensions{};
  std::vector<const char*> validationLayers{};
  bool enableValidationLayers{false};
  bool enableRayQueries{false}; // Optional: never disqualifies a raster device.
  bool enableRayTracingPipeline{false}; // Optional: independent of inline ray queries.
  bool enableOpacityMicromaps{false};
  bool enableReferenceOidn{false};
  bool enableFsrUpscaling{false};
  VkPhysicalDeviceFeatures enabledFeatures{};  // Required features.
  VkPhysicalDeviceFeatures optionalFeatures{}; // Enabled when supported.
  const void* next{nullptr};
  bool enableSwapchainMaintenance1{false};
  AsyncComputeQueuePreference asyncComputeQueuePreference{AsyncComputeQueuePreference::DedicatedFirst};
};

class VulkanDevice {
 public:
  VulkanDevice(const VulkanInstance& instance, VkSurfaceKHR surface,
               const DeviceCreateInfo& createInfo);
  ~VulkanDevice();

  VulkanDevice(const VulkanDevice&) = delete;
  VulkanDevice& operator=(const VulkanDevice&) = delete;
  VulkanDevice(VulkanDevice&& other) = delete;
  VulkanDevice& operator=(VulkanDevice&& other) = delete;

  [[nodiscard]] VkPhysicalDevice physicalDevice() const noexcept {
    return physicalDevice_;
  }
  [[nodiscard]] const std::string& physicalDeviceUuid() const noexcept {
    return physicalDeviceUuid_;
  }
  [[nodiscard]] VkDevice device() const noexcept { return device_; }
  [[nodiscard]] VkInstance instance() const noexcept { return instance_; }
  [[nodiscard]] const vk::raii::Device& raii() const noexcept { return ownedDevice_; }
  [[nodiscard]] VkQueue graphicsQueue() const noexcept { return graphicsQueue_; }
  [[nodiscard]] VkQueue asyncComputeQueue() const noexcept { return asyncComputeQueue_; }
  [[nodiscard]] std::optional<AsyncComputeQueueSelection> asyncComputeQueueSelection() const noexcept {
    return asyncComputeQueueSelection_;
  }
  [[nodiscard]] std::string_view asyncComputeQueueUnavailableReason() const noexcept;
  [[nodiscard]] std::span<const uint32_t> asyncComputeSharingFamilies() const noexcept {
    return asyncComputeSharingFamilies_[0] != asyncComputeSharingFamilies_[1]
        ? std::span<const uint32_t>(asyncComputeSharingFamilies_)
        : std::span<const uint32_t>{};
  }
  [[nodiscard]] VkQueue presentQueue() const noexcept { return presentQueue_; }
  [[nodiscard]] QueueFamilyIndices queueFamilyIndices() const noexcept {
    return queueFamilyIndices_;
  }
  [[nodiscard]] const VkPhysicalDeviceFeatures& enabledFeatures() const noexcept {
    return enabledFeatures_;
  }
  [[nodiscard]] const VkPhysicalDeviceVulkan12Features&
  enabledVulkan12Features() const noexcept {
    return enabledVulkan12Features_;
  }
  [[nodiscard]] const RayQuerySupport &rayQuerySupport() const noexcept {
    return rayQuerySupport_;
  }
  [[nodiscard]] bool rayQueriesEnabled() const noexcept {
    return rayQueriesEnabled_;
  }
  [[nodiscard]] std::string_view rayQueryUnavailableReason() const noexcept {
    return createInfo_.enableRayQueries ? rayQuerySupport_.unavailableReason()
                                       : "disabled by configuration";
  }
  // These capabilities describe what the logical device actually enabled.
  [[nodiscard]] bool accelerationStructureSupported() const noexcept { return accelerationStructureEnabled_; }
  [[nodiscard]] bool rayTracingPipelineSupported() const noexcept { return rayTracingPipelineEnabled_; }
  [[nodiscard]] const VkPhysicalDeviceRayTracingPipelinePropertiesKHR&
  rayTracingPipelineProperties() const noexcept { return rayTracingPipelineProperties_; }
  [[nodiscard]] bool opacityMicromapsEnabled() const noexcept { return opacityMicromapsEnabled_; }
  [[nodiscard]] bool memoryBudgetEnabled() const noexcept { return memoryBudgetEnabled_; }
  [[nodiscard]] bool referenceOidnEnabled() const noexcept { return referenceOidnEnabled_; }
  [[nodiscard]] bool referenceOidnCooperativeMatrix() const noexcept { return referenceOidnCooperativeMatrix_; }
  [[nodiscard]] bool fsrUpscalingEnabled() const noexcept { return fsrUpscalingEnabled_; }
  [[nodiscard]] bool dlssUpscalingEnabled() const noexcept { return dlssUpscalingStatus_.empty(); }
  [[nodiscard]] const std::string& dlssUpscalingStatus() const noexcept { return dlssUpscalingStatus_; }
  [[nodiscard]] bool dlssRayReconstructionEnabled() const noexcept { return dlssRayReconstructionStatus_.empty(); }
  [[nodiscard]] const std::string& dlssRayReconstructionStatus() const noexcept { return dlssRayReconstructionStatus_; }
  [[nodiscard]] bool swapchainMaintenance1Enabled() const noexcept { return swapchainMaintenance1Extension_ != nullptr; }
  [[nodiscard]] const char* swapchainMaintenance1Extension() const noexcept { return swapchainMaintenance1Extension_; }

 private:
  std::optional<QueueFamilyIndices> suitableDeviceQueues(
      VkPhysicalDevice device, std::string* rejection) const;
  std::string_view missingDeviceExtension(VkPhysicalDevice device) const;
  std::string_view missingRequestedFeature(VkPhysicalDevice device) const;

  void pickPhysicalDevice();
  void createLogicalDevice();

  VkInstance instance_{VK_NULL_HANDLE};
  const VulkanInstance& instanceOwner_;
  vk::raii::Device ownedDevice_{nullptr};
  VkSurfaceKHR surface_{VK_NULL_HANDLE};
  DeviceCreateInfo createInfo_{};

  VkPhysicalDevice physicalDevice_{VK_NULL_HANDLE};
  std::string physicalDeviceUuid_;
  VkDevice device_{VK_NULL_HANDLE};
  VkQueue graphicsQueue_{VK_NULL_HANDLE};
  VkQueue asyncComputeQueue_{VK_NULL_HANDLE};
  VkQueue presentQueue_{VK_NULL_HANDLE};
  QueueFamilyIndices queueFamilyIndices_{};
  std::optional<AsyncComputeQueueSelection> asyncComputeQueueSelection_;
  std::array<uint32_t, 2> asyncComputeSharingFamilies_{};
  VkPhysicalDeviceFeatures enabledFeatures_{};
  VkPhysicalDeviceVulkan12Features enabledVulkan12Features_{};
  RayQuerySupport rayQuerySupport_{};
  VkPhysicalDeviceRayTracingPipelinePropertiesKHR rayTracingPipelineProperties_{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
  bool rayQueriesEnabled_{false};
  bool accelerationStructureEnabled_{false};
  bool rayTracingPipelineEnabled_{false};
  bool opacityMicromapsEnabled_{false};
  bool memoryBudgetEnabled_{false};
  bool referenceOidnEnabled_{false};
  bool referenceOidnCooperativeMatrix_{false};
  bool fsrUpscalingEnabled_{false};
  std::string dlssUpscalingStatus_;
  std::string dlssRayReconstructionStatus_;
  const char* swapchainMaintenance1Extension_{nullptr};
};

}  // namespace container::gpu
