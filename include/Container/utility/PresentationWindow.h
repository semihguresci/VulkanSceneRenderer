#pragma once

#include "Container/common/CommonVulkan.h"

namespace container::gpu {

// Borrowed on the host's window thread. The host keeps the window alive until
// the swapchain and surface are destroyed. The caller owns the returned surface.
class PresentationWindow {
 public:
  virtual ~PresentationWindow() = default;

  [[nodiscard]] virtual VkSurfaceKHR createSurface(VkInstance instance) const = 0;
  virtual void getFramebufferSize(int& width, int& height) const = 0;
  [[nodiscard]] virtual bool shouldClose() const = 0;
  virtual void waitForEvents() const = 0;
};

}  // namespace container::gpu
