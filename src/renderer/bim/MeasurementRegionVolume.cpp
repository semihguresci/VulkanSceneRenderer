#include "Container/renderer/bim/MeasurementRegionVolume.h"

#include "Container/renderer/bim/BimSolidBounds.h"
#include "Container/renderer/bim/MeasurementRegionClip.h"

#include <manifold/manifold.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <utility>

namespace container::renderer {
namespace {

using ClipStatus = MeasurementRegionVolumeStatus;
using Triangle = std::array<glm::dvec3, 3>;
constexpr double kUnitBoxVolume = 8.0;
constexpr double kVolumeTolerance = 1.0e-7;

bool IsFinite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

std::optional<double> WorldBoxVolume(glm::dvec3 dimensions) {
  // A very long axis need not overflow the intermediate product if another
  // axis is small. Validate the actual volume of all three axes together.
  int x{}, y{}, z{};
  const double a = std::frexp(dimensions.x, &x);
  const double b = std::frexp(dimensions.y, &y);
  const double c = std::frexp(dimensions.z, &z);
  const double volume = std::ldexp(a * b * c, x + y + z);
  return std::isfinite(volume) && volume > 0.0 ? std::optional{volume} : std::nullopt;
}

bool FiniteWorldCorners(const MeasurementRegionClipFrame &frame) {
  for (const double x : {-1.0, 1.0}) {
    for (const double y : {-1.0, 1.0}) {
      for (const double z : {-1.0, 1.0}) {
        if (!IsFinite(frame.toWorld(frame.halfExtents * glm::dvec3(x, y, z)))) return false;
      }
    }
  }
  return true;
}

std::optional<detail::BimSolidBounds> LocalExteriorBounds(
    const MeasurementRegionClipFrame &frame, std::span<const MeasurementSolidTriangle> exterior) {
  detail::BimSolidBounds bounds;
  for (const auto &triangle : exterior) {
    for (const auto &world : triangle.points) {
      const auto local = frame.toLocal(world);
      if (!IsFinite(local)) return std::nullopt;
      bounds.Include(local);
    }
  }
  if (!bounds.HasPositiveExtent()) return std::nullopt;
  return bounds;
}

bool HasPositiveBoxOverlap(const detail::BimSolidBounds &bounds, glm::dvec3 halfExtents) {
  for (int axis = 0; axis < 3; ++axis) {
    if (bounds.min[axis] >= halfExtents[axis] || bounds.max[axis] <= -halfExtents[axis])
      return false;
  }
  return true;
}

bool IsContained(const detail::BimSolidBounds &bounds, glm::dvec3 halfExtents) {
  for (int axis = 0; axis < 3; ++axis) {
    if (bounds.min[axis] < -halfExtents[axis] || bounds.max[axis] > halfExtents[axis])
      return false;
  }
  return true;
}

bool AppendShell(manifold::MeshGL64 &mesh, std::span<const MeasurementSolidTriangle> triangles,
                 const MeasurementRegionClipFrame &frame, bool cavity) {
  if (triangles.size() < 4) return false;
  std::unordered_map<size_t, uint64_t> vertices;
  vertices.reserve(triangles.size());
  for (const auto &triangle : triangles) {
    for (const size_t corner : {0u, cavity ? 2u : 1u, cavity ? 1u : 2u}) {
      // Preserve the validated shared source vertex IDs within this shell.
      // Keep separate shells' vertex namespaces disjoint.
      const auto [vertex, first] = vertices.try_emplace(
          triangle.vertexIds[corner], mesh.vertProperties.size() / mesh.numProp);
      if (first) {
        const auto local = frame.toLocal(triangle.points[corner]) / frame.halfExtents;
        if (!IsFinite(local)) return false;
        mesh.vertProperties.insert(mesh.vertProperties.end(), {local.x, local.y, local.z});
      }
      mesh.triVerts.push_back(vertex->second);
    }
  }
  return true;
}

bool VolumeAgrees(double a, double b) {
  return std::isfinite(a) && std::isfinite(b) && a > 0.0 && b > 0.0 &&
         std::min(a, b) / std::max(a, b) >= 1.0 - kVolumeTolerance;
}

void AppendStoredPreview(MeasurementRegionVolumeReport &report,
                         std::span<const MeasurementSolidTriangle> triangles,
                         bool cavity, size_t limit) {
  for (const auto &triangle : triangles) {
    if (report.clippedBoundaryTriangles.size() == limit) {
      report.previewTruncated = true;
      return;
    }
    auto points = triangle.points;
    if (cavity) std::swap(points[1], points[2]);
    report.clippedBoundaryTriangles.push_back(points);
  }
}

void AppendClippedPreview(MeasurementRegionVolumeReport &report, const manifold::Manifold &clipped,
                          const MeasurementRegionClipFrame &frame, size_t limit) {
  const size_t room = limit - report.clippedBoundaryTriangles.size();
  if (room == 0) {
    report.previewTruncated = report.previewTruncated || clipped.NumTri() > 0;
    return;
  }
  const auto mesh = clipped.GetMeshGL64();
  if (mesh.numProp < 3 || mesh.triVerts.size() % 3 != 0) {
    report.previewTruncated = true;
    return;
  }
  const size_t count = std::min(room, mesh.triVerts.size() / 3);
  const size_t vertexCount = mesh.vertProperties.size() / mesh.numProp;
  report.previewTruncated = report.previewTruncated || count < mesh.triVerts.size() / 3;
  for (size_t face = 0; face < count; ++face) {
    Triangle points;
    bool valid = true;
    for (size_t corner = 0; corner < points.size(); ++corner) {
      const uint64_t vertex = mesh.triVerts[face * 3 + corner];
      if (vertex >= vertexCount) {
        valid = false;
        break;
      }
      const size_t base = static_cast<size_t>(vertex) * mesh.numProp;
      const glm::dvec3 unit(mesh.vertProperties[base], mesh.vertProperties[base + 1],
                           mesh.vertProperties[base + 2]);
      points[corner] = frame.toWorld(frame.snapLocalToBoundary(unit * frame.halfExtents));
      valid = valid && IsFinite(points[corner]);
    }
    if (valid) report.clippedBoundaryTriangles.push_back(points);
    else report.previewTruncated = true;
  }
}

void ClipSolid(MeasurementRegionVolumeReport &report, MeasurementRegionVolumeEntry &entry,
               const MeasurementValidatedMaterialSolid &solid, double wholeVolume, double boxVolume,
               const MeasurementRegionClipFrame &frame, const manifold::Manifold &region, size_t limit) {
  entry.status = ClipStatus::BooleanFailed;
  const auto bounds = LocalExteriorBounds(frame, solid.exterior);
  if (!bounds) return;
  if (!HasPositiveBoxOverlap(*bounds, frame.halfExtents)) {
    entry.status = ClipStatus::Empty;
    entry.materialVolumeWorld = 0.0;
    return;
  }
  if (IsContained(*bounds, frame.halfExtents)) {
    entry.status = ClipStatus::Clipped;
    entry.materialVolumeWorld = wholeVolume;
    AppendStoredPreview(report, solid.exterior, false, limit);
    for (const auto &cavity : solid.cavities) AppendStoredPreview(report, cavity, true, limit);
    return;
  }

  // Use the region as the local origin and a unit half-extent on each axis.
  // The analytic volume check detects geometry lost at the kernel tolerance.
  manifold::MeshGL64 mesh;
  mesh.numProp = 3;
  if (!AppendShell(mesh, solid.exterior, frame, false)) return;
  for (const auto &cavity : solid.cavities) {
    if (!AppendShell(mesh, cavity, frame, true)) return;
  }
  const manifold::Manifold material(mesh);
  using Error = manifold::Manifold::Error;
  if (material.Status() != Error::NoError || material.IsEmpty() ||
      !(material.GetTolerance() < 1.0) ||
      !VolumeAgrees(material.Volume() / kUnitBoxVolume * boxVolume, wholeVolume))
    return;
  const auto clipped = material ^ region;
  if (clipped.Status() != Error::NoError || !(clipped.GetTolerance() < 1.0)) return;
  const auto publishTolerance = [&] {
    const double unitTolerance = std::max(material.GetTolerance(), clipped.GetTolerance());
    for (int axis = 0; axis < 3; ++axis)
      report.boundaryTolerance[axis] = std::max(report.boundaryTolerance[axis],
                                               frame.halfExtents[axis] * unitTolerance);
  };
  const double unitVolume = clipped.Volume();
  if (clipped.IsEmpty() || unitVolume == 0.0) {
    entry.status = ClipStatus::Empty;
    entry.materialVolumeWorld = 0.0;
    publishTolerance();
    return;
  }
  const double volume = unitVolume / kUnitBoxVolume * boxVolume;
  const double upperBound = std::min(wholeVolume, boxVolume);
  if (!std::isfinite(volume) || volume <= 0.0 ||
      (volume > upperBound && !VolumeAgrees(volume, upperBound)))
    return;
  entry.status = ClipStatus::Clipped;
  entry.materialVolumeWorld = std::min(volume, upperBound);
  publishTolerance();
  AppendClippedPreview(report, clipped, frame, limit);
}

} // namespace

std::string_view MeasurementRegionVolumeStatusText(MeasurementRegionVolumeStatus status) {
  switch (status) {
  case ClipStatus::Clipped: return "Enclosed material inside the region";
  case ClipStatus::Empty: return "No enclosed material inside the region";
  case ClipStatus::InvalidSource: return "The selected source cannot define enclosed material";
  case ClipStatus::BooleanFailed: return "Could not resolve the solid intersection at the supported precision";
  }
  return {};
}

MeasurementRegionVolumeReport MeasureRegionMaterialVolume(
    const MeasurementValidatedSolidSelection &selection, const MeasurementRegionBox &box,
    size_t previewLimit) {
  MeasurementRegionVolumeReport report;
  const auto frame = MakeMeasurementRegionClipFrame(box);
  if (!frame) return report;
  const auto boxVolume = WorldBoxVolume(box.dimensions);
  if (!boxVolume || !FiniteWorldCorners(*frame)) return report;
  report.validRegion = true;
  report.boundaryTolerance = frame->boundaryTolerance;
  report.offendingEdges = selection.report.offendingEdges;
  report.matchedSeams = selection.report.matchedSeams;
  report.entries.reserve(selection.report.entries.size());
  const auto region = manifold::Manifold::Cube({2.0, 2.0, 2.0}, true);
  for (const auto &source : selection.report.entries) {
    auto &entry = report.entries.emplace_back(source.seedFace, std::nullopt, source.cavityCount,
                                              source.status, ClipStatus::InvalidSource);
    if (source.status != MeasurementSolidVolumeStatus::Valid || !source.materialVolumeWorld) continue;
    const auto solid = std::ranges::lower_bound(selection.solids, source.seedFace, {},
                                                &MeasurementValidatedMaterialSolid::seedFace);
    if (solid == selection.solids.end() || solid->seedFace != source.seedFace ||
        solid->cavities.size() != source.cavityCount ||
        region.Status() != manifold::Manifold::Error::NoError) {
      entry.status = ClipStatus::BooleanFailed;
      continue;
    }
    ClipSolid(report, entry, *solid, *source.materialVolumeWorld, *boxVolume, *frame, region, previewLimit);
  }
  return report;
}

} // namespace container::renderer
