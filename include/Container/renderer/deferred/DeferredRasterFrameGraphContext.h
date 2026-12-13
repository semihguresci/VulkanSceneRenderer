#pragma once

#include "Container/renderer/core/RenderOverlay.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"
#include "Container/renderer/deferred/DeferredRasterLightingPassRecorder.h"
#include "Container/renderer/deferred/DeferredTransparentOitFramePassRecorder.h"
#include "Container/renderer/shadow/ShadowCascadeFramePassRecorder.h"
#include "Container/utility/FrameTarget.h"

#include <initializer_list>
#include <optional>

namespace container::scene {
class BaseCamera;
} // namespace container::scene

namespace container::renderer {

class BloomManager;
class EnvironmentManager;
class ExposureManager;
class GpuCullManager;
class LightingManager;
class OitManager;

struct DeferredRasterFrameGraphServices {
  RenderGraph *graph{nullptr};
  const container::gpu::FrameTarget *target{nullptr};
  const OitManager *oitManager{nullptr};
  const LightingManager *lightingManager{nullptr};
  const EnvironmentManager *environmentManager{nullptr};
  GpuCullManager *gpuCullManager{nullptr};
  BloomManager *bloomManager{nullptr};
  ExposureManager *exposureManager{nullptr};
  const container::scene::BaseCamera *camera{nullptr};
  RenderOverlay *overlay{nullptr};
  std::optional<GBufferViewMode> fallbackDisplayMode{};
};

// Deferred-raster compatibility facade. The generic FrameRecorder owns only
// graph execution; this facade owns deferred-specific services and pre/post
// frame hooks while the larger frame contract is being split.
class DeferredRasterFrameGraphContext {
public:
  explicit DeferredRasterFrameGraphContext(
      DeferredRasterFrameGraphServices services);

  [[nodiscard]] RenderGraphBuilder graphBuilder() const;
  [[nodiscard]] VkExtent2D targetExtent() const;
  [[nodiscard]] VkExtent2D sceneExtent(const FrameRecordParams &p) const;
  [[nodiscard]] GBufferViewMode displayMode() const;
  [[nodiscard]] const OitManager *oitManager() const;
  [[nodiscard]] DeferredTransparentOitFramePassRecorder
  transparentOitFramePassRecorder() const;
  [[nodiscard]] bool isPassActive(RenderPassId id) const;
  [[nodiscard]] FrameRecordLifecycleHooks lifecycleHooks() const;

  [[nodiscard]] GpuCullManager *gpuCullManager() const;
  [[nodiscard]] BloomManager *bloomManager() const;
  [[nodiscard]] ExposureManager *exposureManager() const;
  [[nodiscard]] const EnvironmentManager *environmentManager() const;
  [[nodiscard]] const LightingManager *lightingManager() const;
  [[nodiscard]] RenderOverlay *overlay() const;
  [[nodiscard]] const container::scene::BaseCamera *camera() const;
  [[nodiscard]] const DebugOverlayRenderer *debugOverlay() const;
  [[nodiscard]] DeferredRasterLightingPassRecorder lightingPassRecorder(
      const FrameRecordParams &p) const;

  void recordShadowPass(VkCommandBuffer cmd, const FrameRecordParams &p,
                        uint32_t cascadeIndex) const;
  void recordForwardShadowPass(VkCommandBuffer cmd, const FrameRecordParams &p,
                               uint32_t cascadeIndex) const;
  void renderGui(VkCommandBuffer cmd) const;

  [[nodiscard]] bool canRecordShadowPass(const FrameRecordParams &p,
                                         uint32_t cascadeIndex) const;
  [[nodiscard]] bool canRecordForwardShadowPass(
      const FrameRecordParams &p, uint32_t cascadeIndex) const;

private:
  [[nodiscard]] ShadowCascadeFramePassContext
  shadowCascadeFramePassContext() const;
  [[nodiscard]] ShadowCascadeFramePassContext
  forwardShadowCascadeFramePassContext() const;
  [[nodiscard]] ShadowCascadeFramePassContext
  shadowCascadeFramePassContext(const FrameRecordParams &p) const;
  void beforePrepareFrame(const FrameRecordParams &p) const;
  void afterPrepareFrame(const FrameRecordParams &p,
                         const RenderGraph &graph) const;
  void afterCommandBufferBegin(VkCommandBuffer cmd,
                               const FrameRecordParams &p) const;
  void afterGraphExecution(VkCommandBuffer cmd,
                           const FrameRecordParams &p) const;

  DeferredRasterFrameGraphServices services_{};
  DebugOverlayRenderer debugOverlay_{};
  ShadowCascadeFramePassRecorder shadowCascadeFramePassRecorder_{};
};

// The forward and deferred graphs share the pick targets and draw routes.
void registerRasterTransparentPickPass(
    RenderGraphBuilder graph, DeferredRasterFrameGraphContext *context,
    std::initializer_list<RenderPassId> dependencies = {});

} // namespace container::renderer
