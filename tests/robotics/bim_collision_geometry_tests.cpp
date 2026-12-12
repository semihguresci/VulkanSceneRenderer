#include "Container/geometry/DotBimLoader.h"
#include "Container/robotics/BimCollisionGeometry.h"
#include "Container/robotics/RoboticsScene.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {

namespace bim = container::geometry::dotbim;
using namespace container::robotics;

bim::Model meshFixture() {
  bim::Model model;
  model.vertices.resize(4);
  model.vertices[1].position = {2, 0, 0};
  model.vertices[2].position = {0, 1, 0};
  model.vertices[3].position = {0, 0, 3};
  model.indices = {0, 1, 2, 0, 3, 1};
  model.meshRanges = {{.meshId = 7, .indexCount = 6}};
  return model;
}

SemanticEntity entity(std::string id, std::string type, glm::dmat4 world) {
  return {.id = id,
          .ifcClass = type,
          .kind = classifySemanticKind(type),
          .representations = {{.sourceId = id + "/mesh", .meshId = 7,
                               .roboticsWorldFromLocal = world}}};
}

TEST(BimCollisionGeometry, ReusesLocalMeshAcrossTranslationsAndPreservesMirroredWinding) {
  const auto model = meshFixture();
  glm::dmat4 placement(1);
  placement[0].x = -2;
  placement[1] = {1, 3, 0, 0};
  placement[3] = {1e9, -2e9, 6.5, 1};
  auto translated = placement;
  translated[3].z = 8.5;
  auto different = placement;
  different[1].x = 2;
  const RoboticsScene scene{
      .frame = {.metersPerRendererUnit = 1.0},
      .entities = {entity("slab", "IfcSlab", placement), entity("ramp", "IfcRampFlight", translated),
                   entity("stair", "IfcStairFlight", different)}};

  const auto collision = cookBimCollisionGeometry(model, scene);
  ASSERT_EQ(collision.colliders.size(), 3u);
  ASSERT_TRUE(collision.diagnostics.empty());
  const auto& ramp = collision.colliders[0];
  const auto& slab = collision.colliders[1];
  const auto& stair = collision.colliders[2];
  ASSERT_TRUE(ramp.mesh && slab.mesh && stair.mesh);
  EXPECT_EQ(ramp.mesh.get(), slab.mesh.get());
  EXPECT_NE(stair.mesh.get(), slab.mesh.get());
  EXPECT_TRUE(ramp.supportCandidate && slab.supportCandidate && stair.supportCandidate);
  EXPECT_EQ(ramp.originMeters - slab.originMeters, glm::dvec3(0, 0, 2));
  const auto& mesh = *slab.mesh;
  EXPECT_EQ(mesh.vertices.size(), 4u);
  const auto a = mesh.vertices[mesh.indices[0]], b = mesh.vertices[mesh.indices[1]],
             c = mesh.vertices[mesh.indices[2]];
  EXPECT_GT(glm::cross(b - a, c - a).z, 0.f);
  EXPECT_NEAR(slab.originMeters.z + a.z, 6.5, 1e-12);
}

TEST(BimCollisionGeometry, SeparatesDoorMeshesFromDynamicBoxes) {
  const auto model = meshFixture();
  const RoboticsScene scene{
      .frame = {.metersPerRendererUnit = 1.0},
      .entities = {entity("prop", "IfcFurniture", glm::dmat4(1)),
                   entity("door", "IfcDoor", glm::dmat4(1)),
                   entity("space", "IfcSpace", glm::dmat4(1))}};
  const auto collision = cookBimCollisionGeometry(model, scene);
  ASSERT_EQ(collision.colliders.size(), 2u);
  ASSERT_TRUE(collision.diagnostics.empty());
  EXPECT_EQ(collision.colliders[0].kind, BimColliderKind::DoorMesh);
  EXPECT_TRUE(collision.colliders[0].mesh);
  EXPECT_EQ(collision.colliders[1].kind, BimColliderKind::DynamicBox);
  EXPECT_FALSE(collision.colliders[1].mesh);
  EXPECT_EQ(collision.colliders[1].originMeters, glm::dvec3(1, .5, 1.5));
  EXPECT_EQ(collision.colliders[1].halfExtents, glm::vec3(1, .5, 1.5));
}

TEST(BimCollisionGeometry, InspectsExactOpaqueEquipmentWithoutChangingPhysicalColliders) {
  auto model = meshFixture();
  model.materials.resize(1);
  model.materials[0].pbr.alphaMode = container::material::AlphaMode::Blend;
  RoboticsScene scene{.frame = {.metersPerRendererUnit = 1.0}};
  const auto append = [&](std::string id, std::string type, uint32_t materialIndex) {
    auto product = entity(id, std::move(type), glm::dmat4(1));
    product.sourceId = id;
    model.elements.push_back({.meshId = 7, .sourceId = product.representations.front().sourceId,
                              .materialIndex = materialIndex, .semanticSourceId = id});
    scene.entities.push_back(std::move(product));
  };
  constexpr auto unassigned = std::numeric_limits<uint32_t>::max();
  append("door", "IfcDoor", unassigned);
  append("equipment", "IfcDistributionElement", unassigned);
  append("furniture", "IfcFurniture", unassigned);
  append("transparent", "IfcFurniture", 0);

  const auto physical = cookBimCollisionGeometry(model, scene);
  ASSERT_EQ(physical.colliders.size(), 3u);
  EXPECT_EQ(physical.colliders[1].kind, BimColliderKind::DynamicBox);
  EXPECT_FALSE(physical.colliders[1].mesh);

  const auto optical = cookBimInspectionOpticalGeometry(model, scene);
  ASSERT_EQ(optical.colliders.size(), 3u);
  EXPECT_EQ(optical.colliders[0].kind, BimColliderKind::DoorMesh);
  EXPECT_EQ(optical.colliders[1].entityId, "equipment");
  EXPECT_EQ(optical.colliders[2].entityId, "furniture");
  for (const auto& collider : optical.colliders) {
    ASSERT_TRUE(collider.mesh);
    EXPECT_EQ(collider.mesh->indices.size(), model.indices.size());
    EXPECT_FALSE(collider.supportCandidate);
  }
  ASSERT_EQ(optical.diagnostics.size(), 2u);
  EXPECT_EQ(optical.diagnostics[0].entityId, "transparent");
  EXPECT_EQ(optical.diagnostics[0].code, "unsupported-optical-material");
}

TEST(BimCollisionGeometry, DiagnosesInvalidMeshesAndUnknownUnitsAndEnforcesBudgets) {
  auto model = meshFixture();
  RoboticsScene scene{.frame = {.metersPerRendererUnit = 1.0},
                      .entities = {entity("wall", "IfcWall", glm::dmat4(1))}};
  EXPECT_THROW((void)cookBimCollisionGeometry(model, scene, {.maxTriangleReferences = 1}),
               std::length_error);
  model.indices[0] = 1000;
  const auto invalid = cookBimCollisionGeometry(model, scene);
  EXPECT_TRUE(invalid.colliders.empty());
  ASSERT_FALSE(invalid.diagnostics.empty());
  EXPECT_EQ(invalid.diagnostics.front().code, "invalid-collision-geometry");
  scene.frame.metersPerRendererUnit.reset();
  const auto unknown = cookBimCollisionGeometry(model, scene);
  EXPECT_TRUE(unknown.colliders.empty());
  ASSERT_EQ(unknown.diagnostics.size(), 1u);
  EXPECT_EQ(unknown.diagnostics.front().code, "metric-units-unavailable");
}

} // namespace
