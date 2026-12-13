#pragma once

#include "Container/renderer/core/RenderOverlay.h"
#include "Container/common/CommonVulkan.h"
#include "Container/renderer/core/RenderGraph.h"

#include <cstdint>
#include <optional>

namespace container::renderer {

class OitManager;
struct FrameRecordParams;

struct DeferredTransparentOitFramePassServices {
  const OitManager *oitManager{nullptr};
  const RenderOverlay *overlay{nullptr};
  std::optional<GBufferViewMode> fallbackDisplayMode{};
};

class DeferredTransparentOitFramePassRecorder {
public:
  explicit DeferredTransparentOitFramePassRecorder(
      DeferredTransparentOitFramePassServices services);

  [[nodiscard]] bool enabled(const FrameRecordParams &p) const;
  [[nodiscard]] RenderPassReadiness readiness(const FrameRecordParams &p) const;
  [[nodiscard]] bool recordClear(VkCommandBuffer cmd,
                                 const FrameRecordParams &p) const;
  [[nodiscard]] bool recordResolvePreparation(VkCommandBuffer cmd,
                                              const FrameRecordParams &p) const;

private:
  DeferredTransparentOitFramePassServices services_{};
};

} // namespace container::renderer
