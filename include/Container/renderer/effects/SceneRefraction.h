#pragma once

#include "Container/common/CommonVulkan.h"

namespace container::renderer {

class RenderGraphBuilder;
struct FrameRecordParams;

void initializeSceneRefractionInputs(VkCommandBuffer command, const FrameRecordParams& frame);
void registerSceneRefractionSnapshotPass(RenderGraphBuilder& graph);

} // namespace container::renderer
