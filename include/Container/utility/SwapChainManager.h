#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <vector>

#include "Container/common/VulkanTypes.h"
#include "Container/utility/FrameTarget.h"
#include "Container/utility/PresentationWindow.h"

namespace container::gpu {

class SwapChainManager : public FrameTarget {
 public:
  SwapChainManager(const PresentationWindow* window, VkPhysicalDevice physicalDevice,
                   VkDevice device, VkSurfaceKHR surface,
                   QueueFamilyIndices queueFamilies,
                   bool presentFencesEnabled = false,
                   size_t framesInFlight = 0);
  SwapChainManager(VkPhysicalDevice physicalDevice, VkDevice device,
                   VkExtent2D offscreenExtent, size_t framesInFlight);
  ~SwapChainManager() override;

  SwapChainManager(const SwapChainManager&) = delete;
  SwapChainManager& operator=(const SwapChainManager&) = delete;
  SwapChainManager(SwapChainManager&&) = delete;
  SwapChainManager& operator=(SwapChainManager&&) = delete;

  void initialize();
  bool recreate(std::optional<VkFormat> requestedFormat = std::nullopt);
  // Rebuild framebuffers and other extent-dependent resources after resizing.
  void resizeOffscreen(VkExtent2D extent);
  void cleanup();
  void drainAcquires();
  void createFramebuffers(RenderingPassHandle renderPass);
  void destroyFramebuffers();

  [[nodiscard]] VkResult acquire(uint64_t timeout, size_t frameIndex,
                                 VkSemaphore imageAvailable, uint32_t& imageIndex);
  [[nodiscard]] VkResult present(VkQueue presentQueue, uint32_t imageIndex);
  [[nodiscard]] VkSemaphore renderFinishedForImage(size_t imageIndex) const {
    return active_.images.at(imageIndex).renderFinished;
  }

  [[nodiscard]] VkSwapchainKHR swapChain() const { return active_.handle; }
  [[nodiscard]] bool offscreen() const noexcept { return offscreenImageCount_ != 0; }
  [[nodiscard]] const std::vector<VkImageView>& imageViews() const {
    return swapChainImageViews_;
  }
  [[nodiscard]] size_t imageCount() const override { return swapChainImages_.size(); }
  [[nodiscard]] VkImage image(size_t imageIndex) const {
    return swapChainImages_.at(imageIndex);
  }
  [[nodiscard]] const std::vector<RenderingTargetHandle>& framebuffers() const {
    return swapChainFramebuffers_;
  }
  [[nodiscard]] VkFormat imageFormat() const { return surfaceFormat_.format; }
  [[nodiscard]] VkSurfaceFormatKHR surfaceFormat() const { return surfaceFormat_; }
  [[nodiscard]] VkPresentModeKHR presentMode() const { return active_.presentMode; }
  [[nodiscard]] uint64_t generationId() const { return active_.id; }
  [[nodiscard]] VkExtent2D extent() const override { return swapChainExtent_; }
  [[nodiscard]] bool supportsTransferSrc() const {
    return supportsTransferSrc_;
  }
  [[nodiscard]] bool needsShaderSrgbEncoding() const;

  static SwapChainSupportDetails QuerySwapChainSupport(VkPhysicalDevice device,
                                                       VkSurfaceKHR surface);

  static QueueFamilyIndices FindQueueFamilies(VkPhysicalDevice device,
                                              VkSurfaceKHR surface);

 private:
  struct PresentationImage {
    VkSemaphore renderFinished{VK_NULL_HANDLE};
    VkFence presentFence{VK_NULL_HANDLE};
    bool fencePending{false};
    bool presented{false};
  };

  struct Generation {
    VkSwapchainKHR handle{VK_NULL_HANDLE};
    uint64_t id{0};
    VkPresentModeKHR presentMode{VK_PRESENT_MODE_MAX_ENUM_KHR};
    std::vector<PresentationImage> images;
    bool enqueuedPresent{false};
    bool outOfDate{false};
  };

  struct AcquireSlot {
    VkFence fence{VK_NULL_HANDLE};
    uint64_t generation{0};  // Nonzero while a successful acquire is pending.
    bool provesPresentation{false};
  };

  struct OffscreenImage {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
  };

  void createSwapChain(std::optional<VkFormat> requestedFormat);
  [[nodiscard]] VkFormat chooseOffscreenFormat(VkExtent2D extent) const;
  void createPresentationResources();
  void destroyGeneration(Generation& generation);
  void clearRenderTargets();
  VkResult finishAcquire(AcquireSlot& slot, bool wait);
  void collectRetiredGenerations();
  void createImageViews();
  void destroyImageViews();
  void requirePresentationWindow() const;
  bool waitForNonZeroFramebufferExtent() const;

  VkSurfaceFormatKHR chooseSwapSurfaceFormat(
      const std::vector<VkSurfaceFormatKHR>& availableFormats,
      std::optional<VkFormat> requestedFormat) const;

  VkPresentModeKHR chooseSwapPresentMode(
      const std::vector<VkPresentModeKHR>& availablePresentModes);

  VkExtent2D chooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities);

  const PresentationWindow* window_{nullptr};
  VkPhysicalDevice physicalDevice_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};
  VkSurfaceKHR surface_{VK_NULL_HANDLE};
  const QueueFamilyIndices queueFamilies_;

  const bool presentFencesEnabled_;
  const size_t offscreenImageCount_{0};
  VkExtent2D offscreenExtent_{};
  std::vector<OffscreenImage> offscreenImages_;
  Generation active_;
  std::list<Generation> retired_;
  std::vector<AcquireSlot> acquires_;
  uint64_t generationCounter_{0};
  uint64_t latestReacquiredGeneration_{0};
  std::vector<VkImage> swapChainImages_;
  VkSurfaceFormatKHR surfaceFormat_{VK_FORMAT_UNDEFINED,
                                    VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
  std::optional<VkFormat> preferredFormat_;
  VkExtent2D swapChainExtent_{};
  std::vector<VkImageView> swapChainImageViews_;
  std::vector<RenderingTargetHandle> swapChainFramebuffers_;
  bool supportsTransferSrc_{false};
};

}  // namespace container::gpu
