#include "Container/renderer/bim/BimRelationshipGraph.h"

#include "Container/geometry/DotBimLoader.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimDerivedCache.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using container::geometry::dotbim::ElementRelationship;
using container::renderer::BimElementMetadata;
using container::renderer::BimElementProperty;
using container::renderer::BimRelationshipEdge;
using container::renderer::BimRelationshipGraph;
using container::renderer::BimRelationshipKind;
using container::renderer::BimRelationshipNode;

[[nodiscard]] BimElementMetadata makeElement(uint32_t objectIndex,
                                             std::string_view guid,
                                             std::string_view sourceId,
                                             std::string_view ifcClass,
                                             std::string_view displayName) {
  BimElementMetadata metadata{};
  metadata.objectIndex = objectIndex;
  metadata.guid = std::string(guid);
  metadata.sourceId = std::string(sourceId);
  metadata.type = std::string(ifcClass);
  metadata.displayName = std::string(displayName);
  return metadata;
}

[[nodiscard]] bool hasEdge(const std::vector<BimRelationshipEdge> &edges,
                           BimRelationshipKind kind) {
  return std::ranges::any_of(edges, [kind](const BimRelationshipEdge &edge) {
    return edge.kind == kind;
  });
}

[[nodiscard]] bool hasSearchHit(const BimRelationshipGraph &graph,
                                std::string_view query,
                                uint32_t objectIndex,
                                std::string_view reason) {
  const auto hits = graph.search(query);
  return std::ranges::any_of(hits, [&](const auto &hit) {
    return hit.objectIndex == objectIndex && hit.reason == reason;
  });
}

TEST(BimRelationshipGraphTests, BuildsSpatialContainmentAndPropertySets) {
  std::vector<BimElementMetadata> metadata;
  metadata.push_back(makeElement(0u, "building-guid", "building-1",
                                 "IfcBuilding", "HQ Building"));
  metadata.push_back(
      makeElement(1u, "storey-guid", "storey-1", "IfcBuildingStorey",
                  "Level 01"));
  BimElementMetadata wall =
      makeElement(2u, "wall-guid", "wall-1", "IfcWall", "Rated Wall");
  wall.objectType = "Basic Wall";
  wall.storeyName = "Level 01";
  wall.storeyId = "storey-1";
  wall.materialName = "Concrete";
  wall.properties.push_back(BimElementProperty{.set = "Pset_WallCommon",
                                               .name = "FireRating",
                                               .value = "2HR",
                                               .category = "IfcPropertySet"});
  metadata.push_back(std::move(wall));

  std::vector<ElementRelationship> relationships;
  relationships.push_back(ElementRelationship{.fromGuid = "building-guid",
                                              .toGuid = "storey-guid",
                                              .kind = "spatial",
                                              .label = "contains"});
  relationships.push_back(ElementRelationship{.fromGuid = "storey-guid",
                                              .toGuid = "wall-guid",
                                              .kind = "spatial",
                                              .label = "contains"});

  BimRelationshipGraph graph;
  graph.build(metadata, relationships);

  EXPECT_GE(graph.nodes().size(), metadata.size() + 3u);
  EXPECT_TRUE(hasEdge(graph.edgesForObject(2u),
                      BimRelationshipKind::SpatialParent));
  EXPECT_TRUE(hasEdge(graph.edgesForObject(2u),
                      BimRelationshipKind::MaterialAssignment));
  EXPECT_TRUE(
      hasEdge(graph.edgesForObject(2u), BimRelationshipKind::TypeDefinition));
  EXPECT_TRUE(
      hasEdge(graph.edgesForObject(2u), BimRelationshipKind::PropertySet));

  const auto parents = graph.parentsForObject(2u);
  EXPECT_NE(std::ranges::find_if(parents,
                                 [](const auto &node) {
                                   return node.label == "Level 01";
                                 }),
            parents.end());

  const auto children = graph.childrenForObject(0u);
  EXPECT_NE(std::ranges::find_if(children,
                                 [](const auto &node) {
                                   return node.label == "Level 01";
                                 }),
            children.end());

  const auto propertySets = graph.propertySetsForObject(2u);
  ASSERT_EQ(propertySets.size(), 1u);
  EXPECT_EQ(propertySets[0].set, "Pset_WallCommon");
  ASSERT_EQ(propertySets[0].properties.size(), 1u);
  EXPECT_EQ(propertySets[0].properties[0].name, "FireRating");
  EXPECT_EQ(propertySets[0].properties[0].value, "2HR");
}

TEST(BimRelationshipGraphTests, FederatedParentsStayWithTheirSource) {
  std::vector<BimElementMetadata> metadata{
      makeElement(0u, "storey-guid", "ifc:4:arch#4", "IfcBuildingStorey", "Level 01"),
      makeElement(1u, "wall-guid", "ifc:4:arch#8", "IfcWall", "Architecture wall"),
      makeElement(2u, "wall-guid", "ifc:4:stru#8", "IfcWall", "Structure wall"),
  };
  metadata[1].storeyName = metadata[2].storeyName = "Level 01";
  metadata[1].storeyId = "ifc:4:arch#4";
  metadata[2].storeyId = "ifc:4:stru#4";
  const std::vector<ElementRelationship> relationships{{.fromGuid = "storey-guid",
      .fromSourceId = "ifc:4:arch#4", .toGuid = "wall-guid", .toSourceId = "ifc:4:arch#8",
      .kind = "spatial", .label = "contains"}};

  BimRelationshipGraph graph;
  graph.build(metadata, relationships);

  const auto archParents = graph.parentsForObject(1u);
  EXPECT_TRUE(std::ranges::any_of(archParents, [](const auto& node) {
    return node.ifcClass == "IfcBuildingStorey" && node.sourceId == "ifc:4:arch#4";
  }));
  const auto structuralParents = graph.parentsForObject(2u);
  EXPECT_EQ(std::ranges::count_if(structuralParents, [](const auto& node) {
    return node.ifcClass == "IfcBuildingStorey";
  }), 1);
  EXPECT_TRUE(std::ranges::any_of(structuralParents, [](const auto& node) {
    return node.ifcClass == "IfcBuildingStorey" && node.sourceId == "ifc:4:stru#4";
  }));
}

TEST(BimRelationshipGraphTests, FindsSystemsZonesAndClassificationsByGuid) {
  std::vector<BimElementMetadata> metadata;
  metadata.push_back(
      makeElement(0u, "wall-guid", "wall-1", "IfcWall", "Rated Wall"));

  std::vector<ElementRelationship> relationships;
  relationships.push_back(ElementRelationship{.fromGuid = "wall-guid",
                                              .toGuid = "system-guid",
                                              .toSourceId = "system-1",
                                              .kind = "system",
                                              .label = "Supply Air"});
  relationships.push_back(ElementRelationship{.fromSourceId = "wall-1",
                                              .toGuid = "zone-guid",
                                              .toSourceId = "zone-1",
                                              .kind = "zone",
                                              .label = "Smoke Zone"});
  relationships.push_back(ElementRelationship{.fromGuid = "wall-guid",
                                              .toSourceId = "OmniClass 23-11",
                                              .kind = "classification",
                                              .label = "OmniClass"});

  BimRelationshipGraph graph;
  graph.build(metadata, relationships);

  const auto edges = graph.edgesForObject(0u);
  EXPECT_TRUE(hasEdge(edges, BimRelationshipKind::SystemAssignment));
  EXPECT_TRUE(hasEdge(edges, BimRelationshipKind::ZoneAssignment));
  EXPECT_TRUE(hasEdge(edges, BimRelationshipKind::Classification));

  EXPECT_TRUE(hasSearchHit(graph, "Supply Air", 0u, "relationship"));
  EXPECT_TRUE(hasSearchHit(graph, "Smoke Zone", 0u, "relationship"));
  EXPECT_TRUE(hasSearchHit(graph, "OmniClass", 0u, "relationship"));
}

TEST(BimRelationshipGraphTests, ReusesRealStoreyNodeForInferredSpatialParent) {
  std::vector<BimElementMetadata> metadata;
  metadata.push_back(
      makeElement(1u, "storey-guid", "storey-1", "IfcBuildingStorey",
                  "Level 01"));
  BimElementMetadata wall =
      makeElement(2u, "wall-guid", "wall-1", "IfcWall", "Rated Wall");
  wall.storeyName = "Level 01";
  wall.storeyId = "storey-1";
  metadata.push_back(std::move(wall));

  BimRelationshipGraph graph;
  graph.build(metadata, {});

  const auto children = graph.childrenForObject(1u);
  EXPECT_NE(std::ranges::find_if(children,
                                 [](const auto &node) {
                                   return node.objectIndex == 2u;
                                 }),
            children.end());

  const auto nodes = graph.nodes();
  const auto storeyIdentityCount =
      std::ranges::count_if(nodes, [](const auto &node) {
        return node.sourceId == "storey-1";
      });
  EXPECT_EQ(storeyIdentityCount, 1);
}

TEST(BimRelationshipGraphTests, ResolvesSharedLabelsByCompatibleClass) {
  std::vector<BimElementMetadata> metadata{
      makeElement(30u, "wall", "", "IfcWall", "Shared label"),
      makeElement(20u, "first-type", "", "IfcWallTYPE", "Shared label"),
      makeElement(10u, "second-type", "", "IfcSlabType", "Shared label"),
      makeElement(40u, "storey", "", "IfcBuildingStorey", "Shared label"),
      makeElement(50u, "first-child", "", "IfcWall", "Wall A"),
      makeElement(60u, "second-child", "", "IfcWall", "Wall B"),
  };
  for (auto &child : std::span(metadata).subspan(4)) {
    child.objectType = "Shared label";
    child.storeyName = "Shared label";
    child.materialName = "Shared label";
  }

  BimRelationshipGraph graph;
  graph.build(metadata);

  for (const uint32_t child : {50u, 60u}) {
    const auto parents = graph.parentsForObject(child);
    ASSERT_EQ(parents.size(), 3u);
    EXPECT_EQ(parents[0].objectIndex, 40u);
    EXPECT_EQ(parents[1].ifcClass, "IfcMaterial");
    EXPECT_TRUE(parents[1].guid.empty());
    EXPECT_EQ(parents[2].objectIndex, 20u);
  }
  EXPECT_EQ(std::ranges::count(graph.nodes(), std::string_view("IfcMaterial"),
                               &BimRelationshipNode::ifcClass),
            1);

  metadata[0].type = "IfcWallType";
  graph.build(metadata);
  const auto parents = graph.parentsForObject(60u);
  ASSERT_EQ(parents.size(), 3u);
  EXPECT_EQ(parents[2].objectIndex, 30u);
}

TEST(BimRelationshipGraphTests, StoreyIdentityTakesPrecedenceOverSharedLabel) {
  std::vector<BimElementMetadata> metadata{
      makeElement(1u, "first", "storey-1", "IfcBuildingStorey", "Same level"),
      makeElement(2u, "second", "storey-2", "IfcBuildingStorey", "Same level"),
      makeElement(3u, "first-child", "", "IfcWall", "Wall A"),
      makeElement(4u, "second-child", "", "IfcWall", "Wall B"),
      makeElement(5u, "third-child", "", "IfcWall", "Wall C"),
  };
  metadata[2].storeyName = "Same level";
  metadata[2].storeyId = "storey-2";
  metadata[3].storeyName = "Same level";
  metadata[4].storeyName = "Same level";
  metadata[4].storeyId = "storey-2";

  BimRelationshipGraph graph;
  graph.build(metadata);

  const auto firstChildren = graph.childrenForObject(1u);
  ASSERT_EQ(firstChildren.size(), 1u);
  EXPECT_EQ(firstChildren[0].objectIndex, 4u);
  const auto secondChildren = graph.childrenForObject(2u);
  ASSERT_EQ(secondChildren.size(), 2u);
  EXPECT_EQ(secondChildren[0].objectIndex, 3u);
  EXPECT_EQ(secondChildren[1].objectIndex, 5u);
}

TEST(BimRelationshipGraphTests,
     ExplicitRelationshipsAttachToDuplicateProductIdentities) {
  std::vector<BimElementMetadata> metadata;
  metadata.push_back(
      makeElement(10u, "wall-guid", "wall-1", "IfcWall", "Wall draw A"));
  metadata.push_back(
      makeElement(11u, "wall-guid", "wall-1", "IfcWall", "Wall draw B"));

  std::vector<ElementRelationship> relationships;
  relationships.push_back(ElementRelationship{.fromGuid = "system-guid",
                                              .fromSourceId = "system-1",
                                              .toGuid = "wall-guid",
                                              .toSourceId = "wall-1",
                                              .kind = "system",
                                              .label = "Supply Air"});

  BimRelationshipGraph graph;
  graph.build(metadata, relationships);

  EXPECT_TRUE(hasEdge(graph.edgesForObject(10u),
                      BimRelationshipKind::SystemAssignment));
  EXPECT_TRUE(hasEdge(graph.edgesForObject(11u),
                      BimRelationshipKind::SystemAssignment));
  EXPECT_TRUE(hasSearchHit(graph, "Supply Air", 10u, "relationship"));
  EXPECT_TRUE(hasSearchHit(graph, "Supply Air", 11u, "relationship"));
}

TEST(BimRelationshipGraphTests, ExplicitRelationshipsMergeIdentitiesInNodeOrder) {
  const std::vector<BimElementMetadata> metadata{
      makeElement(42u, "other-guid", "shared-source", "IfcWall", "Wall A"),
      makeElement(13u, "shared-guid", "shared-source", "IfcWall", "Wall B"),
      makeElement(2u, "shared-guid", "other-source", "IfcWall", "Wall C"),
      makeElement(0u, "other-guid", "other-source", "IfcWall", "Wall D"),
  };
  const ElementRelationship relationship{.fromGuid = "system-guid",
                                         .toGuid = "shared-guid",
                                         .toSourceId = "shared-source",
                                         .kind = "system",
                                         .label = "Mechanical Circuit"};
  const std::array relationships{relationship, relationship};
  BimRelationshipGraph graph;
  graph.build(metadata, relationships);

  std::vector<uint32_t> linkedObjects;
  for (const auto &edge : graph.edges()) {
    if (edge.kind == BimRelationshipKind::SystemAssignment) {
      linkedObjects.push_back(graph.nodes()[edge.to].objectIndex);
    }
  }
  EXPECT_EQ(linkedObjects, (std::vector<uint32_t>{42u, 13u, 2u}));

  std::vector<uint32_t> searchObjects;
  for (const auto &hit : graph.search("Mechanical Circuit")) {
    EXPECT_EQ(hit.reason, "relationship");
    searchObjects.push_back(hit.objectIndex);
  }
  EXPECT_EQ(searchObjects,
            (std::vector<uint32_t>{42u, 13u, 2u, 42u, 13u, 2u}));
}

TEST(BimRelationshipGraphTests,
     SearchMatchesPropertySetNameValueAndElementName) {
  BimElementMetadata wall =
      makeElement(4u, "wall-guid", "wall-1", "IfcWall", "Lobby Wall");
  wall.properties.push_back(BimElementProperty{.set = "Pset_WallCommon",
                                               .name = "FireRating",
                                               .value = "2HR",
                                               .category = "IfcPropertySet"});

  BimRelationshipGraph graph;
  graph.build(std::vector<BimElementMetadata>{wall}, {});

  EXPECT_TRUE(hasSearchHit(graph, "Lobby", 4u, "element name"));
  EXPECT_TRUE(hasSearchHit(graph, "wall-guid", 4u, "guid"));
  EXPECT_TRUE(hasSearchHit(graph, "wall-1", 4u, "source id"));
  EXPECT_TRUE(hasSearchHit(graph, "IfcWall", 4u, "IFC class"));
  EXPECT_TRUE(hasSearchHit(graph, "Pset_WallCommon", 4u, "property set"));
  EXPECT_TRUE(hasSearchHit(graph, "FireRating", 4u, "property name"));
  EXPECT_TRUE(hasSearchHit(graph, "2HR", 4u, "property value"));
}

TEST(BimRelationshipGraphTests,
     LargeSharedGroupsRetainDistinctEdgesAndRebuild) {
  constexpr uint32_t count = 20000;
  std::vector<BimElementMetadata> metadata;
  metadata.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    auto element = makeElement(i, "shared-product", "shared-source", "IfcWall",
                               "Repeated wall");
    element.storeyName = "Level 01";
    element.materialName = "Concrete";
    element.properties.push_back({.set = "Repeated property set",
                                  .name = "LoadBearing",
                                  .value = "true"});
    metadata.push_back(std::move(element));
  }
  std::vector<ElementRelationship> relationships{{.fromGuid = "system-guid",
                                                  .toGuid = "shared-product",
                                                  .kind = "system",
                                                  .label = "Supply"},
                                                 {.fromGuid = "system-guid",
                                                  .toGuid = "shared-product",
                                                  .kind = "system",
                                                  .label = "Supply"},
                                                 {.fromGuid = "system-guid",
                                                  .toGuid = "shared-product",
                                                  .kind = "system",
                                                  .label = "Return"},
                                                 {.fromGuid = "system-guid",
                                                  .toGuid = "shared-product",
                                                  .kind = "zone",
                                                  .label = "Supply"}};
  BimRelationshipGraph graph;
  graph.build(metadata, relationships);
  EXPECT_EQ(graph.edges().size(), size_t{count} * 7);
  const auto edges = graph.edgesForObject(count - 1);
  EXPECT_EQ(edges.size(), 7u);
  EXPECT_EQ(std::ranges::count_if(
                edges,
                [](const auto &edge) {
                  return edge.kind == BimRelationshipKind::SystemAssignment &&
                         edge.label == "Supply";
                }),
            1);
  metadata.resize(1);
  graph.build(metadata, relationships);
  EXPECT_EQ(graph.edges().size(), 7u);
  graph.clear();
  EXPECT_TRUE(graph.edges().empty());
  EXPECT_TRUE(graph.nodes().empty());
}

TEST(BimRelationshipGraphTests,
     CooperativeBuildPreservesNodesEdgesPropertiesAndSearch) {
  constexpr uint32_t count = 300u;
  std::vector<BimElementMetadata> metadata;
  std::vector<ElementRelationship> relationships;
  metadata.reserve(count);
  relationships.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    auto element = makeElement(i, "wall-guid-" + std::to_string(i),
                               "wall-source-" + std::to_string(i), "IfcWall",
                               "Wall " + std::to_string(i));
    element.storeyName = "Level " + std::to_string(i % 4u);
    element.materialName = "Concrete";
    element.properties.push_back({.set = "Pset_WallCommon",
                                  .name = "FireRating",
                                  .value = "2HR",
                                  .category = "IfcPropertySet"});
    metadata.push_back(std::move(element));
    relationships.push_back({.fromGuid = "system-guid",
                              .toGuid = "wall-guid-" + std::to_string(i),
                              .toSourceId = "wall-source-" + std::to_string(i),
                              .kind = "system",
                              .label = "Supply Air"});
  }

  BimRelationshipGraph expected;
  expected.build(metadata, relationships);
  BimRelationshipGraph actual;
  size_t checkpoints = 0u;
  actual.build(metadata, relationships, [&] { ++checkpoints; });
  EXPECT_GE(checkpoints, 8u);

  ASSERT_EQ(actual.nodes().size(), expected.nodes().size());
  for (size_t i = 0; i < expected.nodes().size(); ++i) {
    SCOPED_TRACE(i);
    const auto &lhs = actual.nodes()[i];
    const auto &rhs = expected.nodes()[i];
    EXPECT_EQ(lhs.objectIndex, rhs.objectIndex);
    EXPECT_EQ(lhs.guid, rhs.guid);
    EXPECT_EQ(lhs.sourceId, rhs.sourceId);
    EXPECT_EQ(lhs.label, rhs.label);
    EXPECT_EQ(lhs.ifcClass, rhs.ifcClass);
  }
  ASSERT_EQ(actual.edges().size(), expected.edges().size());
  for (size_t i = 0; i < expected.edges().size(); ++i) {
    SCOPED_TRACE(i);
    const auto &lhs = actual.edges()[i];
    const auto &rhs = expected.edges()[i];
    EXPECT_EQ(lhs.from, rhs.from);
    EXPECT_EQ(lhs.to, rhs.to);
    EXPECT_EQ(lhs.kind, rhs.kind);
    EXPECT_EQ(lhs.label, rhs.label);
  }
  for (uint32_t i = 0; i < count; ++i) {
    SCOPED_TRACE(i);
    const auto lhs = actual.propertySetsForObject(i);
    const auto rhs = expected.propertySetsForObject(i);
    ASSERT_EQ(lhs.size(), rhs.size());
    ASSERT_EQ(lhs.size(), 1u);
    EXPECT_EQ(lhs[0].set, rhs[0].set);
    EXPECT_EQ(lhs[0].category, rhs[0].category);
    ASSERT_EQ(lhs[0].properties.size(), rhs[0].properties.size());
    ASSERT_EQ(lhs[0].properties.size(), 1u);
    EXPECT_EQ(lhs[0].properties[0].name, rhs[0].properties[0].name);
    EXPECT_EQ(lhs[0].properties[0].value, rhs[0].properties[0].value);
    EXPECT_EQ(lhs[0].properties[0].category, rhs[0].properties[0].category);
  }
  for (const std::string_view query : {"Wall", "Supply Air", "2HR"}) {
    SCOPED_TRACE(query);
    const auto lhs = actual.search(query);
    const auto rhs = expected.search(query);
    ASSERT_EQ(lhs.size(), rhs.size());
    for (size_t i = 0; i < rhs.size(); ++i) {
      EXPECT_EQ(lhs[i].objectIndex, rhs[i].objectIndex);
      EXPECT_EQ(lhs[i].matchedText, rhs[i].matchedText);
      EXPECT_EQ(lhs[i].reason, rhs[i].reason);
    }
  }
}

TEST(BimRelationshipGraphTests,
     CooperativeClearDropsIndexesPropertiesAndAllowsFreshRebuild) {
  std::vector<BimElementMetadata> metadata;
  for (uint32_t i = 0; i < 300u; ++i) {
    auto element = makeElement(i, "old-guid-" + std::to_string(i),
                               "old-source-" + std::to_string(i), "IfcWall",
                               "Old wall " + std::to_string(i));
    element.storeyName = "Old storey";
    element.properties.push_back({.set = "Old property set",
                                  .name = "Old property",
                                  .value = "Old value"});
    metadata.push_back(std::move(element));
  }
  BimRelationshipGraph graph;
  graph.build(metadata);
  ASSERT_FALSE(graph.nodes().empty());
  ASSERT_FALSE(graph.edges().empty());
  ASSERT_FALSE(graph.search("Old").empty());
  size_t checkpoints = 0u;
  graph.clear([&] { ++checkpoints; });
  EXPECT_GE(checkpoints, 6u);
  EXPECT_TRUE(graph.nodes().empty());
  EXPECT_TRUE(graph.edges().empty());
  EXPECT_TRUE(graph.search("Old").empty());
  for (uint32_t i = 0; i < 300u; ++i) {
    EXPECT_TRUE(graph.propertySetsForObject(i).empty());
    EXPECT_TRUE(graph.parentsForObject(i).empty());
    EXPECT_TRUE(graph.childrenForObject(i).empty());
  }

  auto fresh = makeElement(0u, "fresh-guid", "fresh-source", "IfcDoor",
                           "Fresh door");
  fresh.storeyName = "Fresh storey";
  const std::vector<ElementRelationship> relationships{
      {.fromGuid = "fresh-system", .toGuid = "fresh-guid", .kind = "system",
       .label = "Fresh system"}};
  graph.build(std::vector<BimElementMetadata>{fresh}, relationships);
  EXPECT_TRUE(graph.search("Old").empty());
  EXPECT_TRUE(hasSearchHit(graph, "Fresh system", 0u, "relationship"));
  EXPECT_TRUE(hasEdge(graph.edgesForObject(0u),
                      BimRelationshipKind::SystemAssignment));
  EXPECT_EQ(graph.parentsForObject(0u).size(), 3u);
  EXPECT_TRUE(graph.propertySetsForObject(0u).empty());
  EXPECT_TRUE(graph.edgesForObject(299u).empty());
}

TEST(BimRelationshipGraphTests, OwnsResolvedCompactStorageMetadata) {
  auto wall = makeElement(0u, "wall-guid", "wall-source", "IfcWall",
                           "Rated wall");
  wall.objectType = "Basic Wall";
  wall.storeyName = "Level 01";
  wall.storeyId = "storey-source";
  wall.materialName = "Concrete";
  wall.properties.push_back({.set = "Pset_WallCommon",
                             .name = "FireRating",
                             .value = "2HR",
                             .category = "IfcPropertySet"});
  container::renderer::BimMetadataStorage storage;
  storage.push_back(std::move(wall));
  storage.seal();
  BimRelationshipGraph graph;
  graph.build(storage);
  storage.clear();

  ASSERT_FALSE(graph.nodes().empty());
  EXPECT_EQ(graph.nodes().front().guid, "wall-guid");
  EXPECT_EQ(graph.nodes().front().sourceId, "wall-source");
  EXPECT_EQ(graph.nodes().front().label, "Rated wall");
  EXPECT_EQ(graph.nodes().front().ifcClass, "IfcWall");
  EXPECT_TRUE(hasSearchHit(graph, "wall-guid", 0u, "guid"));
  EXPECT_TRUE(hasSearchHit(graph, "Concrete", 0u, "material"));
  EXPECT_TRUE(hasSearchHit(graph, "2HR", 0u, "property value"));
  EXPECT_TRUE(hasEdge(graph.edgesForObject(0u),
                      BimRelationshipKind::SpatialParent));
  EXPECT_TRUE(hasEdge(graph.edgesForObject(0u),
                      BimRelationshipKind::MaterialAssignment));
  ASSERT_EQ(graph.propertySetsForObject(0u).size(), 1u);
  const auto &group = graph.propertySetsForObject(0u).front();
  EXPECT_EQ(group.set, "Pset_WallCommon");
  ASSERT_EQ(group.properties.size(), 1u);
  EXPECT_EQ(group.properties.front().name, "FireRating");
  EXPECT_EQ(group.properties.front().value, "2HR");
}

TEST(BimRelationshipGraphTests, CancelDuringPropertyIndexing) {
  auto wall = makeElement(0u, "wall-guid", "wall-source", "IfcWall", "Wall");
  wall.properties.resize(4096u, {.set = "Pset_WallCommon", .name = "FireRating",
                                 .value = "2HR", .category = "IfcPropertySet"});
  const std::array elements{std::move(wall)};
  std::stop_source cancellation;
  const auto stop = cancellation.get_token();
  BimRelationshipGraph graph;
  size_t checkpoints = 0;
  EXPECT_THROW(graph.build(elements, {}, [&] {
    // The second build checkpoint is inside the first row's properties.
    if (++checkpoints == 2u)
      cancellation.request_stop();
    container::util::checkModelImportCancellation(stop);
  }), container::util::ModelImportCancelled);
  ASSERT_EQ(graph.propertySetsForObject(0u).size(), 1u);
  const auto processed = graph.propertySetsForObject(0u).front().properties.size();
  EXPECT_GT(processed, 0u);
  EXPECT_LT(processed, elements.front().properties.size());
}

class BimPreparationTests : public testing::Test {
protected:
  void SetUp() override {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    fixture_ = std::filesystem::temp_directory_path() /
        ("container-bim-preparation-" + std::to_string(nonce) + ".bim");
    std::ofstream file(fixture_, std::ios::binary);
    file << R"json({
      "schema_version": "1.1.0",
      "meshes": [{"mesh_id": 1, "coordinates": [0,0,0, 2,0,0, 0,0,2],
                  "indices": [0,1,2]}],
      "elements": [{"mesh_id": 1, "guid": "wall-guid", "type": "IfcWall",
                     "storeyName": "Ground floor", "materialName": "Brick",
                     "properties": [{"set": "Pset_WallCommon",
                                     "name": "FireRating", "value": "2HR",
                                     "category": "pset"}]}]
    })json";
    file.close();
    ASSERT_TRUE(file);
  }

  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove(fixture_, ignored);
  }

  const std::filesystem::path &fixturePath() const { return fixture_; }

  void cancelAt(std::string_view target) const {
    const auto path = container::util::pathToUtf8(fixture_);
    std::stop_source cancellation;
    size_t observed = 0;
    EXPECT_THROW((void)container::renderer::BimManager::prepareScene(
        path, 1.0f, {}, cancellation.get_token(), [&](std::string_view stage) {
          if (stage == target) {
            ++observed;
            cancellation.request_stop();
          }
        }), container::util::ModelImportCancelled);
    EXPECT_EQ(observed, 1u);

    const auto replay = container::renderer::BimManager::prepareScene(path, 1.0f);
    ASSERT_EQ(replay.model.elements.size(), 1u);
    EXPECT_EQ(replay.model.elements.front().guid, "wall-guid");
    EXPECT_EQ(replay.floorPlanGround.indexCount, 2u);
    EXPECT_EQ(replay.floorPlanSourceElevation.indexCount, 2u);
    EXPECT_EQ(replay.optimizedMetadata.meshObjectCount, 1u);
  }

private:
  std::filesystem::path fixture_;
};

TEST_F(BimPreparationTests, CancelsDuringFloorPlanProjection) {
  cancelAt("Building BIM floor plans");
}

TEST_F(BimPreparationTests, CancelsDuringMetadataIndexing) {
  cancelAt("Indexing BIM objects");
}

TEST_F(BimPreparationTests, FingerprintsImportedBytesAcrossRelocationAndReplacement) {
  using container::renderer::BimManager;
  using container::util::FingerprintFileContent;
  const auto originalFingerprint = FingerprintFileContent(fixturePath());
  auto relocatedPath = fixturePath();
  relocatedPath += ".relocated.bim";
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove(path, error);
    }
  } cleanup{relocatedPath};
  std::filesystem::copy_file(fixturePath(), relocatedPath);

  const auto sourcePath = container::util::pathToUtf8(fixturePath());
  const auto staged = BimManager::prepareScene(sourcePath, 1.0f, {}, {}, {},
      [&](std::string_view stage) {
        if (stage == "geometryCopy") {
          std::ofstream file(fixturePath(), std::ios::binary | std::ios::app);
          ASSERT_TRUE(file << '\n');
        }
      });
  ASSERT_EQ(staged.sourceLayerFingerprints.size(), 1u);
  EXPECT_EQ(staged.sourceLayerFingerprints.front(), originalFingerprint);

  const auto relocated = BimManager::prepareScene(container::util::pathToUtf8(relocatedPath), 1.0f);
  EXPECT_EQ(staged.sourceLayerFingerprints, relocated.sourceLayerFingerprints);
  const auto replaced = BimManager::prepareScene(sourcePath, 1.0f);
  ASSERT_EQ(replaced.sourceLayerFingerprints.size(), 1u);
  EXPECT_EQ(replaced.sourceLayerFingerprints.front(), FingerprintFileContent(fixturePath()));
  EXPECT_NE(staged.sourceLayerFingerprints, replaced.sourceLayerFingerprints);
}

TEST_F(BimPreparationTests, RestoresDerivedGeometryAndRejectsInternalCorruptionAndChangedInputs) {
  using container::renderer::BimManager;
  using container::util::DerivedAssetCacheStatus;
  constexpr uint32_t cacheVersion = 3;
  const std::string source = container::util::pathToUtf8(fixturePath());
  auto directory = fixturePath();
  directory += ".derived";
  struct Cleanup {
    std::filesystem::path directory, file;
    ~Cleanup() {
      std::error_code ignored;
      if (!file.empty()) std::filesystem::remove(file, ignored);
      std::filesystem::remove(directory, ignored);
    }
  } cleanup{directory, {}};

  constexpr int side = 17;
  std::ostringstream grid;
  grid << R"({"schema_version":"1.1.0","meshes":[{"mesh_id":1,"coordinates":[)";
  for (int y = 0; y < side; ++y) {
    for (int x = 0; x < side; ++x) {
      if (x || y) grid << ',';
      grid << x << ",0," << y;
    }
  }
  grid << R"(],"indices":[)";
  for (int y = 0; y < side - 1; ++y) {
    for (int x = 0; x < side - 1; ++x) {
      const int corner = y * side + x;
      if (x || y) grid << ',';
      grid << corner << ',' << corner + 1 << ',' << corner + side + 1 << ','
           << corner << ',' << corner + side + 1 << ',' << corner + side;
    }
  }
  grid << R"(]}],"elements":[{"mesh_id":1,"guid":"wall","type":"IfcWall","storeyName":"Ground floor",
                           "storeyId":"ground-id"},
                          {"mesh_id":1,"guid":"coincident-wall","type":"IfcWall","storeyName":"Ground floor",
                           "storeyId":"ground-id"}]})";
  auto fixture = grid.str();
  const auto writeFixture = [&] {
    std::ofstream file(fixturePath(), std::ios::binary | std::ios::trunc);
    file << fixture;
    ASSERT_TRUE(file);
  };
  writeFixture();

  std::vector<std::string> stages;
  const auto prepare = [&] {
    stages.clear();
    return BimManager::prepareScene(source, 1.0f, {}, {}, {},
        [&](std::string_view stage) { stages.emplace_back(stage); }, true, directory);
  };
  const auto cold = prepare();
  cleanup.file = cold.derivedCache.file;
  ASSERT_EQ(cold.derivedCache.status, DerivedAssetCacheStatus::Miss);
  ASSERT_GT(cold.derivedCache.bytesWritten, 0u);
  ASSERT_GT(cold.floorPlanGround.indexCount, 0u);
  ASSERT_FALSE(cold.geometryLodRanges.empty());
  EXPECT_NE(std::ranges::find(stages, "floorPlans"), stages.end());
  EXPECT_NE(std::ranges::find(stages, "geometryLods"), stages.end());

  const auto warm = prepare();
  EXPECT_EQ(warm.derivedCache.status, DerivedAssetCacheStatus::Hit);
  EXPECT_EQ(warm.derivedCache.bytesRead, cold.derivedCache.bytesWritten);
  EXPECT_EQ(warm.derivedCache.bytesWritten, 0u);
  EXPECT_EQ(warm.uploadIndices, cold.uploadIndices);
  ASSERT_EQ(warm.uploadVertices.size(), cold.uploadVertices.size());
  for (size_t i = 0; i < warm.uploadVertices.size(); ++i) {
    EXPECT_EQ(warm.uploadVertices[i].position, cold.uploadVertices[i].position);
  }
  EXPECT_EQ(warm.metadata()[0].bounds.max, cold.metadata()[0].bounds.max);
  EXPECT_EQ(warm.metadata()[0].guid, cold.metadata()[0].guid);
  EXPECT_EQ(warm.floorPlanGround.commands("Ground floor").front().indexCount,
            cold.floorPlanGround.commands("Ground floor").front().indexCount);
  const std::array coldPlans{&cold.floorPlanGround, &cold.floorPlanSourceElevation};
  const std::array warmPlans{&warm.floorPlanGround, &warm.floorPlanSourceElevation};
  for (size_t i = 0; i < warmPlans.size(); ++i) {
    const auto *plan = warmPlans[i];
    const auto &named = plan->commands("Ground floor");
    const auto &exact = plan->commands({}, "ground-id");
    ASSERT_EQ(named.size(), 1u);
    ASSERT_EQ(exact.size(), 1u);
    EXPECT_EQ(exact.front().firstIndex, named.front().firstIndex);
    EXPECT_EQ(exact.front().indexCount, named.front().indexCount);
    EXPECT_EQ(plan->lineOwnerOffsets, coldPlans[i]->lineOwnerOffsets);
    EXPECT_EQ(plan->lineOwnerIndices, coldPlans[i]->lineOwnerIndices);
    const size_t lineCount = plan->indexCount / 2u;
    ASSERT_GT(lineCount, 0u);
    ASSERT_EQ(plan->lineOwnerOffsets.size(), lineCount + 1u);
    ASSERT_EQ(plan->lineOwnerIndices.size(), 2u * lineCount);
    EXPECT_EQ(plan->lineOwnerOffsets.back(), 2u * lineCount);
    for (size_t line = 0; line < lineCount; ++line) {
      EXPECT_EQ(plan->lineOwnerOffsets[line], 2u * line);
      EXPECT_EQ(plan->lineOwnerIndices[2u * line], 0u);
      EXPECT_EQ(plan->lineOwnerIndices[2u * line + 1u], 1u);
    }
  }
  EXPECT_EQ(std::ranges::find(stages, "floorPlans"), stages.end());
  EXPECT_EQ(std::ranges::find(stages, "geometryLods"), stages.end());
  EXPECT_EQ(std::ranges::find(stages, "meshlets"), stages.end());

  // An external dependency can alter the parsed model while the root file is
  // byte-for-byte unchanged. The root file alone must never key this cache.
  BimManager::PreparedScene alternate;
  alternate.assetPath = fixturePath();
  alternate.model = cold.model;
  alternate.model.elements.front().transform[3].x += 2.f;
  std::vector<container::renderer::BimElementBounds> bounds;
  EXPECT_FALSE(container::renderer::restoreBimDerivedCache(
      alternate, directory, fixturePath(), true, bounds, {}));
  EXPECT_EQ(alternate.derivedCache.status, DerivedAssetCacheStatus::Miss);
  EXPECT_EQ(alternate.derivedCache.file, cold.derivedCache.file);
  EXPECT_NE(alternate.derivedCache.key, cold.derivedCache.key);

  // Recompute the envelope checksum to exercise payload validation directly.
  const auto blob = container::util::readDerivedAssetCache(
      cleanup.file, cacheVersion, cold.derivedCache.key, cold.derivedCache.bytesWritten);
  ASSERT_EQ(blob.status, DerivedAssetCacheStatus::Hit);
  const auto rejectPayload = [&](const std::string &payload) {
    ASSERT_GT(container::util::writeDerivedAssetCache(
        cleanup.file, cacheVersion, cold.derivedCache.key, payload), 0u);
    const auto repaired = prepare();
    EXPECT_EQ(repaired.derivedCache.status, DerivedAssetCacheStatus::Corrupt);
    EXPECT_GT(repaired.derivedCache.bytesWritten, 0u);
    EXPECT_EQ(repaired.uploadIndices, cold.uploadIndices);
    EXPECT_EQ(repaired.floorPlanGround.lineOwnerOffsets, cold.floorPlanGround.lineOwnerOffsets);
    EXPECT_EQ(repaired.floorPlanGround.lineOwnerIndices, cold.floorPlanGround.lineOwnerIndices);
  };
  auto corruptPayload = blob.payload;
  ASSERT_GE(corruptPayload.size(), 4u);
  std::fill_n(corruptPayload.begin(), 4, '\0');
  rejectPayload(corruptPayload);

  corruptPayload = blob.payload;
  // The aggregate ground header follows the cached vertex and index suffixes.
  // Skip its fixed fields, offsets count and data, owner count, and first owner.
  constexpr size_t wordBytes = sizeof(uint32_t);
  const size_t suffixVertices = cold.uploadVertices.size() - cold.model.vertices.size();
  const size_t suffixIndices = cold.uploadIndices.size() - cold.model.indices.size();
  const size_t secondGroundOwner = wordBytes *
      (3u + 3u * suffixVertices + suffixIndices + 6u + cold.floorPlanGround.lineOwnerOffsets.size() + 3u);
  ASSERT_GE(corruptPayload.size(), secondGroundOwner + wordBytes);
  ASSERT_EQ(corruptPayload.substr(secondGroundOwner, wordBytes), std::string("\x01\0\0\0", wordBytes));
  for (const char invalidOwner : {'\0', '\x02'}) {
    corruptPayload[secondGroundOwner] = invalidOwner;
    rejectPayload(corruptPayload);
  }

  for (int i = 0; i < 2; ++i) {
    const auto label = fixture.find("Ground floor");
    ASSERT_NE(label, std::string::npos);
    fixture.replace(label, 12, "Second floor");
  }
  writeFixture();
  const auto changed = prepare();
  EXPECT_EQ(changed.derivedCache.status, DerivedAssetCacheStatus::Miss);
  EXPECT_NE(changed.derivedCache.key, cold.derivedCache.key);
  EXPECT_TRUE(changed.floorPlanGround.commands("Ground floor").empty());
  EXPECT_FALSE(changed.floorPlanGround.commands("Second floor").empty());
  EXPECT_EQ(prepare().derivedCache.status, DerivedAssetCacheStatus::Hit);
}

TEST_F(BimPreparationTests, PreservesPropertiesAndEstimatesTriangleMeshlet) {
  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  const auto metadata = scene.metadata();
  ASSERT_EQ(metadata.size(), 1u);
  const auto wall = metadata.front();
  EXPECT_EQ(wall.guid, "wall-guid");
  EXPECT_EQ(wall.meshId, 1u);
  EXPECT_EQ(wall.storeyName, "Ground floor");
  EXPECT_EQ(wall.materialName, "Brick");
  ASSERT_EQ(wall.properties.size(), 1u);
  const auto &property = wall.properties.front();
  EXPECT_EQ(property.set, "Pset_WallCommon");
  EXPECT_EQ(property.name, "FireRating");
  EXPECT_EQ(property.value, "2HR");
  EXPECT_EQ(property.category, "pset");

  ASSERT_EQ(scene.meshletClusters.size(), 1u);
  const auto &cluster = scene.meshletClusters.front();
  EXPECT_EQ(cluster.meshId, wall.meshId);
  EXPECT_EQ(cluster.firstIndex, 0u);
  EXPECT_EQ(cluster.indexCount, 3u);
  EXPECT_EQ(cluster.triangleCount, 1u);
  EXPECT_EQ(cluster.lodLevel, 0u);
  EXPECT_TRUE(cluster.estimated);
  EXPECT_EQ(scene.optimizedMetadata.estimatedMeshletClusterCount, 1u);
}

TEST_F(BimPreparationTests, BuildsGroundAndStoreyFloorPlansInOrder) {
  std::ofstream file(fixturePath(), std::ios::binary);
  file << R"json({
    "schema_version": "1.1.0",
    "meshes": [
      {"mesh_id": 1, "coordinates": [0,0,0, 2,0,0, 0,0,2],
       "indices": [0,1,2]},
      {"mesh_id": 2, "coordinates": [0,0,0, 2,0,0, 0,2,0],
       "indices": [0,1,2]}
    ],
    "elements": [
      {"mesh_id": 1, "guid": "first", "type": "IfcWall",
       "storeyName": "Lower", "vector": {"z": 3}},
      {"mesh_id": 1, "guid": "second", "type": "IfcWall",
       "storeyId": "Lower", "vector": {"x": 4, "z": 1}},
      {"mesh_id": 1, "guid": "roof", "type": "IfcRoof",
       "storeyName": "Lower", "vector": {"x": -100, "z": -10}},
      {"mesh_id": 1, "guid": "upper", "type": "IfcWall",
       "storeyName": "Upper", "storeyId": "Lower", "vector": {"z": 7}},
      {"mesh_id": 1, "guid": "unassigned", "type": "IfcWall",
       "vector": {"x": 8, "y": -3, "z": 5}},
      {"mesh_id": 1, "guid": "duplicate", "type": "IfcWall",
       "storeyName": "Lower", "vector": {"z": 2}},
      {"mesh_id": 2, "guid": "slab", "type": "IfcSlab",
       "storeyName": "Lower", "vector": {"x": 12, "z": -2}}
    ]
  })json";
  file.close();
  ASSERT_TRUE(file);

  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  const auto &ground = scene.floorPlanGround;
  const auto &storeys = scene.floorPlanSourceElevation;
  const std::array groundPositions{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{4, 0, 0},
      glm::vec3{6, 0, 0}, glm::vec3{8, 0, 3}, glm::vec3{10, 0, 3}};
  const std::array storeyPositions{
      glm::vec3{0, -2, 0}, glm::vec3{2, -2, 0}, glm::vec3{4, -2, 0},
      glm::vec3{6, -2, 0}, glm::vec3{0, 7, 0}, glm::vec3{2, 7, 0},
      glm::vec3{8, 5, 3}, glm::vec3{10, 5, 3}};
  const auto verify = [&](const auto &overlay, const auto &positions,
                          size_t firstVertex, size_t firstIndex) {
    EXPECT_EQ(overlay.firstIndex, firstIndex);
    ASSERT_EQ(overlay.indexCount, positions.size());
    ASSERT_LE(firstIndex + positions.size(), scene.uploadIndices.size());
    ASSERT_LE(firstVertex + positions.size(), scene.uploadVertices.size());
    for (size_t i = 0; i < positions.size(); ++i) {
      EXPECT_EQ(scene.uploadIndices[firstIndex + i], firstVertex + i);
      EXPECT_EQ(scene.uploadVertices[firstVertex + i].position, positions[i]);
    }
  };
  verify(ground, groundPositions, scene.model.vertices.size(),
         scene.model.indices.size());
  verify(storeys, storeyPositions,
         scene.model.vertices.size() + groundPositions.size(),
         scene.model.indices.size() + groundPositions.size());
  const size_t overlaySize = groundPositions.size() + storeyPositions.size();
  EXPECT_EQ(scene.uploadVertices.size(), scene.model.vertices.size() + overlaySize);
  EXPECT_EQ(scene.uploadIndices.size(), scene.model.indices.size() + overlaySize);
  EXPECT_EQ(ground.boundsCenter, (glm::vec3{5, 0, 1.5f}));
  EXPECT_EQ(storeys.boundsCenter, (glm::vec3{5, 2.5f, 1.5f}));
  EXPECT_NEAR(ground.boundsRadius * ground.boundsRadius, 27.25f, 0.00001f);
  EXPECT_NEAR(storeys.boundsRadius * storeys.boundsRadius, 47.5f, 0.00001f);
}

TEST_F(BimPreparationTests, UsesClassificationForFloorPlanExclusions) {
  std::ofstream file(fixturePath(), std::ios::binary);
  file << R"json({
    "schema_version": "1.1.0",
    "meshes": [{"mesh_id": 1, "coordinates": [0,0,0, 2,0,0, 0,0,2],
                "indices": [0,1,2]}],
    "elements": [
      {"mesh_id": 1, "guid": "plain-wall", "type": "IfcWall", "name": "West wall",
       "storeyName": "Ground", "vector": {"z": 1}},
      {"mesh_id": 1, "guid": "composite-wall", "type": "IfcWall", "name": "Composite wall",
       "storeyName": "Lower", "vector": {"x": 4, "z": 3}},
      {"mesh_id": 1, "guid": "roof-side-wall", "type": "IfcWall", "name": "Roof-side wall",
       "storeyName": "Upper", "vector": {"x": 8, "z": 7}},
      {"mesh_id": 1, "guid": "composite-door", "type": "IfcDoor", "name": "Composite service door",
       "objectType": "Composite assembly", "storeyName": "Mezzanine", "vector": {"x": 12, "z": 5}},
      {"mesh_id": 1, "guid": "roof", "type": "IfcRoof", "name": "Envelope",
       "storeyName": "Upper", "vector": {"x": 16, "z": -11}},
      {"mesh_id": 1, "guid": "site", "type": "IfcSite", "name": "Context",
       "storeyName": "Lower", "vector": {"x": 20, "z": -12}},
      {"mesh_id": 1, "guid": "generic-site", "type": "Mesh", "name": "Survey boundary",
       "objectType": "Site", "storeyName": "Mezzanine", "vector": {"x": 24, "z": -13}},
      {"mesh_id": 1, "guid": "roof-slab", "type": "IfcSlab", "objectType": "Roof slab",
       "storeyName": "Upper", "vector": {"x": 28, "z": -14}},
      {"mesh_id": 1, "guid": "terrain", "type": "IfcGeographicElement", "objectType": " Terrain ",
       "storeyName": "Lower", "vector": {"x": 32, "z": -15}}
    ]
  })json";
  file.close();
  ASSERT_TRUE(file);

  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  ASSERT_EQ(scene.model.elements.size(), 9u);
  const auto verify = [&](const auto &overlay, const auto &positions) {
    ASSERT_EQ(overlay.indexCount, positions.size());
    ASSERT_LE(size_t(overlay.firstIndex) + overlay.indexCount, scene.uploadIndices.size());
    for (size_t i = 0; i < positions.size(); ++i) {
      const size_t vertex = scene.uploadIndices[overlay.firstIndex + i];
      ASSERT_GE(vertex, scene.model.vertices.size());
      ASSERT_LT(vertex, scene.uploadVertices.size());
      EXPECT_EQ(scene.uploadVertices[vertex].position, positions[i]);
    }
  };
  verify(scene.floorPlanGround, std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{4, 0, 0}, glm::vec3{6, 0, 0},
      glm::vec3{8, 0, 0}, glm::vec3{10, 0, 0}, glm::vec3{12, 0, 0}, glm::vec3{14, 0, 0}});
  verify(scene.floorPlanSourceElevation, std::array{
      glm::vec3{0, 1, 0}, glm::vec3{2, 1, 0}, glm::vec3{4, 3, 0}, glm::vec3{6, 3, 0},
      glm::vec3{8, 7, 0}, glm::vec3{10, 7, 0}, glm::vec3{12, 5, 0}, glm::vec3{14, 5, 0}});
}

TEST_F(BimPreparationTests, RetainsStoreyMembershipForSharedFloorPlanEdges) {
  std::ofstream file(fixturePath(), std::ios::binary);
  file << R"json({
    "schema_version": "1.1.0",
    "meshes": [{"mesh_id": 1, "indices": [0,1,2],
      "coordinates": [0,0,0, 2,0,0, 0,0,6]}],
    "elements": [
      {"mesh_id": 1, "guid": "crosses-upper", "type": "IfcWall",
       "storeyName": "Lower", "vector": {"z": 1}},
      {"mesh_id": 1, "guid": "upper-east", "type": "IfcWall",
       "storeyId": "Upper", "vector": {"x": 6, "z": 4}},
      {"mesh_id": 1, "guid": "lower-east", "type": "IfcWall",
       "storeyName": "Lower", "vector": {"x": 10, "z": 2}},
      {"mesh_id": 1, "guid": "upper-shared", "type": "IfcWall",
       "storeyName": "Upper", "storeyId": "Lower", "vector": {"z": 4}},
      {"mesh_id": 1, "guid": "unassigned", "type": "IfcWall",
       "vector": {"x": 14, "z": 7}},
      {"mesh_id": 1, "guid": "lower-duplicate", "type": "IfcWall",
       "storeyId": "Lower", "vector": {"z": 2}}
    ]
  })json";
  file.close();
  ASSERT_TRUE(file);

  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  const auto &ground = scene.floorPlanGround;
  const auto &elevated = scene.floorPlanSourceElevation;
  const auto verify = [&](size_t firstIndex, size_t indexCount,
                          const auto &positions) {
    ASSERT_EQ(indexCount, positions.size());
    ASSERT_LE(firstIndex + indexCount, scene.uploadIndices.size());
    for (size_t i = 0; i < indexCount; ++i) {
      const size_t vertex = scene.uploadIndices[firstIndex + i];
      ASSERT_GE(vertex, scene.model.vertices.size());
      ASSERT_LT(vertex, scene.uploadVertices.size());
      EXPECT_EQ(scene.uploadVertices[vertex].position, positions[i]);
    }
  };
  verify(ground.firstIndex, ground.indexCount, std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{6, 0, 0},
      glm::vec3{8, 0, 0}, glm::vec3{10, 0, 0}, glm::vec3{12, 0, 0},
      glm::vec3{14, 0, 0}, glm::vec3{16, 0, 0}});
  verify(elevated.firstIndex, elevated.indexCount, std::array{
      glm::vec3{0, 1, 0}, glm::vec3{2, 1, 0}, glm::vec3{6, 4, 0},
      glm::vec3{8, 4, 0}, glm::vec3{10, 1, 0}, glm::vec3{12, 1, 0},
      glm::vec3{0, 4, 0}, glm::vec3{2, 4, 0},
      glm::vec3{14, 7, 0}, glm::vec3{16, 7, 0}});
  const auto verifyStorey = [&](const auto &overlay, std::string_view storey,
                                const auto &positions, bool reusesRange) {
    const auto &commands = overlay.commands(storey);
    ASSERT_EQ(commands.size(), 1u);
    const auto &command = commands.front();
    if (reusesRange) {
      EXPECT_EQ(command.firstIndex, ground.firstIndex);
    } else {
      EXPECT_GE(command.firstIndex, elevated.firstIndex + elevated.indexCount);
    }
    verify(command.firstIndex, command.indexCount, positions);
  };
  verifyStorey(ground, "Lower", std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{10, 0, 0}, glm::vec3{12, 0, 0}}, false);
  verifyStorey(ground, "Upper", std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{6, 0, 0}, glm::vec3{8, 0, 0}}, true);
  verifyStorey(elevated, "Lower", std::array{
      glm::vec3{0, 1, 0}, glm::vec3{2, 1, 0}, glm::vec3{10, 1, 0}, glm::vec3{12, 1, 0}}, false);
  verifyStorey(elevated, "Upper", std::array{
      glm::vec3{6, 4, 0}, glm::vec3{8, 4, 0}, glm::vec3{0, 4, 0}, glm::vec3{2, 4, 0}}, false);
  for (const auto *overlay : {&ground, &elevated}) {
    EXPECT_TRUE(overlay->commands("Missing").empty());
    EXPECT_EQ(&overlay->commands({}), &overlay->drawCommands);
  }
  EXPECT_EQ(scene.uploadVertices.size(), scene.model.vertices.size() + 18u);
  const auto &exactLower = elevated.commands("Lower", "Lower");
  ASSERT_EQ(exactLower.size(), 1u);
  verify(exactLower.front().firstIndex, exactLower.front().indexCount, std::array{
      glm::vec3{0, 1, 0}, glm::vec3{2, 1, 0}, glm::vec3{0, 4, 0}, glm::vec3{2, 4, 0}});
  EXPECT_EQ(scene.uploadIndices.size(), scene.model.indices.size() + 34u);
}

TEST_F(BimPreparationTests, KeepsSourceElevationsSeparateForSameNamedStoreys) {
  std::ofstream file(fixturePath(), std::ios::binary);
  file << R"json({
    "schema_version": "1.1.0",
    "meshes": [{"mesh_id": 1, "indices": [0,1,2],
                "coordinates": [0,0,0, 2,0,0, 0,0,2]}],
    "elements": [
      {"mesh_id": 1, "guid": "a-base", "type": "IfcWall", "storeyName": "Level 1",
       "storeyId": "storey-A", "vector": {"z": 2}},
      {"mesh_id": 1, "guid": "b-base", "type": "IfcWall", "storeyName": "Level 1",
       "storeyId": "storey-B", "vector": {"x": 4, "z": 8}},
      {"mesh_id": 1, "guid": "a-step", "type": "IfcWall", "storeyName": "Level 1",
       "storeyId": "storey-A", "vector": {"x": 8, "z": 4}},
      {"mesh_id": 1, "guid": "b-step", "type": "IfcWall", "storeyName": "Level 1",
       "storeyId": "storey-B", "vector": {"x": 12, "z": 10}},
      {"mesh_id": 1, "guid": "name-only", "type": "IfcWall", "storeyName": "Level 1",
       "vector": {"x": 16, "z": -2}}
    ]
  })json";
  file.close();
  ASSERT_TRUE(file);

  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  ASSERT_EQ(scene.model.elements.size(), 5u);
  const auto verify = [&](size_t firstIndex, size_t indexCount,
                          const auto &positions) {
    ASSERT_EQ(indexCount, positions.size());
    ASSERT_LE(firstIndex + indexCount, scene.uploadIndices.size());
    for (size_t i = 0; i < indexCount; ++i) {
      const size_t vertex = scene.uploadIndices[firstIndex + i];
      ASSERT_GE(vertex, scene.model.vertices.size());
      ASSERT_LT(vertex, scene.uploadVertices.size());
      EXPECT_EQ(scene.uploadVertices[vertex].position, positions[i]);
    }
  };
  const auto verifyPlan = [&](const auto &overlay, const auto &positions) {
    verify(overlay.firstIndex, overlay.indexCount, positions);
    const auto &commands = overlay.commands("Level 1");
    ASSERT_EQ(commands.size(), 1u);
    verify(commands.front().firstIndex, commands.front().indexCount, positions);
  };
  verifyPlan(scene.floorPlanGround, std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{4, 0, 0}, glm::vec3{6, 0, 0},
      glm::vec3{8, 0, 0}, glm::vec3{10, 0, 0}, glm::vec3{12, 0, 0}, glm::vec3{14, 0, 0},
      glm::vec3{16, 0, 0}, glm::vec3{18, 0, 0}});
  verifyPlan(scene.floorPlanSourceElevation, std::array{
      glm::vec3{0, 2, 0}, glm::vec3{2, 2, 0}, glm::vec3{4, 8, 0}, glm::vec3{6, 8, 0},
      glm::vec3{8, 2, 0}, glm::vec3{10, 2, 0}, glm::vec3{12, 8, 0}, glm::vec3{14, 8, 0},
      glm::vec3{16, -2, 0}, glm::vec3{18, -2, 0}});

  const auto verifyExact = [&](const auto &overlay, std::string_view id, const auto &positions) {
    const auto &commands = overlay.commands("Level 1", id);
    ASSERT_EQ(commands.size(), 1u);
    verify(commands.front().firstIndex, commands.front().indexCount, positions);
  };
  verifyExact(scene.floorPlanGround, "storey-A", std::array{
      glm::vec3{0, 0, 0}, glm::vec3{2, 0, 0}, glm::vec3{8, 0, 0}, glm::vec3{10, 0, 0}});
  verifyExact(scene.floorPlanGround, "storey-B", std::array{
      glm::vec3{4, 0, 0}, glm::vec3{6, 0, 0}, glm::vec3{12, 0, 0}, glm::vec3{14, 0, 0}});
  verifyExact(scene.floorPlanSourceElevation, "storey-A", std::array{
      glm::vec3{0, 2, 0}, glm::vec3{2, 2, 0}, glm::vec3{8, 2, 0}, glm::vec3{10, 2, 0}});
  verifyExact(scene.floorPlanSourceElevation, "storey-B", std::array{
      glm::vec3{4, 8, 0}, glm::vec3{6, 8, 0}, glm::vec3{12, 8, 0}, glm::vec3{14, 8, 0}});
  EXPECT_TRUE(scene.floorPlanGround.commands("Level 1", "unknown").empty());
  EXPECT_TRUE(scene.floorPlanSourceElevation.commands("Level 1", "unknown").empty());
}

TEST_F(BimPreparationTests, UsesPlacedIfcStoreyForPartsExtendingBelowTheFloor) {
  using namespace container::geometry::ifc;
  using container::renderer::BimManager;
  // The wall starts at -0.5 m, well below a storey at 1 m + 3.1 m.
  const auto model = LoadFromStep(R"ifc(
ISO-10303-21;DATA;
#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);
#2=IFCCARTESIANPOINT((0.,0.,1000.));
#3=IFCAXIS2PLACEMENT3D(#2,$,$);
#4=IFCLOCALPLACEMENT($,#3);
#5=IFCCARTESIANPOINT((0.,0.,3100.));
#6=IFCAXIS2PLACEMENT3D(#5,$,$);
#7=IFCLOCALPLACEMENT(#4,#6);
#8=IFCBUILDINGSTOREY('first',$,'First',$,$,#7,$,$,.ELEMENT.,3100.);
#10=IFCCARTESIANPOINTLIST3D(((0.,0.,-500.),(2000.,0.,-500.),(0.,0.,4200.)));
#11=IFCTRIANGULATEDFACESET(#10,$,.F.,((1,2,3)),$);
#12=IFCSHAPEREPRESENTATION($,'Body','Tessellation',(#11));
#13=IFCPRODUCTDEFINITIONSHAPE($,$,(#12));
#14=IFCWALL('wall',$,'Wall',$,$,$,#13,$);
#15=IFCRELCONTAINEDINSPATIALSTRUCTURE('contained',$,$,$,(#14),#8);
ENDSEC;END-ISO-10303-21;
)ifc", 2.0f);
  const auto check = [&](auto source, float expected) {
    const auto scene = BimManager::prepareIfcFederation(std::move(source), fixturePath(), {}, false);
    for (const auto *plan : {&scene.floorPlanGround, &scene.floorPlanSourceElevation}) {
      const auto &commands = plan->commands("First");
      ASSERT_EQ(commands.size(), 1u);
      ASSERT_GT(commands.front().indexCount, 0u);
      const auto &draw = commands.front();
      for (size_t i = draw.firstIndex; i < size_t(draw.firstIndex) + draw.indexCount; ++i) {
        const auto &position = scene.uploadVertices.at(scene.uploadIndices.at(i)).position;
        EXPECT_NEAR(position.y, plan == &scene.floorPlanGround ? 0.f : expected, 1.e-4f);
      }
    }
  };
  check(model, 8.2f);
  auto placed = model;
  auto level = std::ranges::find(placed.semanticProducts, "first",
                                 &container::geometry::dotbim::SemanticProduct::guid);
  ASSERT_NE(level, placed.semanticProducts.end());
  level->isComposedOccurrence = true;
  level->sourceId = "tower/#8";
  level->transform[3].y += 10.;
  placed.elements.at(0).storeyId = level->sourceId;
  check(placed, 18.2f);
  level->hasPlacement = false;
  check(placed, -1.f);
}

TEST_F(BimPreparationTests, RameTowerPlansStayOnTheirAuthoredStoreys) {
  const char *path = std::getenv("CONTAINER_RAME_TOWER_IFC");
  if (!path)
    GTEST_SKIP() << "Set CONTAINER_RAME_TOWER_IFC to the published Rame_Tower.ifc";
  const auto scene = container::renderer::BimManager::prepareScene(path, 1.0f);
  EXPECT_EQ(scene.model.importReport.importedProductCount, 1113u);
  const auto checkLevel = [&](std::string_view name, float elevation) {
    SCOPED_TRACE(std::string(name));
    const auto &commands = scene.floorPlanSourceElevation.commands(name);
    ASSERT_FALSE(commands.empty());
    for (const auto &draw : commands) {
      ASSERT_GT(draw.indexCount, 0u);
      for (size_t i = draw.firstIndex; i < size_t(draw.firstIndex) + draw.indexCount; ++i) {
        const auto &position = scene.uploadVertices.at(scene.uploadIndices.at(i)).position;
        ASSERT_NEAR(position.y, elevation, 1.e-4f);
      }
    }
  };
  checkLevel("Piano Terra", 0.f);
  checkLevel("Piano Primo", 4.1f);
  checkLevel("Piano Secondo", 8.3f);
  checkLevel("Cornice superiore", 12.55f);
  checkLevel("Copertura", 13.7f);
}

TEST_F(BimPreparationTests, SelectsStoreysFromFederatedSourcesWithTheSameLabel) {
  using namespace container::geometry::ifc;
  using container::renderer::BimManager;

  const auto fixtures = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                        "fixtures/bim";
  const auto architecture = LoadIfcFederationSource(fixtures / "federation-architecture-millimetres.ifc");
  const auto structure = LoadIfcFederationSource(fixtures / "federation-structure-metres.ifc");
  std::array sources{IfcFederationInput{.key = "architecture", .source = &architecture},
                     IfcFederationInput{.key = "structure", .source = &structure}};
  const auto prepare = [&] {
    auto federation = ComposeIfcFederation(sources);
    return BimManager::prepareIfcFederation(std::move(federation.model), fixturePath(), {}, false);
  };
  const auto combined = prepare();
  const auto architectureId = QualifyIfcFederationSourceId("architecture", "#14");
  const auto structureId = QualifyIfcFederationSourceId("structure", "#14");
  const auto checkCoverage = [&](const auto &overlay, std::string_view id, bool west, bool east) {
    const auto &commands = overlay.commands("Level 1", id);
    ASSERT_EQ(commands.size(), 1u);
    const auto &draw = commands.front();
    ASSERT_LE(size_t(draw.firstIndex) + draw.indexCount, combined.uploadIndices.size());
    bool coversWest = false;
    bool coversEast = false;
    for (size_t i = draw.firstIndex; i < size_t(draw.firstIndex) + draw.indexCount; ++i) {
      const auto vertex = combined.uploadIndices[i];
      ASSERT_LT(vertex, combined.uploadVertices.size());
      const float x = combined.uploadVertices[vertex].position.x;
      coversWest |= x < 3.0f;
      coversEast |= x > 11.0f;
    }
    EXPECT_EQ(coversWest, west);
    EXPECT_EQ(coversEast, east);
  };
  for (const auto *plan : {&combined.floorPlanGround, &combined.floorPlanSourceElevation}) {
    checkCoverage(*plan, {}, true, true);
    checkCoverage(*plan, architectureId, true, false);
    checkCoverage(*plan, structureId, false, true);
  }

  sources[1].visible = false;
  const auto reduced = prepare();
  for (const auto *plan : {&reduced.floorPlanGround, &reduced.floorPlanSourceElevation}) {
    const auto &named = plan->commands("Level 1");
    const auto &exact = plan->commands("Level 1", architectureId);
    ASSERT_EQ(named.size(), 1u);
    ASSERT_EQ(exact.size(), 1u);
    EXPECT_EQ(exact.front().firstIndex, named.front().firstIndex);
    EXPECT_EQ(exact.front().indexCount, named.front().indexCount);
    EXPECT_TRUE(plan->commands("Level 1", structureId).empty());
  }
}

TEST_F(BimPreparationTests, DiscardsFloorPlanWithNoDistinctLines) {
  std::ofstream file(fixturePath(), std::ios::binary);
  file << R"json({
    "schema_version": "1.1.0",
    "meshes": [{"mesh_id": 1, "indices": [0,1,2],
      "coordinates": [-0.00049,0.00049,0, 0.00049,-0.00049,0, -0.00049,0.00049,2]}],
    "elements": [{"mesh_id": 1, "guid": "wall", "type": "IfcWall"}]
  })json";
  file.close();
  ASSERT_TRUE(file);

  const auto scene = container::renderer::BimManager::prepareScene(
      container::util::pathToUtf8(fixturePath()), 1.0f);
  EXPECT_EQ(scene.uploadIndices, scene.model.indices);
  EXPECT_EQ(scene.uploadVertices.size(), scene.model.vertices.size());
  for (const auto *overlay : {&scene.floorPlanGround, &scene.floorPlanSourceElevation}) {
    EXPECT_EQ(overlay->firstIndex, scene.model.indices.size());
    EXPECT_EQ(overlay->indexCount, 0u);
    EXPECT_EQ(overlay->boundsCenter, glm::vec3(0.0f));
    EXPECT_EQ(overlay->boundsRadius, 0.0f);
  }
}

} // namespace
