#include "Container/renderer/scene/AssemblyPartsList.h"

#include "Container/utility/GltfSceneInstancing.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string_view>

namespace container::renderer {
namespace {

tinygltf::Value extras(const char* key, const char* value) {
  return tinygltf::Value(tinygltf::Value::Object{{key, tinygltf::Value(std::string(value))}});
}

tinygltf::Model assemblySource() {
  tinygltf::Model source;
  source.meshes.resize(2);
  source.meshes[0].primitives.resize(2);
  source.meshes[0].extras = extras("partId", "M6");
  source.meshes[1].primitives.resize(1);
  source.meshes[1].extras = extras("partId", "Mesh default");
  source.nodes.resize(11);
  source.nodes[0].name = "Machine";
  source.nodes[0].children = {1, 2};
  for (int branch : {1, 2}) {
    source.nodes[branch].name = "Module, \"pair\"";
    for (int slot = 0; slot < 3; ++slot) {
      const int index = 3 * branch + slot;
      source.nodes[branch].children.push_back(index);
      source.nodes[index].mesh = 0;
      source.nodes[index].name = "Fastener";
    }
  }
  source.nodes[5].extensions["KHR_node_visibility"] = tinygltf::Value(
      tinygltf::Value::Object{{"visible", tinygltf::Value(false)}});
  source.extensionsUsed = {"KHR_node_visibility"};
  source.nodes[9].name = "Fastener";
  source.nodes[9].mesh = 1;
  source.nodes[9].extras = extras("partNumber", "A-unique");
  source.nodes[10].name = "Fastener";
  source.nodes[10].mesh = 0;
  source.scenes.resize(2);
  source.scenes[0].nodes = {0, 9};
  source.scenes[1].nodes = {10};
  source.defaultScene = 0;
  return source;
}

uint32_t authoredGraphNode(const scene::SceneGraph& graph, int sourceNode) {
  for (uint32_t index = 0; index < graph.nodeCount(); ++index) {
    const auto* node = graph.getNode(index);
    if (node && node->sourceNodeIndex == sourceNode) return index;
  }
  throw std::invalid_argument("test source node is unavailable");
}

const AssemblyPartBranch& branchAt(const AssemblyPartsList& result, uint32_t graphNode) {
  const auto branch = std::ranges::find(result.branches, graphNode, &AssemblyPartBranch::graphNode);
  if (branch == result.branches.end()) throw std::invalid_argument("test assembly branch is missing");
  return *branch;
}

TEST(AssemblyPartsListTest, CountsAuthoredOccurrencesAndKeepsHierarchyAndPickLookup) {
  const auto source = assemblySource();
  auto graph = scene::BuildGltfSceneHierarchy(source, {}, std::array{0u, 0u, 0u}, glm::mat4(1.0f), {},
                                              scene::GltfHierarchyScope::CompleteAsset);
  graph.setActiveRoots(std::array{authoredGraphNode(graph, 0), authoredGraphNode(graph, 9)});
  const auto catalog = BuildAssemblyPartsList(graph, source);
  ASSERT_EQ(catalog.rows.size(), 2u);
  const auto& special = catalog.rows[0];
  const auto& repeated = catalog.rows[1];
  EXPECT_EQ(special.partId, "A-unique");
  EXPECT_EQ(special.occurrences.size(), 1u);
  EXPECT_EQ(repeated.key, "part:M6");
  EXPECT_EQ(repeated.name, special.name);
  EXPECT_EQ(repeated.occurrences.size(), 6u);
  EXPECT_EQ(repeated.visibleCount, 5u);
  EXPECT_EQ(repeated.identity, AssemblyPartIdentity::Declared);
  for (const auto& occurrence : repeated.occurrences) {
    EXPECT_EQ(catalog.rowByGraphNode.at(occurrence.graphNode), 1u);
    ASSERT_EQ(occurrence.drawNodes.size(), 2u);
    EXPECT_EQ(catalog.rowByGraphNode.at(occurrence.drawNodes[0]), 1u);
    EXPECT_EQ(catalog.rowByGraphNode.at(occurrence.drawNodes[1]), 1u);
  }
  EXPECT_FALSE(catalog.rowByGraphNode.contains(authoredGraphNode(graph, 10)));

  const auto& root = branchAt(catalog, authoredGraphNode(graph, 0));
  ASSERT_EQ(catalog.rootBranches.size(), 2u);
  ASSERT_EQ(root.children.size(), 2u);
  EXPECT_TRUE(root.parts.empty());
  EXPECT_EQ(root.totalCount, 6u);
  EXPECT_EQ(root.visibleCount, 5u);
  const auto& top = branchAt(catalog, scene::SceneGraph::kInvalidNode);
  EXPECT_TRUE(top.children.empty());
  EXPECT_EQ(top.totalCount, 1u);
  const auto& left = catalog.branches[root.children[0]];
  const auto& right = catalog.branches[root.children[1]];
  ASSERT_EQ(left.parts.size(), 1u);
  ASSERT_EQ(right.parts.size(), 1u);
  EXPECT_EQ(left.name, right.name);
  EXPECT_NE(left.path, right.path);
  EXPECT_EQ(left.parts.front().row, 1u);
  EXPECT_EQ(right.parts.front().row, 1u);
  EXPECT_EQ(left.parts.front().occurrences, (std::vector<size_t>{0, 1, 2}));
  EXPECT_EQ(right.parts.front().occurrences, (std::vector<size_t>{3, 4, 5}));
  EXPECT_EQ(left.totalCount, 3u);
  EXPECT_EQ(left.visibleCount, 2u);
  EXPECT_EQ(right.totalCount, 3u);
  EXPECT_EQ(right.visibleCount, 3u);

  const auto csv = AssemblyPartsListCsv(catalog);
  EXPECT_NE(csv.find("2,\"M6\",6,5,\"Fastener\",Declared,"), std::string::npos);
  EXPECT_NE(csv.find("Module, \"\"pair\"\""), std::string::npos);
  EXPECT_NE(csv.find("node:3; node:4; node:5; node:6; node:7; node:8"), std::string::npos);
  EXPECT_EQ(std::ranges::count(csv, '\n'), 3);
}

TEST(AssemblyPartsListTest, PreservesNumbersAcrossReorderAndMappingWithoutMergingUnknownParts) {
  auto source = assemblySource();
  source.meshes[0].extras = {};
  const auto graph = scene::BuildGltfSceneHierarchy(source, {}, std::array{0u, 0u, 0u});
  const AssemblyPartItemNumbers previous{{"part:Historic", 23}, {"part:A-unique", 7}};
  const auto unassigned = BuildAssemblyPartsList(graph, source, {}, previous);
  ASSERT_EQ(unassigned.rows.size(), 7u);
  EXPECT_EQ(unassigned.rows.front().itemNumber, 7u);
  EXPECT_EQ(unassigned.rows[1].identity, AssemblyPartIdentity::Unresolved);
  EXPECT_NE(unassigned.rows[1].key, unassigned.rows[2].key);
  EXPECT_EQ(unassigned.rows[1].occurrences.size(), 1u);
  EXPECT_EQ(unassigned.itemNumbers.at("part:Historic"), 23u);

  std::ranges::reverse(source.nodes[0].children);
  std::ranges::reverse(source.scenes[0].nodes);
  const auto reorderedGraph = scene::BuildGltfSceneHierarchy(source, {}, std::array{0u, 0u, 0u});
  const auto reordered = BuildAssemblyPartsList(reorderedGraph, source, {}, unassigned.itemNumbers);
  EXPECT_EQ(reordered.itemNumbers, unassigned.itemNumbers);
  const auto mapped = BuildAssemblyPartsList(reorderedGraph, source, {{0, "  M6  "}, {1, "Ignore mapping"}},
                                             reordered.itemNumbers);
  ASSERT_EQ(mapped.rows.size(), 2u);
  EXPECT_EQ(mapped.rows.front().partId, "A-unique");
  EXPECT_EQ(mapped.rows.front().itemNumber, 7u);
  EXPECT_EQ(mapped.rows.back().partId, "M6");
  EXPECT_EQ(mapped.rows.back().identity, AssemblyPartIdentity::Mapped);
  EXPECT_EQ(mapped.rows.back().occurrences.size(), 6u);
  EXPECT_EQ(mapped.rows.back().itemNumber, 30u);
  EXPECT_EQ(mapped.itemNumbers.at(unassigned.rows[1].key), unassigned.rows[1].itemNumber);
  EXPECT_THROW((void)BuildAssemblyPartsList(graph, source, {}, {{"part:a", 1}, {"part:b", 1}}), std::invalid_argument);
}

TEST(AssemblyPartsListTest, CountsEachGpuInstanceOnceAcrossAllOfItsPrimitives) {
  tinygltf::Model source;
  source.nodes.resize(1);
  source.nodes.front().name = "Instanced fasteners";
  source.nodes.front().mesh = 0;
  source.nodes.front().extensions["EXT_mesh_gpu_instancing"] = tinygltf::Value(tinygltf::Value::Object{});
  source.extensionsUsed = {"EXT_mesh_gpu_instancing"};
  source.meshes.resize(1);
  source.meshes.front().primitives.resize(2);
  geometry::gltf::GltfInstancingData instancing;
  instancing.nodes.push_back({.sourceNode = 0, .sourceMesh = 0, .primitiveCount = 2,
                              .localMatrices = {glm::mat4(1.0f), glm::mat4(1.0f)}});
  auto graph = scene::BuildGltfSceneHierarchy(source, instancing, std::array{0u, 0u});
  ASSERT_EQ(graph.renderableNodes().size(), 4u);
  for (const auto index : graph.renderableNodes())
    if (graph.getNode(index)->sourceInstanceIndex == 1) graph.setVisible(index, false);

  const auto unassigned = BuildAssemblyPartsList(graph, source);
  const auto owner = authoredGraphNode(graph, 0);
  ASSERT_EQ(unassigned.rows.size(), 2u);
  EXPECT_FALSE(unassigned.rowByGraphNode.contains(owner));
  EXPECT_EQ(unassigned.rows[0].occurrences.front().sourceInstance, 0u);
  EXPECT_EQ(unassigned.rows[1].occurrences.front().sourceInstance, 1u);
  const auto mapped = BuildAssemblyPartsList(graph, source, {{0u, "INSTANCES"}});
  ASSERT_EQ(mapped.rows.size(), 1u);
  const auto& row = mapped.rows.front();
  EXPECT_EQ(row.occurrences.size(), 2u);
  EXPECT_EQ(row.visibleCount, 1u);
  EXPECT_EQ(mapped.rowByGraphNode.at(owner), 0u);
  for (const auto& occurrence : row.occurrences) {
    EXPECT_EQ(occurrence.drawNodes.size(), 2u);
    EXPECT_NE(occurrence.graphNode, owner);
  }
  EXPECT_EQ(branchAt(mapped, owner).totalCount, 2u);
  EXPECT_NE(AssemblyPartsListCsv(mapped).find("node:0/instance:0; node:0/instance:1"), std::string::npos);
}

} // namespace
} // namespace container::renderer
