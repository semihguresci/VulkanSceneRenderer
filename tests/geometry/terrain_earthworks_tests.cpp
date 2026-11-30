#include "Container/geometry/TerrainEarthworks.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace container::geometry {
namespace {

struct Raster {
  uint32_t width, height;
  std::array<double, 6> transform;
  std::vector<double> heights;
  std::vector<uint8_t> mask;

  Raster(uint32_t columns, uint32_t rows, double heightValue,
         std::array<double, 6> affine = {0.0, 1.0, 0.0, 0.0, 0.0, 1.0})
      : width(columns), height(rows), transform(affine), heights(static_cast<size_t>(columns) * rows, heightValue) {}

  template<class Elevation>
  void sample(Elevation elevation) {
    for (uint32_t row = 0; row < height; ++row) {
      for (uint32_t column = 0; column < width; ++column) {
        heights[static_cast<size_t>(row) * width + column] = elevation(
            transform[0] + transform[1] * column + transform[2] * row,
            transform[3] + transform[4] * column + transform[5] * row);
      }
    }
  }

  [[nodiscard]] TerrainEarthworksSurface surface(double scale = 1.0, double verticalShift = 0.0) const {
    return {{width, height, transform, heights, mask}, scale, verticalShift};
  }
};

[[nodiscard]] TerrainEarthworksSettings Rectangle(double east, double north) {
  return {{{0.0, 0.0}, {east, 0.0}, {east, north}, {0.0, north}}, 1.0, 0.0};
}

constexpr double kTolerance = 1e-9;

TEST(TerrainEarthworksTests, IntegratesFlatCutAndReversesTheSignWhenSwapped) {
  const Raster original(21, 11, 80.0);
  const Raster changed(21, 11, 79.5);
  auto settings = Rectangle(20.0, 10.0);
  settings.cellSizeMetres = 3.0;
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(original.surface(), changed.surface(), settings, result, error)) << error;
  EXPECT_EQ(result.width, 7u);
  EXPECT_EQ(result.height, 4u);
  EXPECT_NEAR(result.totals.boundaryAreaSquareMetres, 200.0, kTolerance);
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 200.0, kTolerance);
  EXPECT_NEAR(result.totals.unknownAreaSquareMetres, 0.0, kTolerance);
  EXPECT_NEAR(result.totals.cutCubicMetres, 100.0, kTolerance);
  EXPECT_NEAR(result.totals.fillCubicMetres, 0.0, kTolerance);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, -0.5, kTolerance);
  EXPECT_NEAR(result.cells.back().boundaryAreaSquareMetres, 2.0, kTolerance);
  EXPECT_NEAR(result.cells.back().cutCubicMetres, 1.0, kTolerance);

  ASSERT_TRUE(AnalyzeTerrainEarthworks(changed.surface(), original.surface(), settings, result, error)) << error;
  EXPECT_NEAR(result.totals.cutCubicMetres, 0.0, kTolerance);
  EXPECT_NEAR(result.totals.fillCubicMetres, 100.0, kTolerance);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, 0.5, kTolerance);

  settings.toleranceMetres = 0.5;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(changed.surface(), original.surface(), settings, result, error)) << error;
  EXPECT_DOUBLE_EQ(result.totals.fillCubicMetres, 0.0);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, 0.5, kTolerance);

  settings.toleranceMetres = std::nextafter(0.5, 0.0);
  ASSERT_TRUE(AnalyzeTerrainEarthworks(changed.surface(), original.surface(), settings, result, error)) << error;
  EXPECT_NEAR(result.totals.fillCubicMetres, 100.0, kTolerance);
}

TEST(TerrainEarthworksTests, SeparatesCutAndFillWithinOneCellAndUsesAnInclusiveTolerance) {
  const Raster existing(2, 2, 0.0, {0.0, 20.0, 0.0, 0.0, 0.0, 10.0});
  Raster proposed = existing;
  proposed.sample([](double x, double) { return x / 10.0 - 1.0; });
  auto settings = Rectangle(20.0, 10.0);
  settings.cellSizeMetres = 20.0;
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), proposed.surface(), settings, result, error)) << error;
  ASSERT_EQ(result.cells.size(), 1u);
  EXPECT_NEAR(result.cells.front().cutCubicMetres, 50.0, kTolerance);
  EXPECT_NEAR(result.cells.front().fillCubicMetres, 50.0, kTolerance);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, 0.0, kTolerance);

  settings.toleranceMetres = 0.5;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), proposed.surface(), settings, result, error)) << error;
  EXPECT_NEAR(result.totals.cutCubicMetres, 37.5, kTolerance);
  EXPECT_NEAR(result.totals.fillCubicMetres, 37.5, kTolerance);
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 200.0, kTolerance);
}

TEST(TerrainEarthworksTests, ClipsReversedConcaveBoundaryToPartialCellsAtProjectedCoordinates) {
  constexpr double east = 520345.0, north = 5789001.0;
  const Raster existing(7, 7, 5.0, {east, 1.0, 0.0, north + 6.0, 0.0, -1.0});
  const Raster proposed(7, 7, 4.0, existing.transform);
  TerrainEarthworksSettings settings{{{east, north}, {east + 6.0, north}, {east + 6.0, north + 2.0},
      {east + 2.0, north + 2.0}, {east + 2.0, north + 6.0}, {east, north + 6.0}}, 4.0, 0.0};
  std::reverse(settings.boundaryMetres.begin(), settings.boundaryMetres.end());
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), proposed.surface(), settings, result, error)) << error;
  ASSERT_EQ(result.cells.size(), 4u);
  EXPECT_DOUBLE_EQ(result.originMetres[0], east);
  EXPECT_DOUBLE_EQ(result.originMetres[1], north);
  EXPECT_NEAR(result.cells[0].coveredAreaSquareMetres, 12.0, kTolerance);
  EXPECT_NEAR(result.cells[1].coveredAreaSquareMetres, 4.0, kTolerance);
  EXPECT_NEAR(result.cells[2].coveredAreaSquareMetres, 4.0, kTolerance);
  EXPECT_NEAR(result.cells[3].boundaryAreaSquareMetres, 0.0, kTolerance);
  EXPECT_NEAR(result.totals.boundaryAreaSquareMetres, 20.0, kTolerance);
  EXPECT_NEAR(result.totals.cutCubicMetres, 20.0, kTolerance);
}

TEST(TerrainEarthworksTests, NoDataHoleAndExteriorStayUnknownAtEveryReportResolution) {
  Raster existing(5, 5, 3.0);
  existing.mask.assign(existing.heights.size(), 1u);
  existing.mask[12] = 0u;
  const Raster proposed(5, 5, 4.0);
  auto settings = Rectangle(5.0, 4.0);
  TerrainEarthworksResult result;
  std::string error;
  for (double spacing : {0.5, 1.0, 1.9, 5.0}) {
    settings.cellSizeMetres = spacing;
    ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), proposed.surface(), settings, result, error)) << error;
    EXPECT_NEAR(result.totals.boundaryAreaSquareMetres, 20.0, kTolerance);
    EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 12.0, kTolerance);
    EXPECT_NEAR(result.totals.unknownAreaSquareMetres, 8.0, kTolerance);
    EXPECT_NEAR(result.totals.cutCubicMetres, 0.0, kTolerance);
    EXPECT_NEAR(result.totals.fillCubicMetres, 12.0, kTolerance);
  }
}

TEST(TerrainEarthworksTests, IntersectsShiftedRasterFootprintsAndConvertsVerticalUnits) {
  const Raster original(6, 6, 11.0);
  const Raster changed(5, 4, 20.0, {0.5, 1.0, 0.0, 1.5, 0.0, 1.0});
  const auto settings = Rectangle(5.0, 5.0);
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(original.surface(), changed.surface(0.5, 3.0), settings, result, error))
      << error;
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 12.0, kTolerance);
  EXPECT_NEAR(result.totals.unknownAreaSquareMetres, 13.0, kTolerance);
  EXPECT_NEAR(result.totals.fillCubicMetres, 24.0, kTolerance);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, 2.0, kTolerance);
}

TEST(TerrainEarthworksTests, UsesTheDiagonalOfTheOriginalTerrainTriangles) {
  const Raster original(2, 2, 0.0);
  Raster changed = original;
  changed.heights.back() = 1.0;
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(original.surface(), changed.surface(), Rectangle(1.0, 1.0), result, error))
      << error;
  EXPECT_NEAR(result.totals.fillCubicMetres, 1.0 / 3.0, kTolerance);
  EXPECT_NEAR(result.totals.meanDifferenceMetres, 1.0 / 3.0, kTolerance);
}

TEST(TerrainEarthworksTests, ResamplesSlopedShearedTerrainsWithDifferentPixelOrientations) {
  Raster existing(8, 8, 0.0, {-2.0, 1.0, 0.12, 6.0, 0.15, -1.1});
  Raster proposed(12, 12, 0.0, {-2.0, 0.7, -0.15, -2.0, 0.08, 0.66});
  existing.sample([](double east, double north) { return 851.0 + east - north * 2.0; });
  proposed.sample([](double east, double north) { return 851.25 + east - north * 2.0; });
  auto settings = Rectangle(3.0, 3.0);
  settings.cellSizeMetres = 1.3;
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), proposed.surface(), settings, result, error)) << error;
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 9.0, kTolerance);
  EXPECT_NEAR(result.totals.unknownAreaSquareMetres, 0.0, kTolerance);
  EXPECT_NEAR(result.totals.fillCubicMetres, 2.25, kTolerance);
}

TEST(TerrainEarthworksTests, RejectsBadInputsAndLeavesThePriorResultIntactOnCancellation) {
  const Raster existing(2, 2, 0.0);
  auto settings = Rectangle(1.0, 1.0);
  TerrainEarthworksResult result;
  std::string error;
  ASSERT_TRUE(AnalyzeTerrainEarthworks(existing.surface(), existing.surface(), settings, result, error)) << error;

  std::stop_source stop;
  stop.request_stop();
  EXPECT_FALSE(AnalyzeTerrainEarthworks(existing.surface(), existing.surface(), settings, result, error,
                                       stop.get_token()));
  EXPECT_NE(error.find("cancelled"), std::string::npos);
  EXPECT_EQ(result.width, 1u);
  EXPECT_EQ(result.height, 1u);
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 1.0, kTolerance);

  std::swap(settings.boundaryMetres[2], settings.boundaryMetres[3]);
  EXPECT_FALSE(AnalyzeTerrainEarthworks(existing.surface(), existing.surface(), settings, result, error));
  EXPECT_NE(error.find("crossing"), std::string::npos);

  settings = Rectangle(100.0, 100.0);
  settings.cellSizeMetres = 0.1;
  EXPECT_FALSE(AnalyzeTerrainEarthworks(existing.surface(), existing.surface(), settings, result, error));
  EXPECT_NE(error.find("grid exceeds"), std::string::npos);
  EXPECT_NEAR(result.totals.coveredAreaSquareMetres, 1.0, kTolerance);

  settings = Rectangle(1.0, 1.0);
  auto badSurface = existing.surface();
  badSurface.metresPerElevationUnit = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(AnalyzeTerrainEarthworks(existing.surface(), badSurface, settings, result, error));
  EXPECT_NE(error.find("scale"), std::string::npos);
}

} // namespace
} // namespace container::geometry
