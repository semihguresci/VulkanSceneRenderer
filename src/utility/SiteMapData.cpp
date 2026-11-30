#include "Container/utility/SiteMapData.h"

#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/SiteReferenceLabel.h"
#include "Container/utility/TextureImageData.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <locale>
#include <span>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace container::util {
namespace {

using Json = nlohmann::json;

constexpr size_t kMaxImageFileBytes = 64 * 1024 * 1024;
constexpr size_t kMaxWorldFileBytes = 4096;
constexpr size_t kMaxVectorFileBytes = 16 * 1024 * 1024;
constexpr size_t kMaxVectorParseEvents = 1'200'000;
constexpr double kMaxCoordinateMagnitude = 1.0e12;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Site map: " + std::string(reason));
}

std::vector<unsigned char> ReadBytes(const std::filesystem::path& path, size_t limit, std::stop_token stop) {
  checkModelImportCancellation(stop);
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) Invalid("cannot open the local source or its world file");
  const auto size = static_cast<std::streamoff>(file.tellg());
  if (size <= 0 || uint64_t(size) > limit) Invalid("local source is empty or exceeds its byte limit");
  std::vector<unsigned char> bytes(static_cast<size_t>(size));
  file.seekg(0);
  for (size_t offset = 0; offset < bytes.size();) {
    checkModelImportCancellation(stop);
    const auto chunk = (std::min)(bytes.size() - offset, size_t{65'536});
    if (!file.read(reinterpret_cast<char*>(bytes.data() + offset), static_cast<std::streamsize>(chunk)))
      Invalid("local source changed or became unreadable during import");
    offset += chunk;
  }
  if (file.peek() != std::char_traits<char>::eof() || file.bad())
    Invalid("local source changed or became unreadable during import");
  return bytes;
}

bool HasExtension(const std::filesystem::path& path, std::string_view expectedUppercase) {
  return NormalizeSiteReference(path.extension().string()) == expectedUppercase;
}

bool FinitePoint(SiteMapPoint point) {
  return std::isfinite(point[0]) && std::isfinite(point[1]);
}

bool MapPoint(SiteMapPoint point) {
  return FinitePoint(point) && std::abs(point[0]) <= kMaxCoordinateMagnitude &&
      std::abs(point[1]) <= kMaxCoordinateMagnitude;
}

SiteMapBounds PointBounds(SiteMapPoint point) {
  return {point[0], point[1], point[0], point[1]};
}

void Extend(SiteMapBounds& bounds, const SiteMapBounds& addition) {
  bounds.west = (std::min)(bounds.west, addition.west);
  bounds.south = (std::min)(bounds.south, addition.south);
  bounds.east = (std::max)(bounds.east, addition.east);
  bounds.north = (std::max)(bounds.north, addition.north);
}

double ImageDeterminant(const std::array<double, 6>& transform) {
  return std::fma(transform[1], transform[5], -transform[2] * transform[4]);
}

std::array<double, 6> WorldTransform(const std::vector<unsigned char>& bytes) {
  std::istringstream text(std::string(bytes.begin(), bytes.end()));
  text.imbue(std::locale::classic());
  std::array<double, 6> world{};
  for (auto& value : world) {
    if (!(text >> value) || !std::isfinite(value) || std::abs(value) > kMaxCoordinateMagnitude)
      Invalid("world file must contain six finite affine values");
  }
  text >> std::ws;
  if (!text.eof()) Invalid("world file has extra data after its six affine values");
  const std::array transform{world[4], world[0], world[2], world[5], world[1], world[3]};
  const double columnLength = std::hypot(transform[1], transform[4]);
  const double rowLength = std::hypot(transform[2], transform[5]);
  if (columnLength < 1e-12 || rowLength < 1e-12 ||
      std::abs(ImageDeterminant(transform)) <= 1e-12 * columnLength * rowLength)
    Invalid("world file affine is singular or too ill-conditioned to invert");
  return transform;
}

bool SafeText(std::string_view value, size_t maxSize) {
  return !value.empty() && value.size() <= maxSize &&
      std::ranges::none_of(value, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::string ProjectedReference(std::string_view text) {
  auto result = NormalizeSiteReference(text);
  constexpr std::string_view namedPrefix = "URN:OGC:DEF:CRS:EPSG:";
  if (result.starts_with(namedPrefix)) {
    const auto separator = result.find(':', namedPrefix.size());
    if (separator == std::string::npos || result.find(':', separator + 1) != std::string::npos)
      Invalid("expected a named projected EPSG reference");
    result = NormalizeSiteReference("EPSG:" + result.substr(separator + 1));
  }
  if (!IsSiteMapEpsgLabel(result))
    Invalid("expected a projected EPSG reference; reproject geographic data before import");
  return result;
}

SiteMapPoint ReadPoint(const Json& input, size_t& coordinates) {
  if (++coordinates > kMaxSiteMapCoordinateCount)
    Invalid("vector exceeds the coordinate count limit");
  if (!input.is_array() || input.size() != 2 || !input[0].is_number() || !input[1].is_number())
    Invalid("vector positions must be two numbers in easting, northing order");
  const SiteMapPoint point{input[0].get<double>(), input[1].get<double>()};
  if (!MapPoint(point)) Invalid("vector position is outside the supported numeric range");
  return point;
}

std::vector<SiteMapPoint> ReadPath(const Json& input, size_t minimum, size_t& coordinates) {
  if (!input.is_array() || input.size() < minimum || input.size() > kMaxSiteMapCoordinateCount - coordinates)
    Invalid("vector path has an invalid position count");
  std::vector<SiteMapPoint> points;
  points.reserve(input.size());
  for (const auto& position : input) points.push_back(ReadPoint(position, coordinates));
  return points;
}

SiteMapPart ReadPart(SiteMapGeometryKind kind, const Json& input, size_t& coordinates) {
  SiteMapPart part{.kind = kind};
  if (kind == SiteMapGeometryKind::Point) {
    part.paths.push_back({ReadPoint(input, coordinates)});
  } else if (kind == SiteMapGeometryKind::Line) {
    part.paths.push_back(ReadPath(input, 2, coordinates));
  } else {
    if (!input.is_array() || input.empty()) Invalid("polygon requires an exterior ring");
    for (const auto& inputRing : input) {
      auto ring = ReadPath(inputRing, 4, coordinates);
      if (ring.front() != ring.back()) Invalid("polygon rings must be closed");
      // Rebase the signed-area calculation to preserve small polygons at large
      // projected coordinates. Hit testing does not depend on ring winding.
      const auto origin = ring.front();
      double area = 0.0;
      for (size_t i = 2; i + 1 < ring.size(); ++i) {
        area += (ring[i - 1][0] - origin[0]) * (ring[i][1] - origin[1]) -
                (ring[i][0] - origin[0]) * (ring[i - 1][1] - origin[1]);
      }
      if (area == 0.0) Invalid("polygon ring has no area");
      part.paths.push_back(std::move(ring));
    }
  }
  return part;
}

std::vector<SiteMapPart> ReadGeometry(const Json& geometry, size_t& coordinates) {
  const auto type = geometry.at("type").get<std::string>();
  const auto& positions = geometry.at("coordinates");
  const std::string_view baseType = type.starts_with("Multi") ? std::string_view(type).substr(5) : type;
  SiteMapGeometryKind kind{};
  if (baseType == "Point") kind = SiteMapGeometryKind::Point;
  else if (baseType == "LineString") kind = SiteMapGeometryKind::Line;
  else if (baseType == "Polygon") kind = SiteMapGeometryKind::Polygon;
  else Invalid("vector geometry must be point, line, polygon or their multi variants");

  std::vector<SiteMapPart> parts;
  if (type.starts_with("Multi")) {
    if (!positions.is_array() || positions.empty()) Invalid("multi geometry has no components");
    for (const auto& part : positions) parts.push_back(ReadPart(kind, part, coordinates));
  } else {
    parts.push_back(ReadPart(kind, positions, coordinates));
  }
  return parts;
}

SiteMapFeature ReadFeature(const Json& input, size_t& coordinates) {
  if (input.at("type") != "Feature") Invalid("FeatureCollection contains a non-feature entry");
  const auto& properties = input.at("properties");
  if (!properties.is_null() && !properties.is_object()) Invalid("feature properties must be a JSON object or null");
  const Json* id = nullptr;
  if (const auto explicitId = input.find("id"); explicitId != input.end()) id = &*explicitId;
  else if (const auto propertyId = properties.find("id"); propertyId != properties.end()) id = &*propertyId;
  if (!id || (!id->is_string() && !id->is_number())) Invalid("feature requires a stable string or number id");

  SiteMapFeature feature;
  feature.id = id->is_string() ? id->get<std::string>() : id->dump();
  if (!SafeText(feature.id, 120)) Invalid("feature identifier is empty, contains control characters, or is too long");
  feature.key = id->dump();
  for (auto it = properties.begin(); it != properties.end(); ++it) {
    auto value = it.value().dump();
    if (!SafeText(it.key(), 256) || value.size() > 16'384)
      Invalid("feature attribute exceeds its name or value limit");
    feature.attributes.push_back({it.key(), std::move(value)});
  }
  feature.parts = ReadGeometry(input.at("geometry"), coordinates);
  feature.bounds = PointBounds(feature.parts.front().paths.front().front());
  for (const auto& part : feature.parts)
    for (const auto& path : part.paths)
      for (const auto& point : path) Extend(feature.bounds, PointBounds(point));
  return feature;
}

bool InRing(const std::vector<SiteMapPoint>& ring, SiteMapPoint point) {
  bool inside = false;
  for (size_t i = 1; i < ring.size(); ++i) {
    const auto& a = ring[i - 1];
    const auto& b = ring[i];
    if ((a[1] > point[1]) != (b[1] > point[1])) {
      const double x = std::lerp(a[0], b[0], (point[1] - a[1]) / (b[1] - a[1]));
      if (point[0] < x) inside = !inside;
    }
  }
  return inside;
}

SiteMapPoint ClosestOnSegment(SiteMapPoint point, SiteMapPoint a, SiteMapPoint b) {
  if (a == b) return a;
  const double dx = b[0] - a[0], dy = b[1] - a[1];
  const double length = std::hypot(dx, dy);
  const double along = (point[0] - a[0]) * (dx / length) + (point[1] - a[1]) * (dy / length);
  const double t = std::clamp(along / length, 0.0, 1.0);
  return {std::lerp(a[0], b[0], t), std::lerp(a[1], b[1], t)};
}

} // namespace

SiteMapImage ReadSiteMapImage(const std::filesystem::path& png, std::stop_token stop) {
  if (!HasExtension(png, ".PNG")) Invalid("orthophoto requires a local PNG and matching .pgw world file");
  auto worldPath = png;
  worldPath.replace_extension(".pgw");
  const auto world = ReadBytes(worldPath, kMaxWorldFileBytes, stop);
  const auto transform = WorldTransform(world);
  const auto image = ReadBytes(png, kMaxImageFileBytes, stop);
  constexpr std::array<unsigned char, 16> header{137, 80, 78, 71, 13, 10, 26, 10,
      0, 0, 0, 13, 73, 72, 68, 82};
  if (image.size() < 33 || !std::equal(header.begin(), header.end(), image.begin()) ||
      image[24] != 8 || (image[25] != 2 && image[25] != 6))
    Invalid("orthophoto requires an 8-bit RGB or RGBA PNG");

  const auto imageDigest = FingerprintContent(image, stop);
  const auto worldDigest = FingerprintContent(world, stop);
  const auto witnesses = std::string("site-map-png-pgw-v1:") + imageDigest.digest + ':' + worldDigest.digest;
  const auto combined = FingerprintContent(
      {reinterpret_cast<const unsigned char*>(witnesses.data()), witnesses.size()}, stop);
  // Preserve the primary file byte length for workspace source inspection.
  ContentFingerprint fingerprint{combined.digest, imageDigest.byteSize};
  auto decoded = material::DecodeTextureImage(std::as_bytes(std::span(image)), {
      .isSrgb = true,
      .maxEncodedBytes = kMaxImageFileBytes,
      .maxDecodedBytes = 4 * kMaxSiteMapImagePixels,
      .maxDimension = kMaxSiteMapImageEdge,
      .maxMipLevels = 1,
      .allowedFormats = {VK_FORMAT_R8G8B8A8_SRGB},
  });
  checkModelImportCancellation(stop);
  auto& pixels = decoded.mips.front();
  SiteMapImage result{.width = pixels.width, .height = pixels.height, .pixelCenterTransform = transform,
      .rgba = std::move(pixels.bytes), .fingerprint = std::move(fingerprint)};
  const SiteMapPoint upperLeft{-0.5, -0.5};
  const SiteMapPoint lowerRight{result.width - 0.5, result.height - 0.5};
  result.bounds = PointBounds(SiteMapImagePoint(result, upperLeft));
  for (const auto& corner : {upperLeft, SiteMapPoint{lowerRight[0], upperLeft[1]},
                            lowerRight, SiteMapPoint{upperLeft[0], lowerRight[1]}}) {
    const auto projected = SiteMapImagePoint(result, corner);
    if (!MapPoint(projected)) Invalid("world file places orthophoto bounds outside the supported numeric range");
    Extend(result.bounds, PointBounds(projected));
  }
  return result;
}

SiteMapVector ReadSiteMapVector(const std::filesystem::path& geojson,
                              std::string_view expectedHorizontalReference, std::stop_token stop) {
  if (!HasExtension(geojson, ".GEOJSON")) Invalid("vector overlay requires a local projected .geojson file");
  const auto bytes = ReadBytes(geojson, kMaxVectorFileBytes, stop);
  const auto expected = ProjectedReference(expectedHorizontalReference);
  SiteMapVector result;
  try {
    size_t events = 0;
    const auto root = Json::parse(bytes.begin(), bytes.end(), [&](int depth, Json::parse_event_t, Json&) {
      if (depth > 32 || ++events > kMaxVectorParseEvents) Invalid("GeoJSON exceeds its structural limit");
      if ((events & 1023u) == 0) checkModelImportCancellation(stop);
      return true;
    });
    if (root.at("type") != "FeatureCollection") Invalid("vector requires a FeatureCollection");
    const auto& crs = root.at("crs");
    if (crs.at("type") != "name") Invalid("projected GeoJSON requires an explicit named EPSG CRS");
    result.horizontalReference = ProjectedReference(crs.at("properties").at("name").get<std::string>());
    if (result.horizontalReference != expected)
      Invalid("vector CRS differs from the site reference; reproject it offline before import");
    const auto& features = root.at("features");
    if (!features.is_array() || features.size() > kMaxSiteMapFeatureCount)
      Invalid("vector features must be an array within the feature limit");
    std::unordered_set<std::string> ids;
    size_t coordinates = 0;
    result.features.reserve(features.size());
    for (const auto& value : features) {
      checkModelImportCancellation(stop);
      auto feature = ReadFeature(value, coordinates);
      if (!ids.insert(feature.key).second) Invalid("feature IDs must be unique within each layer");
      if (result.bounds) Extend(*result.bounds, feature.bounds);
      else result.bounds = feature.bounds;
      result.features.push_back(std::move(feature));
    }
  } catch (const Json::exception&) {
    Invalid("invalid projected GeoJSON or missing required named CRS, feature, or geometry fields");
  }
  result.fingerprint = FingerprintContent(bytes, stop);
  return result;
}

SiteMapPoint SiteMapImagePoint(const SiteMapImage& image, SiteMapPoint pixelCenter) {
  const auto& a = image.pixelCenterTransform;
  return {std::fma(a[1], pixelCenter[0], std::fma(a[2], pixelCenter[1], a[0])),
          std::fma(a[4], pixelCenter[0], std::fma(a[5], pixelCenter[1], a[3]))};
}

std::optional<SiteMapPoint> SiteMapImageCoordinates(const SiteMapImage& image, SiteMapPoint projected) {
  if (!FinitePoint(projected)) return std::nullopt;
  const auto& a = image.pixelCenterTransform;
  const double determinant = ImageDeterminant(a);
  if (!std::isfinite(determinant) || determinant == 0.0) return std::nullopt;
  const double e = projected[0] - a[0], n = projected[1] - a[3];
  const SiteMapPoint result{std::fma(e, a[5], -n * a[2]) / determinant,
                            std::fma(n, a[1], -e * a[4]) / determinant};
  return FinitePoint(result) ? std::optional(result) : std::nullopt;
}

SiteMapImageSample SampleSiteMapImage(const SiteMapImage& image, SiteMapPoint projected) {
  const auto pixel = SiteMapImageCoordinates(image, projected);
  if (!pixel || (*pixel)[0] < -0.5 || (*pixel)[1] < -0.5 ||
      (*pixel)[0] >= image.width - 0.5 || (*pixel)[1] >= image.height - 0.5)
    return {};
  SiteMapImageSample result{.column = static_cast<uint32_t>(std::floor((*pixel)[0] + 0.5)),
                            .row = static_cast<uint32_t>(std::floor((*pixel)[1] + 0.5))};
  const size_t offset = (static_cast<size_t>(result.row) * image.width + result.column) * 4;
  if (offset > image.rgba.size() || image.rgba.size() - offset < 4) return {};
  for (size_t i = 0; i < 4; ++i) result.rgba[i] = std::to_integer<uint8_t>(image.rgba[offset + i]);
  result.coverage = result.rgba[3] == 0 ? SiteMapImageCoverage::NoData : SiteMapImageCoverage::Covered;
  return result;
}

std::optional<SiteMapVectorHit> HitSiteMapVector(const SiteMapVector& vector, SiteMapPoint point, double tolerance) {
  if (!MapPoint(point) || !std::isfinite(tolerance) || tolerance < 0.0) return std::nullopt;
  std::optional<SiteMapVectorHit> best;
  // Reverse source order for ties, matching the last feature drawn on top.
  for (size_t i = vector.features.size(); i > 0; --i) {
    const auto& feature = vector.features[i - 1];
    const auto& bounds = feature.bounds;
    const double reach = best ? best->distance : tolerance;
    if (point[0] < bounds.west - reach || point[0] > bounds.east + reach ||
        point[1] < bounds.south - reach || point[1] > bounds.north + reach)
      continue;
    const auto consider = [&](SiteMapPoint nearest) {
      const double distance = std::hypot(nearest[0] - point[0], nearest[1] - point[1]);
      if (distance <= tolerance && (!best || distance < best->distance))
        best = SiteMapVectorHit{i - 1, nearest, distance};
    };
    for (const auto& part : feature.parts) {
      if (part.kind == SiteMapGeometryKind::Polygon && InRing(part.paths.front(), point) &&
          std::none_of(part.paths.begin() + 1, part.paths.end(), [&](const auto& hole) { return InRing(hole, point); })) {
        consider(point);
      } else {
        for (const auto& path : part.paths) {
          if (part.kind == SiteMapGeometryKind::Point) consider(path.front());
          for (size_t j = 1; j < path.size(); ++j) consider(ClosestOnSegment(point, path[j - 1], path[j]));
        }
      }
    }
    if (best && best->distance == 0.0) break;
  }
  return best;
}

} // namespace container::util
