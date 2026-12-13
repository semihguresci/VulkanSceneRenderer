#pragma once

#include "Container/renderer/core/RenderOverlay.h"
#include "Container/renderer/core/FrameRecorder.h"

#include <array>
#include <cstdint>
#include <vector>

namespace container::renderer {

[[nodiscard]] bool hasDrawCommands(const std::vector<DrawCommand>* commands);
[[nodiscard]] bool hasSplitOpaqueDrawCommands(const FrameDrawLists& draws);
[[nodiscard]] bool hasOpaqueDrawCommands(const FrameDrawLists& draws);
[[nodiscard]] bool hasTransparentDrawCommands(const FrameDrawLists& draws);
[[nodiscard]] bool hasTransparentDrawCommands(const FrameRecordParams& p);
[[nodiscard]] bool hasBimOpaqueDrawCommands(const FrameBimResources& bim);
[[nodiscard]] bool hasBimTransparentGeometry(const FrameRecordParams& p);

[[nodiscard]] std::array<const FrameDrawLists*, 3> bimSurfaceDrawListSet(
    const FrameBimResources& bim);

[[nodiscard]] GBufferViewMode currentDisplayMode(
    const RenderOverlay* overlay);
[[nodiscard]] GBufferViewMode currentDisplayMode(
    const RenderOverlay* overlay,
    GBufferViewMode fallbackDisplayMode);
[[nodiscard]] bool displayModeRecordsShadowAtlas(
    GBufferViewMode mode);
[[nodiscard]] bool displayModeRecordsTileCull(
    GBufferViewMode mode);
[[nodiscard]] bool displayModeRecordsGtao(GBufferViewMode mode);
[[nodiscard]] bool displayModeRecordsExposureAdaptation(
    GBufferViewMode mode);
[[nodiscard]] bool displayModeRecordsBloom(
    GBufferViewMode mode);

[[nodiscard]] container::gpu::ExposureSettings sanitizeExposureSettings(
    container::gpu::ExposureSettings settings);
[[nodiscard]] bool rasterFrameAllowsOit(const FrameRecordParams &p);
[[nodiscard]] bool shouldRecordTransparentOit(
    const FrameRecordParams& p,
    const RenderOverlay* overlay);
[[nodiscard]] bool shouldRecordTransparentOit(
    const FrameRecordParams& p,
    const RenderOverlay* overlay,
    GBufferViewMode fallbackDisplayMode);

[[nodiscard]] RenderPassReadiness renderPassReady();
[[nodiscard]] RenderPassReadiness renderPassNotNeeded();
[[nodiscard]] RenderPassReadiness renderPassMissingResource(
    RenderResourceId resource);

}  // namespace container::renderer
