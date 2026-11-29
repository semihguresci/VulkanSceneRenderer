#include "Container/renderer/bim/MeasurementRegionClip.h"

#include <glm/geometric.hpp>

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

namespace container::renderer {
namespace {

using Triangle = std::array<glm::dvec3, 3>;

constexpr std::array kSheet{
    Triangle{{{0, 0, 0}, {2, 0, 0}, {2, 3, 0}}},
    Triangle{{{0, 0, 0}, {2, 3, 0}, {0, 3, 0}}},
};

double PreviewArea(std::span<const Triangle> triangles) {
  double sum = 0.0;
  for (const auto &triangle : triangles)
    sum += glm::length(glm::cross(triangle[1] - triangle[0], triangle[2] - triangle[0])) * 0.5;
  return sum;
}

TEST(MeasurementRegionClip, BisectsAnOpenTwoByThreeSheet) {
  const auto frame = MakeMeasurementRegionClipFrame({{0.5, 1.5, 0}, {}, {1, 3, 2}});
  ASSERT_TRUE(frame);
  const auto result = ClipMeasurementRegionSurface(kSheet, *frame);
  EXPECT_NEAR(result.area, 3.0, 1e-12);
  EXPECT_EQ(result.clippedFaceCount, 2u);
  EXPECT_EQ(result.invalidFaceCount, 0u);
  EXPECT_FALSE(result.previewTruncated);
  EXPECT_NEAR(PreviewArea(result.previewTriangles), result.area, 1e-12);
  for (const auto &triangle : result.previewTriangles)
    for (const auto &point : triangle) {
      EXPECT_GE(point.x, 0.0);
      EXPECT_LE(point.x, 1.0);
      EXPECT_EQ(point.z, 0.0);
    }
}

TEST(MeasurementRegionClip, SupportsRotatedAxesAndLargeWorldTranslation) {
  const auto frame = MakeMeasurementRegionClipFrame(
      {{756123123.0, -234567891.0, 87456789.0}, {31, -27, 23}, {1, 3, 2}});
  ASSERT_TRUE(frame);
  auto sheet = kSheet;
  for (auto &triangle : sheet)
    for (auto &point : triangle) point = frame->toWorld(point - glm::dvec3(0.5, 1.5, 0));
  const auto result = ClipMeasurementRegionSurface(sheet, *frame);
  EXPECT_NEAR(result.area, 3.0, 5e-7);
  ASSERT_FALSE(result.previewTriangles.empty());
  EXPECT_NEAR(PreviewArea(result.previewTriangles), result.area, 5e-7);
  for (const auto &triangle : result.previewTriangles)
    for (const auto &point : triangle) {
      const auto local = frame->toLocal(point);
      EXPECT_LE(std::abs(local.x), 0.5 + 5e-7);
      EXPECT_LE(std::abs(local.y), 1.5 + 5e-7);
      EXPECT_NEAR(local.z, 0.0, 5e-7);
    }
}

TEST(MeasurementRegionClip, IncludesARegionCrossedByAWholeTriangleWithOutsideCorners) {
  const auto frame = MakeMeasurementRegionClipFrame({});
  ASSERT_TRUE(frame);
  const std::array<Triangle, 1> faces{Triangle{{{-5, -5, 0}, {5, -5, 0}, {0, 5, 0}}}};
  const auto all = ClipMeasurementRegionSurface(faces, *frame);
  EXPECT_NEAR(all.area, 1.0, 1e-12);
  EXPECT_EQ(all.clippedFaceCount, 1u);
  ASSERT_EQ(all.previewTriangles.size(), 2u);
  const auto limited = ClipMeasurementRegionSurface(faces, *frame, 1);
  EXPECT_EQ(limited.area, all.area);
  EXPECT_EQ(limited.previewTriangles.size(), 1u);
  EXPECT_TRUE(limited.previewTruncated);
  const auto withoutPreview = ClipMeasurementRegionSurface(faces, *frame, 0);
  EXPECT_EQ(withoutPreview.area, all.area);
  EXPECT_TRUE(withoutPreview.previewTriangles.empty());
}

TEST(MeasurementRegionClip, BoundaryOnlyContactHasNoAreaAndRealCoplanarFaceIsIncluded) {
  const auto frame = MakeMeasurementRegionClipFrame({});
  ASSERT_TRUE(frame);
  const std::array faces{
      Triangle{{{0.5, 0, 0}, {0.5, 0.25, 0}, {1, 0, 0}}},
      Triangle{{{0.5, 0.5, 0.5}, {0.75, 1, 1}, {1, 0.75, 1}}},
      Triangle{{{2, 0, 0}, {2, 1, 0}, {2, 0, 1}}},
  };
  const auto none = ClipMeasurementRegionSurface(faces, *frame);
  EXPECT_EQ(none.area, 0.0);
  EXPECT_EQ(none.clippedFaceCount, 0u);
  EXPECT_TRUE(none.previewTriangles.empty());

  const auto triangleAt = [](double x) {
    return std::array<Triangle, 1>{Triangle{{{x, 0, 0}, {x, 0.5, 0}, {x, 0, 0.5}}}};
  };
  EXPECT_NEAR(ClipMeasurementRegionSurface(triangleAt(0.5), *frame).area, 0.125, 1e-12);
  ASSERT_GT(frame->boundaryTolerance.x, 0.0);
  const auto snapped = ClipMeasurementRegionSurface(triangleAt(0.5 + frame->boundaryTolerance.x * 0.5), *frame);
  ASSERT_EQ(snapped.previewTriangles.size(), 1u);
  EXPECT_EQ(snapped.previewTriangles.front().front().x, 0.5);
  EXPECT_NEAR(snapped.area, 0.125, 1e-12);
  EXPECT_EQ(ClipMeasurementRegionSurface(triangleAt(0.5 + 2 * frame->boundaryTolerance.x), *frame).area, 0.0);
}

TEST(MeasurementRegionClip, MeasuresOnlyAuthoredSurfaceOfBisectedBox) {
  constexpr std::array<glm::dvec3, 8> vertices{{
      {0, 0, 0}, {2, 0, 0}, {2, 3, 0}, {0, 3, 0}, {0, 0, 4}, {2, 0, 4}, {2, 3, 4}, {0, 3, 4}}};
  constexpr std::array<std::array<size_t, 3>, 12> faces{{
      {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}, {0, 1, 5}, {0, 5, 4},
      {1, 2, 6}, {1, 6, 5}, {2, 3, 7}, {2, 7, 6}, {3, 0, 4}, {3, 4, 7}}};
  std::array<Triangle, faces.size()> triangles;
  for (size_t i = 0; i < faces.size(); ++i)
    for (size_t j = 0; j < 3; ++j) triangles[i][j] = vertices[faces[i][j]];
  const auto frame = MakeMeasurementRegionClipFrame({{0.5, 1.5, 2}, {}, {1, 3, 4}});
  ASSERT_TRUE(frame);
  const auto result = ClipMeasurementRegionSurface(triangles, *frame);
  EXPECT_NEAR(result.area, 26.0, 1e-12);
  EXPECT_NEAR(PreviewArea(result.previewTriangles), result.area, 1e-12);
  for (const auto &triangle : result.previewTriangles)
    EXPECT_FALSE(triangle[0].x == 1 && triangle[1].x == 1 && triangle[2].x == 1);
}

TEST(MeasurementRegionClip, RejectsInvalidBoxesAndSkipsNonFiniteFaces) {
  auto box = MeasurementRegionBox{};
  box.dimensions.x = 0;
  EXPECT_FALSE(MakeMeasurementRegionClipFrame(box));
  box.dimensions.x = -1;
  EXPECT_FALSE(MakeMeasurementRegionClipFrame(box));
  box = {};
  box.rotationDegrees.y = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(MakeMeasurementRegionClipFrame(box));
  box = {};
  box.center.x = 1e30;
  EXPECT_FALSE(MakeMeasurementRegionClipFrame(box));

  const auto frame = MakeMeasurementRegionClipFrame({{1, 1.5, 0}, {}, {2, 3, 2}});
  ASSERT_TRUE(frame);
  auto sheet = kSheet;
  sheet.back()[0].x = std::numeric_limits<double>::infinity();
  const auto result = ClipMeasurementRegionSurface(sheet, *frame);
  EXPECT_EQ(result.invalidFaceCount, 1u);
  EXPECT_EQ(result.clippedFaceCount, 1u);
  EXPECT_NEAR(result.area, 3.0, 1e-12);
}

TEST(MeasurementRegionClip, AvoidsIntermediateLengthOverflowAndUnderflow) {
  for (const double extent : {1e-150, 1e150}) {
    const auto frame = MakeMeasurementRegionClipFrame({{}, {}, glm::dvec3(extent * 2)});
    ASSERT_TRUE(frame);
    const std::array<Triangle, 1> faces{Triangle{{{0, 0, 0}, {extent, 0, 0}, {0, extent, 0}}}};
    const auto result = ClipMeasurementRegionSurface(faces, *frame);
    EXPECT_EQ(result.invalidFaceCount, 0u);
    EXPECT_NEAR(result.area / (0.5 * extent * extent), 1.0, 1e-12);
  }
}

}  // namespace
}  // namespace container::renderer
