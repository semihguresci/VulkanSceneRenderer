#pragma once

#include "Container/common/CommonMath.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace container::renderer {

struct BimFloorPlanDrawView {
  const std::vector<DrawCommand> &commands;
  std::shared_ptr<const std::vector<DrawCommand>> retained;
};

class BimFloorPlanOverlayData {
 public:
  using StoreyDrawCommands =
      std::map<std::string, std::vector<DrawCommand>, std::less<>>;

  std::vector<DrawCommand> drawCommands{};
  // Storey commands address the same vertices and overlay object as the
  // aggregate command. Prepared scenes fill in the object index on install.
  StoreyDrawCommands storeyDrawCommands;
  StoreyDrawCommands storeyIdDrawCommands;
  // Packed owners of each line in the aggregate index slice. Prepared scenes
  // store source element ordinals. Installation resolves them to object indices.
  std::vector<uint32_t> lineOwnerOffsets;
  std::vector<uint32_t> lineOwnerIndices;
  uint32_t firstIndex{0};
  uint32_t indexCount{0};
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  glm::vec3 boundsCenter{0.0f};
  float boundsRadius{0.0f};

  [[nodiscard]] bool valid() const {
    return indexCount >= 2u && !drawCommands.empty();
  }

  [[nodiscard]] const std::vector<DrawCommand> &
  commands(std::string_view storey, std::string_view storeyId = {}) const {
    if (storey.empty() && storeyId.empty()) {
      return drawCommands;
    }
    static const std::vector<DrawCommand> empty;
    const auto &byStorey = storeyId.empty() ? storeyDrawCommands : storeyIdDrawCommands;
    const auto found = byStorey.find(storeyId.empty() ? storey : storeyId);
    return found == byStorey.end() ? empty : found->second;
  }
};

}  // namespace container::renderer
