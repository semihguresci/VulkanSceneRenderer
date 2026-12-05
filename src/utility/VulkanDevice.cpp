#include <Container/utility/VulkanDevice.h>
#include "Container/renderer/pathtracing/ReferenceDlssReconstructor.h"
#include "Container/renderer/temporal/DlssUpscaler.h"
#include "Container/utility/Platform.h"
#include "Container/utility/QueueFamilySelection.h"
#include "Container/utility/SwapChainManager.h"  // FindQueueFamilies, QuerySwapChainSupport
#include "Container/utility/VulkanDeviceUuid.h"

#include <array>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace container::gpu {
void registerRaiiDevice(const vk::raii::Device&);
void unregisterRaiiDevice(VkDevice);

namespace {

std::string queryPhysicalDeviceUuid(VkPhysicalDevice device) {
  VkPhysicalDeviceIDProperties identity{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
  VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &identity};
  vkGetPhysicalDeviceProperties2(device, &properties);
  return formatPhysicalDeviceUuid(identity.deviceUUID);
}

std::vector<VkExtensionProperties> enumerateDeviceExtensions(
    VkPhysicalDevice device) {
  uint32_t extensionCount = 0;
  VkResult res = vkEnumerateDeviceExtensionProperties(device, nullptr,
                                                      &extensionCount, nullptr);
  if (res != VK_SUCCESS) {
    return {};
  }

  std::vector<VkExtensionProperties> availableExtensions(extensionCount);
  res = vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount,
                                             availableExtensions.data());
  if (res != VK_SUCCESS) {
    return {};
  }
  return availableExtensions;
}

bool hasExtension(std::span<const VkExtensionProperties> extensions,
                  const char* name) {
  return std::ranges::any_of(extensions, [name](const auto& extension) {
    return std::strcmp(extension.extensionName, name) == 0;
  });
}

bool hasExtensionName(const std::vector<const char*>& extensions,
                      const char* name) {
  return std::ranges::any_of(extensions, [name](const char* extension) {
    return extension != nullptr && std::strcmp(extension, name) == 0;
  });
}

const char* supportedSwapchainMaintenance1Extension(
    const VulkanInstance& instance,
    std::span<const VkExtensionProperties> extensions) {
#ifdef VK_KHR_swapchain_maintenance1
  if (instance.khrSurfaceMaintenance1Enabled() &&
      hasExtension(extensions, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
    return VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
#endif
  if (instance.extSurfaceMaintenance1Enabled() &&
      hasExtension(extensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
    return VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
  return nullptr;
}

bool supportsPerformanceQueryFeature(VkPhysicalDevice device) {
  VkPhysicalDevicePerformanceQueryFeaturesKHR performanceFeatures{};
  performanceFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR;

  VkPhysicalDeviceFeatures2 features2{};
  features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features2.pNext = &performanceFeatures;
  vkGetPhysicalDeviceFeatures2(device, &features2);

  return performanceFeatures.performanceCounterQueryPools == VK_TRUE;
}

// vk_oidn 0.2.0's image-view backend is optional. Clone the application's
// core feature chain only if the selected device can supply its full contract.
struct ReferenceOidnFeatures {
  VkPhysicalDeviceVulkan14Features v14{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
  VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceCooperativeMatrixFeaturesKHR cooperative{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};

  bool enable(VkPhysicalDevice device, std::span<const VkExtensionProperties> extensions,
              const void* requested, VkPhysicalDeviceFeatures& base) {
    const auto* head = static_cast<const VkBaseInStructure*>(requested);
    if (!head || head->sType != v14.sType || !head->pNext || head->pNext->sType != v13.sType ||
        !head->pNext->pNext || head->pNext->pNext->sType != v12.sType ||
        !head->pNext->pNext->pNext || head->pNext->pNext->pNext->sType != v11.sType ||
        !hasExtension(extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) return false;

    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &v14;
    v14.pNext = &v13;
    v13.pNext = &v12;
    v12.pNext = &v11;
    if (hasExtension(extensions, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME))
      v11.pNext = &cooperative;
    vkGetPhysicalDeviceFeatures2(device, &supported);
    if (!supported.features.shaderInt64 || !supported.features.shaderInt16 ||
        !supported.features.shaderStorageImageReadWithoutFormat ||
        !supported.features.shaderStorageImageWriteWithoutFormat || !v11.storageBuffer16BitAccess ||
        !v12.bufferDeviceAddress || !v12.shaderFloat16 || !v12.vulkanMemoryModel ||
        !v12.vulkanMemoryModelDeviceScope || !v13.maintenance4 ||
        !v13.subgroupSizeControl || !v13.computeFullSubgroups || !v14.pushDescriptor) return false;

    v14 = *reinterpret_cast<const VkPhysicalDeviceVulkan14Features*>(head);
    v13 = *reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(head->pNext);
    v12 = *reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(head->pNext->pNext);
    v11 = *reinterpret_cast<const VkPhysicalDeviceVulkan11Features*>(head->pNext->pNext->pNext);
    v14.pNext = &v13;
    v13.pNext = &v12;
    v12.pNext = &v11;
    if (cooperative.cooperativeMatrix) {
      cooperative.cooperativeMatrixRobustBufferAccess = VK_FALSE;
      cooperative.pNext = v11.pNext;
      v11.pNext = &cooperative;
    }
    base.shaderInt64 = base.shaderInt16 = VK_TRUE;
    base.shaderStorageImageReadWithoutFormat = base.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    v11.storageBuffer16BitAccess = VK_TRUE;
    v12.shaderFloat16 = v12.vulkanMemoryModel = v12.vulkanMemoryModelDeviceScope = VK_TRUE;
    v13.subgroupSizeControl = v13.computeFullSubgroups = VK_TRUE;
    v14.pushDescriptor = VK_TRUE;
    return true;
  }
};

struct FsrFeatures {
  VkPhysicalDeviceVulkan14Features v14{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
  VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceVulkan11Features v11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR derivatives{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};

  bool enable(VkPhysicalDevice device, std::span<const VkExtensionProperties> extensions,
              const void* requested, VkPhysicalDeviceFeatures& base) {
    const auto* head = static_cast<const VkBaseInStructure*>(requested);
    if (!head || head->sType != v14.sType || !head->pNext || head->pNext->sType != v13.sType ||
        !head->pNext->pNext || head->pNext->pNext->sType != v12.sType ||
        !head->pNext->pNext->pNext || head->pNext->pNext->pNext->sType != v11.sType ||
        !hasExtension(extensions, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) return false;

    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &v13;
    v13.pNext = &v12;
    v12.pNext = &v11;
    v11.pNext = &derivatives;
    vkGetPhysicalDeviceFeatures2(device, &supported);
    if (!supported.features.shaderStorageImageExtendedFormats ||
        !supported.features.shaderStorageImageReadWithoutFormat ||
        !supported.features.shaderStorageImageWriteWithoutFormat ||
        !v13.subgroupSizeControl || !v13.computeFullSubgroups || !derivatives.computeDerivativeGroupLinear ||
        (v12.shaderFloat16 && !v11.storageBuffer16BitAccess)) return false;

    // The pinned library chooses its precision from physical-device features.
    // Enable the same support on the logical device before the library runs.
    const VkBool32 float16 = v12.shaderFloat16;
    const VkBool32 storage16 = v11.storageBuffer16BitAccess;
    v14 = *reinterpret_cast<const VkPhysicalDeviceVulkan14Features*>(head);
    v13 = *reinterpret_cast<const VkPhysicalDeviceVulkan13Features*>(head->pNext);
    v12 = *reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(head->pNext->pNext);
    v11 = *reinterpret_cast<const VkPhysicalDeviceVulkan11Features*>(head->pNext->pNext->pNext);
    v14.pNext = &v13;
    v13.pNext = &v12;
    v12.pNext = &v11;
    // The SDK 2.4 portable shaders declare SPV_KHR_compute_shader_derivatives
    // and ComputeDerivativeGroupLinearKHR. Preserve any OIDN feature tail and
    // enable only the derivative grouping used by those shaders.
    derivatives = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
        v11.pNext, VK_FALSE, VK_TRUE};
    v11.pNext = &derivatives;
    v13.subgroupSizeControl = v13.computeFullSubgroups = VK_TRUE;
    v12.shaderFloat16 = float16;
    v11.storageBuffer16BitAccess = storage16;
    base.shaderStorageImageExtendedFormats = VK_TRUE;
    base.shaderStorageImageReadWithoutFormat = VK_TRUE;
    base.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    base.shaderInt16 = supported.features.shaderInt16;
    return true;
  }
};

const VkPhysicalDeviceVulkan12Features* requestedVulkan12Features(
    const void* next) {
  const auto* feature = static_cast<const VkBaseInStructure*>(next);
  while (feature != nullptr) {
    if (feature->sType ==
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
      return reinterpret_cast<const VkPhysicalDeviceVulkan12Features*>(feature);
    }
    feature = feature->pNext;
  }
  return nullptr;
}

bool requestedFeatureSupported(VkBool32 requested, VkBool32 supported) {
  return requested != VK_TRUE || supported == VK_TRUE;
}

std::string_view missingVulkan12Feature(
    VkPhysicalDevice device,
    const VkPhysicalDeviceVulkan12Features* requestedFeatures) {
  if (requestedFeatures == nullptr) {
    return {};
  }

  VkPhysicalDeviceVulkan12Features supportedFeatures{};
  supportedFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  VkPhysicalDeviceFeatures2 features2{};
  features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features2.pNext = &supportedFeatures;
  vkGetPhysicalDeviceFeatures2(device, &features2);

  using Features = VkPhysicalDeviceVulkan12Features;
  constexpr std::array checked{
      std::pair{&Features::descriptorIndexing, "descriptorIndexing"},
      std::pair{&Features::runtimeDescriptorArray, "runtimeDescriptorArray"},
      std::pair{&Features::descriptorBindingPartiallyBound, "descriptorBindingPartiallyBound"},
      std::pair{&Features::descriptorBindingVariableDescriptorCount, "descriptorBindingVariableDescriptorCount"},
      std::pair{&Features::shaderSampledImageArrayNonUniformIndexing, "shaderSampledImageArrayNonUniformIndexing"},
      std::pair{&Features::shaderStorageBufferArrayNonUniformIndexing, "shaderStorageBufferArrayNonUniformIndexing"},
      std::pair{&Features::bufferDeviceAddress, "bufferDeviceAddress"},
      std::pair{&Features::drawIndirectCount, "drawIndirectCount"},
      std::pair{&Features::hostQueryReset, "hostQueryReset"},
      std::pair{&Features::timelineSemaphore, "timelineSemaphore"},
  };
  for (const auto& [member, name] : checked) {
    if (!requestedFeatureSupported(requestedFeatures->*member, supportedFeatures.*member)) return name;
  }
  return {};
}

std::string_view offscreenAttachmentIssue(VkPhysicalDevice device) {
  const auto supports = [device](VkFormat format, VkFormatFeatureFlags required) {
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(device, format, &properties);
    return (properties.optimalTilingFeatures & required) == required;
  };
  constexpr VkFormatFeatureFlags transfers =
      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
  constexpr VkFormatFeatureFlags depth = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | transfers;
  if (!supports(VK_FORMAT_D32_SFLOAT_S8_UINT, depth) && !supports(VK_FORMAT_D24_UNORM_S8_UINT, depth)) {
    return "D32_SFLOAT_S8_UINT or D24_UNORM_S8_UINT with sampled depth/stencil attachment and transfer support required";
  }
  constexpr VkFormatFeatureFlags gBuffer = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
  if (!supports(VK_FORMAT_R8G8B8A8_UNORM, gBuffer))
    return "R8G8B8A8_UNORM albedo attachment with sampled image and transfer destination support required";
  if (!supports(VK_FORMAT_R32G32B32A32_SFLOAT, gBuffer))
    return "R32G32B32A32_SFLOAT material attachment with sampled image and transfer destination support required";
  constexpr VkFormatFeatureFlags readbackColor = gBuffer |
      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
  if (!supports(VK_FORMAT_R16G16B16A16_SFLOAT, readbackColor))
    return "R16G16B16A16_SFLOAT scene color attachment with sampled, storage and transfer support required";
  if (!supports(VK_FORMAT_R32_UINT, readbackColor))
    return "R32_UINT identity attachment with sampled, storage and transfer support required";
  return {};
}

}  // namespace

VulkanDevice::VulkanDevice(const VulkanInstance& instance, VkSurfaceKHR surface,
                           const DeviceCreateInfo& createInfo)
    : instance_(instance.instance()), instanceOwner_(instance), surface_(surface), createInfo_(createInfo) {
  pickPhysicalDevice();
  createLogicalDevice();
  registerRaiiDevice(ownedDevice_);
}

VulkanDevice::~VulkanDevice() {
  if (device_ != VK_NULL_HANDLE) {
    // A lost device still needs its host-side RAII objects released.
    try { ownedDevice_.waitIdle(); } catch (const vk::SystemError&) {}
    unregisterRaiiDevice(device_);
    ownedDevice_.clear();
    device_ = VK_NULL_HANDLE;
  }
}

std::string_view VulkanDevice::asyncComputeQueueUnavailableReason() const noexcept {
  if (asyncComputeQueue_) return {};
  if (createInfo_.asyncComputeQueuePreference == AsyncComputeQueuePreference::Disabled)
    return "The serialized queue preference disables asynchronous compute.";
  if (!rayQueriesEnabled_)
    return "Ray queries are disabled on the logical device.";
  if (enabledVulkan12Features_.timelineSemaphore == VK_FALSE)
    return "Timeline semaphores are disabled on the logical device.";
  if (createInfo_.asyncComputeQueuePreference == AsyncComputeQueuePreference::SameFamilyOnly)
    return "The graphics queue family has no second compute-capable queue.";
  return "The device has no compatible independent compute queue.";
}

void VulkanDevice::pickPhysicalDevice() {
  uint32_t deviceCount = 0;
  VkResult res = vkEnumeratePhysicalDevices(instance_, &deviceCount, nullptr);
  if (res != VK_SUCCESS || deviceCount == 0) {
    if (surface_ == VK_NULL_HANDLE) {
      throw std::runtime_error(
          "No Vulkan device available for offscreen capture. Check the installed Vulkan 1.4 driver and ICD configuration.");
    }
    throw std::runtime_error("failed to find GPUs with Vulkan support!");
  }

  std::vector<VkPhysicalDevice> devices(deviceCount);
  res = vkEnumeratePhysicalDevices(instance_, &deviceCount, devices.data());
  if (res != VK_SUCCESS) {
    throw std::runtime_error("vkEnumeratePhysicalDevices failed!");
  }
  devices.resize(deviceCount);

  const char* requested = std::getenv("CONTAINER_VULKAN_DEVICE_UUID");
  std::string requestedUuid = requested ? requested : "";
  if (!requestedUuid.empty()) {
    std::ranges::transform(requestedUuid, requestedUuid.begin(), [](unsigned char c) {
      return static_cast<char>(std::tolower(c));
    });
    std::erase_if(devices, [&requestedUuid](VkPhysicalDevice device) {
      return queryPhysicalDeviceUuid(device) != requestedUuid;
    });
    if (devices.size() != 1) {
      throw std::runtime_error("Requested Vulkan device UUID " + requestedUuid +
                               " matched " + std::to_string(devices.size()) + " adapters");
    }
  }

  std::string offscreenRejections;
  for (VkPhysicalDevice dev : devices) {
    std::string rejection;
    if (const auto queues = suitableDeviceQueues(dev, surface_ == VK_NULL_HANDLE ? &rejection : nullptr)) {
      physicalDevice_ = dev;
      queueFamilyIndices_ = *queues;
      break;
    }
    if (surface_ == VK_NULL_HANDLE) {
      VkPhysicalDeviceProperties properties{};
      vkGetPhysicalDeviceProperties(dev, &properties);
      offscreenRejections += "\n  " + std::string(properties.deviceName) + ": " + rejection;
    }
  }

  if (physicalDevice_ == VK_NULL_HANDLE) {
    const std::string device = requestedUuid.empty() ? "" : "Requested Vulkan device " + requestedUuid + ": ";
    if (surface_ == VK_NULL_HANDLE) {
      throw std::runtime_error(device + "No compatible Vulkan device for offscreen capture." + offscreenRejections);
    }
    throw std::runtime_error(
        device + "Vulkan 1.4 GPU with dynamic rendering, synchronization2, descriptor indexing, and indirect counts required"
        " (graphics and compute must share a queue family, with presentation support on the device)");
  }

  physicalDeviceUuid_ = queryPhysicalDeviceUuid(physicalDevice_);
  if (!physicalDeviceUuid_.empty()) {
    std::fprintf(stderr, "Vulkan device UUID selected: %s\n", physicalDeviceUuid_.c_str());
  }
}

void VulkanDevice::createLogicalDevice() {
  VkPhysicalDeviceFeatures supportedFeatures{};
  vkGetPhysicalDeviceFeatures(physicalDevice_, &supportedFeatures);

  enabledFeatures_ = createInfo_.enabledFeatures;

  constexpr size_t featureCount =
      sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);
  static_assert(sizeof(VkPhysicalDeviceFeatures) == featureCount * sizeof(VkBool32),
                "VkPhysicalDeviceFeatures has unexpected padding; update merge logic");

  std::array<VkBool32, featureCount> enabledArr{};
  std::array<VkBool32, featureCount> optionalArr{};
  std::array<VkBool32, featureCount> supportedArr{};

  std::memcpy(enabledArr.data(),  &enabledFeatures_,            sizeof(VkPhysicalDeviceFeatures));
  std::memcpy(optionalArr.data(), &createInfo_.optionalFeatures, sizeof(VkPhysicalDeviceFeatures));
  std::memcpy(supportedArr.data(), &supportedFeatures,           sizeof(VkPhysicalDeviceFeatures));

  for (size_t i = 0; i < featureCount; ++i) {
    if (optionalArr[i] && supportedArr[i]) {
      enabledArr[i] = VK_TRUE;
    }
  }

  std::memcpy(&enabledFeatures_, enabledArr.data(), sizeof(VkPhysicalDeviceFeatures));
  enabledVulkan12Features_.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  if (const auto* requestedFeatures = requestedVulkan12Features(createInfo_.next)) {
    enabledVulkan12Features_ = *requestedFeatures;
    enabledVulkan12Features_.pNext = nullptr;
  }

  const std::vector<VkExtensionProperties> availableExtensions =
      enumerateDeviceExtensions(physicalDevice_);
  const char* maintenanceExtension =
      createInfo_.enableSwapchainMaintenance1 && surface_ != VK_NULL_HANDLE &&
              hasExtensionName(createInfo_.requiredExtensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME)
          ? supportedSwapchainMaintenance1Extension(instanceOwner_, availableExtensions)
          : nullptr;
  VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenanceFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
  if (maintenanceExtension) {
    // The KHR and EXT feature structs have the same structure type.
    VkPhysicalDeviceFeatures2 supported{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &maintenanceFeatures};
    vkGetPhysicalDeviceFeatures2(physicalDevice_, &supported);
    if (maintenanceFeatures.swapchainMaintenance1 != VK_TRUE)
      maintenanceExtension = nullptr;
  }
  rayQuerySupport_.accelerationStructureExtension = hasExtension(
      availableExtensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
  rayQuerySupport_.rayQueryExtension =
      hasExtension(availableExtensions, VK_KHR_RAY_QUERY_EXTENSION_NAME);
  rayQuerySupport_.deferredHostOperationsExtension = hasExtension(
      availableExtensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
  rayQuerySupport_.bufferDeviceAddressEnabled =
      enabledVulkan12Features_.bufferDeviceAddress == VK_TRUE;
  VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
  VkPhysicalDeviceOpacityMicromapFeaturesEXT opacityMicromapFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
  const bool requestRayTracingPipeline = createInfo_.enableRayTracingPipeline &&
      hasExtension(availableExtensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
  // Only query extension structs advertised by the selected device.
  VkPhysicalDeviceFeatures2 rayFeatures{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  if (rayQuerySupport_.accelerationStructureExtension) {
    accelerationFeatures.pNext = rayFeatures.pNext;
    rayFeatures.pNext = &accelerationFeatures;
  }
  if (rayQuerySupport_.rayQueryExtension) {
    rayQueryFeatures.pNext = rayFeatures.pNext;
    rayFeatures.pNext = &rayQueryFeatures;
  }
  if (requestRayTracingPipeline) {
    rayTracingPipelineFeatures.pNext = rayFeatures.pNext;
    rayFeatures.pNext = &rayTracingPipelineFeatures;
  }
  if (createInfo_.enableOpacityMicromaps &&
      hasExtension(availableExtensions, VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME)) {
    opacityMicromapFeatures.pNext = rayFeatures.pNext;
    rayFeatures.pNext = &opacityMicromapFeatures;
  }
  vkGetPhysicalDeviceFeatures2(physicalDevice_, &rayFeatures);
  rayQuerySupport_.accelerationStructureFeature =
      accelerationFeatures.accelerationStructure == VK_TRUE;
  rayQuerySupport_.rayQueryFeature = rayQueryFeatures.rayQuery == VK_TRUE;
  rayQueriesEnabled_ =
      createInfo_.enableRayQueries && rayQuerySupport_.supported();
  rayTracingPipelineEnabled_ = requestRayTracingPipeline &&
      rayTracingPipelineFeatures.rayTracingPipeline == VK_TRUE &&
      rayQuerySupport_.accelerationStructureExtension &&
      rayQuerySupport_.accelerationStructureFeature &&
      rayQuerySupport_.deferredHostOperationsExtension &&
      rayQuerySupport_.bufferDeviceAddressEnabled;
  accelerationStructureEnabled_ = rayQueriesEnabled_ || rayTracingPipelineEnabled_;
  if (rayTracingPipelineEnabled_) {
    VkPhysicalDeviceProperties2 properties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &rayTracingPipelineProperties_};
    vkGetPhysicalDeviceProperties2(physicalDevice_, &properties);
  }
  opacityMicromapsEnabled_ = rayQueriesEnabled_ && opacityMicromapFeatures.micromap == VK_TRUE;
  std::vector<const char*> enabledExtensions;
  enabledExtensions.reserve(createInfo_.requiredExtensions.size() +
                            createInfo_.optionalExtensions.size());
  const auto addEnabledExtension = [&enabledExtensions](const char* name) {
    if (name == nullptr || hasExtensionName(enabledExtensions, name)) {
      return;
    }
    enabledExtensions.push_back(name);
  };

  for (const char* requiredExtension : createInfo_.requiredExtensions) {
    addEnabledExtension(requiredExtension);
  }
  addEnabledExtension(maintenanceExtension);
  if (accelerationStructureEnabled_) {
    addEnabledExtension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    addEnabledExtension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
  }
  if (rayQueriesEnabled_)
    addEnabledExtension(VK_KHR_RAY_QUERY_EXTENSION_NAME);
  if (rayTracingPipelineEnabled_)
    addEnabledExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
  if (opacityMicromapsEnabled_)
    addEnabledExtension(VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME);
  memoryBudgetEnabled_ = hasExtension(availableExtensions, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
  if (memoryBudgetEnabled_)
    addEnabledExtension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);

  bool enablePerformanceQuery = false;
  for (const char* optionalExtension : createInfo_.optionalExtensions) {
    if (optionalExtension == nullptr) {
      continue;
    }
    if (!hasExtension(availableExtensions, optionalExtension)) {
      continue;
    }
    if (std::strcmp(optionalExtension,
                    VK_KHR_PERFORMANCE_QUERY_EXTENSION_NAME) == 0) {
      if (!supportsPerformanceQueryFeature(physicalDevice_)) {
        continue;
      }
      enablePerformanceQuery = true;
    }
    addEnabledExtension(optionalExtension);
  }

  dlssUpscalingStatus_ = instanceOwner_.dlssUpscalingStatus();
  dlssRayReconstructionStatus_ = instanceOwner_.dlssRayReconstructionStatus();
  struct DlssFeatureExtensions {
    std::string& status;
    decltype(&renderer::DlssUpscaler::queryDeviceExtensions) query;
    renderer::DlssExtensionRequirements extensions;

    bool needsPushDescriptors() const {
      return status.empty() && std::ranges::find(extensions.names, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) !=
          extensions.names.end();
    }
  };
  std::array dlssFeaturesByMode{
      DlssFeatureExtensions{dlssUpscalingStatus_, renderer::DlssUpscaler::queryDeviceExtensions, {}},
      DlssFeatureExtensions{dlssRayReconstructionStatus_, renderer::ReferenceDlssReconstructor::queryDeviceExtensions, {}}};
  for (auto& feature : dlssFeaturesByMode) {
    if (!feature.status.empty()) continue;
    feature.extensions = feature.query(instance_, physicalDevice_, util::executableDirectory());
    feature.status = std::move(feature.extensions.status);
    if (!feature.status.empty()) continue;
    const auto missing = std::ranges::find_if(feature.extensions.names, [&](const std::string& extension) {
      return !hasExtension(availableExtensions, extension.c_str());
    });
    if (missing != feature.extensions.names.end())
      feature.status = "DLSS requires Vulkan device extension " + *missing;
  }

  ReferenceOidnFeatures oidn;
  const void* coreFeatureChain = createInfo_.next;
  if (createInfo_.enableReferenceOidn && rayQueriesEnabled_ &&
      oidn.enable(physicalDevice_, availableExtensions, coreFeatureChain, enabledFeatures_)) {
    referenceOidnEnabled_ = true;
    referenceOidnCooperativeMatrix_ = oidn.cooperative.cooperativeMatrix == VK_TRUE;
    addEnabledExtension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (referenceOidnCooperativeMatrix_)
      addEnabledExtension(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    coreFeatureChain = &oidn.v14;
    enabledVulkan12Features_ = oidn.v12;
    enabledVulkan12Features_.pNext = nullptr;
  }

  FsrFeatures fsr;
  if (createInfo_.enableFsrUpscaling &&
      fsr.enable(physicalDevice_, availableExtensions, coreFeatureChain, enabledFeatures_)) {
    fsrUpscalingEnabled_ = true;
    addEnabledExtension(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
    coreFeatureChain = &fsr.v14;
    enabledVulkan12Features_ = fsr.v12;
    enabledVulkan12Features_.pNext = nullptr;
  }

  VkPhysicalDeviceVulkan14Features dlssFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
  if (std::ranges::any_of(dlssFeaturesByMode, &DlssFeatureExtensions::needsPushDescriptors)) {
    // Vulkan 1.4 requires pushDescriptor alongside the extension whenever the
    // core feature struct is present (VUID-VkDeviceCreateInfo-ppEnabledExtensionNames-10858).
    const auto* head = static_cast<const VkBaseInStructure*>(coreFeatureChain);
    std::string pushDescriptorStatus;
    if (head && head->sType == dlssFeatures.sType) {
      VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &dlssFeatures};
      vkGetPhysicalDeviceFeatures2(physicalDevice_, &supported);
      if (dlssFeatures.pushDescriptor) {
        dlssFeatures = *reinterpret_cast<const VkPhysicalDeviceVulkan14Features*>(head);
        dlssFeatures.pushDescriptor = VK_TRUE;
        coreFeatureChain = &dlssFeatures;
      } else {
        pushDescriptorStatus = "DLSS requires the Vulkan pushDescriptor feature";
      }
    } else if (head) {
      pushDescriptorStatus = "DLSS requires a Vulkan 1.4 feature chain for push descriptors";
    }
    if (!pushDescriptorStatus.empty())
      for (auto& feature : dlssFeaturesByMode)
        if (feature.needsPushDescriptors()) feature.status = pushDescriptorStatus;
  }
  for (const auto& feature : dlssFeaturesByMode)
    if (feature.status.empty())
      for (const auto& extension : feature.extensions.names) addEnabledExtension(extension.c_str());

  VkPhysicalDevicePerformanceQueryFeaturesKHR performanceQueryFeatures{};
  performanceQueryFeatures.sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PERFORMANCE_QUERY_FEATURES_KHR;
  performanceQueryFeatures.performanceCounterQueryPools =
      enablePerformanceQuery ? VK_TRUE : VK_FALSE;
  performanceQueryFeatures.pNext = const_cast<void*>(coreFeatureChain);

  // Enable only the base features used by the shared backend. Do not copy the
  // queried structs: that would opt into capture/replay or host-build features.
  VkPhysicalDeviceAccelerationStructureFeaturesKHR enabledAcceleration{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
  VkPhysicalDeviceRayQueryFeaturesKHR enabledRayQuery{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR enabledRayTracingPipeline{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
  VkPhysicalDeviceOpacityMicromapFeaturesEXT enabledOpacityMicromap{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_OPACITY_MICROMAP_FEATURES_EXT};
  const void *featureChain =
      enablePerformanceQuery ? &performanceQueryFeatures : coreFeatureChain;
  if (accelerationStructureEnabled_) {
    enabledAcceleration.accelerationStructure = VK_TRUE;
    enabledAcceleration.pNext = const_cast<void *>(featureChain);
    featureChain = &enabledAcceleration;
  }
  if (rayQueriesEnabled_) {
    enabledRayQuery.rayQuery = VK_TRUE;
    enabledRayQuery.pNext = const_cast<void *>(featureChain);
    featureChain = &enabledRayQuery;
  }
  if (rayTracingPipelineEnabled_) {
    enabledRayTracingPipeline.rayTracingPipeline = VK_TRUE;
    enabledRayTracingPipeline.pNext = const_cast<void *>(featureChain);
    featureChain = &enabledRayTracingPipeline;
  }
  if (opacityMicromapsEnabled_) {
    enabledOpacityMicromap.micromap = VK_TRUE;
    enabledOpacityMicromap.pNext = const_cast<void*>(featureChain);
    featureChain = &enabledOpacityMicromap;
  }
  if (maintenanceExtension) {
    maintenanceFeatures.pNext = const_cast<void*>(featureChain);
    featureChain = &maintenanceFeatures;
  }

  const uint32_t graphicsFamily = *queueFamilyIndices_.graphicsFamily;
  const auto presentFamily = queueFamilyIndices_.presentFamily;
  std::set<uint32_t> uniqueQueueFamilies{graphicsFamily};
  if (presentFamily) uniqueQueueFamilies.insert(*presentFamily);
  if (rayQueriesEnabled_ && enabledVulkan12Features_.timelineSemaphore == VK_TRUE) {
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physicalDevice_, &familyCount, families.data());
    asyncComputeQueueSelection_ = selectAsyncComputeQueue(
        std::span(families).first(familyCount), queueFamilyIndices_, createInfo_.asyncComputeQueuePreference);
    if (asyncComputeQueueSelection_) {
      uniqueQueueFamilies.insert(asyncComputeQueueSelection_->familyIndex);
      asyncComputeSharingFamilies_ = {graphicsFamily, asyncComputeQueueSelection_->familyIndex};
    }
  }
  const std::array queuePriorities{1.0f, 0.5f};
  std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
  queueCreateInfos.reserve(uniqueQueueFamilies.size());
  for (uint32_t family : uniqueQueueFamilies) {
    const bool hasAsync = asyncComputeQueueSelection_ && asyncComputeQueueSelection_->familyIndex == family;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = family;
    queue.queueCount = hasAsync ? 1u + asyncComputeQueueSelection_->queueIndex : 1u;
    queue.pQueuePriorities = queuePriorities.data();
    queueCreateInfos.push_back(queue);
  }

  VkDeviceCreateInfo deviceCreateInfo{};
  deviceCreateInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  deviceCreateInfo.queueCreateInfoCount =
      static_cast<uint32_t>(queueCreateInfos.size());
  deviceCreateInfo.pQueueCreateInfos = queueCreateInfos.data();
  deviceCreateInfo.pEnabledFeatures = &enabledFeatures_;
  deviceCreateInfo.pNext = featureChain;
  deviceCreateInfo.enabledExtensionCount =
      static_cast<uint32_t>(enabledExtensions.size());
  deviceCreateInfo.ppEnabledExtensionNames = enabledExtensions.data();

  // Device layers were superseded by instance layers. Validation is enabled
  // on VulkanInstance; current Vulkan requires the device layer count to be 0.
  deviceCreateInfo.enabledLayerCount = 0;
  deviceCreateInfo.ppEnabledLayerNames = nullptr;

  const vk::raii::PhysicalDevice physical(instanceOwner_.raii(), physicalDevice_);
  ownedDevice_ = vk::raii::Device(physical,
      reinterpret_cast<const vk::DeviceCreateInfo&>(deviceCreateInfo));
  device_ = static_cast<VkDevice>(*ownedDevice_);
  swapchainMaintenance1Extension_ = maintenanceExtension;

  vkGetDeviceQueue(device_, graphicsFamily, 0, &graphicsQueue_);
  if (presentFamily) vkGetDeviceQueue(device_, *presentFamily, 0, &presentQueue_);
  if (asyncComputeQueueSelection_)
    vkGetDeviceQueue(device_, asyncComputeQueueSelection_->familyIndex,
                     asyncComputeQueueSelection_->queueIndex, &asyncComputeQueue_);
}

std::optional<QueueFamilyIndices> VulkanDevice::suitableDeviceQueues(
    VkPhysicalDevice device, std::string* rejection) const {
  const auto reject = [rejection](std::string_view reason) -> std::optional<QueueFamilyIndices> {
    if (rejection != nullptr) *rejection = reason;
    return std::nullopt;
  };
  const bool offscreen = surface_ == VK_NULL_HANDLE;
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device, &properties);
  if (properties.apiVersion < VK_API_VERSION_1_4) return reject("Vulkan 1.4 device API required");
  VkPhysicalDeviceVulkan11Features drawFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
  VkPhysicalDeviceVulkan13Features modernFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan14Features newestFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES};
  modernFeatures.pNext = &newestFeatures;
  if (offscreen) newestFeatures.pNext = &drawFeatures;
  VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  features.pNext = &modernFeatures;
  vkGetPhysicalDeviceFeatures2(device, &features);
  if (!modernFeatures.dynamicRendering) return reject("dynamicRendering feature required");
  if (!modernFeatures.synchronization2) return reject("synchronization2 feature required");
  if (!modernFeatures.maintenance4) return reject("maintenance4 feature required");
  if (!modernFeatures.shaderDemoteToHelperInvocation) return reject("shaderDemoteToHelperInvocation feature required");
  if (!newestFeatures.maintenance5) return reject("maintenance5 feature required");
  if (!newestFeatures.maintenance6) return reject("maintenance6 feature required");

  QueueFamilyIndices indices{};
  if (offscreen) {
    if (!drawFeatures.shaderDrawParameters) return reject("shaderDrawParameters feature required");
    if (properties.limits.maxColorAttachments < 8) return reject("eight color attachments required for deferred rendering");
    uint32_t count{};
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());
    indices.graphicsFamily = selectHeadlessGraphicsFamily(std::span(families).first(count));
    if (!indices.graphicsFamily) return reject("a shared graphics and compute queue family is required");
    if (const auto issue = offscreenAttachmentIssue(device); !issue.empty()) return reject(issue);
  } else {
    indices = SwapChainManager::FindQueueFamilies(device, surface_);
    if (!indices.isComplete()) return std::nullopt;
  }

  if (const auto missing = missingDeviceExtension(device); !missing.empty()) {
    return reject("required device extension unavailable: " + std::string(missing));
  }
  if (!offscreen) {
    const auto swapChainSupport = SwapChainManager::QuerySwapChainSupport(device, surface_);
    if (swapChainSupport.formats.empty() || swapChainSupport.presentModes.empty()) return std::nullopt;
  }
  if (const auto missing = missingRequestedFeature(device); !missing.empty()) {
    return reject("required device feature unavailable: " + std::string(missing));
  }
  return indices;
}

std::string_view VulkanDevice::missingDeviceExtension(VkPhysicalDevice device) const {
  const auto availableExtensions = enumerateDeviceExtensions(device);
  for (const auto* extension : createInfo_.requiredExtensions) {
    if (extension && !hasExtension(availableExtensions, extension)) return extension;
  }
  return {};
}

std::string_view VulkanDevice::missingRequestedFeature(VkPhysicalDevice device) const {
  VkPhysicalDeviceFeatures supportedFeatures{};
  vkGetPhysicalDeviceFeatures(device, &supportedFeatures);
  using Features = VkPhysicalDeviceFeatures;
  constexpr std::array rasterFeatures{
      std::pair{&Features::samplerAnisotropy, "samplerAnisotropy"},
      std::pair{&Features::fragmentStoresAndAtomics, "fragmentStoresAndAtomics"},
      std::pair{&Features::geometryShader, "geometryShader"},
      std::pair{&Features::drawIndirectFirstInstance, "drawIndirectFirstInstance"},
      std::pair{&Features::multiDrawIndirect, "multiDrawIndirect"},
  };
  for (const auto& [member, name] : rasterFeatures) {
    if (!requestedFeatureSupported(createInfo_.enabledFeatures.*member, supportedFeatures.*member)) return name;
  }

  const auto* supported = reinterpret_cast<const VkBool32*>(&supportedFeatures);
  const auto* requested =
      reinterpret_cast<const VkBool32*>(&createInfo_.enabledFeatures);

  const size_t featureCount =
      sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);

  for (size_t i = 0; i < featureCount; ++i) {
    if (requested[i] && !supported[i]) {
      return "requested core feature";
    }
  }

  return missingVulkan12Feature(
      device, requestedVulkan12Features(createInfo_.next));
}

}  // namespace container::gpu

