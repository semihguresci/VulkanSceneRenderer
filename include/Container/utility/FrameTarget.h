#pragma once

#include "Container/common/CommonVulkan.h"

#include <cstddef>

namespace container::gpu {

// The host owns the targets. Query only on the rendering thread, after
// acquiring a generation and before any resize or teardown of that generation.
class FrameTarget {
public:
  virtual ~FrameTarget() = default;
  [[nodiscard]] virtual VkExtent2D extent() const = 0;
  [[nodiscard]] virtual std::size_t imageCount() const = 0;
};

} // namespace container::gpu
