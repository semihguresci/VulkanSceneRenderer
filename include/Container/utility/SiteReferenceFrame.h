#pragma once

#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/SiteReferenceLabel.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace container::util {

using SitePoint = std::array<double, 3>;
using SiteMatrix = std::array<double, 16>;

enum class SiteAxisOrder { EastingNorthingHeight, NorthingEastingHeight };
enum class SiteLayerKind { Terrain, Imagery, Survey, Vector, Geology };

enum class SiteTerrainRole { Ground, Surface };

struct SiteTerrainWindow {
  uint32_t x{}, y{}, width{}, height{};
  bool operator==(const SiteTerrainWindow&) const = default;
};

struct SiteTerrainRasterMetadata {
  uint32_t width{}, height{}, tileWidth{}, tileHeight{};
  // GeoTIFF affine at integer sample centres as E0, Ec, Er, N0, Nc, Nr.
  std::array<double, 6> projectedFromSample{};
  bool pixelIsPoint{};
  bool hasNoData{};
  std::optional<double> noData;
  bool operator==(const SiteTerrainRasterMetadata&) const = default;
};

struct SiteTerrainSettings {
  SiteTerrainRole role{SiteTerrainRole::Ground};
  SiteTerrainWindow window;
  bool visible{true};
  std::optional<double> metresPerElevationUnit;
  std::optional<SiteTerrainRasterMetadata> raster;
  bool operator==(const SiteTerrainSettings&) const = default;
};

struct SiteFrame {
  std::string horizontalReference;
  // Empty means the height reference is explicitly unknown.
  std::string verticalReference;
  SitePoint originMetres{};
  // Positive rotation from easting toward northing for project +X.
  double projectXAngleDegrees{};
  bool operator==(const SiteFrame&) const = default;
};

struct SiteVerticalConversion {
  // Add this offset to the source height in metres to reach the site datum.
  double offsetMetres{};
  std::string method;
  bool operator==(const SiteVerticalConversion&) const = default;
};

struct SiteMapLayerSettings {
  bool visible{true};
  double opacity{1.0};
  std::array<uint8_t, 3> color{77, 181, 220};
  std::string sourceDate, sourceScale;
  bool regionalGeology{};
  bool operator==(const SiteMapLayerSettings&) const = default;
};

struct SiteMapSelection {
  std::array<double, 2> eastNorthMetres{};
  // A feature key retains the JSON identifier type. Both keys are empty for
  // a point in the map with no vector feature selected.
  std::string layerKey, featureKey;
  bool operator==(const SiteMapSelection&) const = default;
};

struct SiteLayer {
  std::string key;
  std::string name;
  SiteLayerKind kind{SiteLayerKind::Survey};
  std::filesystem::path path;
  ContentFingerprint fingerprint;
  std::string horizontalReference;
  std::string verticalReference;
  SiteAxisOrder axisOrder{SiteAxisOrder::EastingNorthingHeight};
  double metresPerUnit{1.0};
  std::optional<SiteVerticalConversion> heightConversion;
  // Column-major raw layer coordinates to Y-up project metres.
  SiteMatrix projectFromSource{};
  // For a loaded raster, fingerprint covers its metadata and requested crop.
  std::optional<SiteTerrainSettings> terrain;
  std::optional<SiteMapLayerSettings> map;
  bool operator==(const SiteLayer&) const = default;
};

struct SiteCheckPoint {
  std::string name;
  std::string layerKey;
  ContentFingerprint layerFingerprint;
  std::string ifcSourceKey;
  std::optional<ContentFingerprint> ifcFingerprint;
  SitePoint projectMetres{};
  SitePoint layerCoordinates{};
  std::optional<SiteMatrix> ifcProjectFromSourceMetres;
  bool operator==(const SiteCheckPoint&) const = default;
};

inline constexpr double kDefaultSurveySectionHalfWidthMetres = 0.5;
inline constexpr double kDefaultGeologySectionHalfWidthMetres = 2.0;

struct SiteSection {
  std::string terrainLayerKey;
  // Easting and northing in site metres, in order from station zero.
  std::array<double, 2> startEastNorthMetres{}, endEastNorthMetres{};
  double surveyHalfWidthMetres{kDefaultSurveySectionHalfWidthMetres};
  double geologyHalfWidthMetres{kDefaultGeologySectionHalfWidthMetres};
  bool operator==(const SiteSection&) const = default;
};

struct SiteWorkspace {
  SiteFrame frame;
  std::vector<SiteLayer> layers;
  std::vector<SiteCheckPoint> checks;
  std::optional<SiteSection> section;
  std::optional<SiteMapSelection> mapSelection;
  bool operator==(const SiteWorkspace&) const = default;
};

struct SiteResidual {
  double deltaEastMetres{};
  double deltaNorthMetres{};
  double horizontalMetres{};
  // Signed layer minus project height. Absent when the datum is unqualified.
  std::optional<double> verticalMetres;
  std::string verticalDiagnostic;
  bool operator==(const SiteResidual&) const = default;
};

inline constexpr std::size_t kMaxSiteLayers = 32;
inline constexpr std::size_t kMaxSiteChecks = 256;
inline constexpr std::size_t kMaxSiteTerrainSamples = 1024 * 1024;
inline constexpr uint32_t kMaxSiteTerrainEdge = 1024;

[[nodiscard]] bool CompatibleSiteHeights(std::string_view first, std::string_view second);
[[nodiscard]] bool IsRigidSiteTransform(const SiteMatrix& matrix);

// The site origin and SiteCoordinates use easting, northing and height in
// metres. Project coordinates use renderer +X right, +Y up and -Z forward.
[[nodiscard]] SitePoint SiteCoordinates(const SiteFrame& frame, SitePoint project);
[[nodiscard]] SitePoint ProjectCoordinates(const SiteFrame& frame, SitePoint enh);
[[nodiscard]] SiteMatrix BuildSiteLayerTransform(const SiteFrame& frame, const SiteLayer& layer);
[[nodiscard]] SiteResidual CompareSitePoint(const SiteFrame& frame, const SiteLayer& layer,
    SitePoint projectMetres, SitePoint layerCoordinates, std::string_view projectVerticalReference);

void ValidateSiteFrame(const SiteFrame& frame);
void ValidateSiteWorkspace(const SiteWorkspace& workspace);

} // namespace container::util
