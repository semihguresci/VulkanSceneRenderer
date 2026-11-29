#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderGraph.h"

namespace container::renderer {

[[nodiscard]] bool
hasForwardRasterNativePrimitiveDraws(const FrameRecordParams &p);

[[nodiscard]] bool hasForwardRasterSkyInputs(const FrameRecordParams &p);

[[nodiscard]] RenderPassReadiness
checkForwardRasterLightingPassReadiness(const FrameRecordParams& p);

[[nodiscard]] bool hasForwardRasterReflectionLightingInputs(const FrameRecordParams& p);

[[nodiscard]] bool recordForwardRasterReflectionLightingPassCommands(
    VkCommandBuffer commandBuffer, const FrameRecordParams& p);

[[nodiscard]] bool recordForwardRasterPostReflectionLightingPassCommands(
    VkCommandBuffer commandBuffer, const FrameRecordParams& p, bool oitActive);

[[nodiscard]] bool
recordForwardRasterLightingPassCommands(VkCommandBuffer commandBuffer,
                                        const FrameRecordParams& p,
                                        bool oitActive = false,
                                        bool deferTransparency = false);

}  // namespace container::renderer
