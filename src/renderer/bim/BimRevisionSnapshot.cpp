#include "Container/renderer/bim/BimRevisionSnapshot.h"

#include "Container/geometry/CoordinateSystem.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <cmath>
#include <istream>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::renderer {
namespace {

constexpr uint64_t kMaxRevisionSourceBytes = 128ull * 1024 * 1024;
constexpr size_t kMaxRevisionProducts = 250'000;
constexpr size_t kMaxRevisionTriangles = 2'000'000;

std::string readVerifiedStep(const std::filesystem::path& path,
                             const util::ContentFingerprint& expected,
                             std::stop_token stop) {
  if (expected.byteSize == 0 || expected.digest.empty())
    throw std::runtime_error("The IFC revision has no source byte fingerprint.");
  if (expected.byteSize > kMaxRevisionSourceBytes)
    throw std::runtime_error("The IFC revision exceeds the 128 MiB source limit.");

  std::string step(static_cast<size_t>(expected.byteSize), '\0');
  const auto actual = util::FingerprintFileWhileReading(path, [&](std::istream& input) {
    input.exceptions(std::ios::badbit);
    input.read(step.data(), static_cast<std::streamsize>(step.size()));
    if (input.gcount() != static_cast<std::streamsize>(step.size()) ||
        input.peek() != std::char_traits<char>::eof())
      throw std::runtime_error("The IFC file changed since its source revision was recorded.");
  }, stop);
  if (actual != expected)
    throw std::runtime_error("The IFC file changed since its source revision was recorded.");
  return step;
}

bool finite(const glm::dvec3& value) {
  return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool finiteTransform(const glm::dmat4& transform) {
  for (int column = 0; column < 4; ++column) {
    if (!finite(glm::dvec3(transform[column])) ||
        !std::isfinite(transform[column].w) ||
        std::abs(transform[column].w - (column == 3 ? 1.0 : 0.0)) > 1e-10)
      return false;
  }
  return true;
}

void appendDiagnostic(std::string& diagnostic, std::string_view text) {
  if (text.empty())
    return;
  if (!diagnostic.empty())
    diagnostic += ' ';
  diagnostic += text;
}

struct ProductGeometry {
  bool incomplete{};
  bool hasBounds{};
  glm::dvec3 min{};
  glm::dvec3 max{};

  void include(const glm::dvec3& point) {
    if (!hasBounds) {
      min = max = point;
      hasBounds = true;
      return;
    }
    min = glm::min(min, point);
    max = glm::max(max, point);
  }
};

} // namespace

BimRevisionSnapshot LoadBimRevisionSnapshot(
    const std::filesystem::path& path,
    const util::ContentFingerprint& expectedFingerprint,
    std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  geometry::ifc::RevisionSourceEvidence evidence;
  // The native tessellator consumes the same bounded bytes we verified, even
  // if the file is replaced while the worker runs.
  const auto model = geometry::ifc::LoadRevisionFromStep(
      readVerifiedStep(path, expectedFingerprint, stop), evidence, stop);
  if (model.semanticProducts.empty())
    throw std::runtime_error("The native IFC revision contains no authored products.");
  if (model.semanticProducts.size() > kMaxRevisionProducts)
    throw std::runtime_error("The IFC revision exceeds the 250,000 product limit.");
  if (evidence.products.size() != model.semanticProducts.size() ||
      evidence.productFromDrawable.size() != model.elements.size())
    throw std::runtime_error("The IFC source product and drawable evidence is inconsistent.");
  if (!evidence.coordinateDiagnostic.empty())
    throw std::runtime_error(evidence.coordinateDiagnostic);
  if (!finiteTransform(evidence.commonFromProjectMeters))
    throw std::runtime_error("The IFC common coordinate frame is outside the supported range.");

  BimRevisionSnapshot snapshot{.path = path, .fingerprint = expectedFingerprint};
  snapshot.projectMetersFromCommonWorld = glm::inverse(evidence.commonFromProjectMeters);
  snapshot.coordinateReference = std::move(evidence.coordinateReference);
  if (model.importReport.completeness != geometry::ImportCompleteness::Complete)
    appendDiagnostic(snapshot.diagnostic, model.importReport.summary());

  const auto sourceUnit = model.semanticUnitContext
      ? model.semanticUnitContext->sourceMetersPerUnit : std::nullopt;
  const auto importedUnit = model.semanticUnitContext
      ? model.semanticUnitContext->metersPerImportedUnit : std::nullopt;
  const bool metric = sourceUnit && importedUnit && std::isfinite(*sourceUnit) &&
                      std::isfinite(*importedUnit) && *sourceUnit > 0.0 && *importedUnit > 0.0;
  if (!metric)
    appendDiagnostic(snapshot.diagnostic, "Physical IFC length units are unavailable. Geometry and placement are unavailable.");

  std::unordered_map<std::string_view, size_t> byProduct;
  byProduct.reserve(model.semanticProducts.size());
  std::unordered_set<uint32_t> incompleteProducts;
  for (const auto& diagnostic : model.importReport.diagnostics) {
    util::checkModelImportCancellation(stop);
    incompleteProducts.insert(diagnostic.productId);
  }
  const glm::dmat4 rendererAxes(geometry::zUpForwardYToRendererAxes());
  std::vector<ProductGeometry> productGeometry;
  snapshot.elements.reserve(model.semanticProducts.size());
  productGeometry.reserve(model.semanticProducts.size());
  for (size_t index = 0; index < model.semanticProducts.size(); ++index) {
    util::checkModelImportCancellation(stop);
    const auto& source = model.semanticProducts[index];
    auto& authored = evidence.products[index];
    // IfcProject is a context. Retain actual IfcProduct occurrences, including
    // those whose metadata is available without a render mesh.
    if (source.type == "IFCPROJECT")
      continue;
    if (source.sourceId.empty() || !byProduct.try_emplace(source.sourceId, snapshot.elements.size()).second)
      throw std::runtime_error("The native IFC revision contains an invalid source product identity.");

    BimModelCompareElement product{
        .guid = source.guid,
        .sourceId = source.sourceId,
        .ifcClass = source.type,
        .type = std::move(authored.objectType),
        .storey = std::move(authored.storey),
        .material = std::move(authored.material),
        .displayName = source.name,
        .expectsGeometry = authored.expectsGeometry};
    if (metric && (source.hasPlacement || authored.implicitPlacement)) {
      glm::dmat4 placement = rendererAxes;
      if (source.hasPlacement) {
        // Semantic placement maps authored IFC coordinates to imported world.
        // Remove its uniform local unit scale while keeping its full translation.
        const double effectiveImportScale = model.unitMetadata.effectiveImportScale;
        for (int axis = 0; axis < 3; ++axis)
          placement[axis] = source.transform[axis] / effectiveImportScale;
        placement[3] = glm::dvec4(*importedUnit * glm::dvec3(source.transform[3]), 1.0);
      }
      placement = evidence.commonFromProjectMeters * placement;
      if (finiteTransform(placement))
        product.placementMeters = placement;
    }
    product.properties.reserve(authored.properties.size());
    for (auto& property : authored.properties) {
      util::checkModelImportCancellation(stop);
      // The inspector also exposes generated relationship rows containing
      // file-local STEP references. Only compare actual named property sets.
      if (property.category != "pset" || property.set.empty() || property.set.starts_with('#'))
        continue;
      product.properties.push_back({std::move(property.set), std::move(property.name), std::move(property.value)});
    }
    snapshot.elements.push_back(std::move(product));
    productGeometry.push_back({.incomplete = incompleteProducts.contains(authored.stepId)});
  }
  if (snapshot.elements.empty())
    throw std::runtime_error("The native IFC revision contains no comparable product occurrences.");
  if (!metric)
    return snapshot;

  std::unordered_map<uint32_t, const geometry::dotbim::MeshRange*> byMesh;
  byMesh.reserve(model.meshRanges.size());
  for (const auto& range : model.meshRanges) {
    util::checkModelImportCancellation(stop);
    byMesh.emplace(range.meshId, &range);
  }
  size_t triangleCount = 0;
  bool incompleteExtraction = false;
  for (size_t index = 0; index < model.elements.size(); ++index) {
    util::checkModelImportCancellation(stop);
    const auto& drawable = model.elements[index];
    if (drawable.isRepresentationOnly || drawable.geometryKind != geometry::dotbim::GeometryKind::Mesh)
      continue;
    const auto& sourceId = drawable.semanticSourceId.empty() ? drawable.sourceId : drawable.semanticSourceId;
    const auto match = byProduct.find(sourceId);
    if (match == byProduct.end()) {
      incompleteExtraction = true;
      continue;
    }
    auto& product = snapshot.elements[match->second];
    auto& state = productGeometry[match->second];
    const auto mesh = byMesh.find(drawable.meshId);
    if (mesh == byMesh.end()) {
      incompleteExtraction = state.incomplete = true;
      continue;
    }
    const auto& range = *mesh->second;
    if (range.firstIndex > model.indices.size() || range.indexCount > model.indices.size() - range.firstIndex ||
        range.indexCount % 3 != 0 || range.indexCount == 0) {
      incompleteExtraction = state.incomplete = true;
      continue;
    }
    if (range.indexCount / 3 > kMaxRevisionTriangles - triangleCount)
      throw std::runtime_error("The IFC revision exceeds the two million occurrence triangle limit.");
    triangleCount += range.indexCount / 3;

    const glm::dmat4 fromDrawable = product.placementMeters
        ? glm::dmat4(evidence.productFromDrawable[index]) :
          glm::dmat4(drawable.transform);
    // Prefer the authored product-local transform. The world-space fallback is
    // useful as a preview with explicitly unavailable rigid placement evidence.
    const double toMetres = product.placementMeters ? *sourceUnit : *importedUnit;
    const auto toCommon = product.placementMeters.value_or(evidence.commonFromProjectMeters);
    const size_t end = static_cast<size_t>(range.firstIndex) + range.indexCount;
    for (size_t first = range.firstIndex; first < end; first += 3) {
      util::checkModelImportCancellation(stop);
      std::array<glm::dvec3, 3> triangle;
      std::array<glm::dvec3, 3> world;
      bool valid = true;
      for (size_t corner = 0; corner < triangle.size(); ++corner) {
        const auto vertex = model.indices[first + corner];
        if (vertex >= model.vertices.size()) {
          valid = false;
          break;
        }
        const auto metricPoint = toMetres * glm::dvec3(
            fromDrawable * glm::dvec4(model.vertices[vertex].position, 1.0));
        world[corner] = glm::dvec3(toCommon * glm::dvec4(metricPoint, 1.0));
        triangle[corner] = product.placementMeters ? metricPoint : world[corner];
        if (!finite(metricPoint) || !finite(world[corner])) {
          valid = false;
          break;
        }
      }
      if (!valid) {
        incompleteExtraction = state.incomplete = true;
        continue;
      }
      product.triangles.push_back(triangle);
      for (const auto& point : world)
        state.include(point);
    }
  }

  for (size_t index = 0; index < snapshot.elements.size(); ++index) {
    util::checkModelImportCancellation(stop);
    auto& product = snapshot.elements[index];
    const auto& state = productGeometry[index];
    product.shapeAvailable = !state.incomplete && !product.triangles.empty();
    if (state.hasBounds && !state.incomplete)
      product.bounds = {true, state.min, state.max};
  }
  if (incompleteExtraction)
    appendDiagnostic(snapshot.diagnostic, "Some authored mesh triangles could not be extracted for comparison.");
  return snapshot;
}

} // namespace container::renderer
