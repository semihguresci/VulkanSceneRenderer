#include "Container/renderer/bim/ViewportMeasurementUnits.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>

namespace container::renderer {
namespace {

TEST(ViewportMeasurementUnits, NumericAndPickedPointsUseTheSameCalibration) {
  const std::array points{MeasurementPointUnits{true, 0.5},
                          MeasurementPointUnits{false, std::nullopt}};
  const auto scale = ResolveMeasurementScale(points, 1.0, std::nullopt);
  ASSERT_EQ(scale.status, MeasurementUnitStatus::Known);
  ASSERT_EQ(scale.metersPerRendererUnit, 0.5);

  const auto result = MeasureViewportDistance({0, 0, 0}, {6, -8, 0},
                                               *scale.metersPerRendererUnit);
  ASSERT_TRUE(result);
  EXPECT_DOUBLE_EQ(result->distance, 5.0);
  EXPECT_DOUBLE_EQ(result->horizontalDistance, 3.0);
  EXPECT_DOUBLE_EQ(result->elevationDelta, -4.0);

  const std::array numeric{MeasurementPointUnits{}, MeasurementPointUnits{}};
  const auto numericScale = ResolveMeasurementScale(numeric, 0.25, std::nullopt);
  EXPECT_EQ(numericScale.status, MeasurementUnitStatus::Known);
  EXPECT_EQ(numericScale.metersPerRendererUnit, 0.25);
}

TEST(ViewportMeasurementUnits, UnknownSourceNeedsValidExplicitDeclaration) {
  const std::array points{MeasurementPointUnits{true, std::nullopt},
                          MeasurementPointUnits{true, 1.0}};
  auto scale = ResolveMeasurementScale(points, 1.0, std::nullopt);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Unknown);
  EXPECT_FALSE(scale.metersPerRendererUnit);

  scale = ResolveMeasurementScale(points, 1.0, 0.0);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Unknown);
  EXPECT_FALSE(scale.metersPerRendererUnit);

  scale = ResolveMeasurementScale(points, 1.0, 0.001);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Declared);
  EXPECT_EQ(scale.metersPerRendererUnit, 0.001);
}

TEST(ViewportMeasurementUnits, InconsistentSourcesNeedSharedCalibration) {
  std::array points{MeasurementPointUnits{true, 1.0},
                    MeasurementPointUnits{true, 0.5}};
  auto scale = ResolveMeasurementScale(points, std::nullopt, std::nullopt);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Incompatible);
  EXPECT_FALSE(scale.metersPerRendererUnit);
  scale = ResolveMeasurementScale(points, std::nullopt, 2.0);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Declared);
  EXPECT_EQ(scale.metersPerRendererUnit, 2.0);

  points.back().metersPerRendererUnit = 1.0000001;
  scale = ResolveMeasurementScale(points, std::nullopt, 2.0);
  EXPECT_EQ(scale.status, MeasurementUnitStatus::Known);
  EXPECT_EQ(scale.metersPerRendererUnit, 1.0);
  std::ranges::reverse(points);
  EXPECT_EQ(ResolveMeasurementScale(points, {}, {}).metersPerRendererUnit,
            scale.metersPerRendererUnit);
}

TEST(ViewportMeasurementUnits, KeepsSmallSpansAtLargeOriginsAndRejectsNonfiniteInput) {
  const glm::dvec3 a{630000.0, 312.0, 5150000.0};
  const glm::dvec3 b = a + glm::dvec3(0.003, 0.004, 0.0);
  const auto result = MeasureViewportDistance(a, b, 2.0);
  ASSERT_TRUE(result);
  EXPECT_NEAR(result->distance, 0.010, 1e-9);
  EXPECT_NEAR(result->horizontalDistance, 0.006, 1e-9);
  EXPECT_NEAR(result->elevationDelta, 0.008, 1e-9);

  const auto zero = MeasureViewportDistance(a, a, 2.0);
  ASSERT_TRUE(zero);
  EXPECT_DOUBLE_EQ(zero->distance, 0.0);
  EXPECT_FALSE(MeasureViewportDistance(a, b, -1.0));
  EXPECT_FALSE(MeasureViewportDistance(a,
      {std::numeric_limits<double>::infinity(), 0, 0}, 1.0));
}

} // namespace
} // namespace container::renderer
