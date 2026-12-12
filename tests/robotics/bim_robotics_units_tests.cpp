#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/robotics/RoboticsScene.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <format>
#include <string_view>

namespace {

namespace bim = container::geometry::dotbim;
using namespace container::robotics;

bim::Model importProject(std::string_view declarations, std::string_view assignedUnits) {
  const auto step = std::format(R"ifc(ISO-10303-21;
DATA;
#1=IFCSIUNIT(*,.LENGTHUNIT.,$,.METRE.);
{}
#4=IFCUNITASSIGNMENT(({}));
#5=IFCPROJECT('project-guid',$,'Unit fixture',$,$,$,$,$,#4);
#10=IFCCARTESIANPOINT((4.,10.,3.));
#13=IFCAXIS2PLACEMENT3D(#10,$,$);
#14=IFCLOCALPLACEMENT($,#13);
#20=IFCCARTESIANPOINTLIST3D(((0.,0.,0.),(1.,0.,0.),(0.,1.,0.)));
#21=IFCTRIANGULATEDFACESET(#20,$,.F.,((1,2,3)),$);
#30=IFCSHAPEREPRESENTATION($,'Body','Tessellation',(#21));
#31=IFCPRODUCTDEFINITIONSHAPE($,$,(#30));
#40=IFCWALL('wall-guid',$,'Wall',$,$,#14,#31,$,$);
ENDSEC;
END-ISO-10303-21;
)ifc", declarations, assignedUnits);
  return container::geometry::ifc::LoadFromStep(step);
}

const SemanticEntity* bySource(const RoboticsScene& scene, std::string_view sourceId) {
  const auto found = std::ranges::find(scene.entities, sourceId, &SemanticEntity::sourceId);
  return found == scene.entities.end() ? nullptr : &*found;
}

void expectPlacementInMetres(const bim::Model& model, double metresPerSourceUnit) {
  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_EQ(model.elements.front().transform[3], glm::vec4(4, 3, -10, 1));

  ASSERT_TRUE(model.semanticUnitContext);
  ASSERT_TRUE(model.semanticUnitContext->sourceMetersPerUnit);
  ASSERT_TRUE(model.semanticUnitContext->metersPerImportedUnit);
  EXPECT_DOUBLE_EQ(*model.semanticUnitContext->sourceMetersPerUnit, metresPerSourceUnit);
  EXPECT_DOUBLE_EQ(*model.semanticUnitContext->metersPerImportedUnit, metresPerSourceUnit);

  const auto scene = buildRoboticsScene(model, {.sourceNamespace = "unit-fixture"});
  ASSERT_TRUE(scene.frame.metersPerRendererUnit);
  EXPECT_DOUBLE_EQ(*scene.frame.metersPerRendererUnit, metresPerSourceUnit);
  const auto* wall = bySource(scene, "#40");
  ASSERT_NE(wall, nullptr);
  ASSERT_TRUE(wall->roboticsWorldFromLocal);
  ASSERT_EQ(wall->representations.size(), 1u);
  ASSERT_TRUE(wall->representations.front().roboticsWorldFromLocal);
  EXPECT_EQ(*wall->roboticsWorldFromLocal, *wall->representations.front().roboticsWorldFromLocal);
  const auto& position = (*wall->roboticsWorldFromLocal)[3];
  EXPECT_NEAR(position.x, 10 * metresPerSourceUnit, 1e-13);
  EXPECT_NEAR(position.y, -4 * metresPerSourceUnit, 1e-13);
  EXPECT_NEAR(position.z, 3 * metresPerSourceUnit, 1e-13);
}

TEST(BimRoboticsUnits, AssignedSiLengthOverridesEarlierUnassignedMetre) {
  const auto model = importProject("#2=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);", "#2");
  expectPlacementInMetres(model, 0.001);
}

TEST(BimRoboticsUnits, ConversionBasedProjectLengthUsesItsAuthoredFactor) {
  const auto model = importProject(R"ifc(
#2=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),#1);
#3=IFCCONVERSIONBASEDUNIT($,.LENGTHUNIT.,'foot',#2);
)ifc", "#3");
  expectPlacementInMetres(model, 0.3048);
}

TEST(BimRoboticsUnits, UnsupportedOrAmbiguousAssignmentCannotInheritBaseMetre) {
  constexpr std::string_view declarations = R"ifc(
#2=IFCMEASUREWITHUNIT(IFCLENGTHMEASURE(0.3048),#1);
#3=IFCCONVERSIONBASEDUNITWITHOFFSET($,.LENGTHUNIT.,'unsupported',#2,1.);
)ifc";
  for (const std::string_view assignment : {"#3", "#1,#3"}) {
    SCOPED_TRACE(assignment);
    const auto model = importProject(declarations, assignment);
    ASSERT_EQ(model.elements.size(), 1u);
    EXPECT_EQ(model.elements.front().transform[3], glm::vec4(4, 3, -10, 1));
    ASSERT_TRUE(model.unitMetadata.hasMetersPerUnit);
    EXPECT_FLOAT_EQ(model.unitMetadata.metersPerUnit, 1.f);
    ASSERT_TRUE(model.semanticUnitContext);
    EXPECT_FALSE(model.semanticUnitContext->sourceMetersPerUnit);
    EXPECT_FALSE(model.semanticUnitContext->metersPerImportedUnit);

    const auto scene = buildRoboticsScene(model, {.sourceNamespace = "unit-fixture"});
    EXPECT_FALSE(scene.frame.metersPerRendererUnit);
    EXPECT_FALSE(scene.frame.sourceMetersPerUnit);
    const auto* wall = bySource(scene, "#40");
    ASSERT_NE(wall, nullptr);
    EXPECT_TRUE(wall->rendererWorldFromLocal);
    EXPECT_FALSE(wall->roboticsWorldFromLocal);
    ASSERT_EQ(wall->representations.size(), 1u);
    EXPECT_FALSE(wall->representations.front().roboticsWorldFromLocal);
  }
}

std::string semanticIfcScene(bool millimetres) {
  const int unit = millimetres ? 1000 : 1;
  return std::format(R"ifc(ISO-10303-21;
DATA;
#1=IFCSIUNIT(*,.LENGTHUNIT.,{},.METRE.);
#2=IFCCARTESIANPOINT(({}.,{}.,{}.));
#3=IFCDIRECTION((0.,0.,1.));
#4=IFCDIRECTION((0.,1.,0.));
#5=IFCDIRECTION((1.,0.,0.));
#6=IFCAXIS2PLACEMENT3D(#2,#3,#4);
#7=IFCLOCALPLACEMENT($,#6);
#8=IFCCARTESIANPOINT(({}.,0.,0.));
#9=IFCAXIS2PLACEMENT3D(#8,#3,#5);
#10=IFCLOCALPLACEMENT(#7,#9);
#20=IFCBUILDINGSTOREY('storey-guid',$,'Upper floor',$,$,#7,$,$,.ELEMENT.,$);
#21=IFCSPACE('room-guid',$,'Room 2',$,$,#10,$,$,.ELEMENT.,.INTERNAL.,$);
#22=IFCWALL('wall-guid',$,'Wall',$,$,#10,$,$);
#23=IFCOPENINGELEMENT('opening-guid',$,'Opening',$,$,#10,$,$);
#24=IFCDOOR('door-guid',$,'Door',$,$,#10,$,$,2.,1.);
#25=IFCSLAB('slab-guid',$,'Slab',$,$,$,$,$,.FLOOR.);
#30=IFCRELAGGREGATES('aggregates-guid',$,$,$,#20,(#21));
#31=IFCRELCONTAINEDINSPATIALSTRUCTURE('contains-guid',$,$,$,(#22,#24,#25),#21);
#32=IFCRELVOIDSELEMENT('voids-guid',$,$,$,#22,#23);
#33=IFCRELFILLSELEMENT('fills-guid',$,$,$,#23,#24);
ENDSEC;
END-ISO-10303-21;
)ifc", millimetres ? ".MILLI." : "$", unit, 2 * unit, 3 * unit, unit);
}

bool hasRelationship(const RoboticsScene& scene, std::string_view from, std::string_view to,
                     SemanticRelationshipKind kind) {
  return std::ranges::any_of(scene.relationships, [=](const auto& edge) {
    return edge.from == from && edge.to == to && edge.kind == kind;
  });
}

TEST(BimRoboticsScene, NativeIfcUnitsAndNestedPlacementIncludeGeometrylessSemantics) {
  const auto metresModel = container::geometry::ifc::LoadFromStep(semanticIfcScene(false));
  const auto millimetresModel = container::geometry::ifc::LoadFromStep(semanticIfcScene(true), 2.0f);
  const auto metres = buildRoboticsScene(metresModel, {.sourceNamespace = "building"});
  const auto millimetres = buildRoboticsScene(millimetresModel, {.sourceNamespace = "building"});
  ASSERT_EQ(metres.entities.size(), 6u);
  ASSERT_EQ(millimetres.entities.size(), metres.entities.size());
  ASSERT_TRUE(millimetres.frame.metersPerRendererUnit);
  EXPECT_NEAR(*millimetres.frame.metersPerRendererUnit, 0.5, 1e-7);
  for (const std::string_view id : {"#20", "#21", "#22", "#23", "#24"}) {
    const auto* origin = bySource(metres, id);
    const auto* scaled = bySource(millimetres, id);
    ASSERT_TRUE(origin && scaled) << id;
    ASSERT_TRUE(origin->roboticsWorldFromLocal && scaled->roboticsWorldFromLocal) << id;
    EXPECT_EQ(origin->id, scaled->id);
    const glm::dvec4 expected = id == "#20" ? glm::dvec4(2, -1, 3, 1) : glm::dvec4(3, -1, 3, 1);
    for (glm::length_t axis = 0; axis < 4; ++axis) {
      EXPECT_NEAR((*origin->roboticsWorldFromLocal)[3][axis], expected[axis], 1e-11);
      EXPECT_NEAR((*scaled->roboticsWorldFromLocal)[3][axis], expected[axis], 1e-11);
    }
    EXPECT_TRUE(scaled->representations.empty());
  }
  const auto& storey = *bySource(metres, "#20");
  const auto& room = *bySource(metres, "#21");
  const auto& wall = *bySource(metres, "#22");
  const auto& opening = *bySource(metres, "#23");
  const auto& door = *bySource(metres, "#24");
  const auto* slab = bySource(metres, "#25");
  ASSERT_TRUE(slab);
  EXPECT_EQ(storey.kind, SemanticKind::Storey);
  EXPECT_EQ(room.kind, SemanticKind::Space);
  EXPECT_EQ(wall.kind, SemanticKind::Wall);
  EXPECT_EQ(opening.kind, SemanticKind::Opening);
  EXPECT_EQ(door.kind, SemanticKind::Door);
  EXPECT_EQ(slab->kind, SemanticKind::Slab);
  EXPECT_FALSE(slab->roboticsWorldFromLocal);
  EXPECT_EQ(wall.storeyIds, std::vector{storey.id});
  EXPECT_TRUE(hasRelationship(metres, wall.id, opening.id, SemanticRelationshipKind::Voids));
  EXPECT_TRUE(hasRelationship(metres, opening.id, door.id, SemanticRelationshipKind::Fills));
}

TEST(BimRoboticsScene, AShapeWithoutAnIfcProductDoesNotFabricateAPlacement) {
  const auto model = container::geometry::ifc::LoadFromStep(R"ifc(ISO-10303-21;
DATA;
#1=IFCCARTESIANPOINTLIST3D(((0.,0.,0.),(1.,0.,0.),(0.,1.,0.)));
#2=IFCTRIANGULATEDFACESET(#1,$,.F.,((1,2,3)),$);
ENDSEC;
END-ISO-10303-21;
)ifc");
  ASSERT_FALSE(model.elements.empty());
  const auto scene = buildRoboticsScene(model, {.sourceNamespace = "geometry-only"});
  EXPECT_TRUE(scene.entities.empty());
  EXPECT_TRUE(std::ranges::any_of(scene.diagnostics, [](const auto& diagnostic) {
    return diagnostic.sourceId == "#2";
  }));
}

} // namespace
