#include "Container/renderer/deferred/DeferredRasterGuiPassRecorder.h"

#include "Container/renderer/deferred/DeferredRasterFrameGraphContext.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using container::renderer::DeferredRasterFrameGraphContext;
using container::renderer::DeferredRasterGuiPassRecordInputs;
using container::renderer::GBufferViewMode;
using container::renderer::recordDeferredRasterGuiPass;

template <typename Handle> Handle fakeHandle(uintptr_t value) {
  return reinterpret_cast<Handle>(value);
}

class TestTarget final : public container::gpu::FrameTarget {
public:
  VkExtent2D extent() const override { return size; }
  std::size_t imageCount() const override { return 2; }
  VkExtent2D size{1280, 720};
};

class TestOverlay final : public container::renderer::RenderOverlay {
public:
  GBufferViewMode gBufferViewMode() const override { return mode; }
  bool editorOverlaysEnabled() const override { return true; }
  bool showGeometryOverlay() const override { return false; }
  bool showLightGizmos() const override { return false; }
  const container::gpu::NormalValidationSettings& normalValidationSettings() const override {
    return settings;
  }
  void endFrame() override { ++endCount; }
  void render(VkCommandBuffer cmd) override {
    ++renderCount;
    recorded = cmd;
  }

  GBufferViewMode mode{GBufferViewMode::Depth};
  container::gpu::NormalValidationSettings settings{};
  int endCount{}, renderCount{};
  VkCommandBuffer recorded{};
};

} // namespace

TEST(DeferredRasterGuiPassRecorderTests, RejectsMissingCommandBuffer) {
  TestOverlay overlay;
  EXPECT_FALSE(recordDeferredRasterGuiPass(
      {.commandBuffer = VK_NULL_HANDLE, .overlay = &overlay}));
  EXPECT_EQ(overlay.renderCount, 0);
}

TEST(DeferredRasterGuiPassRecorderTests, RejectsMissingOverlay) {
  EXPECT_FALSE(recordDeferredRasterGuiPass(
      DeferredRasterGuiPassRecordInputs{
          .commandBuffer = fakeHandle<VkCommandBuffer>(0x2)}));
}

TEST(DeferredRasterGuiPassRecorderTests, BorrowedOverlayAndExtentFollowTheCurrentFrame) {
  TestOverlay overlay;
  TestTarget target;
  const DeferredRasterFrameGraphContext graph({
      .target = &target,
      .overlay = &overlay,
      .fallbackDisplayMode = GBufferViewMode::Lit});
  EXPECT_EQ(graph.displayMode(), GBufferViewMode::Depth);
  EXPECT_EQ(graph.targetExtent().width, 1280u);
  overlay.mode = GBufferViewMode::Normals;
  target.size = {300, 240};
  EXPECT_EQ(graph.displayMode(), GBufferViewMode::Normals);
  EXPECT_EQ(graph.targetExtent().height, 240u);

  const auto command = fakeHandle<VkCommandBuffer>(0x3);
  graph.renderGui(command);
  EXPECT_EQ(overlay.renderCount, 1);
  EXPECT_EQ(overlay.recorded, command);
  EXPECT_EQ(overlay.endCount, 0);
  const DeferredRasterFrameGraphContext offscreen({.fallbackDisplayMode = GBufferViewMode::Lit});
  EXPECT_EQ(offscreen.displayMode(), GBufferViewMode::Lit);
  offscreen.renderGui(command);
  EXPECT_EQ(overlay.renderCount, 1);
}
