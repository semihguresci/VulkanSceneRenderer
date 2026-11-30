#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

namespace container::renderer {

struct BimModelCompareBounds {
  bool valid{false};
  glm::vec3 min{0.0f};
  glm::vec3 max{0.0f};
};

struct BimModelCompareProperty {
  std::string set{};
  std::string name{};
  std::string value{};
};

struct BimModelCompareElement {
  std::string guid{};
  std::string sourceId{};
  std::string ifcClass{};
  std::string type{};
  std::string storey{};
  std::string material{};
  BimModelCompareBounds bounds{};
  // Rigid world-from-local transform with translation in metres.
  std::optional<glm::dmat4> placementMeters{};
  // Triangles in local metres when placement is supplied, otherwise world metres.
  std::vector<std::array<glm::dvec3, 3>> triangles{};
  bool shapeAvailable{};
  std::vector<BimModelCompareProperty> properties{};
  std::string displayName{};
  // Semantic-only objects can carry properties and placement without a body.
  bool expectsGeometry{true};
};

enum class BimModelCompareChangeKind : uint32_t {
  Added = 0,
  Removed = 1,
  ChangedType = 2,
  ChangedStorey = 3,
  ChangedMaterial = 4,
  ChangedBounds = 5,
  ChangedPlacement,
  ChangedShape,
  ChangedProperty,
  AmbiguousIdentity,
  PlacementUnavailable,
  ShapeUnavailable,
};

struct BimModelCompareOptions {
  // Bounds use their input coordinate units. Pose and mesh use metres/radians.
  float boundsTolerance{0.001f};
  double lengthToleranceMeters{0.001};
  double angleToleranceRadians{0.0001745329252};
  std::string propertySet{};
  // Stable source IDs support legacy inputs. IFC STEP labels are file-local.
  bool allowSourceIdFallback{true};
  // Also report unavailable geometry for legacy elements without shape or pose.
  bool reportUnavailableGeometry{false};
};

struct BimModelCompareChange {
  BimModelCompareChangeKind kind{BimModelCompareChangeKind::Added};
  std::string identity{};
  size_t beforeIndex{std::numeric_limits<size_t>::max()};
  size_t afterIndex{std::numeric_limits<size_t>::max()};
  std::string beforeValue{};
  std::string afterValue{};
  std::string propertySet{};
  std::string propertyName{};
};

struct BimModelCompareResult {
  std::vector<BimModelCompareChange> changes{};
};

// Throws std::runtime_error when stop is requested.
[[nodiscard]] BimModelCompareResult compareBimModels(
    std::span<const BimModelCompareElement> before,
    std::span<const BimModelCompareElement> after,
    const BimModelCompareOptions& options = {}, std::stop_token stop = {});

} // namespace container::renderer
