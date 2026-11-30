#include "Container/renderer/bim/BimModelCompare.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <glm/geometric.hpp>
#include <glm/matrix.hpp>

namespace container::renderer {
namespace {

using ChangeKind = BimModelCompareChangeKind;
using Triangle = std::array<glm::dvec3, 3>;
constexpr size_t kNoIndex = std::numeric_limits<size_t>::max();

void checkCancelled(std::stop_token stop) {
  if (stop.stop_requested()) {
    throw std::runtime_error("BIM model comparison cancelled");
  }
}

template <typename Vector>
[[nodiscard]] bool finiteVec3(const Vector& value) {
  return std::isfinite(value.x) && std::isfinite(value.y) &&
         std::isfinite(value.z);
}

[[nodiscard]] bool validBounds(const BimModelCompareBounds& bounds) {
  return bounds.valid && finiteVec3(bounds.min) && finiteVec3(bounds.max) &&
         bounds.max.x >= bounds.min.x && bounds.max.y >= bounds.min.y &&
         bounds.max.z >= bounds.min.z;
}

[[nodiscard]] bool boundsChanged(const BimModelCompareBounds& before,
                                 const BimModelCompareBounds& after,
                                 double tolerance) {
  const bool beforeValid = validBounds(before);
  const bool afterValid = validBounds(after);
  if (beforeValid != afterValid) {
    return true;
  }
  if (!beforeValid) {
    return false;
  }
  const double clampedTolerance = std::max(0.0, tolerance);
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    if (std::abs(before.min[axis] - after.min[axis]) > clampedTolerance ||
        std::abs(before.max[axis] - after.max[axis]) > clampedTolerance) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] const std::string& identityKey(
    const BimModelCompareElement& element) {
  return !element.guid.empty() ? element.guid : element.sourceId;
}

[[nodiscard]] std::string typeValue(const BimModelCompareElement& element) {
  if (!element.ifcClass.empty() && !element.type.empty()) {
    return element.ifcClass + " / " + element.type;
  }
  return element.type.empty() ? element.ifcClass : element.type;
}

using IdentityGroups = std::map<std::string, std::array<std::vector<size_t>, 2>>;

[[nodiscard]] std::string occurrenceCount(size_t count) {
  return std::to_string(count) + (count == 1u ? " occurrence" : " occurrences");
}

struct MatchPlan {
  std::vector<std::pair<std::string, std::array<size_t, 2>>> pairs;
  std::vector<BimModelCompareChange> ambiguous;
  std::array<std::vector<bool>, 2> handled;
};

void matchIdentityGroups(
    MatchPlan& plan,
    const std::array<std::span<const BimModelCompareElement>, 2>& revisions,
    bool useGuid, std::stop_token stop) {
  IdentityGroups groups;
  for (size_t side = 0; side < revisions.size(); ++side) {
    for (size_t index = 0; index < revisions[side].size(); ++index) {
      checkCancelled(stop);
      const auto& element = revisions[side][index];
      const auto& key = useGuid ? element.guid : element.sourceId;
      if (!key.empty()) {
        groups[key][side].push_back(index);
      }
    }
  }

  for (const auto& [identity, indices] : groups) {
    checkCancelled(stop);
    std::array<size_t, 2> unmatched{kNoIndex, kNoIndex};
    for (size_t side = 0; side < revisions.size(); ++side) {
      const auto found = std::ranges::find_if(indices[side], [&](size_t index) {
        return !plan.handled[side][index];
      });
      if (found != indices[side].end()) {
        unmatched[side] = *found;
      }
    }
    if (unmatched[0] == kNoIndex && unmatched[1] == kNoIndex) {
      continue;
    }

    if (indices[0].size() > 1u || indices[1].size() > 1u) {
      plan.ambiguous.push_back({
          .kind = ChangeKind::AmbiguousIdentity,
          .identity = identity,
          .beforeValue = occurrenceCount(indices[0].size()),
          .afterValue = occurrenceCount(indices[1].size()),
      });
      for (size_t side = 0; side < revisions.size(); ++side) {
        for (size_t index : indices[side]) {
          plan.handled[side][index] = true;
        }
      }
    } else if (unmatched[0] != kNoIndex && unmatched[1] != kNoIndex) {
      plan.pairs.emplace_back(identity, unmatched);
      for (size_t side = 0; side < revisions.size(); ++side) {
        plan.handled[side][unmatched[side]] = true;
      }
    }
  }
}

[[nodiscard]] bool validPlacement(const std::optional<glm::dmat4>& placement) {
  if (!placement) {
    return false;
  }
  for (glm::length_t column = 0; column < 4; ++column) {
    if (!finiteVec3(glm::dvec3((*placement)[column])) ||
        (*placement)[column].w != (column == 3 ? 1.0 : 0.0)) {
      return false;
    }
  }

  // Admit small rounding error in float-authored rigid transforms.
  constexpr double kOrthonormalTolerance = 1e-6;
  const glm::dmat3 rotation(*placement);
  const glm::dmat3 basis = glm::transpose(rotation) * rotation;
  for (glm::length_t column = 0; column < 3; ++column) {
    for (glm::length_t row = 0; row < 3; ++row) {
      const double error = std::abs(basis[column][row] -
                                    (column == row ? 1.0 : 0.0));
      if (!(error <= kOrthonormalTolerance)) {
        return false;
      }
    }
  }
  return glm::determinant(rotation) > 0.0;
}

[[nodiscard]] double distance(glm::dvec3 first, glm::dvec3 second) {
  const glm::dvec3 delta = first - second;
  return std::hypot(delta.x, delta.y, delta.z);
}

[[nodiscard]] double relativeAngle(const glm::dmat4& before,
                                   const glm::dmat4& after) {
  const glm::dmat3 relative = glm::transpose(glm::dmat3(before)) *
                             glm::dmat3(after);
  const glm::dvec3 skew{
      relative[1][2] - relative[2][1],
      relative[2][0] - relative[0][2],
      relative[0][1] - relative[1][0],
  };
  const double trace = relative[0][0] + relative[1][1] + relative[2][2];
  return std::atan2(glm::length(skew), trace - 1.0);
}

[[nodiscard]] bool validShape(const BimModelCompareElement& element,
                              std::stop_token stop) {
  return element.shapeAvailable && !element.triangles.empty() &&
         std::ranges::all_of(element.triangles, [&](const Triangle& triangle) {
           checkCancelled(stop);
           return std::ranges::all_of(triangle, finiteVec3<glm::dvec3>);
         });
}

[[nodiscard]] bool pointLess(const glm::dvec3& first, const glm::dvec3& second) {
  return std::tie(first.x, first.y, first.z) <
         std::tie(second.x, second.y, second.z);
}

[[nodiscard]] std::vector<Triangle> orderedTriangles(
    std::span<const Triangle> triangles, std::stop_token stop) {
  std::vector<Triangle> ordered(triangles.begin(), triangles.end());
  for (Triangle& triangle : ordered) {
    checkCancelled(stop);
    std::ranges::sort(triangle, pointLess);
  }
  std::ranges::sort(ordered, [&](const Triangle& first, const Triangle& second) {
    checkCancelled(stop);
    return std::lexicographical_compare(first.begin(), first.end(),
                                        second.begin(), second.end(), pointLess);
  });
  return ordered;
}

[[nodiscard]] bool trianglesNear(const Triangle& first, const Triangle& second,
                                 double tolerance) {
  constexpr std::array<std::array<size_t, 3>, 6> kPermutations{{
      {0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
  }};
  return std::ranges::any_of(kPermutations, [&](const auto& permutation) {
    return distance(first[0], second[permutation[0]]) <= tolerance &&
           distance(first[1], second[permutation[1]]) <= tolerance &&
           distance(first[2], second[permutation[2]]) <= tolerance;
  });
}

[[nodiscard]] std::vector<glm::dvec3> boundsCenters(
    std::span<const Triangle> triangles, std::stop_token stop) {
  std::vector<glm::dvec3> result;
  result.reserve(triangles.size());
  for (const Triangle& triangle : triangles) {
    checkCancelled(stop);
    glm::dvec3 center;
    for (glm::length_t axis = 0; axis < 3; ++axis) {
      const auto [lower, upper] =
          std::minmax({triangle[0][axis], triangle[1][axis], triangle[2][axis]});
      center[axis] = std::midpoint(lower, upper);
    }
    result.push_back(center);
  }
  return result;
}

enum class ShapeMatch { Equivalent, Different, LimitReached };

[[nodiscard]] ShapeMatch matchWithTolerance(std::span<const Triangle> before,
                                            std::span<const Triangle> after,
                                            double tolerance,
                                            std::stop_token stop) {
  const auto beforeCenters = boundsCenters(before, stop);
  const auto afterCenters = boundsCenters(after, stop);
  auto minCenter = afterCenters.front();
  auto maxCenter = afterCenters.front();
  double centerMagnitude = 0.0;
  for (const auto& centers : {std::span{beforeCenters}, std::span{afterCenters}}) {
    for (const auto& center : centers) {
      checkCancelled(stop);
      for (glm::length_t axis = 0; axis < 3; ++axis) {
        minCenter[axis] = std::min(minCenter[axis], center[axis]);
        maxCenter[axis] = std::max(maxCenter[axis], center[axis]);
        centerMagnitude = std::max(centerMagnitude, std::abs(center[axis]));
      }
    }
  }
  const glm::dvec3 extent = maxCenter - minCenter;
  glm::length_t axis = extent.y > extent.x ? 1 : 0;
  if (extent.z > extent[axis]) {
    axis = 2;
  }

  // This broad-phase margin only widens the candidate band. Vertex distances
  // decide eligibility using the configured tolerance.
  const double band = tolerance + 8.0 * std::numeric_limits<double>::epsilon() *
                                      centerMagnitude;
  std::vector<size_t> byCenter(after.size());
  std::iota(byCenter.begin(), byCenter.end(), 0u);
  std::ranges::sort(byCenter, {}, [&](size_t index) {
    checkCancelled(stop);
    return afterCenters[index][axis];
  });

  std::vector<size_t> beforeMatch(before.size(), kNoIndex);
  std::vector<size_t> afterMatch(after.size(), kNoIndex);
  std::vector<size_t> visited(after.size(), kNoIndex);
  std::vector<size_t> parent(after.size(), kNoIndex);
  std::vector<size_t> queue;
  queue.reserve(before.size());
  // Dense overlapping candidate bands can force quadratic work. In those
  // cases return an unresolved shape comparison after a linear probe budget.
  constexpr size_t kProbesPerTriangle = 128u;
  size_t remainingProbes = std::min(before.size(), kNoIndex / kProbesPerTriangle) *
                           kProbesPerTriangle;
  for (size_t seed = 0; seed < before.size(); ++seed) {
    checkCancelled(stop);
    queue.clear();
    queue.push_back(seed);
    size_t freeAfter = kNoIndex;
    // An alternating path can reassign a previous triangle when several
    // otherwise distinct triangles fall within tolerance of the same one.
    for (size_t head = 0; head < queue.size() && freeAfter == kNoIndex; ++head) {
      const size_t first = queue[head];
      const glm::dvec3 center = beforeCenters[first];
      auto candidate = std::ranges::lower_bound(
          byCenter, center[axis] - band, {},
          [&](size_t index) { return afterCenters[index][axis]; });
      for (; candidate != byCenter.end(); ++candidate) {
        checkCancelled(stop);
        const size_t second = *candidate;
        const glm::dvec3 next = afterCenters[second];
        if (next[axis] > center[axis] + band) {
          break;
        }
        if (remainingProbes == 0u) {
          return ShapeMatch::LimitReached;
        }
        --remainingProbes;
        if (visited[second] == seed ||
            std::abs(next.x - center.x) > band ||
            std::abs(next.y - center.y) > band ||
            std::abs(next.z - center.z) > band ||
            !trianglesNear(before[first], after[second], tolerance)) {
          continue;
        }
        visited[second] = seed;
        parent[second] = first;
        if (afterMatch[second] == kNoIndex) {
          freeAfter = second;
          break;
        }
        queue.push_back(afterMatch[second]);
      }
    }
    if (freeAfter == kNoIndex) {
      return ShapeMatch::Different;
    }

    while (freeAfter != kNoIndex) {
      const size_t first = parent[freeAfter];
      const size_t previouslyMatched = beforeMatch[first];
      beforeMatch[first] = freeAfter;
      afterMatch[freeAfter] = first;
      freeAfter = previouslyMatched;
    }
  }
  return ShapeMatch::Equivalent;
}

[[nodiscard]] ShapeMatch compareShape(const BimModelCompareElement& before,
                                      const BimModelCompareElement& after,
                                      double tolerance, std::stop_token stop) {
  if (before.triangles.size() != after.triangles.size()) {
    return ShapeMatch::Different;
  }
  const auto beforeOrder = orderedTriangles(before.triangles, stop);
  const auto afterOrder = orderedTriangles(after.triangles, stop);
  const bool inOrder = std::ranges::equal(
      beforeOrder, afterOrder, [&](const Triangle& first, const Triangle& second) {
        checkCancelled(stop);
        return first == second ||
               (tolerance > 0.0 && trianglesNear(first, second, tolerance));
      });
  if (inOrder) {
    return ShapeMatch::Equivalent;
  }
  return tolerance > 0.0 ? matchWithTolerance(beforeOrder, afterOrder, tolerance, stop)
                         : ShapeMatch::Different;
}

using Properties = std::map<std::pair<std::string, std::string>,
                            std::vector<std::string>>;

[[nodiscard]] Properties propertiesForSet(const BimModelCompareElement& element,
                                          const std::string& set,
                                          std::stop_token stop) {
  Properties properties;
  for (const auto& property : element.properties) {
    checkCancelled(stop);
    if (set.empty() || property.set == set) {
      properties[{property.set, property.name}].push_back(property.value);
    }
  }
  for (auto& entry : properties) {
    checkCancelled(stop);
    std::ranges::sort(entry.second);
  }
  return properties;
}

[[nodiscard]] std::string formatValues(const std::vector<std::string>& values) {
  if (values.empty()) {
    return "Not present";
  }
  std::string text = values.front();
  for (size_t index = 1; index < values.size(); ++index) {
    text += '\n';
    text += values[index];
  }
  return text;
}

void compareProperties(BimModelCompareResult& result,
                       const BimModelCompareElement& before,
                       const BimModelCompareElement& after,
                       const std::string& identity,
                       const std::array<size_t, 2>& indices,
                       const std::string& propertySet, std::stop_token stop) {
  const auto beforeProperties = propertiesForSet(before, propertySet, stop);
  const auto afterProperties = propertiesForSet(after, propertySet, stop);
  auto first = beforeProperties.begin();
  auto second = afterProperties.begin();
  while (first != beforeProperties.end() || second != afterProperties.end()) {
    checkCancelled(stop);
    const bool hasBefore = first != beforeProperties.end() &&
        (second == afterProperties.end() || first->first <= second->first);
    const bool hasAfter = second != afterProperties.end() &&
        (first == beforeProperties.end() || second->first <= first->first);
    const auto& key = hasBefore ? first->first : second->first;
    if (!hasBefore || !hasAfter || first->second != second->second) {
      result.changes.push_back({
          .kind = ChangeKind::ChangedProperty,
          .identity = identity,
          .beforeIndex = indices[0],
          .afterIndex = indices[1],
          .beforeValue = hasBefore ? formatValues(first->second) : "Not present",
          .afterValue = hasAfter ? formatValues(second->second) : "Not present",
          .propertySet = key.first,
          .propertyName = key.second,
      });
    }
    if (hasBefore) {
      ++first;
    }
    if (hasAfter) {
      ++second;
    }
  }
}

} // namespace

BimModelCompareResult compareBimModels(
    std::span<const BimModelCompareElement> before,
    std::span<const BimModelCompareElement> after,
    const BimModelCompareOptions& options, std::stop_token stop) {
  checkCancelled(stop);
  MatchPlan plan{.handled = {std::vector<bool>(before.size()),
                            std::vector<bool>(after.size())}};
  const std::array revisions{before, after};
  matchIdentityGroups(plan, revisions, true, stop);
  if (options.allowSourceIdFallback) {
    matchIdentityGroups(plan, revisions, false, stop);
  }
  BimModelCompareResult result{.changes = std::move(plan.ambiguous)};
  const double lengthTolerance = std::max(0.0, options.lengthToleranceMeters);
  const double angleTolerance = std::max(0.0, options.angleToleranceRadians);

  for (const auto& [identity, indices] : plan.pairs) {
    checkCancelled(stop);
    const auto& oldElement = before[indices[0]];
    const auto& newElement = after[indices[1]];
    const auto appendChange = [&](ChangeKind kind, std::string beforeValue = {},
                                  std::string afterValue = {}) {
      result.changes.push_back({
          .kind = kind,
          .identity = identity,
          .beforeIndex = indices[0],
          .afterIndex = indices[1],
          .beforeValue = std::move(beforeValue),
          .afterValue = std::move(afterValue),
      });
    };
    const auto beforeType = typeValue(oldElement);
    const auto afterType = typeValue(newElement);
    if (beforeType != afterType) {
      appendChange(ChangeKind::ChangedType, beforeType, afterType);
    }
    if (oldElement.storey != newElement.storey) {
      appendChange(ChangeKind::ChangedStorey, oldElement.storey, newElement.storey);
    }
    if (oldElement.material != newElement.material) {
      appendChange(ChangeKind::ChangedMaterial, oldElement.material, newElement.material);
    }
    if (boundsChanged(oldElement.bounds, newElement.bounds, options.boundsTolerance)) {
      appendChange(ChangeKind::ChangedBounds);
    }

    const bool expectsShape = oldElement.expectsGeometry || newElement.expectsGeometry ||
        oldElement.shapeAvailable || newElement.shapeAvailable;
    if ((options.reportUnavailableGeometry && expectsShape) ||
        oldElement.placementMeters || newElement.placementMeters ||
        oldElement.shapeAvailable || newElement.shapeAvailable) {
      const bool oldPlacement = validPlacement(oldElement.placementMeters);
      const bool newPlacement = validPlacement(newElement.placementMeters);
      const bool oldShape = validShape(oldElement, stop);
      const bool newShape = validShape(newElement, stop);
      if (oldPlacement && newPlacement) {
        const auto& oldMatrix = *oldElement.placementMeters;
        const auto& newMatrix = *newElement.placementMeters;
        if (distance(glm::dvec3(oldMatrix[3]), glm::dvec3(newMatrix[3])) >
                lengthTolerance ||
            relativeAngle(oldMatrix, newMatrix) > angleTolerance) {
          appendChange(ChangeKind::ChangedPlacement);
        }
      } else {
        appendChange(ChangeKind::PlacementUnavailable,
                     oldPlacement ? "Available" : "Unavailable",
                     newPlacement ? "Available" : "Unavailable");
      }

      const bool localFrames = oldPlacement && newPlacement;
      const bool worldFrames = !oldElement.placementMeters && !newElement.placementMeters;
      const auto shape = oldShape && newShape && (localFrames || worldFrames)
          ? compareShape(oldElement, newElement, lengthTolerance, stop)
          : ShapeMatch::Different;
      if (shape == ShapeMatch::LimitReached) {
        appendChange(ChangeKind::ShapeUnavailable,
                     "Triangle matching limit reached",
                     "Triangle matching limit reached");
      } else if (localFrames && oldShape && newShape) {
        if (shape == ShapeMatch::Different) {
          appendChange(ChangeKind::ChangedShape);
        }
      } else if (expectsShape && shape != ShapeMatch::Equivalent) {
        const auto shapeStatus = [](bool hasGeometry, bool hasPlacement) {
          if (!hasGeometry) {
            return "Unavailable";
          }
          return hasPlacement ? "Local geometry" : "No comparable local frame";
        };
        appendChange(ChangeKind::ShapeUnavailable, shapeStatus(oldShape, oldPlacement),
                     shapeStatus(newShape, newPlacement));
      }
    }
    compareProperties(result, oldElement, newElement, identity, indices,
                      options.propertySet, stop);
  }

  for (size_t side = 0; side < revisions.size(); ++side) {
    const bool isBefore = side == 0;
    for (size_t index = 0; index < revisions[side].size(); ++index) {
      checkCancelled(stop);
      const auto& element = revisions[side][index];
      if (plan.handled[side][index]) {
        continue;
      }
      if (!options.allowSourceIdFallback && element.guid.empty()) {
        const std::string reason = "Missing IFC GlobalId";
        result.changes.push_back({
            .kind = ChangeKind::AmbiguousIdentity,
            .identity = element.sourceId.empty()
                ? reason : reason + " (" + element.sourceId + ")",
            .beforeIndex = isBefore ? index : kNoIndex,
            .afterIndex = isBefore ? kNoIndex : index,
            .beforeValue = isBefore ? reason : std::string{},
            .afterValue = isBefore ? std::string{} : reason,
        });
      } else if (!identityKey(element).empty()) {
        result.changes.push_back({
            .kind = isBefore ? ChangeKind::Removed : ChangeKind::Added,
            .identity = identityKey(element),
            .beforeIndex = isBefore ? index : kNoIndex,
            .afterIndex = isBefore ? kNoIndex : index,
            .beforeValue = isBefore ? element.displayName : std::string{},
            .afterValue = isBefore ? std::string{} : element.displayName,
        });
      }
    }
  }
  return result;
}

} // namespace container::renderer
