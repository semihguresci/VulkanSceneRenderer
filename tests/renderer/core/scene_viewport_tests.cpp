#include "Container/renderer/scene/SceneViewport.h"

#include <gtest/gtest.h>

#include <limits>

namespace {

using container::renderer::buildSceneViewportScissor;
using container::renderer::mapOverviewLitTileCursor;

TEST(SceneViewportTests, BuildsNegativeHeightViewportForSceneConvention) {
  const auto state = buildSceneViewportScissor({1920u, 1080u});

  EXPECT_FLOAT_EQ(state.viewport.x, 0.0f);
  EXPECT_FLOAT_EQ(state.viewport.y, 1080.0f);
  EXPECT_FLOAT_EQ(state.viewport.width, 1920.0f);
  EXPECT_FLOAT_EQ(state.viewport.height, -1080.0f);
  EXPECT_FLOAT_EQ(state.viewport.minDepth, 0.0f);
  EXPECT_FLOAT_EQ(state.viewport.maxDepth, 1.0f);
  EXPECT_EQ(state.scissor.offset.x, 0);
  EXPECT_EQ(state.scissor.offset.y, 0);
  EXPECT_EQ(state.scissor.extent.width, 1920u);
  EXPECT_EQ(state.scissor.extent.height, 1080u);
}

TEST(SceneViewportTests, MapsOverviewLitTilePixelCentersToSceneCoordinates) {
  constexpr VkExtent2D extent{1001u, 751u};
  const auto topLeft = mapOverviewLitTileCursor(extent, 26.0, 35.0);
  const auto bottomRight = mapOverviewLitTileCursor(extent, 333.9, 197.9);
  ASSERT_TRUE(topLeft && bottomRight);
  EXPECT_NEAR(topLeft->sceneUv.x, (26.5 / extent.width - 0.026) / 0.308, 1e-6);
  EXPECT_NEAR(topLeft->sceneUv.y, (35.5 / extent.height - 0.046) / 0.218, 1e-6);
  EXPECT_NEAR(bottomRight->sceneUv.x, (333.5 / extent.width - 0.026) / 0.308, 1e-6);
  EXPECT_NEAR(bottomRight->sceneUv.y, (197.5 / extent.height - 0.046) / 0.218, 1e-6);
  EXPECT_EQ(topLeft->tileExtent.width, 308u);
  EXPECT_EQ(topLeft->tileExtent.height, 163u);
}

TEST(SceneViewportTests, RejectsOverviewBordersAndOtherTiles) {
  constexpr VkExtent2D extent{1001u, 751u};
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 25.9, 35.0));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 26.0, 34.9));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 334.0, 197.0));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 333.0, 198.0));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 500.0, 110.0));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, -1.0, 110.0));
  EXPECT_FALSE(mapOverviewLitTileCursor(extent, 40.0, std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(mapOverviewLitTileCursor({1u, 3u}, 0.0, 0.0));
}

}  // namespace
