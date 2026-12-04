#include "Container/renderer/core/RendererFrontend.h"

#include "../bim/BimDrawingGeometry.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimRevisionSnapshot.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include <imgui.h>
#include <nlohmann/json.hpp>

namespace container::renderer {
namespace {

using CompareLines = std::vector<std::array<glm::dvec3, 2>>;
constexpr size_t kMaxPreviewTriangles = 100'000;
constexpr double kMinimumLengthTolerance = 0.000001;
constexpr double kMaximumLengthTolerance = 1.0;

struct RevisionSource {
  std::filesystem::path path;
  util::ContentFingerprint fingerprint;
  bool operator==(const RevisionSource&) const = default;
};

bool HasExtension(const std::filesystem::path& path, std::string_view extension) {
  auto actual = util::pathToUtf8(path.extension());
  std::ranges::transform(actual, actual.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
  });
  return actual == extension;
}

std::optional<RevisionSource> ActiveRevisionSource(const BimManager* bim) {
  if (!bim || !bim->hasScene() || !HasExtension(bim->loadedSourcePath(), ".ifc"))
    return std::nullopt;
  const auto fingerprints = bim->modelSourceFingerprints();
  if (fingerprints.size() != 1 || fingerprints.front().digest.empty())
    return std::nullopt;
  std::error_code error;
  const auto path = std::filesystem::absolute(bim->loadedSourcePath(), error).lexically_normal();
  if (error) return std::nullopt;
  return RevisionSource{path, fingerprints.front()};
}

const BimModelCompareElement* ElementAt(const BimRevisionSnapshot& source, size_t index) {
  return index < source.elements.size() ? &source.elements[index] : nullptr;
}

bool HasPreview(const BimModelCompareElement* element) {
  return element && element->shapeAvailable && !element->triangles.empty() &&
         element->triangles.size() <= kMaxPreviewTriangles;
}

CompareLines BuildPreview(const BimModelCompareElement* element) {
  CompareLines lines;
  if (!HasPreview(element)) return lines;
  // Work in the element's own coordinates before applying its double-precision
  // placement. Site offsets may be large compared with individual edge lengths.
  bim_drawing::ElevationEdges edges({0.0, 1.0, 0.0}, false);
  for (const auto& triangle : element->triangles)
    edges.addTriangle(triangle);
  const glm::dmat4 placement = element->placementMeters.value_or(glm::dmat4(1.0));
  edges.emitFeatureEdges([&](const glm::dvec3& first, const glm::dvec3& last) {
    lines.push_back({glm::dvec3(placement * glm::dvec4(first, 1.0)),
                     glm::dvec3(placement * glm::dvec4(last, 1.0))});
  });
  return lines;
}

const char* FindingCode(BimModelCompareChangeKind kind) {
  using Kind = BimModelCompareChangeKind;
  switch (kind) {
  case Kind::Added: return "added";
  case Kind::Removed: return "removed";
  case Kind::ChangedType: return "type";
  case Kind::ChangedStorey: return "storey";
  case Kind::ChangedMaterial: return "material";
  case Kind::ChangedBounds: return "bounds";
  case Kind::ChangedPlacement: return "placement";
  case Kind::ChangedShape: return "shape";
  case Kind::ChangedProperty: return "property";
  case Kind::AmbiguousIdentity: return "ambiguous-identity";
  case Kind::PlacementUnavailable: return "placement-unavailable";
  case Kind::ShapeUnavailable: return "shape-unavailable";
  }
  throw std::logic_error("Unknown BIM comparison finding");
}

nlohmann::json SourceReport(const BimRevisionSnapshot& snapshot) {
  return {{"path", util::pathToUtf8(snapshot.path)},
          {"sha256", snapshot.fingerprint.digest},
          {"bytes", snapshot.fingerprint.byteSize},
          {"coordinateReference", snapshot.coordinateReference},
          {"diagnostic", snapshot.diagnostic}};
}

nlohmann::json ElementReport(const BimModelCompareElement* element) {
  if (!element) return nullptr;
  auto result = nlohmann::json{{"guid", element->guid}, {"sourceId", element->sourceId},
                              {"name", element->displayName}, {"class", element->ifcClass},
                              {"shapeAvailable", element->shapeAvailable}};
  if (element->placementMeters) {
    const auto& transform = *element->placementMeters;
    result["placementMetresColumnMajor"] = nlohmann::json::array();
    for (glm::length_t col = 0; col < 4; ++col)
      for (glm::length_t row = 0; row < 4; ++row)
        result["placementMetresColumnMajor"].push_back(transform[col][row]);
  }
  return result;
}

void ExportRevisionReport(const std::filesystem::path& path, const BimRevisionSnapshot& before,
                          const BimRevisionSnapshot& after, const BimModelCompareOptions& options,
                          const BimModelCompareResult& result) {
  if (!HasExtension(path, ".json"))
    throw std::runtime_error("Choose a .json path for the comparison report.");
  nlohmann::json report{
      {"schema", "container.bim-revision-comparison"},
      {"version", 1},
      {"baseline", SourceReport(before)},
      {"revision", SourceReport(after)},
      {"options", {{"identity", "IfcGlobalId"},
                   {"lengthToleranceMeters", options.lengthToleranceMeters},
                   {"angleToleranceRadians", options.angleToleranceRadians},
                   {"propertySet", options.propertySet.empty()
                       ? nlohmann::json(nullptr) : nlohmann::json(options.propertySet)}}},
      {"findings", nlohmann::json::array()}};
  for (const auto& finding : result.changes) {
    auto row = nlohmann::json{{"kind", FindingCode(finding.kind)}, {"identity", finding.identity},
                              {"baseline", ElementReport(ElementAt(before, finding.beforeIndex))},
                              {"revision", ElementReport(ElementAt(after, finding.afterIndex))},
                              {"beforeValue", finding.beforeValue}, {"afterValue", finding.afterValue}};
    if (!finding.propertyName.empty())
      row["property"] = {{"set", finding.propertySet}, {"name", finding.propertyName}};
    report["findings"].push_back(std::move(row));
  }
  util::writeFileAtomically(path, report.dump(2) + "\n");
}

} // namespace

struct RendererFrontend::BimRevisionComparison {
  struct Completed {
    std::shared_ptr<const BimRevisionSnapshot> snapshot;
    BimModelCompareResult result;
  };

  struct Preview {
    CompareLines before, after;
  };

  std::optional<RevisionSource> activeSource;
  std::optional<RevisionSource> jobSource;
  bool modelLoading{};
  bool capturingBaseline{};
  std::stop_source stop;
  std::future<Completed> job;
  std::shared_ptr<const BimRevisionSnapshot> baseline, revision;
  BimModelCompareOptions options;
  BimModelCompareResult result;
  std::optional<size_t> selected;
  ui::BimRevisionDisplay display{ui::BimRevisionDisplay::Both};
  bool isolated{};
  std::string diagnostic;
  bool diagnosticIsError{};

  CompareLines beforeLines, afterLines;
  CompareLines beforeRenderer, afterRenderer;
  double metresPerUnit{};
  glm::vec3 rootTranslation{};
  bool projected{};
  uint64_t maskRevision{};
  std::shared_ptr<const std::vector<uint8_t>> mask;
  // Intersect the comparison mask with the current viewpoint and playback
  // masks. Stable pointers keep draw-compaction and picking caches valid.
  std::shared_ptr<const std::vector<uint8_t>> inheritedMask, combinedMask;

  [[nodiscard]] bool hasRevisionCandidate() const {
    return baseline && activeSource &&
        (activeSource->path != baseline->path || activeSource->fingerprint != baseline->fingerprint);
  }

  void clearSelection() {
    selected.reset();
    isolated = false;
    beforeLines.clear();
    afterLines.clear();
    beforeRenderer.clear();
    afterRenderer.clear();
    projected = false;
  }

  bool clearRevision() {
    const bool hadMask = static_cast<bool>(mask);
    clearSelection();
    revision.reset();
    result = {};
    display = ui::BimRevisionDisplay::Both;
    mask.reset();
    inheritedMask.reset();
    combinedMask.reset();
    return hadMask;
  }

  [[nodiscard]] Preview previewFor(size_t index) const {
    if (!baseline || !revision || index >= result.changes.size())
      throw std::runtime_error("This comparison finding is no longer available.");
    const auto& row = result.changes[index];
    if (row.kind == BimModelCompareChangeKind::AmbiguousIdentity) return {};
    return {BuildPreview(ElementAt(*baseline, row.beforeIndex)),
            BuildPreview(ElementAt(*revision, row.afterIndex))};
  }

  void select(size_t index, Preview preview) {
    if (preview.before.empty() && preview.after.empty()) clearSelection();
    selected = index;
    beforeLines = std::move(preview.before);
    afterLines = std::move(preview.after);
    projected = false;
  }

  void select(size_t index) {
    if (selected != index) select(index, previewFor(index));
  }

  [[nodiscard]] glm::dvec3 rendererPoint(const glm::dvec3& point, double scale,
                                       const glm::dvec3& translation) const {
    return glm::dvec3(revision->projectMetersFromCommonWorld * glm::dvec4(point, 1.0)) / scale + translation;
  }

  bool refreshMask(const BimManager& bim) {
    std::shared_ptr<const std::vector<uint8_t>> next;
    const uint64_t revisionId = bim.metadataRevision();
    if (isolated && selected && revision) {
      auto show = std::make_shared<std::vector<uint8_t>>(bim.objectData().size(), 0u);
      const auto* after = ElementAt(*revision, result.changes[*selected].afterIndex);
      if (display != ui::BimRevisionDisplay::Before && HasPreview(after)) {
        for (const uint32_t index : bim.objectIndicesForGuid(after->guid)) {
          const auto metadata = bim.metadataForObject(index);
          if (index < show->size() && metadata && metadata->sourceId == after->sourceId)
            (*show)[index] = 1u;
        }
      }
      next = std::move(show);
    }
    if (mask == next || (mask && next && maskRevision == revisionId && *mask == *next))
      return false;
    maskRevision = revisionId;
    mask = std::move(next);
    inheritedMask.reset();
    combinedMask.reset();
    return true;
  }

  bool toRenderer(const BimManager& bim) {
    if (!revision || !selected) return false;
    const auto scale = bim.modelMetersPerRendererUnit();
    if (!scale || *scale <= 0.0 || !std::isfinite(*scale)) return false;
    const auto translation = bim.rootTranslation();
    if (!projected || metresPerUnit != *scale || rootTranslation != translation) {
      const glm::dvec3 rendererTranslation(translation);
      const auto convert = [&](const CompareLines& source, CompareLines& renderer) {
        renderer = source;
        for (auto& line : renderer) {
          for (auto& point : line) {
            point = rendererPoint(point, *scale, rendererTranslation);
          }
        }
      };
      convert(beforeLines, beforeRenderer);
      convert(afterLines, afterRenderer);
      projected = true;
      metresPerUnit = *scale;
      rootTranslation = translation;
    }
    return !beforeRenderer.empty() || !afterRenderer.empty();
  }
};

void RendererFrontend::publishBimRevisionComparisonUi() {
  if (!subs_.guiManager || !bimRevisionComparison_) return;
  const auto& comparison = *bimRevisionComparison_;
  ui::BimRevisionCompareUiState state;
  state.running = comparison.job.valid();
  state.canCaptureBaseline = comparison.activeSource && !comparison.modelLoading && !state.running;
  state.canCompare = state.canCaptureBaseline && comparison.hasRevisionCandidate();
  state.reportReady = bool(comparison.revision);
  state.selectedRow = comparison.selected;
  state.display = comparison.display;
  state.isolated = comparison.isolated;
  if (comparison.baseline) state.baselinePath = util::pathToUtf8(comparison.baseline->path);
  if (comparison.hasRevisionCandidate()) state.revisedPath = util::pathToUtf8(comparison.activeSource->path);
  state.diagnostic = comparison.diagnostic;
  state.diagnosticIsError = comparison.diagnosticIsError;
  if (state.diagnostic.empty() && !comparison.activeSource)
    state.diagnostic = "Open a single native IFC model with a verified source revision.";
  if (comparison.revision) {
    state.rows.reserve(comparison.result.changes.size());
    for (const auto& change : comparison.result.changes) {
      const auto* before = ElementAt(*comparison.baseline, change.beforeIndex);
      const auto* after = ElementAt(*comparison.revision, change.afterIndex);
      const auto* display = after ? after : before;
      const bool uniqueIdentity = change.kind != BimModelCompareChangeKind::AmbiguousIdentity;
      state.rows.push_back({change, display ? display->displayName : std::string{},
                            uniqueIdentity && HasPreview(before), uniqueIdentity && HasPreview(after)});
    }
  }
  subs_.guiManager->setBimRevisionCompareUiState(std::move(state));
}

void RendererFrontend::pollBimRevisionComparison() {
  if (!subs_.guiManager) return;
  bool publish = !bimRevisionComparison_;
  if (!bimRevisionComparison_) bimRevisionComparison_ = std::make_shared<BimRevisionComparison>();
  auto& state = *bimRevisionComparison_;
  const auto active = ActiveRevisionSource(subs_.bimManager.get());
  if (active != state.activeSource) {
    state.activeSource = active;
    if (state.revision && state.clearRevision()) ++bimRevisionVisibilityGeneration_;
    if (state.job.valid() && !state.capturingBaseline && active != state.jobSource)
      state.stop.request_stop();
    if (!state.job.valid()) {
      state.diagnostic.clear();
      state.diagnosticIsError = false;
    }
    publish = true;
  }
  const bool loading = modelLoadPending();
  if (state.modelLoading != loading) {
    state.modelLoading = loading;
    publish = true;
  }
  if (state.job.valid() && state.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    try {
      auto completed = state.job.get();
      if (!state.stop.stop_requested()) {
        if (state.clearRevision()) ++bimRevisionVisibilityGeneration_;
        if (state.capturingBaseline) {
          state.baseline = std::move(completed.snapshot);
          state.diagnostic = state.baseline->diagnostic;
        } else {
          state.revision = std::move(completed.snapshot);
          state.result = std::move(completed.result);
          state.diagnostic = state.revision->diagnostic;
          if (!state.baseline->diagnostic.empty() && state.baseline->diagnostic != state.diagnostic) {
            if (!state.diagnostic.empty()) state.diagnostic += "\n";
            state.diagnostic += state.baseline->diagnostic;
          }
        }
      }
      state.diagnosticIsError = false;
    } catch (const std::exception& error) {
      if (!state.stop.stop_requested()) {
        state.diagnostic = error.what();
        state.diagnosticIsError = true;
      }
    }
    if (state.stop.stop_requested()) {
      state.diagnostic = "Comparison cancelled.";
      state.diagnosticIsError = false;
    }
    state.jobSource.reset();
    publish = true;
  }
  if (state.mask && subs_.bimManager && state.maskRevision != subs_.bimManager->metadataRevision() &&
      state.refreshMask(*subs_.bimManager))
    ++bimRevisionVisibilityGeneration_;
  if (publish) publishBimRevisionComparisonUi();
}

void RendererFrontend::stopBimRevisionComparison() {
  if (!bimRevisionComparison_) return;
  bimRevisionComparison_->stop.request_stop();
  if (bimRevisionComparison_->job.valid()) bimRevisionComparison_->job.wait();
  bimRevisionComparison_.reset();
}

void RendererFrontend::processBimRevisionComparisonUi() {
  if (!subs_.guiManager || !bimRevisionComparison_) return;
  auto& gui = *subs_.guiManager;
  auto& state = *bimRevisionComparison_;
  const auto request = gui.consumeBimRevisionCompareUiRequests();
  if (!request.captureBaseline && !request.compare && !request.cancel && !request.clear &&
      !request.loadRevisedPath && !request.selectRow && !request.frameRow &&
      !request.display && !request.isolate && !request.exportPath)
    return;
  try {
    if (request.clear || request.cancel) {
      state.stop.request_stop();
      if (request.clear) {
        if (state.clearRevision()) ++bimRevisionVisibilityGeneration_;
        state.baseline.reset();
      }
      state.diagnostic = state.job.valid() ? "Cancelling comparison work…" : "";
      state.diagnosticIsError = false;
    }
    if (request.loadRevisedPath) {
      if (!HasExtension(util::pathFromUtf8(*request.loadRevisedPath), ".ifc"))
        throw std::runtime_error("Choose an IFC file for the revised model.");
      gui.queueModelLoadRequest(*request.loadRevisedPath, 1.0f, *request.loadRevisedPath);
    }
    if (request.captureBaseline || request.compare) {
      if (state.job.valid() || !state.activeSource || state.modelLoading ||
          (!request.captureBaseline && !state.hasRevisionCandidate()))
        throw std::runtime_error("Load the baseline and revised IFC files before comparing.");
      BimModelCompareOptions options;
      options.allowSourceIdFallback = false;
      options.reportUnavailableGeometry = true;
      if (request.compare && !request.captureBaseline) {
        options.lengthToleranceMeters = request.compare->lengthToleranceMeters;
        if (!std::isfinite(options.lengthToleranceMeters) || options.lengthToleranceMeters < kMinimumLengthTolerance ||
            options.lengthToleranceMeters > kMaximumLengthTolerance)
          throw std::runtime_error("Set the length tolerance between 0.001 mm and 1000 mm.");
        options.boundsTolerance = options.lengthToleranceMeters;
        options.propertySet = request.compare->propertySet;
      }
      state.stop = {};
      state.jobSource = state.activeSource;
      state.capturingBaseline = request.captureBaseline;
      const auto baseline = state.capturingBaseline ? nullptr : state.baseline;
      state.job = std::async(std::launch::async, [source = *state.jobSource, baseline,
                                                 options, stop = state.stop.get_token()] {
        auto snapshot = std::make_shared<const BimRevisionSnapshot>(
            LoadBimRevisionSnapshot(source.path, source.fingerprint, stop));
        BimModelCompareResult result;
        if (baseline) {
          if (baseline->coordinateReference != snapshot->coordinateReference)
            throw std::runtime_error("The IFC revisions use different coordinate references.");
          result = compareBimModels(baseline->elements, snapshot->elements, options, stop);
        }
        return BimRevisionComparison::Completed{std::move(snapshot), std::move(result)};
      });
      if (state.clearRevision()) ++bimRevisionVisibilityGeneration_;
      state.options = std::move(options);
      state.diagnostic = state.capturingBaseline ? "Reading the IFC baseline…" : "Comparing the IFC revisions…";
      state.diagnosticIsError = false;
    }
    struct PreparedFrame {
      CameraController::NavigationPivot pivot;
      std::optional<BimRevisionComparison::Preview> preview;
      std::optional<glm::dvec2> viewportNdc;
    };
    std::optional<PreparedFrame> frame;
    if (request.frameRow) {
      if (!state.revision || !state.activeSource || state.modelLoading || modelLoadPending() || !subs_.bimManager ||
          state.activeSource->path != state.revision->path || state.activeSource->fingerprint != state.revision->fingerprint)
        throw std::runtime_error("The IFC revision for this finding is no longer active.");
      if (!subs_.cameraController || !subs_.cameraController->camera())
        throw std::runtime_error("The viewport camera is unavailable.");
      if (renderSetupPreview_ && gltfAnimationCameraNode_)
        throw std::runtime_error("Deactivate the render setup before framing an IFC revision finding.");
      if (sensorCameraCapture_.camera || cameraPlacementViewActive() || neuralCaptureCamera_ || photoRegistrationCamera_)
        throw std::runtime_error("Exit the active camera preview before framing an IFC revision finding.");

      auto& staged = frame.emplace();
      if (state.selected != request.frameRow || request.selectRow)
        staged.preview = state.previewFor(*request.frameRow);
      const auto& before = staged.preview ? staged.preview->before : state.beforeLines;
      const auto& after = staged.preview ? staged.preview->after : state.afterLines;
      const auto scale = subs_.bimManager->modelMetersPerRendererUnit();
      if ((!scale || !std::isfinite(*scale) || *scale <= 0.0) || (before.empty() && after.empty()))
        throw std::runtime_error("This comparison finding has no geometry to frame.");
      const glm::dvec3 translation(subs_.bimManager->rootTranslation());
      glm::dvec3 lo(std::numeric_limits<double>::infinity()), hi(-std::numeric_limits<double>::infinity());
      constexpr auto maxCoordinate = double(std::numeric_limits<float>::max());
      for (const auto* side : {&before, &after}) {
        for (const auto& line : *side) {
          for (const auto& point : line) {
            const auto world = state.rendererPoint(point, *scale, translation);
            if (!glm::all(glm::lessThanEqual(glm::abs(world), glm::dvec3(maxCoordinate))))
              throw std::runtime_error("This comparison finding is outside the viewport coordinate range.");
            lo = glm::min(lo, world);
            hi = glm::max(hi, world);
          }
        }
      }
      const auto viewport = gui.workspaceLayout(false, false).center;
      const auto* main = ImGui::GetMainViewport();
      const glm::vec2 viewportSize(main->Size.x, main->Size.y);
      const glm::vec2 fit = viewportSize / glm::max(viewport.size, glm::vec2(1.0f));
      const float radius = static_cast<float>(glm::length(hi - lo) * 0.5) * std::max({1.0f, fit.x, fit.y});
      if (!std::isfinite(radius) || radius <= 0.0 || radius >= maxCoordinate)
        throw std::runtime_error("This comparison finding has no usable framing bounds.");
      staged.pivot = {.center = glm::vec3((lo + hi) * 0.5), .radius = radius, .valid = true};
      if (viewportSize.x > 0.0f && viewportSize.y > 0.0f) {
        const glm::vec2 origin(main->Pos.x, main->Pos.y);
        const glm::vec2 normalized = (viewport.position + viewport.size * 0.5f - origin) / viewportSize;
        staged.viewportNdc.emplace(2.0 * normalized.x - 1.0, 1.0 - 2.0 * normalized.y);
      }
    }
    if (request.selectRow) {
      if (state.selected == request.selectRow) state.clearSelection();
      else state.select(*request.selectRow);
    }
    if (frame && gltfAnimationCameraNode_) (void)setGltfCameraNode(std::nullopt);
    if (frame && frame->preview) state.select(*request.frameRow, std::move(*frame->preview));
    if (request.display) state.display = *request.display;
    if (request.isolate)
      state.isolated = *request.isolate && (!state.beforeLines.empty() || !state.afterLines.empty());
    if ((request.selectRow || request.frameRow || request.display || request.isolate) && subs_.bimManager &&
        state.refreshMask(*subs_.bimManager))
      ++bimRevisionVisibilityGeneration_;
    if (frame) {
      subs_.cameraController->setSelectionPivotOverride(frame->pivot);
      subs_.cameraController->frameNodeOrScene(scene::SceneGraph::kInvalidNode);
      if (frame->viewportNdc) {
        // The scene projection spans the framebuffer. Shift the framed
        // centre into the unobscured viewport while keeping its depth.
        auto& camera = *subs_.cameraController->camera();
        const auto extent = svc_.swapChainManager.extent();
        const glm::dmat4 projection(camera.viewProjection(
            static_cast<float>(extent.width) / std::max(extent.height, 1u)));
        const auto clip = projection * glm::dvec4(frame->pivot.center, 1.0);
        const auto target = glm::inverse(projection) * glm::dvec4(*frame->viewportNdc * clip.w, clip.z, clip.w);
        if (std::isfinite(target.w) && std::abs(target.w) > 1e-12)
          camera.setPosition(camera.position() + frame->pivot.center - glm::vec3(glm::dvec3(target) / target.w));
      }
      refreshCameraData();
      if (state.diagnosticIsError) state.diagnostic.clear();
      state.diagnosticIsError = false;
    }
    if (request.exportPath) {
      if (!state.baseline || !state.revision)
        throw std::runtime_error("Complete a revision comparison before exporting a report.");
      ExportRevisionReport(util::pathFromUtf8(*request.exportPath), *state.baseline,
                           *state.revision, state.options, state.result);
      gui.setStatusMessage("Saved IFC revision report to " + *request.exportPath);
    }
  } catch (const std::exception& error) {
    state.diagnostic = error.what();
    state.diagnosticIsError = true;
  }
  publishBimRevisionComparisonUi();
}

std::shared_ptr<const std::vector<uint8_t>> RendererFrontend::bimRevisionVisibility(
    std::shared_ptr<const std::vector<uint8_t>> inherited, uint64_t revision) const {
  if (!bimRevisionComparison_) return inherited;
  auto& state = *bimRevisionComparison_;
  if (!state.mask || state.maskRevision != revision) return inherited;
  if (!inherited) return state.mask;
  if (state.inheritedMask != inherited) {
    auto combined = std::make_shared<std::vector<uint8_t>>(*state.mask);
    for (size_t index = 0; index < std::min(combined->size(), inherited->size()); ++index)
      (*combined)[index] &= (*inherited)[index];
    state.inheritedMask = std::move(inherited);
    state.combinedMask = std::move(combined);
  }
  return state.combinedMask;
}

void RendererFrontend::drawBimRevisionComparison(const ui::GuiPanelBounds& viewport,
                                                  const glm::dmat4& viewProjection) {
  if (!bimRevisionComparison_ || !subs_.guiManager || !subs_.bimManager) return;
  auto& state = *bimRevisionComparison_;
  if (state.toRenderer(*subs_.bimManager))
    subs_.guiManager->drawBimRevisionCompareOverlay(viewport, viewProjection,
                                                    state.beforeRenderer, state.afterRenderer);
}

} // namespace container::renderer
