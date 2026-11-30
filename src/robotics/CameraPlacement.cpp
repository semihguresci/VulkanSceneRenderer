#include "Container/robotics/CameraPlacement.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"

#include <glm/geometric.hpp>
#include <glm/vec2.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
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
constexpr size_t kMaxTargetTriangles = 500'000;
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

void validateRecipe(const CameraPlacementRecipe& recipe) {
  if (recipe.labelPath.empty()) invalid("requires a label map path");
  if (recipe.labelSha256.size() != 64 || recipe.labelSha256.find_first_not_of("0123456789abcdef") != std::string::npos)
    invalid("requires a lowercase SHA-256 digest of the canonical label map");
  if (recipe.candidates.size() > kCameraPlacementMaxCandidates ||
      recipe.targetInstanceIds.size() > kCameraPlacementMaxTargets)
    invalid("exceeds the candidate or target count limit");
  std::unordered_set<uint32_t> targets;
  for (const auto id : recipe.targetInstanceIds) {
    if (id == 0 || !targets.insert(id).second)
      invalid("requires unique positive UINT32 target instance IDs");
  }
  for (const auto& candidate : recipe.candidates) {
    if (candidate.name.empty() || candidate.name.size() > 256)
      invalid("requires candidate names of 1 to 256 UTF-8 bytes");
    validateOptics(candidate);
  }
}

uint32_t readTargetId(const Json& value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<uint32_t>::max())
    invalid("requires UINT32 target instance IDs");
  return value.get<uint32_t>();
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

} // namespace

CameraPlacementRecipe loadCameraPlacementRecipe(const std::filesystem::path& path) {
  try {
    const auto data = Json::parse(readRecipeFile(path));
    requireKeys(data, {"schema", "version", "labelPath", "labelSha256", "targetInstanceIds", "candidates"});
    if (data.at("schema") != "container.camera-placement" ||
        !data.at("version").is_number_integer() || data.at("version") != 1)
      invalid("requires a version-1 container.camera-placement recipe");
    auto labelPath = util::pathFromUtf8(data.at("labelPath").get<std::string>());
    if (labelPath.empty()) invalid("requires a label map path");
    CameraPlacementRecipe result{
        .labelPath = (std::filesystem::absolute(path).parent_path() / labelPath).lexically_normal(),
        .labelSha256 = data.at("labelSha256").get<std::string>()};
    const auto& targets = data.at("targetInstanceIds");
    const auto& candidates = data.at("candidates");
    if (!targets.is_array() || targets.size() > kCameraPlacementMaxTargets ||
        !candidates.is_array() || candidates.size() > kCameraPlacementMaxCandidates)
      invalid("requires bounded candidate and target arrays");
    for (const auto& entry : targets) result.targetInstanceIds.push_back(readTargetId(entry));
    for (const auto& entry : candidates) {
      requireKeys(entry, {"name", "intrinsics", "worldFromCamera"});
      const auto playback = parseSensorCameraPlayback(sensorSpec(entry.at("intrinsics"), entry.at("worldFromCamera")).dump());
      result.candidates.push_back({entry.at("name").get<std::string>(), playback.settings, playback.frames.front()});
    }
    validateRecipe(result);
    std::ranges::sort(result.targetInstanceIds);
    return result;
  } catch (const Json::exception& error) {
    invalid(error.what());
  }
}

void writeCameraPlacementRecipe(const std::filesystem::path& path, const CameraPlacementRecipe& recipe) {
  validateRecipe(recipe);
  const auto absolute = std::filesystem::absolute(path).lexically_normal();
  const auto label = std::filesystem::absolute(recipe.labelPath).lexically_normal();
  const auto relative = label.lexically_relative(absolute.parent_path());
  const auto utf8 = (relative.empty() ? label : relative).generic_u8string();
  Json candidates = Json::array();
  for (const auto& candidate : recipe.candidates) {
    candidates.push_back({{"name", candidate.name}, {"intrinsics", intrinsicsJson(candidate.settings)},
                          {"worldFromCamera", matrixJson(candidate.frame.worldFromCamera)}});
  }
  const Json data{{"schema", "container.camera-placement"}, {"version", 1},
                  {"labelPath", std::string(utf8.begin(), utf8.end())}, {"labelSha256", recipe.labelSha256},
                  {"targetInstanceIds", recipe.targetInstanceIds}, {"candidates", std::move(candidates)}};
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
  if (triangles.empty()) return result;
  if (triangles.size() > kMaxTargetTriangles) {
    result.analysisLimited = true;
    return result;
  }

  const auto& pose = candidate.frame.worldFromCamera;
  const glm::dvec3 origin(pose[3]);
  // Expand the axial and lateral planes slightly to keep near-boundary
  // triangle classifications conservative with float depth and projections.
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
  TargetRaster raster{settings.width, settings.height};
  bool hasInRange = false;
  bool hasInFrame = false;
  for (const auto& source : triangles) {
    Polygon polygon;
    polygon.size = source.size();
    for (size_t i = 0; i < source.size(); ++i) {
      const glm::dvec3 delta = source[i] - origin;
      polygon.vertices[i] = {glm::dot(delta, glm::dvec3(pose[0])), glm::dot(delta, glm::dvec3(pose[1])),
                             glm::dot(delta, glm::dvec3(pose[2]))};
      if (!finite(polygon.vertices[i])) return result;
    }
    if (!clip(polygon, {0, 0, -1}, -nearDepth) || !clip(polygon, {0, 0, 1}, farDepth)) return result;
    if (polygon.size == 0) continue;
    hasInRange = true;
    for (const auto plane : lateralPlanes) {
      if (!clip(polygon, plane)) return result;
    }
    if (polygon.size == 0) continue;
    hasInFrame = true;
    if (axialDepth.empty()) break;
    std::array<ProjectedPoint, 9> projected;
    for (size_t i = 0; i < polygon.size; ++i) {
      const auto point = polygon.vertices[i];
      const auto inverseDepth = -1.0 / point.z;
      const auto column = settings.fx * (point.x * inverseDepth) + settings.cx;
      const auto row = settings.cy - settings.fy * (point.y * inverseDepth);
      if (inverseDepth <= 0 || !std::isfinite(column) || !std::isfinite(row) ||
          column < -1.0 || column > settings.width + 1.0 || row < -1.0 || row > settings.height + 1.0)
        return result;
      projected[i] = {{column, row}, inverseDepth};
    }
    for (size_t i = 1; i + 1 < polygon.size; ++i) {
      if (!raster.rasterize(projected[0], projected[i], projected[i + 1])) {
        result.analysisLimited = true;
        return result;
      }
    }
  }
  if (!hasInRange) result.state = CameraTargetVisibility::OutsideRange;
  else if (!hasInFrame) result.state = CameraTargetVisibility::OutOfFrame;
  if (raster.nearestDepth.empty()) return result;

  for (size_t i = 0; i < raster.nearestDepth.size(); ++i) {
    const double expected = raster.nearestDepth[i];
    if (expected == 0) continue;
    ++result.projectedSamples;
    const double actual = axialDepth[i];
    const double tolerance = std::max(0.0001, expected * 0.00002);
    const bool targetInRange = expected >= settings.nearMeters && expected <= settings.farMeters;
    if (targetInRange && std::isfinite(actual) && actual > 0 &&
        actual >= settings.nearMeters - tolerance && actual + tolerance < expected)
      ++result.closerDepthSamples;
    else
      ++result.unresolvedSamples;
  }
  if (result.projectedSamples >= kMinOcclusionSamples && result.unresolvedSamples == 0)
    result.state = CameraTargetVisibility::Occluded;
  return result;
}

} // namespace container::robotics
