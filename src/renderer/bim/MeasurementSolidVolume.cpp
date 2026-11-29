#include "Container/renderer/bim/MeasurementSolidVolume.h"

#include "Container/renderer/bim/BimSolidBounds.h"
#include "Container/renderer/bim/MeasurementSolidIntersection.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "MeasurementDisjointSets.h"
#include "MeasurementVolumeSeams.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::renderer {
namespace {

using Status = MeasurementSolidVolumeStatus;
using detail::BimSolidBounds;
using detail::MeasurementDisjointSets;
constexpr size_t kMissing = std::numeric_limits<size_t>::max();

constexpr size_t NextCorner(size_t corner) { return (corner + 1u) % 3u; }

class VolumeSum {
public:
  void add(double value) {
    const double next = sum_ + value;
    correction_ += std::abs(sum_) >= std::abs(value)
        ? (sum_ - next) + value : (value - next) + sum_;
    sum_ = next;
  }

  [[nodiscard]] double value() const { return sum_ + correction_; }

private:
  double sum_{};
  double correction_{};
};

struct Use {
  size_t face;
  size_t corner;
};

struct Neighbor {
  size_t face{kMissing};
  bool oppositeFlip{};
};

struct Shell {
  std::vector<size_t> faces;
  std::vector<MeasurementSolidTriangle> oriented;
  std::vector<size_t> containers;
  BimSolidBounds bounds;
  Status status{Status::Valid};
  double volume{};
  size_t parent{kMissing};
  bool hasBoundary{};
};

bool Contains(const BimSolidBounds &outer, const BimSolidBounds &inner) {
  for (int axis = 0; axis < 3; ++axis) {
    if (outer.min[axis] > inner.min[axis] || outer.max[axis] < inner.max[axis])
      return false;
  }
  return true;
}

bool Overlaps(const BimSolidBounds &a, const BimSolidBounds &b) {
  for (int axis = 0; axis < 3; ++axis) {
    if (a.min[axis] > b.max[axis] || a.max[axis] < b.min[axis]) return false;
  }
  return true;
}

std::optional<double> SignedShellVolume(const Shell &shell) {
  if (!shell.bounds.HasPositiveExtent()) return std::nullopt;
  const glm::dvec3 center = shell.bounds.Center();
  const glm::dvec3 extent = glm::max(center - shell.bounds.min, shell.bounds.max - center);
  if (extent.x <= 0.0 || extent.y <= 0.0 || extent.z <= 0.0 ||
      !std::isfinite(extent.x) || !std::isfinite(extent.y) || !std::isfinite(extent.z))
    return std::nullopt;

  // Use the centered, bounded coordinates for the tetrahedra, retaining small
  // shape dimensions on each axis and avoiding products of world coordinates.
  VolumeSum signedSum;
  double magnitude = 0.0;
  for (const auto &triangle : shell.oriented) {
    const glm::dvec3 a = (triangle.points[0] - center) / extent;
    const glm::dvec3 b = (triangle.points[1] - center) / extent;
    const glm::dvec3 c = (triangle.points[2] - center) / extent;
    const double term = glm::dot(a, glm::cross(b, c));
    signedSum.add(term);
    magnitude += std::abs(term);
  }
  const double signedSixVolume = signedSum.value();
  constexpr double tolerance = 64.0 * std::numeric_limits<double>::epsilon();
  if (!std::isfinite(signedSixVolume) || std::abs(signedSixVolume) <= tolerance * magnitude)
    return std::nullopt;

  int x{}, y{}, z{}, term{};
  const double fractionX = std::frexp(extent.x, &x);
  const double fractionY = std::frexp(extent.y, &y);
  const double fractionZ = std::frexp(extent.z, &z);
  const double fractionVolume = std::frexp(signedSixVolume, &term);
  const double volume = std::ldexp(fractionVolume * fractionX * fractionY * fractionZ / 6.0,
                                   x + y + z + term);
  if (!std::isfinite(volume) || volume == 0.0) return std::nullopt;
  return volume;
}

template<class AppendEdge>
bool ValidateVertexLinks(const Shell &shell, std::span<const MeasurementSelectedSurfaceFace> faces,
                         MeasurementDisjointSets &cornerSets, AppendEdge appendEdge) {
  std::unordered_map<size_t, Use> vertices;
  std::map<std::pair<size_t, size_t>, Use> edges;
  bool valid = true;
  for (const size_t faceIndex : shell.faces) {
    const auto &face = faces[faceIndex];
    for (size_t corner = 0; corner < 3; ++corner) {
      const size_t vertex = face.vertexIds[corner];
      const Use use{faceIndex, corner};
      const auto [first, inserted] = vertices.try_emplace(vertex, use);
      const Use previous = first->second;
      if (!inserted && cornerSets.find(faceIndex * 3 + corner) !=
          cornerSets.find(previous.face * 3 + previous.corner)) {
        appendEdge(use);
        appendEdge(previous);
        valid = false;
      }
      // A canonical endpoint pair may identify only one manifold edge.
      const auto [edge, newEdge] = edges.try_emplace(
          std::minmax(vertex, face.vertexIds[NextCorner(corner)]), use);
      const Use existing = edge->second;
      if (!newEdge && faces[existing.face].edgeIds[existing.corner] != face.edgeIds[corner]) {
        appendEdge(use);
        appendEdge(existing);
        valid = false;
      }
    }
  }
  return valid;
}

template<class AppendEdge>
bool OrientShell(Shell &shell, std::span<const std::array<Neighbor, 3>> neighbors, std::span<int8_t> flips,
                 AppendEdge appendEdge) {
  std::vector<size_t> pending{shell.faces.front()};
  flips[pending.front()] = 0;
  for (size_t i = 0; i < pending.size(); ++i) {
    const size_t face = pending[i];
    for (size_t corner = 0; corner < 3; ++corner) {
      const auto neighbor = neighbors[face][corner];
      if (neighbor.face == kMissing) {
        appendEdge({face, corner});
        return false;
      }
      const int8_t flip = static_cast<int8_t>(bool(flips[face]) != neighbor.oppositeFlip);
      if (flips[neighbor.face] < 0) {
        flips[neighbor.face] = flip;
        pending.push_back(neighbor.face);
      } else if (flips[neighbor.face] != flip) {
        appendEdge({face, corner});
        return false;
      }
    }
  }
  for (size_t index = 0; index < shell.faces.size(); ++index) {
    auto &triangle = shell.oriented[index];
    if (flips[shell.faces[index]]) {
      std::swap(triangle.points[1], triangle.points[2]);
      std::swap(triangle.vertexIds[1], triangle.vertexIds[2]);
    }
  }
  return true;
}

} // namespace

std::string_view MeasurementSolidVolumeStatusText(MeasurementSolidVolumeStatus status) {
  switch (status) {
  case Status::Valid: return "Enclosed material volume";
  case Status::UnavailableFace: return "A selected source face is unavailable or degenerate";
  case Status::Open: return "Open surface has boundary edges";
  case Status::NonManifold: return "Non-manifold surface has invalid edge or vertex connections";
  case Status::NonOrientable: return "Face winding cannot be oriented consistently";
  case Status::Degenerate: return "Shell has zero or unrepresentable enclosed volume";
  case Status::SelfIntersection: return "Shell intersects itself";
  case Status::ShellContact: return "Shells touch or intersect within the same occurrence";
  case Status::IndeterminateContainment: return "Shell containment or material volume is ambiguous";
  }
  return {};
}

static MeasurementSolidVolumeReport AnalyzeSelectedSolidVolume(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds,
    std::vector<MeasurementValidatedMaterialSolid> *validated) {
  MeasurementSolidVolumeReport report;
  auto faces = topology.selectedTopologyFaces(faceIds);
  report.matchedSeams = detail::RepairMeasurementVolumeSeams(faces);
  std::vector<uint32_t> unavailable;
  for (const uint32_t id : faceIds) {
    if (!std::ranges::binary_search(faces, id, {}, &MeasurementSelectedSurfaceFace::id))
      unavailable.push_back(id);
  }
  std::ranges::sort(unavailable);
  unavailable.erase(std::unique(unavailable.begin(), unavailable.end()), unavailable.end());
  for (const uint32_t id : unavailable)
    report.entries.push_back({id, std::nullopt, 0, Status::UnavailableFace});

  std::unordered_set<size_t> reportedEdges;
  const auto appendEdge = [&](Use use) {
    const auto &face = faces[use.face];
    if (reportedEdges.insert(face.edgeIds[use.corner]).second)
      report.offendingEdges.push_back({face.worldPositions[use.corner],
                                       face.worldPositions[NextCorner(use.corner)]});
  };
  const auto appendFace = [&](size_t face) {
    for (size_t corner = 0; corner < 3; ++corner) appendEdge({face, corner});
  };

  std::vector<Use> uses;
  uses.reserve(faces.size() * 3u);
  for (size_t face = 0; face < faces.size(); ++face) {
    for (size_t corner = 0; corner < 3; ++corner) uses.push_back({face, corner});
  }
  const auto edgeOf = [&](Use use) { return faces[use.face].edgeIds[use.corner]; };
  std::ranges::stable_sort(uses, {}, edgeOf);
  MeasurementDisjointSets faceSets(faces.size()), cornerSets(uses.size());
  std::vector<std::span<const Use>> incidence;
  std::vector<std::array<Neighbor, 3>> neighbors(faces.size());
  for (size_t start = 0; start < uses.size();) {
    size_t end = start + 1;
    while (end < uses.size() && edgeOf(uses[start]) == edgeOf(uses[end])) {
      faceSets.join(uses[start].face, uses[end].face);
      ++end;
    }
    const auto incident = std::span<const Use>(uses).subspan(start, end - start);
    if (incident.size() == 2u) {
      const auto [a, b] = std::array{incident[0], incident[1]};
      const size_t aEnd = NextCorner(a.corner), bEnd = NextCorner(b.corner);
      const bool sameDirection = faces[a.face].vertexIds[a.corner] == faces[b.face].vertexIds[b.corner];
      neighbors[a.face][a.corner] = {b.face, sameDirection};
      neighbors[b.face][b.corner] = {a.face, sameDirection};
      cornerSets.join(a.face * 3 + a.corner, b.face * 3 + (sameDirection ? b.corner : bEnd));
      cornerSets.join(a.face * 3 + aEnd, b.face * 3 + (sameDirection ? bEnd : b.corner));
    } else {
      incidence.push_back(incident);
    }
    start = end;
  }

  std::vector<Shell> shells;
  std::vector<size_t> shellForFace(faces.size(), kMissing);
  for (size_t face = 0; face < faces.size(); ++face) {
    auto &shell = shellForFace[faceSets.find(face)];
    if (shell == kMissing) {
      shell = shells.size();
      shells.emplace_back();
    }
    shells[shell].faces.push_back(face);
    for (const glm::dvec3 point : faces[face].worldPositions) shells[shell].bounds.Include(point);
  }
  for (const auto incident : incidence) {
    auto &shell = shells[shellForFace[faceSets.find(incident.front().face)]];
    if (incident.size() == 1u) shell.hasBoundary = true;
    if (incident.size() > 2u || shell.status != Status::NonManifold)
      shell.status = incident.size() > 2u ? Status::NonManifold : Status::Open;
    appendEdge(incident.front());
  }

  std::vector<int8_t> flips(faces.size(), -1);
  for (size_t index = 0; index < shells.size(); ++index) {
    auto &shell = shells[index];
    if (shell.hasBoundary) continue;
    shell.oriented.reserve(shell.faces.size());
    for (const size_t face : shell.faces)
      shell.oriented.emplace_back(faces[face].worldPositions, faces[face].vertexIds, index, faces[face].id);
    if (shell.status != Status::Valid) continue;
    if (!ValidateVertexLinks(shell, faces, cornerSets, appendEdge)) {
      shell.status = Status::NonManifold;
    } else if (!OrientShell(shell, neighbors, flips, appendEdge)) {
      shell.status = Status::NonOrientable;
    } else if (const auto contact = FindMeasurementSolidContact(shell.oriented)) {
      shell.status = Status::SelfIntersection;
      appendFace(shell.faces[contact->first]);
      appendFace(shell.faces[contact->second]);
    } else if (const auto volume = SignedShellVolume(shell)) {
      shell.volume = std::abs(*volume);
      if (*volume < 0.0) {
        for (auto &triangle : shell.oriented) {
          std::swap(triangle.points[1], triangle.points[2]);
          std::swap(triangle.vertexIds[1], triangle.vertexIds[2]);
        }
      }
    } else {
      shell.status = Status::Degenerate;
    }
  }

  // Sweep on X so spatially separated shells never enter the contact or
  // containment checks. Open components cannot represent cavity shells.
  std::vector<size_t> boundsOrder;
  for (size_t index = 0; index < shells.size(); ++index) {
    if (!shells[index].hasBoundary) boundsOrder.push_back(index);
  }
  std::ranges::stable_sort(boundsOrder, {}, [&](size_t index) { return shells[index].bounds.min.x; });
  std::vector<std::vector<size_t>> potentialNesting(shells.size());
  for (size_t first = 0; first < boundsOrder.size(); ++first) {
    const size_t i = boundsOrder[first];
    auto &a = shells[i];
    for (size_t second = first + 1; second < boundsOrder.size(); ++second) {
      const size_t j = boundsOrder[second];
      auto &b = shells[j];
      if (b.bounds.min.x > a.bounds.max.x) break;
      if (!Overlaps(a.bounds, b.bounds)) continue;
      const bool aContains = Contains(a.bounds, b.bounds);
      const bool bContains = Contains(b.bounds, a.bounds);
      // Even an invalid closed candidate can intersect another solid. Its
      // source triangles still witness the contact independently of winding.
      if (const auto contact = FindMeasurementSolidContact(a.oriented, b.oriented)) {
        if (a.status == Status::Valid) a.status = Status::ShellContact;
        if (b.status == Status::Valid) b.status = Status::ShellContact;
        appendFace(a.faces[contact->first]);
        appendFace(b.faces[contact->second]);
        continue;
      }
      const auto classify = [](Shell &outer, Shell &inner, size_t outerIndex) {
        // An invalid outer cannot certify the point classification. A valid
        // outer can still decide whether a disjoint invalid inner lies inside
        // it, even though that inner may never supply a cavity volume.
        if (outer.volume <= 0.0) return true;
        const auto contained = IsPointInsideMeasurementShell(inner.oriented.front().points.front(),
                                                              outer.oriented);
        if (!contained) {
          if (outer.status == Status::Valid) outer.status = Status::IndeterminateContainment;
          if (inner.status == Status::Valid) inner.status = Status::IndeterminateContainment;
        } else if (*contained && inner.volume > 0.0) {
          inner.containers.push_back(outerIndex);
        }
        return !contained || *contained;
      };
      const bool aMayContain = aContains && classify(a, b, i);
      const bool bMayContain = bContains && classify(b, a, j);
      if (aMayContain || bMayContain) {
        potentialNesting[i].push_back(j);
        potentialNesting[j].push_back(i);
      }
    }
  }

  for (auto &shell : shells) {
    if (shell.status != Status::Valid || shell.containers.empty()) continue;
    const auto parent = *std::ranges::min_element(shell.containers, {}, [&](size_t candidate) {
      return shells[candidate].volume;
    });
    const auto &container = shells[parent];
    if (container.volume <= shell.volume ||
        container.containers.size() + 1 != shell.containers.size() ||
        std::ranges::any_of(container.containers, [&](size_t ancestor) {
          return std::ranges::find(shell.containers, ancestor) == shell.containers.end();
        })) {
      shell.status = Status::IndeterminateContainment;
    } else {
      shell.parent = parent;
    }
  }

  // A failed closed candidate could have been a cavity within nearby
  // nesting candidates. Propagate that ambiguity without losing disjoint rows.
  std::vector<size_t> invalidNesting;
  for (const size_t index : boundsOrder) {
    if (shells[index].status != Status::Valid) invalidNesting.push_back(index);
  }
  for (size_t i = 0; i < invalidNesting.size(); ++i) {
    for (const size_t candidate : potentialNesting[invalidNesting[i]]) {
      if (shells[candidate].status != Status::Valid) continue;
      shells[candidate].status = Status::IndeterminateContainment;
      invalidNesting.push_back(candidate);
    }
  }

  std::vector<VolumeSum> material(shells.size());
  std::vector<size_t> cavities(shells.size());
  std::vector<size_t> solidIndices;
  if (validated) solidIndices.resize(shells.size(), kMissing);
  for (size_t index = 0; index < shells.size(); ++index) {
    const auto &shell = shells[index];
    if (shell.status != Status::Valid) continue;
    if (shell.containers.size() % 2u == 0u) {
      material[index].add(shell.volume);
    } else if (shell.parent != kMissing) {
      material[shell.parent].add(-shell.volume);
      ++cavities[shell.parent];
    }
  }
  for (size_t index = 0; index < shells.size(); ++index) {
    auto &shell = shells[index];
    const uint32_t seed = faces[shell.faces.front()].id;
    if (shell.status != Status::Valid) {
      report.entries.push_back({seed, std::nullopt, 0, shell.status});
    } else if (shell.containers.size() % 2u == 0u) {
      const double volume = material[index].value();
      if (std::isfinite(volume) && volume > 0.0) {
        report.entries.push_back({seed, volume, cavities[index], Status::Valid});
        if (validated) {
          solidIndices[index] = validated->size();
          validated->push_back({.seedFace = seed, .exterior = std::move(shell.oriented)});
          validated->back().cavities.reserve(cavities[index]);
        }
      } else {
        report.entries.push_back({seed, std::nullopt, cavities[index], Status::IndeterminateContainment});
      }
    }
  }
  if (validated) {
    for (auto &shell : shells) {
      if (shell.status != Status::Valid || shell.containers.size() % 2u == 0u ||
          shell.parent == kMissing || solidIndices[shell.parent] == kMissing)
        continue;
      (*validated)[solidIndices[shell.parent]].cavities.push_back(std::move(shell.oriented));
    }
  }
  std::ranges::sort(report.entries, {}, &MeasurementSolidVolumeEntry::seedFace);
  return report;
}

MeasurementSolidVolumeReport MeasureSelectedSolidVolume(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds) {
  return AnalyzeSelectedSolidVolume(topology, faceIds, nullptr);
}

MeasurementValidatedSolidSelection ValidateSelectedSolidVolume(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds) {
  MeasurementValidatedSolidSelection selection;
  selection.report = AnalyzeSelectedSolidVolume(topology, faceIds, &selection.solids);
  return selection;
}

} // namespace container::renderer
