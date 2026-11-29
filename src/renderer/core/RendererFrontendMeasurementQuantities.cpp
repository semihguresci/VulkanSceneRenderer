#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/MeasurementRegionClip.h"
#include "Container/renderer/bim/MeasurementRegionVolume.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementUnits.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/ReviewProject.h"

#include <algorithm>
#include <cmath>

namespace container::renderer {
namespace {

using MeasurementKind = util::ReviewMeasurementKind;
using MeasurementPlane = util::ReviewMeasurementPlane;
using MeasurementStatus = util::ReviewMeasurementStatus;
using Calibration = util::ReviewMeasurementCalibrationStatus;
using Unit = util::ReviewMeasurementCanonicalUnit;

bool IsBoxQuantity(MeasurementKind kind) {
  return kind == MeasurementKind::RegionArea || kind == MeasurementKind::RegionVolume;
}

bool IsVolumeQuantity(MeasurementKind kind) {
  return kind == MeasurementKind::SolidVolume || kind == MeasurementKind::RegionVolume;
}

bool IsMeshQuantity(MeasurementKind kind) {
  return kind == MeasurementKind::SurfaceArea || IsBoxQuantity(kind) || IsVolumeQuantity(kind);
}

util::ReviewMeasurementPoint StorePoint(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

glm::dvec3 LoadPoint(const util::ReviewMeasurementPoint& point) {
  return {point[0], point[1], point[2]};
}

std::array<util::ReviewMeasurementPoint, 3> StoreFace(const MeasurementSourceFace& face) {
  return {StorePoint(face.worldPositions[0]), StorePoint(face.worldPositions[1]),
      StorePoint(face.worldPositions[2])};
}

std::optional<std::array<uint32_t, 3>> ReferencedGltfDraw(const util::ReviewProjectSelection& object) {
  if (!object.gltfSourceNode || !object.gltfPrimitive) return std::nullopt;
  return std::array{*object.gltfSourceNode, *object.gltfPrimitive, object.gltfInstance.value_or(UINT32_MAX)};
}

double SurfaceArea(const MeasurementSurfaceReport& report, MeasurementPlane plane) {
  switch (plane) {
  case MeasurementPlane::AsDrawn: return report.surfaceArea;
  case MeasurementPlane::XY: return report.projectedAreas[0];
  case MeasurementPlane::XZ: return report.projectedAreas[1];
  case MeasurementPlane::YZ: return report.projectedAreas[2];
  }
  return std::numeric_limits<double>::quiet_NaN();
}

template<class Entry>
std::optional<double> CompleteMaterialVolume(const std::vector<Entry>& entries) {
  if (entries.empty()) return std::nullopt;
  double sum = 0.0;
  for (const auto& entry : entries) {
    if (!entry.materialVolumeWorld) return std::nullopt;
    sum += *entry.materialVolumeWorld;
  }
  return sum;
}

} // namespace

std::optional<util::ReviewMeasurement> RendererFrontend::captureReviewMeshMeasurement(
    MeasurementKind kind, MeasurementPlane plane, std::optional<double> declaredScale) {
  if (!IsMeshQuantity(kind) || (kind != MeasurementKind::SurfaceArea && plane != MeasurementPlane::AsDrawn))
    return std::nullopt;
  const auto selected = reviewMeshSelectedFaces();
  if (!selected || selected->empty()) return std::nullopt;

  util::ReviewMeasurement record;
  record.kind = kind;
  record.plane = plane;
  const bool hasDeclaredScale = declaredScale && std::isfinite(*declaredScale) && *declaredScale > 0.0;
  if (hasDeclaredScale) {
    record.calibrationStatus = Calibration::Declared;
    record.metersPerRendererUnit = declaredScale;
  }
  if (IsBoxQuantity(kind)) {
    if (!subs_.guiManager) return std::nullopt;
    const auto controls = subs_.guiManager->surfaceSelectionControls();
    if (controls.regionMode != MeasurementRegionMode::Box) return std::nullopt;
    const auto& box = controls.regionBox;
    record.regionBox = util::ReviewMeasurementRegionBox{.center = StorePoint(box.center),
        .rotationDegrees = StorePoint(box.rotationDegrees), .dimensions = StorePoint(box.dimensions)};
  }
  std::array<std::optional<util::ReviewProjectSelection>, 2> identities;
  record.anchors.reserve(selected->size());
  for (const auto& item : *selected) {
    auto& identity = identities[item.bim];
    if (!identity) identity = reviewMeasurementSourceIdentity(item.bim);
    if (!identity) return std::nullopt;
    MeasurementSourceFace face;
    auto source = captureMeasurementFaceReference(item.bim, item.drawIndex, item.firstIndex, *identity, face);
    if (!source) return std::nullopt;
    source->barycentric.fill(1.0 / 3.0);
    util::ReviewMeasurementAnchor anchor;
    anchor.fromGeometry = true;
    anchor.snapKind = util::ReviewMeasurementSnapKind::FaceInterior;
    anchor.occurrenceLabel = measurementOccurrenceLabel(item.bim, item.drawIndex);
    anchor.source = std::move(source);
    record.anchors.push_back(std::move(anchor));
  }
  if (recalculateReviewMeshMeasurement(record, true) != MeasurementStatus::Verified)
    return std::nullopt;
  return record;
}

MeasurementStatus RendererFrontend::recalculateReviewMeshMeasurement(
    util::ReviewMeasurement& record, bool force) const {
  if (!IsMeshQuantity(record.kind) || record.anchors.empty() ||
      record.anchors.size() > util::kMaxReviewMeasurementMeshFaces)
    return MeasurementStatus::Unresolved;

  const bool volume = IsVolumeQuantity(record.kind);
  const bool usesBox = IsBoxQuantity(record.kind);
  if (usesBox != record.regionBox.has_value() ||
      (record.kind != MeasurementKind::SurfaceArea && record.plane != MeasurementPlane::AsDrawn))
    return MeasurementStatus::Unresolved;
  MeasurementRegionBox box;
  std::optional<MeasurementRegionClipFrame> frame;
  if (usesBox) {
    box = {.center = LoadPoint(record.regionBox->center),
        .rotationDegrees = LoadPoint(record.regionBox->rotationDegrees),
        .dimensions = LoadPoint(record.regionBox->dimensions)};
    frame = MakeMeasurementRegionClipFrame(box);
    if (!frame) return MeasurementStatus::Unresolved;
  }

  std::map<std::array<uint32_t, 3>, std::vector<uint32_t>> gltfDraws;
  for (const auto& anchor : record.anchors) {
    if (anchor.source) {
      if (const auto identity = ReferencedGltfDraw(anchor.source->object)) gltfDraws.try_emplace(*identity);
    }
  }
  if (!gltfDraws.empty()) {
    for (const auto index : sceneGraph_.renderableNodes()) {
      if (const auto identity = measurementGltfDrawIdentity(index)) {
        if (const auto draw = gltfDraws.find(*identity); draw != gltfDraws.end()) draw->second.push_back(index);
      }
    }
  }
  MeasurementSurfaceSelection::Picks selected;
  std::vector<MeasurementSourceFace> faces(record.anchors.size());
  std::vector<MeasurementPointUnits> units(record.anchors.size());
  auto status = MeasurementStatus::Verified;
  bool changed = force || record.status != MeasurementStatus::Verified;
  for (size_t i = 0; i < record.anchors.size(); ++i) {
    auto& anchor = record.anchors[i];
    anchor.status = MeasurementStatus::Unresolved;
    if (const auto& reference = anchor.source) {
      const auto& object = reference->object;
      const bool bim = !object.gltfSourceNode.has_value();
      std::optional<std::span<const uint32_t>> draws;
      if (const auto identity = ReferencedGltfDraw(object)) draws.emplace(gltfDraws.at(*identity));
      uint32_t drawIndex{};
      anchor.status = resolveMeasurementFaceReference(*reference, bim, faces[i], drawIndex, draws);
      if (anchor.status == MeasurementStatus::Verified) {
        const auto occurrence = bim ? subs_.bimManager->measurementSurfaceOccurrenceForObject(drawIndex)
                                     : subs_.sceneController->measurementSurfaceOccurrenceForNode(drawIndex);
        if (occurrence == UINT32_MAX) {
          anchor.status = MeasurementStatus::Unresolved;
        } else {
          selected[{bim, occurrence}].push_back(faces[i].sourceFirstIndex);
          units[i] = {true, measurementOccurrenceScale(bim, occurrence)};
          changed |= anchor.worldFace != StoreFace(faces[i]) || units[i].metersPerRendererUnit != anchor.metersPerRendererUnit;
        }
      }
    }
    status = std::max(status, anchor.status);
  }
  if (status != MeasurementStatus::Verified) return status;
  for (auto& [occurrence, ids] : selected) {
    std::ranges::sort(ids);
    if (std::ranges::adjacent_find(ids) != ids.end()) return MeasurementStatus::Ambiguous;
  }
  if (!changed) return MeasurementStatus::Verified;

  double amount = 0.0;
  for (const auto& [occurrence, ids] : selected) {
    // Build the complete topology of each source occurrence. Validating only
    // the saved triangles would lose neighboring connectivity and seam checks.
    const MeasurementSurfaceTopology topology(occurrence.bim
        ? subs_.bimManager->measurementSurfaceTriangles(occurrence.index)
        : subs_.sceneController->measurementSurfaceTriangles(occurrence.index));
    if (volume) {
      if (std::ranges::any_of(ids, [&](uint32_t id) { return !topology.triangle(id); }))
        return MeasurementStatus::Unresolved;
      std::optional<double> material;
      if (usesBox) {
        const auto clipped = MeasureRegionMaterialVolume(ValidateSelectedSolidVolume(topology, ids), box, 0u);
        if (clipped.validRegion) material = CompleteMaterialVolume(clipped.entries);
      } else {
        material = CompleteMaterialVolume(MeasureSelectedSolidVolume(topology, ids).entries);
      }
      if (!material) return MeasurementStatus::Unresolved;
      amount += *material;
    } else if (frame) {
      std::vector<std::array<glm::dvec3, 3>> triangles;
      triangles.reserve(ids.size());
      for (const auto id : ids) {
        const auto* triangle = topology.triangle(id);
        if (!triangle) return MeasurementStatus::Unresolved;
        triangles.push_back(triangle->worldPositions);
      }
      const auto clipped = ClipMeasurementRegionSurface(triangles, *frame, 0u);
      if (clipped.invalidFaceCount != 0) return MeasurementStatus::Unresolved;
      amount += clipped.area;
    } else {
      const auto area = topology.analyze(ids);
      if (area.selectedFaces != ids.size()) return MeasurementStatus::Unresolved;
      amount += SurfaceArea(area, record.plane);
    }
  }
  const auto scale = ResolveMeasurementScale(units, std::nullopt,
      record.calibrationStatus == Calibration::Declared ? record.metersPerRendererUnit : std::nullopt);
  if (!scale.metersPerRendererUnit &&
      (record.canonicalUnit == Unit::SquareMeters || record.canonicalUnit == Unit::CubicMeters))
    return MeasurementStatus::Unverified;
  const double factor = scale.metersPerRendererUnit.value_or(1.0);
  const double canonicalValue = amount * factor * factor * (volume ? factor : 1.0);
  if (!std::isfinite(canonicalValue) || canonicalValue < 0.0) return MeasurementStatus::Unresolved;
  for (size_t i = 0; i < record.anchors.size(); ++i) {
    const auto& face = faces[i];
    auto& anchor = record.anchors[i];
    anchor.worldFace = StoreFace(face);
    anchor.worldPosition = StorePoint(face.worldPositions[0] + (face.worldEdges[0] + face.worldEdges[1]) / 3.0);
    anchor.metersPerRendererUnit = units[i].metersPerRendererUnit;
  }
  record.canonicalValue = canonicalValue;
  record.metersPerRendererUnit = scale.metersPerRendererUnit;
  record.canonicalUnit = scale.metersPerRendererUnit ? (volume ? Unit::CubicMeters : Unit::SquareMeters)
      : (volume ? Unit::CubicRendererUnits : Unit::SquareRendererUnits);
  switch (scale.status) {
  case MeasurementUnitStatus::Known: record.calibrationStatus = Calibration::Known; break;
  case MeasurementUnitStatus::Declared: record.calibrationStatus = Calibration::Declared; break;
  case MeasurementUnitStatus::Unknown: record.calibrationStatus = Calibration::Unknown; break;
  case MeasurementUnitStatus::Incompatible: record.calibrationStatus = Calibration::Incompatible; break;
  }
  record.status = MeasurementStatus::Verified;
  return record.status;
}

} // namespace container::renderer
