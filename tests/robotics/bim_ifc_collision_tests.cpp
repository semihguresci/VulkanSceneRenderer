#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/robotics/BimCollisionGeometry.h"
#include "Container/robotics/RoboticsScene.h"

#include <gtest/gtest.h>

#include <cmath>

namespace {

using namespace container::robotics;

constexpr char wallWithOpening[] = R"ifc(ISO-10303-21;
DATA;
#1=IFCSIUNIT(*,.LENGTHUNIT.,.MILLI.,.METRE.);
#10=IFCCARTESIANPOINT((0.,0.,0.));
#11=IFCDIRECTION((0.,0.,1.));
#12=IFCDIRECTION((1.,0.,0.));
#13=IFCAXIS2PLACEMENT3D(#10,#11,#12);
#14=IFCLOCALPLACEMENT($,#13);
#20=IFCCARTESIANPOINT((0.,0.,0.));
#21=IFCCARTESIANPOINT((1000.,0.,0.));
#22=IFCCARTESIANPOINT((1000.,100.,0.));
#23=IFCCARTESIANPOINT((0.,100.,0.));
#24=IFCPOLYLINE((#20,#21,#22,#23,#20));
#25=IFCARBITRARYCLOSEDPROFILEDEF(.AREA.,$,#24);
#26=IFCEXTRUDEDAREASOLID(#25,#13,#11,1000.);
#27=IFCSHAPEREPRESENTATION($,'Body','SweptSolid',(#26));
#28=IFCPRODUCTDEFINITIONSHAPE($,$,(#27));
#29=IFCWALL('wall-guid',$,$,$,$,#14,#28,$,$);
#30=IFCCARTESIANPOINT((250.,0.,250.));
#31=IFCAXIS2PLACEMENT3D(#30,#11,#12);
#32=IFCLOCALPLACEMENT(#14,#31);
#40=IFCCARTESIANPOINT((0.,0.,0.));
#41=IFCCARTESIANPOINT((500.,0.,0.));
#42=IFCCARTESIANPOINT((500.,100.,0.));
#43=IFCCARTESIANPOINT((0.,100.,0.));
#44=IFCPOLYLINE((#40,#41,#42,#43,#40));
#45=IFCARBITRARYCLOSEDPROFILEDEF(.AREA.,$,#44);
#46=IFCEXTRUDEDAREASOLID(#45,#13,#11,500.);
#47=IFCSHAPEREPRESENTATION($,'Body','SweptSolid',(#46));
#48=IFCPRODUCTDEFINITIONSHAPE($,$,(#47));
#49=IFCOPENINGELEMENT('opening-guid',$,$,$,$,#32,#48,$);
#50=IFCRELVOIDSELEMENT('void-guid',$,$,$,#29,#49);
ENDSEC;
END-ISO-10303-21;
)ifc";

bool intersectsWall(const BimCollider& wall, double y, double z) {
  const glm::dvec3 start(-1, y, z), direction(1, 0, 0);
  const auto& mesh = *wall.mesh;
  for (size_t i = 0; i < mesh.indices.size(); i += 3) {
    const auto a = wall.originMeters + glm::dvec3(mesh.vertices[mesh.indices[i]]);
    const auto ab = wall.originMeters + glm::dvec3(mesh.vertices[mesh.indices[i + 1]]) - a;
    const auto ac = wall.originMeters + glm::dvec3(mesh.vertices[mesh.indices[i + 2]]) - a;
    const auto edge = glm::cross(direction, ac);
    const double determinant = glm::dot(ab, edge);
    if (std::abs(determinant) < 1e-9)
      continue;
    const auto fromA = start - a;
    const double u = glm::dot(fromA, edge) / determinant;
    const auto cross = glm::cross(fromA, ab);
    const double v = glm::dot(direction, cross) / determinant;
    const double distance = glm::dot(ac, cross) / determinant;
    if (u >= 0 && v >= 0 && u + v <= 1 && distance >= 0 && distance <= 2)
      return true;
  }
  return false;
}

TEST(BimCollisionGeometry, PreservesNativeHostOpeningAndExcludesVirtualOpeningGeometry) {
  const auto model = container::geometry::ifc::LoadFromStep(wallWithOpening);
  const auto scene = buildRoboticsScene(model, {.sourceNamespace = "opening"});
  const auto collision = cookBimCollisionGeometry(model, scene);
  ASSERT_EQ(collision.colliders.size(), 1u);
  const auto& wall = collision.colliders.front();
  EXPECT_EQ(wall.kind, BimColliderKind::StaticMesh);
  EXPECT_FALSE(wall.supportCandidate);
  ASSERT_TRUE(wall.mesh);
  EXPECT_EQ(wall.mesh->indices.size(), model.meshRanges.front().indexCount);
  EXPECT_TRUE(intersectsWall(wall, -.12, .47));
  EXPECT_FALSE(intersectsWall(wall, -.52, .47));
  const auto optics = cookBimInspectionOpticalGeometry(model, scene);
  ASSERT_EQ(optics.colliders.size(), 1u);
  EXPECT_FALSE(intersectsWall(optics.colliders.front(), -.52, .47));
}

} // namespace
