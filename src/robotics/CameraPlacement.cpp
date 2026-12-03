#include "Container/robotics/CameraPlacement.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <glm/geometric.hpp>
#include <glm/vec2.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace container::robotics {
namespace {

using Json = nlohmann::json;
constexpr size_t kMaxRecipeBytes = 1024 * 1024;
constexpr uint64_t kMaxPixelTests = 24'000'000;
constexpr uint64_t kMinOcclusionSamples = 4;
// Vulkan guarantees at least four subpixel bits. Keep every pixel centre
// a rounding-sized screen-space displacement could bring onto the target.
constexpr double kSubpixelMargin = 1.0 / 16.0;

[[noreturn]] void invalid(std::string_view message) {
  throw std::invalid_argument("Camera placement " + std::string(message));
}

void requireKeys(const Json& object, std::initializer_list<std::string_view> keys) {
  if (!object.is_object() || object.size() != keys.size() ||
      !std::ranges::all_of(keys, [&](const auto key) { return object.contains(key); }))
    invalid("has missing or unknown fields");
}

Json matrixJson(const glm::dmat4& matrix) {
  Json result = Json::array();
  for (glm::length_t i = 0; i < 4; ++i) {
    const auto column = matrix[i];
    result.push_back({column.x, column.y, column.z, column.w});
  }
  return result;
}

Json intrinsicsJson(const SensorCameraSettings& settings) {
  return {{"width", settings.width}, {"height", settings.height},
          {"fx", settings.fx}, {"fy", settings.fy}, {"cx", settings.cx}, {"cy", settings.cy},
          {"nearMeters", settings.nearMeters}, {"farMeters", settings.farMeters}};
}

Json sensorSpec(Json intrinsics, Json pose) {
  return {{"schema", "container.sensor-camera"}, {"version", 1},
          {"intrinsics", std::move(intrinsics)}, {"worldFromCamera", std::move(pose)}};
}

void validateOptics(const CameraPlacementCandidate& candidate) {
  const auto& settings = candidate.settings;
  if (settings.distortion || settings.depthNoiseStdDevMeters != 0 || settings.depthDropoutProbability != 0 ||
      settings.rgbNoiseStdDevLinear != 0 || settings.appearance)
    invalid("uses an undistorted pinhole image with unaugmented depth");
  (void)sensorCameraProjection(settings);
  validateSensorCameraFrame(candidate.frame);
}

bool isSha256(std::string_view digest) {
  return digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool isRevision(const util::ContentFingerprint& fingerprint) {
  return fingerprint.byteSize != 0 && isSha256(fingerprint.digest);
}

bool isLayerReference(const CameraPlacementTerrainLayerRef& layer) {
  return !layer.key.empty() && layer.key.size() <= 128 && isRevision(layer.fingerprint) &&
         std::ranges::none_of(layer.key, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

std::u8string sourcePathExtension(const std::filesystem::path& path) {
  const auto utf8 = path.generic_u8string();
  if (utf8.empty() || std::ranges::any_of(utf8, [](char8_t ch) { return ch < 0x20 || ch == 0x7f; }))
    return {};
  auto extension = path.extension().generic_u8string();
  for (auto& ch : extension)
    if (ch >= u8'A' && ch <= u8'Z') ch += u8'a' - u8'A';
  return extension;
}

bool isWorkspacePath(const std::filesystem::path& path) {
  return sourcePathExtension(path) == u8".vsrfederation";
}

bool isBimSourcePath(const std::filesystem::path& path) {
  const auto extension = sourcePathExtension(path);
  return extension == u8".ifc" || extension == u8".vsrfederation";
}

void validateBimLayout(const CameraPlacementBimLayout& layout, const std::optional<CameraPlacementOutdoor>& outdoor,
                       std::unordered_set<uint32_t> targets) {
  if (!isBimSourcePath(layout.sourcePath) || !isRevision(layout.sourceFingerprint))
    invalid("requires a versioned IFC model or federation workspace for a BIM camera layout");
  if (layout.cameraBudget == 0 || layout.cameraBudget > kCameraPlacementMaxCandidates)
    invalid("requires a camera budget from 1 to 32");
  if (outdoor && (std::filesystem::absolute(layout.sourcePath).lexically_normal() !=
                      std::filesystem::absolute(outdoor->workspacePath).lexically_normal() ||
                  layout.sourceFingerprint != outdoor->workspaceFingerprint ||
                  layout.cameraBudget != outdoor->cameraBudget))
    invalid("requires the same workspace revision and camera budget for the BIM layout and terrain scenario");
  if (layout.targets.size() != targets.size()) invalid("requires one coverage requirement per selected target");
  for (const auto& requirement : layout.targets) {
    if (!isCameraPlacementTargetRequirementValid(requirement)) invalid("has an invalid BIM target coverage requirement");
    if (targets.erase(requirement.instanceId) != 1) invalid("requires one coverage requirement per selected target");
  }
}

void validateRecipe(const CameraPlacementRecipe& recipe) {
  if ((recipe.outdoor || recipe.bimLayout) && (!recipe.labelPath.empty() || !recipe.labelSha256.empty()))
    invalid("cannot combine IFC coverage with a glTF label map");
  if (const auto& outdoor = recipe.outdoor) {
    if (!isWorkspacePath(outdoor->workspacePath) || !isRevision(outdoor->workspaceFingerprint))
      invalid("requires a versioned IFC federation workspace");
    if (!isLayerReference(outdoor->ground)) invalid("requires a registered ground DTM revision");
    if (outdoor->surface) {
      if (!isLayerReference(*outdoor->surface) || outdoor->ground.key == outdoor->surface->key)
        invalid("requires a distinct registered surface DSM revision");
      if (!isCameraPlacementSurfaceDate(outdoor->surfaceDate))
        invalid("requires the surface acquisition date as YYYY, YYYY-MM or YYYY-MM-DD");
    } else if (outdoor->includeSurface || !outdoor->surfaceDate.empty()) {
      invalid("requires a registered surface DSM to use its date or include it in coverage");
    }
    if (outdoor->cameraBudget == 0 || outdoor->cameraBudget > kCameraPlacementMaxCandidates)
      invalid("requires a camera budget from 1 to 32");
  } else if (!recipe.bimLayout) {
    if (recipe.labelPath.empty()) invalid("requires a label map path");
    if (!isSha256(recipe.labelSha256)) invalid("requires a lowercase SHA-256 digest of the canonical label map");
  }
  if (recipe.candidates.size() > kCameraPlacementMaxCandidates ||
      recipe.targetInstanceIds.size() > kCameraPlacementMaxTargets)
    invalid("exceeds the candidate or target count limit");
  std::unordered_set<uint32_t> targets;
  for (const auto id : recipe.targetInstanceIds) {
    if (id == 0 || !targets.insert(id).second)
      invalid("requires unique positive UINT32 target instance IDs");
  }
  if (recipe.bimLayout) validateBimLayout(*recipe.bimLayout, recipe.outdoor, std::move(targets));
  for (const auto& candidate : recipe.candidates) {
    if (candidate.name.empty() || candidate.name.size() > 256)
      invalid("requires candidate names of 1 to 256 UTF-8 bytes");
    if (!recipe.bimLayout && !candidate.includedInLayout)
      invalid("requires a BIM layout to exclude candidates");
    validateOptics(candidate);
  }
}

uint32_t readTargetId(const Json& value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<uint32_t>::max())
    invalid("requires UINT32 target instance IDs");
  return value.get<uint32_t>();
}

std::string storedPath(const std::filesystem::path& path, const std::filesystem::path& directory) {
  const auto absolute = std::filesystem::absolute(path).lexically_normal();
  const auto relative = absolute.lexically_relative(directory);
  const auto utf8 = (relative.empty() ? absolute : relative).generic_u8string();
  return {utf8.begin(), utf8.end()};
}

util::ContentFingerprint readRevision(const Json& value) {
  requireKeys(value, {"sha256", "byteSize"});
  if (!value.at("byteSize").is_number_unsigned()) invalid("has an invalid revision byte count");
  return {value.at("sha256").get<std::string>(), value.at("byteSize").get<uint64_t>()};
}

Json writeRevision(const util::ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

CameraPlacementTerrainLayerRef readLayerReference(const Json& data) {
  requireKeys(data, {"key", "fingerprint"});
  return {data.at("key").get<std::string>(), readRevision(data.at("fingerprint"))};
}

Json writeLayerReference(const CameraPlacementTerrainLayerRef& reference) {
  return {{"key", reference.key}, {"fingerprint", writeRevision(reference.fingerprint)}};
}

CameraPlacementOutdoor readOutdoor(const Json& data, const std::filesystem::path& directory) {
  requireKeys(data, {"workspace", "ground", "surface", "surfaceDate", "includeSurface", "cameraBudget"});
  const auto& workspace = data.at("workspace");
  requireKeys(workspace, {"path", "fingerprint"});
  const auto path = util::pathFromUtf8(workspace.at("path").get<std::string>());
  if (!isWorkspacePath(path)) invalid("requires an IFC federation workspace path");
  const auto& budget = data.at("cameraBudget");
  if (!budget.is_number_unsigned() || budget.get<uint64_t>() > kCameraPlacementMaxCandidates)
    invalid("requires a camera budget from 1 to 32");
  CameraPlacementOutdoor result{
      .workspacePath = (directory / path).lexically_normal(),
      .workspaceFingerprint = readRevision(workspace.at("fingerprint")),
      .ground = readLayerReference(data.at("ground")),
      .surfaceDate = data.at("surfaceDate").get<std::string>(),
      .includeSurface = data.at("includeSurface").get<bool>(),
      .cameraBudget = budget.get<uint32_t>()};
  if (const auto& surface = data.at("surface"); !surface.is_null()) result.surface = readLayerReference(surface);
  return result;
}

Json writeOutdoor(const CameraPlacementOutdoor& outdoor, const std::filesystem::path& destination) {
  const auto workspace = std::filesystem::absolute(outdoor.workspacePath).lexically_normal();
  std::error_code error;
  if (workspace == destination || std::filesystem::equivalent(workspace, destination, error))
    invalid("cannot overwrite the IFC federation workspace with its recipe");
  return {{"workspace", {{"path", storedPath(workspace, destination.parent_path())},
                         {"fingerprint", writeRevision(outdoor.workspaceFingerprint)}}},
          {"ground", writeLayerReference(outdoor.ground)},
          {"surface", outdoor.surface ? writeLayerReference(*outdoor.surface) : Json(nullptr)},
          {"surfaceDate", outdoor.surfaceDate}, {"includeSurface", outdoor.includeSurface},
          {"cameraBudget", outdoor.cameraBudget}};
}

CameraPlacementBimLayout readBimLayout(const Json& data, const std::filesystem::path& directory) {
  requireKeys(data, {"source", "cameraBudget", "targets"});
  const auto& source = data.at("source");
  requireKeys(source, {"path", "fingerprint"});
  const auto path = util::pathFromUtf8(source.at("path").get<std::string>());
  if (!isBimSourcePath(path)) invalid("requires an IFC model or federation workspace path");
  const auto& budget = data.at("cameraBudget");
  if (!budget.is_number_unsigned() || budget.get<uint64_t>() > kCameraPlacementMaxCandidates)
    invalid("requires a camera budget from 1 to 32");
  const auto& targets = data.at("targets");
  if (!targets.is_array() || targets.size() > kCameraPlacementMaxTargets) invalid("requires a bounded BIM target array");

  CameraPlacementBimLayout layout{.sourcePath = (directory / path).lexically_normal(),
                                   .sourceFingerprint = readRevision(source.at("fingerprint")),
                                   .cameraBudget = budget.get<uint32_t>()};
  for (const auto& target : targets) {
    requireKeys(target, {"instanceId", "weight", "minimumPixelsPerMetre", "requiredViews", "requiredFraction"});
    const auto& views = target.at("requiredViews");
    if (!views.is_number_unsigned() || views.get<uint64_t>() > kCameraPlacementMaxCandidates ||
        !target.at("weight").is_number() || !target.at("minimumPixelsPerMetre").is_number() ||
        !target.at("requiredFraction").is_number())
      invalid("has an invalid BIM target coverage requirement");
    layout.targets.push_back({readTargetId(target.at("instanceId")), target.at("weight").get<double>(),
                              target.at("minimumPixelsPerMetre").get<double>(), views.get<uint32_t>(),
                              target.at("requiredFraction").get<double>()});
  }
  return layout;
}

Json writeBimLayout(const CameraPlacementBimLayout& layout, const std::filesystem::path& destination) {
  const auto source = std::filesystem::absolute(layout.sourcePath).lexically_normal();
  std::error_code error;
  if (source == destination || std::filesystem::equivalent(source, destination, error))
    invalid("cannot overwrite the BIM source with its layout recipe");
  auto requirements = layout.targets;
  std::ranges::sort(requirements, {}, &CameraPlacementTargetRequirement::instanceId);
  Json targets = Json::array();
  for (const auto& target : requirements) {
    targets.push_back({{"instanceId", target.instanceId}, {"weight", target.weight},
                       {"minimumPixelsPerMetre", target.minimumPixelsPerMetre}, {"requiredViews", target.requiredViews},
                       {"requiredFraction", target.requiredFraction}});
  }
  return {{"source", {{"path", storedPath(source, destination.parent_path())},
                      {"fingerprint", writeRevision(layout.sourceFingerprint)}}},
          {"cameraBudget", layout.cameraBudget}, {"targets", std::move(targets)}};
}

std::string readRecipeFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) invalid("recipe file could not be opened");
  const auto size = input.tellg();
  if (size < 0 || size > static_cast<std::streamoff>(kMaxRecipeBytes))
    invalid("recipe file exceeds the JSON byte limit");
  std::string content(static_cast<size_t>(size), '\0');
  input.seekg(0);
  if (!input.read(content.data(), static_cast<std::streamsize>(content.size())))
    invalid("recipe file could not be read");
  return content;
}

bool finite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

struct Polygon {
  // Clipping a triangle against six convex planes adds at most six vertices.
  std::array<glm::dvec3, 9> vertices;
  size_t size{};
};

bool clip(Polygon& polygon, glm::dvec3 normal, double offset = 0.0) {
  if (polygon.size == 0) return true;
  const auto distance = [&](const glm::dvec3 point) { return glm::dot(normal, point) + offset; };
  Polygon result;
  auto previous = polygon.vertices[polygon.size - 1];
  double previousDistance = distance(previous);
  if (!std::isfinite(previousDistance)) return false;
  for (size_t i = 0; i < polygon.size; ++i) {
    const auto point = polygon.vertices[i];
    const double currentDistance = distance(point);
    if (!std::isfinite(currentDistance)) return false;
    if ((previousDistance >= 0) != (currentDistance >= 0)) {
      const double magnitude = std::max(std::abs(previousDistance), std::abs(currentDistance));
      const double a = std::abs(previousDistance) / magnitude;
      const double b = std::abs(currentDistance) / magnitude;
      const double weight = a / (a + b);
      result.vertices[result.size++] = (1.0 - weight) * previous + weight * point;
    }
    if (currentDistance >= 0) result.vertices[result.size++] = point;
    previous = point;
    previousDistance = currentDistance;
  }
  // Avoid copying the unused, uninitialized vertices of a fixed-size polygon.
  std::copy_n(result.vertices.begin(), result.size, polygon.vertices.begin());
  polygon.size = result.size;
  return true;
}

double cross(glm::dvec2 a, glm::dvec2 b) {
  return a.x * b.y - a.y * b.x;
}

struct ProjectedPoint {
  glm::dvec2 pixel;
  double inverseDepth{};
};

struct TargetRaster {
  uint32_t width{}, height{};
  std::vector<float> nearestDepth;
  uint64_t chargedPixels{};

  bool rasterize(const ProjectedPoint& a, const ProjectedPoint& b, const ProjectedPoint& c) {
    const double signedArea = cross(b.pixel - a.pixel, c.pixel - a.pixel);
    const double area = std::abs(signedArea);
    if (area < 1e-12) return true;
    const double sign = signedArea > 0.0 ? 1.0 : -1.0;
    const auto first = [](double minimum, int extent) {
      return static_cast<int>(std::clamp(std::ceil(minimum - 0.5 - kSubpixelMargin), 0.0, double(extent)));
    };
    const auto last = [](double maximum, int extent) {
      return static_cast<int>(std::clamp(std::floor(maximum - 0.5 + kSubpixelMargin), -1.0, double(extent - 1)));
    };
    const int x0 = first(std::min({a.pixel.x, b.pixel.x, c.pixel.x}), int(width));
    const int x1 = last(std::max({a.pixel.x, b.pixel.x, c.pixel.x}), int(width));
    const int y0 = first(std::min({a.pixel.y, b.pixel.y, c.pixel.y}), int(height));
    const int y1 = last(std::max({a.pixel.y, b.pixel.y, c.pixel.y}), int(height));
    if (x0 > x1 || y0 > y1) return true;
    chargedPixels += uint64_t(x1 - x0 + 1) * uint64_t(y1 - y0 + 1);
    if (chargedPixels > kMaxPixelTests) return false;
    if (nearestDepth.empty()) nearestDepth.resize(size_t(width) * height);
    const auto edgeMargin = [](glm::dvec2 edge) {
      return -kSubpixelMargin * (std::abs(edge.x) + std::abs(edge.y));
    };
    const double minA = edgeMargin(c.pixel - b.pixel);
    const double minB = edgeMargin(a.pixel - c.pixel);
    const double minC = edgeMargin(b.pixel - a.pixel);
    const glm::dvec2 slope = ((c.pixel - b.pixel) * a.inverseDepth +
                              (a.pixel - c.pixel) * b.inverseDepth +
                              (b.pixel - a.pixel) * c.inverseDepth) / signedArea;
    // Reciprocal axial depth is linear over screen-space triangles. Bound the
    // nearest possible target depth over the whole quantization neighborhood.
    const double slopeMargin = kSubpixelMargin * (std::abs(slope.x) + std::abs(slope.y));
    for (int y = y0; y <= y1; ++y) {
      for (int x = x0; x <= x1; ++x) {
        const glm::dvec2 pixel(double(x) + 0.5, double(y) + 0.5);
        const double wa = sign * cross(c.pixel - b.pixel, pixel - b.pixel);
        const double wb = sign * cross(a.pixel - c.pixel, pixel - c.pixel);
        const double wc = sign * cross(b.pixel - a.pixel, pixel - a.pixel);
        if (wa < minA || wb < minB || wc < minC) continue;
        const double inverseDepth = (wa * a.inverseDepth + wb * b.inverseDepth + wc * c.inverseDepth) / area;
        const double depth = 1.0 / (inverseDepth + slopeMargin);
        if (!std::isfinite(depth) || depth <= 0 || depth > std::numeric_limits<float>::max()) return false;
        auto& nearest = nearestDepth[size_t(y) * width + size_t(x)];
        const auto sample = static_cast<float>(depth);
        if (nearest == 0 || sample < nearest) nearest = sample;
      }
    }
    return true;
  }
};

bool buildTargetRaster(const CameraPlacementCandidate& candidate,
                       std::span<const std::array<glm::dvec3, 3>> triangles, bool rasterize,
                       TargetRaster& raster, CameraTargetVisibilityResult& result) {
  if (triangles.empty()) return false;
  if (triangles.size() > kCameraPlacementMaxTargetTriangles) {
    result.analysisLimited = true;
    return false;
  }
  const auto& settings = candidate.settings;
  const auto& pose = candidate.frame.worldFromCamera;
  const glm::dvec3 origin(pose[3]);
  // Keep the geometric frame and range rejections conservative with float
  // depth and raster quantization.
  const auto nearDepth = std::max(settings.nearMeters * 0.5,
      settings.nearMeters - std::max(1e-6, settings.nearMeters * 1e-6));
  const auto farDepth = settings.farMeters + std::max(1e-6, settings.farMeters * 1e-6);
  const auto side = [&](double x, double y, double z) {
    return glm::dvec3(x, y, z) / std::max({std::abs(x), std::abs(y), std::abs(z)});
  };
  const std::array lateralPlanes{
      side(settings.fx, 0, -settings.cx - kSubpixelMargin),
      side(-settings.fx, 0, settings.cx - settings.width - kSubpixelMargin),
      side(0, -settings.fy, -settings.cy - kSubpixelMargin),
      side(0, settings.fy, settings.cy - settings.height - kSubpixelMargin)};
  bool hasInRange = false;
  bool hasInFrame = false;
  for (const auto& source : triangles) {
    Polygon polygon;
    polygon.size = source.size();
    for (size_t i = 0; i < source.size(); ++i) {
      const glm::dvec3 delta = source[i] - origin;
      polygon.vertices[i] = {glm::dot(delta, glm::dvec3(pose[0])), glm::dot(delta, glm::dvec3(pose[1])),
                             glm::dot(delta, glm::dvec3(pose[2]))};
      if (!finite(polygon.vertices[i])) return false;
    }
    if (!clip(polygon, {0, 0, -1}, -nearDepth) || !clip(polygon, {0, 0, 1}, farDepth)) return false;
    if (polygon.size == 0) continue;
    hasInRange = true;
    for (const auto plane : lateralPlanes) {
      if (!clip(polygon, plane)) return false;
    }
    if (polygon.size == 0) continue;
    hasInFrame = true;
    if (!rasterize) break;
    std::array<ProjectedPoint, 9> projected;
    for (size_t i = 0; i < polygon.size; ++i) {
      const auto point = polygon.vertices[i];
      const auto inverseDepth = -1.0 / point.z;
      const auto column = settings.fx * (point.x * inverseDepth) + settings.cx;
      const auto row = settings.cy - settings.fy * (point.y * inverseDepth);
      if (inverseDepth <= 0 || !std::isfinite(column) || !std::isfinite(row) ||
          column < -1.0 || column > settings.width + 1.0 || row < -1.0 || row > settings.height + 1.0)
        return false;
      projected[i] = {{column, row}, inverseDepth};
    }
    for (size_t i = 1; i + 1 < polygon.size; ++i) {
      if (!raster.rasterize(projected[0], projected[i], projected[i + 1])) {
        result.analysisLimited = true;
        return false;
      }
    }
  }
  if (!hasInRange) result.state = CameraTargetVisibility::OutsideRange;
  else if (!hasInFrame) result.state = CameraTargetVisibility::OutOfFrame;
  return !raster.nearestDepth.empty();
}

double occlusionTolerance(double targetDepth) {
  return std::max(0.0001, targetDepth * 0.00002);
}

bool withinRange(double depth, const SensorCameraSettings& settings) {
  return depth >= settings.nearMeters && depth <= settings.farMeters;
}

bool modelBlocks(double sceneDepth, double targetDepth, const SensorCameraSettings& settings) {
  const double tolerance = occlusionTolerance(targetDepth);
  return withinRange(targetDepth, settings) && std::isfinite(sceneDepth) && sceneDepth > 0 &&
         sceneDepth >= settings.nearMeters - tolerance && sceneDepth + tolerance < targetDepth;
}

} // namespace

bool isCameraPlacementSurfaceDate(std::string_view value) noexcept {
  if (value.size() != 4 && value.size() != 7 && value.size() != 10) return false;
  const auto decimal = [](std::string_view digits) {
    int number = 0;
    for (const char digit : digits) {
      if (digit < '0' || digit > '9') return -1;
      number = number * 10 + digit - '0';
    }
    return number;
  };
  const int year = decimal(value.substr(0, 4));
  if (year <= 0) return false;
  if (value.size() == 4) return true;
  if (value[4] != '-') return false;
  const int month = decimal(value.substr(5, 2));
  if (month < 1 || month > 12) return false;
  if (value.size() == 7) return true;
  if (value[7] != '-') return false;
  const int day = decimal(value.substr(8, 2));
  if (day <= 0) return false;
  return std::chrono::year_month_day(std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
                                     std::chrono::day(static_cast<unsigned>(day))).ok();
}

bool isCameraPlacementTargetRequirementValid(const CameraPlacementTargetRequirement& value) noexcept {
  return value.instanceId > 0 && value.weight > 0.0 && value.weight <= 1'000'000.0 &&
         value.minimumPixelsPerMetre >= 0.0 && value.minimumPixelsPerMetre <= 1'000'000.0 &&
         value.requiredViews > 0 && value.requiredViews <= kCameraPlacementMaxCandidates &&
         value.requiredFraction > 0.0 && value.requiredFraction <= 1.0;
}

CameraPlacementRecipe loadCameraPlacementRecipe(const std::filesystem::path& path) {
  try {
    const auto data = Json::parse(readRecipeFile(path));
    const auto& version = data.at("version");
    if (data.at("schema") != "container.camera-placement" ||
        !version.is_number_integer() || (version != 1 && version != 2 && version != 3))
      invalid("requires a version-1, version-2 or version-3 container.camera-placement recipe");
    const auto directory = std::filesystem::absolute(path).parent_path();
    CameraPlacementRecipe result;
    if (version == 1) {
      requireKeys(data, {"schema", "version", "labelPath", "labelSha256", "targetInstanceIds", "candidates"});
      const auto labelPath = util::pathFromUtf8(data.at("labelPath").get<std::string>());
      if (labelPath.empty()) invalid("requires a label map path");
      result.labelPath = (directory / labelPath).lexically_normal();
      result.labelSha256 = data.at("labelSha256").get<std::string>();
    } else if (version == 2) {
      requireKeys(data, {"schema", "version", "targetInstanceIds", "candidates", "outdoor"});
      result.outdoor = readOutdoor(data.at("outdoor"), directory);
    } else {
      requireKeys(data, {"schema", "version", "targetInstanceIds", "candidates", "bimLayout", "outdoor"});
      result.bimLayout = readBimLayout(data.at("bimLayout"), directory);
      if (const auto& outdoor = data.at("outdoor"); !outdoor.is_null()) result.outdoor = readOutdoor(outdoor, directory);
    }
    const auto& targets = data.at("targetInstanceIds");
    const auto& candidates = data.at("candidates");
    if (!targets.is_array() || targets.size() > kCameraPlacementMaxTargets ||
        !candidates.is_array() || candidates.size() > kCameraPlacementMaxCandidates)
      invalid("requires bounded candidate and target arrays");
    for (const auto& entry : targets) result.targetInstanceIds.push_back(readTargetId(entry));
    for (const auto& entry : candidates) {
      if (result.bimLayout) requireKeys(entry, {"name", "intrinsics", "worldFromCamera", "includedInLayout"});
      else requireKeys(entry, {"name", "intrinsics", "worldFromCamera"});
      const auto playback = parseSensorCameraPlayback(sensorSpec(entry.at("intrinsics"), entry.at("worldFromCamera")).dump());
      result.candidates.push_back({entry.at("name").get<std::string>(), playback.settings, playback.frames.front(),
                                   result.bimLayout ? entry.at("includedInLayout").get<bool>() : true});
    }
    validateRecipe(result);
    std::ranges::sort(result.targetInstanceIds);
    if (result.bimLayout) std::ranges::sort(result.bimLayout->targets, {}, &CameraPlacementTargetRequirement::instanceId);
    return result;
  } catch (const Json::exception& error) {
    invalid(error.what());
  }
}

void writeCameraPlacementRecipe(const std::filesystem::path& path, const CameraPlacementRecipe& recipe) {
  validateRecipe(recipe);
  const auto absolute = std::filesystem::absolute(path).lexically_normal();
  Json candidates = Json::array();
  for (const auto& candidate : recipe.candidates) {
    candidates.push_back({{"name", candidate.name}, {"intrinsics", intrinsicsJson(candidate.settings)},
                          {"worldFromCamera", matrixJson(candidate.frame.worldFromCamera)}});
    if (recipe.bimLayout) candidates.back()["includedInLayout"] = candidate.includedInLayout;
  }
  auto targetIds = recipe.targetInstanceIds;
  if (recipe.bimLayout) std::ranges::sort(targetIds);
  Json data{{"schema", "container.camera-placement"}, {"version", recipe.bimLayout ? 3 : recipe.outdoor ? 2 : 1},
            {"targetInstanceIds", std::move(targetIds)}, {"candidates", std::move(candidates)}};
  if (recipe.bimLayout) {
    data["bimLayout"] = writeBimLayout(*recipe.bimLayout, absolute);
    data["outdoor"] = recipe.outdoor ? writeOutdoor(*recipe.outdoor, absolute) : Json(nullptr);
  } else if (recipe.outdoor) {
    data["outdoor"] = writeOutdoor(*recipe.outdoor, absolute);
  } else {
    data["labelPath"] = storedPath(recipe.labelPath, absolute.parent_path());
    data["labelSha256"] = recipe.labelSha256;
  }
  util::writeFileAtomically(absolute, data.dump(2) + '\n');
}

void writeCameraPlacementSensorSpec(const std::filesystem::path& path, const CameraPlacementCandidate& candidate) {
  validateOptics(candidate);
  const auto spec = sensorSpec(intrinsicsJson(candidate.settings), matrixJson(candidate.frame.worldFromCamera));
  util::writeFileAtomically(std::filesystem::absolute(path).lexically_normal(), spec.dump(2) + '\n');
}

SensorCameraSettings fitCameraPlacementCalibration(const SensorCameraSettings& settings, uint32_t width, uint32_t height) {
  validateSensorCameraSettings(settings);
  auto result = settings;
  const auto sx = double(width) / settings.width;
  const auto sy = double(height) / settings.height;
  result.width = width;
  result.height = height;
  result.fx *= sx;
  result.cx *= sx;
  result.fy *= sy;
  result.cy *= sy;
  (void)sensorCameraProjection(result);
  return result;
}

CameraTargetVisibilityResult analyzeCameraTargetVisibility(
    const CameraPlacementCandidate& candidate, std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const float> axialDepth, uint64_t visiblePixels) {
  validateOptics(candidate);
  const auto& settings = candidate.settings;
  const size_t pixelCount = size_t(settings.width) * settings.height;
  if ((!axialDepth.empty() && axialDepth.size() != pixelCount) || visiblePixels > pixelCount)
    invalid("visibility evidence must match the calibrated image size");
  CameraTargetVisibilityResult result{.visiblePixels = visiblePixels};
  if (visiblePixels != 0) {
    result.state = CameraTargetVisibility::Visible;
    return result;
  }
  TargetRaster raster{settings.width, settings.height};
  if (!buildTargetRaster(candidate, triangles, !axialDepth.empty(), raster, result)) return result;

  for (size_t i = 0; i < raster.nearestDepth.size(); ++i) {
    const double expected = raster.nearestDepth[i];
    if (expected == 0) continue;
    ++result.projectedSamples;
    if (modelBlocks(axialDepth[i], expected, settings))
      ++result.closerDepthSamples;
    else
      ++result.unresolvedSamples;
  }
  if (result.projectedSamples >= kMinOcclusionSamples && result.unresolvedSamples == 0)
    result.state = CameraTargetVisibility::Occluded;
  return result;
}

CameraTargetVisibilityResult analyzeOutdoorCameraTargetVisibility(
    const CameraPlacementCandidate& candidate, std::span<const std::array<glm::dvec3, 3>> triangles,
    std::span<const float> axialDepth, std::span<const uint32_t> instanceIds,
    uint32_t targetInstanceId, const CameraPlacementTerrainQuery& terrainQuery) {
  validateOptics(candidate);
  const auto& settings = candidate.settings;
  const size_t pixelCount = size_t(settings.width) * settings.height;
  if (axialDepth.size() != pixelCount || instanceIds.size() != pixelCount || !targetInstanceId || !terrainQuery)
    invalid("outdoor evaluation requires a terrain query, a target ID and calibrated model depth and ID rasters");

  CameraTargetVisibilityResult result;
  result.renderedVisiblePixels = std::ranges::count(instanceIds, targetInstanceId);
  TargetRaster raster{settings.width, settings.height};
  const bool projected = buildTargetRaster(candidate, triangles, true, raster, result);
  if (!projected && !result.renderedVisiblePixels) return result;
  result.state = CameraTargetVisibility::Ambiguous;

  const auto& pose = candidate.frame.worldFromCamera;
  const glm::dvec3 origin(pose[3]);
  const glm::dvec3 forward = -glm::dvec3(pose[2]);
  const auto rayDirection = [&](size_t pixel) {
    const auto column = double(pixel % settings.width) + 0.5;
    const auto row = double(pixel / settings.width) + 0.5;
    return forward + glm::dvec3(pose[0]) * ((column - settings.cx) / settings.fx) +
        glm::dvec3(pose[1]) * ((settings.cy - row) / settings.fy);
  };

  double nearestWitness = std::numeric_limits<double>::infinity();
  const auto recordBlock = [&](double depth, CameraCoverageObstruction witness) {
    ++result.closerDepthSamples;
    if (depth < nearestWitness) {
      nearestWitness = depth;
      result.obstruction = witness;
    }
  };
  // Limit terrain traversal per target, independent of the model raster
  // budget. The omitted rays cannot establish complete target occlusion.
  constexpr size_t kMaxTerrainRays = 65'536;
  size_t terrainRays = 0;
  for (size_t pixel = 0; pixel < pixelCount; ++pixel) {
    const bool labelled = instanceIds[pixel] == targetInstanceId;
    const double expected = projected ? raster.nearestDepth[pixel] : 0.0;
    if (!labelled && expected == 0.0) continue;
    ++result.projectedSamples;
    const double actual = axialDepth[pixel];
    const double targetDepth = labelled ? actual : expected;
    if (!withinRange(targetDepth, settings)) {
      ++result.unresolvedSamples;
      continue;
    }
    const auto ray = rayDirection(pixel);
    if (!labelled && modelBlocks(actual, targetDepth, settings)) {
      recordBlock(actual, {CameraCoverageObstructionKind::Model, origin + ray * actual});
      continue;
    }
    if (terrainRays == kMaxTerrainRays) {
      result.analysisLimited = true;
      ++result.unresolvedSamples;
      continue;
    }
    ++terrainRays;
    const auto terrain = terrainQuery(origin, origin + ray * targetDepth);
    if (terrain.obstruction && finite(terrain.obstruction->worldMetres)) {
      const auto depth = glm::dot(terrain.obstruction->worldMetres - origin, forward);
      if (depth >= 0.0 && depth + occlusionTolerance(targetDepth) < targetDepth) {
        recordBlock(depth, *terrain.obstruction);
        continue;
      }
    }
    if (terrain.missingElevation) {
      ++result.missingElevationSamples;
      ++result.unresolvedSamples;
    } else if (labelled) {
      ++result.visiblePixels;
    } else {
      ++result.unresolvedSamples;
    }
  }
  if (result.visiblePixels != 0) result.state = CameraTargetVisibility::Visible;
  else if (projected && result.projectedSamples >= kMinOcclusionSamples && result.unresolvedSamples == 0)
    result.state = CameraTargetVisibility::Occluded;
  else if (result.missingElevationSamples || result.analysisLimited)
    result.state = CameraTargetVisibility::Unknown;
  return result;
}

CameraPlacementLayout selectCameraPlacementLayout(
    std::span<const CameraPlacementCoverageTarget> targets,
    std::span<const CameraTargetVisibilityResult> evidence, size_t candidateCount, size_t cameraBudget) {
  if (targets.size() > kCameraPlacementMaxTargets || candidateCount > kCameraPlacementMaxCandidates ||
      cameraBudget > candidateCount || evidence.size() != candidateCount * targets.size())
    invalid("layout evidence and budget do not match the candidate and target counts");
  std::unordered_set<uint32_t> ids;
  double totalWeight = 0.0;
  for (const auto& target : targets) {
    if (!target.instanceId || !ids.insert(target.instanceId).second ||
        !std::isfinite(target.weight) || target.weight <= 0.0)
      invalid("layout targets require unique positive IDs and finite positive weights");
    totalWeight += target.weight;
  }
  if (!std::isfinite(totalWeight)) invalid("layout target weight sum is too large");

  const auto covers = [&](size_t candidate, size_t target) {
    return evidence[candidate * targets.size() + target].state == CameraTargetVisibility::Visible;
  };
  std::vector<uint8_t> selected(candidateCount), covered(targets.size());
  CameraPlacementLayout result;
  for (size_t step = 0; step < cameraBudget; ++step) {
    size_t best = candidateCount;
    double bestGain = 0.0;
    for (size_t candidate = 0; candidate < candidateCount; ++candidate) {
      if (selected[candidate]) continue;
      double gain = 0.0;
      for (size_t target = 0; target < targets.size(); ++target) {
        if (!covered[target] && covers(candidate, target)) gain += targets[target].weight;
      }
      if (gain > bestGain) {
        bestGain = gain;
        best = candidate;
      }
    }
    if (best == candidateCount) break;
    selected[best] = true;
    auto& chosen = result.steps.emplace_back(CameraPlacementLayoutStep{.candidateIndex = best, .gain = bestGain});
    result.coveredWeight += bestGain;
    for (size_t target = 0; target < targets.size(); ++target) {
      if (!covered[target] && covers(best, target)) {
        covered[target] = true;
        chosen.newlyCoveredTargetIds.push_back(targets[target].instanceId);
      }
    }
  }
  for (size_t target = 0; target < targets.size(); ++target) {
    if (!covered[target]) result.uncoveredTargetIds.push_back(targets[target].instanceId);
  }
  return result;
}

} // namespace container::robotics
