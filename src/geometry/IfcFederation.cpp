#include "Container/geometry/IfcFederation.h"

#include "Container/geometry/CoordinateSystem.h"
#include "Container/geometry/IfcFederationPlacement.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <istream>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <glm/gtc/matrix_transform.hpp>

namespace container::geometry::ifc {
namespace {

constexpr size_t kMaxSourceBytes = 256u * 1024u * 1024u;
constexpr uint32_t kInvalidIndex = std::numeric_limits<uint32_t>::max();

bool finitePositive(double value) {
  return std::isfinite(value) && value > 0.0;
}

using detail::affine;
using detail::finite;
using detail::rigid;

glm::dmat4 scaleToMetres(double metresPerUnit) {
  return glm::scale(glm::dmat4(1.0), glm::dvec3(metresPerUnit));
}

void appendDiagnostic(std::string& diagnostic, std::string_view message) {
  if (message.empty())
    return;
  if (!diagnostic.empty())
    diagnostic += " ";
  diagnostic += message;
}

std::string readVerifiedSource(const std::filesystem::path& path,
                               const std::optional<util::ContentFingerprint>& expected,
                               util::ContentFingerprint& fingerprint,
                               std::stop_token stop) {
  if (expected && expected->byteSize > kMaxSourceBytes)
    throw std::runtime_error("The IFC source exceeds the 256 MiB federation input limit.");
  std::string step;
  fingerprint = util::FingerprintFileWhileReading(path, [&](std::istream& input) {
    input.exceptions(std::ios::badbit);
    std::array<char, 64 * 1024> buffer;
    do {
      util::checkModelImportCancellation(stop);
      input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
      const auto count = static_cast<size_t>(input.gcount());
      if (count > kMaxSourceBytes - step.size())
        throw std::runtime_error("The IFC source exceeds the 256 MiB federation input limit.");
      if (expected && step.size() + count > expected->byteSize)
        throw std::runtime_error("The IFC file differs from the expected source revision.");
      step.append(buffer.data(), count);
    } while (input);
  }, stop);
  if (expected && fingerprint != *expected)
    throw std::runtime_error("The IFC file differs from the expected source revision.");
  return step;
}

void attachAuthoredPlacements(IfcFederationSource& source, const RevisionSourceEvidence& evidence,
                              std::stop_token stop) {
  auto& model = source.model;
  if (evidence.productFromDrawable.size() != model.elements.size() ||
      evidence.products.size() != model.semanticProducts.size())
    throw std::runtime_error("The IFC product and mesh placement evidence is inconsistent.");

  std::unordered_map<std::string_view, size_t> productById;
  productById.reserve(model.semanticProducts.size());
  for (size_t i = 0; i < model.semanticProducts.size(); ++i) {
    util::checkModelImportCancellation(stop);
    if (!productById.try_emplace(model.semanticProducts[i].sourceId, i).second)
      throw std::runtime_error("The IFC model has duplicate STEP product identities.");
  }

  const glm::dmat4 nativeAxes(zUpForwardYToRendererAxes());
  const auto implicitPlacement = nativeAxes * scaleToMetres(model.unitMetadata.effectiveImportScale);
  for (size_t i = 0; i < model.elements.size(); ++i) {
    util::checkModelImportCancellation(stop);
    auto& element = model.elements[i];
    const auto& id = element.semanticSourceId.empty() ? element.sourceId : element.semanticSourceId;
    const auto product = productById.find(id);
    std::optional<glm::dmat4> projectFromLocal;
    if (product != productById.end()) {
      const auto& semantic = model.semanticProducts[product->second];
      if (semantic.hasPlacement)
        projectFromLocal = semantic.transform;
      else if (evidence.products[product->second].implicitPlacement)
        projectFromLocal = implicitPlacement;
    } else if (element.isRepresentationOnly) {
      projectFromLocal = implicitPlacement;
    }
    if (projectFromLocal) {
      const auto projectFromDrawable = *projectFromLocal * glm::dmat4(evidence.productFromDrawable[i]);
      if (affine(projectFromDrawable))
        element.authoredPlacement = dotbim::AuthoredDrawablePlacement{projectFromDrawable};
    }
    if (!element.authoredPlacement || !element.authoredPlacement->rendererWorldFromLocal)
      source.authoredPlacementsComplete = false;
  }
  if (!source.authoredPlacementsComplete)
    appendDiagnostic(source.diagnostic, "One or more IFC drawable placements could not be verified.");
}

std::optional<double> sourceMetres(const IfcFederationSource& source) {
  const auto& units = source.model.semanticUnitContext;
  return units ? units->sourceMetersPerUnit : std::nullopt;
}

bool canApplyMap(const IfcFederationSource& source, std::optional<double> usedMetres) {
  const auto authored = sourceMetres(source);
  const auto& map = source.commonFromProjectMetres;
  return !source.horizontalReference.empty() && source.mapMetresPerUnit &&
         finitePositive(*source.mapMetresPerUnit) && authored && usedMetres &&
         *authored == *usedMetres && rigid(map) &&
         glm::length(glm::dvec3(map[1]) - glm::dvec3(0.0, 1.0, 0.0)) <= 1e-8;
}

// Subtract survey origins in double precision before rotating the difference.
glm::dmat4 withinCommonFrame(const glm::dmat4& anchor, const glm::dmat4& source, bool alignHeight) {
  const auto yaw = [](const glm::dmat4& map) {
    const glm::dvec3 x = glm::normalize(glm::dvec3(map[0].x, 0.0, map[0].z));
    const glm::dvec3 up(0.0, 1.0, 0.0);
    return glm::dmat3(x, up, glm::cross(x, up));
  };
  const glm::dmat3 fromCommon = glm::transpose(yaw(anchor));
  glm::dmat4 fromSource(fromCommon * yaw(source));
  const glm::dvec3 mapDelta(source[3].x - anchor[3].x,
                           alignHeight ? source[3].y - anchor[3].y : 0.0,
                           source[3].z - anchor[3].z);
  fromSource[3] = glm::dvec4(fromCommon * mapDelta, 1.0);
  return fromSource;
}

IfcFederationSourceReceipt alignmentReceipt(const IfcFederationInput& input,
                                            const IfcFederationInput& anchor,
                                            const IfcFederationSourceReceipt* anchorReceipt) {
  IfcFederationSourceReceipt receipt{.key = input.key, .visible = input.visible};
  if (!input.source) {
    receipt.diagnostic = "The IFC source is unavailable.";
    return receipt;
  }
  const auto& source = *input.source;
  receipt.path = source.path;
  receipt.fingerprint = source.fingerprint;
  receipt.coordinateReference = source.coordinateReference;
  receipt.horizontalReference = source.horizontalReference;
  receipt.verticalReference = source.verticalReference;
  receipt.mapMetresPerUnit = source.mapMetresPerUnit;
  receipt.diagnostic = source.diagnostic;
  receipt.productCount = source.model.semanticProducts.size();
  receipt.meshCount = source.model.meshRanges.size();
  const auto raw = input.declaredMetresPerSourceUnit
      ? input.declaredMetresPerSourceUnit : sourceMetres(source);
  if (!raw || !finitePositive(*raw)) {
    appendDiagnostic(receipt.diagnostic, "Declare a physical length unit for this IFC source.");
    return receipt;
  }
  receipt.metresPerSourceUnit = *raw;
  receipt.metresPerImportedUnit = detail::metresPerImportedUnit(source.model.unitMetadata, *raw);
  if (!receipt.metresPerImportedUnit) {
    appendDiagnostic(receipt.diagnostic, "The native IFC coordinate scale is unavailable.");
    return receipt;
  }
  if (!source.authoredPlacementsComplete)
    return receipt;

  const bool sharedHorizontal = anchor.source && anchorReceipt && anchorReceipt->federationFromProjectMetres &&
      anchorReceipt->horizontalReference == receipt.horizontalReference &&
      canApplyMap(*anchor.source, anchorReceipt->metresPerSourceUnit) &&
      canApplyMap(source, receipt.metresPerSourceUnit);
  const bool sharedVertical = sharedHorizontal && !receipt.verticalReference.empty() &&
      anchorReceipt->verticalReference == receipt.verticalReference;
  if (input.federationFromProjectMetres) {
    if (rigid(*input.federationFromProjectMetres))
      receipt.federationFromProjectMetres = input.federationFromProjectMetres;
    else
      appendDiagnostic(receipt.diagnostic, "The IFC source alignment must be a finite rigid transform.");
  } else if (!anchorReceipt) {
    receipt.federationFromProjectMetres = glm::dmat4(1.0);
  } else if (sharedHorizontal) {
    const auto fromProject = *anchorReceipt->federationFromProjectMetres *
        withinCommonFrame(anchor.source->commonFromProjectMetres, source.commonFromProjectMetres, sharedVertical);
    if (rigid(fromProject))
      receipt.federationFromProjectMetres = fromProject;
  }
  if (receipt.federationFromProjectMetres && sharedHorizontal && !sharedVertical) {
    appendDiagnostic(receipt.diagnostic, input.federationFromProjectMetres
        ? "The supplied alignment was retained. These IFC sources lack a verified common vertical reference."
        : "The shared horizontal CRS aligned this IFC source. Its engineering height was retained because the vertical reference is missing or differs.");
  }
  if (!receipt.federationFromProjectMetres && !input.federationFromProjectMetres)
    appendDiagnostic(receipt.diagnostic, "Automatic alignment requires a shared IFC coordinate reference. Supply a rigid alignment.");
  return receipt;
}

uint32_t shiftedIndex(uint32_t index, size_t base) {
  if (base > kInvalidIndex || index > kInvalidIndex - base)
    throw std::runtime_error("The IFC federation exceeds renderer index capacity.");
  return index + static_cast<uint32_t>(base);
}

template<class T>
void appendRecords(std::vector<T>& output, std::span<const T> records, std::stop_token stop) {
  constexpr size_t batchSize = 4096;
  while (!records.empty()) {
    util::checkModelImportCancellation(stop);
    const auto batch = records.first(std::min(records.size(), batchSize));
    output.insert(output.end(), batch.begin(), batch.end());
    records = records.subspan(batch.size());
  }
}

struct GeometryIds {
  uint32_t nextMesh{1};
  uint32_t nextOccurrence{1};
};

struct RemappedGeometry {
  size_t materialBase{};
  std::unordered_map<uint32_t, uint32_t> meshIds;
  bool appended{};
};

class SourceRemap {
public:
  SourceRemap(const IfcFederationSource& source, const IfcFederationSourceReceipt& receipt,
              dotbim::Model& result, GeometryIds& ids, std::stop_token stop)
      : SourceRemap(source.model, receipt.key, detail::federationFromImported(
            *receipt.federationFromProjectMetres, *receipt.metresPerImportedUnit), result, ids, stop) {}

  SourceRemap(const dotbim::Model& source, std::string_view key, const glm::dmat4& worldFromImported,
              dotbim::Model& result, GeometryIds& ids, std::stop_token stop, RemappedGeometry* shared = nullptr)
      : source_(source), result_(result), key_(key), ids_(ids), stop_(stop), worldFromImported_(worldFromImported),
        vertexBase_(result.vertices.size()), indexBase_(result.indices.size()),
        geometry_(shared ? *shared : localGeometry_), authored_(shared != nullptr) {}

  void append() {
    checkedSize(result_.elements.size() + source_.elements.size());
    if (!geometry_.appended) appendGeometry();
    indexProducts();
    appendDrawables();
    appendSemanticProducts();
    appendRelationships();
  }

private:
  void appendGeometry() {
    geometry_.materialBase = result_.materials.size();
    shiftedIndex(static_cast<uint32_t>(checkedSize(source_.vertices.size())), vertexBase_);
    shiftedIndex(static_cast<uint32_t>(checkedSize(source_.indices.size())), indexBase_);
    shiftedIndex(static_cast<uint32_t>(checkedSize(source_.materials.size())), geometry_.materialBase);
    appendRecords(result_.vertices, std::span(source_.vertices), stop_);
    appendRecords(result_.materials, std::span(source_.materials), stop_);
    for (const auto index : source_.indices) {
      util::checkModelImportCancellation(stop_);
      if (index >= source_.vertices.size())
        throw std::runtime_error("An IFC geometry index is outside its source vertices.");
      result_.indices.push_back(shiftedIndex(index, vertexBase_));
    }
    appendTopology();
    appendRanges(source_.meshRanges, result_.meshRanges);
    appendRanges(source_.nativePointRanges, result_.nativePointRanges);
    appendRanges(source_.nativeCurveRanges, result_.nativeCurveRanges);
    appendRanges(source_.meshletClusters, result_.meshletClusters);
    geometry_.appended = true;
  }

  static size_t checkedSize(size_t size) {
    if (size >= kInvalidIndex)
      throw std::runtime_error("The IFC federation exceeds renderer index capacity.");
    return size;
  }

  template<class Range>
  void appendRanges(const std::vector<Range>& ranges, std::vector<Range>& output) {
    for (auto range : ranges) {
      util::checkModelImportCancellation(stop_);
      if (range.firstIndex > source_.indices.size() ||
          range.indexCount > source_.indices.size() - range.firstIndex) {
        throw std::runtime_error("An IFC mesh range is outside its source indices.");
      }
      range.meshId = allocateId(geometry_.meshIds, range.meshId, ids_.nextMesh);
      range.firstIndex = shiftedIndex(range.firstIndex, indexBase_);
      output.push_back(range);
    }
  }

  static uint32_t allocateId(std::unordered_map<uint32_t, uint32_t>& map, uint32_t source,
                             uint32_t& next) {
    const auto [it, inserted] = map.try_emplace(source);
    if (inserted) {
      if (next == kInvalidIndex)
        throw std::runtime_error("The IFC federation exceeds renderer occurrence capacity.");
      it->second = next++;
    }
    return it->second;
  }

  void appendTopology() {
    const auto& ids = source_.topologyVertexIds;
    if (ids.empty())
      return;
    if (ids.size() > source_.vertices.size())
      throw std::runtime_error("IFC topology identity has more entries than vertices.");
    auto& combined = result_.topologyVertexIds;
    combined.resize(vertexBase_, kInvalidIndex);
    for (const auto id : ids) {
      util::checkModelImportCancellation(stop_);
      if (id != kInvalidIndex && id >= source_.vertices.size())
        throw std::runtime_error("IFC topology identity points outside its source vertices.");
      combined.push_back(id == kInvalidIndex ? kInvalidIndex : shiftedIndex(id, vertexBase_));
    }
  }

  void indexProducts() {
    std::unordered_set<std::string_view> bySourceId;
    for (const auto& product : source_.semanticProducts) {
      util::checkModelImportCancellation(stop_);
      if (product.sourceId.empty() || !bySourceId.insert(product.sourceId).second)
        throw std::runtime_error("The IFC source contains an invalid STEP product identity.");
      if (product.guid.empty())
        continue;
      const auto [it, inserted] = uniqueIdsByGuid_.try_emplace(product.guid, product.sourceId);
      if (!inserted)
        it->second = {};
    }
  }

  std::string qualify(std::string_view raw) const {
    return raw.empty() ? std::string{} : QualifyIfcFederationSourceId(key_, raw);
  }

  std::string relationshipId(std::string_view rawId, std::string_view guid) const {
    if (!rawId.empty())
      return qualify(rawId);
    if (guid.empty())
      return {};
    const auto it = uniqueIdsByGuid_.find(guid);
    if (it != uniqueIdsByGuid_.end() && !it->second.empty())
      return qualify(it->second);
    return qualify("guid/" + std::string(guid));
  }

  std::string storeyId(std::string_view raw) const {
    if (raw.empty() || raw.starts_with('#'))
      return qualify(raw);
    return relationshipId({}, raw);
  }

  void appendDrawables() {
    size_t index{};
    for (auto row : source_.elements) {
      util::checkModelImportCancellation(stop_);
      ++index;
      if (authored_ && row.sourceId.empty()) row.sourceId = "drawable/" + std::to_string(index);
      if (!geometry_.meshIds.contains(row.meshId) || row.sourceId.empty())
        throw std::runtime_error("An IFC drawable has no source mesh or STEP identity.");
      row.meshId = geometry_.meshIds.at(row.meshId);
      if (row.materialIndex != kInvalidIndex) {
        if (row.materialIndex >= source_.materials.size())
          throw std::runtime_error("An IFC drawable references a missing source material.");
        row.materialIndex = shiftedIndex(row.materialIndex, geometry_.materialBase);
      }
      if (row.surfaceOccurrenceId)
        row.surfaceOccurrenceId = allocateId(occurrenceIds_, row.surfaceOccurrenceId, ids_.nextOccurrence);
      row.sourceId = qualify(row.sourceId);
      row.semanticSourceId = qualify(row.semanticSourceId);
      row.storeyId = storeyId(row.storeyId);
      const auto fromDrawable = detail::federationFromDrawable(worldFromImported_, row);
      row.transform = glm::mat4(fromDrawable);
      if (!affine(fromDrawable) || !affine(glm::dmat4(row.transform)) ||
          glm::determinant(glm::dmat3(row.transform)) == 0.0)
        throw std::runtime_error("An IFC drawable placement is outside the renderer coordinate range.");
      row.authoredPlacement = dotbim::AuthoredDrawablePlacement{fromDrawable};
      result_.elements.push_back(std::move(row));
    }
  }

  dotbim::SemanticBounds transformedBounds(const dotbim::SemanticBounds& bounds) const {
    dotbim::SemanticBounds result{glm::dvec3(std::numeric_limits<double>::infinity()),
                                  glm::dvec3(-std::numeric_limits<double>::infinity())};
    for (unsigned corner = 0; corner < 8; ++corner) {
      const glm::dvec3 point((corner & 1) ? bounds.maximum.x : bounds.minimum.x,
                             (corner & 2) ? bounds.maximum.y : bounds.minimum.y,
                             (corner & 4) ? bounds.maximum.z : bounds.minimum.z);
      const auto world = glm::dvec3(worldFromImported_ * glm::dvec4(point, 1.0));
      if (!finite(world))
        throw std::runtime_error("An IFC semantic bound is outside the federation coordinate range.");
      result.minimum = glm::min(result.minimum, world);
      result.maximum = glm::max(result.maximum, world);
    }
    return result;
  }

  void appendSemanticProducts() {
    for (auto product : source_.semanticProducts) {
      util::checkModelImportCancellation(stop_);
      product.sourceId = qualify(product.sourceId);
      product.isComposedOccurrence = true;
      if (product.hasPlacement) {
        product.transform = worldFromImported_ * product.transform;
        if (!affine(product.transform))
          throw std::runtime_error("An IFC semantic placement is outside the federation coordinate range.");
      }
      if (product.rendererBounds)
        product.rendererBounds = transformedBounds(*product.rendererBounds);
      result_.semanticProducts.push_back(std::move(product));
    }
    for (auto room : source_.spacesWithoutDrawableGeometry) {
      util::checkModelImportCancellation(stop_);
      room.sourceId = qualify(room.sourceId);
      room.storeyId = storeyId(room.storeyId);
      result_.spacesWithoutDrawableGeometry.push_back(std::move(room));
    }
  }

  void appendRelationships() {
    for (auto rel : source_.relationships) {
      util::checkModelImportCancellation(stop_);
      rel.fromSourceId = relationshipId(rel.fromSourceId, rel.fromGuid);
      rel.toSourceId = relationshipId(rel.toSourceId, rel.toGuid);
      // The renderer also indexes raw GUIDs. Aggregate edges use source
      // identities exclusively so GUID collisions cannot connect disciplines.
      rel.fromGuid.clear();
      rel.toGuid.clear();
      result_.relationships.push_back(std::move(rel));
    }
    for (auto rel : source_.semanticRelationships) {
      util::checkModelImportCancellation(stop_);
      rel.fromSourceId = qualify(rel.fromSourceId);
      rel.toSourceId = qualify(rel.toSourceId);
      result_.semanticRelationships.push_back(std::move(rel));
    }
  }

  const dotbim::Model& source_;
  dotbim::Model& result_;
  std::string_view key_;
  GeometryIds& ids_;
  std::stop_token stop_;
  glm::dmat4 worldFromImported_;
  size_t vertexBase_;
  size_t indexBase_;
  RemappedGeometry localGeometry_;
  RemappedGeometry& geometry_;
  bool authored_;
  std::unordered_map<uint32_t, uint32_t> occurrenceIds_;
  std::unordered_map<std::string_view, std::string_view> uniqueIdsByGuid_;
};

void appendImportReport(dotbim::Model& model, const IfcFederationInput& input,
                        const IfcFederationSourceReceipt& receipt, std::stop_token stop) {
  if (!input.visible)
    return;
  auto& report = model.importReport;
  if (!receipt.federationFromProjectMetres) {
    report.completeness = ImportCompleteness::Partial;
    report.diagnostics.push_back({"IFC_SOURCE", 0, 0, {}, input.key + ". " + receipt.diagnostic});
    ++report.representationWarnings["IFC_SOURCE"];
    return;
  }
  const auto& source = input.source->model.importReport;
  report.sourceProductCount += source.sourceProductCount;
  report.importedProductCount += source.importedProductCount;
  report.skippedProductCount += source.skippedProductCount;
  report.partialProductCount += source.partialProductCount;
  if (source.completeness == ImportCompleteness::Partial)
    report.completeness = ImportCompleteness::Partial;
  for (auto issue : source.diagnostics) {
    util::checkModelImportCancellation(stop);
    issue.reason = input.key + ". " + issue.reason;
    report.diagnostics.push_back(std::move(issue));
  }
  for (const auto& [type, count] : source.representationWarnings)
    report.representationWarnings[type] += count;
}

} // namespace

std::string QualifyIfcFederationSourceId(std::string_view key, std::string_view raw) {
  if (key.empty() || raw.empty())
    throw std::invalid_argument("A qualified IFC occurrence needs a source key and source ID.");
  std::string result(kIfcFederationSourcePrefix);
  result += std::to_string(key.size());
  result += ':';
  result += key;
  result += raw;
  return result;
}

IfcFederationSource LoadIfcFederationSource(const std::filesystem::path& path,
                                            std::optional<util::ContentFingerprint> expected,
                                            std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  IfcFederationSource result{.path = path};
  RevisionSourceEvidence evidence;
  result.model = LoadRevisionFromStep(readVerifiedSource(path, expected, result.fingerprint, stop),
                                      evidence, stop, SurfaceRecovery::Display);
  if (result.model.elements.empty() || result.model.indices.empty() || result.model.vertices.empty())
    throw std::runtime_error("The native IFC source has no drawable geometry to federate.");
  result.commonFromProjectMetres = evidence.commonFromProjectMeters;
  result.coordinateReference = std::move(evidence.coordinateReference);
  result.horizontalReference = std::move(evidence.horizontalReference);
  result.verticalReference = std::move(evidence.verticalReference);
  result.mapMetresPerUnit = evidence.mapMetresPerUnit;
  if (!evidence.coordinateDiagnostic.empty())
    appendDiagnostic(result.diagnostic, evidence.coordinateDiagnostic);
  if (result.model.importReport.completeness == ImportCompleteness::Partial)
    appendDiagnostic(result.diagnostic, result.model.importReport.summary());
  attachAuthoredPlacements(result, evidence, stop);
  return result;
}

IfcFederationResult ComposeIfcFederation(std::span<const IfcFederationInput> sources,
                                         std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  IfcFederationResult result;
  auto& model = result.model;
  model.unitMetadata = {.hasSourceUnits = true, .sourceUnits = "metre", .hasMetersPerUnit = true,
                        .hasImportScale = true, .hasEffectiveImportScale = true};
  model.semanticUnitContext = dotbim::SemanticUnitContext{
      .sourceMetersPerUnit = 1.0, .metersPerImportedUnit = 1.0,
      .sourceUnits = "metre", .provenance = "IFC federation physical frame"};
  model.georeferenceMetadata.hasSourceUpAxis = true;
  model.georeferenceMetadata.sourceUpAxis = "Y";
  model.importReport.sourceFormat = "IFC federation";
  model.importReport.completeness = ImportCompleteness::Complete;
  result.sources.reserve(sources.size());
  GeometryIds ids;
  std::unordered_set<std::string_view> keys;
  for (const auto& input : sources) {
    util::checkModelImportCancellation(stop);
    if (input.key.empty() || !keys.insert(input.key).second)
      throw std::invalid_argument("The IFC federation requires unique source keys.");
    auto& receipt = result.sources.emplace_back(alignmentReceipt(
        input, sources.front(), result.sources.empty() ? nullptr : &result.sources.front()));
    appendImportReport(model, input, receipt, stop);
    if (input.visible && receipt.federationFromProjectMetres)
      SourceRemap(*input.source, receipt, model, ids, stop).append();
  }
  return result;
}

dotbim::Model ComposeAuthoredBim(const dotbim::Model* base, std::span<const AuthoredBimInput> instances,
                                std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  dotbim::Model model = base ? *base : dotbim::Model{};
  model.importReport.sourceFormat = "Authored BIM";
  GeometryIds ids;
  const auto reserveMeshIds = [&](const auto& ranges) {
    for (const auto& row : ranges) {
      if (row.meshId == kInvalidIndex)
        throw std::runtime_error("The base BIM model exceeds renderer mesh ID capacity.");
      ids.nextMesh = std::max(ids.nextMesh, row.meshId + 1);
    }
  };
  reserveMeshIds(model.meshRanges);
  reserveMeshIds(model.nativePointRanges);
  reserveMeshIds(model.nativeCurveRanges);
  reserveMeshIds(model.meshletClusters);
  for (const auto& row : model.elements) {
    if (row.surfaceOccurrenceId == kInvalidIndex)
      throw std::runtime_error("The base BIM model exceeds renderer occurrence capacity.");
    ids.nextOccurrence = std::max(ids.nextOccurrence, row.surfaceOccurrenceId + 1);
  }
  std::unordered_map<const dotbim::Model*, RemappedGeometry> geometry;
  std::unordered_set<std::string_view> keys;
  for (const auto& instance : instances) {
    util::checkModelImportCancellation(stop);
    if (!instance.asset || instance.key.empty() || !keys.insert(instance.key).second)
      throw std::invalid_argument("Authored BIM instances need an asset and a unique instance key.");
    const auto determinant = glm::determinant(glm::dmat3(instance.rendererFromImported));
    if (!affine(instance.rendererFromImported) || !std::isfinite(determinant) || determinant == 0.0)
      throw std::invalid_argument("An authored BIM placement is outside the renderer coordinate range.");
    auto& remapped = geometry[instance.asset];
    SourceRemap(*instance.asset, instance.key, instance.rendererFromImported, model, ids, stop, &remapped).append();
  }
  return model;
}

} // namespace container::geometry::ifc
