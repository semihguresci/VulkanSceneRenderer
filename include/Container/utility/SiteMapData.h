#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace container::util {

using SiteMapPoint = std::array<double, 2>;

struct SiteMapBounds {
  double west{}, south{}, east{}, north{};
};

inline constexpr uint32_t kMaxSiteMapImageEdge = 4096;
inline constexpr size_t kMaxSiteMapImagePixels = 4096 * 4096;
inline constexpr size_t kMaxSiteMapFeatureCount = 16'384;
inline constexpr size_t kMaxSiteMapCoordinateCount = 100'000;

struct SiteMapImage {
  uint32_t width{}, height{};
  // (easting origin, easting per column, easting per row, northing origin,
  // northing per column, northing per row). Integer pixel coordinates are
  // sample centres. Raster rows are stored from top to bottom.
  std::array<double, 6> pixelCenterTransform{};
  std::vector<std::byte> rgba;
  SiteMapBounds bounds;
  // Covers both the PNG and its same-stem .pgw file.
  ContentFingerprint fingerprint;
};

enum class SiteMapGeometryKind { Point, Line, Polygon };

struct SiteMapPart {
  SiteMapGeometryKind kind{};
  // One path for a point or line. A polygon starts with its exterior ring,
  // followed by the interior rings. Rings include their closing coordinate.
  std::vector<std::vector<SiteMapPoint>> paths;
};

struct SiteMapAttribute {
  std::string name;
  // JSON representation, retaining the original attribute's type.
  std::string value;
};

struct SiteMapFeature {
  // The plain identifier is for display. The JSON-encoded key distinguishes
  // a string identifier from the same characters used as a number.
  std::string id;
  std::string key;
  std::vector<SiteMapAttribute> attributes;
  std::vector<SiteMapPart> parts;
  SiteMapBounds bounds;
};

struct SiteMapVector {
  // Canonical EPSG:<code> from the projected GeoJSON's named CRS.
  std::string horizontalReference;
  std::vector<SiteMapFeature> features;
  std::optional<SiteMapBounds> bounds;
  ContentFingerprint fingerprint;
};

enum class SiteMapImageCoverage { Outside, NoData, Covered };

struct SiteMapImageSample {
  SiteMapImageCoverage coverage{SiteMapImageCoverage::Outside};
  uint32_t column{}, row{};
  std::array<uint8_t, 4> rgba{};
};

struct SiteMapVectorHit {
  size_t featureIndex{};
  SiteMapPoint point{};
  double distance{};
};

[[nodiscard]] SiteMapImage ReadSiteMapImage(const std::filesystem::path& png,
                                             std::stop_token stop = {});
[[nodiscard]] SiteMapVector ReadSiteMapVector(const std::filesystem::path& geojson,
                                               std::string_view expectedHorizontalReference,
                                               std::stop_token stop = {});

[[nodiscard]] SiteMapPoint SiteMapImagePoint(const SiteMapImage&, SiteMapPoint pixelCenter);
// Fractional coordinates in the same pixel-centre convention, including when
// the query lies outside the image footprint.
[[nodiscard]] std::optional<SiteMapPoint> SiteMapImageCoordinates(const SiteMapImage&, SiteMapPoint projected);
[[nodiscard]] SiteMapImageSample SampleSiteMapImage(const SiteMapImage&, SiteMapPoint projected);
[[nodiscard]] std::optional<SiteMapVectorHit> HitSiteMapVector(const SiteMapVector&,
    SiteMapPoint projected, double tolerance);

} // namespace container::util
