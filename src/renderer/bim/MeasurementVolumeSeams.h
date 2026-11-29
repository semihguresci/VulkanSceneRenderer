#pragma once

#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>

namespace container::renderer::detail {
namespace volume_seam {

using Position = std::array<double, 3>;
using Edge = std::array<Position, 2>;

struct EdgeHash {
  size_t operator()(const Edge &edge) const noexcept {
    size_t hash = 0;
    for (const auto &point : edge)
      for (const double value : point)
        hash ^= std::hash<double>{}(value) + 0x9e3779b9u + (hash << 6u) + (hash >> 2u);
    return hash;
  }
};

struct EdgeUse {
  size_t face{};
  size_t corner{};
  bool reversed{};
};

struct Uses {
  std::array<EdgeUse, 2> pair{};
  size_t count{};
};

constexpr size_t EndCorner(size_t corner) { return (corner + 1u) % 3u; }

inline std::optional<std::pair<Edge, bool>> PositionEdge(const MeasurementSelectedSurfaceFace &face,
                                                        size_t corner) {
  const auto &start = face.worldPositions[corner];
  const auto &end = face.worldPositions[EndCorner(corner)];
  Edge edge{{{start.x, start.y, start.z}, {end.x, end.y, end.z}}};
  const auto finite = [](const Position &point) {
    return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
  };
  if (edge[0] == edge[1] || !finite(edge[0]) || !finite(edge[1])) return std::nullopt;
  const bool reversed = edge[1] < edge[0];
  if (reversed) std::swap(edge[0], edge[1]);
  return std::pair{edge, reversed};
}

inline size_t VertexRoot(std::unordered_map<size_t, size_t> &parents, size_t vertex) {
  size_t root = vertex;
  for (auto it = parents.find(root); it != parents.end(); it = parents.find(root)) root = it->second;
  while (vertex != root) {
    auto &parent = parents.at(vertex);
    vertex = std::exchange(parent, root);
  }
  return root;
}

inline void JoinVertices(std::unordered_map<size_t, size_t> &parents, size_t first, size_t second) {
  first = VertexRoot(parents, first);
  second = VertexRoot(parents, second);
  if (first != second) parents.emplace(std::max(first, second), std::min(first, second));
}

}  // namespace volume_seam

// Volume validation may reconcile render vertex splits across adjacent source
// patches. Every exact geometric edge must have two total uses, both previously
// unpaired, with opposite directions. Existing closed edges block a seam even
// when their IDs differ. The caller still validates topology and intersections.
inline size_t RepairMeasurementVolumeSeams(std::span<MeasurementSelectedSurfaceFace> faces) {
  using namespace volume_seam;
  std::unordered_map<size_t, size_t> edgeUseCounts;
  for (const auto &face : faces)
    for (const size_t edge : face.edgeIds) ++edgeUseCounts[edge];

  std::unordered_map<Edge, Uses, EdgeHash> candidates;
  for (size_t i = 0; i < faces.size(); ++i) {
    for (size_t corner = 0; corner < 3; ++corner) {
      if (edgeUseCounts.at(faces[i].edgeIds[corner]) != 1) continue;
      const auto edge = PositionEdge(faces[i], corner);
      if (!edge) continue;
      auto &uses = candidates[edge->first];
      if (uses.count < uses.pair.size()) uses.pair[uses.count] = {i, corner, edge->second};
      ++uses.count;
    }
  }
  std::erase_if(candidates, [](const auto &candidate) {
    const auto &uses = candidate.second;
    const auto &[first, second] = uses.pair;
    return uses.count != 2 || first.face == second.face || first.reversed == second.reversed;
  });
  if (candidates.empty()) return 0;

  for (const auto &face : faces) {
    for (size_t corner = 0; corner < 3; ++corner) {
      if (edgeUseCounts.at(face.edgeIds[corner]) == 1) continue;
      if (const auto edge = PositionEdge(face, corner)) {
        if (auto candidate = candidates.find(edge->first); candidate != candidates.end())
          ++candidate->second.count;
      }
    }
  }

  size_t repaired = 0;
  std::unordered_map<size_t, size_t> parents;
  for (const auto &candidate : candidates) {
    const auto &uses = candidate.second;
    if (uses.count != 2) continue;
    const auto &[first, second] = uses.pair;
    auto &a = faces[first.face];
    auto &b = faces[second.face];
    a.edgeIds[first.corner] = b.edgeIds[second.corner] = std::min(a.edgeIds[first.corner], b.edgeIds[second.corner]);
    JoinVertices(parents, a.vertexIds[first.corner], b.vertexIds[EndCorner(second.corner)]);
    JoinVertices(parents, a.vertexIds[EndCorner(first.corner)], b.vertexIds[second.corner]);
    ++repaired;
  }
  if (!parents.empty())
    for (auto &face : faces)
      for (auto &vertex : face.vertexIds) vertex = VertexRoot(parents, vertex);
  return repaired;
}

}  // namespace container::renderer::detail
