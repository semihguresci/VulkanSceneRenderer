#include "Container/utility/IfcSurveySurface.h"

#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcFederationPlacement.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <stdexcept>
#include <unordered_map>

#include <glm/gtc/type_ptr.hpp>

namespace container::util {
namespace {

namespace ifc = geometry::ifc;
namespace dotbim = geometry::dotbim;

// Rooms, void volumes and annotations do not represent physical design surfaces.
bool IsNonPhysicalIfcProduct(std::string_view type) {
  constexpr std::array<std::string_view, 6> types{
      "IFCANNOTATION", "IFCOPENINGELEMENT", "IFCOPENINGSTANDARDCASE",
      "IFCSPACE", "IFCSPATIALZONE", "IFCVIRTUALELEMENT"};
  return std::ranges::find(types, type) != types.end();
}

struct SurveyDrawable {
  const dotbim::Element* element{};
  std::span<const uint32_t> indices;
  uint32_t occurrenceIndex{};
};

} // namespace

IfcSurveySurface ExtractIfcSurveySurface(const geometry::ifc::IfcFederationSource& source,
    const SurveyRegistration& registration, std::string_view sourceKey, std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (sourceKey.empty() || source.fingerprint != registration.target.fingerprint ||
      registration.method == SurveyRegistrationMethod::Unregistered)
    throw std::invalid_argument("The active survey is not registered to this IFC revision.");

  const auto& model = source.model;
  const auto metresPerImportedUnit = ifc::detail::metresPerImportedUnit(model.unitMetadata,
      registration.target.metresPerIfcUnit);
  const auto projectFromIfc = glm::make_mat4(registration.target.projectFromIfcMetres.data());
  if (!metresPerImportedUnit || !ifc::detail::rigid(projectFromIfc) || !source.authoredPlacementsComplete)
    throw std::runtime_error("The registered IFC target has no verified metric placement.");
  const auto projectFromImported = ifc::detail::federationFromImported(projectFromIfc, *metresPerImportedUnit);

  std::unordered_map<std::string_view, const dotbim::SemanticProduct*> productsById;
  productsById.reserve(model.semanticProducts.size());
  for (const auto& product : model.semanticProducts) {
    checkModelImportCancellation(stop);
    if (product.sourceId.empty() || !productsById.try_emplace(product.sourceId, &product).second)
      throw std::runtime_error("The registered IFC target has an invalid STEP product identity.");
  }
  std::unordered_map<uint32_t, const dotbim::MeshRange*> rangesById;
  rangesById.reserve(model.meshRanges.size());
  for (const auto& range : model.meshRanges) {
    checkModelImportCancellation(stop);
    const auto [entry, inserted] = rangesById.try_emplace(range.meshId, &range);
    if (!inserted) entry->second = nullptr;
  }

  IfcSurveySurface result;
  std::vector<SurveyDrawable> drawables;
  std::unordered_map<std::string_view, uint32_t> occurrenceIndices;
  size_t triangleCount = 0;
  const std::span indexBuffer(model.indices);
  for (const auto& element : model.elements) {
    checkModelImportCancellation(stop);
    if (element.isRepresentationOnly || element.geometryKind != dotbim::GeometryKind::Mesh)
      continue;
    // SourceId is the file-local drawable identity. SemanticSourceId groups
    // material fragments of one product, including when GlobalIds collide.
    const auto& rawId = element.semanticSourceId.empty() ? element.sourceId : element.semanticSourceId;
    const auto foundProduct = productsById.find(rawId);
    const auto* product = foundProduct != productsById.end() ? foundProduct->second : nullptr;
    const std::string_view type = product && !product->type.empty() ? product->type : element.type;
    if (IsNonPhysicalIfcProduct(type)) continue;

    const auto foundRange = rangesById.find(element.meshId);
    const auto* range = foundRange != rangesById.end() ? foundRange->second : nullptr;
    if (rawId.empty() || !range || range->firstIndex > indexBuffer.size() ||
        range->indexCount > indexBuffer.size() - range->firstIndex || range->indexCount % 3 != 0)
      throw std::runtime_error("The registered IFC target contains a triangle mesh without usable source evidence.");
    if (range->indexCount == 0) continue;
    if (range->indexCount / 3 > kMaxSurveyDeviationTriangles - triangleCount)
      throw std::runtime_error("The registered IFC target exceeds the one million survey triangle limit.");
    triangleCount += range->indexCount / 3;

    const auto [entry, inserted] = occurrenceIndices.try_emplace(rawId,
        static_cast<uint32_t>(result.occurrences.size()));
    if (inserted) {
      const std::string_view name = product && !product->name.empty() ? product->name : element.displayName;
      result.occurrences.push_back({.id = ifc::QualifyIfcFederationSourceId(sourceKey, rawId),
          .globalId = product ? product->guid : element.guid,
          .name = std::string(name.empty() ? (type.empty() ? std::string_view(rawId) : type) : name)});
    }
    drawables.push_back({&element, indexBuffer.subspan(range->firstIndex, range->indexCount), entry->second});
  }

  result.triangles.reserve(triangleCount);
  for (const auto& drawable : drawables) {
    checkModelImportCancellation(stop);
    const auto& authored = drawable.element->authoredPlacement;
    if (!authored || !authored->rendererWorldFromLocal)
      throw std::runtime_error("A survey target triangle mesh has no verified IFC placement.");
    const auto projectFromDrawable = ifc::detail::federationFromDrawable(projectFromImported, *drawable.element);
    if (!ifc::detail::affine(projectFromDrawable))
      throw std::runtime_error("A survey target triangle mesh has a placement outside the supported range.");
    for (size_t first = 0; first < drawable.indices.size(); first += 3) {
      checkModelImportCancellation(stop);
      auto& triangle = result.triangles.emplace_back();
      triangle.occurrenceIndex = drawable.occurrenceIndex;
      for (size_t corner = 0; corner < triangle.vertices.size(); ++corner) {
        const auto vertex = drawable.indices[first + corner];
        if (vertex >= model.vertices.size())
          throw std::runtime_error("A survey target triangle references a missing IFC vertex.");
        const glm::dvec3 position(projectFromDrawable * glm::dvec4(model.vertices[vertex].position, 1.0));
        if (!ifc::detail::finite(position))
          throw std::runtime_error("A survey target triangle is outside the supported coordinate range.");
        triangle.vertices[corner] = {position.x, position.y, position.z};
      }
    }
  }
  if (result.triangles.empty())
    throw std::runtime_error("The registered IFC target has no physical occurrence triangles for survey comparison.");
  return result;
}

} // namespace container::util
