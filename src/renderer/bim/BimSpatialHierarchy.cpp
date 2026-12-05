#include "Container/renderer/bim/BimSpatialHierarchy.h"

#include "Container/geometry/DotBimLoader.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <map>
#include <utility>

namespace container::renderer {
namespace {
using geometry::dotbim::SemanticRelationshipKind;

bool isParent(SemanticRelationshipKind kind) {
  using enum SemanticRelationshipKind;
  return kind == Contains || kind == Aggregates || kind == Nests ||
         kind == Child;
}

char asciiLower(char value) {
  return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                      : value;
}

bool textContains(std::string_view text, std::string_view query) {
  return std::search(text.begin(), text.end(), query.begin(), query.end(),
                     [](char a, char b) {
                       return asciiLower(a) == asciiLower(b);
                     }) != text.end();
}

bool isSpatialNode(std::string_view type) {
  return type == "IFCPROJECT" || type == "IFCSITE" || type == "IFCBUILDING" ||
         type == "IFCBUILDINGSTOREY" || type == "IFCSPACE" ||
         type == "IfcProject" || type == "IfcSite" || type == "IfcBuilding" ||
         type == "IfcBuildingStorey" || type == "IfcSpace";
}

bool expandInitially(const BimSpatialHierarchy::Node &node) {
  return node.sourceGroup || node.type == "IFCPROJECT" ||
         node.type == "IFCSITE" || node.type == "IFCBUILDING" ||
         node.type == "IfcProject" || node.type == "IfcSite" ||
         node.type == "IfcBuilding";
}

} // namespace

void BimSpatialHierarchy::build(
    std::span<const geometry::dotbim::SemanticProduct> products,
    std::span<const geometry::dotbim::SemanticRelationship> relationships,
    std::span<const BimHierarchyOccurrence> occurrences, std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  nodes_.clear();
  roots_.clear();
  objectNodes_.clear();

  // String views refer to the caller's immutable source rows during this build.
  std::unordered_map<std::string_view, uint32_t> nodesBySourceId;
  std::map<std::string_view, uint32_t, std::less<>> sourceGroups;
  const auto appendNode = [&](Node node) {
    const auto index = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(std::move(node));
    return index;
  };
  const auto sourceGroup = [&](std::string_view sourceId) {
    const auto identity = geometry::ifc::SplitIfcFederationSourceId(sourceId);
    if (!identity)
      return kInvalid;
    auto [group, inserted] =
        sourceGroups.try_emplace(identity->sourceKey, kInvalid);
    if (inserted)
      group->second = appendNode({.label = std::string(identity->sourceKey),
                                  .sourceId = std::string(sourceId),
                                  .sourceGroup = true});
    return group->second;
  };

  std::vector<uint32_t> occurrenceNodes;
  occurrenceNodes.reserve(products.empty() ? occurrences.size()
                                           : products.size());
  for (const auto &product : products) {
    util::checkModelImportCancellation(stop);
    if (product.sourceId.empty())
      continue;
    const auto [entry, inserted] =
        nodesBySourceId.try_emplace(product.sourceId, kInvalid);
    if (!inserted)
      continue;
    // Register the source at its first authored row, even if its first root
    // occurs later in the file than another source's root.
    (void)sourceGroup(product.sourceId);
    entry->second = appendNode(
        {.label = product.name.empty() ? product.sourceId : product.name,
         .type = product.type,
         .sourceId = product.sourceId});
    occurrenceNodes.push_back(entry->second);
  }

  std::map<std::pair<uint32_t, std::string_view>, uint32_t> storeyGroups;
  for (const auto &occurrence : occurrences) {
    util::checkModelImportCancellation(stop);
    if (occurrence.objectIndex == kInvalid)
      continue;
    const auto source = nodesBySourceId.find(occurrence.sourceId);
    uint32_t index;
    if (source != nodesBySourceId.end()) {
      index = source->second;
    } else {
      auto parent = sourceGroup(occurrence.sourceId);
      const auto storey = occurrence.storeyId.empty() ? occurrence.storeyName
                                                      : occurrence.storeyId;
      if (!storey.empty()) {
        auto [group, inserted] =
            storeyGroups.try_emplace(std::pair{parent, storey}, kInvalid);
        if (inserted) {
          const auto name =
              occurrence.storeyName.empty() ? storey : occurrence.storeyName;
          group->second =
              appendNode({.label = std::string(name), .parent = parent});
        }
        parent = group->second;
      }
      index = appendNode(
          {.label =
               occurrence.name.empty()
                   ? (occurrence.sourceId.empty()
                          ? "Object " + std::to_string(occurrence.objectIndex)
                          : std::string(occurrence.sourceId))
                   : std::string(occurrence.name),
           .type = std::string(occurrence.type),
           .sourceId = std::string(occurrence.sourceId),
           .parent = parent});
      if (!occurrence.sourceId.empty())
        nodesBySourceId.emplace(occurrence.sourceId, index);
      occurrenceNodes.push_back(index);
    }
    auto &node = nodes_[index];
    if (node.objectIndex == kInvalid)
      node.objectIndex = occurrence.objectIndex;
    objectNodes_.emplace(occurrence.objectIndex, index);
  }

  std::vector<uint32_t> authoredParents(nodes_.size(), kInvalid);
  std::vector<uint8_t> conflicting(nodes_.size());
  std::vector<uint32_t> authoredOrder;
  for (const auto &relationship : relationships) {
    util::checkModelImportCancellation(stop);
    if (!isParent(relationship.kind))
      continue;
    const auto from = nodesBySourceId.find(relationship.fromSourceId);
    const auto to = nodesBySourceId.find(relationship.toSourceId);
    if (from == nodesBySourceId.end() || to == nodesBySourceId.end())
      continue;
    const auto fromScope =
        geometry::ifc::SplitIfcFederationSourceId(relationship.fromSourceId);
    const auto toScope =
        geometry::ifc::SplitIfcFederationSourceId(relationship.toSourceId);
    if ((fromScope || toScope) &&
        (!fromScope || !toScope || fromScope->sourceKey != toScope->sourceKey))
      continue;

    auto &parent = authoredParents[to->second];
    if (parent == kInvalid) {
      parent = from->second;
      authoredOrder.push_back(to->second);
    } else if (parent != from->second) {
      conflicting[to->second] = true;
    }
  }
  for (const auto index : authoredOrder)
    if (conflicting[index])
      authoredParents[index] = kInvalid;

  // An IFC relation is retained independently of the single-parent tree.
  // Leave ambiguous or cyclic occurrences unparented rather than guessing.
  enum class Visit : uint8_t { Unvisited, Active, Done };
  std::vector<Visit> visited(nodes_.size(), Visit::Unvisited);
  std::vector<uint32_t> chain;
  for (const auto index : authoredOrder) {
    util::checkModelImportCancellation(stop);
    uint32_t current = index;
    while (current != kInvalid && visited[current] == Visit::Unvisited) {
      visited[current] = Visit::Active;
      chain.push_back(current);
      current = authoredParents[current];
    }
    if (current != kInvalid && visited[current] == Visit::Active) {
      const auto start = current;
      do {
        conflicting[current] = true;
        current = std::exchange(authoredParents[current], kInvalid);
      } while (current != start);
    }
    for (const auto node : chain)
      visited[node] = Visit::Done;
    chain.clear();
  }

  std::map<uint32_t, uint32_t> unassigned;
  for (const auto index : occurrenceNodes) {
    util::checkModelImportCancellation(stop);
    if (authoredParents[index] != kInvalid) {
      nodes_[index].parent = authoredParents[index];
      continue;
    }
    if (nodes_[index].parent != kInvalid && !conflicting[index])
      continue;
    const auto source = sourceGroup(nodes_[index].sourceId);
    if (isSpatialNode(nodes_[index].type) && !conflicting[index]) {
      nodes_[index].parent = source;
      continue;
    }
    auto [group, inserted] = unassigned.try_emplace(source, kInvalid);
    if (inserted)
      group->second = appendNode({.label = "Unassigned", .parent = source});
    nodes_[index].parent = group->second;
  }

  // Keep the relationship's child order where available. Imported product
  // order supplies the order of roots and fallback children.
  std::vector<uint8_t> linked(nodes_.size());
  for (const auto index : authoredOrder) {
    const auto parent = authoredParents[index];
    if (parent != kInvalid) {
      nodes_[parent].children.push_back(index);
      linked[index] = true;
    }
  }
  for (uint32_t index = 0; index < nodes_.size(); ++index) {
    if (linked[index])
      continue;
    const auto parent = nodes_[index].parent;
    if (parent == kInvalid)
      roots_.push_back(index);
    else
      nodes_[parent].children.push_back(index);
  }
}

uint32_t BimSpatialHierarchy::nodeForObject(uint32_t objectIndex) const {
  const auto found = objectNodes_.find(objectIndex);
  return found == objectNodes_.end() ? kInvalid : found->second;
}

void BimSpatialHierarchyRows::refresh(const BimSpatialHierarchy *hierarchy,
                                      uint64_t revision,
                                      std::string_view query) {
  if (hierarchy != hierarchy_ || revision != revision_) {
    hierarchy_ = hierarchy;
    revision_ = revision;
    expanded_.clear();
    if (hierarchy_)
      for (const auto &node : hierarchy_->nodes())
        expanded_.push_back(expandInitially(node));
    dirty_ = true;
  }
  if (!dirty_ && query == query_)
    return;
  dirty_ = false;
  query_ = query;
  rows_.clear();
  if (!hierarchy_)
    return;

  const auto nodes = hierarchy_->nodes();
  std::vector<uint8_t> visible;
  if (!query_.empty()) {
    // Visit each node once, then propagate matches from children to parents.
    std::vector<uint32_t> order(hierarchy_->roots().begin(),
                                hierarchy_->roots().end());
    order.reserve(nodes.size());
    for (size_t i = 0; i < order.size(); ++i) {
      const auto &children = nodes[order[i]].children;
      order.insert(order.end(), children.begin(), children.end());
    }
    visible.resize(nodes.size());
    for (auto item = order.rbegin(); item != order.rend(); ++item) {
      const auto &node = nodes[*item];
      visible[*item] = visible[*item] || textContains(node.label, query_) ||
                       textContains(node.type, query_) ||
                       textContains(node.sourceId, query_);
      if (visible[*item] && node.parent != BimSpatialHierarchy::kInvalid)
        visible[node.parent] = true;
    }
  }

  std::vector<std::pair<uint32_t, uint32_t>> pending;
  for (auto root = hierarchy_->roots().rbegin();
       root != hierarchy_->roots().rend(); ++root)
    pending.emplace_back(*root, 0u);
  while (!pending.empty()) {
    const auto [index, depth] = pending.back();
    pending.pop_back();
    if (!visible.empty() && !visible[index])
      continue;
    const auto &children = nodes[index].children;
    const bool hasChildren =
        visible.empty() ? !children.empty()
                        : std::ranges::any_of(children, [&](uint32_t child) {
                            return visible[child];
                          });
    const bool expanded = hasChildren && (!visible.empty() || expanded_[index]);
    rows_.push_back({index, depth, hasChildren, expanded});
    if (expanded)
      for (auto child = children.rbegin(); child != children.rend(); ++child)
        pending.emplace_back(*child, depth + 1u);
  }
}

void BimSpatialHierarchyRows::setExpanded(uint32_t nodeIndex, bool expanded) {
  if (nodeIndex < expanded_.size() &&
      (expanded_[nodeIndex] != 0u) != expanded) {
    expanded_[nodeIndex] = expanded;
    dirty_ = true;
  }
}

void BimSpatialHierarchyRows::reveal(uint32_t nodeIndex) {
  if (!hierarchy_ || nodeIndex >= hierarchy_->nodes().size())
    return;
  const auto nodes = hierarchy_->nodes();
  for (auto parent = nodes[nodeIndex].parent;
       parent != BimSpatialHierarchy::kInvalid; parent = nodes[parent].parent)
    setExpanded(parent, true);
}

} // namespace container::renderer
