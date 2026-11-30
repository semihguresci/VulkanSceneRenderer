#include "Container/utility/SiteGeologyData.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

const auto kFixture = fs::path(CONTAINER_SOURCE_DIR) / "tests/fixtures/site-geology/entrance-geology.vsrgeology";

class SiteGeologyDataTests : public testing::Test {
 protected:
  void SetUp() override {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    directory = fs::temp_directory_path() / ("vsr-geology-" + std::to_string(nonce));
    created = fs::create_directory(directory);
    ASSERT_TRUE(created);
    path = directory / "geology.VSRGEOLOGY";
    std::ifstream fixture(kFixture, std::ios::binary);
    ASSERT_TRUE(fixture);
    fixture >> json;
  }

  void TearDown() override {
    if (created) {
      std::error_code error;
      fs::remove_all(directory, error);
    }
  }

  void Write(std::string_view content) {
    std::ofstream file(path, std::ios::binary);
    file << content;
    ASSERT_TRUE(file);
  }

  SiteGeologyData Read() {
    Write(json.dump());
    return LoadSiteGeologyData(path);
  }

  fs::path directory, path;
  Json json;
  bool created{};
};

TEST_F(SiteGeologyDataTests, LoadsFixtureWithAnIndependentSurfaceAndExactSourceFingerprint) {
  const auto data = LoadSiteGeologyData(kFixture);
  EXPECT_EQ(data.path, kFixture.lexically_normal());
  EXPECT_EQ(data.fingerprint, FingerprintFileContent(kFixture));
  EXPECT_EQ(data.horizontalReference, "EPSG:25832");
  EXPECT_EQ(data.verticalReference, "EPSG:5783");
  ASSERT_EQ(data.boreholes.size(), 3u);
  const auto& first = data.boreholes[0];
  EXPECT_EQ(first.id, "BH-01");
  EXPECT_TRUE(first.vertical);
  EXPECT_EQ(first.collarMetres, (SitePoint{450030, 5409984.75, 34.5}));
  EXPECT_EQ(first.totalDepthMetres, 5.0);
  EXPECT_DOUBLE_EQ(first.loggedDepthMetres, 5.0);
  EXPECT_EQ(first.source.reference, "Synthetic entrance borehole log BH-01");
  EXPECT_EQ(first.source.verticalUncertaintyMetres, 0.05);
  ASSERT_EQ(first.intervals.size(), 2u);
  EXPECT_EQ(first.intervals[0].sourceRow, 1u);
  EXPECT_DOUBLE_EQ(first.intervals[0].fromDepthMetres, 0.0);
  EXPECT_DOUBLE_EQ(first.intervals[0].toDepthMetres, 1.25);
  EXPECT_DOUBLE_EQ(first.intervals[1].fromDepthMetres, 2.0);
  EXPECT_DOUBLE_EQ(first.intervals[1].toDepthMetres, 4.5);
  EXPECT_FALSE(data.boreholes[1].totalDepthMetres);
  EXPECT_DOUBLE_EQ(data.boreholes[1].loggedDepthMetres, 5.25);
  EXPECT_FALSE(data.boreholes[2].vertical);
  EXPECT_EQ(data.boreholes[2].id, "BH-03D");
  ASSERT_EQ(data.diagnostics.size(), 1u);
  EXPECT_EQ(data.diagnostics[0].record, "Borehole BH-03D");
  EXPECT_NE(data.diagnostics[0].message.find("unsupported"), std::string::npos);
  ASSERT_EQ(data.surfaces.size(), 1u);
  const auto& surface = data.surfaces.front();
  EXPECT_EQ(surface.id, "SURF-01");
  EXPECT_EQ(surface.source.scaleDenominator, 250.0);
  EXPECT_EQ(surface.source.verticalUncertaintyMetres, 0.35);
  EXPECT_EQ(surface.verticesMetres[2], (SitePoint{450046, 5409987, 32.6}));
  EXPECT_EQ(surface.triangles, (std::vector<std::array<uint32_t, 3>>{{0, 1, 2}, {0, 2, 3}}));
}

TEST_F(SiteGeologyDataTests, ConvertsHorizontalElevationAndDepthUnitsSeparately) {
  json["horizontalReference"] = " epsg : 25832 ";
  json["verticalReference"] = " site datum A ";
  json["horizontalMetresPerUnit"] = 0.5;
  json["elevationMetresPerUnit"] = 0.25;
  json["depthMetresPerUnit"] = 0.125;
  const auto data = Read();
  EXPECT_EQ(data.fingerprint, FingerprintFileContent(path));
  EXPECT_NE(data.fingerprint, FingerprintFileContent(kFixture));
  EXPECT_EQ(data.horizontalReference, "EPSG:25832");
  EXPECT_EQ(data.verticalReference, "SITE DATUM A");
  EXPECT_DOUBLE_EQ(data.horizontalMetresPerUnit, 0.5);
  EXPECT_DOUBLE_EQ(data.elevationMetresPerUnit, 0.25);
  EXPECT_DOUBLE_EQ(data.depthMetresPerUnit, 0.125);
  ASSERT_EQ(data.boreholes.size(), 3u);
  EXPECT_EQ(data.boreholes[0].collarMetres, (SitePoint{225015, 2704992.375, 8.625}));
  EXPECT_EQ(data.boreholes[0].totalDepthMetres, 0.625);
  ASSERT_EQ(data.boreholes[0].intervals.size(), 2u);
  EXPECT_DOUBLE_EQ(data.boreholes[0].intervals[1].fromDepthMetres, 0.25);
  EXPECT_DOUBLE_EQ(data.boreholes[0].intervals[1].toDepthMetres, 0.5625);
  ASSERT_EQ(data.surfaces.size(), 1u);
  EXPECT_EQ(data.surfaces.front().verticesMetres[0], (SitePoint{225012, 2704991, 7.875}));
  EXPECT_EQ(data.surfaces.front().source.verticalUncertaintyMetres, 0.35);
}

TEST_F(SiteGeologyDataTests, OmitsAllOverlappingAndInvalidRowsWithoutInventingIntervalData) {
  auto& hole = json["boreholes"][0];
  hole.erase("totalDepth");
  hole["intervals"] = Json::array({
      {{"from", 4.5}, {"to", 5.0}, {"lithology", "Measured"}},
      {{"from", 0.0}, {"to", 1.0}, {"lithology", "A"}},
      {{"from", 0.5}, {"to", 2.0}, {"lithology", "B"}},
      {{"from", 1.875}, {"to", 2.5}, {"lithology", "C"}},
      {{"from", -0.5}, {"to", 3.0}, {"lithology", "Invalid"}},
      {{"from", 6.0}, {"to", 7.0}, {"lithology", "Measured sandstone"}},
      {{"from", 7.0}, {"to", 9.25}}});
  const auto data = Read();
  ASSERT_EQ(data.boreholes.size(), 3u);
  const auto& first = data.boreholes.front();
  EXPECT_FALSE(first.totalDepthMetres);
  EXPECT_DOUBLE_EQ(first.loggedDepthMetres, 9.25);
  ASSERT_EQ(first.intervals.size(), 2u);
  EXPECT_EQ(first.intervals[0].sourceRow, 1u);
  EXPECT_EQ(first.intervals[1].sourceRow, 6u);
  EXPECT_DOUBLE_EQ(first.intervals[1].toDepthMetres, 7.0);
  for (size_t row : {2u, 3u, 4u, 5u, 7u}) {
    const auto record = "Borehole BH-01, interval " + std::to_string(row);
    EXPECT_NE(std::ranges::find(data.diagnostics, record, &SiteGeologyDiagnostic::record), data.diagnostics.end());
  }
}

TEST_F(SiteGeologyDataTests, RejectsAmbiguousIdsAndMalformedSurfacesIndependently) {
  json["boreholes"].push_back(json["boreholes"][0]);
  auto rejected = json["surfaces"][0];
  rejected["id"] = "bad-geometry";
  rejected["triangles"][1][0] = -1;
  json["surfaces"].push_back(rejected);
  rejected["id"] = "flat-degenerate";
  rejected["triangles"][1] = Json::array({0, 0, 1});
  json["surfaces"].push_back(rejected);

  const auto data = Read();
  ASSERT_EQ(data.boreholes.size(), 2u);
  EXPECT_EQ(data.boreholes.front().id, "BH-02");
  ASSERT_EQ(data.surfaces.size(), 1u);
  EXPECT_EQ(data.surfaces.front().id, "SURF-01");
  EXPECT_EQ(std::ranges::count(data.diagnostics, "Borehole BH-01", &SiteGeologyDiagnostic::record), 2);
  EXPECT_NE(std::ranges::find(data.diagnostics, "Interpreted surface bad-geometry", &SiteGeologyDiagnostic::record),
            data.diagnostics.end());
  EXPECT_NE(std::ranges::find(data.diagnostics, "Interpreted surface flat-degenerate", &SiteGeologyDiagnostic::record),
            data.diagnostics.end());
}

TEST_F(SiteGeologyDataTests, RejectsMalformedOrUnboundedFilesAndHonoursCancellation) {
  Write(R"({"format":"VulkanSceneRendererSiteGeology","version":1,"version":2})");
  EXPECT_THROW((void)LoadSiteGeologyData(path), std::invalid_argument);
  Write(std::string(20, '[') + "0" + std::string(20, ']'));
  EXPECT_THROW((void)LoadSiteGeologyData(path), std::invalid_argument);
  fs::resize_file(path, kMaxSiteGeologyFileBytes + 1);
  EXPECT_THROW((void)LoadSiteGeologyData(path), std::invalid_argument);

  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)LoadSiteGeologyData(kFixture, stop.get_token()), ModelImportCancelled);

  for (const auto& [field, value] : std::array<std::pair<std::string_view, Json>, 4>{{
           {"horizontalReference", "EPSG:4326"}, {"verticalReference", "unknown"},
           {"depthMetresPerUnit", 0.0}, {"version", 2}}}) {
    SCOPED_TRACE(std::string(field));
    const auto original = json.at(field);
    json[field] = value;
    Write(json.dump());
    EXPECT_THROW((void)LoadSiteGeologyData(path), std::invalid_argument);
    json[field] = original;
  }
}

} // namespace
} // namespace container::util
