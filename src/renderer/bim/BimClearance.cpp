#include "Container/renderer/bim/BimClearance.h"
#include "Container/renderer/bim/BimClearanceTriangle.h"
#include "BimClashSolid.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

using Bounds = detail::BimSolidBounds;
using Triangle = std::array<glm::dvec3, 3>;
constexpr uint8_t kBothGroups = kBimHardClashGroupA | kBimHardClashGroupB;
constexpr size_t kNoNode = std::numeric_limits<size_t>::max();
constexpr size_t kLeafSize = 4;

bool IsFinite(const glm::dvec3& point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

void Include(Bounds& bounds, const Bounds& other) {
  bounds.Include(other.min);
  bounds.Include(other.max);
}

Bounds BoundsOverlap(const Bounds& first, const Bounds& second) {
  return {glm::max(first.min, second.min), glm::min(first.max, second.max)};
}

double BoundsGapSquared(const Bounds& first, const Bounds& second) {
  const auto gap = glm::max(glm::dvec3(0.0), glm::max(first.min - second.max, second.min - first.max));
  return glm::dot(gap, gap);
}

int LongestAxis(const Bounds& bounds) {
  const auto size = bounds.max - bounds.min;
  const int axis = size.x >= size.y ? 0 : 1;
  return size[axis] >= size.z ? axis : 2;
}

struct BvhEntry {
  Bounds bounds;
  size_t index;
  uint8_t groups{};
};

struct BvhNode {
  Bounds bounds;
  size_t begin{}, end{};
  size_t left{kNoNode}, right{kNoNode};
  size_t maxIndex{};
  uint8_t groups{};

  [[nodiscard]] bool isLeaf() const { return left == kNoNode; }
};

// Entry bounds are only needed during construction. Keep compact leaf indices
// and the hierarchy, and build triangle trees only for admitted element pairs.
struct BoundsBvh {
  std::vector<BvhNode> nodes;
  std::vector<size_t> indices;

  void Build(std::vector<BvhEntry> entries, std::stop_token stop) {
    if (entries.empty()) return;
    BuildNode(entries, 0, entries.size(), stop);
    if (stop.stop_requested()) return;
    indices.reserve(entries.size());
    for (const auto& entry : entries) indices.push_back(entry.index);
  }

private:
  size_t BuildNode(std::vector<BvhEntry>& entries, size_t begin, size_t end, std::stop_token stop) {
    const size_t index = nodes.size();
    BvhNode node{.begin = begin, .end = end};
    Bounds centers;
    for (size_t i = begin; i < end; ++i) {
      if ((i & 255u) == 0 && stop.stop_requested()) return kNoNode;
      const auto& entry = entries[i];
      Include(node.bounds, entry.bounds);
      centers.Include(entry.bounds.Center());
      node.groups |= entry.groups;
      node.maxIndex = std::max(node.maxIndex, entry.index);
    }
    nodes.push_back(node);
    if (end - begin <= kLeafSize || stop.stop_requested()) return index;

    const int axis = LongestAxis(centers);
    const auto middle = std::midpoint(begin, end);
    std::nth_element(entries.begin() + begin, entries.begin() + middle, entries.begin() + end,
        [axis](const BvhEntry& first, const BvhEntry& second) {
          return std::pair{std::midpoint(first.bounds.min[axis], first.bounds.max[axis]), first.index} <
                 std::pair{std::midpoint(second.bounds.min[axis], second.bounds.max[axis]), second.index};
        });
    const size_t left = BuildNode(entries, begin, middle, stop);
    if (stop.stop_requested()) return index;
    const size_t right = BuildNode(entries, middle, end, stop);
    nodes[index].left = left;
    nodes[index].right = right;
    return index;
  }
};

struct Surface {
  const BimHardClashElement* source;
  Bounds bounds;
  std::optional<BoundsBvh> tree{};
  std::optional<detail::BimClashSolid> solid{};
  bool triedSolid{};
};

Triangle GetTriangle(const BimHardClashElement& element, size_t index) {
  const auto& face = element.triangles[index];
  return {element.vertices[face[0]], element.vertices[face[1]], element.vertices[face[2]]};
}

Bounds TriangleBounds(const Triangle& triangle) {
  Bounds bounds;
  for (const auto& vertex : triangle) bounds.Include(vertex);
  return bounds;
}

std::string CheckSurface(Surface& surface, std::stop_token stop) {
  const auto& element = *surface.source;
  if (element.triangles.empty()) return "No source triangles for clearance";
  for (size_t i = 0; i < element.triangles.size(); ++i) {
    if ((i & 255u) == 0 && stop.stop_requested()) return {};
    const auto& indices = element.triangles[i];
    if (std::ranges::any_of(indices, [&](uint32_t index) { return index >= element.vertices.size(); }))
      return "Triangle references a missing vertex";
    const auto triangle = GetTriangle(element, i);
    if (!std::ranges::all_of(triangle, IsFinite)) return "Triangle contains a non-finite vertex";
    const auto normal = glm::cross(triangle[1] - triangle[0], triangle[2] - triangle[0]);
    if (!IsFinite(normal) || normal == glm::dvec3(0.0)) return "Geometry contains a degenerate triangle";
    Include(surface.bounds, TriangleBounds(triangle));
  }
  return {};
}

const BoundsBvh& TriangleTree(Surface& surface, std::stop_token stop) {
  if (!surface.tree) {
    auto& tree = surface.tree.emplace();
    const auto& source = *surface.source;
    std::vector<BvhEntry> entries;
    entries.reserve(source.triangles.size());
    for (size_t i = 0; i < source.triangles.size(); ++i) {
      if ((i & 255u) == 0 && stop.stop_requested()) return tree;
      entries.push_back({TriangleBounds(GetTriangle(source, i)), i});
    }
    tree.Build(std::move(entries), stop);
  }
  return *surface.tree;
}

const detail::BimClashSolid* ClosedSolid(Surface& surface, detail::BimClashBooleanOperations& booleans,
                                      std::stop_token stop) {
  if (!std::exchange(surface.triedSolid, true)) {
    detail::BimClashSolid solid{};
    if (detail::BuildBimClashSolid(*surface.source, stop, booleans, solid).empty() && !stop.stop_requested())
      surface.solid.emplace(std::move(solid));
  }
  return surface.solid ? &*surface.solid : nullptr;
}

bool CountTest(size_t& counter, size_t limit, BimHardClashResult& result) {
  if (counter >= limit) {
    result.pairLimitReached = true;
    return false;
  }
  ++counter;
  return true;
}

struct NodePair {
  size_t first{}, second{};
  double lowerBound{};
};

struct SurfaceSearch {
  std::optional<BimClearanceTriangleWitness> witness;
  bool failed{};
};

SurfaceSearch ClosestSurfaces(Surface& first, Surface& second, double maximumSquaredDistance,
                              BimHardClashResult& result, const BimHardClashLimits& limits,
                              std::stop_token stop) {
  const auto& a = TriangleTree(first, stop);
  if (stop.stop_requested()) return {};
  const auto& b = TriangleTree(second, stop);
  if (stop.stop_requested()) return {};
  SurfaceSearch search;
  double best = maximumSquaredDistance;
  std::vector<NodePair> pending;
  const auto testBounds = [&](size_t left, size_t right) -> std::optional<NodePair> {
    if (!CountTest(result.clearanceBvhTests, limits.maxClearanceBvhTests, result)) return std::nullopt;
    const auto distance = BoundsGapSquared(a.nodes[left].bounds, b.nodes[right].bounds);
    return distance <= best ? std::optional{NodePair{left, right, distance}} : std::nullopt;
  };
  if (auto entry = testBounds(0, 0)) pending.push_back(*entry);

  while (!pending.empty() && !result.pairLimitReached && !stop.stop_requested()) {
    const NodePair pair = pending.back();
    pending.pop_back();
    if (pair.lowerBound > best) continue;
    const auto& left = a.nodes[pair.first];
    const auto& right = b.nodes[pair.second];
    if (left.isLeaf() && right.isLeaf()) {
      for (size_t i = left.begin; i < left.end; ++i) {
        const Triangle triangle = GetTriangle(*first.source, a.indices[i]);
        for (size_t j = right.begin; j < right.end; ++j) {
          if (stop.stop_requested() ||
              !CountTest(result.triangleTests, limits.maxClearanceTriangleTests, result)) return {};
          const auto match = ClosestBimClearanceTrianglePair(triangle, GetTriangle(*second.source, b.indices[j]));
          if (!std::isfinite(match.squaredDistance) || match.squaredDistance < 0.0 ||
              !IsFinite(match.first) || !IsFinite(match.second)) return {.failed = true};
          if (match.squaredDistance < best || (!search.witness && match.squaredDistance == best)) {
            search.witness = match;
            best = match.squaredDistance;
            if (best == 0.0) return search;
          }
        }
      }
      continue;
    }

    const bool splitLeft = !left.isLeaf() &&
        (right.isLeaf() || left.end - left.begin >= right.end - right.begin);
    auto lower = splitLeft ? testBounds(left.left, pair.second) : testBounds(pair.first, right.left);
    auto higher = splitLeft ? testBounds(left.right, pair.second) : testBounds(pair.first, right.right);
    if (lower && higher && lower->lowerBound > higher->lowerBound) std::swap(lower, higher);
    if (higher) pending.push_back(*higher);
    if (lower) pending.push_back(*lower);
  }
  return search;
}

void CheckPair(Surface& first, Surface& second, double cutoff, double tolerance,
               detail::BimClashBooleanOperations& booleans, BimHardClashResult& result,
               const BimHardClashLimits& limits, std::stop_token stop) {
  const std::array ids{first.source->objectIndex, second.source->objectIndex};
  const auto overlap = BoundsOverlap(first.bounds, second.bounds);
  detail::BimClashIntersection intersection;
  if (overlap.HasPositiveExtent() && first.source->triangles.size() >= 4 && second.source->triangles.size() >= 4) {
    if (const auto* left = ClosedSolid(first, booleans, stop)) {
      if (const auto* right = ClosedSolid(second, booleans, stop)) {
        if (stop.stop_requested() || !CountTest(result.booleanPairs, limits.maxBooleanPairs, result)) return;
        const auto solid = detail::IntersectBimClashSolids(*left, *right, overlap.Center(), booleans);
        if (stop.stop_requested()) return;
        if (!solid) {
          result.failedPairs.push_back(ids);
          return;
        }
        intersection = *solid;
      }
    }
  }

  const bool penetrates = intersection.volume > 0.0;
  const auto search = ClosestSurfaces(first, second,
      penetrates ? std::numeric_limits<double>::infinity() : cutoff * cutoff, result, limits, stop);
  if (result.pairLimitReached || stop.stop_requested()) return;
  if (search.failed || (penetrates && !search.witness)) {
    result.failedPairs.push_back(ids);
    return;
  }
  ++result.checkedPairs;
  if (!search.witness) return;
  const auto& nearest = *search.witness;
  const double surfaceDistance = std::sqrt(nearest.squaredDistance);
  if (!penetrates && !(surfaceDistance < cutoff)) return;

  const auto relation = penetrates ? BimClearanceRelation::Penetration
      : surfaceDistance <= tolerance ? BimClearanceRelation::Contact : BimClearanceRelation::Gap;
  const glm::dvec3 midpoint{std::midpoint(nearest.first.x, nearest.second.x),
                           std::midpoint(nearest.first.y, nearest.second.y),
                           std::midpoint(nearest.first.z, nearest.second.z)};
  Bounds combined = first.bounds;
  Include(combined, second.bounds);
  result.hits.push_back({ids[0], ids[1], intersection.volume, penetrates ? intersection.position : midpoint,
      combined.min, combined.max, BimClearanceWitness{nearest.first, nearest.second,
          relation == BimClearanceRelation::Gap ? surfaceDistance : 0.0, relation}});
}

} // namespace

BimHardClashResult FindBimClearanceViolations(std::span<const BimHardClashElement> elements,
    double thresholdWorld, double toleranceWorld, std::stop_token stop, const BimHardClashLimits& limits) {
  if (stop.stop_requested()) return {.cancelled = true};
  if (!std::isfinite(thresholdWorld) || thresholdWorld < 0.0 || !std::isfinite(toleranceWorld) || toleranceWorld < 0.0)
    throw std::invalid_argument("Clearance threshold and tolerance must be finite and nonnegative");
  if (elements.size() > limits.maxElements) throw std::length_error("Clearance element limit exceeded");
  const double cutoff = std::max(0.0, thresholdWorld - toleranceWorld);
  const double cutoffSquared = cutoff * cutoff;
  BimHardClashResult result;

  std::vector<const BimHardClashElement*> selected;
  selected.reserve(elements.size());
  for (const auto& element : elements)
    if (element.groups & kBothGroups) selected.push_back(&element);
  std::ranges::sort(selected, {}, &BimHardClashElement::objectIndex);
  if (std::ranges::adjacent_find(selected, {}, &BimHardClashElement::objectIndex) != selected.end())
    throw std::invalid_argument("Clearance snapshot contains duplicate object IDs");

  std::vector<Surface> surfaces;
  surfaces.reserve(selected.size());
  std::vector<BvhEntry> entries;
  entries.reserve(selected.size());
  size_t triangles = 0;
  for (const auto* element : selected) {
    if (stop.stop_requested()) return {.cancelled = true};
    if (!element->unavailableReason.empty()) {
      result.skipped.push_back({element->objectIndex, element->unavailableReason});
      continue;
    }
    if (element->vertices.size() > limits.maxVerticesPerElement || element->triangles.size() > limits.maxTrianglesPerElement ||
        element->triangles.size() > limits.maxTriangles - triangles) {
      result.skipped.push_back({element->objectIndex, "Geometry exceeds clearance size limits"});
      continue;
    }
    triangles += element->triangles.size();
    Surface surface{.source = element};
    auto reason = CheckSurface(surface, stop);
    if (stop.stop_requested()) return {.cancelled = true};
    if (!reason.empty()) {
      result.skipped.push_back({element->objectIndex, std::move(reason)});
      continue;
    }
    entries.push_back({surface.bounds, surfaces.size(), static_cast<uint8_t>(element->groups & kBothGroups)});
    surfaces.push_back(std::move(surface));
  }

  if (surfaces.size() < 2) return result;
  BoundsBvh elementsBvh;
  elementsBvh.Build(std::move(entries), stop);
  detail::BimClashBooleanOperations booleans(stop);
  std::vector<size_t> pending;
  for (size_t index = 0; index < surfaces.size() && !result.pairLimitReached; ++index) {
    if (stop.stop_requested()) return {.cancelled = true};
    auto& first = surfaces[index];
    const uint8_t groups = first.source->groups & kBothGroups;
    const uint8_t compatible = groups == kBothGroups ? kBothGroups : kBothGroups ^ groups;
    pending.clear();
    pending.push_back(0);
    while (!pending.empty() && !result.pairLimitReached && !stop.stop_requested()) {
      const auto& node = elementsBvh.nodes[pending.back()];
      pending.pop_back();
      if (!(node.groups & compatible) || node.maxIndex <= index) continue;
      if (!CountTest(result.clearanceBvhTests, limits.maxClearanceBvhTests, result)) break;
      if (BoundsGapSquared(first.bounds, node.bounds) > cutoffSquared) continue;
      if (!node.isLeaf()) {
        pending.push_back(node.right);
        pending.push_back(node.left);
        continue;
      }
      for (size_t leaf = node.begin; leaf < node.end; ++leaf) {
        const size_t other = elementsBvh.indices[leaf];
        if (other <= index) continue;
        auto& second = surfaces[other];
        if (!(second.source->groups & compatible)) continue;
        if (stop.stop_requested() || !CountTest(result.candidateTests, limits.maxCandidateTests, result)) break;
        if (BoundsGapSquared(first.bounds, second.bounds) > cutoffSquared) continue;
        ++result.candidatePairs;
        CheckPair(first, second, cutoff, toleranceWorld, booleans, result, limits, stop);
        if (result.pairLimitReached) break;
      }
    }
  }
  if (stop.stop_requested()) return {.cancelled = true};
  std::ranges::sort(result.hits, [](const BimHardClashHit& left, const BimHardClashHit& right) {
    return std::tie(left.firstObjectIndex, left.secondObjectIndex) <
           std::tie(right.firstObjectIndex, right.secondObjectIndex);
  });
  std::ranges::sort(result.failedPairs);
  return result;
}

} // namespace container::renderer
