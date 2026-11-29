#pragma once

#include "Container/renderer/scene/DrawCommand.h"
#include "Container/utility/VulkanMemoryManager.h"

#include <array>
#include <vector>

namespace container::renderer {

struct FrameBimServiceRouteDraws {
  gpu::BufferSlice vertexSlice{};
  gpu::BufferSlice indexSlice{};
  // Plumbing, then electrical. Both lists use the same immutable upload.
  std::array<std::vector<DrawCommand>, 2> drawCommands;
};

} // namespace container::renderer
