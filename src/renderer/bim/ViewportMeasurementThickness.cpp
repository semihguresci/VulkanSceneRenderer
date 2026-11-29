#include "Container/renderer/bim/ViewportMeasurementThickness.h"

#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace container::renderer {
namespace {

constexpr double kBarycentricTolerance = 1e-8;
constexpr double kIncidenceTolerance = 1e-7;
constexpr double kNormalTolerance = 1e-10;
constexpr double kDistanceRoundoff = 64.0 * std::numeric_limits<double>::epsilon();

using Status = MeasurementThicknessStatus;
using Triangle = MeasurementSolidTriangle;
using Shell = std::span<const Triangle>;

bool IsFinite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

double LargestCoordinate(glm::dvec3 point) {
  return std::max({std::abs(point.x), std::abs(point.y), std::abs(point.z)});
}

std::optional<glm::dvec3> UnitVector(glm::dvec3 vector) {
  const double scale = LargestCoordinate(vector);
  if (!IsFinite(vector) || !(scale > 0.0)) return std::nullopt;
  return glm::normalize(vector / scale);
}

std::optional<glm::dvec3> OutwardNormal(const Triangle &face, bool cavity) {
  const auto ab = UnitVector(face.points[1] - face.points[0]);
  const auto ac = UnitVector(face.points[2] - face.points[0]);
  if (!ab || !ac) return std::nullopt;
  const auto normal = UnitVector(glm::cross(*ab, *ac));
  if (!normal) return std::nullopt;
  // Cavity shells are wound out of their own void. Material lies on that
  // outside side, the reverse of the exterior shell's convention.
  return cavity ? -*normal : *normal;
}

std::optional<glm::dvec3> NormalizeBarycentric(glm::dvec3 weights) {
  const double total = weights.x + weights.y + weights.z;
  if (!IsFinite(weights) || weights.x < -kBarycentricTolerance ||
      weights.y < -kBarycentricTolerance || weights.z < -kBarycentricTolerance ||
      std::abs(total - 1.0) > kBarycentricTolerance) return std::nullopt;
  const glm::dvec3 positive(std::max(0.0, weights.x), std::max(0.0, weights.y), std::max(0.0, weights.z));
  return positive / (positive.x + positive.y + positive.z);
}

std::optional<glm::dvec3> ReorderBarycentric(glm::dvec3 weights,
                                          const MeasurementSurfaceTriangle &source, const Triangle &oriented) {
  // Solid validation only swaps the second and third corners; preserve the
  // authored order of the face witness and reject an out-of-date validation.
  if (source.worldPositions == oriented.points) return weights;
  if (source.worldPositions[0] == oriented.points[0] && source.worldPositions[1] == oriented.points[2] &&
      source.worldPositions[2] == oriented.points[1]) return glm::dvec3(weights.x, weights.z, weights.y);
  return std::nullopt;
}

glm::dvec3 SourceOffset(const MeasurementSurfaceTriangle &face, glm::dvec3 barycentric) {
  return (face.worldPositions[1] - face.worldPositions[0]) * barycentric.y +
         (face.worldPositions[2] - face.worldPositions[0]) * barycentric.z;
}

struct FaceSupport {
  bool unambiguous{};
  const Triangle *planarNeighbor{};
  glm::dvec3 neighborNormal{0.0};
};

FaceSupport ResolveFaceSupport(Shell shell, const Triangle &face, glm::dvec3 orientedWeights, bool cavity) {
  glm::length_t opposite = -1;
  for (glm::length_t corner = 0; corner < 3; ++corner) {
    if (orientedWeights[corner] > kBarycentricTolerance) continue;
    if (opposite >= 0) return {}; // Vertex contact has no unique supporting edge.
    opposite = corner;
  }
  if (opposite < 0) return {true, nullptr};

  const size_t a = face.vertexIds[(opposite + 1) % 3];
  const size_t b = face.vertexIds[(opposite + 2) % 3];
  const Triangle *neighbor = nullptr;
  for (const auto &candidate : shell) {
    if (&candidate == &face || !std::ranges::contains(candidate.vertexIds, a) ||
        !std::ranges::contains(candidate.vertexIds, b)) continue;
    if (neighbor) return {};
    neighbor = &candidate;
  }
  if (!neighbor) return {};
  const auto normal = OutwardNormal(face, cavity);
  const auto adjacent = OutwardNormal(*neighbor, cavity);
  if (!normal || !adjacent || glm::dot(*normal, *adjacent) < 1.0 - kNormalTolerance) return {};
  return {true, neighbor, *adjacent};
}

enum class BoundarySide { Inward, Grazing, Outward };

BoundarySide DirectionSide(glm::dvec3 direction, glm::dvec3 outwardNormal, const FaceSupport &support) {
  const double primary = glm::dot(direction, outwardNormal);
  const double adjacent = support.planarNeighbor ? glm::dot(direction, support.neighborNormal) : primary;
  // Within the coplanarity tolerance, a tiny crease is still significant to
  // a near-tangent ray. Only accept a crossing if both incident faces agree.
  if (std::max(primary, adjacent) < -kIncidenceTolerance) return BoundarySide::Inward;
  if (std::min(primary, adjacent) > kIncidenceTolerance) return BoundarySide::Outward;
  return BoundarySide::Grazing;
}

struct MaterialFace {
  const MeasurementValidatedMaterialSolid *solid{};
  Shell shell;
  const Triangle *triangle{};
  bool cavity{};
};

MaterialFace LocateMaterialFace(std::span<const MeasurementValidatedMaterialSolid> solids, uint32_t entryFace) {
  for (const auto &solid : solids) {
    const auto findFace = [&](Shell shell, bool cavity) -> MaterialFace {
      const auto face = std::ranges::find(shell, entryFace, &Triangle::sourceFace);
      return face == shell.end() ? MaterialFace{} : MaterialFace{&solid, shell, &*face, cavity};
    };
    if (const auto exterior = findFace(solid.exterior, false); exterior.triangle) return exterior;
    for (const auto &cavity : solid.cavities)
      if (const auto interior = findFace(cavity, true); interior.triangle) return interior;
  }
  return {};
}

std::optional<MeasurementSolidVolumeStatus> ReportEntrySolidStatus(
    const MeasurementSurfaceTopology &topology, const MeasurementSolidVolumeReport &report, uint32_t entryFace) {
  const auto sourceShell = topology.pick(entryFace, MeasurementSurfacePickMode::Shell,
                                         MeasurementSurfaceFilter::All, 0.0);
  const auto entry = std::ranges::find_if(report.entries, [&](const auto &candidate) {
    return candidate.status != MeasurementSolidVolumeStatus::Valid &&
           std::ranges::binary_search(sourceShell, candidate.seedFace);
  });
  return entry == report.entries.end() ? std::nullopt : std::optional{entry->status};
}

struct ExitContact {
  const Triangle *face{};
  Shell shell;
  bool cavity{};
  double distance{};
  glm::dvec3 weights{0.0};
};

std::optional<ExitContact> IntersectFace(const Triangle &face, Shell shell, bool cavity,
    glm::dvec3 origin, glm::dvec3 entryOffset, glm::dvec3 direction) {
  // Keep the entry barycentric offset separate from a potentially large world
  // origin. Normalize each translated query to avoid overflow in the ray test.
  auto relative = face.points;
  double scale = 0.0;
  for (auto &point : relative) {
    point = (point - origin) - entryOffset;
    scale = std::max(scale, LargestCoordinate(point));
  }
  if (!(scale > 0.0) || !std::isfinite(scale)) return std::nullopt;
  for (auto &point : relative) point /= scale;
  const auto hit = IntersectMeasurementTriangle(glm::dvec3(0.0), direction, relative, glm::dmat4(1.0));
  if (!hit || !std::isfinite(hit->distance * scale)) return std::nullopt;
  return ExitContact{&face, shell, cavity, hit->distance * scale, hit->barycentric};
}

} // namespace

ViewportMeasurementThickness MeasureViewportThickness(
    const MeasurementSurfaceTopology &topology, const MeasurementValidatedSolidSelection &validated,
    uint32_t entryFace, glm::dvec3 entryBarycentric, std::optional<glm::dvec3> worldDirection) {
  ViewportMeasurementThickness result;
  const auto *source = topology.triangle(entryFace);
  const auto entryWeights = NormalizeBarycentric(entryBarycentric);
  if (!source || !entryWeights) return result;
  const glm::dvec3 origin = source->worldPositions[0];
  const auto entryOffset = SourceOffset(*source, *entryWeights);
  result.entry = {entryFace, *entryWeights, origin + entryOffset};
  if (!IsFinite(result.entry.worldPosition)) return result;

  const auto entry = LocateMaterialFace(validated.solids, entryFace);
  if (!entry.triangle) {
    result.status = Status::InvalidSolid;
    result.solidStatus = ReportEntrySolidStatus(topology, validated.report, entryFace);
    return result;
  }
  const auto orientedWeights = ReorderBarycentric(*entryWeights, *source, *entry.triangle);
  const auto entryNormal = OutwardNormal(*entry.triangle, entry.cavity);
  if (!orientedWeights || !entryNormal) return result;
  const auto support = ResolveFaceSupport(entry.shell, *entry.triangle, *orientedWeights, entry.cavity);
  if (!support.unambiguous) {
    result.status = Status::EntryOnEdge;
    return result;
  }
  const auto direction = worldDirection ? UnitVector(*worldDirection) : std::optional{-*entryNormal};
  if (!direction) {
    result.status = Status::InvalidDirection;
    return result;
  }
  result.direction = *direction;
  const auto entrySide = DirectionSide(*direction, *entryNormal, support);
  if (entrySide != BoundarySide::Inward) {
    result.status = entrySide == BoundarySide::Outward ? Status::PointsOutOfMaterial : Status::Grazing;
    return result;
  }

  std::optional<ExitContact> closest;
  bool ambiguousHit = false;
  const auto consider = [&](Shell shell, bool cavity) {
    for (const auto &face : shell) {
      if (&face == entry.triangle || &face == support.planarNeighbor) continue;
      auto hit = IntersectFace(face, shell, cavity, origin, entryOffset, *direction);
      if (!hit) continue;
      if (!closest) {
        closest = hit;
        continue;
      }
      const double difference = hit->distance - closest->distance;
      const double tolerance = kDistanceRoundoff * std::max(hit->distance, closest->distance);
      if (difference < -tolerance) {
        closest = hit;
        ambiguousHit = false;
      } else if (std::abs(difference) <= tolerance) {
        const auto exitSupport = ResolveFaceSupport(closest->shell, *closest->face, closest->weights, closest->cavity);
        ambiguousHit |= exitSupport.planarNeighbor != hit->face;
        if (hit->face->sourceFace < closest->face->sourceFace) closest = hit;
      }
    }
  };
  consider(entry.solid->exterior, false);
  for (const auto &cavity : entry.solid->cavities) consider(cavity, true);
  if (!closest) {
    result.status = Status::MissingExit;
    return result;
  }

  const auto &face = *closest->face;
  const auto exitNormal = OutwardNormal(face, closest->cavity);
  const auto exitSupport = ResolveFaceSupport(closest->shell, face, closest->weights, closest->cavity);
  if (ambiguousHit || !exitNormal || !exitSupport.unambiguous || !(closest->distance > 0.0)) {
    result.status = Status::AmbiguousExit;
    return result;
  }
  const auto exitSide = DirectionSide(*direction, *exitNormal, exitSupport);
  if (exitSide != BoundarySide::Outward) {
    result.status = exitSide == BoundarySide::Inward ? Status::AmbiguousExit : Status::Grazing;
    return result;
  }
  const auto *exitSource = topology.triangle(face.sourceFace);
  const auto exitOrdered = exitSource ? ReorderBarycentric(closest->weights, *exitSource, face) : std::nullopt;
  const auto exitWeights = exitOrdered ? NormalizeBarycentric(*exitOrdered) : std::nullopt;
  if (!exitWeights) {
    result.status = Status::AmbiguousExit;
    return result;
  }
  result.exit = {face.sourceFace, *exitWeights, exitSource->worldPositions[0] + SourceOffset(*exitSource, *exitWeights)};
  result.distance = closest->distance;
  result.status = Status::Valid;
  return result;
}

ViewportMeasurementThickness MeasureViewportThickness(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds,
    uint32_t entryFace, glm::dvec3 entryBarycentric, std::optional<glm::dvec3> worldDirection) {
  return MeasureViewportThickness(topology, ValidateSelectedSolidVolume(topology, faceIds),
                                 entryFace, entryBarycentric, worldDirection);
}

std::string_view MeasurementThicknessStatusText(MeasurementThicknessStatus status) {
  switch (status) {
  case Status::Valid: return "Directional local thickness";
  case Status::InvalidEntry: return "The source entry face or point is unavailable";
  case Status::EntryOnEdge: return "Pick inside a face, away from corners or sharp edges";
  case Status::InvalidDirection: return "Enter a finite nonzero direction";
  case Status::Grazing: return "The direction grazes a material boundary";
  case Status::PointsOutOfMaterial: return "The direction points out of the selected material";
  case Status::InvalidSolid: return "The entry face does not belong to a valid closed material solid";
  case Status::MissingExit: return "No exit was found on this material solid";
  case Status::AmbiguousExit: return "The first boundary contact has no unambiguous exit";
  }
  return "Thickness unavailable";
}

} // namespace container::renderer
