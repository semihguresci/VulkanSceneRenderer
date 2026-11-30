#include "Container/renderer/scene/AssemblyPartsList.h"

#include "Container/utility/ReviewProject.h"
#include "Container/utility/SceneGraph.h"

#include <tiny_gltf.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <locale>
#include <ranges>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace container::renderer {
namespace {

using scene::SceneGraph;
constexpr uint32_t kNoNode = SceneGraph::kInvalidNode;
constexpr size_t kNoRow = std::numeric_limits<size_t>::max();

std::string partIdText(std::string_view text) {
  const auto first = text.find_first_not_of(' ');
  if (first == std::string_view::npos) return {};
  text = text.substr(first, text.find_last_not_of(' ') - first + 1);
  if (text.size() > util::kMaxReviewAssemblyPartIdBytes || std::ranges::any_of(text, [](unsigned char ch) {
        return ch < 32 || ch == 127;
      })) return {};
  return std::string(text);
}

std::string partIdProperty(const tinygltf::Value& extras, const char* property) {
  if (!extras.IsObject() || !extras.Has(property)) return {};
  const auto& value = extras.Get(property);
  if (value.IsString()) return partIdText(value.Get<std::string>());
  if (!value.IsNumber()) return {};
  const double number = value.GetNumberAsDouble();
  // Integers within the exact JSON double range can also serve as part numbers.
  constexpr double maxExactInteger = 9007199254740991.0;
  if (!std::isfinite(number) || std::abs(number) > maxExactInteger || std::trunc(number) != number) return {};
  return std::to_string(static_cast<int64_t>(number));
}

std::string declaredPartId(const tinygltf::Node& node, const tinygltf::Mesh& mesh) {
  for (const auto* extras : {&node.extras, &mesh.extras}) {
    auto id = partIdProperty(*extras, "partId");
    if (id.empty()) id = partIdProperty(*extras, "partNumber");
    if (!id.empty()) return id;
  }
  return {};
}

std::string occurrenceReference(const AssemblyPartOccurrence& occurrence) {
  auto result = "node:" + std::to_string(occurrence.sourceNode);
  if (occurrence.sourceInstance) result += "/instance:" + std::to_string(*occurrence.sourceInstance);
  return result;
}

void writeCsvText(std::ostream& out, std::string_view text) {
  out << '"';
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first != std::string_view::npos && std::string_view("=+-@").find(text[first]) != std::string_view::npos)
    out << '\'';
  for (const auto character : text) {
    if (character == '"') out << '"';
    out << character;
  }
  out << '"';
}

std::string_view identityName(AssemblyPartIdentity identity) {
  switch (identity) {
  case AssemblyPartIdentity::Declared: return "Declared";
  case AssemblyPartIdentity::Mapped: return "Mapped";
  case AssemblyPartIdentity::Unresolved: return "Unresolved";
  }
  return {};
}

} // namespace

AssemblyPartsList BuildAssemblyPartsList(const SceneGraph& graph, const tinygltf::Model& source,
                                         const AssemblyPartMappings& meshMappings,
                                         const AssemblyPartItemNumbers& previousNumbers) {
  AssemblyPartsList result;
  result.itemNumbers = previousNumbers;
  uint32_t lastNumber = 0;
  std::unordered_set<uint32_t> assigned;
  for (const auto& [key, number] : previousNumbers) {
    if (key.empty() || number == 0 || !assigned.insert(number).second)
      throw std::invalid_argument("Assembly item numbers must have unique keys and positive, distinct numbers.");
    lastNumber = std::max(lastNumber, number);
  }

  std::vector<const tinygltf::Node*> authored(graph.nodeCount(), nullptr);
  std::unordered_map<uint32_t, size_t> sourceNodeCounts;
  for (uint32_t index = 0; index < graph.nodeCount(); ++index) {
    const auto* node = graph.getNode(index);
    if (!node || node->editorSceneRoot || node->interactionRootBoundary || !graph.isNodeActive(index) ||
        node->sourceNodeIndex < 0 || size_t(node->sourceNodeIndex) >= source.nodes.size()) continue;
    const auto& author = source.nodes[static_cast<size_t>(node->sourceNodeIndex)];
    if (author.mesh < 0 || size_t(author.mesh) >= source.meshes.size()) continue;
    authored[index] = &author;
    ++sourceNodeCounts[static_cast<uint32_t>(node->sourceNodeIndex)];
  }

  using InstanceDraws = std::map<std::optional<uint32_t>, std::vector<uint32_t>>;
  std::unordered_map<uint32_t, InstanceDraws> drawGroups;
  for (const uint32_t index : graph.renderableNodes()) {
    const auto* node = graph.getNode(index);
    if (!node || !graph.isNodeActive(index)) continue;
    const uint32_t owner = node->meshOwnerGraphNode == kNoNode ? index : node->meshOwnerGraphNode;
    if (owner >= authored.size() || !authored[owner] ||
        (node->sourceMeshIndex >= 0 && node->sourceMeshIndex != authored[owner]->mesh)) continue;
    const auto instance = node->sourceInstanceIndex < 0 ? std::nullopt :
        std::optional{static_cast<uint32_t>(node->sourceInstanceIndex)};
    drawGroups[owner][instance].push_back(index);
  }

  std::map<std::string, AssemblyPartRow> rows;
  for (uint32_t index = 0; index < graph.nodeCount(); ++index) {
    if (!authored[index]) continue;
    const auto& author = *authored[index];
    const auto& mesh = source.meshes[static_cast<size_t>(author.mesh)];
    const auto& owner = *graph.getNode(index);
    auto partId = declaredPartId(author, mesh);
    auto identity = AssemblyPartIdentity::Declared;
    if (partId.empty()) {
      identity = AssemblyPartIdentity::Unresolved;
      const auto mapped = meshMappings.find(static_cast<uint32_t>(author.mesh));
      if (mapped != meshMappings.end()) {
        partId = partIdText(mapped->second);
        if (!partId.empty()) identity = AssemblyPartIdentity::Mapped;
      }
    }
    const auto displayName = [&]() -> std::string {
      if (!owner.name.empty()) return owner.name;
      if (!author.name.empty()) return author.name;
      if (!mesh.name.empty()) return mesh.name;
      return partId.empty() ? "Unresolved part" : partId;
    }();
    const auto addOccurrence = [&](std::optional<uint32_t> instance, std::vector<uint32_t> draws) {
      std::ranges::sort(draws);
      AssemblyPartOccurrence occurrence{.graphNode = instance ? draws.front() : index,
          .sourceNode = static_cast<uint32_t>(owner.sourceNodeIndex), .sourceMesh = static_cast<uint32_t>(author.mesh),
          .sourceInstance = instance, .drawNodes = std::move(draws)};
      occurrence.visible = std::ranges::any_of(occurrence.drawNodes, [&](uint32_t draw) {
        return graph.isNodeEffectivelyVisible(draw);
      });
      auto key = partId.empty() ? "occurrence:" + occurrenceReference(occurrence) : "part:" + partId;
      if (partId.empty() && sourceNodeCounts.at(occurrence.sourceNode) > 1)
        key += "/graph:" + std::to_string(index);
      const auto [row, inserted] = rows.try_emplace(key);
      if (inserted) {
        row->second.key = key;
        row->second.partId = partId;
        row->second.name = displayName;
        row->second.identity = identity;
      } else if (identity == AssemblyPartIdentity::Declared) {
        row->second.identity = identity;
      }
      row->second.visibleCount += occurrence.visible;
      row->second.occurrences.push_back(std::move(occurrence));
    };

    const auto found = drawGroups.find(index);
    if (author.extensions.contains("EXT_mesh_gpu_instancing")) {
      if (found != drawGroups.end())
        for (auto& [instance, draws] : found->second)
          if (instance) addOccurrence(instance, std::move(draws));
    } else {
      auto draws = found != drawGroups.end() ? std::move(found->second[std::nullopt]) : std::vector<uint32_t>{};
      addOccurrence(std::nullopt, std::move(draws));
    }
  }

  result.rows.reserve(rows.size());
  for (auto& [key, row] : rows) {
    auto number = result.itemNumbers.find(key);
    if (number == result.itemNumbers.end()) {
      if (lastNumber == std::numeric_limits<uint32_t>::max()) throw std::overflow_error("Assembly item numbers exhausted.");
      number = result.itemNumbers.emplace(key, ++lastNumber).first;
    }
    row.itemNumber = number->second;
    std::ranges::sort(row.occurrences, [](const auto& a, const auto& b) {
      return std::tie(a.sourceNode, a.sourceInstance, a.graphNode) < std::tie(b.sourceNode, b.sourceInstance, b.graphNode);
    });
    result.rows.push_back(std::move(row));
  }
  std::ranges::sort(result.rows, {}, &AssemblyPartRow::itemNumber);

  std::unordered_map<uint32_t, size_t> branchIndices;
  const auto activeParent = [&](uint32_t index) {
    const auto* node = graph.getNode(index);
    return node && !node->editorSceneRoot && !node->interactionRootBoundary && graph.isNodeActive(index) ? index : kNoNode;
  };
  const auto branchFor = [&](uint32_t index) {
    std::vector<uint32_t> pending;
    auto current = index;
    while (!branchIndices.contains(current)) {
      pending.push_back(current);
      if (current == kNoNode) break;
      current = activeParent(graph.getNode(current)->parent);
      if (current == kNoNode) break;
    }
    std::optional<size_t> parent;
    if (const auto existing = branchIndices.find(current);
        (index == kNoNode || current != kNoNode) && existing != branchIndices.end()) parent = existing->second;
    while (!pending.empty()) {
      const auto nodeIndex = pending.back();
      pending.pop_back();
      const auto* node = graph.getNode(nodeIndex);
      std::string name = node && !node->name.empty() ? node->name : (node ? "Node" : "Top level");
      const auto pathSegment = node ? name + " [node " + std::to_string(nodeIndex) + "]" : name;
      const auto branch = result.branches.size();
      const auto path = parent ? result.branches[*parent].path + " / " + pathSegment : pathSegment;
      branchIndices.emplace(nodeIndex, branch);
      result.branches.push_back({.graphNode = nodeIndex, .name = std::move(name), .path = path});
      if (parent) result.branches[*parent].children.push_back(branch);
      else result.rootBranches.push_back(branch);
      parent = branch;
    }
    return branchIndices.at(index);
  };
  const auto registerRow = [&](uint32_t node, size_t row) {
    if (node == kNoNode) return;
    const auto [entry, inserted] = result.rowByGraphNode.emplace(node, row);
    if (!inserted && entry->second != row) entry->second = kNoRow;
  };
  for (size_t row = 0; row < result.rows.size(); ++row) {
    auto& occurrences = result.rows[row].occurrences;
    for (size_t occurrenceIndex = 0; occurrenceIndex < occurrences.size(); ++occurrenceIndex) {
      auto& occurrence = occurrences[occurrenceIndex];
      const auto& node = *graph.getNode(occurrence.graphNode);
      auto& branch = result.branches[branchFor(activeParent(node.parent))];
      occurrence.assemblyPath = branch.path;
      if (branch.parts.empty() || branch.parts.back().row != row) branch.parts.push_back({.row = row});
      auto& bucket = branch.parts.back();
      bucket.occurrences.push_back(occurrenceIndex);
      bucket.visibleCount += occurrence.visible;
      ++branch.totalCount;
      branch.visibleCount += occurrence.visible;
      registerRow(occurrence.graphNode, row);
      if (occurrence.sourceInstance) registerRow(node.meshOwnerGraphNode, row);
      for (const auto draw : occurrence.drawNodes) registerRow(draw, row);
    }
  }
  for (auto& branch : result.branches | std::views::reverse) {
    for (const auto child : branch.children) {
      branch.totalCount += result.branches[child].totalCount;
      branch.visibleCount += result.branches[child].visibleCount;
    }
  }
  std::erase_if(result.rowByGraphNode, [](const auto& entry) { return entry.second == kNoRow; });
  return result;
}

std::string AssemblyPartsListCsv(const AssemblyPartsList& parts) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << "item_number,part_id,quantity,visible_quantity,part_name,identity,assembly_paths,occurrence_references\r\n";
  for (const auto& row : parts.rows) {
    std::set<std::string_view> distinctPaths;
    std::string references;
    for (const auto& occurrence : row.occurrences) {
      distinctPaths.insert(occurrence.assemblyPath);
      if (!references.empty()) references += "; ";
      references += occurrenceReference(occurrence);
    }
    std::string paths;
    for (const auto path : distinctPaths) {
      if (!paths.empty()) paths += " | ";
      paths += path;
    }
    out << row.itemNumber << ',';
    writeCsvText(out, row.partId);
    out << ',' << row.occurrences.size() << ',' << row.visibleCount << ',';
    writeCsvText(out, row.name);
    out << ',' << identityName(row.identity) << ',';
    writeCsvText(out, paths);
    out << ',';
    writeCsvText(out, references);
    out << "\r\n";
  }
  return std::move(out).str();
}

} // namespace container::renderer
