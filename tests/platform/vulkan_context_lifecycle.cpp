// Native host of the shared Vulkan context. No application, window or UI.
#include "Container/common/VulkanObjectCounts.h"
#include "Container/renderer/core/ScreenshotCaptureRecorder.h"
#include "Container/renderer/platform/VulkanContext.h"
#include "Container/renderer/resources/CommandBufferManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/PresentationWindow.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/VkResultToString.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <print>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {

namespace gpu = container::gpu;
namespace renderer = container::renderer;

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

class SurfaceFailure final : public std::runtime_error {
 public:
  SurfaceFailure() : std::runtime_error("Injected host surface failure") {}
};

class FailingWindow final : public gpu::PresentationWindow {
 public:
  VkSurfaceKHR createSurface(VkInstance instance) const override {
    require(instance != VK_NULL_HANDLE, "Surface callback received no Vulkan instance");
    throw SurfaceFailure{};
  }
  void getFramebufferSize(int&, int&) const override { throw std::logic_error("Unexpected framebuffer query"); }
  bool shouldClose() const override { throw std::logic_error("Unexpected window query"); }
  void waitForEvents() const override { throw std::logic_error("Unexpected event pump"); }
};

class ClosingWindow final : public gpu::PresentationWindow {
 public:
  VkSurfaceKHR createSurface(VkInstance) const override { throw std::logic_error("Unexpected surface request"); }
  void getFramebufferSize(int& width, int& height) const override {
    width = height = 0;
    queried_ = true;
  }
  bool shouldClose() const override { return closed_; }
  void waitForEvents() const override {
    require(queried_ && !closed_, "Expected one wait after querying a minimized window");
    closed_ = true;
  }

 private:
  mutable bool queried_{};
  mutable bool closed_{};
};

void checkInterruptedResize(const gpu::VulkanDevice& device) {
  // Both paths must stop before any WSI query. Use the real device, no surface,
  // and zero acquire slots so there are no presentation resources to allocate.
  const auto baseline = gpu::ownedVulkanObjectCounts(device.device()).imageViews;
  {
    gpu::SwapChainManager missing(nullptr, device.physicalDevice(), device.device(),
                                  VK_NULL_HANDLE, device.queueFamilyIndices());
    for (bool initialize : {true, false}) {
      try {
        if (initialize) missing.initialize();
        else (void)missing.recreate();
        throw std::runtime_error("Windowed swapchain accepted a missing window");
      } catch (const std::invalid_argument& error) {
        require(std::string_view(error.what()).contains("presentation window"), "Wrong missing-window error");
      }
    }

    ClosingWindow window;
    gpu::SwapChainManager target(&window, device.physicalDevice(), device.device(),
                                 VK_NULL_HANDLE, device.queueFamilyIndices());
    require(!target.recreate() && window.shouldClose(), "Closing a minimized window did not cancel resize");
    for (const auto* manager : {&missing, &target}) {
      require(!manager->offscreen() && manager->swapChain() == VK_NULL_HANDLE && manager->generationId() == 0 &&
                  manager->imageCount() == 0 && manager->imageViews().empty() && manager->framebuffers().empty(),
              "Cancelled presentation produced swapchain resources");
    }
  }
  require(gpu::ownedVulkanObjectCounts(device.device()).imageViews == baseline,
          "Cancelled presentation retained image views");
  std::println("context-host missing-window=rejected minimized-resize=cancelled surface=none swapchain=none");
}

void checkInitializationFailures(const renderer::VulkanContextInitializer& initializer) {
  try {
    (void)initializer.initialize({VK_KHR_SURFACE_EXTENSION_NAME}, nullptr);
    throw std::runtime_error("Offscreen initialization accepted window extensions");
  } catch (const std::invalid_argument& error) {
    require(std::string_view(error.what()).contains("extension"), "Unexpected extension rejection");
  }
  FailingWindow host;
  try {
    (void)initializer.initialize({}, &host);
    throw std::runtime_error("Surface failure did not propagate");
  } catch (const SurfaceFailure&) {
    std::println("context-host rejected window extensions and propagated surface failure");
  }
}

uint32_t readbackMemoryType(VkPhysicalDevice physicalDevice, uint32_t mask) {
  VkPhysicalDeviceMemoryProperties memory{};
  vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memory);
  constexpr auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
    if ((mask & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
  }
  throw std::runtime_error("No coherent host-visible memory for the readback buffer");
}

void clearAndRead(const gpu::VulkanDevice& device, const gpu::SwapChainManager& target,
                  const renderer::CommandBufferManager& commands, const gpu::FrameSyncManager& sync,
                  uint32_t slot, bool green) {
  const auto extent = target.extent();
  const auto image = target.image(slot);
  const auto command = commands.buffer(slot);
  const VkDeviceSize bytes = VkDeviceSize{extent.width} * extent.height * 4;

  // The host owns only the transfer destination. Destroy it before its memory.
  vk::raii::DeviceMemory memory{nullptr};
  vk::BufferCreateInfo info{};
  info.size = bytes;
  info.usage = vk::BufferUsageFlagBits::eTransferDst;
  vk::raii::Buffer buffer{device.raii(), info};
  const auto requirements = buffer.getMemoryRequirements();
  vk::MemoryAllocateInfo allocation{};
  allocation.allocationSize = requirements.size;
  allocation.memoryTypeIndex = readbackMemoryType(device.physicalDevice(), requirements.memoryTypeBits);
  memory = vk::raii::DeviceMemory{device.raii(), allocation};
  buffer.bindMemory(*memory, 0);

  sync.waitForFrame(slot);
  gpu::requireVkSuccess(vkResetCommandBuffer(command, 0), "Reset frame commands");
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  gpu::requireVkSuccess(vkBeginCommandBuffer(command, &begin), "Begin frame commands");
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;  // A full clear discards prior contents.
  barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       0, 0, nullptr, 0, nullptr, 1, &barrier);

  // Both colors encode identically on all supported RGBA/BGRA and sRGB/UNORM targets.
  const std::array<uint8_t, 4> expected = green ? std::array<uint8_t, 4>{0, 255, 0, 255}
                                               : std::array<uint8_t, 4>{255, 0, 255, 255};
  VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  color.imageView = target.imageViews().at(slot);
  color.imageLayout = barrier.newLayout;
  color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
  color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  for (size_t i = 0; i < expected.size(); ++i) color.clearValue.color.float32[i] = expected[i] / 255.0f;
  VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
  rendering.renderArea.extent = extent;
  rendering.layerCount = 1;
  rendering.colorAttachmentCount = 1;
  rendering.pColorAttachments = &color;
  vkCmdBeginRendering(command, &rendering);
  vkCmdEndRendering(command);
  renderer::recordScreenshotCaptureCopy({command, image, static_cast<VkBuffer>(*buffer), extent, color.imageLayout});
  gpu::requireVkSuccess(vkEndCommandBuffer(command), "End frame commands");

  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &command;
  sync.resetFence(slot);
  gpu::requireVkSuccess(vkQueueSubmit(device.graphicsQueue(), 1, &submit, sync.fence(slot)), "Submit offscreen frame");
  sync.waitForFrame(slot);
  const auto* pixels = static_cast<const uint8_t*>(memory.mapMemory(0, bytes));
  bool correct = true;
  for (VkDeviceSize offset = 0; offset < bytes && correct; offset += expected.size())
    correct = std::equal(expected.begin(), expected.end(), pixels + offset);
  memory.unmapMemory();
  require(correct, "Offscreen readback differs from the submitted frame");
  std::println("context-host readback {}x{} slot={} color={}", extent.width, extent.height, slot,
               green ? "green" : "magenta");
}

auto exercise(const renderer::VulkanContextInitializer& initializer) {
  renderer::VulkanContext context(initializer.initialize({}, nullptr), true);
  const auto& result = context.result();
  require(result.deviceWrapper && result.debugMessenger != VK_NULL_HANDLE, "Missing validation-enabled device");
  const auto& device = *result.deviceWrapper;
  const auto families = device.queueFamilyIndices();
  require(result.surface == VK_NULL_HANDLE && !families.presentFamily && device.presentQueue() == VK_NULL_HANDLE,
          "Offscreen context created a surface or presentation queue");
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(device.physicalDevice(), &properties);
  std::println("context-host device={} driver={} uuid={}", properties.deviceName, properties.driverVersion,
               device.physicalDeviceUuid());
  checkInterruptedResize(device);
  const auto viewCount = [&] { return gpu::ownedVulkanObjectCounts(device.device()).imageViews; };
  const auto baseline = viewCount();
  {
    constexpr VkExtent2D initial{47, 31}, resized{79, 45};
    constexpr uint32_t slots = 2;
    gpu::SwapChainManager target(device.physicalDevice(), device.device(), initial, slots);
    target.initialize();
    require(target.offscreen() && target.swapChain() == VK_NULL_HANDLE && target.supportsTransferSrc() &&
                target.imageCount() == slots && viewCount() == baseline + slots,
            "Expected two offscreen color targets without a swapchain");
    renderer::CommandBufferManager commands(result.deviceWrapper, families.graphicsFamily.value());
    commands.allocate(slots);
    gpu::FrameSyncManager sync(device.device(), slots, false);
    sync.initialize();
    clearAndRead(device, target, commands, sync, 0, true);

    const auto generation = target.generationId();
    const auto views = target.imageViews();
    target.resizeOffscreen(initial);
    try {
      target.resizeOffscreen({0, initial.height});
      throw std::logic_error("Accepted a zero-width target");
    } catch (const std::runtime_error& error) {
      require(std::string_view(error.what()).contains("extent"), "Unexpected resize rejection");
    }
    require(target.generationId() == generation && target.imageViews() == views &&
                target.extent().width == initial.width && target.extent().height == initial.height,
            "Rejected or unchanged resize replaced valid attachments");
    clearAndRead(device, target, commands, sync, 0, false);
    target.resizeOffscreen(resized);
    require(target.generationId() > generation && viewCount() == baseline + slots &&
                target.extent().width == resized.width && target.extent().height == resized.height,
            "Resize did not replace the target generation cleanly");
    clearAndRead(device, target, commands, sync, 1, true);
  }
  require(viewCount() == baseline, "Offscreen teardown retained target views");
  return std::pair{std::weak_ptr{result.instanceWrapper}, std::weak_ptr{result.deviceWrapper}};
}

}  // namespace

int main() {
  try {
    renderer::VulkanContextOptions options{};
    options.enableValidationLayers = true;
    const renderer::VulkanContextInitializer initializer(options);
    checkInitializationFailures(initializer);
    for (int cycle = 1; cycle <= 2; ++cycle) {
      const auto [instance, device] = exercise(initializer);
      require(instance.expired() && device.expired(), "Context retained the instance or device after shutdown");
      std::println("context-host offscreen cycle={} surface=none swapchain=none teardown=complete", cycle);
    }
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "Vulkan context lifecycle failed: {}", error.what());
    return 1;
  }
}
