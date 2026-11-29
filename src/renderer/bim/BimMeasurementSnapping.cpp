#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/geometry/Vertex.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementAngle.h"

#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <string_view>
#include <utility>

namespace container::renderer {

void VisitMeasurementSurfaceTriangles(
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices, uint32_t drawFirstIndex, uint32_t indexCount,
    uint32_t sourceFirstIndex, const glm::dmat4 &worldFromLocal,
    std::span<const uint32_t> sourceIndices,
    const std::function<void(const MeasurementSurfaceTriangle &)> &visitor,
    std::span<const uint32_t> topologyVertexIds) {
  if (drawFirstIndex >= indices.size() || sourceFirstIndex >= sourceIndices.size())
    return;
  const size_t count = std::min({size_t(indexCount), indices.size() - drawFirstIndex,
                                 sourceIndices.size() - sourceFirstIndex});
  for (size_t offset = 0; offset + 2 < count; offset += 3) {
    MeasurementSurfaceTriangle triangle{};
    triangle.id = static_cast<uint32_t>(sourceFirstIndex + offset);
    bool valid = true;
    for (size_t corner = 0; corner < 3; ++corner) {
      const uint32_t drawVertex = indices[drawFirstIndex + offset + corner];
      if (drawVertex >= vertices.size()) {
        valid = false;
        break;
      }
      const uint32_t sourceVertex = sourceIndices[sourceFirstIndex + offset + corner];
      triangle.vertexIds[corner] = sourceVertex;
      if (sourceVertex < topologyVertexIds.size() &&
          topologyVertexIds[sourceVertex] != std::numeric_limits<uint32_t>::max())
        triangle.vertexIds[corner] = topologyVertexIds[sourceVertex];
      const glm::dvec3 position(worldFromLocal *
          glm::dvec4(glm::dvec3(vertices[drawVertex].position), 1.0));
      if (!std::isfinite(position.x) || !std::isfinite(position.y) ||
          !std::isfinite(position.z)) {
        valid = false;
        break;
      }
      triangle.worldPositions[corner] = position;
    }
    if (valid) visitor(triangle);
  }
}

void AppendMeasurementSurfaceTriangles(
    std::vector<MeasurementSurfaceTriangle> &triangles,
    std::span<const container::geometry::Vertex> vertices,
    std::span<const uint32_t> indices, uint32_t drawFirstIndex, uint32_t indexCount,
    uint32_t sourceFirstIndex, const glm::dmat4 &worldFromLocal,
    std::span<const uint32_t> sourceIndices,
    std::span<const uint32_t> topologyVertexIds, uint32_t rawDrawIndex) {
  VisitMeasurementSurfaceTriangles(vertices, indices, drawFirstIndex, indexCount,
      sourceFirstIndex, worldFromLocal, sourceIndices,
      [&](MeasurementSurfaceTriangle triangle) {
        triangle.rawDrawIndex = rawDrawIndex;
        triangles.push_back(triangle);
      },
      topologyVertexIds);
}

namespace {

constexpr float kRadiansToDegrees = 57.29577951308232f;
constexpr double kMeasurementTolerance = 64.0 * std::numeric_limits<double>::epsilon();

[[nodiscard]] bool IsFinite(glm::vec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) &&
         std::isfinite(value.z);
}

[[nodiscard]] bool IsFinite(glm::dvec3 value) {
  return std::isfinite(value.x) && std::isfinite(value.y) &&
         std::isfinite(value.z);
}

[[nodiscard]] bool IsValidViewport(glm::dvec2 viewportPixels) {
  return std::isfinite(viewportPixels.x) && viewportPixels.x > 0.0 &&
         std::isfinite(viewportPixels.y) && viewportPixels.y > 0.0;
}

[[nodiscard]] std::optional<MeasurementProjectedPoint>
ProjectMeasurementClipPoint(glm::dvec4 clip, glm::dvec2 viewportPixels) {
  if (!std::isfinite(clip.w) || clip.w <= 0.0) {
    return std::nullopt;
  }
  const glm::dvec3 ndc = glm::dvec3(clip) / clip.w;
  if (!IsFinite(ndc) || std::abs(ndc.x) > 1.0 + kMeasurementTolerance ||
      std::abs(ndc.y) > 1.0 + kMeasurementTolerance ||
      ndc.z < -kMeasurementTolerance || ndc.z > 1.0 + kMeasurementTolerance) {
    return std::nullopt;
  }

  // Scene rendering flips Y with the negative-height viewport. Reverse-Z
  // depth is already in Vulkan's [0, 1] range after the perspective divide.
  return MeasurementProjectedPoint{
      .screenPixels = glm::dvec2(std::clamp(ndc.x, -1.0, 1.0) * 0.5 + 0.5,
                                 0.5 - std::clamp(ndc.y, -1.0, 1.0) * 0.5) *
                      viewportPixels,
      .depth = std::clamp(ndc.z, 0.0, 1.0),
  };
}

[[nodiscard]] std::array<double, 6> ClipPlaneDistances(glm::dvec4 point) {
  return {point.w + point.x, point.w - point.x, point.w + point.y,
          point.w - point.y, point.z, point.w - point.z};
}

struct ClippedMeasurementSegment {
  std::array<MeasurementProjectedPoint, 2> endpoints;
  glm::dvec2 sourceRange;
  glm::dvec2 clipWeights;
};

[[nodiscard]] std::optional<ClippedMeasurementSegment> ClipProjectMeasurementSegment(
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels, glm::dvec3 a, glm::dvec3 b) {
  const glm::dvec4 clipA = viewProjection * glm::dvec4(a, 1.0);
  const glm::dvec4 clipB = viewProjection * glm::dvec4(b, 1.0);
  const auto distancesA = ClipPlaneDistances(clipA);
  const auto distancesB = ClipPlaneDistances(clipB);

  double first = 0.0;
  double last = 1.0;
  for (size_t plane = 0; plane < distancesA.size(); ++plane) {
    const double dA = distancesA[plane];
    const double dB = distancesB[plane];
    if (!std::isfinite(dA) || !std::isfinite(dB) || (dA < 0.0 && dB < 0.0)) {
      return std::nullopt;
    }
    if (dA < 0.0) {
      first = std::max(first, dA / (dA - dB));
    } else if (dB < 0.0) {
      last = std::min(last, dA / (dA - dB));
    }
  }
  if (first > last) {
    return std::nullopt;
  }

  const glm::dvec4 clipFirst = glm::mix(clipA, clipB, first);
  const glm::dvec4 clipLast = glm::mix(clipA, clipB, last);
  const auto screenFirst = ProjectMeasurementClipPoint(clipFirst, viewportPixels);
  const auto screenLast = ProjectMeasurementClipPoint(clipLast, viewportPixels);
  if (!screenFirst || !screenLast) {
    return std::nullopt;
  }
  return ClippedMeasurementSegment{{*screenFirst, *screenLast}, {first, last},
                                   {clipFirst.w, clipLast.w}};
}

[[nodiscard]] std::optional<glm::dvec3> ClosestMeasurementEdgePoint(
    glm::dvec3 a, glm::dvec3 b, const glm::dmat4 &viewProjection,
    glm::dvec2 viewportPixels, glm::dvec2 cursorPixels) {
  const auto segment = ClipProjectMeasurementSegment(viewProjection, viewportPixels, a, b);
  if (!segment) return std::nullopt;
  const auto& [screenFirst, screenLast] = segment->endpoints;
  const glm::dvec2 screenVector = screenLast.screenPixels - screenFirst.screenPixels;
  const double screenLengthSquared = glm::dot(screenVector, screenVector);
  if (screenLengthSquared == 0.0) {
    return glm::mix(a, b, screenFirst.depth >= screenLast.depth ? segment->sourceRange.x
                                                               : segment->sourceRange.y);
  }
  const double screenFraction = std::clamp(
      glm::dot(cursorPixels - screenFirst.screenPixels, screenVector) /
          screenLengthSquared,
      0.0, 1.0);
  // Undo the perspective divide when mapping the closest screen point back to
  // the edge. A screen midpoint is generally not the world-space midpoint.
  const double worldFraction = screenFraction * segment->clipWeights.x /
      std::lerp(segment->clipWeights.y, segment->clipWeights.x, screenFraction);
  return glm::mix(a, b, std::lerp(segment->sourceRange.x, segment->sourceRange.y, worldFraction));
}

[[nodiscard]] std::optional<MeasurementSnapPoint> MeasureSnapScreenDistance(
    MeasurementSnapKind kind, glm::dvec3 worldPosition,
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels, double radiusPixels) {
  const auto projected = ProjectMeasurementClipPoint(
      viewProjection * glm::dvec4(worldPosition, 1.0), viewportPixels);
  if (!projected) {
    return std::nullopt;
  }
  const double distance = glm::length(projected->screenPixels - cursorPixels);
  if (!std::isfinite(distance) || distance > radiusPixels) {
    return std::nullopt;
  }
  return MeasurementSnapPoint{kind, worldPosition, distance};
}

[[nodiscard]] bool IsAllowed(BimSnapKind kind,
                             std::span<const BimSnapKind> allowedKinds) {
  return kind != BimSnapKind::None &&
         std::ranges::find(allowedKinds, kind) != allowedKinds.end();
}

[[nodiscard]] uint32_t SnapPriority(BimSnapKind kind) {
  switch (kind) {
  case BimSnapKind::Vertex:
    return 0u;
  case BimSnapKind::EdgeMidpoint:
    return 1u;
  case BimSnapKind::FaceCenter:
    return 2u;
  case BimSnapKind::BoundsCorner:
    return 3u;
  case BimSnapKind::BoundsCenter:
    return 4u;
  case BimSnapKind::FloorElevation:
    return 5u;
  case BimSnapKind::None:
    break;
  }
  return std::numeric_limits<uint32_t>::max();
}

[[nodiscard]] float Length(glm::vec3 value) {
  return std::sqrt(value.x * value.x + value.y * value.y + value.z * value.z);
}

[[nodiscard]] glm::dvec3 ToDvec3(glm::vec3 value) {
  return {static_cast<double>(value.x), static_cast<double>(value.y),
          static_cast<double>(value.z)};
}

void AppendCandidate(std::vector<BimSnapCandidate> &candidates,
                     const BimBoundsSnapInput &bounds, BimSnapKind kind,
                     glm::vec3 position, std::string label) {
  if (!IsFinite(position)) {
    return;
  }

  candidates.push_back(BimSnapCandidate{.kind = kind,
                                        .objectIndex = bounds.objectIndex,
                                        .worldPosition = position,
                                        .screenDistancePixels =
                                            bounds.screenDistancePixels,
                                        .label = std::move(label)});
}

[[nodiscard]] std::string LabelWithSuffix(const BimBoundsSnapInput &bounds,
                                          std::string_view suffix) {
  if (bounds.label.empty()) {
    return std::string(suffix);
  }
  std::string label = bounds.label;
  label += ' ';
  label += suffix;
  return label;
}

} // namespace

std::optional<BimSnapCandidate> BestBimSnapCandidate(
    std::span<const BimSnapCandidate> candidates,
    float maxScreenDistancePixels, std::span<const BimSnapKind> allowedKinds) {
  if (allowedKinds.empty() || maxScreenDistancePixels < 0.0f ||
      !std::isfinite(maxScreenDistancePixels)) {
    return std::nullopt;
  }

  const BimSnapCandidate *best = nullptr;
  for (const BimSnapCandidate &candidate : candidates) {
    if (!IsAllowed(candidate.kind, allowedKinds) ||
        !std::isfinite(candidate.screenDistancePixels) ||
        candidate.screenDistancePixels > maxScreenDistancePixels ||
        !IsFinite(candidate.worldPosition)) {
      continue;
    }

    if (best == nullptr) {
      best = &candidate;
      continue;
    }

    const uint32_t candidatePriority = SnapPriority(candidate.kind);
    const uint32_t bestPriority = SnapPriority(best->kind);
    if (candidatePriority < bestPriority ||
        (candidatePriority == bestPriority &&
         (candidate.screenDistancePixels < best->screenDistancePixels ||
          (candidate.screenDistancePixels == best->screenDistancePixels &&
           candidate.objectIndex < best->objectIndex)))) {
      best = &candidate;
    }
  }

  if (best == nullptr) {
    return std::nullopt;
  }
  return *best;
}

BimMeasurementResult ComputeBimMeasurement(glm::vec3 a, glm::vec3 b) {
  if (!IsFinite(a) || !IsFinite(b)) {
    return {};
  }

  const glm::vec3 delta = b - a;
  const float horizontalDistance =
      std::sqrt(delta.x * delta.x + delta.z * delta.z);
  BimMeasurementResult result{};
  result.distance = Length(delta);
  result.horizontalDistance = horizontalDistance;
  result.elevationDelta = delta.y;
  result.angleDegrees =
      (horizontalDistance == 0.0f && delta.y == 0.0f)
          ? 0.0f
          : std::atan2(delta.y, horizontalDistance) * kRadiansToDegrees;
  return result;
}

float ComputeBimAngleDegrees(glm::vec3 a, glm::vec3 vertex, glm::vec3 c) {
  const auto angle = MeasureViewportPointAngle(ToDvec3(a), ToDvec3(vertex), ToDvec3(c));
  return angle ? static_cast<float>(glm::degrees(angle->radians)) : 0.0f;
}

float ComputeBimPolygonArea(std::span<const glm::vec3> points,
                            glm::vec3 normalHint) {
  if (points.size() < 3u) {
    return 0.0f;
  }

  glm::dvec3 areaVector{0.0};
  for (size_t i = 0; i < points.size(); ++i) {
    const glm::vec3 current = points[i];
    const glm::vec3 next = points[(i + 1u) % points.size()];
    if (!IsFinite(current) || !IsFinite(next)) {
      return 0.0f;
    }
    areaVector += glm::cross(ToDvec3(current), ToDvec3(next));
  }

  const double hintLength = glm::length(ToDvec3(normalHint));
  if (std::isfinite(hintLength) && hintLength > 0.0) {
    const glm::dvec3 normal = ToDvec3(normalHint) / hintLength;
    return static_cast<float>(std::abs(glm::dot(areaVector, normal)) * 0.5);
  }

  return static_cast<float>(glm::length(areaVector) * 0.5);
}

std::vector<BimSnapCandidate>
BuildBimBoundsSnapCandidates(const BimBoundsSnapInput &bounds) {
  if (!IsFinite(bounds.min) || !IsFinite(bounds.max) ||
      (bounds.includeFloorElevation && !std::isfinite(bounds.floorElevation)) ||
      bounds.min.x > bounds.max.x || bounds.min.y > bounds.max.y ||
      bounds.min.z > bounds.max.z) {
    return {};
  }

  const glm::vec3 center = (bounds.min + bounds.max) * 0.5f;
  std::vector<BimSnapCandidate> candidates;
  candidates.reserve(28u);

  const std::array<float, 2> xs{bounds.min.x, bounds.max.x};
  const std::array<float, 2> ys{bounds.min.y, bounds.max.y};
  const std::array<float, 2> zs{bounds.min.z, bounds.max.z};

  for (const float x : xs) {
    for (const float y : ys) {
      for (const float z : zs) {
        AppendCandidate(candidates, bounds, BimSnapKind::BoundsCorner,
                        {x, y, z}, LabelWithSuffix(bounds, "corner"));
      }
    }
  }

  for (const float y : ys) {
    for (const float z : zs) {
      AppendCandidate(candidates, bounds, BimSnapKind::EdgeMidpoint,
                      {center.x, y, z}, LabelWithSuffix(bounds, "edge"));
    }
  }
  for (const float x : xs) {
    for (const float z : zs) {
      AppendCandidate(candidates, bounds, BimSnapKind::EdgeMidpoint,
                      {x, center.y, z}, LabelWithSuffix(bounds, "edge"));
    }
  }
  for (const float x : xs) {
    for (const float y : ys) {
      AppendCandidate(candidates, bounds, BimSnapKind::EdgeMidpoint,
                      {x, y, center.z}, LabelWithSuffix(bounds, "edge"));
    }
  }

  for (const float x : xs) {
    AppendCandidate(candidates, bounds, BimSnapKind::FaceCenter,
                    {x, center.y, center.z}, LabelWithSuffix(bounds, "face"));
  }
  for (const float y : ys) {
    AppendCandidate(candidates, bounds, BimSnapKind::FaceCenter,
                    {center.x, y, center.z}, LabelWithSuffix(bounds, "face"));
  }
  for (const float z : zs) {
    AppendCandidate(candidates, bounds, BimSnapKind::FaceCenter,
                    {center.x, center.y, z}, LabelWithSuffix(bounds, "face"));
  }

  AppendCandidate(candidates, bounds, BimSnapKind::BoundsCenter, center,
                  LabelWithSuffix(bounds, "center"));
  if (bounds.includeFloorElevation) {
    AppendCandidate(candidates, bounds, BimSnapKind::FloorElevation,
                    {center.x, bounds.floorElevation, center.z},
                    LabelWithSuffix(bounds, "floor"));
  }

  return candidates;
}

std::optional<MeasurementPickRay> MakeMeasurementPickRay(
    const glm::dmat4 &inverseViewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels) {
  if (!IsValidViewport(viewportPixels) ||
      !(cursorPixels.x >= 0.0 && cursorPixels.x < viewportPixels.x &&
        cursorPixels.y >= 0.0 && cursorPixels.y < viewportPixels.y)) {
    return std::nullopt;
  }

  // Invert the negative-height viewport and use reverse-Z near and far depth.
  const glm::dvec2 uv = cursorPixels / viewportPixels;
  const glm::dvec2 ndc(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
  const glm::dvec4 nearPoint = inverseViewProjection * glm::dvec4(ndc, 1.0, 1.0);
  const glm::dvec4 farPoint = inverseViewProjection * glm::dvec4(ndc, 0.0, 1.0);
  if (!std::isfinite(nearPoint.w) || nearPoint.w <= 0.0) {
    return std::nullopt;
  }
  const glm::dvec3 origin = glm::dvec3(nearPoint) / nearPoint.w;
  // Do not divide by farPoint.w. Infinite projections put far at w = 0.
  const glm::dvec3 direction = glm::dvec3(farPoint) - origin * farPoint.w;
  const double length = glm::length(direction);
  if (!IsFinite(origin) || !std::isfinite(length) || length <= 0.0) {
    return std::nullopt;
  }
  return MeasurementPickRay{origin, direction / length};
}

bool MeasurementRayMayReachSphere(const MeasurementPickRay &ray,
                                  glm::vec4 worldSphere, double nearestDistance) {
  const glm::dvec3 center(worldSphere);
  if (!IsFinite(center) || !std::isfinite(worldSphere.w) || worldSphere.w <= 0.0f) {
    return true;
  }

  const glm::dvec3 fromOrigin = center - ray.origin;
  const double projected = glm::dot(fromOrigin, ray.direction);
  const double centerMagnitude = std::max({std::abs(center.x), std::abs(center.y),
                                            std::abs(center.z),
                                            static_cast<double>(worldSphere.w), 1.0});
  // The draw cache stores sphere centers in single precision. Include their
  // rounding uncertainty in the broad phase before testing exact triangles.
  const double radius = worldSphere.w + 8.0 * std::numeric_limits<float>::epsilon() *
                                           centerMagnitude;
  if (projected + radius < 0.0 || projected - radius > nearestDistance) {
    return false;
  }
  const glm::dvec3 perpendicular = glm::cross(fromOrigin, ray.direction);
  const double distanceSquared = glm::dot(perpendicular, perpendicular);
  return !std::isfinite(distanceSquared) || distanceSquared <= radius * radius;
}

std::optional<MeasurementSurfaceHit> IntersectMeasurementTriangle(
    glm::dvec3 rayOrigin, glm::dvec3 rayDirection,
    const std::array<glm::dvec3, 3> &localTriangle,
    const glm::dmat4 &worldFromLocal, MeasurementTriangleCullMode cullMode) {
  const glm::dmat3 localBasis(worldFromLocal);
  const glm::dvec3 a = glm::dvec3(worldFromLocal * glm::dvec4(localTriangle[0], 1.0));
  // Transform the edges without translation to retain small feature offsets
  // when the occurrence is placed far from the origin.
  const glm::dvec3 ab = localBasis * (localTriangle[1] - localTriangle[0]);
  const glm::dvec3 ac = localBasis * (localTriangle[2] - localTriangle[0]);
  const glm::dvec3 p = glm::cross(rayDirection, ac);
  const double determinant = glm::dot(ab, p);
  const double rayLength = glm::length(rayDirection);
  const double tolerance = kMeasurementTolerance * glm::length(ab) *
                           glm::length(ac) * rayLength;
  if (!std::isfinite(determinant) || !std::isfinite(tolerance) ||
      std::abs(determinant) <= tolerance ||
      (cullMode == MeasurementTriangleCullMode::Back && determinant < 0.0) ||
      (cullMode == MeasurementTriangleCullMode::Front && determinant > 0.0)) {
    return std::nullopt;
  }

  const glm::dvec3 fromA = rayOrigin - a;
  const glm::dvec3 q = glm::cross(fromA, ab);
  const double u = glm::dot(fromA, p) / determinant;
  const double v = glm::dot(rayDirection, q) / determinant;
  const double t = glm::dot(ac, q) / determinant;
  if (!(u >= -kMeasurementTolerance && v >= -kMeasurementTolerance &&
        u + v <= 1.0 + kMeasurementTolerance && t >= 0.0)) {
    return std::nullopt;
  }

  const double distance = t * rayLength;
  const glm::dvec3 worldPosition = a + ab * u + ac * v;
  if (!IsFinite(worldPosition) || !std::isfinite(distance)) {
    return std::nullopt;
  }
  return MeasurementSurfaceHit{{a, a + ab, a + ac}, worldPosition, distance,
                               {1.0 - u - v, u, v}};
}

std::optional<MeasurementProjectedPoint> ProjectMeasurementPoint(
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec3 worldPosition) {
  if (!IsValidViewport(viewportPixels)) {
    return std::nullopt;
  }
  return ProjectMeasurementClipPoint(viewProjection * glm::dvec4(worldPosition, 1.0),
                                     viewportPixels);
}

std::optional<std::array<MeasurementProjectedPoint, 2>> ProjectMeasurementSegment(
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec3 worldStart, glm::dvec3 worldEnd) {
  if (!IsValidViewport(viewportPixels)) return std::nullopt;
  const auto segment = ClipProjectMeasurementSegment(viewProjection, viewportPixels, worldStart, worldEnd);
  return segment ? std::optional{segment->endpoints} : std::nullopt;
}

std::optional<MeasurementSourceFace> ReadMeasurementSourceFace(
    std::span<const container::geometry::Vertex> sourceVertices,
    std::span<const uint32_t> sourceIndices, size_t sourceFirstIndex,
    std::span<const container::geometry::Vertex> posedVertices,
    std::span<const uint32_t> posedIndices, size_t posedFirstIndex,
    const glm::dmat4 &worldFromLocal) {
  if (sourceFirstIndex > std::numeric_limits<uint32_t>::max() || sourceFirstIndex >= sourceIndices.size() ||
      sourceIndices.size() - sourceFirstIndex < 3 ||
      posedFirstIndex >= posedIndices.size() || posedIndices.size() - posedFirstIndex < 3)
    return std::nullopt;
  MeasurementSourceFace face{};
  face.sourceFirstIndex = static_cast<uint32_t>(sourceFirstIndex);
  std::array<glm::dvec3, 3> posedPositions;
  for (size_t corner = 0; corner < face.localPositions.size(); ++corner) {
    const uint32_t source = sourceIndices[sourceFirstIndex + corner];
    const uint32_t posed = posedIndices[posedFirstIndex + corner];
    if (source >= sourceVertices.size() || posed >= posedVertices.size()) return std::nullopt;
    face.localPositions[corner] = glm::dvec3(sourceVertices[source].position);
    posedPositions[corner] = glm::dvec3(posedVertices[posed].position);
    if (!IsFinite(face.localPositions[corner]) || !IsFinite(posedPositions[corner]))
      return std::nullopt;
  }
  // Use the same translated basis as exact CPU picking. Retaining edges
  // separately keeps barycentric reconstruction precise near a large origin.
  const glm::dmat3 basis(worldFromLocal);
  const auto origin = glm::dvec3(worldFromLocal * glm::dvec4(posedPositions[0], 1.0));
  face.worldEdges = {basis * (posedPositions[1] - posedPositions[0]),
                     basis * (posedPositions[2] - posedPositions[0])};
  face.worldPositions = {origin, origin + face.worldEdges[0], origin + face.worldEdges[1]};
  if (!std::ranges::all_of(face.worldPositions, [](glm::dvec3 p) { return IsFinite(p); }))
    return std::nullopt;
  return face;
}

std::optional<MeasurementSnapPoint> ResolveMeasurementSnap(
    const MeasurementSurfaceHit &surface, MeasurementSnapKind kind,
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels, double radiusPixels,
    const std::function<bool(glm::dvec3)> &isVisible) {
  if (!IsValidViewport(viewportPixels) || !std::isfinite(radiusPixels) ||
      radiusPixels < 0.0) {
    return std::nullopt;
  }

  std::optional<MeasurementSnapPoint> best;
  auto consider = [&](glm::dvec3 point) {
    const auto candidate = MeasureSnapScreenDistance(
        kind, point, viewProjection, viewportPixels, cursorPixels, radiusPixels);
    if (candidate && (!best || candidate->screenDistancePixels < best->screenDistancePixels) &&
        (!isVisible || isVisible(point))) {
      best = candidate;
      return true;
    }
    return false;
  };

  switch (kind) {
  case MeasurementSnapKind::HitPoint:
    consider(surface.worldPosition);
    break;
  case MeasurementSnapKind::FaceInterior:
    if (surface.barycentric.x > kMeasurementTolerance &&
        surface.barycentric.y > kMeasurementTolerance &&
        surface.barycentric.z > kMeasurementTolerance &&
        consider(surface.worldPosition)) {
      best->worldFace = surface.triangle;
    }
    break;
  case MeasurementSnapKind::Vertex:
    for (const glm::dvec3 corner : surface.triangle) {
      consider(corner);
    }
    break;
  case MeasurementSnapKind::Edge:
  case MeasurementSnapKind::EdgeMidpoint:
    for (size_t i = 0; i < surface.triangle.size(); ++i) {
      const glm::dvec3 a = surface.triangle[i];
      const glm::dvec3 b = surface.triangle[(i + 1u) % surface.triangle.size()];
      const auto point = kind == MeasurementSnapKind::EdgeMidpoint
          ? std::optional{a + (b - a) * 0.5}
          : ClosestMeasurementEdgePoint(a, b, viewProjection, viewportPixels, cursorPixels);
      if (point && consider(*point)) {
        best->worldEdge = std::array{a, b};
      }
    }
    break;
  case MeasurementSnapKind::BoundsCorner:
  case MeasurementSnapKind::BoundsCenter:
    break;
  }
  return best;
}

std::optional<MeasurementSnapPoint> ResolveMeasurementBoundsSnap(
    MeasurementSnapKind kind, glm::dvec3 min, glm::dvec3 max,
    const glm::dmat4 &viewProjection, glm::dvec2 viewportPixels,
    glm::dvec2 cursorPixels, double radiusPixels) {
  if (!IsFinite(min) || !IsFinite(max) || min.x > max.x || min.y > max.y ||
      min.z > max.z || !IsValidViewport(viewportPixels) || !std::isfinite(radiusPixels) ||
      radiusPixels < 0.0) {
    return std::nullopt;
  }
  if (kind == MeasurementSnapKind::BoundsCenter) {
    const glm::dvec3 center{std::midpoint(min.x, max.x), std::midpoint(min.y, max.y),
                            std::midpoint(min.z, max.z)};
    return MeasureSnapScreenDistance(kind, center, viewProjection, viewportPixels,
                                     cursorPixels, radiusPixels);
  }
  if (kind != MeasurementSnapKind::BoundsCorner) {
    return std::nullopt;
  }

  std::optional<MeasurementSnapPoint> best;
  for (const double x : {min.x, max.x}) {
    for (const double y : {min.y, max.y}) {
      for (const double z : {min.z, max.z}) {
        const auto candidate = MeasureSnapScreenDistance(
            kind, {x, y, z}, viewProjection, viewportPixels, cursorPixels, radiusPixels);
        if (candidate && (!best || candidate->screenDistancePixels < best->screenDistancePixels)) {
          best = candidate;
        }
      }
    }
  }
  return best;
}

} // namespace container::renderer
