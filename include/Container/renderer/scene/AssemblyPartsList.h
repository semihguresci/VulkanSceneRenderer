#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace tinygltf {
class Model;
}

namespace container::scene {
class SceneGraph;
}

namespace container::renderer {

using AssemblyPartMappings = std::map<uint32_t, std::string>;
using AssemblyPartItemNumbers = std::map<std::string, uint32_t, std::less<>>;

enum class AssemblyPartIdentity { Declared, Mapped, Unresolved };

struct AssemblyPartOccurrence {
  // Authored mesh owner for an ordinary occurrence, representative draw for a GPU instance.
  uint32_t graphNode{};
  uint32_t sourceNode{};
  uint32_t sourceMesh{};
  std::optional<uint32_t> sourceInstance;
  std::vector<uint32_t> drawNodes;
  bool visible{};
  std::string assemblyPath;
};

struct AssemblyPartRow {
  std::string key;
  std::string partId;
  std::string name;
  uint32_t itemNumber{};
  AssemblyPartIdentity identity{AssemblyPartIdentity::Unresolved};
  size_t visibleCount{};
  std::vector<AssemblyPartOccurrence> occurrences;
};

struct AssemblyPartBucket {
  size_t row{};
  // Indices into that flat row's occurrences, scoped to this immediate parent.
  std::vector<size_t> occurrences;
  size_t visibleCount{};
};

struct AssemblyPartBranch {
  // SceneGraph::kInvalidNode identifies the top-level bucket for root parts.
  uint32_t graphNode{};
  std::string name;
  std::string path;
  std::vector<size_t> children;
  std::vector<AssemblyPartBucket> parts;
  size_t totalCount{};
  size_t visibleCount{};
};

struct AssemblyPartsList {
  std::vector<AssemblyPartRow> rows;
  std::vector<AssemblyPartBranch> branches;
  std::vector<size_t> rootBranches;
  // Includes historical items even when their rows are absent from the active scene.
  AssemblyPartItemNumbers itemNumbers;
  // Authored owners and draw nodes with an unambiguous flat row.
  std::unordered_map<uint32_t, size_t> rowByGraphNode;
};

// One logical active occurrence per authored mesh node or instancing instance.
// Hidden occurrences count toward quantity; visibility follows the current scene graph.
[[nodiscard]] AssemblyPartsList BuildAssemblyPartsList(const scene::SceneGraph& graph, const tinygltf::Model& source,
    const AssemblyPartMappings& meshMappings = {}, const AssemblyPartItemNumbers& previousNumbers = {});

// One record per flat part, with qualified assembly paths and authored occurrence references.
[[nodiscard]] std::string AssemblyPartsListCsv(const AssemblyPartsList& parts);

} // namespace container::renderer
