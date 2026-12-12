#include "Container/geometry/DotBimLoader.h"
#include "Container/robotics/RoboticsSceneManifest.h"

#include <gtest/gtest.h>
#include <glm/matrix.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using namespace container::robotics;
namespace bim = container::geometry::dotbim;

const SemanticEntity* bySource(const RoboticsScene& scene, std::string_view sourceId) {
  const auto found = std::ranges::find(scene.entities, sourceId, &SemanticEntity::sourceId);
  return found == scene.entities.end() ? nullptr : &*found;
}

TEST(BimRoboticsScene, Rep103PreservesHandednessAndAppliesMetricScaleOnce) {
  const glm::dmat4 toRos = rendererToRosTransform(0.001);
  EXPECT_EQ(toRos * glm::dvec4(0, 0, -1000, 0), glm::dvec4(1, 0, 0, 0));
  EXPECT_EQ(toRos * glm::dvec4(-1000, 0, 0, 0), glm::dvec4(0, 1, 0, 0));
  EXPECT_EQ(toRos * glm::dvec4(0, 1000, 0, 0), glm::dvec4(0, 0, 1, 0));
  EXPECT_GT(glm::determinant(toRos), 0.0);
  EXPECT_THROW((void)rendererToRosTransform(0), std::invalid_argument);
  EXPECT_THROW((void)rendererToRosTransform(std::numeric_limits<double>::infinity()), std::invalid_argument);
}

TEST(BimRoboticsScene, ManifestRetainsStoreyIdentityAndConvertedSourceUnits) {
  // The importer has converted the millimetres and applied a 2x scale.
  bim::Model model;
  model.unitMetadata.hasImportScale = true;
  model.unitMetadata.importScale = 2.0f;
  model.semanticUnitContext = bim::SemanticUnitContext{
      .sourceMetersPerUnit = 0.001, .metersPerImportedUnit = 0.5,
      .sourceUnits = "millimetres", .provenance = "test fixture"};
  glm::dmat4 placement(1);
  placement[3] = {2, 6, -4, 1};
  model.semanticProducts = {
      {.sourceId = "floor", .guid = "floor-guid", .type = "IfcBuildingStorey"},
      {.sourceId = "room", .guid = "room-guid", .type = "IfcSpace", .transform = placement, .hasPlacement = true}};
  model.semanticRelationships = {{"floor", "room", bim::SemanticRelationshipKind::Aggregates}};

  const auto original = buildRoboticsScene(model, {.sourceNamespace = "office"});
  const auto scene = parseRoboticsScene(serializeRoboticsScene(original));
  EXPECT_EQ(scene.frame.sourceMetersPerUnit, 0.001);
  EXPECT_EQ(scene.frame.metersPerRendererUnit, 0.5);
  EXPECT_EQ(scene.frame.importScale, 2.0);
  const auto* floor = bySource(scene, "floor");
  const auto* room = bySource(scene, "room");
  ASSERT_TRUE(floor && room);
  EXPECT_EQ(room->storeyIds, std::vector{floor->id});
  ASSERT_TRUE(room->roboticsWorldFromLocal);
  EXPECT_EQ((*room->roboticsWorldFromLocal)[3], glm::dvec4(2, -1, 3, 1));
}

TEST(BimRoboticsScene, ManifestRoundTripsMirroredInstancesAndUnknownUnitEvidence) {
  glm::dmat4 mirrored(1);
  mirrored[0][0] = -2;
  mirrored[3] = {4, 2, 7, 1};
  auto model = bim::Model{};
  model.semanticProducts = {
      {.sourceId = "/building/A", .guid = "shared-guid", .type = "IFCWALLSTANDARDCASE",
       .name = "East wall", .transform = mirrored, .hasPlacement = true, .isComposedOccurrence = true},
      {.sourceId = "/building/B", .guid = "shared-guid", .type = "IFCWALLSTANDARDCASE",
       .name = "West wall", .transform = glm::dmat4(1), .hasPlacement = true, .isComposedOccurrence = true}};
  const auto known = buildRoboticsScene(model, {.sourceNamespace = "site", .metersPerRendererUnit = 0.5});
  ASSERT_EQ(known.entities.size(), 2u);
  ASSERT_TRUE(bySource(known, "/building/A"));
  ASSERT_TRUE(bySource(known, "/building/B"));
  const auto& first = *bySource(known, "/building/A");
  const auto& second = *bySource(known, "/building/B");
  EXPECT_NE(first.id, second.id);
  EXPECT_EQ(first.guid, second.guid);
  EXPECT_EQ(first.kind, SemanticKind::Wall);
  ASSERT_TRUE(first.roboticsWorldFromLocal);
  EXPECT_LT(glm::determinant(*first.roboticsWorldFromLocal), 0.0);
  EXPECT_EQ((*first.roboticsWorldFromLocal)[3], glm::dvec4(-3.5, -2, 1, 1));
  auto oneOccurrence = model;
  oneOccurrence.semanticProducts.pop_back();
  const auto single = buildRoboticsScene(oneOccurrence, {.sourceNamespace = "site", .metersPerRendererUnit = 0.5});
  ASSERT_EQ(single.entities.size(), 1u);
  EXPECT_EQ(single.entities.front().id, first.id);
  const std::string manifest = serializeRoboticsScene(known);
  EXPECT_EQ(serializeRoboticsScene(parseRoboticsScene(manifest)), manifest);
  std::ranges::reverse(model.semanticProducts);
  EXPECT_EQ(serializeRoboticsScene(buildRoboticsScene(model, {.sourceNamespace = "site", .metersPerRendererUnit = 0.5})),
            manifest);

  const auto unknown = buildRoboticsScene(model, {.sourceNamespace = "site"});
  EXPECT_FALSE(unknown.frame.metersPerRendererUnit);
  ASSERT_TRUE(bySource(unknown, "/building/A"));
  EXPECT_FALSE(bySource(unknown, "/building/A")->roboticsWorldFromLocal);
  EXPECT_FALSE(unknown.diagnostics.empty());
  const std::string unknownManifest = serializeRoboticsScene(unknown);
  EXPECT_EQ(serializeRoboticsScene(parseRoboticsScene(unknownManifest)), unknownManifest);

  auto invalid = nlohmann::json::parse(manifest);
  invalid["entities"][0]["roboticsWorldFromLocal"][3][0] = 12345.0;
  EXPECT_THROW((void)parseRoboticsScene(invalid.dump()), std::invalid_argument);
  invalid = nlohmann::json::parse(manifest);
  invalid["entities"][0]["rendererWorldFromLocal"][0] = {0, 0, 0, 0};
  EXPECT_THROW((void)parseRoboticsScene(invalid.dump()), std::invalid_argument);
  invalid = nlohmann::json::parse(manifest);
  invalid["relationships"].push_back({{"kind", "child"}, {"from", first.id}, {"to", "missing"}});
  EXPECT_THROW((void)parseRoboticsScene(invalid.dump()), std::invalid_argument);
  invalid.erase("relationships");
  invalid["version"] = 2;
  EXPECT_THROW((void)parseRoboticsScene(invalid.dump()), std::invalid_argument);
}

}  // namespace
