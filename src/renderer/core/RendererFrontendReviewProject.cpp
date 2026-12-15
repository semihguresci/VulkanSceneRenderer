#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/MeasurementPlanarArea.h"
#include "Container/renderer/bim/ViewportMeasurementAngle.h"
#include "Container/renderer/bim/ViewportMeasurementCircle.h"
#include "Container/renderer/bim/ViewportMeasurementUnits.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/utility/BcfViewpoint.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewHandoff.h"
#include "Container/utility/ReviewProject.h"
#include "Container/utility/ReviewProjectRecovery.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <future>
#include <limits>
#include <nlohmann/json.hpp>
#include <ranges>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

using container::util::ReviewProjectSource;
using SourceKind = util::ReviewProjectSourceKind;
using InspectionStatus = util::ReviewProjectSourceStatus;
using UiStatus = ui::ReviewProjectSourceStatus;
using MeasurementKind = util::ReviewMeasurementKind;
using MeasurementStatus = util::ReviewMeasurementStatus;

std::string LowerExtension(const std::filesystem::path& path) {
  auto extension = util::pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return extension;
}

util::InspectionSurveyObservation ReadRegisteredInspectionSurvey(const std::filesystem::path& path) {
  if (LowerExtension(path) != ".json" || !std::filesystem::is_regular_file(path))
    throw std::runtime_error("Choose an existing registered survey observation in JSON format.");
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  const auto size = input.tellg();
  if (!input || size <= 0 || size > 64 * 1024)
    throw std::runtime_error("The survey observation must be readable and at most 64 KiB.");
  std::string bytes(static_cast<size_t>(size), '\0');
  input.seekg(0);
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      input.peek() != std::char_traits<char>::eof())
    throw std::runtime_error("The survey observation could not be read completely.");

  using Json = nlohmann::json;
  std::array<std::set<std::string>, 4> keys;
  const auto document = Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth < 0 || static_cast<size_t>(depth + 1) >= keys.size())
      throw std::runtime_error("Unexpected nesting in the survey observation.");
    if (event == Json::parse_event_t::object_start) keys[depth + 1].clear();
    if (event == Json::parse_event_t::key && !keys[depth].insert(value.get<std::string>()).second)
      throw std::runtime_error("The survey observation contains a duplicate field.");
    return true;
  });
  if (!document.is_object() || document.size() != 8 ||
      document.at("format") != "container.registered-survey-observation" || document.at("version") != 1)
    throw std::runtime_error("The survey observation must use the documented version 1 format.");

  const auto text = [&](const char* field) -> std::string {
    auto value = document.at(field).get<std::string>();
    if (value.empty() || value.size() > 512 || value.find_first_not_of(" ") == std::string::npos ||
        std::ranges::any_of(value, [](unsigned char c) { return c < 32 || c == 127; }))
      throw std::runtime_error(std::string("Invalid survey ") + field + ".");
    return value;
  };

  using Unit = util::InspectionUnit;
  constexpr std::array units{
      std::pair{"m", Unit::Meters}, std::pair{"cm", Unit::Centimeters}, std::pair{"mm", Unit::Millimeters},
      std::pair{"m2", Unit::SquareMeters}, std::pair{"cm2", Unit::SquareCentimeters},
      std::pair{"mm2", Unit::SquareMillimeters}, std::pair{"m3", Unit::CubicMeters},
      std::pair{"cm3", Unit::CubicCentimeters}, std::pair{"mm3", Unit::CubicMillimeters},
      std::pair{"deg", Unit::Degrees}, std::pair{"rad", Unit::Radians}};
  const auto unitToken = text("unit");
  const auto unit = std::ranges::find_if(units, [&](const auto& pair) { return pair.first == unitToken; });
  const double value = document.at("value").get<double>();
  if (unit == units.end() || value < 0.0 || !util::CanonicalInspectionValue(value, unit->second))
    throw std::runtime_error("Choose a finite survey value and a supported physical unit.");

  const auto& revision = document.at("datasetRevision");
  if (!revision.is_object() || revision.size() != 2 || !revision.at("byteSize").is_number_unsigned())
    throw std::runtime_error("The survey dataset revision needs a SHA-256 and byte count.");
  auto digest = revision.at("sha256").get<std::string>();
  const auto byteSize = revision.at("byteSize").get<uint64_t>();
  if (digest.size() != 64 || byteSize == 0 || !std::ranges::all_of(digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    throw std::runtime_error("The survey dataset revision needs a lowercase SHA-256 and positive byte count.");
  auto manifest = util::FingerprintContent({reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()});
  return {.value = value, .unit = unit->second, .verified = document.at("verified").get<bool>(),
          .provenance = {.origin = util::InspectionObservationOrigin::RegisteredSurvey,
             .sources = {{std::string(util::kInspectionSurveyDatasetSourceKey), {std::move(digest), byteSize}},
                         {std::string(util::kInspectionSurveyObservationSourceKey), std::move(manifest)}},
             .reference = text("reference"), .registration = text("registration")}};
}

bool IsProjectSourceFormat(SourceKind kind, const std::filesystem::path& path) {
  const auto extension = LowerExtension(path);
  return kind == SourceKind::PrimaryGltf ? extension == ".gltf" || extension == ".glb"
                                         : extension == ".ifc" || extension == ".bim";
}

bool RepresentableAsFloat(double value) {
  return std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max();
}

std::string SourceLabel(const ReviewProjectSource& source) {
  return util::pathToUtf8(source.path.filename());
}

UiStatus UiSourceStatus(InspectionStatus status) {
  switch (status) {
    case InspectionStatus::Identical: return UiStatus::Pending;
    case InspectionStatus::Missing: return UiStatus::Missing;
    case InspectionStatus::Changed: return UiStatus::Changed;
    case InspectionStatus::Unreadable: return UiStatus::Failed;
  }
  return UiStatus::Failed;
}

std::string_view StatusLabel(UiStatus status) {
  switch (status) {
    case UiStatus::Ready: return "ready";
    case UiStatus::Missing: return "missing";
    case UiStatus::Changed: return "changed";
    case UiStatus::Unsupported: return "unsupported";
    case UiStatus::Failed: return "failed";
    case UiStatus::Pending: return "pending";
  }
  return "failed";
}

std::optional<uint32_t> AuthoredIndex(int32_t index) {
  return index < 0 ? std::nullopt : std::optional{static_cast<uint32_t>(index)};
}

std::optional<uint32_t> AuthoredNode(const scene::SceneGraph& graph, const scene::SceneNode& node) {
  const auto* owner = graph.getNode(node.meshOwnerGraphNode);
  return AuthoredIndex(owner ? owner->sourceNodeIndex : node.sourceNodeIndex);
}

bool HasSavedGltfScene(const ReviewProjectSource& source, const geometry::GltfLoadResult& gltf) {
  return !source.gltfScene || *source.gltfScene < std::max(size_t{1}, gltf.gltfModel.scenes.size());
}

bool IsMeshQuantity(MeasurementKind kind) {
  return kind == MeasurementKind::SurfaceArea || kind == MeasurementKind::SolidVolume ||
         kind == MeasurementKind::RegionArea || kind == MeasurementKind::RegionVolume;
}

void SetGltfInventory(ReviewProjectSource& source, const geometry::GltfSourceInventory& inventory) {
  source.fingerprint = inventory.primary;
  source.dependencies.clear();
  source.dependencies.reserve(inventory.dependencies.size());
  for (const auto& dependency : inventory.dependencies)
    source.dependencies.push_back({dependency.relativePath, dependency.fingerprint});
}

void ClearViewSelection(ui::ViewpointSnapshotState& view) {
  view.selectedMeshNode = scene::SceneGraph::kInvalidNode;
  view.selectedBimObjectIndex = std::numeric_limits<uint32_t>::max();
  view.selectedBimGuid.clear();
  view.selectedBimSourceId.clear();
  view.selectedBimType.clear();
  view.additionalBimSelections.clear();
}

glm::dvec3 MeasurementPosition(const util::ReviewMeasurementPoint& point) {
  return {point[0], point[1], point[2]};
}

template<size_t N>
std::array<glm::dvec3, N> MeasurementCorners(const std::array<util::ReviewMeasurementPoint, N>& points) {
  std::array<glm::dvec3, N> corners;
  std::ranges::transform(points, corners.begin(), MeasurementPosition);
  return corners;
}

bool IsSameMeasurementFace(const std::optional<util::ReviewMeasurementAnchorSource>& first,
                           const std::optional<util::ReviewMeasurementAnchorSource>& second) {
  return first && second && first->object == second->object && first->triangle == second->triangle &&
      first->ifcSourceElement == second->ifcSourceElement && first->localFace == second->localFace;
}

bool RecalculateMeasurement(util::ReviewMeasurement& measurement,
                            std::span<const util::ReviewMeasurementAnchor> anchors) {
  const bool planar = measurement.kind == MeasurementKind::PlanarArea;
  const bool circle = measurement.kind == MeasurementKind::Circle;
  if (planar || circle || measurement.kind == MeasurementKind::TwoPoint || measurement.kind == MeasurementKind::Chained) {
    std::vector<glm::dvec3> positions;
    std::vector<MeasurementPointUnits> units;
    positions.reserve(anchors.size());
    units.reserve(anchors.size());
    for (const auto& anchor : anchors) {
      positions.push_back(MeasurementPosition(anchor.worldPosition));
      units.push_back({anchor.fromGeometry, anchor.metersPerRendererUnit});
    }
    using Calibration = util::ReviewMeasurementCalibrationStatus;
    const auto sceneScale = measurement.calibrationStatus == Calibration::Known
        ? measurement.metersPerRendererUnit : std::nullopt;
    const auto declaredScale = measurement.calibrationStatus == Calibration::Declared
        ? measurement.metersPerRendererUnit : std::nullopt;
    const auto scale = ResolveMeasurementScale(units, sceneScale, declaredScale);
    using CanonicalUnit = util::ReviewMeasurementCanonicalUnit;
    if (!scale.metersPerRendererUnit &&
        (measurement.canonicalUnit == CanonicalUnit::Meters || measurement.canonicalUnit == CanonicalUnit::SquareMeters))
      return false;
    const double scaleFactor = scale.metersPerRendererUnit.value_or(1.0);
    if (circle) {
      if (!measurement.circle) return false;
      const auto mode = measurement.circle->mode;
      const bool closed = mode == util::ReviewMeasurementCircleMode::ClosedBoundary;
      if (closed && !util::HasClosedReviewMeasurementBoundary(anchors)) return false;
      const auto input = closed ? MeasurementCircleInput::ClosedBoundary : MeasurementCircleInput::RimPoints;
      const auto fit = FitViewportMeasurementCircle(positions, input);
      const double diameter = 2.0 * (fit.radius * scaleFactor);
      if (!fit.valid() || !std::isfinite(diameter) || diameter <= 0.0) return false;
      measurement.circle = util::ReviewMeasurementCircle{
          .mode = mode, .center = {fit.center.x, fit.center.y, fit.center.z},
          .axis = {fit.axis.x, fit.axis.y, fit.axis.z}, .radius = fit.radius, .radialRms = fit.radialRms,
          .radialMaximum = fit.radialMaximum, .planarityMaximum = fit.planarityMaximum,
          .radialTolerance = fit.radialTolerance, .planarityTolerance = fit.planarityTolerance,
          .coverageDegrees = fit.coverageDegrees, .sampleCount = static_cast<uint32_t>(fit.sampleCount)};
      measurement.canonicalValue = diameter;
      measurement.canonicalUnit = scale.metersPerRendererUnit ? CanonicalUnit::Meters : CanonicalUnit::RendererUnits;
    } else if (planar) {
      size_t start = 0;
      std::vector<std::span<const glm::dvec3>> loops;
      loops.reserve(measurement.loopVertexCounts.size());
      for (const auto count : measurement.loopVertexCounts) {
        if (count < 3 || count > positions.size() - start) return false;
        loops.push_back(std::span<const glm::dvec3>{positions}.subspan(start, count));
        start += count;
      }
      if (loops.empty() || start != positions.size()) return false;
      const auto area = CalculateMeasurementPlanarArea(loops, static_cast<MeasurementAreaPlane>(measurement.plane));
      const double canonicalArea = area.area * scaleFactor * scaleFactor;
      if (area.error != PlanarAreaError::None || !std::isfinite(canonicalArea)) return false;
      measurement.canonicalValue = canonicalArea;
      measurement.canonicalUnit = scale.metersPerRendererUnit ? CanonicalUnit::SquareMeters
                                                            : CanonicalUnit::SquareRendererUnits;
    } else {
      const auto length = MeasureViewportRuler(positions, scaleFactor);
      if (!length) return false;
      measurement.canonicalValue = length->total.distance;
      measurement.horizontalDistance = length->total.horizontalDistance;
      measurement.elevationDelta = length->total.elevationDelta;
      measurement.canonicalUnit = scale.metersPerRendererUnit ? CanonicalUnit::Meters : CanonicalUnit::RendererUnits;
    }
    measurement.metersPerRendererUnit = scale.metersPerRendererUnit;
    switch (scale.status) {
      case MeasurementUnitStatus::Known: measurement.calibrationStatus = Calibration::Known; break;
      case MeasurementUnitStatus::Declared: measurement.calibrationStatus = Calibration::Declared; break;
      case MeasurementUnitStatus::Unknown: measurement.calibrationStatus = Calibration::Unknown; break;
      case MeasurementUnitStatus::Incompatible: measurement.calibrationStatus = Calibration::Incompatible; break;
    }
    return true;
  }

  std::optional<ViewportMeasurementAngle> angle;
  if (measurement.kind == MeasurementKind::PointAngle && anchors.size() == 3) {
    angle = MeasureViewportPointAngle(MeasurementPosition(anchors[0].worldPosition),
                                      MeasurementPosition(anchors[1].worldPosition),
                                      MeasurementPosition(anchors[2].worldPosition));
  } else if (measurement.kind == MeasurementKind::EdgeAngle && anchors.size() == 2) {
    if (anchors[0].worldEdge && anchors[1].worldEdge)
      angle = MeasureViewportEdgeAngle(MeasurementCorners(*anchors[0].worldEdge), MeasurementCorners(*anchors[1].worldEdge));
  } else if (measurement.kind == MeasurementKind::FaceAngle && anchors.size() == 2) {
    if (anchors[0].worldFace && anchors[1].worldFace)
      angle = MeasureViewportFaceAngle(MeasurementCorners(*anchors[0].worldFace), MeasurementCorners(*anchors[1].worldFace));
  }
  if (!angle) return false;
  measurement.canonicalValue = angle->radians;
  return true;
}

bool MeasurementExportAliases(const std::filesystem::path& output, const std::filesystem::path& source) {
  if (source.empty()) return false;
  std::error_code error;
  return output == std::filesystem::absolute(source).lexically_normal() ||
         std::filesystem::equivalent(output, source, error);
}

} // namespace

struct RendererFrontend::PreparedReviewProjectSource {
  ReviewProjectSource source;
  std::optional<geometry::GltfLoadResult> gltf;
  std::optional<BimManager::PreparedScene> bim;
};

struct RendererFrontend::ReviewProjectSession {
  std::filesystem::path path;
  // Relinks and edits may change project in memory. Only manual Open and Save
  // establish which exact file the user can collect, never a recovery snapshot.
  std::optional<util::ContentFingerprint> savedRevision;
  util::ReviewProject project;
  std::vector<ui::ReviewProjectSourceRow> rows;
  std::optional<ui::ReviewProjectRelinkUiState> relink;
  std::optional<PreparedReviewProjectSource> candidate;
  std::string diagnostic;
  bool unresolvedSelection{false};
  bool recoveryFailed{false};
  std::vector<std::string> unavailableAnnotations;

  [[nodiscard]] std::vector<std::string> unresolvedReferences() const {
    auto references = unavailableAnnotations;
    if (unresolvedSelection && project.selection)
      references.push_back("Saved selection · " + project.selection->sourceKey +
                           " · original object or revision unavailable");
    return references;
  }

  void refreshAnnotations() {
    unavailableAnnotations.clear();
    for (const auto& annotation : project.annotationPaths) {
      std::error_code error;
      if (!std::filesystem::is_regular_file(annotation, error))
        unavailableAnnotations.push_back("Annotation file · " + util::pathToUtf8(annotation));
    }
  }
};

struct RendererFrontend::ReviewHandoffSession {
  using Request = ui::ReviewHandoffRequest;
  using Action = Request::Action;
  struct Result {
    std::shared_ptr<const util::ReviewHandoffPlan> preview;
    std::shared_ptr<const util::ReviewHandoffVerification> verification;
    std::string publishedProject;
  };
  std::filesystem::path project;
  std::optional<util::ContentFingerprint> revision;
  ui::ReviewHandoffUiState view;
  std::stop_source stop;
  std::shared_ptr<std::atomic<uint64_t>> copied;
  std::future<Result> job;

  ~ReviewHandoffSession() { stop.request_stop(); }

  void poll() {
    if (!job.valid()) return;
    view.copiedBytes = copied->load(std::memory_order_relaxed);
    if (job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const auto action = std::exchange(view.running, std::nullopt);
    view.stopping = false;
    ++view.generation;
    try {
      auto result = job.get();
      // Publication is final. A late cancellation must never tell the user
      // that an already published directory was removed or left uncommitted.
      if (!result.publishedProject.empty())
        view.publishedProject = std::move(result.publishedProject);
      else if (stop.stop_requested())
        view.diagnostic = "Operation cancelled.";
      else if (result.preview)
        view.preview = std::move(result.preview);
      else
        view.verification = std::move(result.verification);
    } catch (const std::exception& error) {
      view.diagnostic = stop.stop_requested() ? "Operation cancelled." : error.what();
      if (action == Action::Collect && !stop.stop_requested()) view.preview.reset();
    }
  }

  void start(const Request& request) {
    if (request.generation != view.generation || job.valid())
      throw std::runtime_error("The project changed. Preview the saved project again.");
    if (request.action != Action::Verify && !view.canPreview)
      throw std::runtime_error("Open or save a review project first.");
    if (request.action == Action::Collect &&
        (!view.preview || !view.preview->ready || request.includeMedia != view.preview->includeMedia ||
         view.preview->projectFingerprint != revision))
      throw std::runtime_error("Preview the saved project and resolve any required files before collecting.");
    if (request.action != Action::Preview && !request.directory.is_absolute())
      throw std::runtime_error("Enter an absolute folder path.");

    view.diagnostic.clear();
    view.copiedBytes = 0;
    if (request.action == Action::Verify) {
      view.verification.reset();
      view.verifiedDirectory = util::pathToUtf8(request.directory);
    } else {
      view.publishedProject.clear();
      if (request.action == Action::Preview) view.preview.reset();
    }
    copied = std::make_shared<std::atomic<uint64_t>>(0);
    stop = std::stop_source{};
    job = std::async(std::launch::async,
        [request, path = project, expected = revision, preview = view.preview,
         token = stop.get_token(), progress = copied]() -> Result {
          if (request.action == Action::Verify)
            return {.verification = std::make_shared<util::ReviewHandoffVerification>(
                util::VerifyReviewHandoff(request.directory, token))};
          if (request.action == Action::Preview) {
            auto plan = std::make_shared<util::ReviewHandoffPlan>(
                util::PreviewReviewHandoff(path, request.includeMedia, token, expected));
            if (plan->projectFingerprint != expected)
              throw std::runtime_error("The project file changed during preview. Reopen it before collecting.");
            return {.preview = std::move(plan)};
          }
          auto published = util::CollectReviewHandoff(*preview, request.directory, token,
              [&](uint64_t bytes, uint64_t) { progress->store(bytes, std::memory_order_relaxed); });
          return {.publishedProject = util::pathToUtf8(published)};
        });
    view.running = request.action;
  }

  void process(const ReviewProjectSession* document, const std::optional<Request>& request) {
    const auto* saved = document && !document->recoveryFailed && document->savedRevision ? document : nullptr;
    if (saved ? project != saved->path || revision != saved->savedRevision : revision.has_value()) {
      project = saved ? saved->path : std::filesystem::path{};
      revision = saved ? saved->savedRevision : std::nullopt;
      view.canPreview = saved != nullptr;
      view.preview.reset();
      view.publishedProject.clear();
      ++view.generation;
      if (job.valid() && view.running != Action::Verify) {
        stop.request_stop();
        view.stopping = true;
      }
    }
    if (request && request->action == Action::Cancel) {
      if (job.valid()) {
        stop.request_stop();
        view.stopping = true;
      } else {
        view = {.generation = view.generation + 1, .canPreview = view.canPreview};
      }
    }
    poll();
    if (request && request->action != Action::Cancel) {
      try { start(*request); }
      catch (const std::exception& error) { view.diagnostic = error.what(); }
    }
  }
};

struct RendererFrontend::ReviewInspectionSession {
  std::vector<util::InspectionCharacteristic> checks;
  std::map<uint32_t, util::ReviewInspectionEvidence> evidence;
  std::map<uint32_t, std::filesystem::path> surveyInputs;
  ui::ReviewInspectionEvidenceResults evidenceResults;
  ui::ReviewInspectionEvidenceScope evidenceScope{};
  std::array<uint32_t, 2> evidenceSelectedNodes{};
  bool evidenceSelectionBusy{};
  uint64_t documentGeneration{};
  uint32_t nextId{1};
  std::optional<uint32_t> focusId;
  std::string statusMessage;
  bool statusIsError{};
  bool uiDirty{true};
  bool evidenceDirty{true};
  bool publishedBusy{};
};

struct RendererFrontend::CapturedReviewProject {
  util::ReviewProject project;
  std::vector<ui::ReviewProjectSourceRow> rows;
  bool unresolvedSelection{};
};

RendererFrontend::PreparedReviewProjectSource RendererFrontend::prepareReviewProjectSource(
    const ReviewProjectSource& source, const std::filesystem::path& candidate) const {
  if (!IsProjectSourceFormat(source.kind, candidate))
    throw std::runtime_error("Choose an IFC or BIM file for BIM, or a glTF or GLB file for the primary source.");
  if (!std::isfinite(source.importScale) || source.importScale < 0.001 || source.importScale > 1000.0)
    throw std::runtime_error("The source import scale is outside the supported range.");
  const float scale = static_cast<float>(source.importScale);
  if (!std::ranges::all_of(source.placementTranslation, RepresentableAsFloat) ||
      (source.placementMatrix && !std::ranges::all_of(*source.placementMatrix, RepresentableAsFloat)))
    throw std::runtime_error("The source placement exceeds the renderer coordinate range.");

  PreparedReviewProjectSource prepared{.source = source};
  prepared.source.path = candidate;
  const auto path = util::pathToUtf8(candidate);
  if (source.kind == SourceKind::PrimaryGltf) {
    prepared.gltf = scene::SceneManager::prepareGltfModel(path, std::numeric_limits<uintmax_t>::max(),
        svc_.config.experimentalGltfLinkedAssets, false, svc_.config.experimentalGltfMaterials,
        svc_.ctx.deviceWrapper->opacityMicromapsEnabled());
    if (!prepared.gltf->sourceInventory)
      throw std::runtime_error("The loader could not verify the primary glTF source and its dependencies.");
    SetGltfInventory(prepared.source, *prepared.gltf->sourceInventory);
  } else {
    prepared.bim = BimManager::prepareScene(path, scale, {}, {}, {}, {},
        svc_.config.geometryLodErrorPixels > 0.0f, svc_.config.assetCacheDirectory);
    if (prepared.bim->sourceLayerFingerprints.size() != 1)
      throw std::runtime_error("The loader could not verify a single BIM source file.");
    prepared.source.fingerprint = prepared.bim->sourceLayerFingerprints.front();
    prepared.source.dependencies.clear();
  }
  if (util::InspectReviewProjectSource(prepared.source).status != InspectionStatus::Identical)
    throw std::runtime_error("The files on disk differ from the bytes prepared for this source.");
  return prepared;
}

ReviewProjectSource RendererFrontend::captureReviewProjectSource(bool bim) const {
  ReviewProjectSource source;
  source.key = bim ? "bim" : "primary";
  source.kind = bim ? SourceKind::BimModel : SourceKind::PrimaryGltf;
  if (bim) {
    if (const auto base = authoredSceneBaseBim()) return *base;
    const auto& manager = *subs_.bimManager;
    source.path = manager.loadedSourcePath();
    source.importScale = activeAuxiliaryImportScale_;
    const auto fingerprints = manager.modelSourceFingerprints();
    if (fingerprints.size() != 1 || !IsProjectSourceFormat(source.kind, source.path))
      throw std::runtime_error("Save Project needs a verified IFC or BIM source file.");
    source.fingerprint = fingerprints.front();
    const auto units = manager.modelUnitMetadata();
    if (units.hasMetersPerUnit && std::isfinite(units.metersPerUnit) && units.metersPerUnit > 0.0)
      source.metresPerSourceUnit = units.metersPerUnit;
    const auto translation = manager.rootTranslation();
    source.placementTranslation = {translation.x, translation.y, translation.z};
  } else {
    const auto& manager = *subs_.sceneManager;
    const auto* inventory = portableAuthoredMeshGraph_ == sceneGraph_.identity() ?
        manager.loadedPrimaryFileInventory() : manager.projectSourceInventory();
    if (!inventory)
      throw std::runtime_error("Export the edited glTF scene and open the saved asset before adding it to a project.");
    source.path = std::filesystem::absolute(manager.loadedPrimarySourcePath()).lexically_normal();
    source.importScale = activePrimaryImportScale_;
    source.metresPerSourceUnit = 1.0;
    source.gltfScene = static_cast<uint32_t>(manager.selectedScene());
    SetGltfInventory(source, *inventory);
    if (const auto* root = sceneGraph_.getNode(sceneState_.rootNode)) {
      auto& matrix = source.placementMatrix.emplace();
      for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
          matrix[4 * column + row] = root->localTransform[column][row];
    }
  }
  return source;
}

std::optional<util::ReviewProjectSelection> RendererFrontend::reviewMeasurementSourceIdentity(bool bim) const {
  const bool loaded = bim
      ? subs_.bimManager && subs_.bimManager->hasScene() && !activeAuxiliaryModelPath_.empty()
      : subs_.sceneManager && !activePrimaryModelPath_.empty() && !subs_.sceneManager->isDefaultTestSceneActive();
  if (!loaded) return std::nullopt;
  try {
    auto source = captureReviewProjectSource(bim);
    if (reviewProject_) {
      const auto recorded = std::ranges::find(reviewProject_->project.sources, source.kind, &ReviewProjectSource::kind);
      if (recorded == reviewProject_->project.sources.end()) return std::nullopt;
      const auto row = std::ranges::find(reviewProject_->rows, recorded->key, &ui::ReviewProjectSourceRow::key);
      if (row == reviewProject_->rows.end() || row->status != UiStatus::Ready)
        return std::nullopt;
      source.key = recorded->key;
    }
    return util::ReviewProjectSelection{.sourceKey = source.key, .fingerprint = util::ReviewProjectSourceRevision(source)};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

bool RendererFrontend::legacyReviewSceneSourceChanged(std::string_view key) const {
  if (!reviewProject_) return false;
  const auto row = std::ranges::find(reviewProject_->rows, key, &ui::ReviewProjectSourceRow::key);
  return row != reviewProject_->rows.end() && row->status == UiStatus::Changed;
}

std::optional<util::ReviewProjectSelection> RendererFrontend::currentConstructionScheduleSource() const {
  if (!subs_.bimManager || !subs_.bimManager->hasScene() || activeAuxiliaryModelPath_.empty()) return std::nullopt;
  try {
    const auto live = captureReviewProjectSource(true);
    auto key = live.key;
    if (reviewProject_) {
      const auto source = std::ranges::find(reviewProject_->project.sources, SourceKind::BimModel, &ReviewProjectSource::kind);
      if (source != reviewProject_->project.sources.end()) {
        const auto row = std::ranges::find(reviewProject_->rows, source->key, &ui::ReviewProjectSourceRow::key);
        if (row == reviewProject_->rows.end() || row->status != UiStatus::Ready) return std::nullopt;
        key = source->key;
      }
    }
    return util::ReviewProjectSelection{.sourceKey = std::move(key), .fingerprint = util::ReviewProjectSourceRevision(live)};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void RendererFrontend::revalidateReviewMeasurements(std::vector<util::ReviewMeasurement>& measurements,
                                                     bool forceMeshQuantities) const {
  if (measurements.empty()) return;
  const std::array liveSources{reviewMeasurementSourceIdentity(false), reviewMeasurementSourceIdentity(true)};
  auto sourceStatus = [&](const util::ReviewMeasurementAnchor& anchor, bool requiresSource) {
    if (!anchor.source)
      return requiresSource || anchor.fromGeometry ? MeasurementStatus::Unverified : MeasurementStatus::Verified;
    const auto& object = anchor.source->object;
    const bool bim = !object.gltfSourceNode.has_value();
    const auto& live = liveSources[bim];
    if (live && live->sourceKey == object.sourceKey)
      return live->fingerprint == object.fingerprint ? MeasurementStatus::Verified : MeasurementStatus::SourceChanged;
    if (reviewProject_) {
      const auto row = std::ranges::find(reviewProject_->rows, object.sourceKey, &ui::ReviewProjectSourceRow::key);
      if (row != reviewProject_->rows.end() && row->status == UiStatus::Changed)
        return MeasurementStatus::SourceChanged;
    }
    return MeasurementStatus::Unresolved;
  };

  for (auto& measurement : measurements) {
    auto status = MeasurementStatus::Verified;
    if (IsMeshQuantity(measurement.kind)) {
      // Mesh quantities resolve faces in batches against their full occurrence
      // topology. Until every reference agrees with a live source, retain the
      // previous geometry and quantity for review.
      const bool needsBox = measurement.kind == MeasurementKind::RegionArea ||
                            measurement.kind == MeasurementKind::RegionVolume;
      if (measurement.anchors.empty() || (needsBox && !measurement.regionBox)) {
        measurement.status = MeasurementStatus::Unverified;
        continue;
      }
      for (auto& anchor : measurement.anchors) {
        anchor.status = sourceStatus(anchor, true);
        status = std::max(status, anchor.status);
      }
      measurement.status = status == MeasurementStatus::Verified
          ? recalculateReviewMeshMeasurement(measurement, forceMeshQuantities) : status;
      continue;
    }
    auto observed = measurement.anchors;
    const bool circle = measurement.kind == MeasurementKind::Circle;
    const bool thickness = measurement.kind == MeasurementKind::Thickness;
    for (size_t i = 0; i < observed.size(); ++i) {
      auto& anchor = observed[i];
      anchor.status = sourceStatus(anchor, circle || thickness);
      if (anchor.source && anchor.status == MeasurementStatus::Verified)
        anchor.status = resolveMeasurementAnnotationAnchor(anchor, !anchor.source->object.gltfSourceNode);
      measurement.anchors[i].status = observed[i].status;
      status = std::max(status, observed[i].status);
    }
    if (status == MeasurementStatus::Verified) {
      // A partial observation leaves the previous result and positions intact.
      if (thickness) {
        using Calibration = util::ReviewMeasurementCalibrationStatus;
        using CanonicalUnit = util::ReviewMeasurementCanonicalUnit;
        const auto declaredScale = measurement.calibrationStatus == Calibration::Declared
            ? measurement.metersPerRendererUnit : std::nullopt;
        auto refreshed = measurement.thickness && observed.size() == 2
            ? probeReviewMeasurementThickness(observed[0], measurement.thickness->mode,
                                              measurement.thickness->direction, declaredScale)
            : std::nullopt;
        // The directional probe can slide on the same authored exit face as
        // pose changes. A different face is an unresolved binding.
        if (refreshed && refreshed->status == MeasurementStatus::Verified && refreshed->thickness &&
            refreshed->anchors.size() == 2 && IsSameMeasurementFace(observed[0].source, refreshed->anchors[0].source) &&
            IsSameMeasurementFace(observed[1].source, refreshed->anchors[1].source) &&
            (measurement.canonicalUnit != CanonicalUnit::Meters || refreshed->canonicalUnit == CanonicalUnit::Meters)) {
          measurement.anchors = std::move(refreshed->anchors);
          measurement.thickness = refreshed->thickness;
          measurement.canonicalValue = refreshed->canonicalValue;
          measurement.canonicalUnit = refreshed->canonicalUnit;
          measurement.calibrationStatus = refreshed->calibrationStatus;
          measurement.metersPerRendererUnit = refreshed->metersPerRendererUnit;
        } else {
          status = MeasurementStatus::Unresolved;
        }
      } else if (RecalculateMeasurement(measurement, observed))
        measurement.anchors = std::move(observed);
      else
        status = circle || (measurement.kind == MeasurementKind::PlanarArea && !measurement.loopVertexCounts.empty())
            ? MeasurementStatus::Unresolved : MeasurementStatus::Unverified;
    }
    measurement.status = status;
  }
}

void RendererFrontend::refreshReviewMeasurementObservations(bool forceMeshQuantities) {
  if (!subs_.guiManager || modelLoadPending()) return;
  auto& gui = *subs_.guiManager;
  const auto* bim = subs_.bimManager.get();
  const auto* primary = subs_.sceneManager.get();
  const auto* controller = subs_.sceneController.get();
  const std::array witness{
      gui.measurementAnnotationRevision(), sceneGraph_.identity(), sceneGraph_.revision(),
      primary ? primary->geometryRevision() : uint64_t{0},
      controller ? controller->objectDataRevision() : uint64_t{0},
      bim ? bim->geometryAssetId().value() : uint64_t{0},
      bim ? bim->objectDataRevision() : uint64_t{0}};
  if (!forceMeshQuantities && reviewMeasurementObservationWitness_ == witness) return;
  reviewMeasurementObservationWitness_ = witness;
  auto measurements = gui.measurementAnnotations();
  revalidateReviewMeasurements(measurements, forceMeshQuantities);
  gui.updateMeasurementAnnotationObservations(measurements);
  if (reviewInspection_) {
    reviewInspection_->uiDirty = true;
    reviewInspection_->evidenceDirty = true;
  }
}

void RendererFrontend::processSurfaceMeasurementAnnotation() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  const auto selected = gui.consumeSurfaceAnnotationSelectionRequest();
  const auto request = gui.consumeSurfaceAnnotationRequest();
  if (explodedAssemblyActive()) return;
  if (selected) {
    const auto* measurement = gui.measurementAnnotation(*selected);
    if (measurement && restoreReviewMeshSelection(*measurement)) {
      refreshSurfaceSelectionPresentation();
      gui.setStatusMessage("Loaded the saved source selection for editing.");
    } else {
      gui.setStatusMessage("Select replacement faces to re-anchor the annotation.");
    }
  }
  if (!request) return;
  try {
    if (modelLoadPending()) throw std::runtime_error("Finish the current model operation first.");
    auto measurement = captureReviewMeshMeasurement(request->kind, request->plane, request->declaredScale);
    if (!measurement)
      throw std::runtime_error("Select measurable faces from a supported source and check the quantity.");
    measurement->displayUnit = request->displayUnit;
    if (!gui.appendMeasurementAnnotation(std::move(*measurement), request->replaceId))
      throw std::runtime_error("The selected faces could not verify the replacement annotation.");
    gui.cancelSurfaceAnnotationRebind();
    reviewMeasurementObservationWitness_.reset();
  } catch (const std::exception& error) {
    gui.setStatusMessage("Measurement annotation: " + std::string(error.what()));
  }
}

bool RendererFrontend::restoreReviewMeshSelection(const util::ReviewMeasurement& measurement) {
  if (measurement.status != MeasurementStatus::Verified || !IsMeshQuantity(measurement.kind) ||
      measurement.anchors.empty() || modelLoadPending())
    return false;
  const std::array liveSources{reviewMeasurementSourceIdentity(false), reviewMeasurementSourceIdentity(true)};
  std::map<std::array<uint32_t, 3>, std::vector<uint32_t>> gltfDraws;
  for (const auto& anchor : measurement.anchors) {
    if (!anchor.source) return false;
    const auto& object = anchor.source->object;
    if (object.gltfSourceNode && object.gltfPrimitive)
      gltfDraws.try_emplace(std::array{*object.gltfSourceNode, *object.gltfPrimitive,
                                      object.gltfInstance.value_or(UINT32_MAX)});
  }
  if (!gltfDraws.empty()) {
    for (const auto index : sceneGraph_.renderableNodes()) {
      if (const auto key = measurementGltfDrawIdentity(index)) {
        if (const auto found = gltfDraws.find(*key); found != gltfDraws.end())
          found->second.push_back(index);
      }
    }
  }

  MeasurementRegionHits hits;
  for (const auto& anchor : measurement.anchors) {
    const auto& reference = *anchor.source;
    const auto& object = reference.object;
    const bool bim = !object.gltfSourceNode;
    const auto& live = liveSources[bim];
    if (!live || live->sourceKey != object.sourceKey || live->fingerprint != object.fingerprint)
      return false;

    std::optional<std::span<const uint32_t>> gltfCandidates;
    if (!bim) {
      if (!object.gltfPrimitive) return false;
      const auto key = std::array{*object.gltfSourceNode, *object.gltfPrimitive, object.gltfInstance.value_or(UINT32_MAX)};
      const auto found = gltfDraws.find(key);
      if (found == gltfDraws.end()) return false;
      gltfCandidates = found->second;
    }
    MeasurementSourceFace face;
    uint32_t draw{};
    if (resolveMeasurementFaceReference(reference, bim, face, draw, gltfCandidates) != MeasurementStatus::Verified)
      return false;
    const uint32_t occurrence = bim ? subs_.bimManager->measurementSurfaceOccurrenceForObject(draw)
                                    : subs_.sceneController->measurementSurfaceOccurrenceForNode(draw);
    if (occurrence == UINT32_MAX) return false;
    hits[{bim, occurrence}].push_back(face.sourceFirstIndex);
  }
  for (auto& [occurrence, faces] : hits) {
    std::ranges::sort(faces);
    faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
  }
  applyMeasurementRegionHits(std::move(hits), MeasurementSurfaceOperation::Replace);
  return true;
}

util::ReviewProject RendererFrontend::captureReviewTableSnapshot(const std::filesystem::path& output) const {
  if ((reviewProject_ && MeasurementExportAliases(output, reviewProject_->path)) ||
      MeasurementExportAliases(output, util::pathFromUtf8(activePrimaryModelPath_)) ||
      MeasurementExportAliases(output, util::pathFromUtf8(activeAuxiliaryModelPath_)))
    throw std::runtime_error("Choose a CSV destination separate from the project and model files.");

  auto snapshot = reviewProject_ ? reviewProject_->project : util::ReviewProject{};
  snapshot.measurements = subs_.guiManager->measurementAnnotations();
  if (reviewInspection_) snapshot.inspectionChecks = reviewInspection_->checks;
  if (subs_.sceneManager) {
    const auto& primary = *subs_.sceneManager;
    if (const auto* inventory = primary.loadedPrimaryFileInventory()) {
      // A merged scene cannot assign portable object IDs to its picks, but its
      // original glTF dependency files still need destination protection.
      ReviewProjectSource loaded{.path = std::filesystem::absolute(primary.loadedPrimarySourcePath())};
      SetGltfInventory(loaded, *inventory);
      snapshot.sources.push_back(std::move(loaded));
    }
  }
  revalidateReviewMeasurements(snapshot.measurements);
  return snapshot;
}

void RendererFrontend::exportReviewMeasurements(const std::filesystem::path& path) {
  const auto output = std::filesystem::absolute(path).lexically_normal();
  const auto snapshot = captureReviewTableSnapshot(output);
  if (snapshot.measurements.empty()) throw std::runtime_error("Finish a measurement before exporting a table.");
  util::SaveReviewMeasurementsCsv(output, snapshot);
  subs_.guiManager->setStatusMessage("Exported the measurement table.");
}

void RendererFrontend::validateAssemblyPartsExportPath(const std::filesystem::path& output) const {
  const auto check = [&](const std::filesystem::path& input) {
    if (MeasurementExportAliases(output, input))
      throw std::invalid_argument("Choose a CSV destination separate from the project and its source files.");
  };
  check(util::pathFromUtf8(activePrimaryModelPath_));
  check(util::pathFromUtf8(activeAuxiliaryModelPath_));
  if (reviewProject_) {
    check(reviewProject_->path);
    for (const auto& source : reviewProject_->project.sources) {
      check(source.path);
      for (const auto& dependency : source.dependencies) check(source.path.parent_path() / dependency.path);
    }
    for (const auto& annotation : reviewProject_->project.annotationPaths) check(annotation);
  }
  if (subs_.sceneManager) {
    const auto& primary = *subs_.sceneManager;
    if (const auto* inventory = primary.loadedPrimaryFileInventory()) {
      const auto path = std::filesystem::absolute(primary.loadedPrimarySourcePath());
      check(path);
      for (const auto& dependency : inventory->dependencies) check(path.parent_path() / dependency.relativePath);
    }
  }
}

void RendererFrontend::restoreReviewInspectionChecks(const util::ReviewProject& project) {
  auto incoming = std::make_shared<ReviewInspectionSession>();
  incoming->documentGeneration = reviewInspection_ ? reviewInspection_->documentGeneration + 1 : 1;
  incoming->checks = project.inspectionChecks;
  for (const auto& link : project.inspectionEvidence)
    incoming->evidence.emplace(link.measurementId, link);
  for (const auto& check : incoming->checks)
    if (check.id < UINT32_MAX) incoming->nextId = std::max(incoming->nextId, check.id + 1);
  reviewInspection_ = std::move(incoming);
  if (subs_.guiManager)
    subs_.guiManager->setReviewInspectionUiState({.documentGeneration = reviewInspection_->documentGeneration});
}

bool RendererFrontend::hasReviewInspectionChecks() const {
  return reviewInspection_ && !reviewInspection_->checks.empty();
}

void RendererFrontend::reserveReviewInspectionMeasurementIds() {
  if (!subs_.guiManager) return;
  uint32_t largest{};
  if (reviewInspection_)
    for (const auto& check : reviewInspection_->checks)
      largest = std::max(largest, check.measurementId.value_or(0));
  if (reviewInspection_ && !reviewInspection_->evidence.empty())
    largest = std::max(largest, reviewInspection_->evidence.rbegin()->first);
  subs_.guiManager->reserveMeasurementAnnotationIdsThrough(largest);
}

void RendererFrontend::applyReviewInspectionRequest(const ui::ReviewInspectionRequest& request) {
  using Command = ui::ReviewInspectionCommand;
  if (!reviewInspection_) reviewInspection_ = std::make_shared<ReviewInspectionSession>();
  auto& sheet = *reviewInspection_;
  sheet.statusIsError = false;
  sheet.uiDirty = true;
  sheet.evidenceDirty = true;
  if (modelLoadPending()) throw std::runtime_error("Finish the current model operation first.");
  if (reviewProject_ && reviewProject_->recoveryFailed)
    throw std::runtime_error("Reopen the review project before changing or exporting its inspection sheet.");

  if (request.command == Command::ExportCsv) {
    if (sheet.checks.empty()) throw std::runtime_error("Add a characteristic before exporting.");
    if (request.path.empty()) throw std::runtime_error("Choose an inspection CSV destination.");
    const auto output = std::filesystem::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    for (const auto& [id, input] : sheet.surveyInputs) {
      if (MeasurementExportAliases(output, input))
        throw std::runtime_error("Choose a CSV destination separate from the survey observation.");
    }
    const auto snapshot = captureReviewTableSnapshot(output);
    const auto path = reviewProject_ ? reviewProject_->path : std::filesystem::path{};
    util::SaveReviewInspectionCsv(output, snapshot, path, request.replaceExisting);
    sheet.statusMessage = "Exported the inspection sheet.";
    return;
  }

  const auto attachMeasurement = [&](util::InspectionCharacteristic& check) {
    const auto* measurement = request.measurementId ? subs_.guiManager->measurementAnnotation(*request.measurementId) : nullptr;
    if (!measurement || measurement->id == 0 || measurement->id == UINT32_MAX)
      throw std::runtime_error("Choose a saved measurement to attach.");
    auto provenance = util::InspectionProvenanceForMeasurement(*measurement);
    if (!check.baseline && !provenance.sources.empty()) check.baseline = std::move(provenance);
    check.measurementId = measurement->id;
    check.survey.reset();
  };
  if (request.command == Command::AddCharacteristic) {
    auto check = request.characteristic;
    const bool nameValid = !check.name.empty() && check.name.size() <= 512 &&
        check.name.find_first_not_of(' ') != std::string::npos &&
        std::ranges::none_of(check.name, [](unsigned char c) { return c < 32 || c == 127; });
    if (!nameValid || !util::IsValidInspectionRule(check))
      throw std::runtime_error("Enter a name and valid signed tolerance limits in the selected unit.");
    if (sheet.checks.size() >= util::kMaxInspectionChecks || sheet.nextId == UINT32_MAX)
      throw std::runtime_error("The inspection sheet has reached its characteristic limit.");
    check.id = sheet.nextId;
    check.measurementId.reset();
    check.survey.reset();
    check.baseline.reset();
    if (request.measurementId) attachMeasurement(check);
    sheet.checks.push_back(std::move(check));
    sheet.focusId = sheet.nextId++;
    sheet.statusMessage = "Added characteristic. Save Project to keep the inspection sheet.";
    reserveReviewInspectionMeasurementIds();
    return;
  }

  auto selected = std::ranges::find(sheet.checks, request.characteristicId, &util::InspectionCharacteristic::id);
  if (selected == sheet.checks.end()) throw std::runtime_error("The inspection characteristic is unavailable.");
  if (request.command == Command::RemoveCharacteristic) {
    sheet.surveyInputs.erase(selected->id);
    sheet.checks.erase(selected);
    sheet.statusMessage = "Removed characteristic.";
  } else if (request.command == Command::AttachMeasurement) {
    attachMeasurement(*selected);
    sheet.surveyInputs.erase(selected->id);
    sheet.statusMessage = "Attached saved measurement.";
  } else if (request.command == Command::AttachSurvey) {
    if (request.path.empty()) throw std::runtime_error("Choose a registered survey observation.");
    const auto path = std::filesystem::absolute(util::pathFromUtf8(request.path)).lexically_normal();
    auto survey = ReadRegisteredInspectionSurvey(path);
    sheet.surveyInputs.insert_or_assign(selected->id, path);
    if (!selected->baseline) selected->baseline = survey.provenance;
    selected->measurementId.reset();
    selected->survey = std::move(survey);
    sheet.statusMessage = "Captured registered survey observation.";
  }
  reserveReviewInspectionMeasurementIds();
}

void RendererFrontend::processReviewInspectionUi() {
  if (const auto request = subs_.guiManager->consumeReviewInspectionEvidenceRequest(); request && reviewInspection_) {
    auto& results = reviewInspection_->evidenceResults;
    results.statusMessage.clear();
    results.statusIsError = false;
    try {
      applyReviewInspectionEvidenceRequest(*request);
    } catch (const std::exception& error) {
      results.statusIsError = true;
      results.statusMessage = error.what();
    }
  }
  const auto request = subs_.guiManager->consumeReviewInspectionRequest();
  if (!request) return;
  if (!reviewInspection_) reviewInspection_ = std::make_shared<ReviewInspectionSession>();
  try {
    applyReviewInspectionRequest(*request);
  } catch (const std::exception& error) {
    reviewInspection_->statusIsError = true;
    reviewInspection_->statusMessage = error.what();
  }
}

void RendererFrontend::publishReviewInspectionUi() {
  if (!subs_.guiManager->reviewInspectionSheetVisible()) return;
  if (!reviewInspection_) reviewInspection_ = std::make_shared<ReviewInspectionSession>();
  ui::ReviewInspectionUiState state{.busy = modelLoadPending()};
  auto& sheet = *reviewInspection_;
  if (!sheet.uiDirty && sheet.publishedBusy == state.busy) return;
  state.documentGeneration = sheet.documentGeneration;
  state.focusId = std::exchange(sheet.focusId, std::nullopt);
  state.statusMessage = sheet.statusMessage;
  state.statusIsError = sheet.statusIsError;
  state.rows.reserve(sheet.checks.size());
  for (const auto& check : sheet.checks) {
    const auto* measurement = check.measurementId ? subs_.guiManager->measurementAnnotation(*check.measurementId) : nullptr;
    state.rows.push_back({check, util::EvaluateInspectionCharacteristic(check, measurement)});
  }
  sheet.uiDirty = false;
  sheet.publishedBusy = state.busy;
  subs_.guiManager->setReviewInspectionUiState(std::move(state));
}

void RendererFrontend::installReviewInspectionEvidenceUi() {
  subs_.guiManager->setReviewInspectionEvidenceQueries(
      [this](ui::ReviewInspectionEvidenceScope scope) -> const ui::ReviewInspectionEvidenceResults& {
        return queryReviewInspectionResults(scope);
      },
      [this](uint32_t id) { return queryReviewInspectionEvidenceDetail(id); });
}

const ui::ReviewInspectionEvidenceResults& RendererFrontend::queryReviewInspectionResults(
    ui::ReviewInspectionEvidenceScope scope) {
  using Scope = ui::ReviewInspectionEvidenceScope;
  static const ui::ReviewInspectionEvidenceResults empty;
  if (!reviewInspection_) return empty;
  auto& sheet = *reviewInspection_;
  auto& results = sheet.evidenceResults;
  const std::array selectedNodes{sceneState_.selectedMeshNode, selectedBimObjectIndex_};
  const bool busy = modelLoadPending();
  if (!sheet.evidenceDirty && scope == sheet.evidenceScope &&
      (scope != Scope::SelectedOccurrence || (selectedNodes == sheet.evidenceSelectedNodes &&
                                              busy == sheet.evidenceSelectionBusy))) return results;
  sheet.evidenceDirty = false;
  sheet.evidenceScope = scope;
  sheet.evidenceSelectedNodes = selectedNodes;
  sheet.evidenceSelectionBusy = busy;
  results.documentGeneration = sheet.documentGeneration;
  results.rows.clear();

  std::optional<util::ReviewProjectSelection> selected;
  if (scope == Scope::SelectedOccurrence && !busy) {
    if (selectedBimObjectIndex_ != UINT32_MAX && subs_.bimManager) {
      if (const auto row = subs_.bimManager->metadataForObject(selectedBimObjectIndex_)) {
        selected = reviewMeasurementSourceIdentity(true);
        if (selected) {
          selected->ifcGuid = row->guid;
          selected->ifcSourceId = row->sourceId;
        }
      }
    } else if (const auto* node = sceneGraph_.getNode(sceneState_.selectedMeshNode)) {
      if (const auto authored = AuthoredNode(sceneGraph_, *node)) {
        selected = reviewMeasurementSourceIdentity(false);
        if (selected) {
          selected->gltfSourceNode = authored;
          selected->gltfPrimitive = AuthoredIndex(node->sourcePrimitiveIndex);
          selected->gltfInstance = AuthoredIndex(node->sourceInstanceIndex);
          selected->gltfScene = static_cast<uint32_t>(subs_.sceneManager->selectedScene());
        }
      }
    }
  }
  if (scope == Scope::SelectedOccurrence && !selected) return results;

  const auto matchesSelection = [&](const util::ReviewMeasurementAnchor& anchor) {
    if (!selected || !anchor.source) return false;
    const auto& object = anchor.source->object;
    if (object.sourceKey != selected->sourceKey || object.fingerprint != selected->fingerprint) return false;
    if (selected->gltfSourceNode) {
      return object.gltfSourceNode == selected->gltfSourceNode && object.gltfScene == selected->gltfScene &&
          (!selected->gltfPrimitive || (object.gltfPrimitive == selected->gltfPrimitive &&
                                       object.gltfInstance == selected->gltfInstance));
    }
    return (!object.ifcGuid.empty() || !object.ifcSourceId.empty()) &&
        (object.ifcGuid.empty() || object.ifcGuid == selected->ifcGuid) &&
        (object.ifcSourceId.empty() || object.ifcSourceId == selected->ifcSourceId);
  };

  const auto measurements = subs_.guiManager->measurementAnnotations();
  std::map<uint32_t, const util::ReviewMeasurement*> byId;
  for (const auto& measurement : measurements) byId.emplace(measurement.id, &measurement);
  for (const auto& check : sheet.checks) {
    const auto attached = check.measurementId ? byId.find(*check.measurementId) : byId.end();
    const auto* measurement = attached != byId.end() ? attached->second : nullptr;
    if (scope == Scope::SelectedOccurrence && (!measurement ||
        !std::ranges::any_of(measurement->anchors, matchesSelection))) continue;
    auto evaluation = util::EvaluateInspectionCharacteristic(check, measurement);
    using Outcome = util::InspectionOutcome;
    if (scope == Scope::OutOfTolerance && evaluation.outcome != Outcome::BelowLowerLimit &&
        evaluation.outcome != Outcome::AboveUpperLimit) continue;
    results.rows.push_back({.id = check.id, .name = check.name, .unit = check.unit,
        .evaluation = std::move(evaluation), .measurementId = check.measurementId,
        .measurementStatus = measurement ? std::optional{measurement->status} : std::nullopt});
  }
  return results;
}

ui::ReviewInspectionEvidenceDetail RendererFrontend::queryReviewInspectionEvidenceDetail(uint32_t characteristicId) {
  ui::ReviewInspectionEvidenceDetail detail;
  if (!reviewInspection_) return detail;
  const auto& sheet = *reviewInspection_;
  const auto check = std::ranges::find(sheet.checks, characteristicId, &util::InspectionCharacteristic::id);
  if (check == sheet.checks.end()) return detail;
  const auto* measurement = check->measurementId ? subs_.guiManager->measurementAnnotation(*check->measurementId) : nullptr;
  if (!measurement) return detail;
  detail.measurementId = measurement->id;
  detail.measurementName = measurement->name;
  detail.recordedValue = measurement->canonicalValue;
  using Unit = util::ReviewMeasurementCanonicalUnit;
  switch (measurement->canonicalUnit) {
    case Unit::Meters: detail.recordedUnit = "m"; break;
    case Unit::SquareMeters: detail.recordedUnit = "m²"; break;
    case Unit::CubicMeters: detail.recordedUnit = "m³"; break;
    case Unit::Radians: detail.recordedUnit = "rad"; break;
    case Unit::RendererUnits: detail.recordedUnit = "renderer units"; break;
    case Unit::SquareRendererUnits: detail.recordedUnit = "renderer units²"; break;
    case Unit::CubicRendererUnits: detail.recordedUnit = "renderer units³"; break;
  }
  detail.revisions = util::InspectionProvenanceForMeasurement(*measurement).sources;

  std::set<std::tuple<std::string_view, std::string_view, std::string_view, std::string_view,
                     std::optional<uint32_t>, std::optional<uint32_t>, std::optional<uint32_t>,
                     std::optional<uint32_t>>> occurrences;
  for (size_t i = 0; i < measurement->anchors.size(); ++i) {
    const auto& anchor = measurement->anchors[i];
    if (!anchor.source) continue;
    const auto& object = anchor.source->object;
    if (!occurrences.emplace(object.sourceKey, object.fingerprint.digest, object.ifcGuid, object.ifcSourceId,
        object.gltfSourceNode, object.gltfPrimitive, object.gltfInstance, object.gltfScene).second) continue;
    detail.occurrences.push_back({i, anchor.occurrenceLabel.empty() ? object.sourceKey : anchor.occurrenceLabel,
        !modelLoadPending() && anchor.status == MeasurementStatus::Verified});
  }
  if (const auto link = sheet.evidence.find(measurement->id); link != sheet.evidence.end()) {
    detail.link = link->second;
    detail.camera = queryReviewInspectionCameraEvidence(*detail.link);
  }
  if (!modelLoadPending()) detail.candidates = reviewInspectionCameraEvidenceCandidates();
  return detail;
}

void RendererFrontend::focusReviewInspectionOccurrence(const util::ReviewMeasurement& measurement, size_t anchorIndex) {
  if (anchorIndex >= measurement.anchors.size() || !measurement.anchors[anchorIndex].source)
    throw std::runtime_error("This measurement has no saved source occurrence.");
  const auto& reference = *measurement.anchors[anchorIndex].source;
  const auto& object = reference.object;
  const bool bim = !object.gltfSourceNode;
  const auto live = reviewMeasurementSourceIdentity(bim);
  MeasurementSourceFace face;
  uint32_t draw{};
  if (!live || live->sourceKey != object.sourceKey || live->fingerprint != object.fingerprint ||
      resolveMeasurementFaceReference(reference, bim, face, draw) != MeasurementStatus::Verified)
    throw std::runtime_error("The saved model occurrence is unavailable at its recorded revision.");
  if (bim) {
    const auto occurrence = subs_.bimManager->measurementSurfaceOccurrenceForObject(draw);
    focusBimObject(occurrence != UINT32_MAX ? occurrence : draw);
  } else {
    focusMeshNode(draw);
  }
}

bool RendererFrontend::isReviewInspectionCameraEvidenceCurrent(const util::ReviewInspectionEvidence& link) const {
  if (!reviewInspection_ || !subs_.guiManager) return false;
  const auto found = reviewInspection_->evidence.find(link.measurementId);
  return found != reviewInspection_->evidence.end() && found->second == link &&
         subs_.guiManager->measurementAnnotation(link.measurementId);
}

void RendererFrontend::applyReviewInspectionEvidenceRequest(const ui::ReviewInspectionEvidenceRequest& request) {
  using Action = ui::ReviewInspectionEvidenceAction;
  if (modelLoadPending()) throw std::runtime_error("Finish the current model operation first.");
  auto& sheet = *reviewInspection_;
  const auto check = std::ranges::find(sheet.checks, request.characteristicId, &util::InspectionCharacteristic::id);
  const auto* measurement = check != sheet.checks.end() && check->measurementId ?
      subs_.guiManager->measurementAnnotation(*check->measurementId) : nullptr;
  if (!measurement) throw std::runtime_error("The saved measurement is unavailable.");
  const auto link = sheet.evidence.find(measurement->id);
  switch (request.action) {
    case Action::FocusOccurrence:
      focusReviewInspectionOccurrence(*measurement, request.anchorIndex);
      return;
    case Action::OpenMeasurement:
      if (!subs_.guiManager->openMeasurementAnnotation(measurement->id))
        throw std::runtime_error("Finish editing the current measurement first.");
      return;
    case Action::OpenRecording:
      if (link == sheet.evidence.end()) throw std::runtime_error("This measurement has no linked recording.");
      openReviewInspectionCameraEvidence(link->second);
      return;
    case Action::LinkRecording:
    case Action::UnlinkRecording:
      break;
  }
  if (reviewProject_ && reviewProject_->recoveryFailed)
    throw std::runtime_error("Reopen the review project before editing camera evidence.");
  if (request.action == Action::UnlinkRecording) {
    sheet.evidence.erase(measurement->id);
    sheet.evidenceResults.statusMessage = "Removed the recording link. Save Project to keep the change.";
    return;
  }
  const auto candidates = reviewInspectionCameraEvidenceCandidates();
  if (!request.recording || std::ranges::none_of(candidates, [&](const auto& choice) {
        return choice.evidence == *request.recording;
      })) throw std::runtime_error("Pause the recorded camera and choose an available frame.");
  auto evidence = *request.recording;
  evidence.measurementId = measurement->id;
  sheet.evidence.insert_or_assign(measurement->id, std::move(evidence));
  sheet.evidenceResults.statusMessage = "Linked the recorded frame. Save Project to keep the change.";
}

void RendererFrontend::installReviewPrimarySource(PreparedReviewProjectSource* candidate) {
  const auto path = candidate ? util::pathToUtf8(candidate->source.path) : std::string{};
  const auto scale = candidate ? static_cast<float>(candidate->source.importScale) : 1.0f;
  if (!replaceSceneModel(path, scale, candidate ? &*candidate->gltf : nullptr, true))
    throw std::runtime_error("Could not install the project primary source.");
  if (!candidate) return;
  if (const auto scene = candidate->source.gltfScene;
      scene && *scene < subs_.sceneManager->sceneCatalog().entries.size() &&
      *scene != subs_.sceneManager->selectedScene())
    selectGltfScene(*scene);
  glm::mat4 transform(1.0f);
  const auto& offset = candidate->source.placementTranslation;
  if (const auto& placement = candidate->source.placementMatrix) {
    for (int column = 0; column < 4; ++column)
      for (int row = 0; row < 4; ++row)
        transform[column][row] = static_cast<float>((*placement)[4 * column + row]);
  } else {
    transform[3] = glm::vec4(offset[0], offset[1], offset[2], 1.0f);
  }
  if (sceneGraph_.getNode(sceneState_.rootNode)) {
    sceneGraph_.setLocalTransform(sceneState_.rootNode, transform);
    sceneGraph_.updateWorldTransforms();
    subs_.sceneController->syncObjectDataFromSceneGraph(false);
    updateAllObjectBuffers();
  }
}

void RendererFrontend::installReviewBimSource(PreparedReviewProjectSource& prepared) {
  auto modelPath = util::pathToUtf8(prepared.source.path);
  if (subs_.ddgiManager) subs_.ddgiManager->synchronizeAsync();
  if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
    throw std::runtime_error("Could not retire the previous review scene's GPU work.");
  auto candidate = std::make_unique<BimManager>(svc_.ctx.deviceWrapper,
      svc_.allocationManager, svc_.pipelineManager);
  candidate->resizeObjectFrames(static_cast<uint32_t>(svc_.swapChainManager.imageCount()));
  candidate->createMeshletResidencyResources(util::executableDirectory());
  auto publishDescriptors = [&](const BimManager* manager) {
    // BIM registration can replace shared material buffers even when the primary
    // geometry stays active. All sets must reference the current table.
    publishSceneObjectDescriptors();
    if (manager && manager->hasScene())
      subs_.sceneManager->updateAuxiliaryDescriptorSets(buffers_.cameras, manager->objectBuffers());
  };
  try {
    candidate->loadPreparedScene(std::move(*prepared.bim), *subs_.sceneManager);
    if (!candidate->hasScene()) throw std::runtime_error("The BIM source has no drawable scene.");
    const auto& translation = prepared.source.placementTranslation;
    candidate->setRootTranslation(glm::vec3(translation[0], translation[1], translation[2]));
    publishDescriptors(candidate.get());
  } catch (...) {
    publishDescriptors(subs_.bimManager.get());
    throw;
  }
  const float previousScale = activeAuxiliaryImportScale_;
  subs_.bimManager.swap(candidate);
  activeAuxiliaryModelPath_.swap(modelPath);
  activeAuxiliaryImportScale_ = static_cast<float>(prepared.source.importScale);
  try {
    syncSceneProviders();
  } catch (...) {
    subs_.bimManager.swap(candidate);
    activeAuxiliaryModelPath_.swap(modelPath);
    activeAuxiliaryImportScale_ = previousScale;
    publishDescriptors(subs_.bimManager.get());
    syncSceneProviders();
    throw;
  }
  setBimViewpointVisibility(nullptr);
  selectedBimObjectIndex_ = std::numeric_limits<uint32_t>::max();
  selectedBimDrawCommands_.clear();
  selectedBimNativePointDrawCommands_.clear();
  selectedBimNativeCurveDrawCommands_.clear();
  clearMeasurementCandidate();
  synchronizeSurfaceSelection();
  invalidateDepthVisibilityFrames();
}

void RendererFrontend::openReviewProject(const std::filesystem::path& path) {
  const auto manualPath = std::filesystem::absolute(path).lexically_normal();
  util::ContentFingerprint fingerprint;
  auto project = util::LoadReviewProject(manualPath, &fingerprint);
  installReviewProjectSnapshot(std::move(project), manualPath);
  reviewProject_->savedRevision = fingerprint;
  beginReviewRecoveryContext({manualPath, std::move(fingerprint)});
}

void RendererFrontend::installReviewProjectSnapshot(util::ReviewProject project,
                                                      const std::filesystem::path& manualPath) {
  if (ifcFederationOwnsBimSlot()) throw std::runtime_error("Close the IFC workspace before opening a review project.");
  auto incoming = std::make_shared<ReviewProjectSession>();
  incoming->path = manualPath;
  incoming->project = std::move(project);
  if (!ui::bcf::ImportVisualizationInfo(incoming->project.viewpointStateXml))
    throw std::runtime_error("The project contains an invalid editor viewpoint.");
  prepareReviewCameraWorkspaceSwitch();

  std::optional<PreparedReviewProjectSource> primary;
  std::optional<PreparedReviewProjectSource> bim;
  bool sawPrimary = false;
  bool sawBim = false;
  for (const auto& source : incoming->project.sources) {
    auto& row = incoming->rows.emplace_back(source.key, SourceLabel(source), util::pathToUtf8(source.path));
    const bool auxiliary = source.kind == SourceKind::BimModel;
    auto& seen = auxiliary ? sawBim : sawPrimary;
    if (std::exchange(seen, true)) {
      row.status = UiStatus::Unsupported;
      row.diagnostic = "This renderer has one primary and one BIM source slot.";
      continue;
    }
    const auto inspected = util::InspectReviewProjectSource(source);
    row.status = UiSourceStatus(inspected.status);
    row.diagnostic = inspected.message;
    if (inspected.status != InspectionStatus::Identical) continue;
    if (!IsProjectSourceFormat(source.kind, source.path)) {
      row.status = UiStatus::Unsupported;
      row.diagnostic = "This source format cannot be opened in a review project.";
      continue;
    }
    try {
      auto prepared = prepareReviewProjectSource(source, source.path);
      if (util::ReviewProjectSourceRevision(prepared.source) != util::ReviewProjectSourceRevision(source)) {
        row.status = UiStatus::Changed;
        row.diagnostic = "The imported source inventory differs from the saved revision.";
        continue;
      }
      if (prepared.gltf && !HasSavedGltfScene(source, *prepared.gltf))
        throw std::runtime_error("The saved glTF scene is unavailable.");
      (auxiliary ? bim : primary).emplace(std::move(prepared));
    } catch (const std::exception& error) {
      row.status = UiStatus::Failed;
      row.diagnostic = error.what();
    }
  }

  updateReviewRecovery(true);
  retireReviewSceneBim();
  installReviewPrimarySource(primary ? &*primary : nullptr);
  reviewProject_ = std::move(incoming);
  if (primary) {
    const auto row = std::ranges::find(reviewProject_->rows, primary->source.key, &ui::ReviewProjectSourceRow::key);
    row->status = UiStatus::Ready;
    row->diagnostic.clear();
  }
  if (bim) {
    const auto row = std::ranges::find(reviewProject_->rows, bim->source.key, &ui::ReviewProjectSourceRow::key);
    try {
      installReviewBimSource(*bim);
      row->status = UiStatus::Ready;
      row->diagnostic.clear();
    } catch (const std::exception& error) {
      row->status = UiStatus::Failed;
      row->diagnostic = error.what();
    }
  }
  reviewProject_->diagnostic = "Opened review project";
  reviewProject_->refreshAnnotations();
  restoreExplodedAssemblyViews(reviewProject_->project);
  restoreAssemblyPartsReview(reviewProject_->project);
  restoreReviewProjectView();
  restoreConstructionSchedule(reviewProject_->project.constructionSchedule);
  restoreBimTakeoff(reviewProject_->project.takeoff);
  restoreBimCoordination(reviewProject_->project.coordinationChecks);
  revalidateReviewMeasurements(reviewProject_->project.measurements);
  restoreReviewInspectionChecks(reviewProject_->project);
  if (subs_.guiManager) subs_.guiManager->restoreMeasurementAnnotations(reviewProject_->project.measurements);
  reserveReviewInspectionMeasurementIds();
  restoreReviewSceneObjects(reviewProject_->project.sceneObjects);
  restoreReviewCameraLayout(reviewProject_->project);
  reviewMeasurementObservationWitness_.reset();
}

void RendererFrontend::restoreReviewProjectView() {
  auto& session = *reviewProject_;
  auto view = ui::bcf::ImportVisualizationInfo(session.project.viewpointStateXml);
  if (!view) throw std::runtime_error("The project editor viewpoint is invalid.");
  session.unresolvedSelection = false;
  ClearViewSelection(*view);

  // A project stores placements and the camera in the same renderer frame.
  // Native BCF import may instead convert coordinates between source units.
  const auto bimFingerprints = subs_.bimManager
      ? subs_.bimManager->modelSourceFingerprints() : std::span<const util::ContentFingerprint>{};
  if (!std::ranges::equal(view->bimModelSourceFingerprints, bimFingerprints)) {
    view->visibility.reset();
    if (view->presentation) view->presentation->componentVisibility.reset();
  }
  view->bimModelPath.clear();
  view->bimModelSourceFingerprints.clear();
  view->metresPerRendererUnit = bimViewpointMetresPerRendererUnit();

  std::optional<uint32_t> selectedBim;
  if (const auto& selection = session.project.selection) {
    const auto source = std::ranges::find(session.project.sources, selection->sourceKey, &ReviewProjectSource::key);
    const auto row = std::ranges::find(session.rows, selection->sourceKey, &ui::ReviewProjectSourceRow::key);
    const bool exact = source != session.project.sources.end() && row != session.rows.end() &&
        row->status == UiStatus::Ready && util::ReviewProjectSourceRevision(*source) == selection->fingerprint;
    if (exact && source->kind == SourceKind::BimModel && subs_.bimManager) {
      const auto& bim = *subs_.bimManager;
      std::vector<uint32_t> matches;
      for (const auto metadata : bim.elementMetadata()) {
        if ((!selection->ifcGuid.empty() && metadata.guid != selection->ifcGuid) ||
            (!selection->ifcSourceId.empty() && metadata.sourceId != selection->ifcSourceId))
          continue;
        const auto occurrence = bim.measurementSurfaceOccurrenceForObject(metadata.objectIndex);
        matches.push_back(occurrence == std::numeric_limits<uint32_t>::max() ? metadata.objectIndex : occurrence);
      }
      std::ranges::sort(matches);
      matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
      if (matches.size() == 1) selectedBim = matches.front();
    } else if (exact && source->kind == SourceKind::PrimaryGltf && selection->gltfSourceNode &&
               (!selection->gltfScene || *selection->gltfScene == subs_.sceneManager->selectedScene())) {
      std::vector<uint32_t> matches;
      for (uint32_t index = 0; index < sceneGraph_.nodeCount(); ++index) {
        if (!sceneGraph_.isNodeActive(index)) continue;
        const auto* node = sceneGraph_.getNode(index);
        if (node && AuthoredNode(sceneGraph_, *node) == selection->gltfSourceNode &&
            AuthoredIndex(node->sourcePrimitiveIndex) == selection->gltfPrimitive &&
            AuthoredIndex(node->sourceInstanceIndex) == selection->gltfInstance)
          matches.push_back(index);
      }
      if (matches.size() == 1) view->selectedMeshNode = matches.front();
    }
    session.unresolvedSelection =
        !selectedBim && view->selectedMeshNode == scene::SceneGraph::kInvalidNode;
  }
  if (!restoreViewpointSnapshot(*view))
    throw std::runtime_error("Could not restore the project camera and section.");
  if (selectedBim) selectBimObject(*selectedBim);
}

RendererFrontend::CapturedReviewProject RendererFrontend::captureReviewProjectSnapshot(bool forceRevalidation) const {
  if (reviewProject_ && reviewProject_->recoveryFailed)
    throw std::runtime_error("Reopen the project to recover its saved sources before saving.");
  auto project = reviewProject_ ? reviewProject_->project : util::ReviewProject{};
  auto rows = reviewProject_ ? reviewProject_->rows : std::vector<ui::ReviewProjectSourceRow>{};
  auto capture = [&](bool bim) {
    auto source = captureReviewProjectSource(bim);
    const auto saved = std::ranges::find(project.sources, source.kind, &ReviewProjectSource::kind);
    if (saved != project.sources.end()) source.key = saved->key;
    auto row = std::ranges::find(rows, source.key, &ui::ReviewProjectSourceRow::key);
    if (row == rows.end()) row = rows.insert(rows.end(), ui::ReviewProjectSourceRow{});
    *row = {source.key, SourceLabel(source), util::pathToUtf8(source.path), UiStatus::Ready, {}};
    if (saved == project.sources.end()) project.sources.push_back(std::move(source));
    else *saved = std::move(source);
  };
  if (!activePrimaryModelPath_.empty() && !subs_.sceneManager->isDefaultTestSceneActive()) capture(false);
  if (!activeAuxiliaryModelPath_.empty() && subs_.bimManager && subs_.bimManager->hasScene()) capture(true);
  if (subs_.guiManager) project.measurements = subs_.guiManager->measurementAnnotations();
  if (reviewInspection_) project.inspectionChecks = reviewInspection_->checks;
  if (reviewInspection_) {
    project.inspectionEvidence.clear();
    for (const auto& measurement : project.measurements)
      if (const auto link = reviewInspection_->evidence.find(measurement.id); link != reviewInspection_->evidence.end())
        project.inspectionEvidence.push_back(link->second);
  }
  captureExplodedAssemblyViews(project);
  captureAssemblyPartsReview(project);
  project.constructionSchedule = constructionSchedule_.document;
  if (bimTakeoffRecord_) project.takeoff = *bimTakeoffRecord_;
  else project.takeoff.reset();
  project.coordinationChecks = *coordinationChecks_;
  captureReviewSceneObjects(project, forceRevalidation);
  captureReviewCameraLayout(project, forceRevalidation);
  // Recovery can snapshot a draft after its last object or recording is removed.
  if (forceRevalidation && project.sources.empty() && project.sceneObjects.nodes.empty() &&
      !project.cameraLayout && project.inspectionChecks.empty() &&
      !reviewInspection_ && !reviewProject_)
    throw std::runtime_error("Open a model, camera layout, authored object or inspection characteristic before saving a review project.");
  if (forceRevalidation) revalidateReviewMeasurements(project.measurements);

  auto view = currentViewpointSnapshot(false);
  const auto bim = std::ranges::find(project.sources, SourceKind::BimModel, &ReviewProjectSource::kind);
  const auto primary = std::ranges::find(project.sources, SourceKind::PrimaryGltf, &ReviewProjectSource::kind);
  const auto* mesh = sceneGraph_.getNode(view.selectedMeshNode);
  const auto meshNode = mesh ? AuthoredNode(sceneGraph_, *mesh) : std::nullopt;
  const auto bimOccurrence = geometry::ifc::SplitIfcFederationSourceId(view.selectedBimSourceId);
  const bool selectedAuthoredBim = authoredBim_ && bimOccurrence && bimOccurrence->sourceKey.starts_with("review-");
  const bool selectedAuthoredMesh = meshNode && portableAuthoredMeshGraph_ == sceneGraph_.identity() &&
      subs_.sceneManager && *meshNode >= subs_.sceneManager->renderSetupSourceNodeCount();
  bool preserveUnresolvedSelection = reviewProject_ && reviewProject_->unresolvedSelection;
  if (selectedAuthoredMesh || selectedAuthoredBim) {
    project.selection.reset();
    preserveUnresolvedSelection = false;
  } else if (bim != project.sources.end() && (!view.selectedBimGuid.empty() || !view.selectedBimSourceId.empty())) {
    project.selection = util::ReviewProjectSelection{.sourceKey = bim->key,
        .fingerprint = util::ReviewProjectSourceRevision(*bim),
        .ifcGuid = view.selectedBimGuid, .ifcSourceId = view.selectedBimSourceId};
    preserveUnresolvedSelection = false;
  } else if (primary != project.sources.end()) {
    if (meshNode) {
      project.selection = util::ReviewProjectSelection{.sourceKey = primary->key,
          .fingerprint = util::ReviewProjectSourceRevision(*primary),
          .gltfSourceNode = meshNode,
          .gltfPrimitive = AuthoredIndex(mesh->sourcePrimitiveIndex),
          .gltfInstance = AuthoredIndex(mesh->sourceInstanceIndex), .gltfScene = primary->gltfScene};
      preserveUnresolvedSelection = false;
    } else if (!preserveUnresolvedSelection) {
      project.selection.reset();
    }
  } else if (!preserveUnresolvedSelection) {
    project.selection.reset();
  }

  view.bimModelPath.clear();
  ClearViewSelection(view);
  project.viewpointXml = ui::bcf::ExportVisualizationInfo(view);
  project.viewpointStateXml = ui::bcf::ExportNativeViewpoint(view);
  if (!ui::bcf::ImportVisualizationInfo(project.viewpointStateXml))
    throw std::runtime_error("The current editor viewpoint cannot be represented in a project.");
  return {std::move(project), std::move(rows), preserveUnresolvedSelection};
}

util::ReviewProject RendererFrontend::captureReviewProjectRecoverySnapshot() const {
  return captureReviewProjectSnapshot(false).project;
}

void RendererFrontend::saveReviewProject(const std::filesystem::path& path) {
  if (ifcFederationOwnsBimSlot()) throw std::runtime_error("Save federated IFC sources from the IFC Sources panel.");
  if (LowerExtension(path) != ".vsrproject")
    throw std::runtime_error("Save the review project to a .vsrproject file.");
  const auto output = std::filesystem::absolute(path).lexically_normal();
  if (reviewInspection_)
    for (const auto& input : reviewInspection_->surveyInputs | std::views::values)
      if (MeasurementExportAliases(output, input))
        throw std::runtime_error("Choose a project destination separate from the survey observation.");
  guardReviewRecoverySaveTarget(output);
  auto captured = captureReviewProjectSnapshot(true);
  util::ContentFingerprint fingerprint;
  util::SaveReviewProject(output, captured.project, &fingerprint);
  markReviewObjectsSaved();
  savedBimTakeoff_ = bimTakeoffRecord_;
  bimTakeoffDirty_ = false;
  coordinationDirty_ = false;
  if (!reviewProject_) reviewProject_ = std::make_shared<ReviewProjectSession>();
  reviewProject_->project = std::move(captured.project);
  reviewProject_->rows = std::move(captured.rows);
  reviewProject_->path = output;
  reviewProject_->savedRevision = fingerprint;
  reviewProject_->unresolvedSelection = captured.unresolvedSelection;
  reviewProject_->refreshAnnotations();
  reviewProject_->diagnostic = "Saved review project.";
  if (subs_.guiManager) subs_.guiManager->updateMeasurementAnnotationObservations(reviewProject_->project.measurements);
  if (reviewInspection_) {
    reviewInspection_->uiDirty = true;
    reviewInspection_->evidenceDirty = true;
  }
  onReviewProjectManuallySaved({output, std::move(fingerprint)}, reviewProject_->project);
}

void RendererFrontend::publishReviewProjectUi() {
  if (!subs_.guiManager) return;
  ui::ReviewProjectUiState state;
  state.busy = modelLoadPending();
  state.canSave = reviewProject_ ? !reviewProject_->recoveryFailed :
      (!activePrimaryModelPath_.empty() && subs_.sceneManager &&
       !subs_.sceneManager->isDefaultTestSceneActive()) || !activeAuxiliaryModelPath_.empty() ||
       hasReviewInspectionChecks() || hasReviewSceneObjects() || hasReviewCameraLayout();
  if (ifcFederationOwnsBimSlot()) state.canSave = false;
  const auto handoff = subs_.guiManager->consumeReviewHandoffRequest();
  if (!reviewHandoff_ && (reviewProject_ || handoff))
    reviewHandoff_ = std::make_shared<ReviewHandoffSession>();
  if (reviewHandoff_) {
    reviewHandoff_->process(state.canSave && !state.busy ? reviewProject_.get() : nullptr, handoff);
    state.handoff = reviewHandoff_->view;
    state.busy |= state.handoff.running.has_value();
  }
  if (reviewProject_) {
    state.path = util::pathToUtf8(reviewProject_->path);
    state.diagnostic = reviewProject_->diagnostic;
    state.sources = reviewProject_->rows;
    state.pendingRelink = reviewProject_->relink;
    for (const auto& annotation : reviewProject_->project.annotationPaths)
      state.annotationReferences.push_back(util::pathToUtf8(annotation));
    state.unresolvedReferences = reviewProject_->unresolvedReferences();
  }
  subs_.guiManager->setReviewProjectUiState(std::move(state));
  publishReviewInspectionUi();
}

void RendererFrontend::appendReviewProjectTelemetry(nlohmann::json& json) const {
  appendReviewRecoveryTelemetry(json);
  if (!reviewProject_) return;
  const auto& project = *reviewProject_;
  const auto view = currentViewpointSnapshot();
  auto& report = json["reviewProject"];
  report["path"] = util::pathToUtf8(project.path);
  report["unresolved"] = project.unresolvedReferences();
  auto& sources = report["sources"] = nlohmann::json::array();
  for (const auto& row : project.rows)
    sources.push_back({{"key", row.key}, {"path", row.path}, {"status", StatusLabel(row.status)}});
  report["cameraPosition"] = {view.camera.position.x, view.camera.position.y, view.camera.position.z};
  if (view.presentation) {
    const auto& plane = view.presentation->sectionPlane;
    report["section"] = {{"enabled", plane.enabled}, {"offset", plane.offset},
                         {"normal", {plane.normal.x, plane.normal.y, plane.normal.z}}};
  }
  if (!view.selectedBimGuid.empty()) report["selectedBimGuid"] = view.selectedBimGuid;
  if (const auto* node = sceneGraph_.getNode(view.selectedMeshNode)) {
    if (const auto authored = AuthoredNode(sceneGraph_, *node)) report["selectedGltfSourceNode"] = *authored;
    if (const auto primitive = AuthoredIndex(node->sourcePrimitiveIndex)) report["selectedGltfPrimitive"] = *primitive;
  }
  auto& measurements = report["measurements"] = nlohmann::json::array();
  const auto annotations = subs_.guiManager
      ? subs_.guiManager->measurementAnnotations() : project.project.measurements;
  for (const auto& annotation : annotations) {
    nlohmann::json anchors = nlohmann::json::array();
    for (const auto& anchor : annotation.anchors) {
      anchors.push_back({{"position", anchor.worldPosition},
                         {"status", util::ReviewMeasurementStatusLabel(anchor.status)},
                         {"sourceKey", anchor.source ? anchor.source->object.sourceKey : ""}});
    }
    measurements.push_back({{"id", annotation.id}, {"name", annotation.name},
        {"visible", annotation.visible}, {"value", annotation.canonicalValue},
        {"canonicalUnit", annotation.canonicalUnit}, {"displayUnit", annotation.displayUnit},
        {"status", util::ReviewMeasurementStatusLabel(annotation.status)}, {"anchors", std::move(anchors)}});
    if (annotation.circle) {
      const auto& circle = *annotation.circle;
      measurements.back()["circle"] = {
          {"mode", circle.mode == util::ReviewMeasurementCircleMode::ClosedBoundary ? "closedBoundary" : "rimPoints"},
          {"center", circle.center}, {"axis", circle.axis}, {"radius", circle.radius},
          {"radialRms", circle.radialRms}, {"radialMaximum", circle.radialMaximum},
          {"planarityMaximum", circle.planarityMaximum}, {"radialTolerance", circle.radialTolerance},
          {"planarityTolerance", circle.planarityTolerance}, {"coverageDegrees", circle.coverageDegrees},
          {"sampleCount", circle.sampleCount}};
    }
    if (annotation.thickness) {
      const auto& thickness = *annotation.thickness;
      measurements.back()["thickness"] = {
          {"mode", thickness.mode == util::ReviewMeasurementThicknessMode::ExplicitWorld ? "explicitWorld" : "inwardNormal"},
          {"direction", thickness.direction}};
    }
  }
  if (reviewInspection_ && !reviewInspection_->checks.empty()) {
    auto& checks = report["inspectionChecks"] = nlohmann::json::array();
    const auto number = [](std::optional<double> value) {
      return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
    };
    for (const auto& check : reviewInspection_->checks) {
      const auto attached = check.measurementId ? std::ranges::find(annotations, *check.measurementId,
          &util::ReviewMeasurement::id) : annotations.end();
      const auto result = util::EvaluateInspectionCharacteristic(check, attached == annotations.end() ? nullptr : &*attached);
      checks.push_back({{"id", check.id}, {"name", check.name}, {"unit", util::InspectionUnitLabel(check.unit)},
          {"outcome", util::InspectionOutcomeLabel(result.outcome)},
          {"reason", util::InspectionIndeterminateReasonLabel(result.reason)}, {"measured", number(result.measured)},
          {"signedDeviation", number(result.signedDeviation)}, {"lowerLimit", number(result.lowerLimit)},
          {"upperLimit", number(result.upperLimit)}, {"differentSourceRevision", result.differentSourceRevision}});
    }
  }
}

void RendererFrontend::processReviewProjectUi() {
  if (!subs_.guiManager) return;
  auto& gui = *subs_.guiManager;
  processConstructionScheduleUi();
  refreshReviewMeasurementObservations();
  processReviewInspectionUi();
  processReviewRecoveryUi();
  if (const auto exportPath = gui.consumeMeasurementCsvExportRequest()) {
    try {
      exportReviewMeasurements(util::pathFromUtf8(*exportPath));
    } catch (const std::exception& error) {
      gui.setStatusMessage("Measurement export: " + std::string(error.what()));
    }
  }
  const auto request = gui.consumeReviewProjectRequest();
  if (!request) {
    publishReviewProjectUi();
    return;
  }
  using Command = ui::ReviewProjectCommand;
  using Match = ui::ReviewProjectRelinkMatch;
  try {
    if (reviewHandoff_ && reviewHandoff_->view.running)
      throw std::runtime_error("Finish or cancel the handoff operation first.");
    if (modelLoadPending()) throw std::runtime_error("Finish the current model operation first.");
    if (ifcFederationOwnsBimSlot()) throw std::runtime_error("Use IFC Sources to manage the active IFC workspace.");
    const auto path = util::pathFromUtf8(request->path);
    if (request->command == Command::Open) {
      openReviewProject(path);
    } else if (request->command == Command::Save) {
      saveReviewProject(path);
    } else if (request->command == Command::AttachAnnotation) {
      if (!reviewProject_) throw std::runtime_error("Open or save a project before attaching annotations.");
      const auto annotation = std::filesystem::absolute(path).lexically_normal();
      const auto extension = LowerExtension(annotation);
      if ((extension != ".bcf" && extension != ".bcfzip") ||
          !std::filesystem::is_regular_file(annotation))
        throw std::runtime_error("Choose an existing .bcf or .bcfzip annotation file.");
      auto& paths = reviewProject_->project.annotationPaths;
      const bool attached = std::ranges::any_of(paths, [&](const auto& existing) {
        std::error_code error;
        return existing == annotation || std::filesystem::equivalent(existing, annotation, error);
      });
      if (!attached) paths.push_back(annotation);
      reviewProject_->refreshAnnotations();
      reviewProject_->diagnostic = "Annotation reference attached. Save Project to keep it.";
    } else {
      if (!reviewProject_) throw std::runtime_error("Open a review project before relinking.");
      auto& session = *reviewProject_;
      if (session.recoveryFailed)
        throw std::runtime_error("Reopen the project to recover its saved sources before relinking.");
      if (request->command == Command::CancelRelink) {
        session.candidate.reset();
        session.relink.reset();
        publishReviewProjectUi();
        return;
      }

      const auto source = std::ranges::find(session.project.sources, request->sourceKey, &ReviewProjectSource::key);
      const auto row = std::ranges::find(session.rows, request->sourceKey, &ui::ReviewProjectSourceRow::key);
      if (source == session.project.sources.end() || row == session.rows.end() || row->status == UiStatus::Unsupported)
        throw std::runtime_error("This project source is unavailable for relinking.");
      const auto replacement = std::filesystem::absolute(path).lexically_normal();
      if (request->command == Command::InspectRelink) {
        session.candidate.reset();
        auto& relink = session.relink.emplace(request->sourceKey, util::pathToUtf8(replacement), Match::Invalid);
        try {
          auto candidate = prepareReviewProjectSource(*source, replacement);
          const bool identical = util::ReviewProjectSourceRevision(candidate.source) ==
                                 util::ReviewProjectSourceRevision(*source);
          if (candidate.gltf && !HasSavedGltfScene(candidate.source, *candidate.gltf)) {
            if (identical) throw std::runtime_error("The saved glTF scene is unavailable.");
            candidate.source.gltfScene.reset();
          }
          relink.match = identical ? Match::Identical : Match::Changed;
          relink.diagnostic = identical ? "Matches the saved source revision."
                                        : "The source bytes differ. Saved object references will require review.";
          session.candidate.emplace(std::move(candidate));
        } catch (const std::exception& error) {
          relink.diagnostic = error.what();
        }
      } else if (request->command == Command::ConfirmRelink) {
        if (!session.candidate || !session.relink || session.candidate->source.key != source->key ||
            session.candidate->source.path != replacement)
          throw std::runtime_error("Inspect this replacement before confirming it.");
        auto candidate = std::move(*session.candidate);
        const bool changed = session.relink->match == Match::Changed;
        session.candidate.reset();
        session.relink.reset();
        if (util::InspectReviewProjectSource(candidate.source).status != InspectionStatus::Identical)
          throw std::runtime_error("Replacement files changed after inspection. Inspect them again.");
        const bool auxiliary = source->kind == SourceKind::BimModel;
        retireReviewSceneBim();
        refreshReviewSceneModels();
        if (auxiliary) {
          installReviewBimSource(candidate);
        } else {
          // The auxiliary draws share material descriptors with the primary.
          // Stage the retained and recovery inputs before replacing the material table.
          std::optional<PreparedReviewProjectSource> retainedBim;
          std::optional<PreparedReviewProjectSource> recoveryBim;
          auto prepareExact = [&](const ReviewProjectSource& retained) {
            auto prepared = prepareReviewProjectSource(retained, retained.path);
            if (util::ReviewProjectSourceRevision(prepared.source) != util::ReviewProjectSourceRevision(retained))
              throw std::runtime_error("The previous " + SourceLabel(retained) + " revision is unavailable for recovery.");
            return prepared;
          };
          if (subs_.bimManager && subs_.bimManager->hasScene()) {
            const auto retained = captureReviewProjectSource(true);
            retainedBim = prepareExact(retained);
            recoveryBim = prepareExact(retained);
          }
          std::optional<PreparedReviewProjectSource> previousPrimary;
          if (!activePrimaryModelPath_.empty())
            previousPrimary = prepareExact(captureReviewProjectSource(false));
          const auto previousGraph = sceneGraph_.identity();
          const auto previousGeometry = subs_.sceneManager->geometryRevision();
          try {
            installReviewPrimarySource(&candidate);
            if (retainedBim) installReviewBimSource(*retainedBim);
          } catch (const std::exception& error) {
            if (sceneGraph_.identity() == previousGraph &&
                subs_.sceneManager->geometryRevision() == previousGeometry)
              throw;
            try {
              installReviewPrimarySource(previousPrimary ? &*previousPrimary : nullptr);
              if (recoveryBim) installReviewBimSource(*recoveryBim);
              restoreReviewProjectView();
            } catch (const std::exception& recoveryError) {
              for (auto& affected : session.rows) {
                if (affected.key != row->key && affected.status != UiStatus::Ready) continue;
                affected.status = UiStatus::Failed;
                affected.diagnostic = "Reopen the project to recover its saved source.";
              }
              session.unresolvedSelection = session.project.selection.has_value();
              session.recoveryFailed = true;
              throw std::runtime_error("Relink failed and the prior scene could not be restored: " +
                                       std::string(recoveryError.what()));
            }
            throw std::runtime_error("Relink failed. Restored the previous sources: " + std::string(error.what()));
          }
        }
        auto installed = captureReviewProjectSource(auxiliary);
        installed.key = source->key;
        *source = std::move(installed);
        *row = {source->key, SourceLabel(*source), util::pathToUtf8(source->path), UiStatus::Ready, {}};
        session.diagnostic = changed ? "Loaded new source revision. Save Project to keep the relink."
                                     : "Relinked matching source. Save Project to keep the new location.";
        restoreReviewProjectView();
        refreshConstructionSchedule();
        refreshReviewMeasurementObservations(true);
      }
    }
    if (reviewProject_ && request->command != Command::InspectRelink)
      gui.setStatusMessage(reviewProject_->diagnostic);
  } catch (const std::exception& error) {
    const auto message = std::string("Review project: ") + error.what();
    if (reviewProject_) reviewProject_->diagnostic = message;
    gui.setStatusMessage(message);
  }
  refreshReviewMeasurementObservations();
  publishReviewProjectUi();
}

} // namespace container::renderer
