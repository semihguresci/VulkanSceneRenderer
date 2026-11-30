#include "Container/utility/IfcSurveySurface.h"

#include "Container/geometry/IfcFederation.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <limits>
#include <stdexcept>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace {

namespace ifc = container::geometry::ifc;
namespace dotbim = container::geometry::dotbim;
using namespace container::util;

SurveyRegistration Registration(const ifc::IfcFederationSource& source, double metresPerUnit,
                                const glm::dmat4& projectFromIfc) {
  SiteMatrix placement;
  std::copy_n(glm::value_ptr(projectFromIfc), placement.size(), placement.begin());
  return {.target = {source.path, source.fingerprint, placement, metresPerUnit},
          .method = SurveyRegistrationMethod::Manual};
}

TEST(IfcSurveySurface, ExtractsPhysicalMillimetreWallInPlacedProjectMetres) {
  const auto source = ifc::LoadIfcFederationSource(std::filesystem::path(CONTAINER_SOURCE_DIR) /
      "tests/fixtures/bim/federation-architecture-millimetres.ifc");
  const glm::dvec3 origin(4'500'123.25, 122.0, -5'410'025.5);
  const auto projectFromIfc = glm::rotate(glm::translate(glm::dmat4(1.0), origin), glm::radians(90.0),
                                          glm::dvec3(0.0, 1.0, 0.0));
  // Explicit source units are accepted by the federation. Exercise both the
  // IFC declaration and a doubled source-unit scale, with the same placement.
  for (const double sourceMetres : {0.001, 0.002}) {
    const auto surface = ExtractIfcSurveySurface(source, Registration(source, sourceMetres, projectFromIfc), "arch");
    ASSERT_EQ(surface.occurrences.size(), 2u);
    const auto wall = std::ranges::find(surface.occurrences, ifc::QualifyIfcFederationSourceId("arch", "#27"),
                                         &SurveyDeviationOccurrence::id);
    ASSERT_NE(wall, surface.occurrences.end());
    EXPECT_EQ(wall->globalId, "3000000000000000000027");
    EXPECT_EQ(wall->name, "Architecture wall with colliding GUID");

    size_t wallTriangles = 0;
    const glm::dvec3 infinity(std::numeric_limits<double>::infinity());
    glm::dvec3 minimum(infinity), maximum(-infinity);
    for (const auto& triangle : surface.triangles) {
      if (triangle.occurrenceIndex != static_cast<size_t>(wall - surface.occurrences.begin())) continue;
      ++wallTriangles;
      for (const auto& vertex : triangle.vertices) {
        const glm::dvec3 position(vertex[0], vertex[1], vertex[2]);
        minimum = glm::min(minimum, position);
        maximum = glm::max(maximum, position);
      }
    }
    constexpr double boundToleranceMetres = 2e-6;
    const double scale = sourceMetres / 0.001;
    EXPECT_EQ(wallTriangles, 12u);
    EXPECT_NEAR(minimum.x, origin.x - 0.125 * scale, boundToleranceMetres);
    EXPECT_NEAR(maximum.x, origin.x + 0.125 * scale, boundToleranceMetres);
    EXPECT_NEAR(minimum.y, origin.y, boundToleranceMetres);
    EXPECT_NEAR(maximum.y, origin.y + 2.5 * scale, boundToleranceMetres);
    EXPECT_NEAR(minimum.z, origin.z - 2.0 * scale, boundToleranceMetres);
    EXPECT_NEAR(maximum.z, origin.z + 2.0 * scale, boundToleranceMetres);
  }
}

ifc::IfcFederationSource FragmentedSource() {
  ifc::IfcFederationSource source{.path = "survey-target.ifc", .fingerprint = {std::string(64, 'c'), 100}};
  auto& model = source.model;
  model.unitMetadata = {.hasEffectiveImportScale = true, .effectiveImportScale = 1.0f};
  model.vertices = {{{0.0f, 0.0f, 0.0f}}, {{1.0f, 0.0f, 0.0f}}, {{0.0f, 1.0f, 0.0f}}};
  model.indices = {0, 1, 2};
  model.meshRanges = {{1, 0, 3}};
  model.semanticProducts = {
      {.sourceId = "#1", .guid = "shared", .type = "IFCWALL", .name = "First wall"},
      {.sourceId = "#2", .guid = "shared", .type = "IFCWALL", .name = "Second wall"},
      {.sourceId = "#4", .type = "IFCSPACE", .name = "Room volume"}};
  const auto addDrawable = [&](std::string_view id, std::string_view parent, double offset) {
    model.elements.push_back({.meshId = 1, .type = "IFCWALL", .sourceId = std::string(id),
        .semanticSourceId = std::string(parent), .authoredPlacement = dotbim::AuthoredDrawablePlacement{
            glm::translate(glm::dmat4(1.0), glm::dvec3(offset, 0.0, 0.0))}});
  };
  addDrawable("#1/fragment-a", "#1", 1.0);
  addDrawable("#1/fragment-b", "#1", 2.0);
  addDrawable("#2", "", 3.0);
  addDrawable("#3", "", 4.0);
  addDrawable("#4", "", 5.0);
  model.elements.push_back({.geometryKind = dotbim::GeometryKind::Points, .sourceId = "#5"});
  model.elements.push_back({.geometryKind = dotbim::GeometryKind::Curves, .sourceId = "#6"});
  model.elements.push_back({.sourceId = "#7", .isRepresentationOnly = true});
  return source;
}

TEST(IfcSurveySurface, RetainsPieceOwnershipAndDisambiguatesMissingOrDuplicateGlobalIds) {
  const auto source = FragmentedSource();
  const auto surface = ExtractIfcSurveySurface(source, Registration(source, 1.0, glm::dmat4(1.0)), "target");
  ASSERT_EQ(surface.occurrences.size(), 3u);
  ASSERT_EQ(surface.triangles.size(), 4u);
  for (size_t i = 0; i < surface.occurrences.size(); ++i)
    EXPECT_EQ(surface.occurrences[i].id, ifc::QualifyIfcFederationSourceId("target", "#" + std::to_string(i + 1)));
  EXPECT_EQ(surface.occurrences[0].globalId, "shared");
  EXPECT_EQ(surface.occurrences[1].globalId, "shared");
  EXPECT_TRUE(surface.occurrences[2].globalId.empty());
  EXPECT_EQ(surface.triangles[0].occurrenceIndex, 0u);
  EXPECT_EQ(surface.triangles[1].occurrenceIndex, 0u);
  EXPECT_EQ(surface.triangles[2].occurrenceIndex, 1u);
  EXPECT_EQ(surface.triangles[3].occurrenceIndex, 2u);
  for (size_t i = 0; i < surface.triangles.size(); ++i)
    EXPECT_EQ(surface.triangles[i].vertices[0][0], static_cast<double>(i + 1));
}

TEST(IfcSurveySurface, RejectsWrongRevisionUnverifiedPlacementBadIndicesAndCancellation) {
  auto source = FragmentedSource();
  const auto registration = Registration(source, 1.0, glm::dmat4(1.0));
  auto wrongRevision = registration;
  wrongRevision.target.fingerprint.digest.front() = 'd';
  EXPECT_THROW((void)ExtractIfcSurveySurface(source, wrongRevision, "target"), std::invalid_argument);

  std::stop_source cancellation;
  cancellation.request_stop();
  EXPECT_THROW((void)ExtractIfcSurveySurface(source, registration, "target", cancellation.get_token()),
               ModelImportCancelled);

  const auto placement = source.model.elements.front().authoredPlacement;
  source.model.elements.front().authoredPlacement.reset();
  EXPECT_THROW((void)ExtractIfcSurveySurface(source, registration, "target"), std::runtime_error);
  source.model.elements.front().authoredPlacement = placement;
  source.model.indices.back() = 100;
  EXPECT_THROW((void)ExtractIfcSurveySurface(source, registration, "target"), std::runtime_error);
}

} // namespace
