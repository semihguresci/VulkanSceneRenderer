#pragma once

#include "Container/renderer/core/RenderOverlay.h"
#include "Container/common/CommonVulkan.h"

#include <array>
#include <cstdint>
#include <optional>

namespace container::scene {
class BaseCamera;
} // namespace container::scene

namespace container::renderer {

class DebugOverlayRenderer;
class LightingManager;
struct FrameRecordParams;

struct DeferredRasterLightingPassServices {
  VkExtent2D framebufferExtent{};
  const LightingManager *lightingManager{nullptr};
  const container::scene::BaseCamera *camera{nullptr};
  const RenderOverlay *overlay{nullptr};
  std::optional<GBufferViewMode> fallbackDisplayMode{};
  const DebugOverlayRenderer *debugOverlay{nullptr};
  bool tileCullPassActive{false};
  bool screenReflectionsPassActive{false};
};

[[nodiscard]] bool hasDeferredRasterBimDisplayOverlays(const FrameRecordParams &p);

enum class DeferredLightingPhase { Combined, Opaque, Transparency };

class DeferredRasterLightingPassRecorder {
public:
  explicit DeferredRasterLightingPassRecorder(
      DeferredRasterLightingPassServices services);

  void record(VkCommandBuffer cmd, const FrameRecordParams &p,
              VkDescriptorSet sceneSet,
              const std::array<VkDescriptorSet, 2> &lightingSets,
              const std::array<VkDescriptorSet, 4> &transparentSets,
              bool deferBimDisplayOverlays = false,
              bool oitActive = false,
              DeferredLightingPhase phase = DeferredLightingPhase::Combined) const;

  void recordBimDisplayOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                                bool oitActive) const;

private:
  DeferredRasterLightingPassServices services_{};
};

} // namespace container::renderer
