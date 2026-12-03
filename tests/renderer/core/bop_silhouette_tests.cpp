#include "Container/renderer/core/BopModelGeometry.h"
#include "Container/renderer/core/BopSilhouette.h"
#include "Container/robotics/SensorCamera.h"

#include <gtest/gtest.h>

namespace {

using namespace container;

robotics::SensorCameraSettings smallCamera() {
  robotics::SensorCameraSettings camera;
  camera.width = camera.height = 4;
  camera.fx = camera.fy = 4;
  camera.cx = camera.cy = 2;
  camera.nearMeters = 1;
  camera.farMeters = 4;
  return camera;
}

TEST(BopSilhouette, SeparatesPackedCentreCropFromFullTruncatedPixelCount) {
  renderer::BopGeometryModel square;
  square.positionsMeters = {{-1.5, -.5, -2}, {.5, -.5, -2}, {.5, .5, -2}, {-1.5, .5, -2}};
  square.indices = {0, 1, 2, 0, 2, 3};
  square.doubleSided = {false, false};

  const auto mask = renderer::rasterizeBopSilhouette(square, smallCamera(), glm::dmat4(1));
  EXPECT_EQ(mask.allPixels, 8u);
  EXPECT_EQ(mask.bbox, (std::array<int32_t, 4>{-1, 1, 3, 1}));
  EXPECT_EQ(mask.inFrameMask, (std::vector<uint8_t>{0x70, 0x07}));

  square.indices = {0, 2, 1, 0, 3, 2};
  const auto culled = renderer::rasterizeBopSilhouette(square, smallCamera(), glm::dmat4(1));
  EXPECT_EQ(culled.allPixels, 0u);
  EXPECT_EQ(culled.bbox, (std::array<int32_t, 4>{-1, -1, -1, -1}));
  square.doubleSided = {true, true};
  const auto twoSided = renderer::rasterizeBopSilhouette(square, smallCamera(), glm::dmat4(1));
  EXPECT_EQ(twoSided.inFrameMask, mask.inFrameMask);
  EXPECT_EQ(twoSided.allPixels, mask.allPixels);
}

TEST(BopSilhouette, ClipsTrianglesAtMetricNearAndFarPlanes) {
  renderer::BopGeometryModel model;
  model.positionsMeters = {{-.5, -.5, -.5}, {1, -.5, -2}, {0, 1, -2}};
  model.indices = {0, 1, 2};
  model.doubleSided = {false};
  const auto mask = renderer::rasterizeBopSilhouette(model, smallCamera(), glm::dmat4(1));

  // Exact intersection of the two slanted triangle edges with camera Z=-1.
  renderer::BopGeometryModel clipped;
  clipped.positionsMeters = {{-1. / 3., 0, -1}, {0, -.5, -1}, {1, -.5, -2}, {0, 1, -2}};
  clipped.indices = {0, 1, 2, 0, 2, 3};
  clipped.doubleSided = {false, false};
  const auto expected = renderer::rasterizeBopSilhouette(clipped, smallCamera(), glm::dmat4(1));
  EXPECT_GT(mask.allPixels, 0u);
  EXPECT_EQ(mask.allPixels, expected.allPixels);
  EXPECT_EQ(mask.inFrameMask, expected.inFrameMask);
  EXPECT_EQ(mask.bbox, expected.bbox);

  glm::dmat4 behindFar(1);
  behindFar[3].z = -5;
  EXPECT_EQ(renderer::rasterizeBopSilhouette(model, smallCamera(), behindFar).allPixels, 0u);
}

} // namespace
