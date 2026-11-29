#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "MeasurementDisjointSets.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <numbers>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace container::renderer {
namespace {

constexpr double kNormalTolerance = 64.0 * std::numeric_limits<double>::epsilon();

using detail::MeasurementDisjointSets;

struct IndexedEdgeUse {
  std::array<size_t, 2> vertices;
  size_t face;
  size_t corner;
};

struct IndexedEdge {
  size_t firstUse;
  size_t useCount;
};

struct IndexedVertex {
  uint32_t sourceId;
  std::array<double, 3> position;
  bool operator==(const IndexedVertex &) const = default;
};

struct IndexedVertexHash {
  size_t operator()(const IndexedVertex &vertex) const noexcept {
    size_t hash = std::hash<uint32_t>{}(vertex.sourceId);
    for (const double coordinate : vertex.position) {
      hash ^= std::hash<double>{}(coordinate) + 0x9e3779b9u + (hash << 6u) + (hash >> 2u);
    }
    return hash;
  }
};

struct GeometricEdge {
  size_t sourceComponent;
  std::array<std::array<double, 3>, 2> positions;
  size_t indexedEdge;
  bool reversed;
};

struct BoundaryEdge {
  size_t component;
  std::array<size_t, 2> vertices;
  double length;
};

// Compensate for small contributions lost when adding to a larger total.
// A positive sum outside the representable range remains infinity.
class MeasurementSum {
public:
  void add(double value) {
    if (!std::isfinite(sum_)) return;
    const double adjusted = value - correction_;
    const double next = sum_ + adjusted;
    correction_ = std::isfinite(next) ? (next - sum_) - adjusted : 0.0;
    sum_ = next;
  }

  [[nodiscard]] double value() const { return sum_; }

private:
  double sum_{};
  double correction_{};
};

constexpr size_t NextCorner(size_t corner) {
  return (corner + 1u) % 3u;
}

void SortUnique(std::vector<size_t> &indices) {
  std::ranges::sort(indices);
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
}

double Length(glm::dvec3 value) {
  return std::hypot(value.x, value.y, value.z);
}

struct ScaledTriangleCross {
  glm::dvec3 unitEdgesCross;
  double lengthAB;
  double lengthAC;
};

std::optional<ScaledTriangleCross> UnitEdgeCross(const std::array<glm::dvec3, 3> &p) {
  const glm::dvec3 ab = p[1] - p[0];
  const glm::dvec3 ac = p[2] - p[0];
  const double lengthAB = Length(ab);
  const double lengthAC = Length(ac);
  if (!std::isfinite(lengthAB) || !std::isfinite(lengthAC) ||
      lengthAB <= 0.0 || lengthAC <= 0.0) {
    return std::nullopt;
  }
  return ScaledTriangleCross{glm::cross(ab / lengthAB, ac / lengthAC), lengthAB, lengthAC};
}

std::optional<glm::dvec3> TriangleNormal(const MeasurementSurfaceTriangle &triangle) {
  if (triangle.vertexIds[0] == triangle.vertexIds[1] ||
      triangle.vertexIds[1] == triangle.vertexIds[2] ||
      triangle.vertexIds[2] == triangle.vertexIds[0]) {
    return std::nullopt;
  }
  const auto cross = UnitEdgeCross(triangle.worldPositions);
  if (!cross) {
    return std::nullopt;
  }
  const double length = glm::length(cross->unitEdgesCross);
  if (length <= kNormalTolerance) {
    return std::nullopt;
  }
  return cross->unitEdgesCross / length;
}

// Multiply by both world edge lengths and divide by two without overflowing
// or underflowing an intermediate cross product.
std::array<double, 4> TriangleAreas(const MeasurementSurfaceTriangle &triangle) {
  const auto cross = UnitEdgeCross(triangle.worldPositions);
  if (!cross) return {};
  int exponentAB{}, exponentAC{};
  const double scaleAB = std::frexp(cross->lengthAB, &exponentAB);
  const double scaleAC = std::frexp(cross->lengthAC, &exponentAC);
  const auto scale = [&](double component) {
    int exponent{};
    const double fraction = std::frexp(std::abs(component), &exponent);
    return std::ldexp(scaleAB * scaleAC * fraction, exponentAB + exponentAC + exponent - 1);
  };
  const auto &normal = cross->unitEdgesCross;
  return {scale(Length(normal)), scale(normal.z), scale(normal.y), scale(normal.x)};
}

double CreaseCosine(double degrees) {
  const double clamped = std::isfinite(degrees) ? std::clamp(degrees, 0.0, 180.0) : 0.0;
  return std::cos(clamped * (std::numbers::pi / 180.0));
}

std::array<double, 3> PositionKey(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

std::vector<double> BoundaryLoopLengths(std::span<const BoundaryEdge> edges) {
  // Qualify vertex incidences by selected face component. Two patches touching
  // only at a vertex still have independent boundary loops.
  struct Use {
    std::array<size_t, 2> key;
    size_t edge;
  };
  std::vector<Use> uses;
  uses.reserve(edges.size() * 2u);
  for (size_t edge = 0; edge < edges.size(); ++edge) {
    for (const size_t vertex : edges[edge].vertices) {
      uses.push_back({{edges[edge].component, vertex}, edge});
    }
  }
  std::ranges::sort(uses, {}, &Use::key);
  MeasurementDisjointSets edgeSets(edges.size());
  std::vector<bool> branched(edges.size());
  for (size_t first = 0; first < uses.size();) {
    size_t end = first + 1;
    while (end < uses.size() && uses[end].key == uses[first].key) {
      ++end;
    }
    if (end - first == 2u) {
      edgeSets.join(uses[first].edge, uses[first + 1].edge);
    } else {
      for (size_t i = first; i < end; ++i) {
        branched[uses[i].edge] = true;
      }
    }
    first = end;
  }

  struct Component {
    size_t edgeCount{};
    bool irregular{};
    MeasurementSum length;
  };
  std::vector<Component> components(edges.size());
  for (size_t edge = 0; edge < edges.size(); ++edge) {
    auto &component = components[edgeSets.find(edge)];
    ++component.edgeCount;
    component.irregular = component.irregular || branched[edge];
    component.length.add(edges[edge].length);
  }
  std::vector<double> lengths;
  for (const auto &component : components) {
    if (component.edgeCount >= 3u && !component.irregular) {
      lengths.push_back(component.length.value());
    }
  }
  return lengths;
}

} // namespace

MeasurementSurfaceTopology::MeasurementSurfaceTopology(
    std::vector<MeasurementSurfaceTriangle> triangles) {
  std::ranges::stable_sort(triangles, {}, &MeasurementSurfaceTriangle::id);
  normals_.reserve(triangles.size());
  size_t kept = 0;
  for (const auto &triangle : triangles) {
    if (kept > 0 && triangles[kept - 1].id == triangle.id) {
      continue;
    }
    if (const auto normal = TriangleNormal(triangle)) {
      normals_.push_back(*normal);
      triangles[kept++] = triangle;
    }
  }
  triangles.resize(kept);
  triangles_ = std::move(triangles);

  std::unordered_map<IndexedVertex, size_t, IndexedVertexHash> indexedVertices;
  std::vector<std::array<size_t, 3>> faceVertices(triangles_.size());
  std::vector<IndexedEdgeUse> uses;
  uses.reserve(triangles_.size() * 3u);
  for (size_t face = 0; face < triangles_.size(); ++face) {
    auto &vertices = faceVertices[face];
    for (size_t corner = 0; corner < vertices.size(); ++corner) {
      const auto &triangle = triangles_[face];
      // Independently moved rows of one occurrence may still carry their
      // original shared source IDs. Treat the moved vertices as separate.
      const IndexedVertex key{triangle.vertexIds[corner], PositionKey(triangle.worldPositions[corner])};
      vertices[corner] = indexedVertices.try_emplace(key, indexedVertices.size()).first->second;
    }
    for (size_t corner = 0; corner < vertices.size(); ++corner) {
      const auto [lo, hi] = std::minmax(vertices[corner], vertices[NextCorner(corner)]);
      uses.push_back({{lo, hi}, face, corner});
    }
  }
  std::ranges::sort(uses, [](const IndexedEdgeUse &a, const IndexedEdgeUse &b) {
    return std::tie(a.vertices, a.face, a.corner) < std::tie(b.vertices, b.face, b.corner);
  });

  MeasurementDisjointSets sourceSets(triangles_.size());
  std::vector<IndexedEdge> indexedEdges;
  for (size_t firstUse = 0; firstUse < uses.size();) {
    size_t end = firstUse + 1;
    while (end < uses.size() && uses[end].vertices == uses[firstUse].vertices) {
      sourceSets.join(uses[firstUse].face, uses[end].face);
      ++end;
    }
    indexedEdges.push_back({firstUse, end - firstUse});
    firstUse = end;
  }
  sourceComponents_.resize(triangles_.size());
  sourceKinds_.assign(triangles_.size(), ComponentKind::Closed);
  for (size_t face = 0; face < triangles_.size(); ++face) {
    sourceComponents_[face] = sourceSets.find(face);
  }

  MeasurementDisjointSets vertexSets(indexedVertices.size());
  std::vector<GeometricEdge> geometricEdges;
  geometricEdges.reserve(indexedEdges.size());
  for (size_t edge = 0; edge < indexedEdges.size(); ++edge) {
    const auto &use = uses[indexedEdges[edge].firstUse];
    const auto &positions = triangles_[use.face].worldPositions;
    std::array endpoints{PositionKey(positions[use.corner]),
                         PositionKey(positions[NextCorner(use.corner)])};
    const bool reversed = endpoints[1] < endpoints[0];
    if (reversed) {
      std::swap(endpoints[0], endpoints[1]);
    }
    geometricEdges.push_back({sourceComponents_[use.face], endpoints, edge, reversed});
  }
  const auto seamKey = [](const GeometricEdge &edge) {
    return std::tie(edge.sourceComponent, edge.positions);
  };
  std::ranges::sort(geometricEdges, {}, seamKey);
  std::vector<std::optional<size_t>> seamPartners(indexedEdges.size());
  for (size_t first = 0; first < geometricEdges.size();) {
    size_t end = first + 1;
    while (end < geometricEdges.size() && seamKey(geometricEdges[end]) == seamKey(geometricEdges[first])) {
      ++end;
    }
    if (end - first == 2u) {
      const auto &left = geometricEdges[first];
      const auto &right = geometricEdges[first + 1];
      const auto &a = indexedEdges[left.indexedEdge];
      const auto &b = indexedEdges[right.indexedEdge];
      if (a.useCount == 1u && b.useCount == 1u && left.reversed != right.reversed) {
        seamPartners[left.indexedEdge] = right.indexedEdge;
        seamPartners[right.indexedEdge] = left.indexedEdge;
        const auto &aUse = uses[a.firstUse];
        const auto &bUse = uses[b.firstUse];
        vertexSets.join(faceVertices[aUse.face][aUse.corner],
                        faceVertices[bUse.face][NextCorner(bUse.corner)]);
        vertexSets.join(faceVertices[aUse.face][NextCorner(aUse.corner)],
                        faceVertices[bUse.face][bUse.corner]);
      }
    }
    first = end;
  }

  triangleEdges_.resize(triangles_.size());
  edges_.reserve(indexedEdges.size());
  edgeFaces_.reserve(uses.size());
  for (size_t indexed = 0; indexed < indexedEdges.size(); ++indexed) {
    const auto partner = seamPartners[indexed];
    if (partner && *partner < indexed) {
      continue;
    }
    const auto &edge = indexedEdges[indexed];
    const auto &use = uses[edge.firstUse];
    const size_t firstFace = edgeFaces_.size();
    const auto appendUses = [&](const IndexedEdge &input) {
      for (const auto &entry : std::span{uses}.subspan(input.firstUse, input.useCount)) {
        triangleEdges_[entry.face][entry.corner] = edges_.size();
        edgeFaces_.push_back(entry.face);
      }
    };
    appendUses(edge);
    if (partner) {
      appendUses(indexedEdges[*partner]);
    }

    // Only the two witnessed seam edges join. Vertex representatives are
    // shared for counting loops, never for inferring further edge adjacency.
    const auto &vertices = faceVertices[use.face];
    const size_t count = edgeFaces_.size() - firstFace;
    edges_.push_back({firstFace, count, {vertexSets.find(vertices[use.corner]),
                                        vertexSets.find(vertices[NextCorner(use.corner)])},
                      use.corner});
    auto &kind = sourceKinds_[sourceComponents_[use.face]];
    kind = std::max(kind, edgeComponentKind(count));
  }
}

std::optional<size_t> MeasurementSurfaceTopology::faceIndex(uint32_t id) const {
  const auto found = std::ranges::lower_bound(triangles_, id, {}, &MeasurementSurfaceTriangle::id);
  if (found == triangles_.end() || found->id != id) {
    return std::nullopt;
  }
  return static_cast<size_t>(found - triangles_.begin());
}

const MeasurementSurfaceTriangle *MeasurementSurfaceTopology::triangle(uint32_t id) const {
  const auto index = faceIndex(id);
  return index ? &triangles_[*index] : nullptr;
}

std::vector<uint32_t> MeasurementSurfaceTopology::allFaceIds() const {
  std::vector<uint32_t> result;
  result.reserve(triangles_.size());
  for (const auto &triangle : triangles_) result.push_back(triangle.id);
  return result;
}

std::vector<MeasurementSelectedSurfaceFace> MeasurementSurfaceTopology::selectedTopologyFaces(
    std::span<const uint32_t> ids) const {
  const auto indices = faceIndices(ids);
  std::vector<MeasurementSelectedSurfaceFace> selected;
  selected.reserve(indices.size());
  for (const size_t index : indices) {
    const auto &triangle = triangles_[index];
    MeasurementSelectedSurfaceFace face{.id = triangle.id,
        .worldPositions = triangle.worldPositions, .edgeIds = triangleEdges_[index]};
    for (size_t corner = 0; corner < face.vertexIds.size(); ++corner) {
      const auto &edge = edges_[face.edgeIds[corner]];
      const auto &start = triangles_[edgeFaces_[edge.firstFace]].worldPositions[edge.corner];
      face.vertexIds[corner] = edge.vertices[start == face.worldPositions[corner] ? 0u : 1u];
    }
    selected.push_back(face);
  }
  return selected;
}

MeasurementSurfaceBoundaryLoops MeasurementSurfaceTopology::boundaryLoops(
    std::span<const uint32_t> ids, size_t maxLoops, size_t maxVerticesPerLoop) const {
  const auto faces = selectedTopologyFaces(ids);
  struct SelectedUse {
    size_t face;
    size_t corner;
    size_t count{1};
  };
  MeasurementDisjointSets components(faces.size());
  std::map<size_t, SelectedUse> uses;
  for (size_t face = 0; face < faces.size(); ++face) {
    for (size_t corner = 0; corner < 3; ++corner) {
      const auto [it, inserted] = uses.try_emplace(faces[face].edgeIds[corner], SelectedUse{face, corner});
      if (!inserted) {
        ++it->second.count;
        components.join(face, it->second.face);
      }
    }
  }

  using Vertex = std::pair<size_t, size_t>; // Selected component and canonical vertex.
  struct LoopEdge {
    std::array<Vertex, 2> vertices;
    std::array<MeasurementSurfaceBoundaryCorner, 2> corners;
    bool manifold;
  };
  struct IncidentEdges {
    std::array<size_t, 2> edges{};
    size_t count{};
  };
  std::vector<LoopEdge> boundary;
  std::map<Vertex, IncidentEdges> incidentEdges;
  for (const auto &[edge, use] : uses) {
    if (use.count != 1) continue;
    const auto &face = faces[use.face];
    const auto component = components.find(use.face);
    const auto next = NextCorner(use.corner);
    const std::array vertices{Vertex{component, face.vertexIds[use.corner]},
                              Vertex{component, face.vertexIds[next]}};
    for (const auto &vertex : vertices) {
      auto &incident = incidentEdges[vertex];
      if (incident.count < incident.edges.size()) incident.edges[incident.count] = boundary.size();
      ++incident.count;
    }
    const auto startCorner = static_cast<uint8_t>(use.corner);
    const auto nextCorner = static_cast<uint8_t>(next);
    boundary.push_back({vertices,
        {MeasurementSurfaceBoundaryCorner{face.id, startCorner, nextCorner},
         MeasurementSurfaceBoundaryCorner{face.id, nextCorner, startCorner}},
        edges_[edge].faceCount <= 2});
  }

  MeasurementSurfaceBoundaryLoops result;
  std::vector<bool> visited(boundary.size());
  for (size_t first = 0; first < boundary.size(); ++first) {
    if (visited[first]) continue;
    const auto start = boundary[first].vertices[0];
    auto vertex = start;
    size_t edge = first;
    size_t vertexCount = 0;
    std::vector<MeasurementSurfaceBoundaryCorner> loop;
    while (!visited[edge]) {
      visited[edge] = true;
      const auto &current = boundary[edge];
      if (!current.manifold || incidentEdges.at(vertex).count != 2) break;
      const size_t endpoint = current.vertices[0] == vertex ? 0u : 1u;
      if (++vertexCount <= maxVerticesPerLoop) loop.push_back(current.corners[endpoint]);
      vertex = current.vertices[1u - endpoint];
      const auto &incident = incidentEdges.at(vertex);
      if (incident.count != 2) break;
      edge = incident.edges[incident.edges[0] == edge ? 1u : 0u];
    }
    if (edge != first || vertex != start || vertexCount < 3) continue;
    if (vertexCount > maxVerticesPerLoop || result.loops.size() >= maxLoops) {
      result.truncated = true;
    } else {
      result.loops.push_back(std::move(loop));
    }
  }
  return result;
}

std::vector<size_t> MeasurementSurfaceTopology::faceIndices(std::span<const uint32_t> ids) const {
  std::vector<size_t> indices;
  indices.reserve(ids.size());
  for (const uint32_t id : ids) {
    if (const auto index = faceIndex(id)) {
      indices.push_back(*index);
    }
  }
  SortUnique(indices);
  return indices;
}

std::vector<uint32_t> MeasurementSurfaceTopology::faceIds(std::vector<size_t> indices) const {
  std::ranges::sort(indices);
  std::vector<uint32_t> ids;
  ids.reserve(indices.size());
  for (const size_t index : indices) {
    ids.push_back(triangles_[index].id);
  }
  return ids;
}

std::span<const size_t> MeasurementSurfaceTopology::incidentFaces(const Edge &edge) const {
  return std::span{edgeFaces_}.subspan(edge.firstFace, edge.faceCount);
}

std::array<glm::dvec3, 2> MeasurementSurfaceTopology::worldSegment(const Edge &edge) const {
  const auto &positions = triangles_[edgeFaces_[edge.firstFace]].worldPositions;
  return {positions[edge.corner], positions[NextCorner(edge.corner)]};
}

bool MeasurementSurfaceTopology::allowsCrease(size_t from, size_t to, double cosine) const {
  return glm::dot(normals_[from], normals_[to]) + kNormalTolerance >= cosine;
}

MeasurementSurfaceTopology::ComponentKind MeasurementSurfaceTopology::edgeComponentKind(
    size_t faceCount) {
  if (faceCount == 1u) {
    return ComponentKind::Open;
  }
  return faceCount == 2u ? ComponentKind::Closed : ComponentKind::NonManifold;
}

std::vector<uint32_t> MeasurementSurfaceTopology::pick(
    uint32_t seed, MeasurementSurfacePickMode mode, MeasurementSurfaceFilter filter,
    double creaseDegrees) const {
  const auto index = faceIndex(seed);
  if (!index) {
    return {};
  }
  const auto kind = sourceKinds_[sourceComponents_[*index]];
  if ((filter == MeasurementSurfaceFilter::OpenOnly && kind != ComponentKind::Open) ||
      (filter == MeasurementSurfaceFilter::ClosedOnly && kind != ComponentKind::Closed)) {
    return {};
  }
  if (mode == MeasurementSurfacePickMode::Triangle) {
    return {seed};
  }

  const bool patch = mode == MeasurementSurfacePickMode::Patch;
  const double cosine = CreaseCosine(creaseDegrees);
  std::vector<bool> visited(triangles_.size());
  std::vector<size_t> faces{*index};
  visited[*index] = true;
  for (size_t cursor = 0; cursor < faces.size(); ++cursor) {
    const size_t face = faces[cursor];
    for (const size_t edgeIndex : triangleEdges_[face]) {
      const auto &edge = edges_[edgeIndex];
      if (patch && edge.faceCount != 2u) {
        continue;
      }
      for (const size_t next : incidentFaces(edge)) {
        if (!visited[next] && (!patch || allowsCrease(face, next, cosine))) {
          visited[next] = true;
          faces.push_back(next);
        }
      }
    }
  }
  return faceIds(std::move(faces));
}

std::vector<uint32_t> MeasurementSurfaceTopology::grow(std::span<const uint32_t> ids,
                                                      double creaseDegrees) const {
  auto faces = faceIndices(ids);
  if (faces.empty()) {
    return {};
  }
  const double cosine = CreaseCosine(creaseDegrees);
  std::vector<bool> selected(triangles_.size());
  for (const size_t face : faces) {
    selected[face] = true;
  }
  const size_t originalCount = faces.size();
  for (size_t i = 0; i < originalCount; ++i) {
    const size_t face = faces[i];
    for (const size_t edgeIndex : triangleEdges_[face]) {
      const auto &edge = edges_[edgeIndex];
      if (edge.faceCount != 2u) {
        continue;
      }
      for (const size_t next : incidentFaces(edge)) {
        if (!selected[next] && allowsCrease(face, next, cosine)) {
          selected[next] = true;
          faces.push_back(next);
        }
      }
    }
  }
  return faceIds(std::move(faces));
}

std::vector<uint32_t> MeasurementSurfaceTopology::shrink(std::span<const uint32_t> ids) const {
  const auto faces = faceIndices(ids);
  std::vector<uint32_t> kept;
  kept.reserve(faces.size());
  for (const size_t face : faces) {
    const bool onBoundary = std::ranges::any_of(triangleEdges_[face], [&](size_t edgeIndex) {
      const auto count = std::ranges::count_if(incidentFaces(edges_[edgeIndex]), [&](size_t neighbor) {
        return std::ranges::binary_search(faces, neighbor);
      });
      return count == 1;
    });
    if (!onBoundary) {
      kept.push_back(triangles_[face].id);
    }
  }
  return kept;
}

MeasurementSurfaceReport MeasurementSurfaceTopology::analyze(std::span<const uint32_t> ids) const {
  const auto faces = faceIndices(ids);
  MeasurementSurfaceReport report{.selectedFaces = faces.size()};
  std::array<MeasurementSum, 4> areaTotals;
  std::vector<size_t> touchedSources;
  std::vector<size_t> touchedEdges;
  touchedSources.reserve(faces.size());
  touchedEdges.reserve(faces.size() * 3u);
  for (const size_t face : faces) {
    const auto areas = TriangleAreas(triangles_[face]);
    for (size_t index = 0; index < areas.size(); ++index)
      areaTotals[index].add(areas[index]);
    touchedSources.push_back(sourceComponents_[face]);
    const auto &edges = triangleEdges_[face];
    touchedEdges.insert(touchedEdges.end(), edges.begin(), edges.end());
  }
  report.surfaceArea = areaTotals[0].value();
  for (size_t axis = 0; axis < report.projectedAreas.size(); ++axis)
    report.projectedAreas[axis] = areaTotals[axis + 1].value();
  SortUnique(touchedSources);
  SortUnique(touchedEdges);
  for (const size_t sourceComponent : touchedSources) {
    switch (sourceKinds_[sourceComponent]) {
    case ComponentKind::Closed: ++report.sourceClosedComponents; break;
    case ComponentKind::Open: ++report.sourceOpenComponents; break;
    case ComponentKind::NonManifold: ++report.sourceNonManifoldComponents; break;
    }
  }

  struct SelectedEdge {
    size_t edge;
    size_t localFace;
    size_t faceCount;
  };
  std::vector<SelectedEdge> selectedEdges;
  selectedEdges.reserve(touchedEdges.size());
  MeasurementDisjointSets selectedComponents(faces.size());
  for (const size_t edgeIndex : touchedEdges) {
    SelectedEdge picked{.edge = edgeIndex};
    const auto &edge = edges_[edgeIndex];
    for (const size_t incident : incidentFaces(edge)) {
      const auto found = std::ranges::lower_bound(faces, incident);
      if (found == faces.end() || *found != incident) {
        continue;
      }
      const size_t localIndex = static_cast<size_t>(found - faces.begin());
      if (picked.faceCount++ == 0u) {
        picked.localFace = localIndex;
      } else {
        selectedComponents.join(picked.localFace, localIndex);
      }
    }
    selectedEdges.push_back(picked);
    if (edge.faceCount > 2u) {
      report.nonManifoldEdges.push_back(worldSegment(edge));
    }
  }

  std::vector<ComponentKind> selectedKinds(faces.size(), ComponentKind::Closed);
  std::vector<BoundaryEdge> boundary;
  for (const auto &picked : selectedEdges) {
    const auto &edge = edges_[picked.edge];
    const size_t component = selectedComponents.find(picked.localFace);
    selectedKinds[component] = std::max(selectedKinds[component], edgeComponentKind(picked.faceCount));
    if (picked.faceCount == 1u) {
      const auto segment = worldSegment(edge);
      report.boundaryEdges.push_back(segment);
      boundary.push_back({component, edge.vertices, Length(segment[1] - segment[0])});
    }
  }
  for (size_t face = 0; face < faces.size(); ++face) {
    if (selectedComponents.find(face) != face) {
      continue;
    }
    ++report.selectedComponents;
    switch (selectedKinds[face]) {
    case ComponentKind::Closed: ++report.selectedClosedComponents; break;
    case ComponentKind::Open: ++report.selectedOpenComponents; break;
    case ComponentKind::NonManifold: ++report.selectedNonManifoldComponents; break;
    }
  }
  report.boundaryLoopLengths = BoundaryLoopLengths(boundary);
  report.boundaryLoops = report.boundaryLoopLengths.size();
  return report;
}

} // namespace container::renderer
