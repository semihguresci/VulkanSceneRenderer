#include "Container/renderer/core/RendererFrontend.h"
#include "Container/renderer/core/IfcCameraCoverage.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcxLoader.h"
#include "Container/renderer/bim/BimGeoreferenceTransform.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/BimPointDisplay.h"
#include "Container/renderer/core/IfcTerrainLayer.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/SiteGaussianTileStream.h"
#include "Container/renderer/core/SiteMapDrape.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/effects/GaussianSplatPass.h"
#include "Container/renderer/effects/NeuralCaptureExclusion.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/effects/RadianceFieldPass.h"
#include "Container/renderer/effects/ScreenReflectionPass.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/picking/PickClip.h"
#include "Container/renderer/pipeline/RuntimeShaderCompiler.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/renderer/scene/SceneProviderSynchronizer.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/scene/RadianceFieldAsset.h"
#include "Container/scene/SpzGaussianSplat.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/FrameSyncManager.h"
#include "Container/utility/IfcFederationWorkspace.h"
#include "Container/utility/IfcSurveySurface.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/NeuralCaptureSiteLayer.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProjectRecovery.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SiteGeologyData.h"
#include "Container/utility/SiteMapData.h"
#include "Container/utility/SiteSectionGeology.h"
#include "Container/utility/SwapChainManager.h"
#include "Container/utility/SurveyDeviationReport.h"
#include "Container/utility/SurveyRegistration.h"
#include "Container/utility/SurveySection.h"
#include "Container/utility/SurveySectionExport.h"
#include "Container/utility/TerrainEarthworksReport.h"
#include "Container/utility/TextureImageData.h"
#include "Container/utility/DeviceHeapBudget.h"
#include "Container/utility/VulkanDevice.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <future>
#include <imgui_impl_vulkan.h>
#include <nlohmann/json.hpp>
#include <random>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <glm/gtc/type_ptr.hpp>

namespace container::renderer {
namespace {

namespace fs = std::filesystem;
namespace ifc = geometry::ifc;
using Command = ui::IfcSourcesCommand;
using DeviationDisplay = ui::SurveyDeviationDisplay;
using Coordinates = util::IfcFederationCoordinateEvidence;
using Units = util::IfcFederationUnitEvidence;
using CaptureExclusionMap = std::unordered_map<std::string, NeuralCaptureGpuExclusionRegions::Regions>;

NeuralCaptureGpuExclusionRegions::Regions CaptureExclusionsFor(const CaptureExclusionMap& exclusions,
    const std::string& key) {
  const auto found = exclusions.find(key);
  return found == exclusions.end() ? nullptr : found->second;
}

struct LoadedSiteMapLayer {
  std::shared_ptr<const util::SiteMapImage> image;
  std::shared_ptr<const util::SiteMapVector> vector;
};

struct LoadedNeuralCapture {
  std::shared_ptr<const scene::GaussianSplatAsset> splats;
  std::shared_ptr<const scene::RadianceFieldAsset> radianceField;
  std::shared_ptr<const util::GaussianTileManifest> gaussianTiles;
  std::shared_ptr<const util::NeuralCaptureFit> fit;
  glm::mat4 worldFromRebasedSource{1};
  glm::dmat4 registeredWorldFromTraining{1.0};
  glm::mat4 previewPose{1};
  std::optional<std::array<util::SitePoint, 2>> projectBounds;
};

struct SurveyDocument {
  std::shared_ptr<const util::SurveyCloud> cloud;
  util::SurveyRegistration registration;
  std::optional<util::SurveyFit> fit;
  std::string sourceKey;
  fs::path path;
  size_t displayedSamples{};
};

struct SurveyDeviationDocument {
  std::shared_ptr<const util::SurveyDeviationResult> result;
  DeviationDisplay display{DeviationDisplay::Original};
  std::string occurrence;
  size_t displayedPoints{};
};

struct EarthworksComparison {
  util::SiteFrame frame;
  util::EarthworksSource existing, proposed;
  geometry::TerrainEarthworksResult result;
};

class SurveyHistory {
 public:
  [[nodiscard]] bool empty() const noexcept { return used_ == 0; }
  [[nodiscard]] const std::optional<SurveyDocument>& top() const { return states_[used_ - 1]; }
  void push(std::optional<SurveyDocument> survey) noexcept {
    if (used_ == states_.size()) {
      std::move(states_.begin() + 1, states_.end(), states_.begin());
      --used_;
    }
    states_[used_++] = std::move(survey);
  }
  void pop() noexcept { states_[--used_].reset(); }
  void clear() noexcept {
    while (!empty()) pop();
  }
 private:
  // History shares the immutable original cloud. Importing a different cloud
  // starts a new history so earlier raw datasets can be released.
  std::array<std::optional<SurveyDocument>, 16> states_;
  size_t used_{};
};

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
  std::vector<LoadedSiteMapLayer> mapLayers;
  std::unordered_map<std::string, std::shared_ptr<const util::SiteGeologyData>> geologyLayers;
  std::unordered_map<std::string, LoadedNeuralCapture> neuralCaptures;
  std::shared_ptr<const SiteMapAtlas> mapAtlas;
  std::shared_ptr<const SiteMapAtlas> terrainDrapeAtlas;
  std::string mapDiagnostic;
  bool regionalPreviewSuppressed{};
  std::optional<SurveyDocument> survey;
  SurveyDeviationDocument deviation;
  std::shared_ptr<const EarthworksComparison> earthworks;
};

struct PreparedFederation {
  FederationDocument document;
  std::optional<BimManager::PreparedScene> scene;
  std::array<std::vector<std::byte>, 2> drapePixels;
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

void ClearMissingMapPickLayers(util::SiteWorkspace& site) {
  if (!site.mapSelection) return;
  const auto missing = [&](const std::string& key) {
    return !key.empty() && std::ranges::find(site.layers, key, &util::SiteLayer::key) == site.layers.end();
  };
  auto& pick = *site.mapSelection;
  if (missing(pick.layerKey)) {
    pick.layerKey.clear();
    pick.featureKey.clear();
  }
  if (missing(pick.terrainLayerKey)) pick.terrainLayerKey.clear();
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

LoadedSiteMapLayer ReadMapLayer(const FederationDocument& document, util::SiteLayer& layer,
                                bool verify, std::stop_token stop) {
  LoadedSiteMapLayer loaded;
  util::ContentFingerprint fingerprint;
  if (layer.kind == util::SiteLayerKind::Imagery) {
    auto image = util::ReadSiteMapImage(layer.path, stop);
    size_t pixels = size_t(image.width) * image.height;
    for (const auto& active : document.mapLayers) {
      if (active.image) pixels += size_t(active.image->width) * active.image->height;
    }
    if (pixels > util::kMaxSiteMapImagePixels)
      throw std::runtime_error("The workspace exceeds its decoded orthophoto pixel budget.");
    fingerprint = image.fingerprint;
    loaded.image = std::make_shared<util::SiteMapImage>(std::move(image));
  } else if (layer.kind == util::SiteLayerKind::Vector) {
    auto vector = util::ReadSiteMapVector(layer.path, layer.horizontalReference, stop);
    const auto countCoordinates = [](const util::SiteMapVector& map) {
      size_t count = 0;
      for (const auto& feature : map.features)
        for (const auto& part : feature.parts)
          for (const auto& path : part.paths) count += path.size();
      return count;
    };
    size_t coordinates = countCoordinates(vector);
    size_t features = vector.features.size();
    for (const auto& active : document.mapLayers) {
      if (active.vector) {
        coordinates += countCoordinates(*active.vector);
        features += active.vector->features.size();
      }
    }
    if (coordinates > util::kMaxSiteMapCoordinateCount || features > util::kMaxSiteMapFeatureCount)
      throw std::runtime_error("The workspace exceeds its vector feature budget.");
    fingerprint = vector.fingerprint;
    loaded.vector = std::make_shared<util::SiteMapVector>(std::move(vector));
  } else {
    throw std::runtime_error("Choose an orthophoto or projected GeoJSON layer.");
  }
  if (verify && fingerprint != layer.fingerprint)
    throw std::runtime_error("The map layer differs from the registered revision.");
  layer.fingerprint = std::move(fingerprint);
  return loaded;
}

std::array<util::SiteMapPoint, 4> TerrainOutline(const util::SiteLayer& layer, const IfcTerrainRaster& raster) {
  const auto grid = raster.grid();
  const auto& affine = grid.pixelCenterTransform;
  const auto at = [&](double column, double row) {
    return util::SiteMapPoint{
        layer.metresPerUnit * (affine[0] + affine[1] * column + affine[2] * row),
        layer.metresPerUnit * (affine[3] + affine[4] * column + affine[5] * row)};
  };
  const double right = grid.width - 1.0, bottom = grid.height - 1.0;
  return {at(0, 0), at(right, 0), at(right, bottom), at(0, bottom)};
}

void GrowMapBounds(std::optional<std::array<double, 4>>& bounds, const util::SiteMapPoint& point) {
  if (!bounds) bounds = std::array{point[0], point[1], point[0], point[1]};
  auto& b = *bounds;
  b = {std::min(b[0], point[0]), std::min(b[1], point[1]),
       std::max(b[2], point[0]), std::max(b[3], point[1])};
}

bool EarthworksOperation(Command command) {
  return command == Command::AnalyzeEarthworks || command == Command::ExportEarthworks ||
      command == Command::CancelEarthworks;
}

bool EarthworksRasterAvailable(const FederationDocument& document, size_t index) {
  const auto& site = *document.workspace.site;
  const auto& layer = site.layers[index];
  const auto& raster = document.terrainRasters[index];
  return raster && raster->samples.bounds.width >= 2 && raster->samples.bounds.height >= 2 &&
      layer.terrain && layer.terrain->role == util::SiteTerrainRole::Ground &&
      layer.terrain->metresPerElevationUnit && document.siteLayerDiagnostics[index].empty() &&
      layer.axisOrder == util::SiteAxisOrder::EastingNorthingHeight &&
      util::NormalizeSiteReference(layer.horizontalReference) ==
          util::NormalizeSiteReference(site.frame.horizontalReference) &&
      HasQualifiedTerrainHeight(site.frame, layer);
}

util::EarthworksSource ReadEarthworksSource(const FederationDocument& document, size_t index) {
  const auto& layer = document.workspace.site->layers[index];
  auto affine = document.terrainRasters[index]->cropAffine;
  for (auto& coordinate : affine) coordinate *= layer.metresPerUnit;
  return {.layer = layer, .cropPixelCenterTransformMetres = affine};
}

bool HasCurrentEarthworksInputs(const FederationDocument& document) {
  const auto& comparison = *document.earthworks;
  if (!document.workspace.site || comparison.frame != document.workspace.site->frame) return false;
  const auto& layers = document.workspace.site->layers;
  const auto matches = [&](const util::EarthworksSource& source) {
    const auto found = std::ranges::find(layers, source.layer.key, &util::SiteLayer::key);
    if (found == layers.end()) return false;
    const auto index = static_cast<size_t>(found - layers.begin());
    if (!EarthworksRasterAvailable(document, index)) return false;
    auto current = ReadEarthworksSource(document, index);
    // Layer labels and display visibility never affect the measured quantities.
    current.layer.name = source.layer.name;
    current.layer.terrain->visible = source.layer.terrain->visible;
    return current.layer == source.layer &&
        current.cropPixelCenterTransformMetres == source.cropPixelCenterTransformMetres;
  };
  return matches(comparison.existing) && matches(comparison.proposed);
}

void AnalyzeEarthworks(FederationDocument& document, const ui::IfcEarthworksRequest& request, std::stop_token stop) {
  if (!document.workspace.site || request.existingLayerKey.empty() || request.proposedLayerKey.empty() ||
      request.existingLayerKey == request.proposedLayerKey)
    throw std::runtime_error("Choose two distinct ground rasters as existing and proposed.");
  const auto& site = *document.workspace.site;
  const auto existing = SiteLayerPosition(site, request.existingLayerKey);
  const auto proposed = SiteLayerPosition(site, request.proposedLayerKey);
  if (!EarthworksRasterAvailable(document, existing) || !EarthworksRasterAvailable(document, proposed))
    throw std::runtime_error("Both crops need loaded ground rasters in the site's horizontal and height references.");
  if (site.layers[existing].metresPerUnit != site.layers[proposed].metresPerUnit)
    throw std::runtime_error("The ground rasters use different horizontal units for the same CRS. Check their registrations.");
  EarthworksComparison comparison{.frame = site.frame, .existing = ReadEarthworksSource(document, existing),
      .proposed = ReadEarthworksSource(document, proposed)};
  const auto surface = [&](size_t index, const util::EarthworksSource& source) {
    auto grid = document.terrainRasters[index]->grid();
    grid.pixelCenterTransform = source.cropPixelCenterTransformMetres;
    const auto& layer = source.layer;
    return geometry::TerrainEarthworksSurface{grid, *layer.terrain->metresPerElevationUnit,
        layer.heightConversion ? layer.heightConversion->offsetMetres : 0.0};
  };
  std::string error;
  const bool completed = geometry::AnalyzeTerrainEarthworks(surface(existing, comparison.existing),
      surface(proposed, comparison.proposed), request.settings, comparison.result, error, stop);
  util::checkModelImportCancellation(stop);
  if (!completed) throw std::runtime_error(error);
  document.earthworks = std::make_shared<const EarthworksComparison>(std::move(comparison));
}

void PrepareMapAtlas(FederationDocument& document, std::stop_token stop) {
  document.mapAtlas.reset();
  document.terrainDrapeAtlas.reset();
  document.mapDiagnostic.clear();
  document.regionalPreviewSuppressed = false;
  if (!document.workspace.site) return;
  std::vector<SiteMapDrapeInput> inputs;
  std::vector<SiteMapDrapeInput> drapeInputs;
  std::optional<std::array<double, 4>> terrainBounds;
  const auto& layers = document.workspace.site->layers;
  for (size_t index = 0; index < layers.size(); ++index) {
    const auto& layer = layers[index];
    const auto& map = document.mapLayers[index];
    if (layer.map && layer.map->visible && layer.map->opacity > 0.0 && (map.image || map.vector)) {
      inputs.push_back({*layer.map, map.image.get(), map.vector.get()});
      if (!layer.map->regionalGeology) drapeInputs.push_back(inputs.back());
    }
    const auto& loaded = document.terrainRasters[index];
    if (!layer.terrain || !layer.terrain->visible || !loaded) continue;
    for (const auto& point : TerrainOutline(layer, *loaded)) GrowMapBounds(terrainBounds, point);
  }
  if (inputs.empty()) return;
  const auto makeAtlas = [&](std::span<const SiteMapDrapeInput> stack) -> std::shared_ptr<const SiteMapAtlas> {
    auto atlas = ComposeSiteMapAtlas(stack, terrainBounds, stop);
    if (atlas.rgba.empty()) return {};
    return std::make_shared<SiteMapAtlas>(std::move(atlas));
  };
  try {
    document.mapAtlas = makeAtlas(inputs);
  } catch (const SiteMapRasterBudgetExceeded&) {
    util::checkModelImportCancellation(stop);
    if (drapeInputs.empty() || drapeInputs.size() == inputs.size()) throw;
    // A map-only layer must not prevent the independently renderable terrain atlas.
    document.terrainDrapeAtlas = makeAtlas(drapeInputs);
    if (!document.terrainDrapeAtlas) throw;
    document.mapAtlas = document.terrainDrapeAtlas;
    document.regionalPreviewSuppressed = true;
    return;
  }
  if (drapeInputs.size() == inputs.size()) {
    document.terrainDrapeAtlas = document.mapAtlas;
  } else if (!drapeInputs.empty()) {
    document.terrainDrapeAtlas = makeAtlas(drapeInputs);
  }
}

void LoadGeologyLayer(FederationDocument& document, util::SiteLayer& layer, const util::SiteFrame& frame,
                      bool verify, std::stop_token stop) {
  constexpr uintmax_t workspaceByteLimit = 32 * 1024 * 1024;
  uintmax_t retainedBytes = 0;
  for (const auto& [key, data] : document.geologyLayers) {
    if (key != layer.key) retainedBytes += data->fingerprint.byteSize;
  }
  const auto available = workspaceByteLimit - retainedBytes;
  if (fs::file_size(layer.path) > available)
    throw std::runtime_error("The registered geology files would exceed the workspace's 32 MiB input budget.");
  auto data = util::LoadSiteGeologyData(layer.path, stop);
  if (data.fingerprint.byteSize > available)
    throw std::runtime_error("The registered geology files would exceed the workspace's 32 MiB input budget.");
  if (data.horizontalReference != util::NormalizeSiteReference(frame.horizontalReference))
    throw std::runtime_error("Reproject the geology file into the site's horizontal CRS before registration.");
  if (verify && (data.fingerprint != layer.fingerprint || data.horizontalReference != layer.horizontalReference ||
                 data.verticalReference != layer.verticalReference))
    throw std::runtime_error("The geology file differs from the registered revision.");
  // Geology imports normalize each horizontal, elevation and depth unit before projection.
  layer.horizontalReference = data.horizontalReference;
  layer.verticalReference = data.verticalReference;
  layer.axisOrder = util::SiteAxisOrder::EastingNorthingHeight;
  layer.metresPerUnit = 1.0;
  layer.projectFromSource = util::BuildSiteLayerTransform(frame, layer);
  layer.fingerprint = data.fingerprint;
  document.geologyLayers.insert_or_assign(layer.key, std::make_shared<const util::SiteGeologyData>(std::move(data)));
}

glm::dmat4 CanonicalFromNeuralSource(util::NeuralCaptureSourceAxes axes) {
  glm::dmat4 basis(1.0);
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    util::SitePoint direction{};
    direction[axis] = 1.0;
    basis[axis] = glm::dvec4(SitePointTo(util::CanonicalNeuralCapturePoint(axes, direction)), 0.0);
  }
  return basis;
}

glm::dmat4 ApplyRadiancePreviewPose(const util::SiteLayer& layer, const glm::mat4& pose) {
  const auto pivot = glm::dvec3(glm::make_mat4(layer.projectFromSource.data())[3]);
  return glm::translate(glm::dmat4(1), pivot) * glm::dmat4(pose) * glm::translate(glm::dmat4(1), -pivot);
}

glm::dmat4 ProjectFromNeuralLocal(const util::SiteLayer& layer, glm::dmat4 canonicalFromLocal) {
  // Cancel large source coordinates before applying survey scale and rotation.
  canonicalFromLocal[3] -= glm::dvec4(SitePointTo(layer.neuralCapture->sourceOrigin), 0);
  return glm::make_mat4(layer.projectFromSource.data()) * canonicalFromLocal;
}

void PlaceNeuralCapture(LoadedNeuralCapture& loaded, const util::SiteFrame& frame,
                        const util::SiteLayer& layer) {
  loaded.fit = std::make_shared<const util::NeuralCaptureFit>(util::EvaluateSiteNeuralCapture(frame, layer));
  loaded.projectBounds.reset();
  if (!loaded.splats && !loaded.radianceField && !loaded.gaussianTiles) return;
  const auto sourceBasis = CanonicalFromNeuralSource(layer.neuralCapture->sourceAxes);
  constexpr double limit = std::numeric_limits<float>::max() / 8.0;
  const auto fitsFloat = [=](double value) { return std::isfinite(value) && std::abs(value) <= limit; };
  glm::dvec3 low(std::numeric_limits<double>::infinity());
  glm::dvec3 high(-std::numeric_limits<double>::infinity());
  const auto includeBounds = [&](glm::dvec3 minimum, glm::dvec3 maximum, const glm::dmat4& transform) {
    if (!std::all_of(glm::value_ptr(transform), glm::value_ptr(transform) + 16, fitsFloat))
      throw std::runtime_error("Neural capture placement exceeds the viewport coordinate range.");
    for (unsigned corner = 0; corner < 8; ++corner) {
      const auto p = transform * glm::dvec4(
          corner & 1 ? maximum.x : minimum.x,
          corner & 2 ? maximum.y : minimum.y,
          corner & 4 ? maximum.z : minimum.z, 1.0);
      if (!fitsFloat(p.x) || !fitsFloat(p.y) || !fitsFloat(p.z))
        throw std::runtime_error("Neural capture bounds exceed the viewport coordinate range.");
      low = glm::min(low, glm::dvec3(p));
      high = glm::max(high, glm::dvec3(p));
    }
  };
  if (loaded.splats) {
    // The splat decoder already subtracted the raw capture origin.
    const auto world = glm::make_mat4(layer.projectFromSource.data()) * sourceBasis;
    for (const auto& field : loaded.splats->fields) {
      if (field.bounds.valid)
        includeBounds(glm::dvec3(field.bounds.min), glm::dvec3(field.bounds.max), world);
    }
    loaded.worldFromRebasedSource = glm::mat4(world);
  } else if (loaded.gaussianTiles) {
    const auto& root = loaded.gaussianTiles->tiles[loaded.gaussianTiles->root];
    const auto transform = glm::translate(glm::dmat4(1), SitePointTo(root.origin));
    includeBounds(SitePointTo(root.boundsMin), SitePointTo(root.boundsMax), ProjectFromNeuralLocal(layer, transform));
  } else {
    const auto& file = *loaded.radianceField;
    const auto& placement = layer.neuralCapture->placement;
    loaded.registeredWorldFromTraining = ProjectFromNeuralLocal(layer,
        sourceBasis * glm::make_mat4(file.sourceFromTraining.data()));
    const auto localPose = util::MakeSurveyPose(placement.translationMetres, placement.rotationDegrees);
    const auto preview = glm::scale(glm::make_mat4(localPose.data()), glm::dvec3(placement.scale));
    if (!std::all_of(glm::value_ptr(preview), glm::value_ptr(preview) + 16, fitsFloat) ||
        static_cast<float>(placement.scale) < std::numeric_limits<float>::min())
      throw std::runtime_error("Radiance field preview placement exceeds the viewport coordinate range.");
    loaded.previewPose = glm::mat4(preview);
    const auto world = ApplyRadiancePreviewPose(layer, loaded.previewPose) * loaded.registeredWorldFromTraining;
    includeBounds(SitePointTo(file.trainingBoundsMin), SitePointTo(file.trainingBoundsMax), world);
    if (glm::any(glm::lessThanEqual(glm::vec3(high), glm::vec3(low))))
      throw std::runtime_error("Radiance field bounds are smaller than viewport precision at this location.");
  }
  if (low.x <= high.x)
    loaded.projectBounds = std::array{SitePointFrom(low), SitePointFrom(high)};
}

LoadedNeuralCapture LoadNeuralCapture(const FederationDocument& document, const util::SiteFrame& frame,
                                     const util::SiteLayer& layer, bool verify, std::stop_token stop) {
  LoadedNeuralCapture loaded;
  if (verify) util::InspectSiteNeuralCaptureAssets(layer, stop);
  const auto& capture = *layer.neuralCapture;
  auto extension = util::pathToUtf8(layer.path.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char ch) { return std::tolower(ch); });
  if (capture.representation == util::NeuralCaptureRepresentation::GaussianSplats) {
    const auto rawOrigin = glm::transpose(CanonicalFromNeuralSource(capture.sourceAxes)) *
        glm::dvec4(SitePointTo(capture.sourceOrigin), 1.0);
    if (extension != ".ply" && extension != ".spz")
      throw std::runtime_error("Choose a Graphdeco PLY or SPZ asset for a Gaussian site capture.");
    // Each registered capture owns separate GPU buffers. Check the exact
    // registered file size here and the device limits when preparing each upload.
    const auto inputBytes = layer.fingerprint.byteSize;
    constexpr auto hostLimit = std::numeric_limits<size_t>::max();
    auto splats = extension == ".ply"
        ? scene::loadGaussianSplatPly(layer.path, inputBytes, stop, glm::dvec3(rawOrigin), hostLimit, hostLimit)
        : scene::loadGaussianSplatSpz(layer.path, inputBytes, stop, glm::dvec3(rawOrigin), hostLimit, hostLimit);
    // Detect replacement while the asset was being decoded.
    util::InspectSiteNeuralCaptureAssets(layer, stop);
    loaded.splats = std::make_shared<const scene::GaussianSplatAsset>(std::move(splats));
  } else if (capture.representation == util::NeuralCaptureRepresentation::GaussianTiles) {
    auto manifest = util::LoadGaussianTileManifest(layer.path, stop);
    if (manifest.sourceFingerprint != layer.fingerprint)
      throw std::runtime_error("The Gaussian tile manifest differs from the registered asset revision.");
    loaded.gaussianTiles = std::make_shared<const util::GaussianTileManifest>(std::move(manifest));
  } else if (extension == ".vsrnerf") {
    auto model = scene::loadRadianceFieldAsset(layer.path, stop);
    if (model.sourceFingerprint != layer.fingerprint)
      throw std::runtime_error("The radiance field package differs from the registered asset revision.");
    size_t combinedBytes = model.samples.size() * sizeof(float);
    for (const auto& [key, capture] : document.neuralCaptures)
      if (capture.radianceField) combinedBytes += capture.radianceField->samples.size() * sizeof(float);
    if (combinedBytes > 256ull * 1024 * 1024)
      throw std::runtime_error("Radiance fields exceed the 256 MiB workspace GPU limit.");
    loaded.radianceField = std::make_shared<const scene::RadianceFieldAsset>(std::move(model));
  }
  PlaceNeuralCapture(loaded, frame, layer);
  return loaded;
}

void InspectSiteLayers(FederationDocument& document, std::stop_token stop) {
  document.siteLayerDiagnostics.clear();
  document.terrainRasters.clear();
  document.mapLayers.clear();
  document.geologyLayers.clear();
  document.neuralCaptures.clear();
  document.mapAtlas.reset();
  document.terrainDrapeAtlas.reset();
  document.mapDiagnostic.clear();
  document.regionalPreviewSuppressed = false;
  if (!document.workspace.site) return;
  auto& site = *document.workspace.site;
  document.terrainRasters.resize(site.layers.size());
  document.mapLayers.resize(site.layers.size());
  for (size_t index = 0; index < site.layers.size(); ++index) {
    auto& layer = site.layers[index];
    auto& diagnostic = document.siteLayerDiagnostics.emplace_back();
    try {
      if (layer.terrain) {
        auto proposed = layer;
        document.terrainRasters[index] = LoadIfcTerrainRaster(proposed, site.frame,
            AvailableTerrainSamples(site, index), true, stop);
        layer = std::move(proposed);
      } else if (layer.map) {
        document.mapLayers[index] = ReadMapLayer(document, layer, true, stop);
      } else if (layer.kind == util::SiteLayerKind::Geology) {
        LoadGeologyLayer(document, layer, site.frame, true, stop);
      } else if (layer.neuralCapture) {
        document.neuralCaptures.emplace(layer.key, LoadNeuralCapture(document, site.frame, layer, true, stop));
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

std::optional<util::SurveyTarget> SurveyTargetAt(const FederationDocument& document, size_t index) {
  const auto& source = document.workspace.sources[index];
  if (!document.states[index].placed || !source.projectFromSourceMeters || !source.metresPerSourceUnit)
    return std::nullopt;
  return util::SurveyTarget{source.path, source.fingerprint, *source.projectFromSourceMeters,
                            *source.metresPerSourceUnit};
}

bool SameSurveyTarget(const util::SurveyTarget& expected, const util::SurveyTarget& active) {
  return expected.fingerprint == active.fingerprint &&
      expected.projectFromIfcMetres == active.projectFromIfcMetres &&
      expected.metresPerIfcUnit == active.metresPerIfcUnit;
}

bool SurveyBindingValid(const FederationDocument& document, const SurveyDocument& survey) {
  const auto& sources = document.workspace.sources;
  const auto found = std::ranges::find(sources, survey.sourceKey, &util::IfcFederationSource::key);
  if (found == sources.end()) return false;
  const auto active = SurveyTargetAt(document, static_cast<size_t>(found - sources.begin()));
  return active && SameSurveyTarget(survey.registration.target, *active);
}

bool SurveyVisible(const FederationDocument& document) {
  const auto& survey = document.survey;
  return survey && survey->registration.method != util::SurveyRegistrationMethod::Unregistered &&
         survey->registration.visible && SurveyBindingValid(document, *survey);
}

const SurveyDocument& RequireRegisteredSurvey(const FederationDocument& document) {
  if (!document.survey || document.survey->registration.method == util::SurveyRegistrationMethod::Unregistered ||
      !SurveyBindingValid(document, *document.survey))
    throw std::runtime_error("Register the survey against the active IFC source before comparing surfaces.");
  return *document.survey;
}

std::optional<uint32_t> DeviationOccurrenceIndex(const util::SurveyDeviationResult& result, std::string_view id) {
  if (id.empty()) return std::nullopt;
  const auto found = std::ranges::find(result.elements, id, [](const auto& element) -> std::string_view {
    return element.occurrence.id;
  });
  if (found == result.elements.end()) throw std::runtime_error("The survey occurrence is no longer available.");
  return static_cast<uint32_t>(found - result.elements.begin());
}

size_t ResolveSurveyTarget(const FederationDocument& document, const util::SurveyTarget& saved,
                           std::string_view preferredKey) {
  std::optional<size_t> result;
  const auto& sources = document.workspace.sources;
  for (size_t i = 0; i < sources.size(); ++i) {
    if (!preferredKey.empty() && sources[i].key != preferredKey) continue;
    const auto active = SurveyTargetAt(document, i);
    if (!active || !SameSurveyTarget(saved, *active)) continue;
    if (result) throw std::runtime_error("Choose which matching IFC source to use for this registration.");
    result = i;
  }
  if (!result) throw std::runtime_error("Open the recorded IFC revision with its saved placement and units.");
  return *result;
}

void CheckSurveyCoordinateRange(const SurveyDocument& survey, std::stop_token stop) {
  // Keep the preview within the range where the BIM float bounds can safely
  // be formed. The retained source positions and registration are doubles.
  constexpr double limit = 1e12;
  const auto& registration = survey.registration;
  const auto world = util::SurveyProjectPoint(registration, registration.origin);
  const auto fits = [=](const util::SitePoint& point) {
    return std::ranges::all_of(point, [=](double channel) { return std::abs(channel) <= limit; });
  };
  if (!fits(world)) throw std::runtime_error("The survey origin is outside the BIM preview coordinate range.");
  for (size_t i = 0; i < survey.cloud->samples.size(); ++i) {
    if ((i & 4095u) == 0) util::checkModelImportCancellation(stop);
    if (!fits(util::RebasedSurveyMetres(registration.profile, registration.origin, survey.cloud->samples[i].xyz)))
      throw std::runtime_error("The rebased sample extent is outside the BIM preview coordinate range.");
  }
}

void PrepareSurveyChange(FederationDocument& document, const ui::IfcSourcesRequest& request,
                         std::optional<SurveyDocument> history, std::stop_token stop) {
  switch (request.command) {
  case Command::ImportSurvey: {
    const auto targetIndex = SourcePosition(document, request.sourceKey);
    const auto target = SurveyTargetAt(document, targetIndex);
    if (!target) throw std::runtime_error("Choose a placed IFC source with established units.");
    util::ValidateSurveyProfile(request.surveyProfile);
    auto cloud = std::make_shared<util::SurveyCloud>(util::ReadSurveyXyz(util::pathFromUtf8(request.path), stop));
    util::SurveyRegistration registration{.surveyPath = cloud->path, .surveyFingerprint = cloud->fingerprint,
        .target = *target, .profile = request.surveyProfile, .origin = cloud->samples.front().xyz,
        .projectFromRebasedMetres = util::MakeSurveyPose({}, {})};
    document.survey = SurveyDocument{.cloud = std::move(cloud), .registration = std::move(registration),
        .sourceKey = document.workspace.sources[targetIndex].key};
    return;
  }
  case Command::OpenSurvey: {
    const auto path = fs::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    auto registration = util::LoadSurveyRegistration(path);
    const auto index = ResolveSurveyTarget(document, registration.target, request.sourceKey);
    auto cloud = std::make_shared<util::SurveyCloud>(util::ReadSurveyXyz(registration.surveyPath, stop));
    if (cloud->fingerprint != registration.surveyFingerprint ||
        cloud->samples.front().xyz != registration.origin)
      throw std::runtime_error("The XYZ file differs from the survey revision recorded in this sidecar.");
    registration.target.ifcPath = document.workspace.sources[index].path;
    auto fit = util::EvaluateSurveyLandmarks(*cloud, registration);
    if (registration.method == util::SurveyRegistrationMethod::LandmarkFit) {
      const auto solved = util::FitSurveyLandmarks(*cloud, registration);
      for (size_t i = 0; i < registration.projectFromRebasedMetres.size(); ++i) {
        const double stored = registration.projectFromRebasedMetres[i];
        const double tolerance = (i >= 12 && i < 15) ? 1e-6 + 5e-13 * std::abs(stored) : 1e-8;
        if (std::abs(stored - solved.projectFromRebasedMetres[i]) > tolerance)
          throw std::runtime_error("The saved survey pose does not match its fitted landmarks.");
      }
    }
    SurveyDocument survey{.cloud = std::move(cloud), .registration = std::move(registration),
        .fit = std::move(fit), .sourceKey = document.workspace.sources[index].key, .path = path};
    CheckSurveyCoordinateRange(survey, stop);
    document.survey = std::move(survey);
    return;
  }
  case Command::UndoSurvey:
  case Command::RedoSurvey:
    document.survey = std::move(history);
    return;
  case Command::RemoveSurvey:
    document.survey.reset();
    return;
  default:
    break;
  }

  if (!document.survey) throw std::runtime_error("Import a measured XYZ file first.");
  auto& survey = *document.survey;
  if (!SurveyBindingValid(document, survey))
    throw std::runtime_error("The IFC source changed. Import the XYZ against the current design before registering.");
  if (request.command == Command::SetSurveyVisibility) {
    survey.registration.visible = request.visible;
    return;
  }
  if (!request.sourceKey.empty() && request.sourceKey != survey.sourceKey)
    throw std::runtime_error("This survey is bound to a different IFC source. Load the XYZ against the intended source.");
  auto& registration = survey.registration;
  registration.landmarks = request.surveyLandmarks;
  if (request.command == Command::FitSurvey) {
    registration.method = util::SurveyRegistrationMethod::LandmarkFit;
    survey.fit = util::FitSurveyLandmarks(*survey.cloud, registration);
    registration.projectFromRebasedMetres = survey.fit->projectFromRebasedMetres;
  } else if (request.command == Command::SetSurveyPose && request.surveyTransform) {
    registration.method = util::SurveyRegistrationMethod::Manual;
    registration.projectFromRebasedMetres = *request.surveyTransform;
    survey.fit = util::EvaluateSurveyLandmarks(*survey.cloud, registration);
  } else {
    throw std::runtime_error("Enter a rigid survey pose or fit measured landmarks.");
  }
  util::ValidateSurveyRegistration(registration);
  CheckSurveyCoordinateRange(survey, stop);
}

bool AppendSurveyPointLayer(geometry::dotbim::Model& model, glm::dvec3 pivot,
                            std::span<const glm::vec3> positions, std::span<const glm::vec3> colors,
                            geometry::dotbim::Element element, std::stop_token stop) {
  if (positions.empty()) return false;
  uint32_t meshId = 0;
  for (const auto& drawable : model.elements) meshId = std::max(meshId, drawable.meshId);
  for (const auto& range : model.meshRanges) meshId = std::max(meshId, range.meshId);
  for (const auto& range : model.nativePointRanges) meshId = std::max(meshId, range.meshId);
  for (const auto& range : model.nativeCurveRanges) meshId = std::max(meshId, range.meshId);
  if (meshId == UINT32_MAX) throw std::runtime_error("No BIM mesh identifier remains for the survey preview.");
  if (!geometry::ifcx::AppendReviewPointCloud(model, positions, colors, ++meshId, stop)) return false;
  glm::dmat4 placed{1.0};
  placed[3] = glm::dvec4(pivot, 1.0);
  element.meshId = meshId;
  element.geometryKind = geometry::dotbim::GeometryKind::Points;
  element.transform = glm::mat4(placed);
  element.color = glm::vec4(1.0f);
  element.isRepresentationOnly = true;
  element.authoredPlacement = geometry::dotbim::AuthoredDrawablePlacement{.rendererWorldFromLocal = placed};
  model.elements.push_back(std::move(element));
  return true;
}

void AppendSurveyPreview(geometry::dotbim::Model& model, SurveyDocument& survey, std::stop_token stop) {
  const auto& registration = survey.registration;
  const auto points = util::SurveyDisplayIndices(survey.cloud->samples.size());
  const auto pivot = SitePointTo(util::SurveyProjectPoint(registration, registration.origin));
  const glm::dmat3 rotate(glm::make_mat4(registration.projectFromRebasedMetres.data()));
  std::vector<glm::vec3> positions, colors;
  positions.reserve(points.size());
  colors.reserve(points.size());
  for (const auto index : points) {
    if ((positions.size() & 1023u) == 0) util::checkModelImportCancellation(stop);
    const auto& sample = survey.cloud->samples[index];
    const auto rebased = SitePointTo(util::RebasedSurveyMetres(registration.profile, registration.origin, sample.xyz));
    positions.emplace_back(rotate * rebased);
    if (sample.rgb) {
      const auto& rgb = *sample.rgb;
      colors.emplace_back(glm::vec3(rgb[0], rgb[1], rgb[2]) / 255.0f);
    } else {
      colors.emplace_back(0.22f, 0.82f, 1.0f);
    }
  }
  if (AppendSurveyPointLayer(model, pivot, positions, colors, {.type = "Survey points",
      .displayName = util::pathToUtf8(registration.surveyPath.filename()), .sourceId = "survey:measured-points",
      .properties = {{.set = "Survey", .name = "Measured sample count", .value = std::to_string(survey.cloud->samples.size())},
                     {.set = "Survey", .name = "Preview sample count", .value = std::to_string(points.size())}}}, stop))
    survey.displayedSamples = points.size();
}

glm::vec3 SurveyDeviationColor(const util::SurveyDeviationSample& sample, double tolerance) {
  if (sample.competingMatch) return {0.78f, 0.51f, 0.98f};
  if (!sample.match) return {0.45f, 0.53f, 0.65f};
  const double distance = sample.match->distanceMetres;
  if (distance <= tolerance) return {0.08f, 0.88f, 0.79f};
  if (tolerance == 0.0) return {1.0f, 0.15f, 0.12f};
  const auto severity = static_cast<float>(std::clamp((distance / tolerance - 1.0) * 0.5, 0.0, 1.0));
  return glm::mix(glm::vec3(1.0f, 0.53f, 0.10f), glm::vec3(1.0f, 0.15f, 0.12f), severity);
}

void AppendSurveyDeviationPreview(geometry::dotbim::Model& model, SurveyDeviationDocument& state,
                                  std::stop_token stop) {
  const auto& result = *state.result;
  const auto occurrence = DeviationOccurrenceIndex(result, state.occurrence);
  const bool coverage = state.display == DeviationDisplay::Coverage;
  const auto count = coverage ? result.coverage.size() : result.samples.size();
  std::vector<uint32_t> filtered;
  if (occurrence) {
    const auto matches = [&](const auto& hit) { return hit && hit->occurrenceIndex == *occurrence; };
    for (uint32_t i = 0; i < count; ++i) {
      if ((i & 4095u) == 0) util::checkModelImportCancellation(stop);
      if (coverage ? result.coverage[i].occurrenceIndex == *occurrence :
                     matches(result.samples[i].match) || matches(result.samples[i].competingMatch))
        filtered.push_back(i);
    }
  }
  const auto shown = util::SurveyDisplayIndices(occurrence ? filtered.size() : count);
  if (shown.empty()) return;
  const auto sourceIndex = [&](uint32_t index) { return occurrence ? filtered[index] : index; };
  const auto point = [&](uint32_t index) {
    return SitePointTo(coverage ? result.coverage[index].projectMetres : result.samples[index].projectMetres);
  };
  const auto pivot = point(sourceIndex(shown.front()));
  std::vector<glm::vec3> positions, colors;
  positions.reserve(shown.size());
  colors.reserve(shown.size());
  for (const auto subsetIndex : shown) {
    if ((positions.size() & 1023u) == 0) util::checkModelImportCancellation(stop);
    const auto index = sourceIndex(subsetIndex);
    positions.emplace_back(point(index) - pivot);
    if (coverage) {
      colors.emplace_back(result.coverage[index].observed ? glm::vec3(0.10f, 0.82f, 0.78f) :
                                                          glm::vec3(1.0f, 0.77f, 0.39f));
    } else {
      colors.emplace_back(SurveyDeviationColor(result.samples[index], result.settings.toleranceMetres));
    }
  }
  if (AppendSurveyPointLayer(model, pivot, positions, colors,
      {.type = coverage ? "Survey coverage" : "Survey deviation",
       .displayName = coverage ? "Surface evidence probes" : "Sample-to-design distances",
       .sourceId = coverage ? kSurveyCoverageProbeSourceId : kSurveyDeviationPointSourceId}, stop))
    state.displayedPoints = shown.size();
}

PreparedFederation PrepareFederation(FederationDocument document, const ui::IfcSourcesRequest& request,
                                     bool generateLods, std::stop_token stop,
                                     std::optional<SurveyDocument> surveyHistory = std::nullopt) {
  auto& sources = document.workspace.sources;
  std::optional<size_t> reload;
  bool requirePlacedOnReload = false;
  switch (request.command) {
  case Command::Open:
    document.path = fs::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    document.workspace = util::LoadIfcFederationWorkspace(document.path);
    document.survey.reset();
    document.deviation = {};
    document.earthworks.reset();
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
  case Command::AnalyzeEarthworks:
    if (!request.earthworks)
      throw std::runtime_error("Choose existing and proposed ground and enter an analysis boundary.");
    AnalyzeEarthworks(document, *request.earthworks, stop);
    return {.document = std::move(document), .replaceGeometry = false};
  case Command::ExportEarthworks: {
    if (!document.earthworks || !HasCurrentEarthworksInputs(document))
      throw std::runtime_error("Recompute cut and fill before exporting the current comparison.");
    const auto& comparison = *document.earthworks;
    util::SaveTerrainEarthworksReport(util::pathFromUtf8(request.path), comparison.result, comparison.frame,
                                      comparison.existing, comparison.proposed, stop);
    return {.document = std::move(document), .replaceGeometry = false};
  }
  case Command::ImportSurvey:
  case Command::OpenSurvey:
  case Command::FitSurvey:
  case Command::SetSurveyPose:
  case Command::SetSurveyVisibility:
  case Command::UndoSurvey:
  case Command::RedoSurvey:
  case Command::RemoveSurvey: {
    const bool wasVisible = SurveyVisible(document);
    const bool undoOrRedo = request.command == Command::UndoSurvey || request.command == Command::RedoSurvey;
    auto before = undoOrRedo && document.deviation.result ? document.survey : std::nullopt;
    PrepareSurveyChange(document, request, std::move(surveyHistory), stop);
    if (before && document.survey) before->registration.visible = document.survey->registration.visible;
    const bool sameRegistration = before && document.survey && before->sourceKey == document.survey->sourceKey &&
        before->cloud == document.survey->cloud && before->registration == document.survey->registration;
    if (request.command != Command::SetSurveyVisibility && !sameRegistration) document.deviation = {};
    if (!wasVisible && !SurveyVisible(document)) {
      if (document.survey) document.survey->displayedSamples = 0;
      return {.document = std::move(document), .replaceGeometry = false};
    }
    break;
  }
  case Command::AnalyzeSurveyDeviation: {
    const auto& survey = RequireRegisteredSurvey(document);
    if (!request.sourceKey.empty() && request.sourceKey != survey.sourceKey)
      throw std::runtime_error("The survey is registered to a different IFC source.");
    const auto index = SourcePosition(document, survey.sourceKey);
    if (!document.states[index].retained || !request.surveyDeviationSettings)
      throw std::runtime_error("Choose an available survey target and comparison settings.");
    const auto settings = *request.surveyDeviationSettings;
    util::ValidateSurveyDeviationSettings(settings);
    auto surfaces = util::ExtractIfcSurveySurface(*document.states[index].retained, survey.registration,
                                                  survey.sourceKey, stop);
    const auto before = document.deviation.display;
    auto result = std::make_shared<const util::SurveyDeviationResult>(util::BuildSurveyDeviation(
        *survey.cloud, survey.registration, std::move(surfaces.occurrences), surfaces.triangles, settings, stop));
    (void)DeviationOccurrenceIndex(*result, request.surveyDeviationOccurrence);
    document.deviation = {std::move(result), request.surveyDeviationDisplay, request.surveyDeviationOccurrence};
    if (!SurveyVisible(document) || (before == DeviationDisplay::Original &&
                                     document.deviation.display == DeviationDisplay::Original))
      return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::SetSurveyDeviationDisplay: {
    RequireRegisteredSurvey(document);
    auto& state = document.deviation;
    if (!state.result) throw std::runtime_error("Compare the survey to its IFC source before changing the evidence layer.");
    (void)DeviationOccurrenceIndex(*state.result, request.surveyDeviationOccurrence);
    const bool redraw = SurveyVisible(document) &&
        (state.display != request.surveyDeviationDisplay ||
         (state.display != DeviationDisplay::Original && state.occurrence != request.surveyDeviationOccurrence));
    state.display = request.surveyDeviationDisplay;
    state.occurrence = request.surveyDeviationOccurrence;
    if (!redraw) return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::ExportSurveyDeviation: {
    const auto& survey = RequireRegisteredSurvey(document);
    if (!document.deviation.result) throw std::runtime_error("Compare the survey to its IFC source before exporting.");
    util::SaveSurveyDeviationReport(util::pathFromUtf8(request.path), *survey.cloud, survey.registration,
        survey.sourceKey, *document.deviation.result,
        request.surveyDeviationPair ? std::optional{request.surveySampleIndex} : std::nullopt, stop);
    return {.document = std::move(document), .replaceGeometry = false};
  }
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
    LoadedSiteMapLayer map;
    if (layer.terrain) {
      terrain = LoadIfcTerrainRaster(layer, site.frame, AvailableTerrainSamples(site, site.layers.size()), false, stop);
    } else if (layer.kind == util::SiteLayerKind::Geology) {
      LoadGeologyLayer(document, layer, site.frame, false, stop);
    } else {
      layer.projectFromSource = util::BuildSiteLayerTransform(site.frame, layer);
      if (layer.map) map = ReadMapLayer(document, layer, false, stop);
      else layer.fingerprint = util::FingerprintFileContent(layer.path, stop);
    }
    site.layers.push_back(std::move(layer));
    document.siteLayerDiagnostics.emplace_back();
    document.terrainRasters.push_back(std::move(terrain));
    document.mapLayers.push_back(std::move(map));
    util::ValidateIfcFederationWorkspace(document.workspace);
    if (!site.layers.back().terrain && !site.layers.back().map)
      return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::RegisterNeuralCapture: {
    if (!document.workspace.site)
      throw std::runtime_error("Set the site frame before registering a neural capture.");
    auto& site = *document.workspace.site;
    if (site.layers.size() >= util::kMaxSiteLayers)
      throw std::runtime_error("The workspace has reached its site layer limit.");
    auto layer = util::LoadNeuralCaptureSiteLayer(util::pathFromUtf8(request.path), site.frame, stop);
    if (std::ranges::find(site.layers, layer.key, &util::SiteLayer::key) != site.layers.end())
      throw std::runtime_error("A site layer with this capture key is already registered.");
    if (layer.name.empty()) layer.name = util::pathToUtf8(layer.path.stem());
    document.neuralCaptures.emplace(layer.key, LoadNeuralCapture(document, site.frame, layer, false, stop));
    site.layers.push_back(std::move(layer));
    document.siteLayerDiagnostics.emplace_back();
    document.terrainRasters.emplace_back();
    document.mapLayers.emplace_back();
    util::ValidateIfcFederationWorkspace(document.workspace);
    return {.document = std::move(document), .replaceGeometry = false};
  }
  case Command::SetNeuralCaptureVisibility: {
    if (!document.workspace.site) throw std::runtime_error("Set the site frame first.");
    auto& site = *document.workspace.site;
    auto& layer = site.layers[SiteLayerPosition(site, request.sourceKey)];
    if (!layer.neuralCapture) throw std::runtime_error("Choose a neural capture layer.");
    layer.neuralCapture->visible = request.visible;
    return {.document = std::move(document), .replaceGeometry = false};
  }
  case Command::SetNeuralCaptureExclusionRegions: {
    if (!document.workspace.site) throw std::runtime_error("Set the site frame first.");
    auto& site = *document.workspace.site;
    auto& layer = site.layers[SiteLayerPosition(site, request.sourceKey)];
    if (!layer.neuralCapture) throw std::runtime_error("Choose a neural capture layer.");
    util::ValidateSiteNeuralCaptureExclusionRegions(request.neuralCaptureExclusionRegions);
    layer.neuralCapture->exclusionRegions = request.neuralCaptureExclusionRegions;
    util::ValidateIfcFederationWorkspace(document.workspace);
    return {.document = std::move(document), .replaceGeometry = false};
  }
  case Command::SetRadianceFieldPlacement: {
    if (!document.workspace.site || !request.radiancePlacement)
      throw std::runtime_error("Choose a radiance field and enter a preview placement.");
    auto& site = *document.workspace.site;
    auto& layer = site.layers[SiteLayerPosition(site, request.sourceKey)];
    const auto loaded = document.neuralCaptures.find(layer.key);
    if (loaded == document.neuralCaptures.end() || !loaded->second.radianceField)
      throw std::runtime_error("Choose a loaded radiance field.");
    layer.neuralCapture->placement = *request.radiancePlacement;
    util::ValidateIfcFederationWorkspace(document.workspace);
    PlaceNeuralCapture(loaded->second, site.frame, layer);
    return {.document = std::move(document), .replaceGeometry = false};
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
    const bool heightReferenceChanged =
        util::NormalizeSiteReference(site.frame.verticalReference) != frame.verticalReference;
    if (heightReferenceChanged && !request.discardHeightConversions &&
        std::ranges::any_of(site.layers, [](const auto& layer) { return layer.heightConversion.has_value(); }))
      throw std::runtime_error(
          "Changing the site height reference requires confirmation to discard conversions to the previous datum.");
    if (util::NormalizeSiteReference(site.frame.horizontalReference) != frame.horizontalReference)
      site.mapSelection.reset();
    site.frame = std::move(frame);
    for (auto& layer : site.layers) {
      if (heightReferenceChanged) layer.heightConversion.reset();
      if (layer.neuralCapture) {
        util::RebuildSiteNeuralCaptureLayer(site.frame, layer);
        if (const auto loaded = document.neuralCaptures.find(layer.key); loaded != document.neuralCaptures.end())
          PlaceNeuralCapture(loaded->second, site.frame, layer);
      } else {
        layer.projectFromSource = util::BuildSiteLayerTransform(site.frame, layer);
      }
    }
    util::ValidateIfcFederationWorkspace(document.workspace);
    if (!entering && !std::ranges::any_of(document.terrainRasters, [](const auto& raster) { return bool(raster); }))
      return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::SetSiteLayerHeightConversion: {
    if (!document.workspace.site) throw std::runtime_error("Set the site frame first.");
    auto& site = *document.workspace.site;
    const auto index = SiteLayerPosition(site, request.sourceKey);
    auto& layer = site.layers[index];
    if (layer.map || layer.kind == util::SiteLayerKind::NeuralCapture)
      throw std::runtime_error("Choose a site layer that supports height conversions.");
    if (request.siteHeightConversion && !util::CanDocumentSiteHeightConversion(site.frame, layer))
      throw std::runtime_error("A height conversion needs different named site and source height references.");
    if (layer.heightConversion == request.siteHeightConversion)
      return {.document = std::move(document), .replaceGeometry = false};
    layer.heightConversion = request.siteHeightConversion;
    layer.projectFromSource = util::BuildSiteLayerTransform(site.frame, layer);
    util::ValidateIfcFederationWorkspace(document.workspace);
    if (!layer.terrain || !layer.terrain->visible || !document.terrainRasters[index])
      return {.document = std::move(document), .replaceGeometry = false};
    break;
  }
  case Command::SetTerrainWindow:
  case Command::SetTerrainVisibility:
  case Command::ExportTerrainSamples:
  case Command::SetSiteMapLayer:
  case Command::MoveSiteMapLayer:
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
    } else if (request.command == Command::SetSiteMapLayer) {
      if (!layer.map || !request.siteMapLayer) throw std::runtime_error("Choose a site map overlay.");
      const auto& style = *request.siteMapLayer;
      const bool paintAgain = layer.map->visible != style.visible || layer.map->opacity != style.opacity ||
                              layer.map->regionalGeology != style.regionalGeology ||
                              (layer.kind == util::SiteLayerKind::Vector && layer.map->color != style.color);
      layer.map = *request.siteMapLayer;
      util::ValidateIfcFederationWorkspace(document.workspace);
      if (!paintAgain) return {.document = std::move(document), .replaceGeometry = false};
    } else if (request.command == Command::MoveSiteMapLayer) {
      if (!layer.map || (request.siteMapMove != -1 && request.siteMapMove != 1))
        throw std::runtime_error("Choose a site map overlay and an order direction.");
      auto other = static_cast<std::ptrdiff_t>(index) + request.siteMapMove;
      while (other >= 0 && other < static_cast<std::ptrdiff_t>(site.layers.size()) &&
             !site.layers[other].map) other += request.siteMapMove;
      if (other < 0 || other >= static_cast<std::ptrdiff_t>(site.layers.size()))
        return {.document = std::move(document), .replaceGeometry = false};
      std::swap(site.layers[index], site.layers[other]);
      std::swap(document.siteLayerDiagnostics[index], document.siteLayerDiagnostics[other]);
      std::swap(document.terrainRasters[index], document.terrainRasters[other]);
      std::swap(document.mapLayers[index], document.mapLayers[other]);
    } else {
      if (site.section && site.section->terrainLayerKey == layer.key)
        throw std::runtime_error("Clear the site section before removing its terrain layer.");
      if (std::ranges::any_of(site.checks, [&](const auto& check) { return check.layerKey == request.sourceKey; }))
        throw std::runtime_error("Remove the control checks for this site layer first.");
      const bool redraw = (layer.terrain && document.terrainRasters[index]) || layer.map.has_value();
      site.layers.erase(site.layers.begin() + index);
      ClearMissingMapPickLayers(site);
      document.siteLayerDiagnostics.erase(document.siteLayerDiagnostics.begin() + index);
      document.terrainRasters.erase(document.terrainRasters.begin() + index);
      document.mapLayers.erase(document.mapLayers.begin() + index);
      document.geologyLayers.erase(request.sourceKey);
      document.neuralCaptures.erase(request.sourceKey);
      if (!redraw) return {.document = std::move(document), .replaceGeometry = false};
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
  std::array<std::vector<std::byte>, 2> drapePixels;
  if (document.workspace.site) {
    try {
      // Height conversions leave the map overlays and terrain footprints unchanged.
      if (request.command != Command::SetSiteLayerHeightConversion) PrepareMapAtlas(document, stop);
    } catch (const std::exception& error) {
      if (request.command != Command::Open || stop.stop_requested()) throw;
      document.mapDiagnostic = error.what();
    }
    std::optional<SiteMapTerrainDrape> drape;
    if (document.terrainDrapeAtlas) drape.emplace(document.workspace.site->frame, *document.terrainDrapeAtlas);
    const auto& layers = document.workspace.site->layers;
    for (size_t index = 0; index < layers.size(); ++index) {
      const auto& layer = layers[index];
      const auto& loaded = document.terrainRasters[index];
      if (layer.terrain && layer.terrain->visible && loaded &&
          AppendIfcTerrainMesh(composition.model, terrainLods, layer, *loaded, stop, drape ? &*drape : nullptr))
        fingerprints.push_back(layer.fingerprint);
    }
    if (drape) drapePixels = std::move(drape->pixels);
  }
  if (document.deviation.result && (!document.survey || !SurveyBindingValid(document, *document.survey)))
    document.deviation = {};
  document.deviation.displayedPoints = 0;
  if (document.survey) {
    document.survey->displayedSamples = 0;
    if (SurveyVisible(document)) {
      if (document.deviation.result && document.deviation.display != DeviationDisplay::Original)
        AppendSurveyDeviationPreview(composition.model, document.deviation, stop);
      else
        AppendSurveyPreview(composition.model, *document.survey, stop);
    }
    if (document.survey->displayedSamples || document.deviation.displayedPoints)
      fingerprints.push_back(document.survey->cloud->fingerprint);
  }
  PreparedFederation prepared{.document = std::move(document), .drapePixels = std::move(drapePixels)};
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

bool CanRetainTerrainPick(const FederationDocument& before, const FederationDocument& after,
                          std::string_view layerKey) {
  if (!before.workspace.site || !after.workspace.site || before.workspace.site->frame != after.workspace.site->frame)
    return false;
  const auto& oldLayers = before.workspace.site->layers;
  const auto& newLayers = after.workspace.site->layers;
  const auto oldLayer = std::ranges::find(oldLayers, layerKey, &util::SiteLayer::key);
  const auto newLayer = std::ranges::find(newLayers, layerKey, &util::SiteLayer::key);
  if (oldLayer == oldLayers.end() || newLayer == newLayers.end() || *oldLayer != *newLayer ||
      !newLayer->terrain || !newLayer->terrain->visible) return false;
  const auto oldIndex = static_cast<size_t>(oldLayer - oldLayers.begin());
  const auto newIndex = static_cast<size_t>(newLayer - newLayers.begin());
  const auto& raster = before.terrainRasters[oldIndex];
  return raster && raster == after.terrainRasters[newIndex];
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

struct SiteSectionSurveyKey {
  std::shared_ptr<const util::SurveyCloud> cloud;
  util::SurveyRegistration registration;
  std::shared_ptr<const util::SurveyDeviationResult> deviation;
  util::SiteFrame frame;
  util::SiteSection section;
  std::shared_ptr<const IfcTerrainRaster> terrain;
  util::SiteMatrix terrainProjectFromSource{};
  bool terrainResidualQualified{};
  bool operator==(const SiteSectionSurveyKey&) const = default;
};

struct SiteSectionSurveyWork {
  std::optional<SiteSectionSurveyKey> key;
  uint64_t revision{}, pendingRevision{};
  std::string diagnostic;
  std::shared_ptr<const util::SurveySectionResult> result;
  std::stop_source stop;
  std::future<std::shared_ptr<const util::SurveySectionResult>> pending;

  ~SiteSectionSurveyWork() { stop.request_stop(); }
};

struct SiteSectionGeologyKey {
  util::SiteFrame frame;
  util::SiteSection section;
  std::vector<util::SiteSectionGeologyInput> sources;
  bool operator==(const SiteSectionGeologyKey&) const = default;
};

struct SiteSectionGeologyWork {
  std::optional<SiteSectionGeologyKey> key;
  std::future<std::shared_ptr<const util::SiteSectionGeologyResult>> pending;
  std::shared_ptr<const util::SiteSectionGeologyResult> result;
  std::string diagnostic;
  std::stop_source stop;
  uint64_t checkedGeneration{UINT64_MAX}, revision{}, pendingRevision{};
  ~SiteSectionGeologyWork() { stop.request_stop(); }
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

void RefreshSiteSectionSurvey(const FederationDocument& document, const SiteSectionProfile& profile,
                              SiteSectionSurveyWork& work) {
  std::optional<SiteSectionSurveyKey> candidate;
  if (document.workspace.site && document.workspace.site->section && profile.display &&
      profile.display->lengthMetres > 0.0 && document.survey &&
      document.survey->registration.method != util::SurveyRegistrationMethod::Unregistered &&
      SurveyBindingValid(document, *document.survey)) {
    const auto& site = *document.workspace.site;
    const auto& survey = *document.survey;
    const auto targetIndex = SourcePosition(document, survey.sourceKey);
    const auto terrainIndex = SiteLayerPosition(site, site.section->terrainLayerKey);
    candidate = SiteSectionSurveyKey{survey.cloud, survey.registration, document.deviation.result,
        site.frame, *site.section, document.terrainRasters[terrainIndex], site.layers[terrainIndex].projectFromSource,
        profile.display->terrainHeightQualified && HasVerifiedIfcSiteHeight(document, targetIndex)};
    // Relinking identical verified IFC bytes leaves the registration valid.
    // Use the active path for the report and keep the verified revision and pose.
    candidate->registration.target.ifcPath = document.workspace.sources[targetIndex].path;
    // Section evidence has its own display controls, independent of the 3D survey layer.
    candidate->registration.visible = false;
    candidate->section.geologyHalfWidthMetres = util::kDefaultGeologySectionHalfWidthMetres;
  }
  if (work.key != candidate) {
    work.stop.request_stop();
    work.key = std::move(candidate);
    work.result.reset();
    work.diagnostic.clear();
    ++work.revision;
  }

  if (work.pending.valid() && work.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    try {
      auto finished = work.pending.get();
      if (work.pendingRevision == work.revision) work.result = std::move(finished);
    } catch (const std::exception& error) {
      if (work.pendingRevision == work.revision) work.diagnostic = error.what();
    }
  }
  if (!work.key || work.pending.valid() || work.result || !work.diagnostic.empty()) return;

  try {
    work.stop = std::stop_source{};
    work.pendingRevision = work.revision;
    work.pending = std::async(std::launch::async,
        [inputs = *work.key, terrain = profile.terrain, stop = work.stop.get_token()] {
          return std::make_shared<const util::SurveySectionResult>(util::BuildSurveySection(
              inputs.cloud, inputs.registration, inputs.deviation, inputs.frame, inputs.section,
              terrain, inputs.terrainResidualQualified, stop));
        });
  } catch (const std::exception& error) {
    work.diagnostic = error.what();
  }
}

void RefreshSiteSectionGeology(const FederationDocument& document, uint64_t generation,
                               SiteSectionGeologyWork& work) {
  if (work.checkedGeneration != generation) {
    work.checkedGeneration = generation;
    std::optional<SiteSectionGeologyKey> candidate;
    const auto& site = document.workspace.site;
    if (site && site->section && !document.geologyLayers.empty()) {
      candidate.emplace(SiteSectionGeologyKey{site->frame, *site->section});
      candidate->section.surveyHalfWidthMetres = util::kDefaultSurveySectionHalfWidthMetres;
      for (const auto& layer : site->layers) {
        if (const auto data = document.geologyLayers.find(layer.key); data != document.geologyLayers.end())
          candidate->sources.push_back({layer.key, data->second, layer.heightConversion});
      }
    }
    if (candidate != work.key) {
      work.stop.request_stop();
      work.key = std::move(candidate);
      work.result.reset();
      work.diagnostic.clear();
      ++work.revision;
    }
  }

  if (work.pending.valid() && work.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    try {
      auto finished = work.pending.get();
      if (work.pendingRevision == work.revision) work.result = std::move(finished);
    } catch (const std::exception& error) {
      if (work.pendingRevision == work.revision) work.diagnostic = error.what();
    }
  }
  if (!work.key || work.pending.valid() || work.result || !work.diagnostic.empty()) return;

  try {
    work.stop = std::stop_source{};
    work.pendingRevision = work.revision;
    work.pending = std::async(std::launch::async, [inputs = *work.key, stop = work.stop.get_token()] {
      return std::make_shared<const util::SiteSectionGeologyResult>(
          util::BuildSiteSectionGeology(inputs.frame, inputs.section, inputs.sources, stop));
    });
  } catch (const std::exception& error) {
    work.diagnostic = error.what();
  }
}

util::SiteMapSelection SelectMapLocation(const FederationDocument& document, util::SiteMapPoint en, double tolerance) {
  const auto& layers = document.workspace.site->layers;
  for (size_t index = layers.size(); index-- > 0;) {
    const auto& overlay = layers[index];
    const auto& vector = document.mapLayers[index].vector;
    if (overlay.map && overlay.map->visible && overlay.map->opacity > 0 && vector &&
        (!document.regionalPreviewSuppressed || !overlay.map->regionalGeology)) {
      if (const auto hit = util::HitSiteMapVector(*vector, en, tolerance))
        return {hit->point, overlay.key, vector->features[hit->featureIndex].key};
    }
  }
  return {.eastNorthMetres = en};
}

ui::IfcSiteMapPickUi ReadSiteMapSelection(const FederationDocument& document, const util::SiteMapSelection& selected) {
  const auto& site = *document.workspace.site;
  const auto& en = selected.eastNorthMetres;
  ui::IfcSiteMapPickUi result{.selection = selected};
  bool imageryVisible = false, imageryHasHole = false;
  for (size_t index = site.layers.size(); index-- > 0;) {
    const auto& layer = site.layers[index];
    if (!layer.map) continue;
    const auto& overlay = document.mapLayers[index];
    if (layer.key == selected.layerKey) {
      result.featureLayer = layer.name;
      result.regionalGeology = layer.map->regionalGeology;
      if (overlay.vector) {
        const auto feature = std::ranges::find(overlay.vector->features, selected.featureKey, &util::SiteMapFeature::key);
        if (feature != overlay.vector->features.end()) {
          result.featureName = feature->id;
          for (const auto& attribute : feature->attributes)
            result.attributes.emplace_back(attribute.name, attribute.value);
        }
      }
    }
    if (!overlay.image || !layer.map->visible || layer.map->opacity <= 0 || result.imagePixel) continue;
    imageryVisible = true;
    const auto sample = util::SampleSiteMapImage(*overlay.image, en);
    if (sample.coverage == util::SiteMapImageCoverage::NoData) imageryHasHole = true;
    if (sample.coverage == util::SiteMapImageCoverage::Covered) {
      result.imageryName = layer.name;
      result.imagePixel = std::array{sample.column, sample.row};
    }
  }
  result.imageryStatus = result.imagePixel ? "Orthophoto covered" : imageryHasHole ? "Imagery NoData" :
                         imageryVisible ? "Outside imagery coverage" : "No visible orthophoto";

  bool insideTerrain = false;
  const auto sampleTerrain = [&](size_t index) {
    const auto& layer = site.layers[index];
    const auto& raster = document.terrainRasters[index];
    if (!raster || !layer.terrain || !layer.terrain->visible) return false;
    const double e = en[0] / layer.metresPerUnit, n = en[1] / layer.metresPerUnit;
    const auto sample = geometry::QueryTerrainElevation(raster->grid(), e, n);
    if (sample.coverage == geometry::TerrainElevationCoverage::Covered) {
      const auto project = glm::make_mat4(layer.projectFromSource.data()) * glm::dvec4{e, n, sample.elevation, 1.0};
      result.projectMetres = SitePointFrom(glm::dvec3(project));
      result.elevationMetres = util::SiteCoordinates(site.frame, *result.projectMetres)[2];
      result.elevationQualified = HasQualifiedTerrainHeight(site.frame, layer);
      result.terrainLayerName = layer.name;
    } else {
      insideTerrain |= sample.coverage == geometry::TerrainElevationCoverage::NoData;
    }
    return true;
  };
  if (!selected.terrainLayerKey.empty()) {
    const auto index = SiteLayerPosition(site, selected.terrainLayerKey);
    result.terrainLayerName = site.layers[index].name;
    if (!sampleTerrain(index)) {
      result.terrainStatus = "Picked terrain layer unavailable";
      return result;
    }
  } else {
    for (const auto role : {util::SiteTerrainRole::Ground, util::SiteTerrainRole::Surface}) {
      for (size_t index = 0; index < site.layers.size() && !result.projectMetres; ++index) {
        const auto& layer = site.layers[index];
        if (layer.terrain && layer.terrain->role == role) sampleTerrain(index);
      }
    }
  }
  result.terrainStatus = result.projectMetres ? "Elevation available" : insideTerrain ? "Elevation NoData" :
                         "Outside terrain coverage";
  return result;
}

bool ContainsSiteMarker(const glm::dvec4& bounds, glm::dvec2 pixel) {
  return pixel.x >= bounds.x && pixel.x < bounds.z && pixel.y >= bounds.y && pixel.y < bounds.w;
}

glm::dvec4 UncoveredMapViewport(const glm::dvec4& viewport, const glm::dvec4& panel) {
  const double left = std::max(viewport.x, panel.x), top = std::max(viewport.y, panel.y);
  const double right = std::min(viewport.z, panel.z), bottom = std::min(viewport.w, panel.w);
  if (left >= right || top >= bottom) return viewport;

  const std::array candidates{
      glm::dvec4(viewport.x, viewport.y, left, viewport.w),
      glm::dvec4(right, viewport.y, viewport.z, viewport.w),
      glm::dvec4(viewport.x, viewport.y, viewport.z, top),
      glm::dvec4(viewport.x, bottom, viewport.z, viewport.w)};
  return std::ranges::max(candidates, {}, [](const glm::dvec4& rect) {
    return (rect.z - rect.x) * (rect.w - rect.y);
  });
}

} // namespace

bool RendererFrontend::revealSitePoint(glm::dvec3 world) {
  auto* camera = subs_.cameraController.get();
  const auto extent = svc_.swapChainManager.extent();
  constexpr double maxPosition = std::numeric_limits<float>::max();
  if (!camera || !extent.width || !extent.height ||
      !glm::all(glm::lessThanEqual(glm::abs(world), glm::dvec3(maxPosition))))
    return false;

  const glm::dvec2 pixels(extent.width, extent.height);
  // The measurement input cache holds the central dock rectangle in framebuffer pixels.
  const auto viewport = measurementRegionExtent_ == glm::ivec2(extent.width, extent.height)
      ? measurementRegionViewport_ : glm::dvec4(0.0, 0.0, pixels.x, pixels.y);
  const auto panel = subs_.guiManager->ifcSiteMapPanelFramebufferBounds(pixels);
  const auto point = ProjectMeasurementPoint(glm::dmat4(buffers_.cameraData.viewProj), pixels, world);
  if (point && ContainsSiteMarker(viewport, point->screenPixels) &&
      (!panel || !ContainsSiteMarker(*panel, point->screenPixels)))
    return false;

  const auto uncovered = panel ? UncoveredMapViewport(viewport, *panel) : viewport;
  if (uncovered.x >= uncovered.z || uncovered.y >= uncovered.w) return false;
  if (!beginViewportNavigation()) return false;
  const glm::dvec2 center = (glm::dvec2(uncovered.x, uncovered.y) + glm::dvec2(uncovered.z, uncovered.w)) * 0.5 / pixels;
  const glm::dvec2 target(2.0 * center.x - 1.0, 1.0 - 2.0 * center.y);
  const auto aspect = static_cast<float>(pixels.x / pixels.y);
  if (!camera->panPointToNdc(glm::vec3(world), target, aspect)) {
    camera->setSelectionPivotOverride({.center = glm::vec3(world), .radius = 1.f, .valid = true});
    camera->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
    (void)camera->panPointToNdc(glm::vec3(world), target, aspect);
  }
  refreshCameraData();
  return true;
}

struct RendererFrontend::IfcFederationSession {
  FederationDocument active;
  struct ResidentSplats {
    std::shared_ptr<const scene::GaussianSplatAsset> source;
    GaussianSplatPass::PreparedAsset generation;
  };
  std::unordered_map<std::string, ResidentSplats> siteSplatAssets;
  CaptureExclusionMap neuralExclusions;
  std::vector<GaussianSplatLayerDraw> siteSplatDraws;
  std::unique_ptr<SiteGaussianTileStream> gaussianTileStream;
  std::vector<GaussianSplatLayerDraw> tiledAndStaticSplatDraws;
  struct RadianceFieldGraph {
    struct Binding {
      std::shared_ptr<const scene::RadianceFieldAsset> source;
      RadianceFieldPass::PreparedAsset generation;
      uint32_t node{};
    };
    scene::SceneGraph graph;
    std::unordered_map<std::string, Binding> bindings;
    std::vector<RadianceFieldLayerDraw> draws;
  };
  RadianceFieldGraph fields;
  std::string neuralCameraLayer, neuralCameraName;
  SurveyHistory surveyUndo, surveyRedo;
  std::future<PreparedFederation> pending;
  std::stop_source stop;
  uint64_t generation{};
  uint64_t siteUiGeneration{UINT64_MAX};
  std::shared_ptr<const util::SiteWorkspace> siteUiSnapshot;
  uint64_t siteResidualGeneration{UINT64_MAX};
  std::vector<std::optional<util::SiteResidual>> siteResiduals;
  std::optional<ui::IfcTerrainPickUiState> terrainPick;
  uint64_t sectionRevision{};
  std::optional<SiteSectionCacheKey> sectionKey;
  SiteSectionProfile sectionProfile;
  std::optional<ui::IfcSiteSectionProbeUi> sectionProbe;
  SiteSectionSurveyWork sectionSurvey;
  SiteSectionGeologyWork sectionGeology;
  uint64_t earthworksRevision{};
  std::string earthworksDiagnostic;
  bool earthworksError{};
  uint64_t mapPickGeneration{UINT64_MAX};
  std::optional<ui::IfcSiteMapPickUi> mapPick;
  std::optional<util::SiteMapSelection> mapPickSelection;
  std::shared_ptr<const SiteMapAtlas> previewAtlas;
  material::TextureResource mapTexture;
  std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> mapTextureLease;
  std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> drapeLease;
  std::vector<scene::SceneManager::SiteMapTextureView> drapeViews;
  std::tuple<uint64_t, uint64_t, uint64_t> drapeRevisions{};
  VkDescriptorSet mapDescriptor{VK_NULL_HANDLE};
  VkFormat mapFormat{VK_FORMAT_UNDEFINED};
  std::string mapPreviewError;
  std::string mapDrapeError;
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

void RendererFrontend::collectFederatedCoordinationInputs(
    std::vector<util::BimCoordinationSource>& inputs, std::vector<std::string>& keys) const {
  if (!ifcFederation_ || ifcFederation_->pending.valid())
    throw std::runtime_error("Wait for the IFC workspace to finish loading.");
  const auto& document = ifcFederation_->active;
  for (size_t i = 0; i < document.workspace.sources.size(); ++i) {
    const auto& source = document.workspace.sources[i];
    keys.push_back(source.key);
    // Hidden and unplaced disciplines do not contribute triangles to the composed scene.
    // Keep their keys in the definition so absence cannot count as a successful check.
    if (!document.states[i].retained || !document.states[i].placed || !source.visible ||
        !source.projectFromSourceMeters || !source.metresPerSourceUnit) continue;
    const auto pose = nlohmann::json::array({*source.projectFromSourceMeters, *source.metresPerSourceUnit}).dump();
    inputs.push_back({source.key, source.fingerprint, util::FingerprintContent(
        {reinterpret_cast<const unsigned char*>(pose.data()), pose.size()}).digest});
  }
}

bool RendererFrontend::collectFederatedTakeoffInputs(TakeoffInputs& inputs, std::string& unavailable) const {
  if (!ifcFederation_ || ifcFederation_->pending.valid()) return false;
  const auto& document = ifcFederation_->active;
  for (size_t i = 0; i < document.workspace.sources.size(); ++i) {
    const auto& source = document.workspace.sources[i];
    // Hidden and unplaced products still have authored quantities.
    if (document.states[i].retained)
      inputs.emplace_back(util::BimTakeoffRevision{source.key, source.fingerprint}, source.path);
    else {
      if (!unavailable.empty()) unavailable += ", ";
      unavailable += source.key;
    }
  }
  return true;
}

std::filesystem::path RendererFrontend::photoRegistrationModelPath() const {
  if (ifcFederationWorkspaceKey().empty())
    return subs_.bimManager ? subs_.bimManager->loadedSourcePath() : fs::path{};
  return savedIfcWorkspacePath();
}

std::filesystem::path RendererFrontend::savedIfcWorkspacePath() const {
  if (ifcFederationWorkspaceKey().empty())
    throw std::runtime_error("Open a saved IFC workspace first.");
  const auto& active = ifcFederation_->active;
  if (active.path.empty() || ifcFederation_->pending.valid())
    throw std::runtime_error("Save the current IFC workspace before continuing.");
  const auto saved = util::LoadIfcFederationWorkspace(active.path);
  const auto frame = [](const auto& site) -> std::optional<util::SiteFrame> {
    return site ? std::optional(site->frame) : std::nullopt;
  };
  if (saved.key != active.workspace.key || saved.sources != active.workspace.sources ||
      frame(saved.site) != frame(active.workspace.site))
    throw std::runtime_error("Save the current IFC source placement and site frame before continuing.");
  for (size_t index = 0; index < saved.sources.size(); ++index) {
    const auto& source = saved.sources[index];
    if (source.visible && (!active.states[index].retained || !active.states[index].placed ||
        util::InspectIfcFederationSource(source).status != util::IfcFederationSourceStatus::Identical))
      throw std::runtime_error("A visible IFC source is unavailable or has changed. Reopen its verified revision.");
  }
  return active.path;
}

std::vector<IfcCameraCoverageLayer> RendererFrontend::ifcCameraCoverageLayers() const {
  std::vector<IfcCameraCoverageLayer> layers;
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site) return layers;
  const auto& document = ifcFederation_->active;
  const auto& site = *document.workspace.site;
  for (size_t index = 0; index < site.layers.size(); ++index) {
    const auto& layer = site.layers[index];
    if (layer.terrain && document.terrainRasters[index] && HasQualifiedTerrainHeight(site.frame, layer))
      layers.push_back({layer, document.terrainRasters[index]});
  }
  return layers;
}

std::filesystem::path RendererFrontend::ifcCameraCoverageWorkspacePath() const {
  const auto path = savedIfcWorkspacePath();
  const auto saved = util::LoadIfcFederationWorkspace(path);
  const auto layers = ifcCameraCoverageLayers();
  for (const auto& live : layers) {
    const auto& layer = live.layer;
    if (!saved.site) throw std::runtime_error("Save the current site terrain before continuing.");
    const auto match = std::ranges::find(saved.site->layers, layer.key, &util::SiteLayer::key);
    if (match == saved.site->layers.end() || !match->terrain || match->path != layer.path ||
        match->fingerprint != layer.fingerprint || match->terrain->window != layer.terrain->window ||
        match->terrain->role != layer.terrain->role || match->projectFromSource != layer.projectFromSource)
      throw std::runtime_error("Save the current terrain layers and crops before saving or opening a camera recipe.");
  }
  return path;
}

std::span<const GaussianSplatLayerDraw> RendererFrontend::siteGaussianSplatDraws() const {
  if (!ifcFederation_) return {};
  if (!ifcFederation_->tiledAndStaticSplatDraws.empty()) return ifcFederation_->tiledAndStaticSplatDraws;
  return ifcFederation_->siteSplatDraws;
}

void RendererFrontend::updateSiteGaussianTileFrame(const FrameRecordParams& frame) {
  if (!ifcFederation_) return;
  auto& session = *ifcFederation_;
  session.tiledAndStaticSplatDraws.clear();
  std::vector<SiteGaussianTileLayer> layers;
  if (const auto& site = session.active.workspace.site) {
    for (const auto& layer : site->layers) {
      const auto capture = session.active.neuralCaptures.find(layer.key);
      if (capture == session.active.neuralCaptures.end() || !capture->second.gaussianTiles ||
          util::SiteNeuralCaptureHeightStatus(site->frame, layer) != util::NeuralCaptureHeightStatus::Compatible)
        continue;
      layers.push_back({layer.key, capture->second.gaussianTiles, glm::make_mat4(layer.projectFromSource.data()),
          SitePointTo(layer.neuralCapture->sourceOrigin), layer.neuralCapture->visible,
          CaptureExclusionsFor(session.neuralExclusions, layer.key)});
    }
  }
  if (layers.empty() && !session.gaussianTileStream) return;
  const auto* camera = subs_.cameraController ? subs_.cameraController->camera() : nullptr;
  const auto* override = renderCameraOverride();
  const auto extent = frame.runtime.sceneExtent;
  const bool raster = (frame.runtime.activeTechnique == RenderTechniqueId::ForwardRaster ||
      frame.runtime.activeTechnique == RenderTechniqueId::DeferredRaster) &&
      (camera || override) && extent.width && extent.height && rasterFrameAllowsOit(frame) &&
      !capturesRawScreenReflectionDiagnostic(frame);
  SiteGaussianTileView view{.extent = {extent.width, extent.height}, .rasterAvailable = raster};
  if (raster) {
    const auto heap = gpu::deviceHeapBudget(*svc_.ctx.deviceWrapper,
        svc_.allocationManager.memoryManager()->allocator());
    view.memory = {heap.capacity, heap.available};
    const auto assets = svc_.allocationManager.sceneAssetBudget();
    if (const auto cap = assets.limits.residentBytes) {
      view.memory.capacity = std::min(view.memory.capacity, cap);
      view.memory.available = std::min(view.memory.available, cap - std::min(cap, assets.used.residentBytes));
    }
    view.viewFromWorld = override ? override->view : camera->viewMatrix();
    view.projection = override ? override->projection :
        camera->projectionMatrix(static_cast<float>(extent.width) / extent.height);
    if (std::ranges::any_of(layers, &SiteGaussianTileLayer::visible)) ensureGaussianSplatPass();
    if (subs_.gaussianSplatPass && usesMultisampleOit(frame) &&
        !subs_.gaussianSplatPass->supportsMultisampleGather()) view.rasterAvailable = false;
  }
  if (!session.gaussianTileStream) session.gaussianTileStream = std::make_unique<SiteGaussianTileStream>();
  session.gaussianTileStream->update(layers, view, subs_.gaussianSplatPass.get());
  const auto streamed = session.gaussianTileStream->draws();
  if (!streamed.empty()) {
    session.tiledAndStaticSplatDraws.assign(session.siteSplatDraws.begin(), session.siteSplatDraws.end());
    session.tiledAndStaticSplatDraws.insert(session.tiledAndStaticSplatDraws.end(), streamed.begin(), streamed.end());
  }
}

void RendererFrontend::ensureRadianceFieldPass() {
  if (subs_.radianceFieldPass) return;
  auto pass = std::make_unique<RadianceFieldPass>(
      svc_.ctx.deviceWrapper, svc_.allocationManager, svc_.pipelineManager);
  pass->createPipelines(activeShaderReload_ ? activeShaderReload_->directory : util::executableDirectory(),
      subs_.frameResourceManager->lightingLayout(), subs_.frameResourceManager->oitLayout());
  subs_.radianceFieldPass = std::move(pass);
}

void RendererFrontend::createRadianceFieldPipelines(const fs::path& shaderDirectory) {
  if (subs_.radianceFieldPass)
    subs_.radianceFieldPass->createPipelines(shaderDirectory, subs_.frameResourceManager->lightingLayout(),
        subs_.frameResourceManager->oitLayout());
}

void RendererFrontend::prepareRadianceFieldFrame(FrameRecordParams& frame) {
  auto* pass = subs_.radianceFieldPass.get();
  if (!pass) return;
  const uint32_t image = frame.runtime.imageIndex;
  const auto technique = frame.runtime.activeTechnique;
  if (!ifcFederation_ || ifcFederation_->fields.draws.empty() ||
      (technique != RenderTechniqueId::ForwardRaster && technique != RenderTechniqueId::DeferredRaster)) {
    (void)pass->captureFrame(image, {});
    return;
  }
  const auto clipBuffers = subs_.sceneManager->sceneClipBuffers();
  const auto clip = image < clipBuffers.size() ? clipBuffers[image].buffer : VK_NULL_HANDLE;
  frame.radianceFields = pass->captureFrame(image, ifcFederation_->fields.draws, clip);
  frame.services.radianceFieldPass = pass;
}

namespace {
void IncludeNeuralCaptureBounds(scene::SceneProviderBounds& bounds, const LoadedNeuralCapture& capture) {
  if (!capture.projectBounds) return;
  const auto low = glm::vec3(SitePointTo((*capture.projectBounds)[0]));
  const auto high = glm::vec3(SitePointTo((*capture.projectBounds)[1]));
  bounds.min = bounds.valid ? glm::min(bounds.min, low) : low;
  bounds.max = bounds.valid ? glm::max(bounds.max, high) : high;
  bounds.valid = true;
}
}

scene::SceneProviderBounds RendererFrontend::visibleNeuralCaptureBounds() const {
  scene::SceneProviderBounds bounds;
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site) return bounds;
  for (const auto& layer : ifcFederation_->active.workspace.site->layers) {
    if (!layer.neuralCapture || !layer.neuralCapture->visible ||
        (!ifcFederation_->siteSplatAssets.contains(layer.key) && !ifcFederation_->fields.bindings.contains(layer.key)))
      continue;
    IncludeNeuralCaptureBounds(bounds, ifcFederation_->active.neuralCaptures.at(layer.key));
  }
  return bounds;
}

RadianceFieldSceneProviderSyncInput RendererFrontend::radianceFieldProviderInput() const {
  if (!ifcFederation_ || ifcFederation_->fields.draws.empty()) return {};
  const auto& session = *ifcFederation_;
  RadianceFieldSceneProviderSyncInput result{.available = true,
      .fieldCount = static_cast<uint32_t>(session.fields.draws.size()), .geometryRevision = session.generation,
      .displayName = "Site radiance fields"};
  for (const auto& [key, binding] : session.fields.bindings) {
    if (session.fields.graph.isNodeEffectivelyVisible(binding.node))
      IncludeNeuralCaptureBounds(result.bounds, session.active.neuralCaptures.at(key));
  }
  return result;
}

void RendererFrontend::appendNeuralCaptureTelemetry(nlohmann::json& json) const {
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site) return;
  const auto& session = *ifcFederation_;
  const auto& layers = session.active.workspace.site->layers;
  const auto rms = [](const util::NeuralCaptureResidualTotals& totals) {
    nlohmann::json result{{"count", totals.count}};
    if (totals.horizontalRmsMetres) result["horizontalMetres"] = *totals.horizontalRmsMetres;
    if (totals.verticalRmsMetres) result["verticalMetres"] = *totals.verticalRmsMetres;
    return result;
  };
  nlohmann::json captures = nlohmann::json::array();
  for (size_t index = 0; index < layers.size(); ++index) {
    const auto& layer = layers[index];
    if (!layer.neuralCapture) continue;
    const auto& capture = *layer.neuralCapture;
    const bool tiled = capture.representation == util::NeuralCaptureRepresentation::GaussianTiles;
    nlohmann::json row{{"key", layer.key}, {"name", layer.name},
        {"kind", tiled ? "gaussianTiles" :
            capture.representation == util::NeuralCaptureRepresentation::GaussianSplats ? "gaussianSplats" : "nerf"},
        {"visible", capture.visible}, {"renderable", session.siteSplatAssets.contains(layer.key) ||
            session.fields.bindings.contains(layer.key) ||
            (tiled && session.gaussianTileStream && session.gaussianTileStream->hasCoverage(layer.key))},
        {"sourceOrigin", capture.sourceOrigin}, {"projectFromRebasedSource", layer.projectFromSource},
        {"splatCount", 0}, {"cameraCount", capture.cameras.size()}, {"exclusionRegions", nlohmann::json::array()}};
    for (const auto& region : capture.exclusionRegions)
      row["exclusionRegions"].push_back({{"boundsMinMetres", region.boundsMinMetres},
          {"boundsMaxMetres", region.boundsMaxMetres}});
    if (!session.active.siteLayerDiagnostics[index].empty())
      row["diagnostic"] = session.active.siteLayerDiagnostics[index];
    if (const auto it = session.active.neuralCaptures.find(layer.key); it != session.active.neuralCaptures.end()) {
      const auto& placed = it->second;
      row["splatCount"] = placed.splats ? placed.splats->splatCount() : 0;
      row["relightable"] = placed.splats && placed.splats->hasRelightableMaterials();
      if (placed.radianceField) {
        const auto& file = *placed.radianceField;
        const auto world = ApplyRadiancePreviewPose(layer, placed.previewPose) * placed.registeredWorldFromTraining;
        row["radianceField"] = {{"modelVersion", 1}, {"grid", file.dimensions}, {"shDegree", file.shDegree},
            {"worldFromTraining", std::vector(glm::value_ptr(world), glm::value_ptr(world) + 16)},
            {"payloadBytes", file.samples.size() * sizeof(float)}};
      }
      if (placed.gaussianTiles && session.gaussianTileStream)
        row["stream"] = session.gaussianTileStream->telemetry(layer.key);
      row["scaleMetresPerUnit"] = placed.fit->scaleMetresPerUnit;
      row["fitRms"] = rms(placed.fit->fit);
      row["checkRms"] = rms(placed.fit->check);
      row["heightDiagnostic"] = placed.fit->verticalDiagnostic;
      row["geometryDiagnostic"] = placed.fit->geometryDiagnostic;
      if (placed.projectBounds)
        row["projectBounds"] = {{"min", (*placed.projectBounds)[0]}, {"max", (*placed.projectBounds)[1]}};
    }
    captures.push_back(std::move(row));
  }
  if (!captures.empty()) {
    auto& telemetry = json["neuralCaptures"];
    telemetry["layers"] = std::move(captures);
    if (subs_.radianceFieldPass) telemetry["gpuBytes"] = subs_.radianceFieldPass->allocationBytes();
    if (neuralCaptureCamera_ && !session.neuralCameraLayer.empty())
      telemetry["camera"] = {{"layer", session.neuralCameraLayer}, {"name", session.neuralCameraName}};
  }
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

void RendererFrontend::locateIfcSiteMapFromViewport(glm::dvec3 project, uint32_t objectIndex,
                                                   std::string_view terrainLayerKey) {
  if (!ifcFederation_ || !ifcFederation_->active.workspace.site) return;
  auto& document = ifcFederation_->active;
  auto& site = *document.workspace.site;
  if (!site.mapSelection && !hasVisibleIfcTerrain() &&
      !std::ranges::any_of(site.layers, [](const auto& layer) { return layer.map.has_value(); })) return;
  // The terrain picker calls again with its original double-precision hit.
  if (objectIndex != UINT32_MAX && subs_.bimManager) {
    const auto metadata = subs_.bimManager->metadataForObject(objectIndex);
    if (metadata && !IfcTerrainLayerKey(metadata->sourceId).empty()) return;
  }
  const auto en = util::SiteCoordinates(site.frame, SitePointFrom(project));
  // The map follows an existing 3D pick. Keep its exact location for readouts.
  site.mapSelection = SelectMapLocation(document, {en[0], en[1]}, 0.0);
  site.mapSelection->terrainLayerKey = terrainLayerKey;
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
  const auto visible = [&](const glm::dvec3& position) {
    const glm::vec3 worldPosition(position);
    return !boxClipPlanesClip(worldPosition, boxClip) &&
        (!sectionPlane || glm::dot(glm::vec3(*sectionPlane), worldPosition) + sectionPlane->w >= 0.0f);
  };
  const auto hit = raster && ray ? geometry::PickTerrainSurface(raster->grid(),
      glm::make_mat4(layer.projectFromSource.data()), ray->origin, ray->direction, visible) : std::nullopt;
  if (!hit) {
    selectBimObject(objectIndex);
    if (subs_.guiManager) subs_.guiManager->setStatusMessage("No valid source terrain sample under this pick.");
    return true;
  }
  selectBimObject(objectIndex, glm::vec3(hit->projectPosition));
  const auto project = SitePointFrom(hit->projectPosition);
  ifcFederation_->terrainPick = ui::IfcTerrainPickUiState{.key = layer.key, .name = layer.name,
      .projectMetres = project, .siteMetres = util::SiteCoordinates(site.frame, project),
      .rawElevation = hit->elevation, .heightVerified = HasQualifiedTerrainHeight(site.frame, layer)};
  locateIfcSiteMapFromViewport(hit->projectPosition, UINT32_MAX, key);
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

void RendererFrontend::retireIfcSiteMapPreview() {
  if (!ifcFederation_) return;
  auto& session = *ifcFederation_;
  if (session.mapDescriptor)
    ImGui_ImplVulkan_RemoveTexture(std::exchange(session.mapDescriptor, VK_NULL_HANDLE));
  session.mapTexture = {};
  session.mapTextureLease.reset();
  session.previewAtlas.reset();
  session.mapFormat = VK_FORMAT_UNDEFINED;
  session.mapPreviewError.clear();
}

void RendererFrontend::refreshIfcSiteMapDrapeViews() {
  if (!ifcFederation_ || !ifcFederation_->drapeLease || !subs_.sceneManager) return;
  auto& session = *ifcFederation_;
  auto& scene = *subs_.sceneManager;
  const auto revisions = [&] {
    return std::tuple{scene.generationEpoch(), scene.materialResourceRevision(),
                      scene.materialTextureDescriptorRevision()};
  };
  if (session.drapeRevisions == revisions()) return;
  try {
    subs_.frameSyncManager->waitForAllFrames();
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    scene.setSiteMapTextureViews(session.drapeViews);
    session.mapDrapeError.clear();
  } catch (const std::exception& error) {
    session.mapDrapeError = error.what();
  }
  session.drapeRevisions = revisions();
}

void RendererFrontend::stopIfcFederation(bool duringShutdown) {
  if (!ifcFederation_) return;
  ifcFederation_->stop.request_stop();
  ifcFederation_->sectionSurvey.stop.request_stop();
  ifcFederation_->sectionGeology.stop.request_stop();
  if (ifcFederation_->pending.valid()) ifcFederation_->pending.wait();
  if (!duringShutdown && (ifcFederation_->mapDescriptor || ifcFederation_->drapeLease))
    subs_.frameSyncManager->waitForAllFrames();
  if (!duringShutdown && ifcFederation_->drapeLease) {
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    subs_.sceneManager->setSiteMapTextureViews({});
  }
  retireIfcSiteMapPreview();
  ifcFederation_.reset();
  neuralCaptureCamera_.reset();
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

  const auto currentSurveySection = [&](const ui::IfcSiteSectionLocate& location) {
    refreshSection();
    RefreshSiteSectionSurvey(session.active, session.sectionProfile, session.sectionSurvey);
    if (!session.sectionProfile.display || session.sectionProfile.display->revision != location.revision ||
        !session.sectionSurvey.result || session.sectionSurvey.revision != location.surveyRevision)
      throw std::runtime_error("The section or registered survey changed. Use the current survey section.");
    return session.sectionSurvey.result;
  };

  const auto locateSection = [&](const ui::IfcSiteSectionLocate& location) {
    if (location.surveySampleIndex) {
      const auto result = currentSurveySection(location);
      const auto found = std::ranges::lower_bound(result->observations, *location.surveySampleIndex, {},
                                                 &util::SurveySectionObservation::sampleIndex);
      if (found == result->observations.end() || found->sampleIndex != *location.surveySampleIndex)
        throw std::runtime_error("The selected survey point is outside the current section corridor.");
      const glm::vec3 world(SitePointTo(found->projectMetres));
      if (!std::isfinite(world.x) || !std::isfinite(world.y) || !std::isfinite(world.z))
        throw std::runtime_error("The selected survey point exceeds the viewport coordinate range.");
      if (beginViewportNavigation()) {
        subs_.cameraController->setSelectionPivotOverride({.center = world, .radius = 1.f, .valid = true});
        subs_.cameraController->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
        refreshCameraData();
        gui.setStatusMessage({});
      }
      return;
    }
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
      if (!object && location.snapToTerrain) height = *ground;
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
    if (revealSitePoint(world) && !object) gui.setStatusMessage({});
    session.sectionProbe = std::move(probe);
  };

  const auto locateMap = [&](const ui::IfcSiteMapLocate& location) {
    auto& site = session.active.workspace.site;
    if (!site) throw std::runtime_error("Set the site frame first.");
    const auto& en = location.eastNorthMetres;
    if (!std::isfinite(location.toleranceMetres) || location.toleranceMetres < 0.0)
      throw std::runtime_error("The site map pick tolerance is invalid.");
    (void)util::ProjectCoordinates(site->frame, {en[0], en[1], site->frame.originMetres[2]});
    auto selection = SelectMapLocation(session.active, en, std::min(location.toleranceMetres, 20.0));
    const auto pick = ReadSiteMapSelection(session.active, selection);
    const auto& [east, north] = selection.eastNorthMetres;
    const auto project = pick.projectMetres ? *pick.projectMetres :
        util::ProjectCoordinates(site->frame, {east, north, site->frame.originMetres[2]});
    if (revealSitePoint(SitePointTo(project))) gui.setStatusMessage({});
    site->mapSelection = std::move(selection);
    session.mapPick = pick;
    session.mapPickSelection = site->mapSelection;
    session.mapPickGeneration = session.generation;
  };

  const auto install = [&](std::optional<BimManager::PreparedScene>& scene, bool keepVisibility,
                           const SiteMapAtlas* atlas = nullptr,
                           std::array<std::vector<std::byte>, 2>* drapePixels = nullptr) {
    finishEditGestures();
    if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
    if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
      throw std::runtime_error("Could not retire the previous IFC scene's GPU work.");
    std::shared_ptr<const gpu::AllocationManager::TextureAllocationLease> drapeLease;
    auto& sceneManager = *subs_.sceneManager;
    std::vector<scene::SceneManager::SiteMapTextureView> drapeViews;
    if (atlas && drapePixels && (!(*drapePixels)[0].empty() || !(*drapePixels)[1].empty())) {
      std::array<VkImageView, 2> views{};
      auto batch = svc_.allocationManager.beginTextureAllocationBatch();
      for (size_t role = 0; role < views.size(); ++role) {
        auto& bytes = (*drapePixels)[role];
        if (bytes.empty()) continue;
        material::TextureImageData image{.format = VK_FORMAT_R8G8B8A8_SRGB, .authoredMipChain = true};
        image.mips.push_back({atlas->width, atlas->height, std::move(bytes)});
        const auto texture = svc_.allocationManager.createTextureFromImageData(
            "IFC site map drape", image, svc_.ctx.deviceWrapper->asyncComputeSharingFamilies());
        views[role] = texture.imageView;
      }
      drapeLease = batch.commit();
      for (size_t role = 0; role < views.size(); ++role) {
        if (!views[role]) continue;
        const auto& anchor = SiteMapTerrainAnchorTexture(
            role == 0 ? util::SiteTerrainRole::Ground : util::SiteTerrainRole::Surface);
        const auto source = sceneManager.loadMaterialTextureSourceFromBytes(
            anchor.name, anchor.encodedBytes, true, anchor.samplerIndex, false);
        const auto index = source.runtimeResource();
        const auto* resource = sceneManager.materialTextureResource(index);
        if (!resource || !resource->allocationIdentity)
          throw std::runtime_error("Could not bind the IFC terrain drape.");
        drapeViews.push_back({index, resource->allocationIdentity, views[role]});
      }
    }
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
      if (session.drapeLease || drapeLease) sceneManager.setSiteMapTextureViews(drapeViews);
    } catch (...) {
      subs_.bimManager.swap(candidate);
      publishDescriptors(subs_.bimManager.get());
      syncSceneProviders();
      throw;
    }
    session.drapeLease = std::move(drapeLease);
    session.drapeViews = std::move(drapeViews);
    session.drapeRevisions = {sceneManager.generationEpoch(), sceneManager.materialResourceRevision(),
                              sceneManager.materialTextureDescriptorRevision()};
    session.mapDrapeError.clear();
    const auto previousVisibility = bimViewpointVisibility_;
    setBimViewpointVisibility(keepVisibility ? previousVisibility.get() : nullptr);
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
  };

  const auto stageNeuralExclusions = [&](const FederationDocument& document) {
    CaptureExclusionMap exclusions;
    if (!document.workspace.site) return exclusions;
    const auto& site = *document.workspace.site;
    for (const auto& layer : site.layers) {
      if (!layer.neuralCapture || layer.neuralCapture->exclusionRegions.empty()) continue;
      const auto loaded = document.neuralCaptures.find(layer.key);
      if (loaded == document.neuralCaptures.end() ||
          (!loaded->second.splats && !loaded->second.gaussianTiles && !loaded->second.radianceField) ||
          util::SiteNeuralCaptureHeightStatus(site.frame, layer) != util::NeuralCaptureHeightStatus::Compatible)
        continue;
      exclusions.emplace(layer.key, NeuralCaptureGpuExclusionRegions::prepare(
          svc_.allocationManager, svc_.ctx.deviceWrapper->device(), layer.neuralCapture->exclusionRegions,
          CaptureExclusionsFor(session.neuralExclusions, layer.key)));
    }
    return exclusions;
  };

  const auto stageSiteSplats = [&](const FederationDocument& document, const CaptureExclusionMap& exclusions) {
    decltype(session.siteSplatAssets) assets;
    std::vector<GaussianSplatLayerDraw> draws;
    if (document.workspace.site) {
      for (const auto& layer : document.workspace.site->layers) {
        const auto loaded = document.neuralCaptures.find(layer.key);
        if (loaded == document.neuralCaptures.end()) continue;
        const auto& placed = loaded->second;
        if (!placed.splats || !placed.projectBounds ||
            util::SiteNeuralCaptureHeightStatus(document.workspace.site->frame, layer) !=
                util::NeuralCaptureHeightStatus::Compatible)
          continue;
        ensureGaussianSplatPass();
        const auto old = session.siteSplatAssets.find(layer.key);
        auto generation = old != session.siteSplatAssets.end() && old->second.source == placed.splats
            ? old->second.generation : subs_.gaussianSplatPass->prepareAsset(placed.splats);
        if (layer.neuralCapture->visible)
          draws.push_back({.generation = generation, .world = placed.worldFromRebasedSource,
              .exclusions = CaptureExclusionsFor(exclusions, layer.key)});
        assets.emplace(layer.key, IfcFederationSession::ResidentSplats{placed.splats, std::move(generation)});
      }
    }
    return std::pair(std::move(assets), std::move(draws));
  };

  const auto stageRadianceFields = [&](const FederationDocument& document, const CaptureExclusionMap& exclusions) {
    IfcFederationSession::RadianceFieldGraph fields;
    if (!document.workspace.site) return fields;
    const auto& site = *document.workspace.site;
    for (const auto& layer : site.layers) {
      const auto loaded = document.neuralCaptures.find(layer.key);
      if (loaded == document.neuralCaptures.end() || !loaded->second.radianceField ||
          util::SiteNeuralCaptureHeightStatus(site.frame, layer) != util::NeuralCaptureHeightStatus::Compatible)
        continue;
      const auto& placed = loaded->second;
      ensureRadianceFieldPass();
      const auto old = session.fields.bindings.find(layer.key);
      auto generation = old != session.fields.bindings.end() && old->second.source == placed.radianceField
          ? old->second.generation : subs_.radianceFieldPass->prepareAsset(placed.radianceField);
      const auto node = fields.graph.createNode(placed.previewPose, 0, false, scene::SceneGraph::kInvalidNode, layer.name);
      fields.graph.setVisible(node, layer.neuralCapture->visible);
      fields.bindings.emplace(layer.key,
          IfcFederationSession::RadianceFieldGraph::Binding{placed.radianceField, std::move(generation), node});
    }
    fields.graph.updateWorldTransforms();
    for (const auto& layer : site.layers) {
      const auto binding = fields.bindings.find(layer.key);
      if (binding == fields.bindings.end()) continue;
      const auto node = binding->second.node;
      const auto pose = fields.graph.getNode(node)->worldTransform;
      const auto world = ApplyRadiancePreviewPose(layer, pose) *
          document.neuralCaptures.at(layer.key).registeredWorldFromTraining;
      RadianceFieldLayerDraw draw{binding->second.generation, world, CaptureExclusionsFor(exclusions, layer.key)};
      subs_.radianceFieldPass->validatePlacement(draw);
      if (fields.graph.isNodeEffectivelyVisible(node)) fields.draws.push_back(std::move(draw));
    }
    return fields;
  };

  const auto exitNeuralCamera = [&] {
    if (neuralCaptureCamera_ && subs_.temporalManager)
      subs_.temporalManager->reset("returned to the editor camera");
    neuralCaptureCamera_.reset();
    session.neuralCameraLayer.clear();
    session.neuralCameraName.clear();
  };

  const auto currentCaptureView = [&]() -> std::optional<util::IfcFederationCaptureView> {
    if (!neuralCaptureCamera_) return std::nullopt;
    return util::IfcFederationCaptureView{session.neuralCameraLayer, session.neuralCameraName};
  };

  const auto previewNeuralCamera = [&](const util::IfcFederationCaptureView& preview) {
    if (!session.active.workspace.site) return false;
    const auto& site = *session.active.workspace.site;
    const auto layer = std::ranges::find(site.layers, preview.layerKey, &util::SiteLayer::key);
    const auto loaded = session.active.neuralCaptures.find(preview.layerKey);
    if (layer == site.layers.end() || !layer->neuralCapture || !layer->neuralCapture->visible ||
        loaded == session.active.neuralCaptures.end() || !loaded->second.projectBounds ||
        util::SiteNeuralCaptureHeightStatus(site.frame, *layer) != util::NeuralCaptureHeightStatus::Compatible)
      return false;
    const auto& cameras = layer->neuralCapture->cameras;
    const auto camera = std::ranges::find(cameras, preview.cameraId, &util::SiteNeuralCaptureCamera::id);
    if (camera == cameras.end()) return false;

    auto cameraToProject = ProjectFromNeuralLocal(*layer, glm::make_mat4(camera->sourceFromCamera.data()));
    if (const auto field = session.fields.bindings.find(layer->key); field != session.fields.bindings.end()) {
      const auto pose = session.fields.graph.getNode(field->second.node)->worldTransform;
      cameraToProject = ApplyRadiancePreviewPose(*layer, pose) * cameraToProject;
    }
    // Capture cameras use right/down/forward. Normalize after applying the survey scale.
    glm::dmat4 rendererFromCamera(1);
    rendererFromCamera[0] = glm::dvec4(glm::normalize(glm::dvec3(cameraToProject[0])), 0);
    rendererFromCamera[1] = glm::dvec4(-glm::normalize(glm::dvec3(cameraToProject[1])), 0);
    rendererFromCamera[2] = glm::dvec4(-glm::normalize(glm::dvec3(cameraToProject[2])), 0);
    rendererFromCamera[3] = cameraToProject[3];
    const robotics::SensorCameraSettings lens{.width = 1, .height = 1,
        .fx = camera->fx / camera->width, .fy = camera->fy / camera->height,
        .cx = camera->cx / camera->width, .cy = camera->cy / camera->height,
        .nearMeters = 0.02, .farMeters = 10000.0};
    auto calibrated = calibratedRenderCamera(lens, rendererFromCamera);
    const bool changed = !neuralCaptureCamera_ || calibrated.view != neuralCaptureCamera_->view ||
        calibrated.projection != neuralCaptureCamera_->projection;
    neuralCaptureCamera_ = std::move(calibrated);
    session.neuralCameraLayer = preview.layerKey;
    session.neuralCameraName = preview.cameraId;
    if (changed && subs_.temporalManager) subs_.temporalManager->reset("neural capture camera selected");
    return true;
  };

  bool handlingEarthworks = false;
  try {
    if (request && request->documentGeneration == session.generation && session.pending.valid() &&
        (request->command == Command::Cancel ||
         (request->command == Command::CancelEarthworks && EarthworksOperation(session.preparing)))) {
      session.stop.request_stop();
    }
    if (session.pending.valid() && session.pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
      handlingEarthworks = EarthworksOperation(session.preparing);
      // An atomic export can already be published when cancellation arrives.
      // Use its actual outcome in that case.
      if (session.stop.stop_requested() && session.preparing != Command::ExportEarthworks) {
        session.pending = {};
        if (handlingEarthworks) session.earthworksDiagnostic = "Cut-and-fill comparison cancelled.";
        else session.diagnostic = "IFC source operation cancelled.";
      } else {
        auto candidate = session.pending.get();
        const bool opening = session.preparing == Command::Open || ifcFederationWorkspaceKey().empty();
        const auto captureView = opening
            ? std::exchange(candidate.document.workspace.captureView, std::nullopt) : currentCaptureView();
        std::optional<ui::IfcTerrainPickUiState> terrainPick;
        if (candidate.replaceGeometry && !opening) {
          candidate.document.workspace.selection = CaptureSelection(session.active, subs_.bimManager.get(), selectedBimObjectIndex_);
          // Terrain picks are live state. Retain the hit while its source and coordinates still match.
          if (session.terrainPick && subs_.bimManager &&
              CanRetainTerrainPick(session.active, candidate.document, session.terrainPick->key)) {
            const auto selected = subs_.bimManager->metadataForObject(selectedBimObjectIndex_);
            if (selected && IfcTerrainLayerKey(selected->sourceId) == session.terrainPick->key)
              terrainPick = session.terrainPick;
          }
        }
        // A viewport click can arrive while an overlay is being rebuilt.
        // Keep that location in the new snapshot and drop a removed feature's identity.
        if (!opening && candidate.document.workspace.site && session.active.workspace.site) {
          auto& site = *candidate.document.workspace.site;
          const auto& before = *session.active.workspace.site;
          if (util::NormalizeSiteReference(site.frame.horizontalReference) ==
              util::NormalizeSiteReference(before.frame.horizontalReference)) {
            site.mapSelection = before.mapSelection;
            ClearMissingMapPickLayers(site);
          }
        }
        const bool entering = ifcFederationWorkspaceKey().empty();
        if (entering) updateReviewRecovery(true);
        auto exclusions = stageNeuralExclusions(candidate.document);
        auto [splatAssets, splatDraws] = stageSiteSplats(candidate.document, exclusions);
        auto fields = stageRadianceFields(candidate.document, exclusions);
        const bool exclusionsChanged = exclusions != session.neuralExclusions;
        const bool splatDrawsChanged = !std::ranges::equal(splatDraws, session.siteSplatDraws,
            [](const auto& a, const auto& b) { return a.generation == b.generation && a.world == b.world; });
        const bool fieldsChanged = !std::ranges::equal(fields.draws, session.fields.draws,
            [](const auto& a, const auto& b) {
              return a.generation == b.generation && a.worldFromTraining == b.worldFromTraining;
            });
        if (candidate.replaceGeometry)
          install(candidate.scene, !opening, candidate.document.terrainDrapeAtlas.get(), &candidate.drapePixels);
        if (opening || session.preparing == Command::ImportSurvey || session.preparing == Command::OpenSurvey) {
          session.surveyUndo.clear();
          session.surveyRedo.clear();
        } else if (session.preparing == Command::UndoSurvey) {
          session.surveyRedo.push(std::move(session.active.survey));
          session.surveyUndo.pop();
        } else if (session.preparing == Command::RedoSurvey) {
          session.surveyUndo.push(std::move(session.active.survey));
          session.surveyRedo.pop();
        } else if (session.preparing == Command::FitSurvey || session.preparing == Command::SetSurveyPose ||
                   session.preparing == Command::SetSurveyVisibility || session.preparing == Command::RemoveSurvey) {
          session.surveyUndo.push(std::move(session.active.survey));
          session.surveyRedo.clear();
        }
        if (candidate.document.earthworks && !HasCurrentEarthworksInputs(candidate.document)) {
          candidate.document.earthworks.reset();
          session.earthworksDiagnostic = "A ground registration or the site frame changed. Run the comparison again.";
          session.earthworksError = false;
        } else if (opening) {
          session.earthworksDiagnostic.clear();
          session.earthworksError = false;
        }
        if (session.active.earthworks != candidate.document.earthworks) ++session.earthworksRevision;
        session.active = std::move(candidate.document);
        if (opening) {
          restoreBimTakeoff(session.active.workspace.takeoff);
          restoreBimCoordination(session.active.workspace.coordinationChecks);
        }
        session.siteSplatAssets = std::move(splatAssets);
        session.neuralExclusions = std::move(exclusions);
        session.siteSplatDraws = std::move(splatDraws);
        session.fields = std::move(fields);
        if (opening) exitNeuralCamera();
        if ((splatDrawsChanged || fieldsChanged || exclusionsChanged) && subs_.temporalManager)
          subs_.temporalManager->reset("neural site capture compositing changed");
        if (opening && candidate.replaceGeometry && subs_.bimManager) resetCameraForActiveScene();
        if (entering) {
          reviewProject_.reset();
          reviewInspection_.reset();
          restoreConstructionSchedule(std::nullopt);
        }
        ++session.generation;
        if (candidate.replaceGeometry && subs_.bimManager) {
          if (terrainPick) {
            const auto objects = subs_.bimManager->objectIndicesForSourceId(IfcTerrainSourceId(terrainPick->key));
            if (!objects.empty()) {
              selectBimObject(objects.front(), glm::vec3(SitePointTo(terrainPick->projectMetres)));
              session.terrainPick = std::move(terrainPick);
            }
          } else if (const auto object = ResolveSelection(session.active, *subs_.bimManager)) {
            selectBimObject(*object);
          }
        }
        switch (session.preparing) {
        case Command::Reload: session.diagnostic = "Reloaded IFC source."; break;
        case Command::SetSiteFrame: session.diagnostic = "Applied site frame."; break;
        case Command::SetSiteLayerHeightConversion: session.diagnostic = "Updated site layer height conversion."; break;
        case Command::AddSiteLayer: session.diagnostic = "Registered site layer."; break;
        case Command::RegisterNeuralCapture: session.diagnostic = "Registered neural capture."; break;
        case Command::SetNeuralCaptureVisibility: session.diagnostic = "Updated neural capture visibility."; break;
        case Command::SetNeuralCaptureExclusionRegions: session.diagnostic = "Updated capture exclusion regions."; break;
        case Command::SetRadianceFieldPlacement: session.diagnostic = "Applied radiance field preview placement."; break;
        case Command::RemoveSiteLayer: session.diagnostic = "Removed site layer reference."; break;
        case Command::ExportTerrainSamples: session.diagnostic = "Exported terrain samples."; break;
        case Command::ExportSiteSectionObservations: session.diagnostic = "Exported survey section observations."; break;
        case Command::AnalyzeEarthworks:
          session.earthworksDiagnostic = "Computed cut and fill from the original ground samples."; break;
        case Command::ExportEarthworks:
          session.earthworksDiagnostic = "Saved the cut-and-fill report."; break;
        case Command::ImportSurvey: session.diagnostic = "Loaded the original XYZ samples. Enter a pose or fit landmarks."; break;
        case Command::OpenSurvey: session.diagnostic = "Opened the registration for the recorded survey and IFC revision."; break;
        case Command::FitSurvey: session.diagnostic = "Applied the fitted rigid survey pose."; break;
        case Command::SetSurveyPose: session.diagnostic = "Applied the supplied rigid survey pose."; break;
        case Command::UndoSurvey: session.diagnostic = "Undid the survey registration edit."; break;
        case Command::RedoSurvey: session.diagnostic = "Restored the survey registration edit."; break;
        case Command::RemoveSurvey: session.diagnostic = "Removed the measured survey."; break;
        case Command::AnalyzeSurveyDeviation:
          session.diagnostic = "Compared registered survey points with the bound IFC surfaces."; break;
        case Command::SetSurveyDeviationDisplay:
          session.diagnostic = "Updated the survey evidence display."; break;
        case Command::ExportSurveyDeviation:
          session.diagnostic = "Saved the survey deviation report."; break;
        default: session.diagnostic = "Updated IFC workspace."; break;
        }
        if (captureView) {
          try {
            if (!previewNeuralCamera(*captureView)) {
              exitNeuralCamera();
              session.diagnostic += " The capture camera is unavailable. Showing the editor camera.";
            }
          } catch (const std::exception& error) {
            exitNeuralCamera();
            session.diagnostic += std::string(" The capture camera is unavailable. ") + error.what();
          }
        }
      }
    }

    if (request && request->documentGeneration == session.generation &&
        request->command != Command::Cancel && request->command != Command::CancelEarthworks) {
      handlingEarthworks = EarthworksOperation(request->command);
      if (session.pending.valid() || modelLoadPending())
        throw std::runtime_error("Finish the current model operation first.");
      session.error = false;
      session.diagnostic.clear();
      if (handlingEarthworks) {
        session.earthworksError = false;
        session.earthworksDiagnostic.clear();
        if (request->command == Command::ExportEarthworks &&
            (!session.active.earthworks || request->earthworksRevision != session.earthworksRevision))
          throw std::runtime_error("Use the current cut-and-fill comparison to export a report.");
      }
      switch (request->command) {
      case Command::Close: {
        if (!ifcFederationWorkspaceKey().empty()) {
          std::optional<BimManager::PreparedScene> empty;
          install(empty, false);
          if (session.active.earthworks) ++session.earthworksRevision;
          session.active = {};
          restoreBimTakeoff(std::nullopt);
          restoreBimCoordination({});
          session.siteSplatAssets.clear();
          session.neuralExclusions.clear();
          session.siteSplatDraws.clear();
          session.fields = {};
          exitNeuralCamera();
          resetCameraForActiveScene();
          session.earthworksDiagnostic.clear();
          session.earthworksError = false;
          session.surveyUndo.clear();
          session.surveyRedo.clear();
          beginReviewRecoveryContext({});
          ++session.generation;
        }
        session.diagnostic = "Closed IFC workspace.";
        break;
      }
      case Command::FrameNeuralCapture: {
        const auto it = session.active.neuralCaptures.find(request->sourceKey);
        if (it == session.active.neuralCaptures.end() || !it->second.projectBounds || !session.active.workspace.site)
          throw std::runtime_error("Choose a placed neural capture with a verified height reference.");
        const auto& site = *session.active.workspace.site;
        const auto& layer = site.layers[SiteLayerPosition(site, request->sourceKey)];
        if (util::SiteNeuralCaptureHeightStatus(site.frame, layer) != util::NeuralCaptureHeightStatus::Compatible)
          throw std::runtime_error("Choose a placed neural capture with a verified height reference.");
        if (!beginViewportNavigation(/*allowNeuralPreview=*/true)) break;
        exitNeuralCamera();
        const auto& [low, high] = *it->second.projectBounds;
        const auto center = (SitePointTo(low) + SitePointTo(high)) * 0.5;
        const auto radius = (std::max)(0.1, glm::length(SitePointTo(high) - SitePointTo(low)) * 0.5);
        auto& camera = *subs_.cameraController;
        if (it->second.gaussianTiles)
          camera.resetCameraForBounds({glm::vec3(SitePointTo(low)), glm::vec3(SitePointTo(high)), true}, false);
        camera.setSelectionPivotOverride(
            {.center = glm::vec3(center), .radius = static_cast<float>(radius), .valid = true});
        camera.frameNodeOrScene(scene::SceneGraph::kInvalidNode);
        refreshCameraData();
        gui.setStatusMessage({});
        break;
      }
      case Command::RetryGaussianTiles:
        if (session.gaussianTileStream) session.gaussianTileStream->retryFailed(request->sourceKey);
        break;
      case Command::PreviewNeuralCamera: {
        if (!previewNeuralCamera({request->sourceKey, request->name}))
          throw std::runtime_error("Choose a calibrated camera on a visible capture with a verified height reference.");
        break;
      }
      case Command::ExitNeuralCamera:
        exitNeuralCamera();
        break;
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
        proposed.captureView = currentCaptureView();
        if (bimTakeoffRecord_) proposed.takeoff = *bimTakeoffRecord_;
        else proposed.takeoff.reset();
        proposed.coordinationChecks = *coordinationChecks_;
        auto path = request->path.empty() ? session.active.path :
            fs::absolute(util::pathFromUtf8(request->path)).lexically_normal();
        util::SaveIfcFederationWorkspace(path, proposed);
        savedBimTakeoff_ = bimTakeoffRecord_;
        bimTakeoffDirty_ = false;
        coordinationDirty_ = false;
        proposed.captureView.reset();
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
      case Command::ExportSiteSectionObservations: {
        if (!request->siteSectionLocate) throw std::runtime_error("Open a survey section before exporting observations.");
        const auto result = currentSurveySection(*request->siteSectionLocate);
        const auto path = util::pathFromUtf8(request->path);
        session.stop = std::stop_source{};
        session.preparing = request->command;
        session.affectedSource.clear();
        session.pending = std::async(std::launch::async, [document = session.active, result, path,
            matchedOnly = request->sectionSurveyMatchedOnly, stop = session.stop.get_token()]() mutable {
          const auto& site = *document.workspace.site;
          const auto& section = *site.section;
          const auto& layer = site.layers[SiteLayerPosition(site, section.terrainLayerKey)];
          util::SaveSurveySectionCsv(path, *result, site.frame, section, layer, document.survey->sourceKey,
                                    matchedOnly, stop);
          return PreparedFederation{.document = std::move(document), .replaceGeometry = false};
        });
        break;
      }
      case Command::LocateSiteMap:
        if (!request->siteMapLocate) throw std::runtime_error("Select a location in the site map.");
        locateMap(*request->siteMapLocate);
        break;
      case Command::SaveSurvey: {
        auto& survey = session.active.survey;
        if (!survey || !SurveyBindingValid(session.active, *survey))
          throw std::runtime_error("Register the survey against the active IFC source before saving.");
        auto path = request->path.empty() ? survey->path :
            fs::absolute(util::pathFromUtf8(request->path)).lexically_normal();
        util::SaveSurveyRegistration(path, survey->registration);
        survey->path = std::move(path);
        ++session.generation;
        session.diagnostic = "Saved the survey registration.";
        break;
      }
      case Command::LocateSurveySample: {
        const auto& survey = session.active.survey;
        if (!survey || !SurveyVisible(session.active) || request->surveySampleIndex >= survey->cloud->samples.size())
          throw std::runtime_error("Choose a sample from a visible registered survey.");
        const auto& sample = survey->cloud->samples[request->surveySampleIndex];
        const auto& registration = survey->registration;
        auto center = SitePointTo(util::SurveyProjectPoint(registration, sample.xyz));
        float radius = 1.f;
        if (request->surveyDeviationPair) {
          const auto& result = session.active.deviation.result;
          if (!result) throw std::runtime_error("Run the survey comparison before framing its evidence.");
          const auto& evidence = result->samples.at(request->surveySampleIndex);
          if (evidence.match) {
            const auto surface = SitePointTo(evidence.match->surfaceMetres);
            const auto other = evidence.competingMatch ? SitePointTo(evidence.competingMatch->surfaceMetres) : surface;
            const auto lower = glm::min(center, glm::min(surface, other));
            const auto upper = glm::max(center, glm::max(surface, other));
            center = (lower + upper) * 0.5;
            radius = static_cast<float>(std::max(0.15, glm::length(upper - lower)));
          }
        }
        if (beginViewportNavigation()) {
          subs_.cameraController->setSelectionPivotOverride({.center = glm::vec3(center), .radius = radius, .valid = true});
          subs_.cameraController->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
          refreshCameraData();
          gui.setStatusMessage({});
        }
        break;
      }
      default: {
        std::optional<SurveyDocument> surveyHistory;
        if (request->command == Command::UndoSurvey || request->command == Command::RedoSurvey) {
          const auto& history = request->command == Command::UndoSurvey ? session.surveyUndo : session.surveyRedo;
          if (history.empty()) throw std::runtime_error("No survey edit is available to restore.");
          surveyHistory = history.top();
          if (surveyHistory && session.active.survey && !session.active.survey->path.empty())
            surveyHistory->path = session.active.survey->path;
        }
        session.stop = std::stop_source{};
        session.preparing = request->command;
        session.affectedSource = request->sourceKey;
        session.pending = std::async(std::launch::async,
            [document = session.active, input = *request, history = std::move(surveyHistory),
             lods = svc_.config.geometryLodErrorPixels > 0.0f, stop = session.stop.get_token()]() mutable {
              return PrepareFederation(std::move(document), input, lods, stop, std::move(history));
            });
        break;
      }
      }
    }
  } catch (const std::exception& error) {
    if (handlingEarthworks) {
      const bool cancelled = dynamic_cast<const util::ModelImportCancelled*>(&error) != nullptr;
      session.earthworksError = !cancelled;
      session.earthworksDiagnostic = cancelled ? "Cut-and-fill export cancelled." : error.what();
      if (!cancelled) gui.setStatusMessage("Cut and fill: " + session.earthworksDiagnostic);
    } else {
      session.error = true;
      session.diagnostic = error.what();
      gui.setStatusMessage("IFC Sources: " + session.diagnostic);
    }
  }

  const auto& atlas = session.active.mapAtlas;
  const VkFormat previewFormat = svc_.swapChainManager.needsShaderSrgbEncoding()
      ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
  if (session.previewAtlas != atlas || (atlas && session.mapFormat != previewFormat) ||
      (session.mapDescriptor && !svc_.allocationManager.textureImageMatches(session.mapTexture))) {
    if (session.mapDescriptor) subs_.frameSyncManager->waitForAllFrames();
    retireIfcSiteMapPreview();
    session.previewAtlas = atlas;
    session.mapFormat = previewFormat;
    if (atlas) {
      VkDescriptorSet descriptor{};
      try {
        auto batch = svc_.allocationManager.beginTextureAllocationBatch();
        auto texture = svc_.allocationManager.createTextureFromRgbaPixels("IFC site map",
            std::as_bytes(std::span(atlas->rgba)), atlas->width, atlas->height, previewFormat);
        descriptor = ImGui_ImplVulkan_AddTexture(texture.imageView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!descriptor) throw std::runtime_error("Could not allocate a map preview descriptor.");
        session.mapTextureLease = batch.commit();
        session.mapTexture = std::move(texture);
        session.mapDescriptor = descriptor;
      } catch (const std::exception& error) {
        if (descriptor) ImGui_ImplVulkan_RemoveTexture(descriptor);
        session.mapPreviewError = error.what();
      }
    }
  }

  ui::IfcSourcesUiState state{.documentGeneration = session.generation,
      .workspacePath = util::pathToUtf8(session.active.path), .busy = session.pending.valid(),
      .diagnostic = session.diagnostic, .diagnosticIsError = session.error};
  state.survey.canUndo = !session.surveyUndo.empty();
  state.survey.canRedo = !session.surveyRedo.empty();
  state.survey.deviationBusy = state.busy && (session.preparing == Command::AnalyzeSurveyDeviation ||
      session.preparing == Command::SetSurveyDeviationDisplay || session.preparing == Command::ExportSurveyDeviation);
  if (const auto& active = session.active.survey) {
    auto& survey = state.survey;
    survey.cloud = active->cloud;
    survey.registration = active->registration;
    survey.fit = active->fit;
    survey.sourceKey = active->sourceKey;
    survey.registrationPath = util::pathToUtf8(active->path);
    survey.bindingValid = SurveyBindingValid(session.active, *active);
    survey.displayedSamples = active->displayedSamples;
    if (survey.bindingValid) {
      survey.deviation = session.active.deviation.result;
      survey.deviationDisplay = session.active.deviation.display;
      survey.deviationOccurrence = session.active.deviation.occurrence;
      survey.deviationDisplayedPoints = session.active.deviation.displayedPoints;
    }
    if (!survey.bindingValid)
      survey.bindingDiagnostic = "The selected IFC revision, placement or units have changed.";
    if (const auto picked = pickedSource();
        picked && session.active.workspace.sources[*picked].key == active->sourceKey && survey.bindingValid)
      survey.pickedTargetProjectMetres = SitePointFrom(glm::dvec3(selectionNavigationAnchor_.point));
  }
  const auto& activeSite = session.active.workspace.site;
  // Capture camera lists can be large. Share them between frames while the
  // document revision stays the same, including when a map pick moves.
  if (session.siteUiGeneration != session.generation ||
      (activeSite && session.siteUiSnapshot && activeSite->mapSelection != session.siteUiSnapshot->mapSelection)) {
    session.siteUiSnapshot = activeSite ? std::make_shared<const util::SiteWorkspace>(*activeSite) : nullptr;
    session.siteUiGeneration = session.generation;
  }
  state.site = session.siteUiSnapshot;
  state.siteLayerDiagnostics = session.active.siteLayerDiagnostics;
  for (const auto& [key, capture] : session.active.neuralCaptures) {
    const bool placedTiles = capture.gaussianTiles && activeSite &&
        util::SiteNeuralCaptureHeightStatus(activeSite->frame, activeSite->layers[SiteLayerPosition(*activeSite, key)]) ==
            util::NeuralCaptureHeightStatus::Compatible;
    state.neuralCaptures.push_back({.key = key, .fit = capture.fit,
        .canFrame = session.siteSplatAssets.contains(key) || session.fields.bindings.contains(key) || placedTiles,
        .radianceField = bool(capture.radianceField),
        .relightable = capture.splats && capture.splats->hasRelightableMaterials(),
        .tileStatus = placedTiles && session.gaussianTileStream ? session.gaussianTileStream->status(key) : std::string{}});
  }
  state.neuralCameraLayer = session.neuralCameraLayer;
  state.neuralCameraName = session.neuralCameraName;
  if ((!session.siteSplatDraws.empty() || !session.fields.draws.empty() ||
       (activeSite && std::ranges::any_of(activeSite->layers, [](const auto& layer) {
        return layer.neuralCapture && layer.neuralCapture->visible &&
            layer.neuralCapture->representation == util::NeuralCaptureRepresentation::GaussianTiles;
      }))) && subs_.activeTechnique &&
      subs_.activeTechnique->id() != RenderTechniqueId::ForwardRaster &&
      subs_.activeTechnique->id() != RenderTechniqueId::DeferredRaster)
    state.neuralRenderDiagnostic = "Choose Forward or Deferred raster to display the neural site layers.";
  refreshSection();
  state.siteSectionProfile = session.sectionProfile.display;
  state.siteSectionProbe = session.sectionProbe;
  RefreshSiteSectionSurvey(session.active, session.sectionProfile, session.sectionSurvey);
  state.siteSectionSurvey = session.sectionSurvey.result;
  state.siteSectionSurveyRevision = session.sectionSurvey.revision;
  state.siteSectionSurveyBusy = session.sectionSurvey.key && !session.sectionSurvey.result &&
      session.sectionSurvey.pending.valid();
  state.siteSectionSurveyDiagnostic = session.sectionSurvey.diagnostic;
  RefreshSiteSectionGeology(session.active, session.generation, session.sectionGeology);
  state.siteSectionGeology = session.sectionGeology.result;
  state.siteSectionGeologyBusy = session.sectionGeology.key && session.sectionGeology.pending.valid();
  state.siteSectionGeologyDiagnostic = session.sectionGeology.diagnostic;
  state.earthworksRevision = session.earthworksRevision;
  state.earthworksBusy = state.busy && EarthworksOperation(session.preparing);
  state.earthworksDiagnostic = session.earthworksDiagnostic;
  state.earthworksDiagnosticIsError = session.earthworksError;
  if (const auto& analysis = session.active.earthworks) {
    state.earthworks = {analysis, &analysis->result};
    state.earthworksExistingLayerKey = analysis->existing.layer.key;
    state.earthworksProposedLayerKey = analysis->proposed.layer.key;
  }
  if (state.site) {
    auto& map = state.siteMap;
    map.textureId = reinterpret_cast<uint64_t>(session.mapDescriptor);
    if (atlas) map.boundsMetres = atlas->boundsMetres;
    map.diagnostic = session.active.mapDiagnostic.empty() ? session.mapPreviewError : session.active.mapDiagnostic;
    if (map.diagnostic.empty()) map.diagnostic = session.mapDrapeError;
    if (map.diagnostic.empty() && session.active.regionalPreviewSuppressed)
      map.diagnostic = "Regional geology overlays exceed the Site Map rasterization budget. Showing the ordinary layers.";
    if (session.mapPickGeneration != session.generation || session.mapPickSelection != state.site->mapSelection) {
      session.mapPickSelection = state.site->mapSelection;
      session.mapPick = session.mapPickSelection
          ? std::optional{ReadSiteMapSelection(session.active, *session.mapPickSelection)} : std::nullopt;
      session.mapPickGeneration = session.generation;
    }
    map.pick = session.mapPick;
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
      if (layer.kind == util::SiteLayerKind::Geology) {
        const auto data = session.active.geologyLayers.find(layer.key);
        state.siteSectionGeologyLayers.push_back({layer.key,
            data != session.active.geologyLayers.end() ? data->second : nullptr, state.siteLayerDiagnostics[index]});
      }
      if (layer.map) {
        const auto& loaded = session.active.mapLayers[index];
        auto diagnostic = state.siteLayerDiagnostics[index];
        if (diagnostic.empty() && session.active.regionalPreviewSuppressed && layer.map->regionalGeology &&
            layer.map->visible && layer.map->opacity > 0 && loaded.vector && loaded.vector->bounds)
          diagnostic = "Omitted from this map preview.";
        map.layers.push_back({.key = layer.key, .name = layer.name,
            .diagnostic = std::move(diagnostic), .kind = layer.kind, .settings = *layer.map,
            .available = bool(loaded.image || loaded.vector),
            .featureCount = loaded.vector ? loaded.vector->features.size() : 0});
      }
      if (layer.kind != util::SiteLayerKind::Terrain) continue;
      const auto& raster = session.active.terrainRasters[index];
      ui::IfcTerrainLayerUiState row{.key = layer.key,
          .status = !layer.terrain ? "Raster window not configured" : !raster ? "Unavailable" :
              !layer.terrain->visible ? "Hidden" : "Loaded",
          .diagnostic = session.active.siteLayerDiagnostics[index]};
      if (raster) {
        if (EarthworksRasterAvailable(session.active, index)) {
          auto& candidate = state.earthworksTerrainLayers.emplace_back();
          candidate.key = layer.key;
          for (const auto& point : TerrainOutline(layer, *raster))
            GrowMapBounds(candidate.eastNorthBoundsMetres, point);
        }
        if (layer.terrain->visible) {
          const auto outline = TerrainOutline(layer, *raster);
          map.terrainOutlines.push_back(outline);
          if (!atlas) for (const auto& point : outline) GrowMapBounds(map.boundsMetres, point);
        }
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
