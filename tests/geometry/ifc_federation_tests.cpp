#include "Container/geometry/IfcFederation.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include <glm/gtc/matrix_transform.hpp>

#ifndef CONTAINER_SOURCE_DIR
#define CONTAINER_SOURCE_DIR "."
#endif

namespace {
using namespace container::geometry::ifc;
using container::geometry::dotbim::Element;
using container::geometry::dotbim::Model;

const auto kFixtures = std::filesystem::path(CONTAINER_SOURCE_DIR) / "tests/fixtures/bim";
const auto kArchitecture = kFixtures / "federation-architecture-millimetres.ifc";
const auto kStructure = kFixtures / "federation-structure-metres.ifc";

const Element& occurrence(const Model& model, std::string_view sourceId) {
  const auto found = std::ranges::find(model.elements, sourceId, &Element::sourceId);
  if (found == model.elements.end())
    throw std::runtime_error("Expected IFC occurrence missing from the federation fixture");
  return *found;
}

glm::dvec3 origin(const Element& row) {
  return glm::dvec3(row.authoredPlacement.value().rendererWorldFromLocal.value()[3]);
}

TEST(IfcFederation, AlignsProjectedSourcesInMetresAndKeepsRawGuidCollisionsScoped) {
  const auto arch = LoadIfcFederationSource(kArchitecture);
  const auto structure = LoadIfcFederationSource(kStructure);
  const std::array inputs{IfcFederationInput{.key = "architecture", .source = &arch},
                          IfcFederationInput{.key = "structure", .source = &structure}};
  const auto combined = ComposeIfcFederation(inputs);
  ASSERT_EQ(combined.sources.size(), 2u);
  for (const auto& source : combined.sources) {
    EXPECT_TRUE(source.federationFromProjectMetres);
    EXPECT_TRUE(source.coordinateReference.starts_with("EPSG:25832"));
  }
  EXPECT_EQ(combined.sources[0].metresPerSourceUnit, 0.001);
  EXPECT_EQ(combined.sources[1].metresPerSourceUnit, 1.0);
  EXPECT_EQ(combined.model.semanticUnitContext->metersPerImportedUnit, 1.0);
  EXPECT_EQ(combined.sources[0].fingerprint, container::util::FingerprintFileContent(kArchitecture));
  ASSERT_EQ(combined.model.elements.size(), 4u);
  const auto& wallA = occurrence(combined.model, QualifyIfcFederationSourceId("architecture", "#27"));
  const auto& wallB = occurrence(combined.model, QualifyIfcFederationSourceId("structure", "#27"));
  EXPECT_EQ(wallA.guid, "3000000000000000000027");
  EXPECT_EQ(wallB.guid, wallA.guid);
  EXPECT_EQ(wallA.materialName, "Brick");
  EXPECT_EQ(wallB.materialName, "Concrete");
  EXPECT_NE(wallA.storeyId, wallB.storeyId);
  EXPECT_NE(wallA.meshId, wallB.meshId);
  EXPECT_NEAR(origin(wallB).x, 12.0, 1e-8);
  EXPECT_NEAR(origin(wallB).z, -2.0, 1e-8);
  const auto decoded = SplitIfcFederationSourceId(wallB.sourceId);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->sourceKey, "structure");
  EXPECT_EQ(decoded->rawSourceId, "#27");

  const auto markerA = origin(occurrence(combined.model, QualifyIfcFederationSourceId("architecture", "#47")));
  const auto markerB = origin(occurrence(combined.model, QualifyIfcFederationSourceId("structure", "#47")));
  EXPECT_NEAR(markerA.x, 10.0, 1e-8);
  EXPECT_NEAR(glm::length(markerB - markerA), 0.0, 1e-8);
  const auto survey = arch.commonFromProjectMetres * glm::dvec4(markerA, 1.0);
  EXPECT_NEAR(survey.x, 450010.0, 1e-8);
  EXPECT_NEAR(survey.y, 25.0, 1e-8);
  EXPECT_NEAR(survey.z, -5410000.0, 1e-8);
  EXPECT_EQ(occurrence(arch.model, "#27").sourceId, "#27");

  ASSERT_FALSE(combined.model.semanticRelationships.empty());
  for (const auto& relation : combined.model.semanticRelationships) {
    const auto from = SplitIfcFederationSourceId(relation.fromSourceId);
    const auto to = SplitIfcFederationSourceId(relation.toSourceId);
    ASSERT_TRUE(from);
    ASSERT_TRUE(to);
    EXPECT_EQ(from->sourceKey, to->sourceKey);
  }
}

TEST(IfcFederation, HiddenAndMissingAnchorsDoNotRebaseRetainedPlacements) {
  const auto arch = LoadIfcFederationSource(kArchitecture);
  const auto structure = LoadIfcFederationSource(kStructure);
  std::array inputs{IfcFederationInput{.key = "architecture", .source = &arch, .visible = false},
                    IfcFederationInput{.key = "structure", .source = &structure}};
  const auto hidden = ComposeIfcFederation(inputs);
  ASSERT_EQ(hidden.model.elements.size(), 2u);
  ASSERT_TRUE(hidden.sources[0].federationFromProjectMetres);
  const auto stored = hidden.sources[1].federationFromProjectMetres;
  ASSERT_TRUE(stored);
  const auto expected = origin(occurrence(hidden.model, QualifyIfcFederationSourceId("structure", "#27")));

  inputs[0].source = nullptr;
  const auto unplaced = ComposeIfcFederation(inputs);
  EXPECT_TRUE(unplaced.model.elements.empty());
  EXPECT_FALSE(unplaced.sources[1].federationFromProjectMetres);
  EXPECT_FALSE(unplaced.sources[1].diagnostic.empty());

  inputs[1].federationFromProjectMetres = stored;
  const auto recovered = ComposeIfcFederation(inputs);
  ASSERT_EQ(recovered.model.elements.size(), 2u);
  EXPECT_EQ(recovered.sources[1].federationFromProjectMetres, stored);
  EXPECT_EQ(origin(occurrence(recovered.model, QualifyIfcFederationSourceId("structure", "#27"))), expected);
}

TEST(IfcFederation, RemapsIndicesTopologyMaterialsAndGuidOnlyRelationshipEndpoints) {
  auto arch = LoadIfcFederationSource(kArchitecture);
  auto structure = LoadIfcFederationSource(kStructure);
  for (auto* layer : {&arch, &structure}) {
    layer->model.materials.resize(1);
    layer->model.topologyVertexIds.assign(layer->model.vertices.size(), std::numeric_limits<uint32_t>::max());
    layer->model.topologyVertexIds[0] = 0;
    for (auto& row : layer->model.elements) {
      row.materialIndex = 0;
      row.surfaceOccurrenceId = 12;
    }
    layer->model.relationships.push_back({.fromGuid = "3000000000000000000027",
                                         .toSourceId = "#47", .kind = "contains"});
  }
  const std::array inputs{IfcFederationInput{.key = "arch", .source = &arch},
                          IfcFederationInput{.key = "struct", .source = &structure}};
  const auto combined = ComposeIfcFederation(inputs);
  const auto& model = combined.model;
  ASSERT_EQ(model.materials.size(), 2u);
  EXPECT_EQ(model.elements[0].materialIndex, 0u);
  EXPECT_EQ(model.elements[2].materialIndex, 1u);
  EXPECT_EQ(model.elements[0].surfaceOccurrenceId, model.elements[1].surfaceOccurrenceId);
  EXPECT_EQ(model.elements[2].surfaceOccurrenceId, model.elements[3].surfaceOccurrenceId);
  EXPECT_NE(model.elements[0].surfaceOccurrenceId, model.elements[2].surfaceOccurrenceId);
  EXPECT_EQ(model.topologyVertexIds[arch.model.vertices.size()], arch.model.vertices.size());
  EXPECT_EQ(model.indices[arch.model.indices.size()], structure.model.indices[0] + arch.model.vertices.size());
  ASSERT_EQ(model.relationships.size(), 2u);
  EXPECT_TRUE(model.relationships[1].fromGuid.empty());
  EXPECT_EQ(model.relationships[1].fromSourceId, QualifyIfcFederationSourceId("struct", "#27"));
  EXPECT_EQ(model.relationships[1].toSourceId, QualifyIfcFederationSourceId("struct", "#47"));
}

TEST(IfcFederation, QualifiesKeysAndRequiresEvidenceForExplicitPlacement) {
  EXPECT_FALSE(SplitIfcFederationSourceId("#27"));
  EXPECT_FALSE(SplitIfcFederationSourceId("ifc:8:short"));
  EXPECT_FALSE(SplitIfcFederationSourceId("ifc:0:#27"));
  const auto qualified = QualifyIfcFederationSourceId("a:b", "#27");
  ASSERT_TRUE(SplitIfcFederationSourceId(qualified));
  EXPECT_EQ(SplitIfcFederationSourceId(qualified)->sourceKey, "a:b");
  EXPECT_EQ(SplitIfcFederationSourceId(qualified)->rawSourceId, "#27");

  auto source = LoadIfcFederationSource(kArchitecture);
  source.model.semanticUnitContext.reset();
  std::array inputs{IfcFederationInput{.key = "arch", .source = &source}};
  const auto unscaled = ComposeIfcFederation(inputs);
  EXPECT_FALSE(unscaled.sources[0].metresPerSourceUnit);
  EXPECT_FALSE(unscaled.sources[0].federationFromProjectMetres);
  inputs[0].declaredMetresPerSourceUnit = 0.001;
  inputs[0].federationFromProjectMetres = glm::scale(glm::dmat4(1.0), glm::dvec3(2.0));
  EXPECT_FALSE(ComposeIfcFederation(inputs).sources[0].federationFromProjectMetres);
  inputs[0].federationFromProjectMetres = glm::translate(glm::dmat4(1.0), glm::dvec3(1.25, 0.0, 0.0));
  const auto verified = ComposeIfcFederation(inputs);
  ASSERT_TRUE(verified.sources[0].federationFromProjectMetres);
  EXPECT_NEAR(origin(occurrence(verified.model, QualifyIfcFederationSourceId("arch", "#27"))).x, 1.25, 1e-8);
}

TEST(IfcFederation, RejectsChangedBytesAndHonorsCancellation) {
  auto fingerprint = container::util::FingerprintFileContent(kStructure);
  fingerprint.digest[0] = fingerprint.digest[0] == 'a' ? 'b' : 'a';
  EXPECT_THROW((void)LoadIfcFederationSource(kStructure, fingerprint), std::runtime_error);
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_THROW((void)LoadIfcFederationSource(kStructure, {}, cancel.get_token()),
               container::util::ModelImportCancelled);
  EXPECT_THROW((void)ComposeIfcFederation({}, cancel.get_token()),
               container::util::ModelImportCancelled);
}

} // namespace
