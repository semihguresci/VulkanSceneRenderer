#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/core/RenderDisplay.h"

namespace container::gpu {
struct NormalValidationSettings;
}

namespace container::renderer {

// Optional, borrowed for the frame graph's lifetime. Called synchronously on
// the recording thread. Viewport-only capture ends the active overlay frame
// without emitting its draw commands.
class RenderOverlay {
public:
  virtual ~RenderOverlay() = default;
  [[nodiscard]] virtual GBufferViewMode gBufferViewMode() const = 0;
  [[nodiscard]] virtual bool editorOverlaysEnabled() const = 0;
  [[nodiscard]] virtual bool showGeometryOverlay() const = 0;
  [[nodiscard]] virtual bool showLightGizmos() const = 0;
  [[nodiscard]] virtual const gpu::NormalValidationSettings& normalValidationSettings() const = 0;
  virtual void endFrame() = 0;
  virtual void render(VkCommandBuffer commandBuffer) = 0;
};

} // namespace container::renderer
