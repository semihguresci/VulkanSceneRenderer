#include "Container/geometry/terrain/GeoTiffElevation.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>

#ifndef CONTAINER_SOURCE_DIR
#define CONTAINER_SOURCE_DIR "."
#endif

namespace {
using namespace container::geometry::terrain;

const auto fixtures = std::filesystem::path(CONTAINER_SOURCE_DIR) / "tests/fixtures/terrain";

void expectRamp(const RasterElevationWindow& data, bool internalMask) {
  const auto bounds = data.bounds;
  ASSERT_EQ(data.elevation.size(), static_cast<size_t>(bounds.width) * bounds.height);
  ASSERT_EQ(data.elevation.size(), data.valid.size());
  for (uint32_t row = 0; row < bounds.height; ++row) {
    for (uint32_t column = 0; column < bounds.width; ++column) {
      const uint32_t x = bounds.x + column;
      const uint32_t y = bounds.y + row;
      const size_t index = static_cast<size_t>(row) * bounds.width + column;
      const bool valid = !(x == 16 && y == 7) && !(internalMask && x == 15 && y == 8);
      EXPECT_EQ(data.valid[index], valid) << x << "," << y;
      EXPECT_DOUBLE_EQ(data.elevation[index], valid ? 25 + 0.5 * x + 0.25 * y : 0) << x << "," << y;
    }
  }
}

TEST(GeoTiffElevation, ReadsOnlyIntersectingTilesAndCachesDecodedMaskAndHeight) {
  const auto path = fixtures / "ramp-cross-tile.tif";
  GeoTiffElevation source(path);
  const auto& metadata = source.metadata();
  EXPECT_EQ(metadata.width, 32u);
  EXPECT_EQ(metadata.height, 16u);
  EXPECT_EQ(metadata.tileWidth, 16u);
  EXPECT_EQ(metadata.tileHeight, 16u);
  EXPECT_EQ(metadata.fileByteSize, std::filesystem::file_size(path));
  EXPECT_EQ(metadata.horizontalReference, "EPSG:25832");
  EXPECT_EQ(metadata.verticalReference, "EPSG:5783");
  EXPECT_EQ(metadata.horizontalMetresPerUnit, 1.0);
  EXPECT_EQ(metadata.elevationMetresPerUnit, 1.0);
  EXPECT_EQ(metadata.noData, -9999.0);
  EXPECT_FALSE(metadata.pixelIsPoint);
  EXPECT_EQ(metadata.projectedFromSample, (std::array<double, 6>{450001, 2, 0, 5409999, 0, -2}));
  const auto crop = source.readWindow({14, 6, 4, 4});
  EXPECT_EQ(crop.bounds, (RasterWindow{14, 6, 4, 4}));
  expectRamp(crop, true);
  EXPECT_EQ(crop.tilesRead, 2u);
  EXPECT_EQ(crop.cacheHits, 0u);
  EXPECT_GE(crop.peakWorkingBytes, 2u * (1024 + 32) + 16u * 9);
  EXPECT_LT(crop.peakWorkingBytes, 64u * 1024u);

  const auto cached = source.readWindow({15, 7, 2, 2});
  expectRamp(cached, true);
  EXPECT_EQ(cached.tilesRead, 0u);
  EXPECT_EQ(cached.cacheHits, 2u);
  EXPECT_GE(cached.peakWorkingBytes, 2u * (1024 + 32) + 4u * 9);
}

TEST(GeoTiffElevation, UsesPointAffineAndFloatingPredictorOnBigEndianBigTiff) {
  GeoTiffElevation source(fixtures / "point-rotated.tif");
  EXPECT_TRUE(source.metadata().pixelIsPoint);
  EXPECT_EQ(source.metadata().projectedFromSample, (std::array<double, 6>{450000, 0, 2, 5410000, -2, 0}));
  const auto crop = source.readWindow({0, 0, 32, 16});
  EXPECT_EQ(crop.tilesRead, 2u);
  expectRamp(crop, false);
}

TEST(GeoTiffElevation, RestoresSignedSamplesFromHorizontalPredictor) {
  GeoTiffElevation source(fixtures / "integer-predictor.tif");
  const auto crop = source.readWindow({0, 0, 32, 16});
  ASSERT_EQ(crop.valid.size(), 512);
  for (uint32_t y = 0; y < 16; ++y) {
    for (uint32_t x = 0; x < 32; ++x) {
      const size_t sample = 32 * y + x;
      const bool valid = x != 16 || y != 7;
      EXPECT_EQ(crop.valid[sample], valid);
      EXPECT_DOUBLE_EQ(crop.elevation[sample], valid ? -30.0 + x + y : 0.0);
    }
  }
}

struct TemporaryRaster {
  std::filesystem::path path = std::filesystem::temp_directory_path() /
      ("vsr-raster-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tif");
  ~TemporaryRaster() { std::error_code error; std::filesystem::remove(path, error); }
};

TEST(GeoTiffElevation, DoesNotReadOrDecodeUnrequestedTiles) {
  std::ifstream fixture(fixtures / "ramp-cross-tile.tif", std::ios::binary);
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(fixture)), std::istreambuf_iterator<char>{});
  ASSERT_GE(bytes.size(), 1148u);
  const auto little = [&bytes](size_t offset, size_t length) {
    uint32_t value = 0;
    for (size_t index = 0; index < length; ++index)
      value |= uint32_t(bytes.at(offset + index)) << (8 * index);
    return value;
  };
  const uint32_t ifd = little(4, 4);
  const uint32_t fields = little(ifd, 2);
  uint32_t offsets = 0;
  for (uint32_t index = 0; index < fields; ++index) {
    const uint32_t address = ifd + 2 + index * 12;
    if (little(address, 2) == 324) offsets = little(address + 8, 4);
  }
  ASSERT_GE(offsets, 8u);
  ASSERT_GE(bytes.size(), offsets + 8u);
  for (size_t i = 0; i < 4; ++i) bytes[offsets + 4 + i] = 255;
  const TemporaryRaster damaged;
  {
    std::ofstream output(damaged.path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(output);
  }
  GeoTiffElevation source(damaged.path);
  const auto crop = source.readWindow({14, 6, 2, 2});
  expectRamp(crop, true);
  EXPECT_EQ(crop.tilesRead, 1u);
  EXPECT_THROW((void)source.readWindow({14, 6, 4, 2}), std::runtime_error);
  EXPECT_THROW((void)source.readWindow({32, 0, 1, 1}), std::runtime_error);
  EXPECT_THROW((void)source.readWindow({31, 0, std::numeric_limits<uint32_t>::max(), 1}), std::runtime_error);
  EXPECT_THROW((void)source.readWindow({0, 0, 0, 1}), std::runtime_error);
}

TEST(GeoTiffElevation, HonorsCancellationBeforeOpeningOrReading) {
  GeoTiffElevation source(fixtures / "ramp-cross-tile.tif");
  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)source.readWindow({0, 0, 1, 1}, stop.get_token()),
               container::util::ModelImportCancelled);
  EXPECT_THROW((void)GeoTiffElevation(fixtures / "ramp-cross-tile.tif", stop.get_token()),
               container::util::ModelImportCancelled);
}

} // namespace
