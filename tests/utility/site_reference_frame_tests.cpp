#include "Container/utility/SiteReferenceFrame.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

const SiteFrame kSite{
    .horizontalReference = "EPSG:25832",
    .verticalReference = "DHHN2016",
    .originMetres = {512345.000023, 5789012.000045, 72.25},
    .projectXAngleDegrees = 30.0,
};

[[nodiscard]] SiteLayer Layer(const SiteFrame& frame = kSite, double scale = 1.0,
                              SiteAxisOrder order = SiteAxisOrder::EastingNorthingHeight) {
  SiteLayer layer{
      .key = "survey",
      .path = "survey.csv",
      .fingerprint = {std::string(64, 'a'), 25},
      .horizontalReference = " epsg : 25832 ",
      .verticalReference = "DHHN2016",
      .axisOrder = order,
      .metresPerUnit = scale,
  };
  layer.projectFromSource = BuildSiteLayerTransform(frame, layer);
  return layer;
}

[[nodiscard]] SitePoint Evaluate(const SiteMatrix& matrix, SitePoint raw) {
  SitePoint result{};
  for (std::size_t axis = 0; axis < result.size(); ++axis) {
    result[axis] = std::fma(matrix[axis], raw[0],
        std::fma(matrix[4 + axis], raw[1], std::fma(matrix[8 + axis], raw[2], matrix[12 + axis])));
  }
  return result;
}

TEST(SiteReferenceFrameTests, RoundTripsLargeProjectedOriginAndUsesRendererAxes) {
  const SitePoint source{12.54321, 4.56, -7.89101};
  const auto site = SiteCoordinates(kSite, source);
  ASSERT_GT(site[0], 500000);
  ASSERT_GT(site[1], 5000000);
  EXPECT_DOUBLE_EQ(site[2], 76.81);
  const auto restored = ProjectCoordinates(kSite, site);
  for (std::size_t axis = 0; axis < source.size(); ++axis)
    EXPECT_NEAR(restored[axis], source[axis], 1e-9);

  auto cardinal = kSite;
  cardinal.projectXAngleDegrees = 450.0;
  const auto exact = SiteCoordinates(cardinal, {4.0, 3.0, 2.0});
  EXPECT_DOUBLE_EQ(exact[0], cardinal.originMetres[0] + 2.0);
  EXPECT_DOUBLE_EQ(exact[1], cardinal.originMetres[1] + 4.0);
  EXPECT_DOUBLE_EQ(exact[2], cardinal.originMetres[2] + 3.0);
}

TEST(SiteReferenceFrameTests, DerivesDoublePlacementFromRawUnitsAndBothAxisOrders) {
  const double east = kSite.originMetres[0] + 3.0;
  const double north = kSite.originMetres[1] + 4.0;
  const double height = kSite.originMetres[2] + 6.0;
  const auto metre = Layer();
  const auto millimetre = Layer(kSite, 0.001, SiteAxisOrder::NorthingEastingHeight);

  const auto first = Evaluate(metre.projectFromSource, {east, north, height});
  const auto second = Evaluate(millimetre.projectFromSource, {north * 1000, east * 1000, height * 1000});
  const SitePoint analytic{1.5 * std::sqrt(3.0) + 2.0, 6.0, 1.5 - 2.0 * std::sqrt(3.0)};
  for (std::size_t axis = 0; axis < analytic.size(); ++axis) {
    EXPECT_NEAR(first[axis], analytic[axis], 2e-9);
    EXPECT_NEAR(second[axis], analytic[axis], 2e-9);
  }
}

TEST(SiteReferenceFrameTests, ReportsSeparateSignedControlResiduals) {
  const SitePoint project{2.0, 4.0, 8.0};
  const auto tie = SiteCoordinates(kSite, project);
  const auto layer = Layer(kSite, 0.001, SiteAxisOrder::NorthingEastingHeight);
  const SitePoint observed{(tie[1] - 0.16) * 1000, (tie[0] + 0.12) * 1000, (tie[2] - 0.06) * 1000};
  const auto result = CompareSitePoint(kSite, layer, project, observed, " dhhn2016 ");
  EXPECT_NEAR(result.deltaEastMetres, 0.12, 2e-9);
  EXPECT_NEAR(result.deltaNorthMetres, -0.16, 2e-9);
  EXPECT_NEAR(result.horizontalMetres, 0.20, 2e-9);
  ASSERT_TRUE(result.verticalMetres);
  EXPECT_NEAR(*result.verticalMetres, -0.06, 1e-12);
  EXPECT_TRUE(result.verticalDiagnostic.empty());
}

TEST(SiteReferenceFrameTests, RequiresQualifiedHeightReferenceEvenWithAnOffset) {
  auto layer = Layer();
  layer.verticalReference = "LOCAL SURVEY";
  const SitePoint project{1.0, 5.0, 2.0};
  auto observed = SiteCoordinates(kSite, project);
  observed[2] -= 1.25;
  const auto unconverted = CompareSitePoint(kSite, layer, project, observed, kSite.verticalReference);
  EXPECT_FALSE(unconverted.verticalMetres);
  EXPECT_NEAR(unconverted.horizontalMetres, 0.0, 1e-9);

  layer.heightConversion = SiteVerticalConversion{1.5, "Measured offset from site benchmark A"};
  const auto converted = CompareSitePoint(kSite, layer, project, observed, kSite.verticalReference);
  ASSERT_TRUE(converted.verticalMetres);
  EXPECT_DOUBLE_EQ(*converted.verticalMetres, 0.25);
  EXPECT_EQ(converted.verticalDiagnostic, layer.heightConversion->method);
  const auto placed = Evaluate(BuildSiteLayerTransform(kSite, layer), observed);
  EXPECT_DOUBLE_EQ(placed[1], 5.25);

  EXPECT_FALSE(CompareSitePoint(kSite, layer, project, observed, "").verticalMetres);
  EXPECT_FALSE(CompareSitePoint(kSite, layer, project, observed, "OTHER DATUM").verticalMetres);
  layer.verticalReference = "Unknown";
  EXPECT_FALSE(CompareSitePoint(kSite, layer, project, observed, kSite.verticalReference).verticalMetres);
  EXPECT_DOUBLE_EQ(BuildSiteLayerTransform(kSite, layer)[13], -kSite.originMetres[2]);
  auto unknownSite = kSite;
  unknownSite.verticalReference.clear();
  EXPECT_FALSE(CompareSitePoint(unknownSite, layer, project, observed, kSite.verticalReference).verticalMetres);
}

TEST(SiteReferenceFrameTests, RejectsOtherHorizontalReferencesAndNonFiniteInputs) {
  auto layer = Layer();
  layer.horizontalReference = "EPSG:25833";
  EXPECT_THROW((void)BuildSiteLayerTransform(kSite, layer), std::invalid_argument);
  EXPECT_THROW((void)CompareSitePoint(kSite, layer, {}, {}, kSite.verticalReference), std::invalid_argument);
  layer = Layer();
  layer.heightConversion = SiteVerticalConversion{2.0, ""};
  EXPECT_THROW((void)BuildSiteLayerTransform(kSite, layer), std::invalid_argument);
  auto invalidSite = kSite;
  invalidSite.projectXAngleDegrees = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW((void)SiteCoordinates(invalidSite, {}), std::invalid_argument);
  EXPECT_THROW((void)ProjectCoordinates(kSite, {0, 0, std::numeric_limits<double>::infinity()}),
               std::invalid_argument);
  EXPECT_FALSE(CompatibleSiteHeights("UNKNOWN", "unknown"));
  EXPECT_FALSE(CompatibleSiteHeights("n/a", "none"));
  EXPECT_FALSE(CompatibleSiteHeights("WKT", "WKT"));
  EXPECT_TRUE(CompatibleSiteHeights(" epsg 5703 ", "EPSG:5703"));
  EXPECT_EQ(NormalizeSiteReference("epsg\t:\t00025832"), "EPSG:25832");
  EXPECT_TRUE(NormalizeSiteReference("EPSG:0").empty());
  EXPECT_TRUE(NormalizeSiteReference("EPSG:25832.").empty());
}

TEST(SiteReferenceFrameTests, RejectsStaleMatrixReceiptsAndUnusableControlNumbers) {
  auto layer = Layer(kSite, 2.0);
  auto raw = SiteCoordinates(kSite, {1.0, 2.0, 3.0});
  for (auto& value : raw) value *= 0.5;
  SiteWorkspace site{.frame = kSite, .layers = {layer}, .checks = {
      {.name = "Grid check", .layerKey = layer.key, .layerFingerprint = layer.fingerprint,
       .projectMetres = {1.0, 2.0, 3.0}, .layerCoordinates = raw},
  }};
  EXPECT_NO_THROW(ValidateSiteWorkspace(site));

  auto altered = site;
  altered.layers[0].projectFromSource[12] += 1e-4;
  EXPECT_THROW(ValidateSiteWorkspace(altered), std::invalid_argument);

  altered = site;
  altered.checks[0].layerCoordinates[0] = std::numeric_limits<double>::max();
  EXPECT_THROW(ValidateSiteWorkspace(altered), std::invalid_argument);

  altered = site;
  altered.checks[0].ifcSourceKey = "architecture";
  altered.checks[0].ifcFingerprint = ContentFingerprint{std::string(64, 'c'), 40};
  EXPECT_THROW(ValidateSiteWorkspace(altered), std::invalid_argument);
  altered.checks[0].ifcProjectFromSourceMetres =
      SiteMatrix{0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 400.001, 0, 20.23, 1};
  EXPECT_NO_THROW(ValidateSiteWorkspace(altered));
  (*altered.checks[0].ifcProjectFromSourceMetres)[5] = 2.0;
  EXPECT_THROW(ValidateSiteWorkspace(altered), std::invalid_argument);
}

} // namespace
} // namespace container::util
