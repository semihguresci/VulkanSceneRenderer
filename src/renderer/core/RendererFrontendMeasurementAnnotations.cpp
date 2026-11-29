#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/SceneManager.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <glm/common.hpp>
#include <glm/geometric.hpp>

namespace container::renderer {
namespace {

using util::ReviewMeasurementAnchorSource;
using util::ReviewMeasurementPoint;
using util::ReviewMeasurementStatus;

std::optional<uint32_t> SourceIndex(int32_t value) {
  return value >= 0 ? std::optional{static_cast<uint32_t>(value)} : std::nullopt;
}

std::optional<uint32_t> GltfSourceNode(const scene::SceneGraph& graph, const scene::SceneNode& node) {
  const auto* owner = graph.getNode(node.meshOwnerGraphNode);
  return SourceIndex(owner ? owner->sourceNodeIndex : node.sourceNodeIndex);
}

ReviewMeasurementPoint StoredPoint(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

std::array<ReviewMeasurementPoint, 3> StoredFace(const std::array<glm::dvec3, 3>& face) {
  return {StoredPoint(face[0]), StoredPoint(face[1]), StoredPoint(face[2])};
}

bool StoreSnapCoordinates(ReviewMeasurementAnchorSource& source, const MeasurementSurfaceHit& surface,
                          const MeasurementSnapPoint& snap) {
  if (snap.kind == MeasurementSnapKind::HitPoint || snap.kind == MeasurementSnapKind::FaceInterior) {
    source.barycentric = StoredPoint(glm::clamp(surface.barycentric, 0.0, 1.0));
    const double sum = source.barycentric[0] + source.barycentric[1] + source.barycentric[2];
    if (!std::isfinite(sum) || sum <= 0.0) return false;
    for (auto& weight : source.barycentric) weight /= sum;
    return true;
  }
  if (snap.kind == MeasurementSnapKind::Vertex) {
    const auto corner = std::ranges::find(surface.triangle, snap.worldPosition);
    if (corner == surface.triangle.end()) return false;
    source.barycentric[corner - surface.triangle.begin()] = 1.0;
    return true;
  }
  if (!snap.worldEdge) return false;
  for (uint32_t a = 0; a < 3u; ++a) {
    const uint32_t b = (a + 1u) % 3u;
    if ((*snap.worldEdge)[0] != surface.triangle[a] || (*snap.worldEdge)[1] != surface.triangle[b])
      continue;
    const auto delta = surface.triangle[b] - surface.triangle[a];
    const auto magnitude = glm::abs(delta);
    const int greatest = magnitude.x >= magnitude.y ? 0 : 1;
    const int axis = magnitude[greatest] >= magnitude.z ? greatest : 2;
    if (delta[axis] == 0.0) return false;
    const double fraction = snap.kind == MeasurementSnapKind::EdgeMidpoint ? 0.5 :
        std::clamp((snap.worldPosition[axis] - surface.triangle[a][axis]) / delta[axis], 0.0, 1.0);
    source.barycentric[a] = 1.0 - fraction;
    source.barycentric[b] = fraction;
    source.edgeCorners = std::array{a, b};
    return true;
  }
  return false;
}

} // namespace

std::optional<ReviewMeasurementAnchorSource> RendererFrontend::captureMeasurementAnnotationSource(
    bool bim, uint32_t index, const MeasurementSurfaceHit& surface, const MeasurementSnapPoint& snap) const {
  const auto identity = reviewMeasurementSourceIdentity(bim);
  if (!identity) return std::nullopt;
  MeasurementSourceFace face;
  auto source = captureMeasurementFaceReference(bim, index, surface.firstIndex, *identity, face);
  if (!source || face.worldPositions != surface.triangle || !StoreSnapCoordinates(*source, surface, snap))
    return std::nullopt;
  return source;
}

std::optional<std::array<uint32_t, 3>> RendererFrontend::measurementGltfDrawIdentity(uint32_t index) const {
  const auto* node = sceneGraph_.getNode(index);
  if (!node) return std::nullopt;
  const auto owner = GltfSourceNode(sceneGraph_, *node);
  const auto primitive = SourceIndex(node->sourcePrimitiveIndex);
  if (!owner || !primitive) return std::nullopt;
  return std::array{*owner, *primitive, SourceIndex(node->sourceInstanceIndex).value_or(UINT32_MAX)};
}

std::optional<ReviewMeasurementAnchorSource> RendererFrontend::captureMeasurementFaceReference(
    bool bim, uint32_t index, uint32_t firstIndex, const util::ReviewProjectSelection& identity,
    MeasurementSourceFace& geometry) const {
  ReviewMeasurementAnchorSource source{.object = identity};
  std::optional<MeasurementSourceFace> face;
  if (bim && subs_.bimManager) {
    const auto& manager = *subs_.bimManager;
    const auto row = manager.metadataForObject(index);
    if (!row || (row->guid.empty() && row->sourceId.empty())) return std::nullopt;
    const auto triangle = manager.measurementSourceTriangleOrdinal(index, firstIndex);
    if (!triangle) return std::nullopt;
    source.object.ifcGuid = row->guid;
    source.object.ifcSourceId = row->sourceId;
    if (row->sourceElementIndex != std::numeric_limits<uint32_t>::max())
      source.ifcSourceElement = row->sourceElementIndex;
    source.triangle = *triangle;
    face = manager.measurementSourceFace(index, *triangle);
  } else if (!bim && subs_.sceneManager && subs_.sceneController) {
    const auto* node = sceneGraph_.getNode(index);
    if (!node) return std::nullopt;
    source.object.gltfSourceNode = GltfSourceNode(sceneGraph_, *node);
    source.object.gltfPrimitive = SourceIndex(node->sourcePrimitiveIndex);
    source.object.gltfInstance = SourceIndex(node->sourceInstanceIndex);
    source.object.gltfScene = static_cast<uint32_t>(subs_.sceneManager->selectedScene());
    const auto& ranges = subs_.sceneManager->primitiveRanges();
    if (!source.object.gltfSourceNode || !source.object.gltfPrimitive || node->primitiveIndex >= ranges.size())
      return std::nullopt;
    const auto& range = ranges[node->primitiveIndex];
    if (firstIndex < range.firstIndex) return std::nullopt;
    const uint32_t offset = firstIndex - range.firstIndex;
    if (offset % 3u != 0u || offset / 3u >= range.indexCount / 3u) return std::nullopt;
    source.triangle = offset / 3u;
    face = subs_.sceneController->measurementSourceFace(index, source.triangle);
  }
  if (!face) return std::nullopt;
  geometry = *face;
  source.localFace = StoredFace(face->localPositions);
  return source;
}

ReviewMeasurementStatus RendererFrontend::resolveMeasurementFaceReference(
    const ReviewMeasurementAnchorSource& reference, bool bim, MeasurementSourceFace& geometry,
    uint32_t& drawIndex, std::optional<std::span<const uint32_t>> gltfCandidates) const {
  const auto& object = reference.object;
  std::optional<MeasurementSourceFace> face;
  if (bim && subs_.bimManager) {
    const auto& manager = *subs_.bimManager;
    if (object.ifcGuid.empty() && object.ifcSourceId.empty()) return ReviewMeasurementStatus::Unresolved;
    const auto candidates = object.ifcGuid.empty() ? manager.objectIndicesForSourceId(object.ifcSourceId)
                                                   : manager.objectIndicesForGuid(object.ifcGuid);
    for (uint32_t index : candidates) {
      const auto row = manager.metadataForObject(index);
      if (!row || row->geometryKind != BimGeometryKind::Mesh ||
          (!object.ifcGuid.empty() && row->guid != object.ifcGuid) ||
          (!object.ifcSourceId.empty() && row->sourceId != object.ifcSourceId) ||
          (reference.ifcSourceElement && row->sourceElementIndex != *reference.ifcSourceElement))
        continue;
      auto candidate = manager.measurementSourceFace(index, reference.triangle);
      if (!candidate || StoredFace(candidate->localPositions) != reference.localFace) continue;
      if (face) return ReviewMeasurementStatus::Ambiguous;
      face = std::move(candidate);
      drawIndex = index;
    }
  } else if (!bim && subs_.sceneManager && subs_.sceneController) {
    if (!object.gltfSourceNode || !object.gltfPrimitive || !object.gltfScene ||
        *object.gltfScene != subs_.sceneManager->selectedScene())
      return ReviewMeasurementStatus::Unresolved;
    const std::array identity{*object.gltfSourceNode, *object.gltfPrimitive,
        object.gltfInstance.value_or(UINT32_MAX)};
    for (uint32_t index : gltfCandidates.value_or(sceneGraph_.renderableNodes())) {
      if (measurementGltfDrawIdentity(index) != identity || !sceneGraph_.isNodeActive(index))
        continue;
      auto candidate = subs_.sceneController->measurementSourceFace(index, reference.triangle);
      if (!candidate || StoredFace(candidate->localPositions) != reference.localFace) continue;
      if (face) return ReviewMeasurementStatus::Ambiguous;
      face = std::move(candidate);
      drawIndex = index;
    }
  }
  if (!face || glm::cross(face->worldEdges[0], face->worldEdges[1]) == glm::dvec3(0.0))
    return ReviewMeasurementStatus::Unresolved;
  geometry = *face;
  return ReviewMeasurementStatus::Verified;
}

ReviewMeasurementStatus RendererFrontend::resolveMeasurementAnnotationAnchor(
    util::ReviewMeasurementAnchor& anchor, bool bim) const {
  if (!anchor.source) return ReviewMeasurementStatus::Unverified;
  const auto& reference = *anchor.source;
  MeasurementSourceFace face;
  uint32_t drawIndex{};
  const auto status = resolveMeasurementFaceReference(reference, bim, face, drawIndex);
  if (status != ReviewMeasurementStatus::Verified) return status;
  if (reference.edgeCorners && ((*reference.edgeCorners)[0] >= 3u ||
      (*reference.edgeCorners)[1] >= 3u || (*reference.edgeCorners)[0] == (*reference.edgeCorners)[1]))
    return ReviewMeasurementStatus::Unresolved;

  const auto position = face.worldPositions[0] + face.worldEdges[0] * reference.barycentric[1] +
      face.worldEdges[1] * reference.barycentric[2];
  if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
    return ReviewMeasurementStatus::Unresolved;
  anchor.worldPosition = StoredPoint(position);
  anchor.metersPerRendererUnit = bim ? subs_.bimManager->modelMetersPerRendererUnit() : gltfMeasurementScale();
  if (reference.edgeCorners) {
    const auto [a, b] = *reference.edgeCorners;
    anchor.worldEdge = std::array{StoredPoint(face.worldPositions[a]), StoredPoint(face.worldPositions[b])};
  }
  if (anchor.snapKind == util::ReviewMeasurementSnapKind::FaceInterior)
    anchor.worldFace = StoredFace(face.worldPositions);
  return ReviewMeasurementStatus::Verified;
}

} // namespace container::renderer
