#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/renderer/bim/BimGeoreferenceTransform.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/core/IfcTerrainLayer.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/picking/PickClip.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/IfcFederationWorkspace.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProjectRecovery.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <future>
#include <random>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include <glm/gtc/type_ptr.hpp>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
namespace ifc = geometry::ifc;
using Command = ui::IfcSourcesCommand;
using Coordinates = util::IfcFederationCoordinateEvidence;
using Units = util::IfcFederationUnitEvidence;

struct FederationDocument {
  util::IfcFederationWorkspace workspace;
  fs::path path;
  // Same ordering as the workspace. A failed open keeps its reference and a
  // diagnostic, while a failed reload keeps the previously imported payload.
  struct SourceState {
    std::shared_ptr<const ifc::IfcFederationSource> retained;
    bool placed{};
    std::string diagnostic;
  };
  std::vector<SourceState> states;
  std::vector<std::string> siteLayerDiagnostics;
  std::vector<std::shared_ptr<const IfcTerrainRaster>> terrainRasters;
};

struct PreparedFederation {
  FederationDocument document;
  std::optional<BimManager::PreparedScene> scene;
  bool replaceGeometry{true};
};

fs::path AbsoluteIfcPath(std::string_view text) {
  const auto path = fs::absolute(util::pathFromUtf8(text)).lexically_normal();
  auto extension = path.extension().string();
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return std::tolower(c); });
  if (extension != ".ifc") throw std::runtime_error("Choose a native .ifc source file.");
  return path;
}

std::string NewWorkspaceKey() {
  std::random_device random;
  return std::format("ifc-{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
}

util::IfcFederationMatrix SaveMatrix(const glm::dmat4& matrix) {
  util::IfcFederationMatrix saved{};
  std::copy_n(glm::value_ptr(matrix), saved.size(), saved.begin());
  return saved;
}

std::optional<glm::dmat4> ReadMatrix(const util::IfcFederationSource& source) {
  if (!source.projectFromSourceMeters) return std::nullopt;
  return glm::make_mat4(source.projectFromSourceMeters->data());
}

util::SitePoint SitePointFrom(glm::dvec3 point) {
  return {point.x, point.y, point.z};
}

glm::dvec3 SitePointTo(const util::SitePoint& point) {
  return {point[0], point[1], point[2]};
}

bool UsesAuthoredIfcUnits(const util::IfcFederationSource& saved, const ifc::IfcFederationSource& source) {
  return saved.metresPerSourceUnit && source.model.semanticUnitContext &&
         saved.metresPerSourceUnit == source.model.semanticUnitContext->sourceMetersPerUnit;
}

std::optional<util::SiteFrame> SiteFrameFromAnchor(const FederationDocument& document) {
  if (document.states.empty() || !document.states.front().placed) return std::nullopt;
  const auto& anchor = *document.states.front().retained;
  const auto& saved = document.workspace.sources.front();
  const auto placed = ReadMatrix(saved);
  if (!placed || anchor.horizontalReference.empty() || !anchor.mapMetresPerUnit ||
      !UsesAuthoredIfcUnits(saved, anchor)) return std::nullopt;
  // The verified IFC map is right-handed and Y-up here. Remove the IFC's
  // workspace placement before expressing the workspace origin in ENH.
  const glm::dmat4 mapFromProject = anchor.commonFromProjectMetres * glm::inverse(*placed);
  constexpr double tolerance = 1e-8;
  if (glm::length(glm::dvec3(mapFromProject[1]) - glm::dvec3(0, 1, 0)) > tolerance)
    return std::nullopt;
  const auto origin = mapFromProject[3];
  const auto angle = glm::degrees(std::atan2(-mapFromProject[0].z, mapFromProject[0].x));
  if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
      !std::isfinite(angle)) return std::nullopt;
  return util::SiteFrame{anchor.horizontalReference, anchor.verticalReference,
                         {origin.x, -origin.z, origin.y}, angle};
}

size_t SourcePosition(const FederationDocument& document, std::string_view key) {
  const auto& sources = document.workspace.sources;
  const auto found = std::ranges::find(sources, key, &util::IfcFederationSource::key);
  if (found == sources.end()) throw std::runtime_error("The IFC source is no longer in this workspace.");
  return static_cast<size_t>(found - sources.begin());
}

size_t SiteLayerPosition(const util::SiteWorkspace& site, std::string_view key) {
  const auto found = std::ranges::find(site.layers, key, &util::SiteLayer::key);
  if (found == site.layers.end()) throw std::runtime_error("The site layer is no longer registered.");
  return static_cast<size_t>(found - site.layers.begin());
}

size_t AvailableTerrainSamples(const util::SiteWorkspace& site, size_t replacing) {
  size_t retained = 0;
  for (size_t index = 0; index < site.layers.size(); ++index) {
    if (index != replacing && site.layers[index].terrain) {
      const auto& crop = site.layers[index].terrain->window;
      retained += size_t(crop.width) * crop.height;
    }
  }
  return util::kMaxSiteTerrainSamples - retained;
}

bool HasVerifiedIfcSiteHeight(const FederationDocument& document, size_t index) {
  const auto& source = document.workspace.sources[index];
  const auto& state = document.states[index];
  if (!document.workspace.site || !state.placed || !state.retained || !source.projectFromSourceMeters)
    return false;
  const auto& frame = document.workspace.site->frame;
  if (!util::CompatibleSiteHeights(frame.verticalReference, source.verticalReference) ||
      state.retained->horizontalReference.empty() || !UsesAuthoredIfcUnits(source, *state.retained)) return false;
  const glm::dmat4 placed = *ReadMatrix(source);
  if (glm::length(glm::dvec3(placed[1]) - glm::dvec3(0, 1, 0)) > 1e-8) return false;
  const double siteHeight = frame.originMetres[2] + placed[3].y;
  return std::abs(siteHeight - state.retained->commonFromProjectMetres[3].y) <= 1e-6;
}

std::optional<util::SiteResidual> SiteCheckResidual(const FederationDocument& document,
                                                    const util::SiteCheckPoint& check) {
  const auto& site = *document.workspace.site;
  const auto layerIndex = SiteLayerPosition(site, check.layerKey);
  const auto& layer = site.layers[layerIndex];
  if (layer.fingerprint != check.layerFingerprint || !document.siteLayerDiagnostics[layerIndex].empty())
    return std::nullopt;
  std::string_view reference = site.frame.verticalReference;
  if (!check.ifcSourceKey.empty()) {
    const auto& sources = document.workspace.sources;
    const auto source = std::ranges::find(sources, check.ifcSourceKey, &util::IfcFederationSource::key);
    if (source == sources.end() || !check.ifcFingerprint || source->fingerprint != *check.ifcFingerprint ||
        source->projectFromSourceMeters != check.ifcProjectFromSourceMetres)
      return std::nullopt;
    const auto index = static_cast<size_t>(source - sources.begin());
    if (!document.states[index].placed) return std::nullopt;
    if (!HasVerifiedIfcSiteHeight(document, index)) reference = {};
  }
  return util::CompareSitePoint(site.frame, layer, check.projectMetres, check.layerCoordinates, reference);
}

void InspectSiteLayers(FederationDocument& document, std::stop_token stop) {
  document.siteLayerDiagnostics.clear();
  document.terrainRasters.clear();
  if (!document.workspace.site) return;
  auto& site = *document.workspace.site;
  document.terrainRasters.resize(site.layers.size());
  for (size_t index = 0; index < site.layers.size(); ++index) {
    auto& layer = site.layers[index];
    auto& diagnostic = document.siteLayerDiagnostics.emplace_back();
    try {
      if (layer.terrain) {
        auto proposed = layer;
        document.terrainRasters[index] = LoadIfcTerrainRaster(proposed, site.frame,
            AvailableTerrainSamples(site, index), true, stop);
        layer = std::move(proposed);
      } else if (util::FingerprintFileContent(layer.path, stop) != layer.fingerprint) {
        diagnostic = "The file differs from the registered revision.";
      }
    } catch (const std::exception& error) {
      if (stop.stop_requested()) throw;
      diagnostic = error.what();
    }
  }
}

std::string_view CoordinateLabel(Coordinates evidence) {
  switch (evidence) {
  case Coordinates::SharedEngineering: return "Workspace origin";
  case Coordinates::IfcMapConversion: return "IFC map conversion";
  case Coordinates::Manual: return "Explicit placement";
  default: return "Unestablished";
  }
}

void LoadSource(FederationDocument& document, size_t index, bool verify, std::stop_token stop) {
  auto& source = document.workspace.sources[index];
  auto& state = document.states[index];
  state.retained = std::make_shared<ifc::IfcFederationSource>(ifc::LoadIfcFederationSource(
      source.path, verify ? std::optional{source.fingerprint} : std::nullopt, stop));
  source.fingerprint = state.retained->fingerprint;
  state.diagnostic.clear();
}

PreparedFederation PrepareFederation(FederationDocument document, const ui::IfcSourcesRequest& request,
                                     bool generateLods, std::stop_token stop) {
  auto& sources = document.workspace.sources;
  std::optional<size_t> reload;
  bool requirePlacedOnReload = false;
  switch (request.command) {
  case Command::Open:
    document.path = fs::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    document.workspace = util::LoadIfcFederationWorkspace(document.path);
    document.states.assign(sources.size(), {});
    for (size_t index = 0; index < sources.size(); ++index) {
      try {
        LoadSource(document, index, true, stop);
      } catch (const std::exception& error) {
        if (stop.stop_requested()) throw;
        document.states[index].diagnostic = error.what();
      }
    }
    InspectSiteLayers(document, stop);
    break;
  case Command::AddSiteLayer: {
    if (!request.siteLayer || !document.workspace.site)
      throw std::runtime_error("Set the site frame before registering a layer.");
    if (document.workspace.site->layers.size() >= util::kMaxSiteLayers)
      throw std::runtime_error("The workspace has reached its site layer limit.");
    auto& site = *document.workspace.site;
    auto layer = *request.siteLayer;
    if (!request.path.empty()) layer.path = util::pathFromUtf8(request.path);
    if (layer.path.empty()) throw std::runtime_error("Choose a local site layer file.");
    layer.path = fs::absolute(layer.path).lexically_normal();
    layer.key = NewWorkspaceKey();
    if (layer.name.empty()) layer.name = util::pathToUtf8(layer.path.stem());
    layer.horizontalReference = util::NormalizeSiteReference(layer.horizontalReference);
    layer.verticalReference = util::NormalizeSiteReference(layer.verticalReference);
    std::shared_ptr<const IfcTerrainRaster> terrain;
    if (layer.terrain) {
      terrain = LoadIfcTerrainRaster(layer, site.frame, AvailableTerrainSamples(site, site.layers.size()), false, stop);
    } else {
      layer.projectFromSource = util::BuildSiteLayerTransform(site.frame, layer);
      layer.fingerprint = util::FingerprintFileContent(layer.path, stop);
    }
    site.layers.push_back(std::move(layer));
    document.siteLayerDiagnostics.emplace_back();
    document.terrainRasters.push_back(std::move(terrain));
    util::ValidateIfcFederationWorkspace(document.workspace);
    if (!site.layers.back().terrain) return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::SetSiteFrame: {
    if (!request.siteFrame) throw std::runtime_error("Enter the site reference and origin.");
    auto frame = *request.siteFrame;
    frame.horizontalReference = util::NormalizeSiteReference(frame.horizontalReference);
    frame.verticalReference = util::NormalizeSiteReference(frame.verticalReference);
    const bool entering = document.workspace.key.empty();
    if (entering) document.workspace.key = NewWorkspaceKey();
    if (!document.workspace.site) document.workspace.site.emplace();
    auto& site = *document.workspace.site;
    site.frame = std::move(frame);
    for (auto& layer : site.layers) layer.projectFromSource = util::BuildSiteLayerTransform(site.frame, layer);
    util::ValidateIfcFederationWorkspace(document.workspace);
    if (!entering && !std::ranges::any_of(document.terrainRasters, [](const auto& raster) { return bool(raster); }))
      return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::SetTerrainWindow:
  case Command::SetTerrainVisibility:
  case Command::ExportTerrainSamples:
  case Command::RemoveSiteLayer: {
    if (!document.workspace.site) throw std::runtime_error("Set the site frame first.");
    auto& site = *document.workspace.site;
    const auto index = SiteLayerPosition(site, request.sourceKey);
    auto& layer = site.layers[index];
    if (request.command == Command::SetTerrainWindow) {
      if (layer.kind != util::SiteLayerKind::Terrain || !request.terrainSettings)
        throw std::runtime_error("Choose a terrain layer and raster window.");
      layer.terrain = *request.terrainSettings;
      document.terrainRasters[index] = LoadIfcTerrainRaster(layer, site.frame,
          AvailableTerrainSamples(site, index), false, stop);
      document.siteLayerDiagnostics[index].clear();
    } else if (request.command == Command::SetTerrainVisibility) {
      if (!layer.terrain) throw std::runtime_error("Load a raster window first.");
      layer.terrain->visible = request.visible;
    } else if (request.command == Command::ExportTerrainSamples) {
      if (!layer.terrain || !document.terrainRasters[index])
        throw std::runtime_error("Load a raster window before exporting samples.");
      ExportIfcTerrainSamples(util::pathFromUtf8(request.path), site.frame, layer,
                              *document.terrainRasters[index], stop);
      return {.document = std::move(document), .replaceGeometry = false};
    } else {
      if (site.section && site.section->terrainLayerKey == layer.key)
        throw std::runtime_error("Clear the site section before removing its terrain layer.");
      if (std::ranges::any_of(site.checks, [&](const auto& check) { return check.layerKey == request.sourceKey; }))
        throw std::runtime_error("Remove the control checks for this site layer first.");
      const bool hadTerrain = layer.terrain && document.terrainRasters[index];
      site.layers.erase(site.layers.begin() + index);
      document.siteLayerDiagnostics.erase(document.siteLayerDiagnostics.begin() + index);
      document.terrainRasters.erase(document.terrainRasters.begin() + index);
      if (!hadTerrain) return {.document = std::move(document), .replaceGeometry = false};
    }
    break;
  }
  case Command::Add: {
    if (sources.size() >= util::kMaxIfcFederationSources)
      throw std::runtime_error("The IFC workspace has reached its source limit.");
    if (document.workspace.key.empty()) document.workspace.key = NewWorkspaceKey();
    const auto path = AbsoluteIfcPath(request.path);
    std::string key;
    do { key = NewWorkspaceKey(); }
    while (std::ranges::find(sources, key, &util::IfcFederationSource::key) != sources.end());
    sources.push_back({.key = std::move(key),
                       .name = request.name.empty() ? util::pathToUtf8(path.stem()) : request.name,
                       .path = path});
    document.states.emplace_back();
    LoadSource(document, sources.size() - 1, false, stop);
    break;
  }
  case Command::Reload: {
    reload = SourcePosition(document, request.sourceKey);
    auto& source = sources[*reload];
    requirePlacedOnReload = document.states[*reload].placed;
    if (!request.path.empty()) source.path = AbsoluteIfcPath(request.path);
    LoadSource(document, *reload, false, stop);
    break;
  }
  case Command::SetVisibility:
    sources[SourcePosition(document, request.sourceKey)].visible = request.visible;
    break;
  case Command::ApplyPlacement: {
    const auto index = SourcePosition(document, request.sourceKey);
    if (!document.states[index].retained)
      throw std::runtime_error("Reload this IFC file before changing its placement.");
    if (!request.projectFromSourceMetres)
      throw std::runtime_error("Enter a rigid IFC placement.");
    auto& source = sources[index];
    source.projectFromSourceMeters = SaveMatrix(*request.projectFromSourceMetres);
    source.coordinateEvidence = Coordinates::Manual;
    source.coordinateReference.clear();
    source.metresPerSourceUnit = request.declaredMetresPerSourceUnit;
    source.unitEvidence = source.metresPerSourceUnit ? Units::Manual : Units::Unknown;
    util::ValidateIfcFederationWorkspace(document.workspace);
    break;
  }
  default:
    throw std::logic_error("Unexpected IFC source preparation command.");
  }

  std::vector<ifc::IfcFederationInput> inputs;
  inputs.reserve(sources.size());
  for (size_t index = 0; index < sources.size(); ++index) {
    const auto& source = sources[index];
    inputs.push_back({source.key, document.states[index].retained.get(), source.visible,
        ReadMatrix(source), source.unitEvidence == Units::Manual ? source.metresPerSourceUnit : std::nullopt});
  }
  auto composition = ifc::ComposeIfcFederation(inputs, stop);
  std::vector<util::ContentFingerprint> fingerprints;
  for (size_t index = 0; index < sources.size(); ++index) {
    auto& state = document.states[index];
    if (!state.retained) continue;
    auto& source = sources[index];
    const auto& receipt = composition.sources[index];
    state.placed = receipt.federationFromProjectMetres.has_value() && receipt.metresPerSourceUnit.has_value();
    state.diagnostic = receipt.diagnostic;
    if (reload == index && requirePlacedOnReload && !state.placed)
      throw std::runtime_error("The reloaded source could not be placed. " + state.diagnostic);
    if (source.unitEvidence != Units::Manual) {
      source.metresPerSourceUnit = receipt.metresPerSourceUnit;
      source.unitEvidence = source.metresPerSourceUnit ? Units::Ifc : Units::Unknown;
    }
    source.horizontalReference = receipt.horizontalReference;
    source.verticalReference = receipt.verticalReference;
    source.mapMetresPerUnit = receipt.mapMetresPerUnit;
    if (state.placed && !source.projectFromSourceMeters) {
      source.projectFromSourceMeters = SaveMatrix(*receipt.federationFromProjectMetres);
      source.coordinateEvidence = receipt.coordinateReference.empty()
          ? Coordinates::SharedEngineering : Coordinates::IfcMapConversion;
      source.coordinateReference = receipt.coordinateReference;
    }
    source.evidenceNote = state.diagnostic;
    if (state.placed && source.visible) fingerprints.push_back(source.fingerprint);
  }
  if (!document.workspace.site) {
    if (auto frame = SiteFrameFromAnchor(document))
      document.workspace.site = util::SiteWorkspace{.frame = std::move(*frame)};
  }
  util::ValidateIfcFederationWorkspace(document.workspace);
  std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>> terrainLods;
  if (document.workspace.site) {
    const auto& layers = document.workspace.site->layers;
    for (size_t index = 0; index < layers.size(); ++index) {
      const auto& layer = layers[index];
      const auto& loaded = document.terrainRasters[index];
      if (layer.terrain && layer.terrain->visible && loaded &&
          AppendIfcTerrainMesh(composition.model, terrainLods, layer, *loaded, stop))
        fingerprints.push_back(layer.fingerprint);
    }
  }
  PreparedFederation prepared{std::move(document)};
  if (!composition.model.elements.empty()) {
    const auto& key = prepared.document.workspace.key;
    const auto digest = util::FingerprintContent(std::span(
        reinterpret_cast<const unsigned char*>(key.data()), key.size()), stop).digest;
    prepared.scene = BimManager::prepareIfcFederation(std::move(composition.model),
        fs::path("ifc-federation-" + digest + ".vsrfederation"), std::move(fingerprints), generateLods, stop,
        terrainLods);
  }
  return prepared;
}

std::optional<util::IfcFederationSelection> CaptureSelection(
    const FederationDocument& document, const BimManager* manager, uint32_t objectIndex) {
  const auto metadata = manager ? manager->metadataForObject(objectIndex) : std::nullopt;
  if (metadata) {
    const auto id = ifc::SplitIfcFederationSourceId(metadata->sourceId);
    if (!id) return std::nullopt;
    const auto& source = document.workspace.sources[SourcePosition(document, id->sourceKey)];
    return util::IfcFederationSelection{source.key, source.fingerprint, std::string(metadata->guid),
                                        std::string(id->rawSourceId)};
  }
  if (const auto& saved = document.workspace.selection) {
    const auto index = SourcePosition(document, saved->sourceKey);
    const auto& source = document.workspace.sources[index];
    if (!source.visible || !document.states[index].placed || saved->fingerprint != source.fingerprint)
      return saved;
  }
  return std::nullopt;
}

std::optional<uint32_t> ResolveSelection(const FederationDocument& document, const BimManager& manager) {
  const auto& selection = document.workspace.selection;
  if (!selection) return std::nullopt;
  const auto index = SourcePosition(document, selection->sourceKey);
  if (!document.workspace.sources[index].visible ||
      document.workspace.sources[index].fingerprint != selection->fingerprint) return std::nullopt;
  const bool hasSourceId = !selection->ifcSourceId.empty();
  const auto matches = hasSourceId ? manager.objectIndicesForSourceId(
      ifc::QualifyIfcFederationSourceId(selection->sourceKey, selection->ifcSourceId))
      : manager.objectIndicesForGuid(selection->ifcGuid);
  std::optional<uint32_t> resolved;
  std::string_view resolvedId;
  for (const uint32_t object : matches) {
    const auto row = manager.metadataForObject(object);
    if (!row || (!selection->ifcGuid.empty() && row->guid != selection->ifcGuid)) continue;
    const auto identity = ifc::SplitIfcFederationSourceId(row->sourceId);
    if (!identity || identity->sourceKey != selection->sourceKey) continue;
    if (resolved && resolvedId != row->sourceId) return std::nullopt;
    resolved = object;
    resolvedId = row->sourceId;
  }
  return resolved;
}

struct SiteSectionProfile {
  std::shared_ptr<const ui::IfcSiteSectionProfileUi> display;
  std::vector<geometry::TerrainSectionSegment> terrain;
  std::vector<BimSiteSectionLine> ifc;
  std::vector<bool> qualifiedIfcHeights;
};

struct SiteSectionCacheKey {
  uint64_t generation{}, geometry{}, transforms{}, metadata{};
  BimDrawFilter filter;
  bool operator==(const SiteSectionCacheKey&) const = default;
};

SiteSectionProfile BuildSiteSectionProfile(const FederationDocument& document, const BimManager* manager,
                                          const BimDrawFilter& filter, uint64_t revision) {
  const auto& site = *document.workspace.site;
  const auto& section = *site.section;
  auto profile = std::make_shared<ui::IfcSiteSectionProfileUi>();
  profile->revision = revision;
  profile->verticalReference = site.frame.verticalReference;
  const auto start = util::ProjectCoordinates(site.frame,
      {section.startEastNorthMetres[0], section.startEastNorthMetres[1], site.frame.originMetres[2]});
  const auto end = util::ProjectCoordinates(site.frame,
      {section.endEastNorthMetres[0], section.endEastNorthMetres[1], site.frame.originMetres[2]});
  const glm::dvec2 startXZ{start[0], start[2]}, endXZ{end[0], end[2]};
  profile->lengthMetres = std::hypot(endXZ.x - startXZ.x, endXZ.y - startXZ.y);
  profile->startProjectMetres = start;
  profile->endProjectMetres = end;

  const auto layerIndex = SiteLayerPosition(site, section.terrainLayerKey);
  const auto& layer = site.layers[layerIndex];
  profile->terrainName = layer.name;
  SiteSectionProfile result;
  const auto& raster = document.terrainRasters[layerIndex];
  if (raster) {
    profile->terrainHeightQualified = HasQualifiedTerrainHeight(site.frame, layer);
    result.terrain = geometry::BuildTerrainSectionProfile(
        raster->grid(), glm::make_mat4(layer.projectFromSource.data()), startXZ, endXZ);
    profile->terrain.reserve(result.terrain.size());
    for (const auto& line : result.terrain) {
      profile->terrain.push_back({line.fromStationMetres, line.toStationMetres,
          site.frame.originMetres[2] + line.fromProjectHeightMetres,
          site.frame.originMetres[2] + line.toProjectHeightMetres});
    }
    if (!result.terrain.empty()) {
      profile->startProjectMetres[1] = result.terrain.front().fromProjectHeightMetres;
      profile->endProjectMetres[1] = profile->startProjectMetres[1];
    } else {
      profile->diagnostic = "No complete terrain samples intersect this line.";
    }
  } else {
    profile->diagnostic = "The referenced terrain crop is unavailable.";
  }

  if (manager) {
    auto sectionDrawing = manager->siteSectionDrawingLines(startXZ, endXZ, filter);
    if (!sectionDrawing.diagnostic.empty()) {
      if (!profile->diagnostic.empty()) profile->diagnostic += ' ';
      profile->diagnostic += sectionDrawing.diagnostic;
    }
    std::vector<bool> qualifiedSources;
    qualifiedSources.reserve(document.workspace.sources.size());
    for (size_t index = 0; index < document.workspace.sources.size(); ++index)
      qualifiedSources.push_back(HasVerifiedIfcSiteHeight(document, index));
    struct OccurrenceInfo {
      std::string label;
      bool qualified{};
    };
    std::unordered_map<uint32_t, OccurrenceInfo> occurrences;
    result.ifc.reserve(sectionDrawing.lines.size());
    result.qualifiedIfcHeights.reserve(sectionDrawing.lines.size());
    profile->ifc.reserve(sectionDrawing.lines.size());
    for (const auto& line : sectionDrawing.lines) {
      auto [occurrence, inserted] = occurrences.try_emplace(line.objectIndex);
      if (inserted) {
        const auto metadata = manager->metadataForObject(line.objectIndex);
        if (metadata) {
          if (const auto id = ifc::SplitIfcFederationSourceId(metadata->sourceId)) {
            const auto index = SourcePosition(document, id->sourceKey);
            const auto& source = document.workspace.sources[index];
            occurrence->second.label = std::format("{} / {} ({})", source.name,
                metadata->displayName.empty() ? metadata->type : metadata->displayName, id->rawSourceId);
            occurrence->second.qualified = qualifiedSources[index];
          }
        }
      }
      if (occurrence->second.label.empty()) continue;
      profile->ifc.push_back({line.a.x, line.b.x, site.frame.originMetres[2] + line.a.y,
          site.frame.originMetres[2] + line.b.y, occurrence->second.label});
      result.ifc.push_back(line);
      result.qualifiedIfcHeights.push_back(occurrence->second.qualified);
    }
    profile->ifcHeightsQualified = !result.ifc.empty() &&
        std::ranges::all_of(result.qualifiedIfcHeights, [](bool qualified) { return qualified; });
  }
  result.display = std::move(profile);
  return result;
}

std::optional<double> SiteSectionGroundHeight(const SiteSectionProfile& section, double station) {
  const auto hit = std::ranges::lower_bound(section.terrain, station, {},
                                            &geometry::TerrainSectionSegment::toStationMetres);
  if (hit == section.terrain.end() || station < hit->fromStationMetres) return std::nullopt;
  const double blend = (station - hit->fromStationMetres) / (hit->toStationMetres - hit->fromStationMetres);
  return std::lerp(hit->fromProjectHeightMetres, hit->toProjectHeightMetres, blend);
}

} // namespace

struct RendererFrontend::IfcFederationSession {
  FederationDocument active;
  std::future<PreparedFederation> pending;
  std::stop_source stop;
  uint64_t generation{};
  uint64_t siteResidualGeneration{UINT64_MAX};
  std::vector<std::optional<util::SiteResidual>> siteResiduals;
  std::optional<ui::IfcTerrainPickUiState> terrainPick;
  uint64_t sectionRevision{};
  std::optional<SiteSectionCacheKey> sectionKey;
  SiteSectionProfile sectionProfile;
  std::optional<ui::IfcSiteSectionProbeUi> sectionProbe;
  Command preparing{};
  std::string affectedSource;
  std::string diagnostic;
  bool error{};
};

std::string_view RendererFrontend::ifcFederationWorkspaceKey() const noexcept {
  return ifcFederation_ ? std::string_view(ifcFederation_->active.workspace.key) : std::string_view{};
}

bool RendererFrontend::ifcFederationOwnsBimSlot() const noexcept {
  return ifcFederation_ && (!ifcFederationWorkspaceKey().empty() || ifcFederation_->pending.valid());
}

bool RendererFrontend::hasVisibleIfcTerrain() const {
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site) return false;
  const auto& document = ifcFederation_->active;
  for (size_t i = 0; i < document.terrainRasters.size(); ++i) {
    const auto& layer = document.workspace.site->layers[i];
    if (document.terrainRasters[i] && layer.terrain->visible) return true;
  }
  return false;
}

void RendererFrontend::clearIfcTerrainPick() {
  if (ifcFederation_) ifcFederation_->terrainPick.reset();
}

bool RendererFrontend::selectIfcTerrainAtCursor(uint32_t objectIndex, const container::gpu::CameraData& camera,
    VkExtent2D extent, double x, double y, const container::gpu::SceneClipState& boxClip,
    std::optional<glm::vec4> sectionPlane) {
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site || !subs_.bimManager) return false;
  const auto metadata = subs_.bimManager->metadataForObject(objectIndex);
  const auto key = metadata ? IfcTerrainLayerKey(metadata->sourceId) : std::string_view{};
  if (key.empty()) return false;
  const auto& document = ifcFederation_->active;
  const auto& site = *document.workspace.site;
  const auto index = SiteLayerPosition(site, key);
  const auto& raster = document.terrainRasters[index];
  const auto& layer = site.layers[index];
  const auto ray = MakeMeasurementPickRay(glm::dmat4(camera.inverseViewProj),
      {extent.width, extent.height}, {x, y});
  const auto hit = raster && ray ? geometry::PickTerrainSurface(raster->grid(),
      glm::make_mat4(layer.projectFromSource.data()), ray->origin, ray->direction) : std::nullopt;
  if (!hit || boxClipPlanesClip(glm::vec3(hit->projectPosition), boxClip) ||
      (sectionPlane && glm::dot(glm::dvec4(*sectionPlane), glm::dvec4(hit->projectPosition, 1.0)) < 0.0)) {
    selectBimObject(objectIndex);
    if (subs_.guiManager) subs_.guiManager->setStatusMessage("No valid source terrain sample under this pick.");
    return true;
  }
  selectBimObject(objectIndex, glm::vec3(hit->projectPosition));
  const auto project = SitePointFrom(hit->projectPosition);
  ifcFederation_->terrainPick = ui::IfcTerrainPickUiState{.key = layer.key, .name = layer.name,
      .projectMetres = project, .siteMetres = util::SiteCoordinates(site.frame, project),
      .rawElevation = hit->elevation, .heightVerified = HasQualifiedTerrainHeight(site.frame, layer)};
  return true;
}

bool RendererFrontend::readIfcFederationSitePoint(uint32_t objectIndex, glm::dvec3 projectPoint,
                                                  BimCoordinateReadout& readout) const {
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site || !subs_.bimManager) return false;
  const auto& document = ifcFederation_->active;
  const auto metadata = subs_.bimManager->metadataForObject(objectIndex);
  if (!metadata) return false;
  if (const auto terrainKey = IfcTerrainLayerKey(metadata->sourceId); !terrainKey.empty()) {
    const auto& pick = ifcFederation_->terrainPick;
    if (!pick || pick->key != terrainKey) return false;
    readout = buildBimCoordinateReadout(SitePointTo(pick->projectMetres), {});
    readout.crsLabel = document.workspace.site->frame.horizontalReference;
    readout.siteCoordinatesMetres = SitePointTo(pick->siteMetres);
    readout.siteVerticalReference = document.workspace.site->frame.verticalReference;
    readout.siteHeightVerified = pick->heightVerified;
    readout.pickedPoint = true;
    return true;
  }
  const auto identity = ifc::SplitIfcFederationSourceId(metadata->sourceId);
  if (!identity) return false;
  const auto index = SourcePosition(document, identity->sourceKey);
  const bool picked = selectionNavigationAnchor_.valid && selectionNavigationAnchor_.bimObject == objectIndex;
  if (picked) projectPoint = glm::dvec3(selectionNavigationAnchor_.point);
  const auto& frame = document.workspace.site->frame;
  readout = buildBimCoordinateReadout(projectPoint, {});
  readout.crsLabel = frame.horizontalReference;
  readout.siteCoordinatesMetres = SitePointTo(util::SiteCoordinates(frame, SitePointFrom(projectPoint)));
  readout.siteVerticalReference = document.workspace.sources[index].verticalReference;
  readout.siteHeightVerified = HasVerifiedIfcSiteHeight(document, index);
  readout.pickedPoint = picked;
  return true;
}

void RendererFrontend::stopIfcFederation() {
  if (!ifcFederation_) return;
  ifcFederation_->stop.request_stop();
  if (ifcFederation_->pending.valid()) ifcFederation_->pending.wait();
  ifcFederation_.reset();
}

void RendererFrontend::processIfcFederationUi() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeIfcSourcesRequest();
  if (!request && !ifcFederation_) return;
  if (!ifcFederation_) ifcFederation_ = std::make_shared<IfcFederationSession>();
  auto& session = *ifcFederation_;
  const auto pickedSource = [&]() -> std::optional<size_t> {
    if (!subs_.bimManager || !selectionNavigationAnchor_.valid ||
        selectionNavigationAnchor_.bimObject != selectedBimObjectIndex_) return std::nullopt;
    const auto metadata = subs_.bimManager->metadataForObject(selectedBimObjectIndex_);
    if (!metadata) return std::nullopt;
    const auto identity = ifc::SplitIfcFederationSourceId(metadata->sourceId);
    if (!identity) return std::nullopt;
    return SourcePosition(session.active, identity->sourceKey);
  };

  const auto refreshSection = [&] {
    const auto& site = session.active.workspace.site;
    if (!site || !site->section) {
      session.sectionKey.reset();
      session.sectionProfile = {};
      session.sectionProbe.reset();
      return;
    }
    const auto* manager = subs_.bimManager.get();
    auto filter = currentBimDrawFilter();
    if (!filter.isolateSelection && !filter.hideSelection) filter.selectedObjectIndex = UINT32_MAX;
    SiteSectionCacheKey key{session.generation, manager ? manager->geometryRevision() : 0,
        manager ? manager->transformRevision() : 0, manager ? manager->metadataRevision() : 0, std::move(filter)};
    if (session.sectionKey == key) return;
    session.sectionProbe.reset();
    try {
      session.sectionProfile = BuildSiteSectionProfile(session.active, manager, key.filter, ++session.sectionRevision);
    } catch (const std::exception& error) {
      auto failed = std::make_shared<ui::IfcSiteSectionProfileUi>();
      failed->diagnostic = error.what();
      session.sectionProfile = {.display = std::move(failed)};
    }
    session.sectionKey = std::move(key);
  };

  const auto locateSection = [&](const ui::IfcSiteSectionLocate& location) {
    refreshSection();
    const auto& section = session.sectionProfile;
    const auto& display = section.display;
    if (!display || display->revision != location.revision || display->lengthMetres <= 0.0 ||
        !std::isfinite(location.stationMetres) || !std::isfinite(location.elevationMetres) ||
        location.stationMetres < 0.0 || location.stationMetres > display->lengthMetres ||
        (location.ifcSegment && *location.ifcSegment >= section.ifc.size()))
      throw std::runtime_error("The site section changed. Select a location in the current profile.");
    const auto& frame = session.active.workspace.site->frame;
    ui::IfcSiteSectionProbeUi probe{.stationMetres = location.stationMetres};
    double height = location.elevationMetres - frame.originMetres[2];
    std::optional<uint32_t> object;
    if (location.ifcSegment) {
      const auto index = *location.ifcSegment;
      const auto& line = section.ifc[index];
      const auto delta = line.b - line.a;
      const glm::dvec2 cursor{location.stationMetres, height};
      const double span = glm::dot(delta, delta);
      if (!(span > 0.0) || !std::isfinite(span))
        throw std::runtime_error("The selected IFC cut is too small or too large to locate.");
      const double fraction = std::clamp(glm::dot(cursor - line.a, delta) / span, 0.0, 1.0);
      const auto point = line.a + fraction * delta;
      probe.stationMetres = point.x;
      height = point.y;
      probe.occurrenceLabel = display->ifc[index].occurrenceLabel;
      object = line.objectIndex;
    }
    const auto ground = SiteSectionGroundHeight(section, probe.stationMetres);
    if (ground) {
      probe.terrainElevationMetres = frame.originMetres[2] + *ground;
      if (!object) height = *ground;
    }
    if (location.ifcSegment && (!display->terrainHeightQualified ||
                                  !section.qualifiedIfcHeights[*location.ifcSegment])) {
      probe.verticalDiagnostic = "Terrain and this IFC occurrence have no verified common height reference.";
    } else if (!ground) {
      probe.verticalDiagnostic = "Terrain is unavailable at this station.";
    } else if (object) {
      probe.clearanceMetres = height - *ground;
    }

    const double fraction = probe.stationMetres / display->lengthMetres;
    probe.projectMetres = {std::lerp(display->startProjectMetres[0], display->endProjectMetres[0], fraction),
        height, std::lerp(display->startProjectMetres[2], display->endProjectMetres[2], fraction)};
    probe.siteMetres = util::SiteCoordinates(frame, probe.projectMetres);
    const glm::vec3 world(SitePointTo(probe.projectMetres));
    if (!std::isfinite(world.x) || !std::isfinite(world.y) || !std::isfinite(world.z))
      throw std::runtime_error("The selected location exceeds the viewport coordinate range.");
    if (object) selectBimObject(*object, world);
    const glm::vec4 clip = buffers_.cameraData.unjitteredViewProj * glm::vec4(world, 1.0f);
    if (subs_.cameraController && (clip.w <= 0.f || clip.z < 0.f || clip.z > clip.w ||
                                    std::abs(clip.x) > clip.w || std::abs(clip.y) > clip.w)) {
      subs_.cameraController->setSelectionPivotOverride({.center = world, .radius = 1.f, .valid = true});
      subs_.cameraController->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
    }
    session.sectionProbe = std::move(probe);
  };

  const auto install = [&](std::optional<BimManager::PreparedScene>& scene, bool keepView) {
    finishEditGestures();
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
      throw std::runtime_error("Could not retire the previous IFC scene's GPU work.");
    std::unique_ptr<BimManager> candidate;
    const auto publishDescriptors = [&](const BimManager* manager) {
      publishSceneObjectDescriptors();
      if (manager && manager->hasScene())
        subs_.sceneManager->updateAuxiliaryDescriptorSets(buffers_.cameras, manager->objectBuffers());
    };
    try {
      if (scene) {
        candidate = std::make_unique<BimManager>(svc_.ctx.deviceWrapper, svc_.allocationManager, svc_.pipelineManager);
        candidate->resizeObjectFrames(static_cast<uint32_t>(svc_.swapChainManager.imageCount()));
        candidate->createMeshletResidencyResources(util::executableDirectory());
        candidate->loadPreparedScene(std::move(*scene), *subs_.sceneManager);
        if (!candidate->hasScene()) throw std::runtime_error("The visible IFC sources have no drawable scene.");
      }
      publishDescriptors(candidate.get());
    } catch (...) {
      publishDescriptors(subs_.bimManager.get());
      throw;
    }
    subs_.bimManager.swap(candidate);
    try {
      syncSceneProviders();
    } catch (...) {
      subs_.bimManager.swap(candidate);
      publishDescriptors(subs_.bimManager.get());
      syncSceneProviders();
      throw;
    }
    const auto previousVisibility = bimViewpointVisibility_;
    setBimViewpointVisibility(keepView ? previousVisibility.get() : nullptr);
    activeAuxiliaryModelPath_.clear();
    activeAuxiliaryImportScale_ = 1.0f;
    selectedBimObjectIndex_ = UINT32_MAX;
    selectedBimDrawCommands_.clear();
    selectedBimNativePointDrawCommands_.clear();
    selectedBimNativeCurveDrawCommands_.clear();
    selectionNavigationAnchor_ = {};
    clearIfcTerrainPick();
    clearHoveredMeshNode();
    clearMeasurementCandidate();
    synchronizeSurfaceSelection();
    pollBimClash();
    pollBimSunHours();
    bimInspectionCache_.clear();
    invalidateDepthVisibilityFrames();
    if (subs_.ddgiManager) subs_.ddgiManager->resetSceneHistory();
    if (!keepView && subs_.bimManager) resetCameraForActiveScene();
  };

  try {
    if (request && request->documentGeneration == session.generation && request->command == Command::Cancel) {
      if (session.pending.valid()) session.stop.request_stop();
    }
    if (session.pending.valid() && session.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      if (session.stop.stop_requested()) {
        session.pending = {};
        session.diagnostic = "IFC source operation cancelled.";
      } else {
        auto candidate = session.pending.get();
        const bool opening = session.preparing == Command::Open || ifcFederationWorkspaceKey().empty();
        if (candidate.replaceGeometry && !opening)
          candidate.document.workspace.selection = CaptureSelection(session.active, subs_.bimManager.get(), selectedBimObjectIndex_);
        const bool entering = ifcFederationWorkspaceKey().empty();
        if (entering) updateReviewRecovery(true);
        if (candidate.replaceGeometry) install(candidate.scene, !opening);
        session.active = std::move(candidate.document);
        if (entering) {
          reviewProject_.reset();
          reviewInspection_.reset();
          restoreConstructionSchedule(std::nullopt);
        }
        ++session.generation;
        if (candidate.replaceGeometry && subs_.bimManager) {
          if (const auto object = ResolveSelection(session.active, *subs_.bimManager)) selectBimObject(*object);
        }
        switch (session.preparing) {
        case Command::Reload: session.diagnostic = "Reloaded IFC source."; break;
        case Command::SetSiteFrame: session.diagnostic = "Applied site frame."; break;
        case Command::AddSiteLayer: session.diagnostic = "Registered site layer."; break;
        case Command::RemoveSiteLayer: session.diagnostic = "Removed site layer reference."; break;
        case Command::ExportTerrainSamples: session.diagnostic = "Exported terrain samples."; break;
        default: session.diagnostic = "Updated IFC workspace."; break;
        }
      }
    }

    if (request && request->documentGeneration == session.generation && request->command != Command::Cancel) {
      if (session.pending.valid() || modelLoadPending())
        throw std::runtime_error("Finish the current model operation first.");
      session.error = false;
      session.diagnostic.clear();
      switch (request->command) {
      case Command::Close: {
        if (!ifcFederationWorkspaceKey().empty()) {
          std::optional<BimManager::PreparedScene> empty;
          install(empty, false);
          session.active = {};
          beginReviewRecoveryContext({});
          ++session.generation;
        }
        session.diagnostic = "Closed IFC workspace.";
        break;
      }
      case Command::Rename: {
        auto proposed = session.active.workspace;
        proposed.sources[SourcePosition(session.active, request->sourceKey)].name = request->name;
        util::ValidateIfcFederationWorkspace(proposed);
        session.active.workspace = std::move(proposed);
        ++session.generation;
        break;
      }
      case Command::Save: {
        auto proposed = session.active.workspace;
        proposed.selection = CaptureSelection(session.active, subs_.bimManager.get(), selectedBimObjectIndex_);
        auto path = request->path.empty() ? session.active.path :
            fs::absolute(util::pathFromUtf8(request->path)).lexically_normal();
        util::SaveIfcFederationWorkspace(path, proposed);
        session.active.workspace = std::move(proposed);
        session.active.path = std::move(path);
        ++session.generation;
        session.diagnostic = "Saved IFC workspace.";
        break;
      }
      case Command::SaveSiteCheck: {
        if (!request->siteCheck || !session.active.workspace.site)
          throw std::runtime_error("Enter a design point and a registered layer observation for the control check.");
        auto proposed = session.active.workspace;
        auto check = *request->siteCheck;
        const auto layerIndex = SiteLayerPosition(*proposed.site, check.layerKey);
        if (!session.active.siteLayerDiagnostics[layerIndex].empty())
          throw std::runtime_error("The registered site layer's original file is unavailable.");
        check.layerFingerprint = proposed.site->layers[layerIndex].fingerprint;
        check.ifcSourceKey.clear();
        check.ifcFingerprint.reset();
        check.ifcProjectFromSourceMetres.reset();
        if (request->useSitePick) {
          const auto picked = pickedSource();
          if (!picked) throw std::runtime_error("Pick an IFC point in the viewport first.");
          const auto& source = proposed.sources[*picked];
          check.ifcSourceKey = source.key;
          check.ifcFingerprint = source.fingerprint;
          check.ifcProjectFromSourceMetres = source.projectFromSourceMeters;
          check.projectMetres = SitePointFrom(glm::dvec3(selectionNavigationAnchor_.point));
        }
        proposed.site->checks.push_back(std::move(check));
        util::ValidateIfcFederationWorkspace(proposed);
        session.active.workspace = std::move(proposed);
        ++session.generation;
        session.diagnostic = "Saved site control check.";
        break;
      }
      case Command::RemoveSiteCheck: {
        if (!session.active.workspace.site || request->siteCheckIndex >= session.active.workspace.site->checks.size())
          throw std::runtime_error("The site control check is no longer available.");
        auto& checks = session.active.workspace.site->checks;
        checks.erase(checks.begin() + request->siteCheckIndex);
        ++session.generation;
        session.diagnostic = "Removed site control check.";
        break;
      }
      case Command::SetSiteSection: {
        auto proposed = session.active.workspace;
        if (!proposed.site) throw std::runtime_error("Set the site frame first.");
        if (proposed.site->section != request->siteSection) {
          proposed.site->section = request->siteSection;
          util::ValidateIfcFederationWorkspace(proposed);
          session.active.workspace = std::move(proposed);
          ++session.generation;
        }
        session.diagnostic = request->siteSection ? "Updated site section." : "Cleared site section.";
        break;
      }
      case Command::LocateSiteSection:
        if (!request->siteSectionLocate) throw std::runtime_error("Select a location in the site section.");
        locateSection(*request->siteSectionLocate);
        break;
      default: {
        session.stop = std::stop_source{};
        session.preparing = request->command;
        session.affectedSource = request->sourceKey;
        session.pending = std::async(std::launch::async,
            [document = session.active, input = *request,
             lods = svc_.config.geometryLodErrorPixels > 0.0f, stop = session.stop.get_token()]() mutable {
              return PrepareFederation(std::move(document), input, lods, stop);
            });
        break;
      }
      }
    }
  } catch (const std::exception& error) {
    session.error = true;
    session.diagnostic = error.what();
    gui.setStatusMessage("IFC Sources: " + session.diagnostic);
  }

  ui::IfcSourcesUiState state{.documentGeneration = session.generation,
      .workspacePath = util::pathToUtf8(session.active.path), .busy = session.pending.valid(),
      .diagnostic = session.diagnostic, .diagnosticIsError = session.error};
  state.site = session.active.workspace.site;
  state.siteLayerDiagnostics = session.active.siteLayerDiagnostics;
  refreshSection();
  state.siteSectionProfile = session.sectionProfile.display;
  state.siteSectionProbe = session.sectionProbe;
  if (state.site) {
    if (pickedSource()) state.pickedProjectMetres = SitePointFrom(glm::dvec3(selectionNavigationAnchor_.point));
    if (session.siteResidualGeneration != session.generation) {
      session.siteResiduals.clear();
      for (const auto& check : state.site->checks)
        session.siteResiduals.push_back(SiteCheckResidual(session.active, check));
      session.siteResidualGeneration = session.generation;
    }
    state.siteCheckResiduals = session.siteResiduals;
    const auto* manager = subs_.bimManager.get();
    for (size_t index = 0; index < state.site->layers.size(); ++index) {
      const auto& layer = state.site->layers[index];
      if (layer.kind != util::SiteLayerKind::Terrain) continue;
      const auto& raster = session.active.terrainRasters[index];
      ui::IfcTerrainLayerUiState row{.key = layer.key,
          .status = !layer.terrain ? "Raster window not configured" : !raster ? "Unavailable" :
              !layer.terrain->visible ? "Hidden" : "Loaded",
          .diagnostic = session.active.siteLayerDiagnostics[index]};
      if (raster) {
        row.tilesRead = raster->samples.tilesRead;
        row.cacheHits = raster->samples.cacheHits;
        row.peakWorkingBytes = raster->samples.peakWorkingBytes;
        row.validSamples = raster->validSamples;
        row.totalSamples = raster->samples.elevation.size();
        const auto& affine = raster->cropAffine;
        row.columnResolutionMetres = layer.metresPerUnit * std::hypot(affine[1], affine[4]);
        row.rowResolutionMetres = layer.metresPerUnit * std::hypot(affine[2], affine[5]);
        if (manager) {
          const auto objects = manager->objectIndicesForSourceId(IfcTerrainSourceId(layer.key));
          if (!objects.empty()) {
            if (const auto draw = manager->geometryLodDrawInfo(objects.front())) row.displayDetail = draw->level;
          } else if (layer.terrain->visible && row.diagnostic.empty()) {
            row.diagnostic = "This crop has no complete valid surface cells.";
          }
        }
      }
      state.terrainLayers.push_back(std::move(row));
    }
    if (manager && session.terrainPick) {
      const auto selected = manager->metadataForObject(selectedBimObjectIndex_);
      if (selected && IfcTerrainLayerKey(selected->sourceId) == session.terrainPick->key)
        state.terrainPick = session.terrainPick;
    }
    state.siteSectionPickedProjectMetres = state.terrainPick ? std::optional{state.terrainPick->projectMetres}
                                                         : state.pickedProjectMetres;
  }
  for (size_t index = 0; index < session.active.workspace.sources.size(); ++index) {
    const auto& source = session.active.workspace.sources[index];
    const auto& imported = session.active.states[index];
    state.rows.push_back({.key = source.key, .name = source.name, .path = util::pathToUtf8(source.path),
        .visible = source.visible, .busy = state.busy && session.affectedSource == source.key,
        .placed = imported.placed,
        .status = !imported.retained ? "Unavailable" : !imported.placed ? "Placement required" :
            !source.visible ? "Hidden" : "Ready",
        .diagnostic = imported.diagnostic, .metresPerSourceUnit = source.metresPerSourceUnit,
        .unitManual = source.unitEvidence == Units::Manual,
        .coordinateEvidence = std::string(CoordinateLabel(source.coordinateEvidence)),
        .projectFromSourceMetres = ReadMatrix(source), .horizontalReference = source.horizontalReference,
        .verticalReference = source.verticalReference, .mapMetresPerUnit = source.mapMetresPerUnit});
  }
  gui.setIfcSourcesUiState(std::move(state));
}

} // namespace container::renderer
