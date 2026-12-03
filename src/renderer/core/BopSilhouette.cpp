#include "Container/renderer/core/BopSilhouette.h"

#include "Container/renderer/core/BopModelGeometry.h"
#include "Container/robotics/SensorCamera.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

using ClipPolygon = std::array<glm::dvec3, 5>;

size_t clipDepth(std::span<const glm::dvec3> polygon, ClipPolygon& output,
                 double plane, bool nearPlane) {
  if (polygon.empty()) return 0;
  const auto distance = [plane, nearPlane](glm::dvec3 point) {
    return nearPlane ? point.z - plane : plane - point.z;
  };
  size_t count = 0;
  auto previous = polygon.back();
  auto previousDistance = distance(previous);
  for (const auto point : polygon) {
    const auto currentDistance = distance(point);
    if ((previousDistance < 0.0) != (currentDistance < 0.0)) {
      const auto fraction = previousDistance / (previousDistance - currentDistance);
      auto cut = previous + (point - previous) * fraction;
      cut.z = plane;
      output[count++] = cut;
    }
    if (currentDistance >= 0.0) output[count++] = point;
    previous = point;
    previousDistance = currentDistance;
  }
  return count;
}

double edge(glm::dvec2 a, glm::dvec2 b, glm::dvec2 point) {
  return (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x);
}

bool coversEdge(glm::dvec2 a, glm::dvec2 b, glm::dvec2 point) {
  const double side = edge(a, b, point);
  // Shared triangle edges follow the top-left coverage rule.
  return side > 0.0 || (side == 0.0 && (b.y < a.y || (b.y == a.y && b.x > a.x)));
}

struct Raster {
  explicit Raster(int32_t width, int32_t height)
      : width(width), height(height), covered((size_t(3 * width) * (3 * height) + 7) / 8) {
    result.inFrameMask.resize((size_t(width) * height + 7) / 8);
  }

  void mark(int32_t x, int32_t y) {
    const size_t index = size_t(y) * (3 * width) + x;
    if (!setBit(covered, index)) return;
    ++result.allPixels;
    minX = std::min(minX, x);
    minY = std::min(minY, y);
    maxX = std::max(maxX, x);
    maxY = std::max(maxY, y);
    if (x >= width && x < 2 * width && y >= height && y < 2 * height)
      setBit(result.inFrameMask, size_t(y - height) * width + (x - width));
  }

  void draw(glm::dvec2 a, glm::dvec2 b, glm::dvec2 c, bool doubleSided) {
    const double area = edge(a, b, c);
    if (!std::isfinite(area) || area == 0.0 || (area > 0.0 && !doubleSided))
      return;
    if (area < 0.0) std::swap(b, c);
    const auto lower = [](double coordinate, int32_t limit) {
      return static_cast<int32_t>(std::clamp(std::ceil(coordinate - 0.5), 0.0, double(limit)));
    };
    const auto upper = [](double coordinate, int32_t limit) {
      return static_cast<int32_t>(std::clamp(std::floor(coordinate - 0.5), -1.0, double(limit - 1)));
    };
    const auto left = lower(std::min({a.x, b.x, c.x}), 3 * width);
    const auto right = upper(std::max({a.x, b.x, c.x}), 3 * width);
    const auto top = lower(std::min({a.y, b.y, c.y}), 3 * height);
    const auto bottom = upper(std::max({a.y, b.y, c.y}), 3 * height);
    for (int32_t y = top; y <= bottom; ++y) {
      for (int32_t x = left; x <= right; ++x) {
        const glm::dvec2 centre(double(x) + 0.5, double(y) + 0.5);
        if (coversEdge(a, b, centre) && coversEdge(b, c, centre) && coversEdge(c, a, centre))
          mark(x, y);
      }
    }
  }

  BopSilhouette finish() {
    if (result.allPixels)
      result.bbox = {minX - width, minY - height, maxX - minX, maxY - minY};
    return std::move(result);
  }

private:
  static bool setBit(std::vector<uint8_t>& bits, size_t pixel) {
    const auto bit = static_cast<uint8_t>(1u << (pixel % 8));
    auto& byte = bits[pixel / 8];
    if (byte & bit) return false;
    byte |= bit;
    return true;
  }

  int32_t width, height;
  int32_t minX{std::numeric_limits<int32_t>::max()}, minY{std::numeric_limits<int32_t>::max()};
  int32_t maxX{-1}, maxY{-1};
  std::vector<uint8_t> covered;
  BopSilhouette result;
};

} // namespace

BopSilhouette rasterizeBopSilhouette(
    const BopGeometryModel& model, const robotics::SensorCameraSettings& settings,
    const glm::dmat4& cameraFromModel) {
  robotics::validateSensorCameraSettings(settings);
  if (model.indices.size() % 3 != 0 || model.doubleSided.size() != model.indices.size() / 3)
    throw std::invalid_argument("BOP silhouette requires an indexed triangle model");
  std::vector<glm::dvec3> cameraVertices;
  cameraVertices.reserve(model.positionsMeters.size());
  for (const auto vertex : model.positionsMeters) {
    const auto camera = cameraFromModel * glm::dvec4(vertex, 1.0);
    if (!std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z))
      throw std::invalid_argument("BOP silhouette has a nonfinite camera-space position");
    cameraVertices.emplace_back(camera.x, -camera.y, -camera.z);
  }
  const auto project = [&](glm::dvec3 point) {
    return glm::dvec2(settings.fx * (point.x / point.z) + settings.cx + settings.width,
                      settings.fy * (point.y / point.z) + settings.cy + settings.height);
  };
  Raster raster(static_cast<int32_t>(settings.width), static_cast<int32_t>(settings.height));
  for (size_t face = 0; face < model.doubleSided.size(); ++face) {
    const auto index = face * 3;
    const std::array triangle{cameraVertices.at(model.indices[index]), cameraVertices.at(model.indices[index + 1]),
                              cameraVertices.at(model.indices[index + 2])};
    ClipPolygon nearClipped{}, clipped{};
    const auto nearCount = clipDepth(triangle, nearClipped, settings.nearMeters, true);
    const auto count = clipDepth(std::span(nearClipped).first(nearCount), clipped, settings.farMeters, false);
    if (count < 3) continue;
    const auto first = project(clipped[0]);
    for (size_t corner = 1; corner + 1 < count; ++corner)
      raster.draw(first, project(clipped[corner]), project(clipped[corner + 1]), model.doubleSided[face]);
  }
  return raster.finish();
}

} // namespace container::renderer
