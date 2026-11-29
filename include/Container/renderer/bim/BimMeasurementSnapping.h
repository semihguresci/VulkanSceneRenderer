#pragma once

#include "Container/common/CommonMath.h"

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace container::geometry {
struct Vertex;
}

namespace container::renderer {

struct MeasurementSurfaceTriangle;

enum class BimSnapKind : uint32_t {
  None,
  Vertex,
  EdgeMidpoint,
  FaceCenter,
  BoundsCorner,
  BoundsCenter,
  FloorElevation,
};

struct BimSnapCandidate {
  BimSnapKind kind{BimSnapKind::None};
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  glm::vec3 worldPosition{0.0f};
  float screenDistancePixels{std::numeric_limits<float>::max()};
  std::string label{};
};

struct BimMeasurementResult {
  float distance{0.0f};
  float horizontalDistance{0.0f};
  float elevationDelta{0.0f};
  float angleDegrees{0.0f};
  float polygonArea{0.0f};
};

struct BimBoundsSnapInput {
  uint32_t objectIndex{std::numeric_limits<uint32_t>::max()};
  glm::vec3 min{0.0f};
  glm::vec3 max{0.0f};
  float floorElevation{0.0f};
  float screenDistancePixels{std::numeric_limits<float>::max()};
  std::string label{};
  bool includeFloorElevation{true};
};

[[nodiscard]] std::optional<BimSnapCandidate> BestBimSnapCandidate(
    std::span<const BimSnapCandidate> candidates,
    float maxScreenDistancePixels, std::span<const BimSnapKind> allowedKinds);

[[nodiscard]] BimMeasurementResult ComputeBimMeasurement(glm::vec3 a,
                                                         glm::vec3 b);

[[nodiscard]] float ComputeBimAngleDegrees(glm::vec3 a, glm::vec3 vertex,
                                           glm::vec3 c);

[[nodiscard]] float ComputeBimPolygonArea(std::span<const glm::vec3> points,
                                          glm::vec3 normalHint);

[[nodiscard]] std::vector<BimSnapCandidate>
BuildBimBoundsSnapCandidates(const BimBoundsSnapInput &bounds);

enum class MeasurementSnapKind : uint32_t {
  HitPoint,
  Vertex,
  Edge,
  EdgeMidpoint,
  FaceInterior,
  BoundsCorner,
  BoundsCenter,
};

enum class MeasurementTriangleCullMode {
  None,
  Back,
  Front,
};

struct MeasurementSurfaceHit {
  std::array<glm::dvec3, 3> triangle{};
  glm::dvec3 worldPosition{0.0};
  double distance{std::numeric_limits<double>::infinity()};
  glm::dvec3 barycentric{0.0};
  uint32_t firstIndex{std::numeric_limits<uint32_t>::max()};
};

struct MeasurementSourceFace {
  std::array<glm::dvec3, 3> localPositions;
  std::array<glm::dvec3, 3> worldPositions;
  std::array<glm::dvec3, 2> worldEdges;
  uint32_t sourceFirstIndex{};
};

struct MeasurementSnapPoint {
  MeasurementSnapKind kind{MeasurementSnapKind::HitPoint};
  glm::dvec3 worldPosition{0.0};
  double screenDistancePixels{0.0};
  // Full source geometry in world space. Screen clipping only affects the
  // snap position, not the direction of a picked edge or planar facet.
  std::optional<std::array<glm::dvec3, 2>> worldEdge{};
  std::optional<std::array<glm::dvec3, 3>> worldFace{};
};

struct MeasurementProjectedPoint {
  glm::dvec2 screenPixels{0.0};
  double depth{0.0};
};

struct MeasurementPickRay {
  glm::dvec3 origin{0.0};
  glm::dvec3 direction{0.0};
};

[[nodiscard]] std::optional<MeasurementPickRay> MakeMeasurementPickRay(
    const glm::dmat4 &inverseViewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels);

[[nodiscard]] bool MeasurementRayMayReachSphere(
    const MeasurementPickRay &ray, glm::vec4 worldSphere, double nearestDistance);

[[nodiscard]] std::optional<MeasurementSurfaceHit> IntersectMeasurementTriangle(
    glm::dvec3 rayOrigin, glm::dvec3 rayDirection,
    const std::array<glm::dvec3, 3> &localTriangle,
    const glm::dmat4 &worldFromLocal,
    MeasurementTriangleCullMode cullMode = MeasurementTriangleCullMode::None);

[[nodiscard]] std::optional<MeasurementSourceFace> ReadMeasurementSourceFace(
    std::span<const container::geometry::Vertex> sourceVertices,
    std::span<const uint32_t> sourceIndices, size_t sourceFirstIndex,
    std::span<const container::geometry::Vertex> posedVertices,
    std::span<const uint32_t> posedIndices, size_t posedFirstIndex,
    const glm::dmat4 &worldFromLocal);

// Draw geometry may contain pose-expanded indices. Its corresponding source
// range provides stable face IDs and glTF connectivity independently of pose.
void VisitMeasurementSurfaceTriangles(
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices, uint32_t drawFirstIndex, uint32_t indexCount,
    uint32_t sourceFirstIndex, const glm::dmat4 &worldFromLocal,
    std::span<const uint32_t> sourceIndices,
    const std::function<void(const MeasurementSurfaceTriangle &)> &visitor,
    std::span<const uint32_t> topologyVertexIds = {});

void AppendMeasurementSurfaceTriangles(
    std::vector<MeasurementSurfaceTriangle> &triangles,
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices, uint32_t drawFirstIndex, uint32_t indexCount,
    uint32_t sourceFirstIndex, const glm::dmat4 &worldFromLocal,
    std::span<const uint32_t> sourceIndices,
    std::span<const uint32_t> topologyVertexIds = {},
    uint32_t rawDrawIndex = std::numeric_limits<uint32_t>::max());

[[nodiscard]] std::optional<MeasurementProjectedPoint> ProjectMeasurementPoint(
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec3 worldPosition);

[[nodiscard]] std::optional<std::array<MeasurementProjectedPoint, 2>> ProjectMeasurementSegment(
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec3 worldStart, glm::dvec3 worldEnd);

[[nodiscard]] std::optional<MeasurementSnapPoint> ResolveMeasurementSnap(
    const MeasurementSurfaceHit &surface, MeasurementSnapKind kind,
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels, double radiusPixels,
    const std::function<bool(glm::dvec3)> &isVisible = {});

[[nodiscard]] std::optional<MeasurementSnapPoint> ResolveMeasurementBoundsSnap(
    MeasurementSnapKind kind, glm::dvec3 min, glm::dvec3 max,
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels, double radiusPixels);

} // namespace container::renderer
