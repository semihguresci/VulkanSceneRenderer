#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <utility>

namespace container::renderer {
namespace {

constexpr double kNormalTolerance = 64.0 * std::numeric_limits<double>::epsilon();

class DisjointSets {
public:
  explicit DisjointSets(size_t count) : parent_(count), rank_(count) {
    std::iota(parent_.begin(), parent_.end(), size_t{0});
  }

  size_t find(size_t node) {
    while (parent_[node] != node) {
      parent_[node] = parent_[parent_[node]];
      node = parent_[node];
    }
    return node;
  }

  void join(size_t a, size_t b) {
    a = find(a);
    b = find(b);
    if (a == b) {
      return;
    }
    if (rank_[a] < rank_[b]) {
      std::swap(a, b);
    }
    parent_[b] = a;
    if (rank_[a] == rank_[b]) {
      ++rank_[a];
    }
  }

private:
  std::vector<size_t> parent_;
  std::vector<uint8_t> rank_;
};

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
};

constexpr size_t NextCorner(size_t corner) {
  return (corner + 1u) % 3u;
}

void SortUnique(std::vector<size_t> &indices) {
  std::ranges::sort(indices);
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
}

std::optional<glm::dvec3> TriangleNormal(const MeasurementSurfaceTriangle &triangle) {
  if (triangle.vertexIds[0] == triangle.vertexIds[1] ||
      triangle.vertexIds[1] == triangle.vertexIds[2] ||
      triangle.vertexIds[2] == triangle.vertexIds[0]) {
    return std::nullopt;
  }
  const auto &p = triangle.worldPositions;
  const glm::dvec3 ab = p[1] - p[0];
  const glm::dvec3 ac = p[2] - p[0];
  const double abLength = std::hypot(ab.x, ab.y, ab.z);
  const double acLength = std::hypot(ac.x, ac.y, ac.z);
  if (!std::isfinite(abLength) || !std::isfinite(acLength) ||
      abLength <= 0.0 || acLength <= 0.0) {
    return std::nullopt;
  }
  const glm::dvec3 normal = glm::cross(ab / abLength, ac / acLength);
  const double length = glm::length(normal);
  if (length <= kNormalTolerance) {
    return std::nullopt;
  }
  return normal / length;
}

double CreaseCosine(double degrees) {
  const double clamped = std::isfinite(degrees) ? std::clamp(degrees, 0.0, 180.0) : 0.0;
  return std::cos(clamped * (std::numbers::pi / 180.0));
}

std::array<double, 3> PositionKey(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

size_t CountBoundaryLoops(std::span<const BoundaryEdge> edges) {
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
  DisjointSets edgeSets(edges.size());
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

  std::vector<size_t> loopLengths(edges.size());
  std::vector<bool> irregularLoops(edges.size());
  for (size_t edge = 0; edge < edges.size(); ++edge) {
    const size_t component = edgeSets.find(edge);
    ++loopLengths[component];
    irregularLoops[component] = irregularLoops[component] || branched[edge];
  }
  size_t count = 0;
  for (size_t component = 0; component < edges.size(); ++component) {
    if (loopLengths[component] >= 3u && !irregularLoops[component]) {
      ++count;
    }
  }
  return count;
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

  DisjointSets sourceSets(triangles_.size());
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

  DisjointSets vertexSets(indexedVertices.size());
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
  std::vector<size_t> touchedSources;
  std::vector<size_t> touchedEdges;
  touchedSources.reserve(faces.size());
  touchedEdges.reserve(faces.size() * 3u);
  for (const size_t face : faces) {
    touchedSources.push_back(sourceComponents_[face]);
    const auto &edges = triangleEdges_[face];
    touchedEdges.insert(touchedEdges.end(), edges.begin(), edges.end());
  }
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
  DisjointSets selectedComponents(faces.size());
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
      report.boundaryEdges.push_back(worldSegment(edge));
      boundary.push_back({component, edge.vertices});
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
  report.boundaryLoops = CountBoundaryLoops(boundary);
  return report;
}

} // namespace container::renderer
