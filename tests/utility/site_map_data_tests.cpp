#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/SiteMapData.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
using namespace container::util;
namespace fs = std::filesystem;

// Two rows of sRGB bytes. The northeastern pixel is transparent and the
// southwestern pixel is partially opaque. No fixture download is needed.
constexpr std::array<uint8_t, 80> rgbaPng{
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13,
    73, 72, 68, 82, 0, 0, 0, 2, 0, 0, 0, 2,
    8, 6, 0, 0, 0, 114, 182, 13, 36, 0, 0, 0,
    23, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 240,
    159, 157, 131, 147, 1, 72, 49, 52, 0, 137, 255, 0,
    44, 135, 5, 148, 68, 120, 87, 165, 0, 0, 0, 0,
    73, 69, 78, 68, 174, 66, 96, 130};
constexpr std::array<uint8_t, 69> rgbPng{
    137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13,
    73, 72, 68, 82, 0, 0, 0, 1, 0, 0, 0, 1,
    8, 2, 0, 0, 0, 144, 119, 83, 222, 0, 0, 0,
    12, 73, 68, 65, 84, 120, 156, 99, 144, 211, 48, 2,
    0, 0, 224, 0, 121, 166, 176, 227, 69, 0, 0, 0,
    0, 73, 69, 78, 68, 174, 66, 96, 130};

constexpr std::string_view rotatedWorldFile = "2\n1\n0.5\n-2\n450001\n5409999\n";
constexpr std::string_view vectorText = R"({
  "type": "FeatureCollection",
  "crs": {"type":"name","properties":{"name":"urn:ogc:def:crs:EPSG::2169"}},
  "features": [
    {"type": "Feature", "id": 42, "properties": {"station": 12.5},
     "geometry": {"type": "MultiLineString", "coordinates": [[[20,0],[24,0]], [[20,4],[24,4]]]}},
    {"type": "Feature", "id": "42", "properties": {"mapped_unit": "Limestone", "survey": {"date":"2024-04-06","scale":10000}},
     "geometry": {"type": "MultiPolygon", "coordinates": [
        [[[0,0],[10,0],[10,10],[0,10],[0,0]], [[3,3],[7,3],[7,7],[3,7],[3,3]]],
        [[[30,30],[31,30],[31,31],[30,31],[30,30]]]]}},
    {"type": "Feature", "properties": {"id": "post-7", "quality": true},
     "geometry": {"type": "Point", "coordinates": [2,2]}}
  ]
})";

class SiteMapDataTests : public testing::Test {
 protected:
  void SetUp() override {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    temporary = fs::temp_directory_path() / ("vsr-site-map-" + std::to_string(nonce));
    ownsTemporary = fs::create_directory(temporary);
    ASSERT_TRUE(ownsTemporary);
  }

  void TearDown() override {
    std::error_code error;
    if (ownsTemporary) fs::remove_all(temporary, error);
  }

  void Text(std::string_view filename, std::string_view content) const {
    std::ofstream stream(temporary / filename, std::ios::binary);
    stream.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(stream);
  }

  template <size_t N>
  void Image(const std::array<uint8_t, N>& bytes) const {
    Text("orthophoto.png", {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
  }

  fs::path temporary;
  bool ownsTemporary{};
};

TEST_F(SiteMapDataTests, ReadsRotatedWorldFileAndDistinguishesFootprintFromTransparency) {
  Image(rgbaPng);
  Text("orthophoto.pgw", rotatedWorldFile);
  const auto image = ReadSiteMapImage(temporary / "orthophoto.png");
  EXPECT_EQ(image.width, 2u);
  EXPECT_EQ(image.height, 2u);
  EXPECT_EQ(image.fingerprint.byteSize, rgbaPng.size());
  EXPECT_EQ(SiteMapImagePoint(image, {-0.5, -0.5}), (SiteMapPoint{449999.75, 5409999.5}));
  EXPECT_DOUBLE_EQ(image.bounds.west, 449999.75);
  EXPECT_DOUBLE_EQ(image.bounds.north, 5410001.5);

  const auto controlPoint = SiteMapImagePoint(image, {0.25, 0.75});
  ASSERT_EQ(SiteMapImageCoordinates(image, controlPoint), (SiteMapPoint{0.25, 0.75}));
  const auto interior = SampleSiteMapImage(image, controlPoint);
  EXPECT_EQ(interior.coverage, SiteMapImageCoverage::Covered);
  EXPECT_EQ(interior.column, 0u);
  EXPECT_EQ(interior.row, 1u);
  EXPECT_EQ(interior.rgba, (std::array<uint8_t, 4>{0, 255, 0, 128}));

  EXPECT_EQ(SampleSiteMapImage(image, SiteMapImagePoint(image, {-0.5, 0})).coverage,
            SiteMapImageCoverage::Covered);
  EXPECT_EQ(SampleSiteMapImage(image, SiteMapImagePoint(image, {1.5, 0})).coverage,
            SiteMapImageCoverage::Outside);
  EXPECT_EQ(SampleSiteMapImage(image, SiteMapImagePoint(image, {-0.51, 0})).coverage,
            SiteMapImageCoverage::Outside);
  const auto absent = SampleSiteMapImage(image, SiteMapImagePoint(image, {1, 0}));
  EXPECT_EQ(absent.coverage, SiteMapImageCoverage::NoData);
  EXPECT_EQ(absent.column, 1u);
  EXPECT_EQ(absent.rgba[3], 0u);
}

TEST_F(SiteMapDataTests, FingerprintsTheWorldFileAndRequiresABoundedRgbSource) {
  Image(rgbPng);
  EXPECT_THROW((void)ReadSiteMapImage(temporary / "orthophoto.png"), std::invalid_argument);
  Text("orthophoto.pgw", "2\n0\n0\n0\n450001\n5409999\n");
  EXPECT_THROW((void)ReadSiteMapImage(temporary / "orthophoto.png"), std::invalid_argument);
  Text("orthophoto.pgw", "2\n0\n0\n-2\n450001\n5409999\nextra\n");
  EXPECT_THROW((void)ReadSiteMapImage(temporary / "orthophoto.png"), std::invalid_argument);

  Text("orthophoto.pgw", "2\n0\n0\n-2\n450001\n5409999\n");
  const auto original = ReadSiteMapImage(temporary / "orthophoto.png");
  EXPECT_EQ(SampleSiteMapImage(original, {450001, 5409999}).rgba,
            (std::array<uint8_t, 4>{30, 40, 50, 255}));
  Text("orthophoto.pgw", "2\n0\n0\n-2\n450002\n5409999\n");
  const auto moved = ReadSiteMapImage(temporary / "orthophoto.png");
  EXPECT_EQ(moved.fingerprint.byteSize, original.fingerprint.byteSize);
  EXPECT_NE(moved.fingerprint.digest, original.fingerprint.digest);
  EXPECT_EQ(SampleSiteMapImage(moved, {450002, 5409999}).coverage, SiteMapImageCoverage::Covered);
  Text("orthophoto.png", "not a PNG");
  EXPECT_THROW((void)ReadSiteMapImage(temporary / "orthophoto.png"), std::invalid_argument);
}

TEST_F(SiteMapDataTests, ReadsProjectedMultiShapesWithTypedIdsAttributesAndHoles) {
  const auto path = temporary / "survey.geojson";
  Text("survey.geojson", vectorText);
  const auto vector = ReadSiteMapVector(path, "epsg : 002169");
  EXPECT_EQ(vector.horizontalReference, "EPSG:2169");
  EXPECT_EQ(vector.fingerprint.byteSize, vectorText.size());
  ASSERT_EQ(vector.features.size(), 3u);
  ASSERT_TRUE(vector.bounds);
  EXPECT_DOUBLE_EQ(vector.bounds->west, 0);
  EXPECT_DOUBLE_EQ(vector.bounds->north, 31);
  EXPECT_EQ(vector.features[0].id, vector.features[1].id);
  EXPECT_EQ(vector.features[0].key, "42");
  EXPECT_EQ(vector.features[1].key, "\"42\"");
  ASSERT_EQ(vector.features[1].attributes.size(), 2u);
  EXPECT_EQ(vector.features[1].attributes.front().name, "mapped_unit");
  EXPECT_EQ(vector.features[1].attributes.front().value, "\"Limestone\"");
  EXPECT_EQ(vector.features[1].attributes.back().value, R"({"date":"2024-04-06","scale":10000})");
  ASSERT_EQ(vector.features[1].parts.size(), 2u);
  EXPECT_EQ(vector.features[1].parts[0].paths.size(), 2u);
  EXPECT_EQ(vector.features[2].id, "post-7");

  const auto interior = HitSiteMapVector(vector, {1, 1}, 0);
  ASSERT_TRUE(interior);
  EXPECT_EQ(interior->featureIndex, 1u);
  EXPECT_EQ(interior->point, (SiteMapPoint{1, 1}));
  EXPECT_FALSE(HitSiteMapVector(vector, {5, 5}, 1));
  const auto holeBoundary = HitSiteMapVector(vector, {3, 4}, 0);
  ASSERT_TRUE(holeBoundary);
  EXPECT_EQ(holeBoundary->featureIndex, 1u);
  const auto boundary = HitSiteMapVector(vector, {22, 4.125}, 0.15);
  ASSERT_TRUE(boundary);
  EXPECT_EQ(boundary->featureIndex, 0u);
  EXPECT_EQ(boundary->point, (SiteMapPoint{22, 4}));
  EXPECT_DOUBLE_EQ(boundary->distance, 0.125);
  const auto overlappingPoint = HitSiteMapVector(vector, {2, 2}, 0);
  ASSERT_TRUE(overlappingPoint);
  EXPECT_EQ(overlappingPoint->featureIndex, 2u);
  EXPECT_FALSE(HitSiteMapVector(vector, {200, 200}, 0));
}

TEST_F(SiteMapDataTests, RejectsDifferentCrsAndMissingIdentifiersAndHonorsCancellation) {
  const auto path = temporary / "survey.geojson";
  Text("survey.geojson", vectorText);
  EXPECT_THROW((void)ReadSiteMapVector(path, "EPSG:3857"), std::invalid_argument);

  auto duplicate = std::string(vectorText);
  const auto stringId = duplicate.find("\"id\": \"42\"");
  ASSERT_NE(stringId, std::string::npos);
  duplicate.replace(stringId, std::string_view("\"id\": \"42\"").size(), "\"id\": 42");
  Text("survey.geojson", duplicate);
  EXPECT_THROW((void)ReadSiteMapVector(path, "EPSG:2169"), std::invalid_argument);

  Text("survey.geojson", R"({"type":"FeatureCollection","crs":{"type":"name","properties":{"name":"EPSG:2169"}},
    "features":[{"type":"Feature","geometry":{"type":"Point","coordinates":[20,0]},"properties":null}]})");
  EXPECT_THROW((void)ReadSiteMapVector(path, "EPSG:2169"), std::invalid_argument);

  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)ReadSiteMapVector(path, "EPSG:2169", stop.get_token()), ModelImportCancelled);
  EXPECT_THROW((void)ReadSiteMapImage(temporary / "orthophoto.png", stop.get_token()), ModelImportCancelled);
}

} // namespace
