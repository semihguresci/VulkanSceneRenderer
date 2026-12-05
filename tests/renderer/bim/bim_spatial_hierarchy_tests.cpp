#include "Container/renderer/bim/BimSpatialHierarchy.h"

#include "Container/geometry/DotBimLoader.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <string_view>

namespace {
using container::geometry::dotbim::SemanticProduct;
using container::geometry::dotbim::SemanticRelationship;
using container::geometry::dotbim::SemanticRelationshipKind;
using container::renderer::BimHierarchyOccurrence;
using container::renderer::BimSpatialHierarchy;
using container::renderer::BimSpatialHierarchyRows;

TEST(BimSpatialHierarchyTests,
     AuthoredBranchesRetainOrderAndOccurrenceSelection) {
  using enum SemanticRelationshipKind;
  const std::array products{
      SemanticProduct{
          .sourceId = "#1", .type = "IFCPROJECT", .name = "Project"},
      SemanticProduct{.sourceId = "#2", .type = "IFCSITE", .name = "Site"},
      SemanticProduct{
          .sourceId = "#3", .type = "IFCBUILDING", .name = "Building"},
      SemanticProduct{.sourceId = "#4",
                      .type = "IFCBUILDINGSTOREY",
                      .name = "Ground floor"},
      SemanticProduct{
          .sourceId = "#5", .type = "IFCSPACE", .name = "Electrical room"},
      SemanticProduct{
          .sourceId = "#6", .type = "IFCFLOWTERMINAL", .name = "Recessed lamp"},
      SemanticProduct{
          .sourceId = "#7", .type = "IFCFLOWTERMINAL", .name = "Equipment"},
      SemanticProduct{.sourceId = "#8", .type = "IFCSPACE", .name = "Hall"}};
  const std::array relations{SemanticRelationship{"#1", "#2", Aggregates},
                             SemanticRelationship{"#2", "#3", Aggregates},
                             SemanticRelationship{"#3", "#4", Aggregates},
                             SemanticRelationship{"#4", "#8", Aggregates},
                             SemanticRelationship{"#4", "#5", Aggregates},
                             SemanticRelationship{"#5", "#6", Contains},
                             SemanticRelationship{"#5", "#7", Contains},
                             SemanticRelationship{"#8", "#6", SpaceBoundary}};
  const std::array draws{
      BimHierarchyOccurrence{91, "#6", "Lamp body", "IFCFLOWTERMINAL", "#4",
                             "Ground floor"},
      BimHierarchyOccurrence{12, "#6", "Lamp fittings", "IFCFLOWTERMINAL", "#4",
                             "Ground floor"}};

  BimSpatialHierarchy tree;
  tree.build(products, relations, draws);
  const auto nodes = tree.nodes();
  ASSERT_EQ(nodes.size(), products.size());
  ASSERT_EQ(tree.roots().size(), 1u);
  EXPECT_EQ(nodes[tree.roots().front()].sourceId, "#1");
  const auto lamp = tree.nodeForObject(91);
  ASSERT_NE(lamp, BimSpatialHierarchy::kInvalid);
  EXPECT_EQ(tree.nodeForObject(12), lamp);
  EXPECT_EQ(nodes[lamp].objectIndex, 91u);
  EXPECT_EQ(nodes[lamp].label, "Recessed lamp");
  const auto room = nodes[lamp].parent;
  EXPECT_EQ(nodes[room].sourceId, "#5");
  ASSERT_EQ(nodes[room].children.size(), 2u);
  EXPECT_EQ(nodes[nodes[room].children.back()].objectIndex,
            BimSpatialHierarchy::kInvalid);
  const auto level = nodes[room].parent;
  ASSERT_EQ(nodes[level].children.size(), 2u);
  EXPECT_EQ(nodes[nodes[level].children.front()].sourceId, "#8");

  BimSpatialHierarchyRows rows;
  rows.refresh(&tree, 1, {});
  ASSERT_EQ(rows.rows().size(), 4u);
  EXPECT_EQ(rows.rows().back().nodeIndex, level);
  rows.reveal(lamp);
  rows.refresh(&tree, 1, {});
  ASSERT_EQ(rows.rows().size(), 8u);
  EXPECT_EQ(rows.rows()[6].nodeIndex, lamp);
  EXPECT_EQ(rows.rows()[6].depth, 5u);

  rows.setExpanded(level, false);
  rows.refresh(&tree, 1, "RECESSED");
  ASSERT_EQ(rows.rows().size(), 6u);
  EXPECT_EQ(rows.rows().back().nodeIndex, lamp);
  rows.refresh(&tree, 1, {});
  EXPECT_EQ(rows.rows().size(), 4u);
}

TEST(BimSpatialHierarchyTests,
     ScopedOccurrencesAndAmbiguousParentsStayIndependent) {
  using enum SemanticRelationshipKind;
  const std::array products{
      SemanticProduct{
          .sourceId = "ifc:1:a#1", .type = "IFCPROJECT", .name = "Project A"},
      SemanticProduct{.sourceId = "ifc:1:a#27",
                      .guid = "duplicate",
                      .type = "IFCFLOWTERMINAL"},
      SemanticProduct{
          .sourceId = "ifc:1:b#1", .type = "IFCPROJECT", .name = "Project B"},
      SemanticProduct{.sourceId = "ifc:1:b#27",
                      .guid = "duplicate",
                      .type = "IFCFLOWTERMINAL"},
      SemanticProduct{.sourceId = "ifc:1:b#28", .type = "IFCFLOWTERMINAL"},
      SemanticProduct{.sourceId = "ifc:1:b#29", .type = "IFCFLOWTERMINAL"},
      SemanticProduct{.sourceId = "ifc:1:b#30", .type = "IFCFLOWTERMINAL"}};
  const std::array relations{
      SemanticRelationship{"ifc:1:a#1", "ifc:1:a#27", Contains},
      SemanticRelationship{"ifc:1:b#1", "ifc:1:b#27", Contains},
      SemanticRelationship{"ifc:1:a#1", "ifc:1:b#27", Contains},
      SemanticRelationship{"ifc:1:b#28", "ifc:1:b#29", Aggregates},
      SemanticRelationship{"ifc:1:b#29", "ifc:1:b#28", Nests},
      SemanticRelationship{"ifc:1:b#29", "ifc:1:b#30", Child},
      SemanticRelationship{"ifc:1:b#1", "ifc:1:b#30", Contains}};
  const std::array draws{
      BimHierarchyOccurrence{1, "ifc:1:a#27", "Lamp", {}, {}, {}},
      BimHierarchyOccurrence{2, "ifc:1:b#27", "Lamp", {}, {}, {}}};

  BimSpatialHierarchy tree;
  tree.build(products, relations, draws);
  const auto nodes = tree.nodes();
  ASSERT_EQ(tree.roots().size(), 2u);
  EXPECT_EQ(nodes[tree.roots()[0]].label, "a");
  EXPECT_EQ(nodes[tree.roots()[1]].label, "b");
  ASSERT_NE(tree.nodeForObject(1), tree.nodeForObject(2));
  for (const auto index : {1u, 2u}) {
    const auto node = tree.nodeForObject(index);
    ASSERT_NE(node, BimSpatialHierarchy::kInvalid);
    EXPECT_EQ(nodes[node].objectIndex, index);
    EXPECT_EQ(nodes[nodes[node].parent].label,
              index == 1 ? "Project A" : "Project B");
  }
  const auto unassigned =
      std::ranges::find(nodes, "Unassigned", &BimSpatialHierarchy::Node::label);
  ASSERT_NE(unassigned, nodes.end());
  EXPECT_EQ(unassigned->children.size(), 3u);
  EXPECT_EQ(unassigned->parent, tree.roots()[1]);
}

TEST(BimSpatialHierarchyTests,
     FallbackStoreysKeepDistinctIdsAndResetOnReplacement) {
  const std::array draws{
      BimHierarchyOccurrence{1, "one", "First", "IfcWall", "level-a", "Ground"},
      BimHierarchyOccurrence{2, "two", "Second", "IfcWall", "level-b",
                             "Ground"},
      BimHierarchyOccurrence{3, "three", "Third", "IfcWall", {}, {}}};
  BimSpatialHierarchy tree;
  tree.build({}, {}, draws);
  ASSERT_EQ(tree.roots().size(), 3u);
  EXPECT_NE(tree.nodes()[tree.nodeForObject(1)].parent,
            tree.nodes()[tree.nodeForObject(2)].parent);

  BimSpatialHierarchyRows rows;
  rows.refresh(&tree, 10, {});
  ASSERT_EQ(rows.rows().size(), 3u);
  rows.reveal(tree.nodeForObject(2));
  rows.refresh(&tree, 10, {});
  EXPECT_EQ(rows.rows().size(), 4u);

  tree.build({}, {}, draws);
  rows.refresh(&tree, 11, {});
  EXPECT_EQ(rows.rows().size(), 3u);
  rows.refresh(nullptr, 0, {});
  EXPECT_TRUE(rows.rows().empty());
}
} // namespace
