#include "Container/geometry/IfcxLoader.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <glm/geometric.hpp>

#ifndef CONTAINER_BINARY_DIR
#define CONTAINER_BINARY_DIR "."
#endif

namespace {

TEST(IfcxLoader, CancelledImportDoesNotReadOrParse) {
  std::stop_source cancellation;
  cancellation.request_stop();
  const auto stop = cancellation.get_token();
  EXPECT_THROW((void)container::geometry::ifcx::LoadFromJson("invalid source", 1.0f, stop),
               container::util::ModelImportCancelled);
  EXPECT_THROW((void)container::geometry::ifcx::LoadFromFile("", 1.0f, stop),
               container::util::ModelImportCancelled);
}

TEST(IfcxLoader, SemanticFeedRetainsNonDrawableAndHiddenProducts) {
  constexpr auto source = R"json({"data":[
    {"path":"project","attributes":{"bsi::ifc::class":"IfcProject"},
     "children":{"Storey":"storey"}},
    {"path":"storey","attributes":{"bsi::ifc::class":"IfcBuildingStorey",
       "bsi::ifc::globalId":"storey-guid","bsi::ifc::name":"Ground"},
     "children":{"Room":"room","Wall":"wall","Hidden":"hidden"}},
    {"path":"room","attributes":{"bsi::ifc::class":"IfcSpace"}},
    {"path":"wall","attributes":{"bsi::ifc::class":"IfcWall"},
     "children":{"Body":"mesh"}},
    {"path":"hidden","attributes":{"bsi::ifc::class":"IfcDoor",
       "usd::usdgeom::visibility":{"visibility":"invisible"}}},
    {"path":"mesh","attributes":{"usd::usdgeom::mesh":{
       "faceVertexIndices":[0,1,2],"points":[[0,0,0],[1,0,0],[0,1,0]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source);
  ASSERT_EQ(model.semanticProducts.size(), 5u);
  ASSERT_EQ(model.semanticRelationships.size(), 4u);
  for (const auto &relationship : model.semanticRelationships)
    EXPECT_EQ(relationship.kind,
              container::geometry::dotbim::SemanticRelationshipKind::Child);
  const auto room = std::ranges::find(model.semanticProducts, "IfcSpace",
      &container::geometry::dotbim::SemanticProduct::type);
  ASSERT_NE(room, model.semanticProducts.end());
  EXPECT_EQ(room->sourceId, "project/storey/room");
  EXPECT_TRUE(room->guid.empty());
  EXPECT_TRUE(room->isComposedOccurrence);
  EXPECT_TRUE(room->hasPlacement);
  const auto storey = std::ranges::find(model.semanticProducts, "IfcBuildingStorey",
      &container::geometry::dotbim::SemanticProduct::type);
  ASSERT_NE(storey, model.semanticProducts.end());
  EXPECT_EQ(storey->guid, "storey-guid");
  EXPECT_EQ(storey->name, "Ground");
  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_EQ(model.elements.front().sourceId, "project/storey/wall/mesh");
  EXPECT_EQ(model.elements.front().semanticSourceId, "project/storey/wall");
  EXPECT_FALSE(model.unitMetadata.hasMetersPerUnit);
}

TEST(IfcxLoader, SpaceBoundaryReferencesResolveOnlyUnambiguousPhysicalProducts) {
  constexpr auto source = R"json({"data":[
    {"path":"ground","attributes":{"bsi::ifc::class":"IfcBuildingStorey"},
      "children":{"RoomA":"room-a","RoomB":"room-b","Door":"door","RepeatedDoor":"reused"}},
    {"path":"upper","attributes":{"bsi::ifc::class":"IfcBuildingStorey"},
      "children":{"RepeatedDoor":"reused"}},
    {"path":"room-a","attributes":{"bsi::ifc::class":"IfcSpace"}},
    {"path":"room-b","attributes":{"bsi::ifc::class":"IfcSpace"}},
    {"path":"door","attributes":{"bsi::ifc::class":"IfcDoor"}},
    {"path":"other-door","attributes":{"bsi::ifc::class":"IfcDoor"}},
    {"path":"reused","attributes":{"bsi::ifc::class":"IfcDoor"}},
    {"path":"virtual","attributes":{"bsi::ifc::class":"IfcVirtualElement"}},
    {"path":"boundary-a","attributes":{"bsi::ifc::spaceBoundary":{
      "relatingspace":{"ref":"room-a"},"relatedelement":{"ref":"door"}}}},
    {"path":"boundary-b","attributes":{"bsi::ifc::spaceBoundary":{
      "relatingspace":{"ref":"room-b"},"relatedelement":{"ref":"door"}}}},
    {"path":"boundary-reused","attributes":{"bsi::ifc::spaceBoundary":{
      "relatingspace":{"ref":"room-a"},"relatedelement":{"ref":"reused"}}}},
    {"path":"boundary-malformed","attributes":{"bsi::ifc::spaceBoundary":{
      "relatingspace":{"ref":"room-a"},"relatedelement":"other-door"}}},
    {"path":"boundary-virtual","attributes":{"bsi::ifc::spaceBoundary":{
      "relatingspace":{"ref":"room-a"},"relatedelement":{"ref":"virtual"}}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source);
  using container::geometry::dotbim::SemanticRelationship;
  using container::geometry::dotbim::SemanticRelationshipKind;
  EXPECT_EQ(std::ranges::count(model.semanticRelationships, SemanticRelationshipKind::SpaceBoundary,
                              &SemanticRelationship::kind), 2);
  for (const auto *room : {"ground/room-a", "ground/room-b"})
    EXPECT_TRUE(std::ranges::any_of(model.semanticRelationships, [room](const auto &relationship) {
      return relationship.kind == SemanticRelationshipKind::SpaceBoundary &&
             relationship.fromSourceId == room && relationship.toSourceId == "ground/door";
    }));
}

TEST(IfcxLoader, SemanticOccurrencesKeepDoubleNestedMirroredPlacements) {
  constexpr auto source = R"json({"data":[
    {"path":"root","attributes":{"usd::xformop":{"transform":[
       [-1,0,0,0],[0,1,0,0],[0,0,1,0],[10000000.125,2,3,1]]}},
     "children":{"First":"one","Second":"two"}},
    {"path":"one","inherits":["type"],"attributes":{"usd::xformop":{"transform":[
       [1,0,0,0],[0,1,0,0],[0,0,1,0],[0.25,4,5,1]]}}},
    {"path":"two","inherits":["type"],"attributes":{"usd::xformop":{"transform":[
       [1,0,0,0],[0,1,0,0],[0,0,1,0],[0.5,6,7,1]]}}},
    {"path":"type","attributes":{"bsi::ifc::class":"IfcSlab",
       "bsi::ifc::globalId":"shared-authored-guid"},"children":{"Body":"mesh"}},
    {"path":"mesh","attributes":{"usd::usdgeom::mesh":{
       "faceVertexIndices":[0,1,2],"points":[[0,0,0],[1,0,0],[0,1,0]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source, 2.0f);
  ASSERT_EQ(model.semanticProducts.size(), 2u);
  EXPECT_TRUE(model.semanticRelationships.empty());
  ASSERT_EQ(model.elements.size(), 2u);
  const auto first = std::ranges::find(model.semanticProducts, "root/one",
      &container::geometry::dotbim::SemanticProduct::sourceId);
  ASSERT_NE(first, model.semanticProducts.end());
  EXPECT_EQ(first->guid, "shared-authored-guid");
  EXPECT_TRUE(first->hasPlacement);
  EXPECT_DOUBLE_EQ(first->transform[3].x, 19999999.75);
  EXPECT_DOUBLE_EQ(first->transform[3].y, 16.0);
  EXPECT_DOUBLE_EQ(first->transform[3].z, -12.0);
  EXPECT_DOUBLE_EQ(first->transform[0].x, -2.0);
  EXPECT_EQ(model.elements[0].semanticSourceId, "root/one");
  EXPECT_EQ(model.elements[1].semanticSourceId, "root/two");
  EXPECT_NE(model.elements[0].sourceId, model.elements[1].sourceId);
}

TEST(IfcxLoader, SemanticFeedDoesNotInventGuidOrMalformedPlacement) {
  constexpr auto source = R"json({"data":[
    {"path":"12345678-1234-1234-1234-123456789abc",
     "attributes":{"bsi::ifc::class":"IfcOpeningElement",
       "usd::xformop":{"transform":[[1,0],[0,1]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source);
  ASSERT_EQ(model.semanticProducts.size(), 1u);
  EXPECT_TRUE(model.semanticProducts.front().guid.empty());
  EXPECT_FALSE(model.semanticProducts.front().hasPlacement);
  EXPECT_TRUE(model.semanticRelationships.empty());
}

TEST(IfcxLoader, SemanticFeedOwnsUntypedDrawablesWithoutInventingGuidOrUnits) {
  constexpr auto source = R"json({"data":[
    {"path":"cloud","attributes":{
       "usd::xformop":{"transform":[
         [1,0,0,0],[0,1,0,0],[0,0,1,0],[2,3,4,1]]},
       "points::array":{"positions":[[0,0,0],[1,0,0]]}}},
    {"path":"product","attributes":{"bsi::ifc::class":"IfcWall"},
     "children":{"Body":"mesh"}},
    {"path":"mesh","attributes":{"usd::usdgeom::mesh":{
       "faceVertexIndices":[0,1,2],"points":[[0,0,0],[1,0,0],[0,1,0]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source);
  ASSERT_EQ(model.semanticProducts.size(), 2u);
  ASSERT_EQ(model.elements.size(), 2u);
  const auto cloud = std::ranges::find(model.semanticProducts, "cloud",
      &container::geometry::dotbim::SemanticProduct::sourceId);
  ASSERT_NE(cloud, model.semanticProducts.end());
  EXPECT_TRUE(cloud->type.empty());
  EXPECT_TRUE(cloud->guid.empty());
  EXPECT_TRUE(cloud->isComposedOccurrence);
  EXPECT_TRUE(cloud->hasPlacement);
  EXPECT_EQ(cloud->transform[3], glm::dvec4(2, 4, -3, 1));
  const auto drawable = std::ranges::find(model.elements, "cloud",
      &container::geometry::dotbim::Element::sourceId);
  ASSERT_NE(drawable, model.elements.end());
  EXPECT_EQ(drawable->semanticSourceId, "cloud");
  EXPECT_EQ(drawable->guid, "cloud"); // Preserve the legacy render identity.
  const auto mesh = std::ranges::find(model.elements, "product/mesh",
      &container::geometry::dotbim::Element::sourceId);
  ASSERT_NE(mesh, model.elements.end());
  EXPECT_EQ(mesh->semanticSourceId, "product");
  EXPECT_FALSE(model.unitMetadata.hasSourceUnits);
  EXPECT_FALSE(model.unitMetadata.hasMetersPerUnit);
  EXPECT_TRUE(model.semanticRelationships.empty());
}

std::string readTextFile(const std::filesystem::path &path) {
  std::ifstream file(path, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(file)),
                   std::istreambuf_iterator<char>());
  return text;
}

std::string lowerAscii(std::string value) {
  std::ranges::transform(value, value.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return value;
}

bool startsWith(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() &&
         value.substr(0, prefix.size()) == prefix;
}

bool downloadedIfc5SampleLooksRenderable(const std::filesystem::path &path) {
  const std::string text = readTextFile(path);
  if (text.find("usd::usdgeom::mesh") != std::string::npos ||
      text.find("usd::usdgeom::basiscurves") != std::string::npos ||
      text.find("points::array") != std::string::npos ||
      text.find("points::base64") != std::string::npos ||
      text.find("pcd::base64") != std::string::npos) {
    return true;
  }

  const std::string stem = lowerAscii(path.stem().string());
  return stem.find("-add-") != std::string::npos ||
         startsWith(stem, "add-") ||
         lowerAscii(path.parent_path().filename().string()) == "advanced";
}

TEST(IfcxLoader, ParsesUsdMeshWithInheritedMetadataAndTransform) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "product",
      "children": { "Body": "mesh" },
      "attributes": {
        "usd::xformop": {
          "transform": [
            [1, 0, 0, 0],
            [0, 1, 0, 0],
            [0, 0, 1, 0],
            [2, 3, 4, 1]
          ]
        },
        "bsi::ifc::globalId": "wall-guid",
        "bsi::ifc::class": { "code": "IfcWall" },
        "bsi::ifc::name": "North Wall",
        "bsi::ifc::objectType": "Basic Wall",
        "bsi::ifc::storeyName": "Level 01",
        "bsi::ifc::storeyId": "storey-guid",
        "bsi::ifc::materialName": "Concrete",
        "bsi::ifc::materialCategory": "Structural",
        "bsi::ifc::discipline": "Architecture",
        "bsi::ifc::phase": "New construction",
        "bsi::ifc::Pset_WallCommon::FireRating": "2h",
        "bsi::ifc::Pset_WallCommon::LoadBearing": true,
        "bsi::ifc::Pset_WallCommon::AcousticRating": "Rw40",
        "bsi::ifc::classification::Uniclass2015": "Ss_25_10_30",
        "bsi::ifc::sourceUpAxis": "Z",
        "bsi::ifc::projectedCRS::name": "EPSG test CRS",
        "bsi::ifc::projectedCRS::epsg": 1234,
        "bsi::ifc::mapConversion::eastings": 1000.0,
        "bsi::ifc::mapConversion::northings": 2000.0,
        "bsi::ifc::mapConversion::orthogonalHeight": 12.5,
        "bsi::ifc::status": "Existing",
        "bsi::ifc::presentation::diffuseColor": [0.2, 0.4, 0.6],
        "bsi::ifc::presentation::opacity": 0.5
      }
    },
    {
      "path": "mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson, 2.0f);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_EQ(model.vertices.size(), 3u);
  EXPECT_EQ(model.indices.size(), 3u);
  EXPECT_FALSE(model.unitMetadata.hasSourceUnits);
  EXPECT_FALSE(model.unitMetadata.hasMetersPerUnit);
  EXPECT_TRUE(model.unitMetadata.hasImportScale);
  EXPECT_NEAR(model.unitMetadata.importScale, 2.0f, 1.0e-6f);
  EXPECT_TRUE(model.unitMetadata.hasEffectiveImportScale);
  EXPECT_NEAR(model.unitMetadata.effectiveImportScale, 2.0f, 1.0e-6f);
  EXPECT_TRUE(model.georeferenceMetadata.hasSourceUpAxis);
  EXPECT_EQ(model.georeferenceMetadata.sourceUpAxis, "Z");
  EXPECT_TRUE(model.georeferenceMetadata.hasCoordinateOffset);
  EXPECT_NEAR(model.georeferenceMetadata.coordinateOffset.x, 1000.0, 1.0e-9);
  EXPECT_NEAR(model.georeferenceMetadata.coordinateOffset.y, 2000.0, 1.0e-9);
  EXPECT_NEAR(model.georeferenceMetadata.coordinateOffset.z, 12.5, 1.0e-9);
  EXPECT_EQ(model.georeferenceMetadata.crsName, "EPSG test CRS");
  EXPECT_EQ(model.georeferenceMetadata.crsAuthority, "EPSG");
  EXPECT_EQ(model.georeferenceMetadata.crsCode, "1234");
  EXPECT_NEAR(model.elements[0].transform[3].x, 4.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].transform[3].y, 8.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].transform[3].z, -6.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].transform[0].x, 2.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].transform[1].z, -2.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].transform[2].y, 2.0f, 1.0e-6f);
  EXPECT_EQ(model.elements[0].guid, "wall-guid");
  EXPECT_EQ(model.elements[0].type, "IfcWall");
  EXPECT_EQ(model.elements[0].displayName, "North Wall");
  EXPECT_EQ(model.elements[0].objectType, "Basic Wall");
  EXPECT_EQ(model.elements[0].storeyName, "Level 01");
  EXPECT_EQ(model.elements[0].storeyId, "storey-guid");
  EXPECT_EQ(model.elements[0].materialName, "Concrete");
  EXPECT_EQ(model.elements[0].materialCategory, "Structural");
  EXPECT_EQ(model.elements[0].discipline, "Architecture");
  EXPECT_EQ(model.elements[0].phase, "New construction");
  EXPECT_EQ(model.elements[0].fireRating, "2h");
  EXPECT_EQ(model.elements[0].loadBearing, "true");
  EXPECT_EQ(model.elements[0].status, "Existing");
  EXPECT_EQ(model.elements[0].sourceId, "product/mesh");
  const auto acousticIt = std::ranges::find_if(
      model.elements[0].properties, [](const auto &property) {
        return property.set == "Pset_WallCommon" &&
               property.name == "AcousticRating";
      });
  ASSERT_NE(acousticIt, model.elements[0].properties.end());
  EXPECT_EQ(acousticIt->value, "Rw40");
  EXPECT_EQ(acousticIt->category, "pset");
  const auto classificationIt = std::ranges::find_if(
      model.elements[0].properties, [](const auto &property) {
        return property.category == "classification" &&
               property.name == "Uniclass2015";
      });
  ASSERT_NE(classificationIt, model.elements[0].properties.end());
  EXPECT_EQ(classificationIt->value, "Ss_25_10_30");
  EXPECT_NEAR(model.elements[0].color.r, 0.2f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.g, 0.4f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.b, 0.6f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.a, 0.5f, 1.0e-6f);
  EXPECT_NEAR(glm::length(model.vertices[0].normal), 1.0f, 1.0e-6f);
}

TEST(IfcxLoader, LiftsLineMarkingSurfaceFeaturesOffHostSurface) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "course",
      "children": {
        "Body": "course-mesh",
        "road - line marking": "line-marking"
      },
      "attributes": {
        "bsi::ifc::class": { "code": "IfcCourse" }
      }
    },
    {
      "path": "course-mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2, 1, 0, 3],
          "points": [[0, 0, 0], [2, 0, 0], [2, 1, 0], [0, 1, 0]]
        }
      }
    },
    {
      "path": "line-marking",
      "children": { "Body": "marking-mesh" },
      "attributes": {
        "bsi::ifc::class": { "code": "IfcSurfaceFeatureLINEMARKING" }
      }
    },
    {
      "path": "marking-mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2, 1, 0, 3],
          "points": [[0, 0, 0], [1, 0, 0], [1, 0.1, 0], [0, 0.1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 2u);
  const auto courseIt = std::ranges::find_if(model.elements, [](const auto &e) {
    return e.type == "IfcCourse";
  });
  const auto markingIt =
      std::ranges::find_if(model.elements, [](const auto &e) {
        return e.type == "IfcSurfaceFeatureLINEMARKING";
      });
  ASSERT_NE(courseIt, model.elements.end());
  ASSERT_NE(markingIt, model.elements.end());
  EXPECT_NEAR(courseIt->transform[3].y, 0.0f, 1.0e-6f);
  EXPECT_GT(markingIt->transform[3].y, courseIt->transform[3].y);
  EXPECT_NEAR(markingIt->transform[3].y, 0.002f, 1.0e-6f);
}

TEST(IfcxLoader, TriangulatesPolygonCountsAndSkipsInvisibleMeshes) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "quad",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexCounts": [4],
          "faceVertexIndices": [0, 1, 2, 3],
          "points": [[0, 0, 0], [1, 0, 0], [1, 1, 0], [0, 1, 0]]
        }
      }
    },
    {
      "path": "hidden",
      "attributes": {
        "usd::usdgeom::visibility": { "visibility": "invisible" },
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [0, 1, 0], [0, 0, 1]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_EQ(model.indices.size(), 6u);
  EXPECT_EQ(model.vertices.size(), 6u);
}

TEST(IfcxLoader, AppliesInheritedMaterialPresentation) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "mat-gray",
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [0.35, 0.45, 0.55],
        "bsi::ifc::presentation::opacity": 0.6
      }
    },
    {
      "path": "mesh",
      "inherits": { "material": "mat-gray" },
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_NEAR(model.elements[0].color.r, 0.35f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.g, 0.45f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.b, 0.55f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.a, 0.6f, 1.0e-6f);
}

TEST(IfcxLoader, InstancesInheritedTypeGeometry) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "window-type",
      "attributes": {
        "usd::xformop": {
          "transform": [
            [1, 0, 0, 0],
            [0, 1, 0, 0],
            [0, 0, 1, 0],
            [10, 0, 0, 1]
          ]
        }
      },
      "children": { "Body": "shared-mesh" }
    },
    {
      "path": "shared-mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    },
    {
      "path": "window-a",
      "inherits": { "windowType": "window-type" },
      "attributes": {
        "usd::xformop": {
          "transform": [
            [1, 0, 0, 0],
            [0, 1, 0, 0],
            [0, 0, 1, 0],
            [1, 0, 0, 1]
          ]
        }
      }
    },
    {
      "path": "window-b",
      "inherits": { "windowType": "window-type" },
      "attributes": {
        "usd::xformop": {
          "transform": [
            [1, 0, 0, 0],
            [0, 1, 0, 0],
            [0, 0, 1, 0],
            [3, 0, 0, 1]
          ]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.elements.size(), 2u);
  std::vector<float> xTranslations{
      model.elements[0].transform[3].x,
      model.elements[1].transform[3].x,
  };
  std::ranges::sort(xTranslations);
  EXPECT_NEAR(xTranslations[0], 11.0f, 1.0e-6f);
  EXPECT_NEAR(xTranslations[1], 13.0f, 1.0e-6f);
}

TEST(IfcxLoader, InstancePresentationOverridesInheritedTypeDefaults) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "door-type",
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [1.0, 0.0, 0.0]
      },
      "children": { "Body": "shared-mesh" }
    },
    {
      "path": "shared-mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    },
    {
      "path": "door-instance",
      "inherits": { "doorType": "door-type" },
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [0.0, 0.0, 1.0]
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_NEAR(model.elements[0].color.r, 0.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.g, 0.0f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.b, 1.0f, 1.0e-6f);
}

TEST(IfcxLoader, MapsInheritedGltfMaterial) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "mat-pbr",
      "attributes": {
        "gltf::material": {
          "pbrMetallicRoughness": {
            "baseColorFactor": [0.1, 0.2, 0.3, 0.4],
            "metallicFactor": 0.7,
            "roughnessFactor": 0.25,
            "baseColorTexture": "textures/base.png",
            "metallicRoughnessTexture": "textures/mr.png"
          },
          "normalTexture": {
            "texture": "textures/normal.png",
            "scale": 0.5
          },
          "occlusionTexture": {
            "texture": "textures/ao.png",
            "strength": 0.6
          },
          "emissiveTexture": "textures/emissive.png",
          "emissiveFactor": [0.8, 0.7, 0.6],
          "alphaMode": "Blend",
          "alphaCutoff": 0.35,
          "doubleSided": true
        }
      }
    },
    {
      "path": "mesh",
      "inherits": { "material": "mat-pbr" },
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 1u);
  ASSERT_EQ(model.materials.size(), 1u);
  EXPECT_EQ(model.elements[0].materialIndex, 0u);
  EXPECT_NEAR(model.elements[0].color.r, 0.1f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.g, 0.2f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.b, 0.3f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.a, 0.4f, 1.0e-6f);
  EXPECT_TRUE(model.elements[0].doubleSided);
  const auto &material = model.materials[0].pbr;
  EXPECT_NEAR(material.metallicFactor, 0.7f, 1.0e-6f);
  EXPECT_NEAR(material.roughnessFactor, 0.25f, 1.0e-6f);
  EXPECT_NEAR(material.normalTextureScale, 0.5f, 1.0e-6f);
  EXPECT_NEAR(material.occlusionStrength, 0.6f, 1.0e-6f);
  EXPECT_NEAR(material.emissiveColor.r, 0.8f, 1.0e-6f);
  EXPECT_NEAR(material.alphaCutoff, 0.35f, 1.0e-6f);
  EXPECT_EQ(material.alphaMode, container::material::AlphaMode::Blend);
  EXPECT_FALSE(model.materials[0].texturePaths.baseColor.empty());
  EXPECT_FALSE(model.materials[0].texturePaths.metallicRoughness.empty());
  EXPECT_FALSE(model.materials[0].texturePaths.normal.empty());
  EXPECT_FALSE(model.materials[0].texturePaths.occlusion.empty());
  EXPECT_FALSE(model.materials[0].texturePaths.emissive.empty());
}

TEST(IfcxLoader, PreservesPresentationOpacityOnGltfMaterials) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "mat-glass",
      "attributes": {
        "gltf::material": {
          "pbrMetallicRoughness": {
            "baseColorFactor": [0.7, 0.8, 0.9, 1.0],
            "roughnessFactor": 0.05
          },
          "alphaMode": "Opaque",
          "doubleSided": true
        },
        "bsi::ifc::presentation::opacity": 0.35
      }
    },
    {
      "path": "opaque-panel",
      "inherits": { "material": "mat-glass" },
      "attributes": {
        "bsi::ifc::presentation::opacity": 1.0,
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    },
    {
      "path": "translucent-panel-a",
      "inherits": { "material": "mat-glass" },
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[2, 0, 0], [3, 0, 0], [2, 1, 0]]
        }
      }
    },
    {
      "path": "translucent-panel-b",
      "inherits": { "material": "mat-glass" },
      "attributes": {
        "bsi::ifc::presentation::opacity": 0.35,
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[4, 0, 0], [5, 0, 0], [4, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 3u);
  ASSERT_EQ(model.materials.size(), 2u);
  const auto findPanel = [&model](std::string_view sourceId) {
    return std::ranges::find_if(model.elements, [sourceId](const auto &element) {
      return element.sourceId == sourceId;
    });
  };
  const auto opaquePanel = findPanel("opaque-panel");
  const auto translucentPanelA = findPanel("translucent-panel-a");
  const auto translucentPanelB = findPanel("translucent-panel-b");
  ASSERT_NE(opaquePanel, model.elements.end());
  ASSERT_NE(translucentPanelA, model.elements.end());
  ASSERT_NE(translucentPanelB, model.elements.end());

  ASSERT_LT(opaquePanel->materialIndex, model.materials.size());
  ASSERT_LT(translucentPanelA->materialIndex, model.materials.size());
  EXPECT_NE(opaquePanel->materialIndex, translucentPanelA->materialIndex);
  EXPECT_EQ(translucentPanelA->materialIndex, translucentPanelB->materialIndex);

  const auto expectPanelColor = [](const glm::vec4 &color, float opacity) {
    EXPECT_NEAR(color.r, 0.7f, 1.0e-6f);
    EXPECT_NEAR(color.g, 0.8f, 1.0e-6f);
    EXPECT_NEAR(color.b, 0.9f, 1.0e-6f);
    EXPECT_NEAR(color.a, opacity, 1.0e-6f);
  };
  EXPECT_TRUE(opaquePanel->doubleSided);
  EXPECT_TRUE(translucentPanelA->doubleSided);
  EXPECT_TRUE(translucentPanelB->doubleSided);
  expectPanelColor(opaquePanel->color, 1.0f);
  expectPanelColor(translucentPanelA->color, 0.35f);
  expectPanelColor(translucentPanelB->color, 0.35f);

  const auto &sourceMaterial = model.materials[opaquePanel->materialIndex].pbr;
  const auto &opacityVariant = model.materials[translucentPanelA->materialIndex].pbr;
  EXPECT_EQ(sourceMaterial.alphaMode, container::material::AlphaMode::Opaque);
  EXPECT_EQ(opacityVariant.alphaMode, container::material::AlphaMode::Blend);
  EXPECT_TRUE(sourceMaterial.doubleSided);
  EXPECT_TRUE(opacityVariant.doubleSided);
  EXPECT_NEAR(sourceMaterial.roughnessFactor, 0.05f, 1.0e-6f);
  EXPECT_NEAR(opacityVariant.roughnessFactor, 0.05f, 1.0e-6f);
  expectPanelColor(sourceMaterial.baseColor, 1.0f);
  expectPanelColor(opacityVariant.baseColor, 0.35f);
}

TEST(IfcxLoader, LoadsBasisCurvesAndPointArrays) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "root",
      "children": {
        "Axis": "curve",
        "Survey": "points"
      }
    },
    {
      "path": "curve",
      "attributes": {
        "usd::usdgeom::basiscurves": {
          "curveVertexCounts": [2, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0], [0, 1, 1]]
        }
      }
    },
    {
      "path": "points",
      "attributes": {
        "points::array": {
          "positions": [[0, 0, 0], [1, 1, 1]],
          "colors": [[1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  EXPECT_EQ(model.meshRanges.size(), 2u);
  ASSERT_EQ(model.nativeCurveRanges.size(), 1u);
  ASSERT_EQ(model.nativePointRanges.size(), 1u);
  EXPECT_EQ(model.nativeCurveRanges[0].indexCount, 4u);
  EXPECT_EQ(model.nativePointRanges[0].indexCount, 2u);
  ASSERT_EQ(model.elements.size(), 2u);
  EXPECT_TRUE(std::ranges::any_of(model.elements, [](const auto &element) {
    return element.geometryKind ==
           container::geometry::dotbim::GeometryKind::Curves;
  }));
  EXPECT_TRUE(std::ranges::any_of(model.elements, [](const auto &element) {
    return element.geometryKind ==
           container::geometry::dotbim::GeometryKind::Points;
  }));
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
}

TEST(IfcxLoader, SurveyCurvesKeepPickableStrokesAndPreciseInstancePlacements) {
  // At this northing a float cannot distinguish centimetre offsets.
  constexpr auto source = R"json({"data":[
    {"path":"first","attributes":{"bsi::ifc::class":"IfcBorehole"},
     "children":{"Axis":"axis"}},
    {"path":"second","attributes":{"bsi::ifc::class":"IfcBorehole",
      "usd::xformop":{"transform":[[1,0,0,0],[0,1,0,0],[0,0,1,0],[10,20,3,1]]}},
     "children":{"Axis":"axis"}},
    {"path":"axis","attributes":{"usd::usdgeom::basiscurves":{
      "points":[[1166184.11,4888296.167,546.00963],[1166184.11,4888296.167,517.34363]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source, 2.f);
  ASSERT_EQ(model.elements.size(), 2u);
  ASSERT_EQ(model.nativeCurveRanges.size(), 1u);
  ASSERT_EQ(model.meshRanges.size(), 1u);
  const auto point = [&](size_t i) { return model.vertices.at(model.indices.at(i)).position; };
  const auto &mesh = model.meshRanges.front();
  ASSERT_EQ(mesh.indexCount, 36u);
  for (size_t i = mesh.firstIndex; i < mesh.firstIndex + mesh.indexCount; i += 3)
    EXPECT_GT(glm::length(glm::cross(point(i + 1) - point(i), point(i + 2) - point(i))), 0.f);
  const auto &axis = model.nativeCurveRanges.front();
  ASSERT_EQ(axis.indexCount, 2u);
  for (const auto &element : model.elements) {
    ASSERT_TRUE(element.authoredPlacement);
    ASSERT_TRUE(element.authoredPlacement->rendererWorldFromLocal);
    const auto &placement = *element.authoredPlacement->rendererWorldFromLocal;
    const auto shift = element.sourceId == "second/axis"
                           ? glm::dvec3(10, 3, -20) : glm::dvec3(0);
    for (size_t i = 0; i < 2; ++i) {
      const auto p = point(axis.firstIndex + i);
      const glm::dvec3 expected(1166184.11, i ? 517.34363 : 546.00963, -4888296.167);
      const auto world = glm::dvec3(placement * glm::dvec4(p, 1));
      EXPECT_LT(glm::length(world - 2. * (expected + shift)), 1e-5);
      EXPECT_EQ(element.transform * glm::vec4(p, 1), glm::vec4(glm::vec3(world), 1));
    }
  }
}

TEST(IfcxLoader, ServiceRoutesPreserveSourcePathsAndTheirOwningOccurrence) {
  using namespace container::geometry::dotbim;
  constexpr auto source = R"json({"data":[
    {"path":"root","children":{"Pipe":"pipe","Cable":"cable","Cubic":"cubic"}},
    {"path":"pipe","attributes":{"bsi::ifc::class":"IfcPipeSegment",
       "bsi::ifc::globalId":"pipe-guid", "bsi::ifc::storeyName":"Level 1",
       "usd::xformop":{"transform":[[1,0,0,0],[0,1,0,0],[0,0,1,0],[2,1,0.5,1]]}},
      "children":{"Axis":"axis","Body":"mesh"}},
    {"path":"cable","attributes":{"bsi::ifc::class":"IfcCableCarrierSegment"},
      "children":{"Body":"mesh"}},
    {"path":"cubic","attributes":{"bsi::ifc::class":"IfcCableSegment",
       "usd::usdgeom::basiscurves":{"type":"cubic", "points":[[0,0,0],[1,0,1],[2,0,1],[3,0,0]]}}},
    {"path":"axis","attributes":{"usd::usdgeom::basiscurves":{
       "type":"linear", "curveVertexCounts":[2,2],
       "points":[[0,0,2],[4,0,3],[6,1,4],[8,1,5]]}}},
    {"path":"mesh","attributes":{"usd::usdgeom::mesh":{
       "faceVertexIndices":[0,1,2],"points":[[0,0,0],[1,0,0],[0,1,0]]}}}
  ]})json";
  const auto model = container::geometry::ifcx::LoadFromJson(source);
  ASSERT_EQ(model.elements.size(), 4u);
  const auto axis = std::ranges::find(model.elements, "root/pipe/axis", &Element::sourceId);
  const auto pipe = std::ranges::find(model.elements, "root/pipe/mesh", &Element::sourceId);
  const auto cable = std::ranges::find(model.elements, "root/cable/mesh", &Element::sourceId);
  const auto cubic = std::ranges::find(model.elements, "root/cubic", &Element::sourceId);
  ASSERT_NE(axis, model.elements.end());
  ASSERT_NE(pipe, model.elements.end());
  ASSERT_NE(cable, model.elements.end());
  ASSERT_NE(cubic, model.elements.end());
  EXPECT_EQ(axis->serviceRouteDiscipline, ServiceRouteDiscipline::Plumbing);
  EXPECT_EQ(axis->semanticSourceId, "root/pipe");
  EXPECT_EQ(axis->semanticSourceId, pipe->semanticSourceId);
  EXPECT_EQ(axis->guid, "pipe-guid");
  EXPECT_EQ(axis->storeyName, "Level 1");
  EXPECT_EQ(axis->authoredServiceRouteSegmentPoints,
            (std::vector<glm::vec3>{{0, 0, 2}, {4, 0, 3}, {6, 1, 4}, {8, 1, 5}}));
  ASSERT_EQ(axis->authoredServiceRouteSegmentPoints.size(), 4u);
  EXPECT_EQ(axis->transform * glm::vec4(axis->authoredServiceRouteSegmentPoints[0], 1),
            glm::vec4(2, 2.5f, -1, 1));
  EXPECT_EQ(axis->transform * glm::vec4(axis->authoredServiceRouteSegmentPoints[1], 1),
            glm::vec4(6, 3.5f, -1, 1));
  EXPECT_EQ(pipe->serviceRouteDiscipline, ServiceRouteDiscipline::Plumbing);
  EXPECT_EQ(cable->serviceRouteDiscipline, ServiceRouteDiscipline::Electrical);
  EXPECT_TRUE(pipe->authoredServiceRouteSegmentPoints.empty());
  EXPECT_TRUE(cable->authoredServiceRouteSegmentPoints.empty());
  EXPECT_TRUE(cubic->authoredServiceRouteSegmentPoints.empty());
  EXPECT_EQ(cubic->geometryKind, GeometryKind::Curves);
}

TEST(IfcxLoader, NonMeshElementsInheritMetadataThroughReferences) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "curve-meta",
      "attributes": {
        "bsi::ifc::globalId": "curve-guid",
        "bsi::ifc::name": "Alignment Directrix",
        "bsi::ifc::objectType": "Reference Line",
        "sourceId": "curve-source"
      }
    },
    {
      "path": "point-meta",
      "attributes": {
        "bsi::ifc::globalId": "point-guid",
        "bsi::ifc::prop::Name": "Survey Points",
        "bsi::ifc::materialName": "Survey Paint",
        "sourceId": "point-source"
      }
    },
    {
      "path": "curve",
      "inherits": { "metadata": "curve-meta" },
      "attributes": {
        "usd::usdgeom::basiscurves": {
          "points": [[0, 0, 0], [1, 0, 0]]
        }
      }
    },
    {
      "path": "points",
      "inherits": { "metadata": "point-meta" },
      "attributes": {
        "points::array": {
          "positions": [[0, 0, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 2u);
  const auto curveIt = std::ranges::find_if(
      model.elements,
      [](const auto &element) { return element.guid == "curve-guid"; });
  const auto pointsIt = std::ranges::find_if(
      model.elements,
      [](const auto &element) { return element.guid == "point-guid"; });
  ASSERT_NE(curveIt, model.elements.end());
  ASSERT_NE(pointsIt, model.elements.end());
  EXPECT_EQ(curveIt->geometryKind,
            container::geometry::dotbim::GeometryKind::Curves);
  EXPECT_EQ(curveIt->displayName, "Alignment Directrix");
  EXPECT_EQ(curveIt->objectType, "Reference Line");
  EXPECT_EQ(curveIt->sourceId, "curve-source");
  EXPECT_EQ(pointsIt->geometryKind,
            container::geometry::dotbim::GeometryKind::Points);
  EXPECT_EQ(pointsIt->displayName, "Survey Points");
  EXPECT_EQ(pointsIt->materialName, "Survey Paint");
  EXPECT_EQ(pointsIt->sourceId, "point-source");
}

TEST(IfcxLoader, PointCloudColorsComposeWithElementMaterials) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "root",
      "children": {
        "Plain": "plain",
        "Colored": "colored"
      }
    },
    {
      "path": "plain",
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [0.25, 0.5, 0.75],
        "points::array": {
          "positions": [[0, 0, 0]]
        }
      }
    },
    {
      "path": "colored",
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [0.5, 0.5, 0.5],
        "points::array": {
          "positions": [[1, 0, 0], [2, 0, 0]],
          "colors": [[1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.elements.size(), 2u);
  ASSERT_EQ(model.meshRanges.size(), 2u);
  const auto plainIt = std::ranges::find_if(
      model.elements,
      [](const auto &element) { return element.guid == "root/plain"; });
  const auto coloredIt = std::ranges::find_if(
      model.elements,
      [](const auto &element) { return element.guid == "root/colored"; });
  ASSERT_NE(plainIt, model.elements.end());
  ASSERT_NE(coloredIt, model.elements.end());

  const auto rangeForMesh = [&](uint32_t meshId) {
    return std::ranges::find_if(model.meshRanges,
                                [meshId](const auto &range) {
                                  return range.meshId == meshId;
                                });
  };
  const auto plainRange = rangeForMesh(plainIt->meshId);
  const auto coloredRange = rangeForMesh(coloredIt->meshId);
  ASSERT_NE(plainRange, model.meshRanges.end());
  ASSERT_NE(coloredRange, model.meshRanges.end());
  ASSERT_GE(plainRange->indexCount, 1u);
  ASSERT_GE(coloredRange->indexCount, 25u);

  EXPECT_NEAR(plainIt->color.r, 0.25f, 1.0e-6f);
  EXPECT_NEAR(plainIt->color.g, 0.5f, 1.0e-6f);
  EXPECT_NEAR(plainIt->color.b, 0.75f, 1.0e-6f);
  const glm::vec3 plainVertexColor =
      model.vertices[model.indices[plainRange->firstIndex]].color;
  EXPECT_NEAR(plainVertexColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(plainVertexColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(plainVertexColor.b, 1.0f, 1.0e-6f);

  EXPECT_NEAR(coloredIt->color.r, 0.5f, 1.0e-6f);
  EXPECT_NEAR(coloredIt->color.g, 0.5f, 1.0e-6f);
  EXPECT_NEAR(coloredIt->color.b, 0.5f, 1.0e-6f);
  const glm::vec3 firstPointColor =
      model.vertices[model.indices[coloredRange->firstIndex]].color;
  const glm::vec3 secondPointColor =
      model.vertices[model.indices[coloredRange->firstIndex + 24u]].color;
  EXPECT_NEAR(firstPointColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.g, 0.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.b, 0.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.r, 0.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.b, 0.0f, 1.0e-6f);
}

TEST(IfcxLoader, PointCloudArrayColorsStayAlignedByPointIndex) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "points",
      "attributes": {
        "points::array": {
          "positions": [[0, 0, 0], [1, 0, 0], [2, 0, 0]],
          "colors": [[null, 0, 0], [0, 1, 0], [2, -1, 0.5]]
        }
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.nativePointRanges.size(), 1u);
  ASSERT_EQ(model.meshRanges[0].indexCount, 72u);
  ASSERT_EQ(model.nativePointRanges[0].indexCount, 3u);
  const auto pointColor = [&](uint32_t pointIndex) {
    const uint32_t indexOffset =
        model.meshRanges[0].firstIndex + pointIndex * 24u;
    return model.vertices[model.indices[indexOffset]].color;
  };

  const glm::vec3 firstPointColor = pointColor(0u);
  const glm::vec3 secondPointColor = pointColor(1u);
  const glm::vec3 thirdPointColor = pointColor(2u);
  EXPECT_NEAR(firstPointColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.b, 1.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.r, 0.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.b, 0.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.g, 0.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.b, 0.5f, 1.0e-6f);
}

TEST(IfcxLoader, PcdBase64UsesOrganizedWidthHeightPointCount) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "pcd",
      "attributes": {
        "pcd::base64": "IyAuUENEIHYuNwpWRVJTSU9OIC43CkZJRUxEUyB4IHkgeiByZ2IKU0laRSA0IDQgNCA0ClRZUEUgRiBGIEYgVQpDT1VOVCAxIDEgMSAxCldJRFRIIDIKSEVJR0hUIDIKREFUQSBhc2NpaQowIDAgMCAxNjcxMTY4MAoxIDAgMCA2NTI4MAowIDEgMCAyNTUKMSAxIDAgMTY3NzcyMTUK"
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.elements.size(), 1u);
  ASSERT_EQ(model.meshRanges[0].indexCount, 96u);
  const auto pointColor = [&](uint32_t pointIndex) {
    const uint32_t indexOffset =
        model.meshRanges[0].firstIndex + pointIndex * 24u;
    return model.vertices[model.indices[indexOffset]].color;
  };

  const glm::vec3 firstPointColor = pointColor(0u);
  const glm::vec3 secondPointColor = pointColor(1u);
  const glm::vec3 thirdPointColor = pointColor(2u);
  const glm::vec3 fourthPointColor = pointColor(3u);
  EXPECT_NEAR(firstPointColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.g, 0.0f, 1.0e-6f);
  EXPECT_NEAR(firstPointColor.b, 0.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.r, 0.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(secondPointColor.b, 0.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.r, 0.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.g, 0.0f, 1.0e-6f);
  EXPECT_NEAR(thirdPointColor.b, 1.0f, 1.0e-6f);
  EXPECT_NEAR(fourthPointColor.r, 1.0f, 1.0e-6f);
  EXPECT_NEAR(fourthPointColor.g, 1.0f, 1.0e-6f);
  EXPECT_NEAR(fourthPointColor.b, 1.0f, 1.0e-6f);
}

TEST(IfcxLoader, RejectsPointCountsAndCompressedSizesBeforeDecoding) {
  const auto expectInvalid = [](std::string_view base64,
                                std::string_view diagnostic) {
    const std::string json =
        R"({"data":[{"path":"points","attributes":{"pcd::base64":")" +
        std::string(base64) + R"("}}]})";
    try {
      static_cast<void>(container::geometry::ifcx::LoadFromJson(json));
      ADD_FAILURE() << "PCD payload accepted";
    } catch (const std::runtime_error &error) {
      EXPECT_NE(std::string_view(error.what()).find(diagnostic),
                std::string_view::npos) << error.what();
    }
  };

  // ASCII declares UINT64_MAX points with a single row.
  expectInvalid("RklFTERTIHggeSB6ClNJWkUgNCA0IDQKVFlQRSBGIEYgRgpDT1VOVCAxIDEgMQpQ"
                "T0lOVFMgMTg0NDY3NDQwNzM3MDk1NTE2MTUKREFUQSBhc2NpaQowIDAgMAo=",
                "ASCII PCD point count exceeds payload size");
  // Binary declares two points with one complete point in the payload.
  expectInvalid("RklFTERTIHggeSB6ClNJWkUgNCA0IDQKVFlQRSBGIEYgRgpDT1VOVCAxIDEgMQpQ"
                "T0lOVFMgMgpEQVRBIGJpbmFyeQoAAIA/AAAAQAAAQEA=",
                "binary PCD point count exceeds payload size");
  // One LZF input byte claims to expand to 32,760 bytes.
  expectInvalid("RklFTERTIHggeSB6ClNJWkUgNCA0IDQKVFlQRSBGIEYgRgpDT1VOVCAxIDEgMQpQ"
                "T0lOVFMgMjczMApEQVRBIGJpbmFyeV9jb21wcmVzc2VkCgEAAAD4fwAAAA==",
                "exceeds the LZF expansion limit");
}

TEST(IfcxLoader, DecodesCompressedPcdExtendedLzfReferences) {
  constexpr const char *kIfcJson = R"json(
{
  "data": [
    {
      "path": "points",
      "attributes": {
        "pcd::base64": "IyAuUENEIHYwLjcgLSBQb2ludCBDbG91ZCBEYXRhIGZpbGUgZm9ybWF0ClZFUlNJT04gMC43CkZJRUxEUyB4IHkgegpTSVpFIDQgNCA0ClRZUEUgRiBGIEYKQ09VTlQgMSAxIDEKV0lEVEggNQpIRUlHSFQgMQpQT0lOVFMgNQpEQVRBIGJpbmFyeV9jb21wcmVzc2VkCgUAAAA8AAAAAADgMgA="
      }
    }
  ]
}
)json";

  const auto model = container::geometry::ifcx::LoadFromJson(kIfcJson);

  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_EQ(model.nativePointRanges.size(), 1u);
  ASSERT_EQ(model.elements.size(), 1u);
  EXPECT_EQ(model.nativePointRanges[0].indexCount, 5u);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_EQ(model.elements[0].geometryKind,
            container::geometry::dotbim::GeometryKind::Points);
}

TEST(IfcxLoader, ComposesLocalIfcImports) {
  const std::filesystem::path tempDir =
      std::filesystem::temp_directory_path() / "container_ifcx_import_test";
  std::filesystem::remove_all(tempDir);
  std::filesystem::create_directories(tempDir);

  const std::filesystem::path layerDir = tempDir / "layers";
  std::filesystem::create_directories(layerDir);
  const std::filesystem::path base = layerDir / "base.ifcx";
  const std::filesystem::path overlay = tempDir / "overlay.ifcx";
  {
    std::ofstream file(base, std::ios::binary);
    file << R"json(
{
  "data": [
    {
      "path": "product",
      "children": { "Body": "mesh" },
      "attributes": {
        "gltf::material": {
          "pbrMetallicRoughness": {
            "baseColorFactor": [0.9, 0.1, 0.2, 1.0],
            "baseColorTexture": "textures/base.png"
          }
        }
      }
    },
    {
      "path": "mesh",
      "attributes": {
        "usd::usdgeom::mesh": {
          "faceVertexIndices": [0, 1, 2],
          "points": [[0, 0, 0], [1, 0, 0], [0, 1, 0]]
        }
      }
    }
  ]
}
)json";
  }
  {
    std::ofstream file(overlay, std::ios::binary);
    file << R"json(
{
  "imports": [
    { "uri": "layers/base.ifcx" }
  ],
  "data": [
    {
      "path": "product",
      "attributes": {
        "bsi::ifc::presentation::diffuseColor": [0.9, 0.1, 0.2]
      }
    }
  ]
}
)json";
  }

  const auto model = container::geometry::ifcx::LoadFromFile(overlay);

  ASSERT_EQ(model.elements.size(), 1u);
  ASSERT_EQ(model.materials.size(), 1u);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_NEAR(model.elements[0].color.r, 0.9f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.g, 0.1f, 1.0e-6f);
  EXPECT_NEAR(model.elements[0].color.b, 0.2f, 1.0e-6f);
  EXPECT_EQ(model.materials[0].texturePaths.baseColor.path.lexically_normal(),
            (layerDir / "textures" / "base.png").lexically_normal());

  std::filesystem::remove_all(tempDir);
}

TEST(IfcxLoader, LoadsDownloadedBuildingSmartIfc5Sample) {
  const std::filesystem::path sample =
      std::filesystem::path(CONTAINER_BINARY_DIR) / "models" /
      "buildingSMART-IFC5-development" / "examples" / "Hello Wall" /
      "hello-wall.ifcx";
  if (!std::filesystem::exists(sample)) {
    GTEST_SKIP() << "buildingSMART IFC5-development files are not available";
  }

  const auto model = container::geometry::ifcx::LoadFromFile(sample);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_FALSE(model.meshRanges.empty());
  EXPECT_FALSE(model.elements.empty());
}

TEST(IfcxLoader, LoadsDownloadedBuildingSmartIfc5PbrLayer) {
  const std::filesystem::path sample =
      std::filesystem::path(CONTAINER_BINARY_DIR) / "models" /
      "buildingSMART-IFC5-development" / "examples" / "Domestic Hot Water" /
      "domestic-hot-water-add-pbr.ifcx";
  if (!std::filesystem::exists(sample)) {
    GTEST_SKIP() << "buildingSMART IFC5-development files are not available";
  }

  const auto model = container::geometry::ifcx::LoadFromFile(sample);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_FALSE(model.meshRanges.empty());
  EXPECT_FALSE(model.elements.empty());
  EXPECT_GE(model.materials.size(), 1u);
}

TEST(IfcxLoader, LoadsDownloadedBuildingSmartIfc5AdvancedLayer) {
  const std::filesystem::path sample =
      std::filesystem::path(CONTAINER_BINARY_DIR) / "models" /
      "buildingSMART-IFC5-development" / "examples" / "Hello Wall" /
      "advanced" / "3rd-window.ifcx";
  if (!std::filesystem::exists(sample)) {
    GTEST_SKIP() << "buildingSMART IFC5-development files are not available";
  }

  const auto model = container::geometry::ifcx::LoadFromFile(sample);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_GE(model.meshRanges.size(), 2u);
  EXPECT_GE(model.elements.size(), 2u);
}

TEST(IfcxLoader, LoadsDownloadedBuildingSmartIfc5PointCloudSample) {
  const std::filesystem::path sample =
      std::filesystem::path(CONTAINER_BINARY_DIR) / "models" /
      "buildingSMART-IFC5-development" / "examples" / "Point Cloud" /
      "point-cloud.ifcx";
  if (!std::filesystem::exists(sample)) {
    GTEST_SKIP() << "buildingSMART IFC5-development files are not available";
  }

  const auto model = container::geometry::ifcx::LoadFromFile(sample);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_FALSE(model.meshRanges.empty());
  EXPECT_FALSE(model.elements.empty());
  EXPECT_GE(model.elements.size(), 5u);
}

TEST(IfcxLoader, LoadsDownloadedBuildingSmartIfc5LargeCompressedPointCloud) {
  const std::filesystem::path sample =
      std::filesystem::path(CONTAINER_BINARY_DIR) / "models" /
      "buildingSMART-IFC5-development" / "examples" / "Point Cloud" /
      "S1-pointcloud.ifcx";
  if (!std::filesystem::exists(sample)) {
    GTEST_SKIP() << "buildingSMART IFC5-development files are not available";
  }

  ASSERT_TRUE(downloadedIfc5SampleLooksRenderable(sample));
  const auto model = container::geometry::ifcx::LoadFromFile(sample);
  EXPECT_FALSE(model.vertices.empty());
  EXPECT_FALSE(model.indices.empty());
  EXPECT_FALSE(model.meshRanges.empty());
  EXPECT_FALSE(model.elements.empty());
  EXPECT_GE(model.elements.size(), 1u);
}

} // namespace
