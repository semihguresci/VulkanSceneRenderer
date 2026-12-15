#include "Container/renderer/deferred/DeferredTransparentOitRecorder.h"
#include "Container/renderer/effects/OitPoolGrowth.h"

#include "Container/renderer/scene/DrawCommand.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

namespace {

using container::gpu::BindlessPushConstants;
using container::renderer::BimSurfaceDrawRouteKind;
using container::renderer::BimSurfacePassPlan;
using container::renderer::DebugOverlayRenderer;
using container::renderer::DeferredTransparentOitFrameResourceInputs;
using container::renderer::DeferredTransparentOitRecordInputs;
using container::renderer::DrawCommand;
using container::renderer::kOitCounterOverflowIndex;
using container::renderer::kOitCounterWordCount;
using container::renderer::OitManager;
using container::renderer::SceneTransparentDrawPipeline;
using container::renderer::SceneTransparentDrawPlan;
using container::renderer::makeOitCounterReadBarrier;
using container::renderer::recordDeferredTransparentOitClearCommands;
using container::renderer::recordDeferredTransparentOitCommands;
using container::renderer::recordDeferredTransparentOitResolvePreparationCommands;
using container::renderer::requiredOitNodeCapacityAfterOverflow;

template <typename Handle> Handle fakeHandle(uintptr_t value) {
  return reinterpret_cast<Handle>(value);
}

std::vector<DrawCommand> oneDrawCommand() {
  return {DrawCommand{.objectIndex = 3u, .firstIndex = 0u, .indexCount = 3u}};
}

DeferredTransparentOitRecordInputs requiredInputs(
    const DebugOverlayRenderer &debugOverlay) {
  return {.descriptorSets = {fakeHandle<VkDescriptorSet>(0x1),
                             fakeHandle<VkDescriptorSet>(0x2),
                             fakeHandle<VkDescriptorSet>(0x3),
                             fakeHandle<VkDescriptorSet>(0x4)},
          .pipelineLayout = fakeHandle<VkPipelineLayout>(0x5),
          .pushConstants = BindlessPushConstants{},
          .debugOverlay = &debugOverlay};
}

void makeSceneGeometryReady(DeferredTransparentOitRecordInputs &inputs) {
  inputs.scene.descriptorSet = fakeHandle<VkDescriptorSet>(0x6);
  inputs.scene.vertexSlice.buffer = fakeHandle<VkBuffer>(0x7);
  inputs.scene.indexSlice.buffer = fakeHandle<VkBuffer>(0x8);
}

void makeBimGeometryReady(DeferredTransparentOitRecordInputs &inputs) {
  inputs.bim.descriptorSet = fakeHandle<VkDescriptorSet>(0x9);
  inputs.bim.vertexSlice.buffer = fakeHandle<VkBuffer>(0xa);
  inputs.bim.indexSlice.buffer = fakeHandle<VkBuffer>(0xb);
}

} // namespace

TEST(DeferredTransparentOitRecorderTests,
     CounterClearAndFragmentWritesAreVisibleToRetiredHostReads) {
  const VkBuffer counter = fakeHandle<VkBuffer>(0x1);
  const auto barrier = makeOitCounterReadBarrier(counter);

  EXPECT_EQ(barrier.buffer, counter);
  EXPECT_EQ(barrier.offset, 0u);
  EXPECT_EQ(barrier.size, 260u);
  EXPECT_EQ(barrier.srcStageMask, VK_PIPELINE_STAGE_2_CLEAR_BIT |
                                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
  EXPECT_EQ(barrier.srcAccessMask, VK_ACCESS_2_TRANSFER_WRITE_BIT |
                                      VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  EXPECT_EQ(barrier.dstStageMask, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                     VK_PIPELINE_STAGE_2_HOST_BIT);
  EXPECT_EQ(barrier.dstAccessMask, VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                      VK_ACCESS_2_HOST_READ_BIT);
  EXPECT_EQ(barrier.srcQueueFamilyIndex, VK_QUEUE_FAMILY_IGNORED);
  EXPECT_EQ(barrier.dstQueueFamilyIndex, VK_QUEUE_FAMILY_IGNORED);
}

TEST(DeferredTransparentOitRecorderTests, GrowthUsesFreeBytesAcrossEveryImage) {
  using container::renderer::oitPoolGrowthLimit;
  EXPECT_EQ(oitPoolGrowthLimit(10, 100, 95, 3, 32), 10u);
  EXPECT_EQ(oitPoolGrowthLimit(10, 100, 96, 3, 32), 11u);
  EXPECT_EQ(oitPoolGrowthLimit(10, 100, UINT64_MAX, 3, 32), 100u);
  EXPECT_EQ(oitPoolGrowthLimit(10, 100, 512, 0, 32), 10u);
  EXPECT_EQ(oitPoolGrowthLimit(10, 100, 512, 3, 0), 10u);
  // 512 MiB of headroom permits a larger pool than the former 384 MiB ceiling.
  EXPECT_EQ(oitPoolGrowthLimit(10, 20000000, 512ull << 20, 2, 32), 8388618u);
}

TEST(DeferredTransparentOitRecorderTests, OnlyAnOverflowRequestsPoolGrowth) {
  std::array<uint32_t, kOitCounterWordCount> counters{};
  counters[1] = 2;
  EXPECT_EQ(requiredOitNodeCapacityAfterOverflow(counters, 64), 0u);

  counters[kOitCounterOverflowIndex] = 1;
  EXPECT_EQ(requiredOitNodeCapacityAfterOverflow(counters, 64), 66u);
  EXPECT_EQ(requiredOitNodeCapacityAfterOverflow(counters, 128), 129u);
}

TEST(DeferredTransparentOitRecorderTests,
     OverflowUsesHighestStripedIndexIncludingSmallPools) {
  std::array<uint32_t, kOitCounterWordCount> counters{};
  counters[kOitCounterOverflowIndex] = 1;
  counters[63] = 1;
  EXPECT_EQ(requiredOitNodeCapacityAfterOverflow(counters, 2), 64u);

  counters[0] = 3;
  counters[5] = 3;
  counters[61] = 2;
  EXPECT_EQ(requiredOitNodeCapacityAfterOverflow(counters, 64), 134u);
}

TEST(DeferredTransparentOitRecorderTests, EmptyInputsReturnFalse) {
  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, {}));
}

TEST(DeferredTransparentOitRecorderTests,
     MissingPipelineLayoutReturnsFalse) {
  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.pipelineLayout = VK_NULL_HANDLE;

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests, MissingDebugOverlayReturnsFalse) {
  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.debugOverlay = nullptr;

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests, EmptyPlansReturnFalse) {
  DebugOverlayRenderer debugOverlay{};

  EXPECT_FALSE(recordDeferredTransparentOitCommands(
      VK_NULL_HANDLE, requiredInputs(debugOverlay)));
}

TEST(DeferredTransparentOitRecorderTests,
     SceneRouteMissingGeometryReturnsFalse) {
  const std::vector<DrawCommand> commands = oneDrawCommand();
  SceneTransparentDrawPlan plan{};
  plan.routeCount = 1u;
  plan.routes[0].commands = &commands;

  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.scenePlan = &plan;
  inputs.pipelines.primary = fakeHandle<VkPipeline>(0xc);

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests,
     SceneRouteMissingSelectedPipelineReturnsFalse) {
  const std::vector<DrawCommand> commands = oneDrawCommand();
  SceneTransparentDrawPlan plan{};
  plan.routeCount = 1u;
  plan.routes[0].pipeline = SceneTransparentDrawPipeline::FrontCull;
  plan.routes[0].commands = &commands;

  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.scenePlan = &plan;
  makeSceneGeometryReady(inputs);

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests,
     BimRouteMissingGeometryReturnsFalse) {
  const std::vector<DrawCommand> commands = oneDrawCommand();
  BimSurfacePassPlan plan{};
  plan.active = true;
  plan.sourceCount = 1u;
  plan.sources[0].routeCount = 1u;
  plan.sources[0].routes[0].cpuCommands = &commands;

  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.bimPlan = &plan;
  inputs.pipelines.primary = fakeHandle<VkPipeline>(0xc);

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests,
     BimRouteMissingSelectedPipelineReturnsFalse) {
  const std::vector<DrawCommand> commands = oneDrawCommand();
  BimSurfacePassPlan plan{};
  plan.active = true;
  plan.sourceCount = 1u;
  plan.sources[0].routeCount = 1u;
  plan.sources[0].routes[0].kind = BimSurfaceDrawRouteKind::WindingFlipped;
  plan.sources[0].routes[0].cpuCommands = &commands;

  DebugOverlayRenderer debugOverlay{};
  DeferredTransparentOitRecordInputs inputs = requiredInputs(debugOverlay);
  inputs.bimPlan = &plan;
  makeBimGeometryReady(inputs);

  EXPECT_FALSE(recordDeferredTransparentOitCommands(VK_NULL_HANDLE, inputs));
}

TEST(DeferredTransparentOitRecorderTests,
     OitClearRejectsMissingCommandBufferManagerAndResources) {
  const auto *oitManager = reinterpret_cast<const OitManager *>(0x1);

  EXPECT_FALSE(recordDeferredTransparentOitClearCommands(
      VK_NULL_HANDLE,
      DeferredTransparentOitFrameResourceInputs{.oitManager = oitManager}));
  EXPECT_FALSE(recordDeferredTransparentOitClearCommands(
      fakeHandle<VkCommandBuffer>(0x2), {}));
}

TEST(DeferredTransparentOitRecorderTests,
     OitResolvePreparationRejectsMissingCommandBufferManagerAndResources) {
  const auto *oitManager = reinterpret_cast<const OitManager *>(0x1);

  EXPECT_FALSE(recordDeferredTransparentOitResolvePreparationCommands(
      VK_NULL_HANDLE,
      DeferredTransparentOitFrameResourceInputs{.oitManager = oitManager}));
  EXPECT_FALSE(recordDeferredTransparentOitResolvePreparationCommands(
      fakeHandle<VkCommandBuffer>(0x3), {}));
}
