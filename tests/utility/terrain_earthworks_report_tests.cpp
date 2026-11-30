#include "Container/utility/TerrainEarthworksReport.h"

#include "Container/geometry/TerrainEarthworks.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

void WriteText(const fs::path& path, std::string_view value) {
  std::ofstream output(path, std::ios::binary);
  output.write(value.data(), static_cast<std::streamsize>(value.size()));
  ASSERT_TRUE(output);
}

std::string ReadText(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

class TerrainEarthworksReportTests : public testing::Test {
 protected:
  void SetUp() override {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    temporary = fs::temp_directory_path() / ("vsr-earthworks-" + std::to_string(nonce));
    ownsTemporary = fs::create_directory(temporary);
    ASSERT_TRUE(ownsTemporary);
    ASSERT_TRUE(fs::create_directory(temporary / "terrain"));
    ASSERT_TRUE(fs::create_directory(temporary / "review"));
    report = temporary / "review" / "comparison.JSON";

    existing.layer = {.key = "survey", .name = "Existing terrain", .kind = SiteLayerKind::Terrain,
        .path = temporary / "terrain" / pathFromUtf8("existing-\xc3\xa9.tif"),
        .fingerprint = {std::string(64, 'a'), 412}, .horizontalReference = "EPSG:25832",
        .verticalReference = "Site datum", .terrain = SiteTerrainSettings{
            .window = {2, 1, 5, 5}, .metresPerElevationUnit = 0.3048,
            .raster = SiteTerrainRasterMetadata{.width = 9, .height = 9, .tileWidth = 16, .tileHeight = 16,
                .projectedFromSample = {449998, 1, 0, 5400004, 0, -1}, .pixelIsPoint = true,
                .hasNoData = true, .noData = -9999}}};
    existing.cropPixelCenterTransformMetres = {450000, 1, 0, 5400003, 0, -1};
    proposed = existing;
    proposed.layer.key = "design";
    proposed.layer.name = "Proposed grade";
    proposed.layer.path = temporary / "terrain" / "proposed.tif";
    proposed.layer.fingerprint = {std::string(64, 'b'), 448};
    proposed.layer.verticalReference = "Design datum";
    proposed.layer.terrain->metresPerElevationUnit = 1.0;
    proposed.layer.heightConversion = SiteVerticalConversion{0.25, "Surveyed benchmark shift"};
    WriteText(existing.layer.path, "this represents the existing source");
    WriteText(proposed.layer.path, "this represents the proposed source");

    result = {.settings = {.boundaryMetres = {{450000, 5400000}, {450004, 5400000}, {450004, 5400002},
                                             {450000, 5400002}},
                          .cellSizeMetres = 2.0, .toleranceMetres = 0.02},
        .originMetres = {450000, 5400000}, .width = 2, .height = 1,
        .cells = {{.boundaryAreaSquareMetres = 4.0, .coveredAreaSquareMetres = 4.0, .cutCubicMetres = 2.0,
                   .meanDifferenceMetres = -0.5},
                  {.boundaryAreaSquareMetres = 4.0, .unknownAreaSquareMetres = 4.0}},
        .totals = {.boundaryAreaSquareMetres = 8.0, .coveredAreaSquareMetres = 4.0, .unknownAreaSquareMetres = 4.0,
                   .cutCubicMetres = 2.0, .meanDifferenceMetres = -0.5}};
  }

  void TearDown() override {
    std::error_code error;
    if (ownsTemporary) fs::remove_all(temporary, error);
  }

  const SiteFrame frame{.horizontalReference = "EPSG:25832", .verticalReference = "Site datum",
                        .originMetres = {450000, 5400000, 75}, .projectXAngleDegrees = 12};
  EarthworksSource existing, proposed;
  geometry::TerrainEarthworksResult result;
  fs::path temporary, report;
  bool ownsTemporary{};
};

TEST_F(TerrainEarthworksReportTests, RecordsOrderedTerrainProvenanceSettingsAndSignedCellData) {
  SaveTerrainEarthworksReport(report, result, frame, existing, proposed);
  const auto saved = Json::parse(ReadText(report));
  EXPECT_EQ(saved.at("format"), "VulkanSceneRendererTerrainEarthworks");
  EXPECT_EQ(saved.at("version"), 1);
  EXPECT_EQ(saved.at("siteFrame").at("horizontalReference"), frame.horizontalReference);
  EXPECT_EQ(saved.at("siteFrame").at("verticalReference"), frame.verticalReference);
  const auto& sources = saved.at("sources");
  const auto& before = sources.at("existing");
  const auto& after = sources.at("proposed");
  EXPECT_EQ(before.at("layerKey"), existing.layer.key);
  EXPECT_EQ(after.at("layerKey"), proposed.layer.key);
  EXPECT_EQ(before.at("path"), "../terrain/existing-\xc3\xa9.tif");
  EXPECT_EQ(before.at("cropFingerprint"),
      (Json{{"sha256", existing.layer.fingerprint.digest}, {"scope", "VSR GeoTIFF crop 1"}, {"sourceFileByteSize", 412}}));
  EXPECT_EQ(after.at("cropFingerprint").at("sha256"), proposed.layer.fingerprint.digest);
  EXPECT_EQ(before.at("elevationMetresPerUnit"), 0.3048);
  EXPECT_EQ(after.at("elevationMetresPerUnit"), 1.0);
  EXPECT_EQ(after.at("heightOffsetToSiteDatumMetres"), 0.25);
  EXPECT_EQ(after.at("heightConversionMethod"), "Surveyed benchmark shift");
  EXPECT_EQ(before.at("window"), (Json{{"x", 2}, {"y", 1}, {"width", 5}, {"height", 5}}));
  EXPECT_EQ(before.at("raster").at("noData"), -9999);
  EXPECT_EQ(before.at("cropPixelCenterTransformMetres"), Json(existing.cropPixelCenterTransformMetres));
  EXPECT_EQ(saved.at("settings").at("toleranceMetres"), 0.02);
  EXPECT_EQ(saved.at("settings").at("cellSizeMetres"), 2.0);
  EXPECT_EQ(saved.at("settings").at("boundaryEastNorthMetres"), Json(result.settings.boundaryMetres));
  EXPECT_EQ(saved.at("grid").at("originEastNorthMetres"), Json(result.originMetres));
  const auto& totals = saved.at("totals");
  EXPECT_EQ(totals.at("boundaryAreaSquareMetres"), 8.0);
  EXPECT_EQ(totals.at("coveredAreaSquareMetres"), 4.0);
  EXPECT_EQ(totals.at("unknownAreaSquareMetres"), 4.0);
  EXPECT_EQ(totals.at("cutCubicMetres"), 2.0);
  EXPECT_EQ(totals.at("fillCubicMetres"), 0.0);
  EXPECT_EQ(totals.at("netCubicMetres"), -2.0);
  const auto& cells = saved.at("cells");
  ASSERT_EQ(cells.size(), 2u);
  EXPECT_EQ(cells[0].at("meanDifferenceMetres"), -0.5);
  EXPECT_EQ(cells[1].at("coveredAreaSquareMetres"), 0.0);
  EXPECT_EQ(cells[1].at("unknownAreaSquareMetres"), 4.0);
  EXPECT_TRUE(cells[1].at("meanDifferenceMetres").is_null());
}

TEST_F(TerrainEarthworksReportTests, KeepsExistingOutputWhenCancelledOrLaterGridDataIsInvalid) {
  SaveTerrainEarthworksReport(report, result, frame, existing, proposed);
  const auto before = ReadText(report);
  ASSERT_FALSE(before.empty());

  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_THROW(SaveTerrainEarthworksReport(report, result, frame, existing, proposed, cancelled.get_token()),
               ModelImportCancelled);
  EXPECT_EQ(ReadText(report), before);

  // Ensure the writer flushes at least one buffer before hitting an invalid cell.
  const auto cell = result.cells.front();
  result.width = 1024;
  result.cells.resize(result.width, cell);
  result.cells.back().cutCubicMetres = std::numeric_limits<double>::infinity();
  EXPECT_THROW(SaveTerrainEarthworksReport(report, result, frame, existing, proposed), std::invalid_argument);
  EXPECT_EQ(ReadText(report), before);
  EXPECT_EQ(std::distance(fs::directory_iterator(report.parent_path()), fs::directory_iterator()), 1);
}

TEST_F(TerrainEarthworksReportTests, RejectsAliasesOfBothGroundInputs) {
  for (const auto& input : {existing.layer.path, proposed.layer.path}) {
    std::error_code error;
    fs::create_hard_link(input, report, error);
    if (error) GTEST_SKIP() << "Cannot create a file alias in the test directory: " << error.message();
    const auto before = ReadText(input);
    EXPECT_THROW(SaveTerrainEarthworksReport(report, result, frame, existing, proposed), std::invalid_argument);
    EXPECT_EQ(ReadText(input), before);
    ASSERT_TRUE(fs::remove(report));
  }
}

} // namespace
} // namespace container::util
