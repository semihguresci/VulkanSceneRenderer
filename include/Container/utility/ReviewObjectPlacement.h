#pragma once

#include "Container/utility/ReviewProject.h"
#include "Container/utility/ReviewScenePlacement.h"

#include <glm/gtc/type_ptr.hpp>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <vector>

namespace container::util::review {
using Id = std::uint64_t;

inline glm::dmat4 matrix(const std::array<double, 16>& value) {
  return glm::make_mat4(value.data());
}

inline std::array<double, 16> elements(const glm::dmat4& value) {
  std::array<double, 16> result;
  std::copy_n(glm::value_ptr(value), result.size(), result.begin());
  return result;
}

struct Placement {
  glm::dmat4 world{1.0};
  bool visible{true};
  bool operator==(const Placement&) const = default;
};

using Placements = std::map<Id, Placement>;
using OccurrenceFrames = std::map<Id, glm::dmat4>;

inline bool representablePlacement(const glm::dmat4& world) {
  const auto values = elements(world);
  return std::ranges::all_of(values, util::BoundedReviewSceneCoordinate);
}

struct PlacementOutOfBounds : std::invalid_argument {
  explicit PlacementOutOfBounds(Id node)
      : std::invalid_argument("The combined object placement exceeds the renderer coordinate range."), id(node) {}
  Id id;
};

inline Placements placements(const util::ReviewSceneObjects& document, const OccurrenceFrames& occurrences = {}) {
  // The checked document is a DAG; resolve each ancestor once without a
  // recursion-depth dependency on the contents of the project file.
  std::map<Id, const util::ReviewSceneNode*> byId;
  for (const auto& node : document.nodes) byId.emplace(node.id, &node);
  Placements result;
  std::vector<const util::ReviewSceneNode*> chain;
  for (const auto& node : document.nodes) {
    if (result.contains(node.id)) continue;
    const util::ReviewSceneNode* next = &node;
    while (next && !result.contains(next->id)) {
      chain.push_back(next);
      next = next->parent ? byId.at(*next->parent) : nullptr;
    }
    Placement parent = next ? result.at(next->id) : Placement{};
    while (!chain.empty()) {
      const auto* child = chain.back();
      chain.pop_back();
      if (child->attachment) {
        const auto frame = occurrences.find(child->id);
        const auto world = frame == occurrences.end() ? matrix(child->attachment->fallbackWorld) :
            frame->second * matrix(child->localTransform);
        parent = {world, child->visible};
      } else {
        parent = {parent.world * matrix(child->localTransform), parent.visible && child->visible};
      }
      if (!representablePlacement(parent.world)) throw PlacementOutOfBounds(child->id);
      result.emplace(child->id, parent);
    }
  }
  return result;
}

} // namespace container::util::review
