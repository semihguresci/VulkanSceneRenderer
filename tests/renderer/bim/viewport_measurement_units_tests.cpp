#include "Container/renderer/bim/ViewportMeasurementUnits.h"

#include <gtest/gtest.h>
#include <glm/mat4x4.hpp>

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

TEST(ViewportMeasurementUnits, TransformedRulerSeparatesChainFromDirectEndpointSpan) {
  // Nonuniform scale, a quarter turn about project up, and a site placement.
  const glm::dmat4 rendererFromLocal{{0.0, 0.0, -3.0, 0.0},
                                    {0.0, 4.0, 0.0, 0.0},
                                    {2.0, 0.0, 0.0, 0.0},
                                    {260000.0, 150.0, -6160000.0, 1.0}};
  const std::array local{glm::dvec3(0.0, 0.0, 0.0), glm::dvec3(1.0, 0.0, 0.0),
                         glm::dvec3(1.0, 1.0, 0.0)};
  std::array<glm::dvec3, 3> world{};
  std::ranges::transform(local, world.begin(), [&](glm::dvec3 point) {
    return glm::dvec3(rendererFromLocal * glm::dvec4(point, 1.0));
  });

  const auto result = MeasureViewportRuler(world, 1.0);
  ASSERT_TRUE(result);
  ASSERT_EQ(result->segments.size(), 2u);
  EXPECT_DOUBLE_EQ(result->segments[0].distance, 3.0);
  EXPECT_DOUBLE_EQ(result->segments[0].horizontalDistance, 3.0);
  EXPECT_DOUBLE_EQ(result->segments[0].elevationDelta, 0.0);
  EXPECT_DOUBLE_EQ(result->segments[1].distance, 4.0);
  EXPECT_DOUBLE_EQ(result->segments[1].horizontalDistance, 0.0);
  EXPECT_DOUBLE_EQ(result->segments[1].elevationDelta, 4.0);
  EXPECT_DOUBLE_EQ(result->total.distance, 7.0);
  EXPECT_DOUBLE_EQ(result->total.horizontalDistance, 3.0);
  EXPECT_DOUBLE_EQ(result->total.elevationDelta, 4.0);
  EXPECT_DOUBLE_EQ(result->endpointSpan.distance, 5.0);
  EXPECT_DOUBLE_EQ(result->endpointSpan.horizontalDistance, 3.0);
  EXPECT_DOUBLE_EQ(result->endpointSpan.elevationDelta, 4.0);
}

TEST(ViewportMeasurementUnits, IfcMillimetresAndGltfMetresShareCanonicalRulerValues) {
  const std::array ifcCoordinates{glm::dvec3(0.0, 0.0, 0.0), glm::dvec3(3000.0, 0.0, 0.0),
                                 glm::dvec3(3000.0, 0.0, 4000.0)};
  const std::array gltfWorld{glm::dvec3(0.0, 0.0, 0.0), glm::dvec3(3.0, 0.0, 0.0),
                             glm::dvec3(3.0, 4.0, 0.0)};
  const double ifcMetresPerSourceUnit = 0.001;
  const double ifcImportScale = 2.0;
  std::array<glm::dvec3, 3> ifcWorld{};
  std::ranges::transform(ifcCoordinates, ifcWorld.begin(), [&](glm::dvec3 point) {
    // The IFC import normalizes the declared Z-up and millimetre units before
    // applying the user's import scale. Measurement reverses only that scale.
    return glm::dvec3(point.x, point.z, -point.y) * ifcMetresPerSourceUnit * ifcImportScale;
  });
  const std::array ifcPointScales{MeasurementPointUnits{true, 1.0 / ifcImportScale},
                                 MeasurementPointUnits{true, 1.0 / ifcImportScale},
                                 MeasurementPointUnits{true, 1.0 / ifcImportScale}};
  const auto ifcScale = ResolveMeasurementScale(ifcPointScales, {}, {});
  ASSERT_EQ(ifcScale.status, MeasurementUnitStatus::Known);
  ASSERT_TRUE(ifcScale.metersPerRendererUnit);
  const auto ifc = MeasureViewportRuler(ifcWorld, *ifcScale.metersPerRendererUnit);
  const auto gltf = MeasureViewportRuler(gltfWorld, 1.0);
  ASSERT_TRUE(ifc && gltf);
  ASSERT_EQ(ifc->segments.size(), gltf->segments.size());
  for (size_t index = 0; index < ifc->segments.size(); ++index) {
    EXPECT_DOUBLE_EQ(ifc->segments[index].distance, gltf->segments[index].distance);
    EXPECT_DOUBLE_EQ(ifc->segments[index].horizontalDistance, gltf->segments[index].horizontalDistance);
    EXPECT_DOUBLE_EQ(ifc->segments[index].elevationDelta, gltf->segments[index].elevationDelta);
  }
  EXPECT_DOUBLE_EQ(ifc->total.distance, gltf->total.distance);
  EXPECT_DOUBLE_EQ(ifc->endpointSpan.distance, gltf->endpointSpan.distance);
}

TEST(ViewportMeasurementUnits, RulerKeepsZeroSegmentsAndSignsElevationAcrossAChain) {
  const std::array points{glm::dvec3(0.0, 0.0, 0.0), glm::dvec3(3.0, 0.0, 0.0),
                          glm::dvec3(3.0, 0.0, 0.0), glm::dvec3(3.0, 4.0, 0.0),
                          glm::dvec3(3.0, -2.0, 0.0)};
  const auto result = MeasureViewportRuler(points, 1.0);
  ASSERT_TRUE(result);
  ASSERT_EQ(result->segments.size(), 4u);
  EXPECT_DOUBLE_EQ(result->segments[1].distance, 0.0);
  EXPECT_DOUBLE_EQ(result->segments[1].horizontalDistance, 0.0);
  EXPECT_DOUBLE_EQ(result->segments[1].elevationDelta, 0.0);
  EXPECT_DOUBLE_EQ(result->segments[3].elevationDelta, -6.0);
  EXPECT_DOUBLE_EQ(result->total.distance, 13.0);
  EXPECT_DOUBLE_EQ(result->total.elevationDelta, -2.0);
  EXPECT_DOUBLE_EQ(result->endpointSpan.elevationDelta, -2.0);
}

TEST(ViewportMeasurementUnits, RulerRejectsIncompleteInvalidAndOverflowingInputs) {
  const std::array invalid{glm::dvec3(0.0),
                            glm::dvec3(std::numeric_limits<double>::quiet_NaN(), 0.0, 0.0),
                            glm::dvec3(1.0, 1.0, 0.0)};
  const std::array tooLong{glm::dvec3(0.0), glm::dvec3(8.0e307, 0.0, 0.0),
                            glm::dvec3(0.0), glm::dvec3(8.0e307, 0.0, 0.0)};
  EXPECT_FALSE(MeasureViewportRuler({}, 1.0));
  EXPECT_FALSE(MeasureViewportRuler(std::span{invalid}.first(1), 1.0));
  EXPECT_FALSE(MeasureViewportRuler(invalid, 1.0));
  EXPECT_FALSE(MeasureViewportRuler(tooLong, 1.0));
  EXPECT_FALSE(MeasureViewportRuler(tooLong, 0.0));
}

TEST(ViewportMeasurementUnits, DisplayPreferenceKeepsCanonicalMetresAndUncalibratedUnits) {
  const std::array anchors{glm::dvec3(0.0), glm::dvec3(3.0, 4.0, 0.0)};
  const auto ruler = MeasureViewportRuler(anchors, 1.0);
  ASSERT_TRUE(ruler);
  const auto meters = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Meters, true);
  const auto centimeters = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Centimeters, true);
  const auto millimeters = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Millimeters, true);
  EXPECT_STREQ(meters.suffix, "m");
  EXPECT_STREQ(centimeters.suffix, "cm");
  EXPECT_STREQ(millimeters.suffix, "mm");
  EXPECT_DOUBLE_EQ(ruler->total.distance * meters.multiplier, 5.0);
  EXPECT_DOUBLE_EQ(ruler->total.distance * centimeters.multiplier, 500.0);
  EXPECT_DOUBLE_EQ(ruler->total.distance * millimeters.multiplier, 5000.0);
  EXPECT_DOUBLE_EQ(ruler->total.distance, 5.0);

  const auto unknown = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Millimeters, false);
  EXPECT_STREQ(unknown.suffix, "renderer units");
  EXPECT_DOUBLE_EQ(unknown.multiplier, 1.0);
}

TEST(ViewportMeasurementUnits, AreaDisplayAppliesTheSquareOfTheLengthConversion) {
  constexpr double rendererArea = 24.0;
  constexpr double metersPerRendererUnit = 0.5;
  constexpr double squareMeters = rendererArea * metersPerRendererUnit * metersPerRendererUnit;
  const auto meters = GetMeasurementAreaDisplayUnits(MeasurementDisplayUnit::Meters, true);
  const auto centimeters = GetMeasurementAreaDisplayUnits(MeasurementDisplayUnit::Centimeters, true);
  const auto millimeters = GetMeasurementAreaDisplayUnits(MeasurementDisplayUnit::Millimeters, true);
  const auto unknown = GetMeasurementAreaDisplayUnits(MeasurementDisplayUnit::Millimeters, false);
  EXPECT_STREQ(meters.suffix, "m\xC2\xB2");
  EXPECT_STREQ(centimeters.suffix, "cm\xC2\xB2");
  EXPECT_STREQ(millimeters.suffix, "mm\xC2\xB2");
  EXPECT_STREQ(unknown.suffix, "renderer units\xC2\xB2");
  EXPECT_DOUBLE_EQ(squareMeters * meters.multiplier, 6.0);
  EXPECT_DOUBLE_EQ(squareMeters * centimeters.multiplier, 60'000.0);
  EXPECT_DOUBLE_EQ(squareMeters * millimeters.multiplier, 6'000'000.0);
  EXPECT_DOUBLE_EQ(rendererArea * unknown.multiplier, 24.0);
}

TEST(ViewportMeasurementUnits, MaterialVolumeAppliesTheCubeOfTheLengthConversion) {
  constexpr double rendererVolume = 192.0;
  constexpr double metersPerRendererUnit = 0.5;
  constexpr double cubicMeters = rendererVolume * metersPerRendererUnit *
                                 metersPerRendererUnit * metersPerRendererUnit;
  const auto meters = GetMeasurementVolumeDisplayUnits(MeasurementDisplayUnit::Meters, true);
  const auto centimeters = GetMeasurementVolumeDisplayUnits(MeasurementDisplayUnit::Centimeters, true);
  const auto millimeters = GetMeasurementVolumeDisplayUnits(MeasurementDisplayUnit::Millimeters, true);
  const auto unknown = GetMeasurementVolumeDisplayUnits(MeasurementDisplayUnit::Millimeters, false);
  EXPECT_STREQ(meters.suffix, "m\xC2\xB3");
  EXPECT_STREQ(centimeters.suffix, "cm\xC2\xB3");
  EXPECT_STREQ(millimeters.suffix, "mm\xC2\xB3");
  EXPECT_STREQ(unknown.suffix, "renderer units\xC2\xB3");
  EXPECT_DOUBLE_EQ(cubicMeters * meters.multiplier, 24.0);
  EXPECT_DOUBLE_EQ(cubicMeters * centimeters.multiplier, 24'000'000.0);
  EXPECT_DOUBLE_EQ(cubicMeters * millimeters.multiplier, 24'000'000'000.0);
  EXPECT_DOUBLE_EQ(rendererVolume * unknown.multiplier, 192.0);
}

} // namespace
} // namespace container::renderer
