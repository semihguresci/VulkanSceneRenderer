#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace container::geometry::terrain {

struct RasterWindow {
  uint32_t x{}, y{}, width{}, height{};
  bool operator==(const RasterWindow&) const = default;
};

struct GeoTiffElevationMetadata {
  uint32_t width{}, height{}, tileWidth{}, tileHeight{};
  uint64_t fileByteSize{};
  // (east at 0, east per column, east per row, north at 0, north per column,
  // north per row). Integer pixel indices address sample centres in both
  // PixelIsArea and PixelIsPoint data.
  std::array<double, 6> projectedFromSample{};
  std::string horizontalReference, verticalReference;
  std::optional<double> horizontalMetresPerUnit, elevationMetresPerUnit;
  std::optional<double> noData;
  bool pixelIsPoint{};
};

struct RasterElevationWindow {
  RasterWindow bounds;
  // Row-major native elevation values, never resampled. Invalid samples have
  // zero elevation storage and a zero mask byte.
  std::vector<double> elevation;
  std::vector<uint8_t> valid;
  // Elevation tiles physically read during this call. Cache hits are separate.
  std::size_t tilesRead{}, cacheHits{};
  // Peak size of the result, tile cache and tile decoding buffers for this read.
  std::size_t peakWorkingBytes{};
};

// Local projected, tiled single-band TIFF/GeoTIFF. Both TIFF byte orders and
// classic/BigTIFF layouts share the same bounded on-demand tile reader.
// Unsupported layouts fail explicitly so a required mask cannot be lost.
class GeoTiffElevation {
 public:
  explicit GeoTiffElevation(const std::filesystem::path&, std::stop_token stop = {});
  ~GeoTiffElevation();
  GeoTiffElevation(GeoTiffElevation&&) noexcept;
  GeoTiffElevation& operator=(GeoTiffElevation&&) noexcept;

  [[nodiscard]] const GeoTiffElevationMetadata& metadata() const;
  [[nodiscard]] RasterElevationWindow readWindow(RasterWindow, std::stop_token stop = {}) const;

 private:
  struct Data;
  std::unique_ptr<Data> data_;
};

} // namespace container::geometry::terrain
