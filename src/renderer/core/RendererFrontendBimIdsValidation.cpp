#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/bim/BimManager.h"
#include "Container/utility/BcfViewpoint.h"
#include "Container/utility/BimIdsReport.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <stdexcept>

namespace container::renderer {
namespace {

namespace ids = util::ids;

struct IdsModelRevision {
  std::filesystem::path path;
  util::ContentFingerprint fingerprint;
  uint64_t metadataRevision{};
  bool operator==(const IdsModelRevision&) const = default;
};

bool HasExtension(const std::filesystem::path& path, std::string_view extension) {
  auto actual = util::pathToUtf8(path.extension());
  std::ranges::transform(actual, actual.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
  });
  return actual == extension;
}

std::optional<IdsModelRevision> ActiveIdsModel(const BimManager* bim) {
  if (!bim || !bim->hasScene() || !HasExtension(bim->loadedSourcePath(), ".ifc"))
    return std::nullopt;
  const auto fingerprints = bim->modelSourceFingerprints();
  if (fingerprints.size() != 1 || fingerprints.front().digest.empty())
    return std::nullopt;
  std::error_code error;
  const auto path = std::filesystem::absolute(bim->loadedSourcePath(), error).lexically_normal();
  if (error) return std::nullopt;
  return IdsModelRevision{path, fingerprints.front(), bim->metadataRevision()};
}

ui::BimIdsUiFindingStatus FindingStatus(ids::Outcome outcome, std::string_view reason) {
  switch (outcome) {
  case ids::Outcome::Pass:
    if (reason == "no-applicable-elements" || reason == "no-prohibited-elements")
      return ui::BimIdsUiFindingStatus::NotApplicable;
    return ui::BimIdsUiFindingStatus::Passed;
  case ids::Outcome::Fail: return ui::BimIdsUiFindingStatus::Failed;
  case ids::Outcome::InvalidIds: return ui::BimIdsUiFindingStatus::Invalid;
  case ids::Outcome::Unsupported: return ui::BimIdsUiFindingStatus::Unsupported;
  }
  return ui::BimIdsUiFindingStatus::Unsupported;
}

std::string_view ReviewOutcome(ids::Outcome outcome) {
  switch (outcome) {
  case ids::Outcome::Pass: return "Passed";
  case ids::Outcome::Fail: return "Failed";
  case ids::Outcome::InvalidIds: return "Invalid IDS";
  case ids::Outcome::Unsupported: return "Unsupported evaluation";
  }
  return "Unsupported evaluation";
}

struct FindingTarget {
  uint32_t object{};
  bool uniqueGuid{};
};

std::optional<FindingTarget> FindTarget(const BimManager& bim, const ids::Finding& finding) {
  if (finding.outcome != ids::Outcome::Fail || (finding.sourceId.empty() && finding.guid.empty()))
    return std::nullopt;
  const auto indices = finding.sourceId.empty() ? bim.objectIndicesForGuid(finding.guid)
                                               : bim.objectIndicesForSourceId(finding.sourceId);
  std::optional<uint32_t> selected, occurrence;
  std::string_view sourceId;
  for (const uint32_t index : indices) {
    const auto metadata = bim.metadataForObject(index);
    if (!metadata || (!finding.sourceId.empty() && metadata->sourceId != finding.sourceId) ||
        (!finding.guid.empty() && metadata->guid != finding.guid))
      continue;
    if (selected && sourceId != metadata->sourceId) return std::nullopt;
    sourceId = metadata->sourceId;
    if (!selected) selected = index;
    const auto surface = bim.measurementSurfaceOccurrenceForObject(index);
    if (surface != std::numeric_limits<uint32_t>::max()) {
      if (occurrence && *occurrence != surface) return std::nullopt;
      occurrence = surface;
    }
  }
  if (!selected) return std::nullopt;
  const bool uniqueGuid = !finding.guid.empty() && std::ranges::all_of(
      bim.objectIndicesForGuid(finding.guid), [&](uint32_t index) {
        const auto item = bim.metadataForObject(index);
        return item && item->sourceId == sourceId;
      });
  return FindingTarget{*selected, uniqueGuid};
}

struct IdsFindingLocation {
  const ids::SpecificationResult* spec{};
  const ids::Finding* finding{};
};

IdsFindingLocation LocateFinding(const ids::Report& report, size_t row) {
  if (row < report.diagnostics.size()) return {};
  row -= report.diagnostics.size();
  for (const auto& spec : report.specifications) {
    if (row < spec.findings.size()) return {&spec, &spec.findings[row]};
    row -= spec.findings.size();
  }
  return {};
}

} // namespace

struct RendererFrontend::BimIdsReview {
  std::optional<IdsModelRevision> model;
  bool loadingModel{};
  std::string idsPath;
  std::stop_source stop;
  std::future<ids::ValidationRun> job;
  std::optional<ids::ValidationRun> result;
  std::optional<size_t> selected;
  std::string diagnostic;
  bool diagnosticIsError{};
};

void RendererFrontend::publishBimIdsValidationUi() {
  if (!subs_.guiManager || !bimIdsReview_) return;
  const auto& review = *bimIdsReview_;
  ui::BimIdsValidationUiState state;
  state.running = review.job.valid();
  state.canRun = review.model && !review.idsPath.empty() && !review.loadingModel && !state.running;
  state.reportReady = bool(review.result);
  state.selectedFinding = review.selected;
  state.idsPath = review.idsPath;
  state.diagnostic = review.diagnostic;
  state.diagnosticIsError = review.diagnosticIsError;
  if (review.model) state.modelPath = util::pathToUtf8(review.model->path);
  else if (state.diagnostic.empty()) state.diagnostic = "Open a single native IFC model to check its information requirements.";
  if (review.result) {
    const auto& report = review.result->report;
    state.outcome = ReviewOutcome(report.outcome);
    const BimManager* bim = review.model && !review.loadingModel ? subs_.bimManager.get() : nullptr;
    for (const auto& diagnostic : report.diagnostics) {
      auto& row = state.findings.emplace_back();
      row.status = FindingStatus(diagnostic.outcome, diagnostic.reason);
      row.specificationName = "IDS file";
      row.reason = diagnostic.message;
      if (diagnostic.line > 0)
        row.reason += " (line " + std::to_string(diagnostic.line) + ")";
    }
    for (const auto& spec : report.specifications) {
      for (const auto& finding : spec.findings) {
        auto& row = state.findings.emplace_back();
        row.status = FindingStatus(finding.outcome, finding.reason);
        row.specificationName = spec.name;
        row.specificationId = spec.id;
        if (finding.requirementIndex)
          row.requirementId = ids::RequirementIdentifier(spec, *finding.requirementIndex);
        row.facet = finding.facet;
        row.expected = finding.expected;
        row.observed = finding.observed;
        row.reason = finding.message;
        row.elementName = finding.elementName;
        row.elementIdentity = finding.guid;
        if (!finding.sourceId.empty()) {
          if (!row.elementIdentity.empty()) row.elementIdentity += " / ";
          row.elementIdentity += finding.sourceId;
        }
        if (bim) {
          if (const auto target = FindTarget(*bim, finding)) {
            row.canFrame = true;
            row.canExportBcf = target->uniqueGuid;
          }
        }
      }
    }
  }
  subs_.guiManager->setBimIdsValidationUiState(std::move(state));
}

void RendererFrontend::pollBimIdsValidation() {
  if (!subs_.guiManager) return;
  bool publish = !bimIdsReview_;
  if (!bimIdsReview_) bimIdsReview_ = std::make_shared<BimIdsReview>();
  auto& review = *bimIdsReview_;
  const auto model = ActiveIdsModel(subs_.bimManager.get());
  if (review.model != model) {
    if (review.job.valid()) review.stop.request_stop();
    review.model = model;
    review.result.reset();
    review.selected.reset();
    review.diagnostic.clear();
    review.diagnosticIsError = false;
    publish = true;
  }
  const bool loadingModel = modelLoadPending();
  if (review.loadingModel != loadingModel) {
    review.loadingModel = loadingModel;
    publish = true;
  }
  if (review.job.valid() && review.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    try {
      auto result = review.job.get();
      if (!review.stop.stop_requested()) {
        review.result = std::move(result);
        review.diagnostic.clear();
        review.diagnosticIsError = false;
      }
    } catch (const std::exception& error) {
      if (!review.stop.stop_requested()) {
        review.diagnostic = error.what();
        review.diagnosticIsError = true;
      }
    }
    if (review.stop.stop_requested()) {
      review.diagnostic = review.idsPath.empty() ? "" : "IDS validation cancelled.";
      review.diagnosticIsError = false;
    }
    publish = true;
  }
  if (publish) publishBimIdsValidationUi();
}

void RendererFrontend::stopBimIdsValidation() {
  if (!bimIdsReview_) return;
  bimIdsReview_->stop.request_stop();
  if (bimIdsReview_->job.valid()) bimIdsReview_->job.wait();
  bimIdsReview_.reset();
}

void RendererFrontend::processBimIdsValidationUi() {
  if (!bimIdsReview_ || !subs_.guiManager) return;
  auto& review = *bimIdsReview_;
  auto& gui = *subs_.guiManager;
  const auto request = gui.consumeBimIdsValidationUiRequests();
  if (!request.loadIdsPath && !request.run && !request.cancel && !request.clear &&
      !request.selectFinding && !request.frameFinding && !request.exportJsonPath && !request.exportBcfPath)
    return;
  try {
    if (request.clear || request.loadIdsPath) {
      std::string next = request.loadIdsPath.value_or(std::string{});
      if (request.loadIdsPath) {
        const auto path = util::pathFromUtf8(next);
        if (!HasExtension(path, ".ids") || !std::filesystem::is_regular_file(path))
          throw std::runtime_error("Choose an existing .ids file.");
      }
      if (review.job.valid()) review.stop.request_stop();
      review.idsPath = std::move(next);
      review.result.reset();
      review.selected.reset();
      review.diagnostic.clear();
      review.diagnosticIsError = false;
    }
    if (request.cancel && review.job.valid()) {
      review.stop.request_stop();
      review.diagnostic = "Cancelling IDS validation…";
      review.diagnosticIsError = false;
    }
    if (request.run) {
      if (!review.model || review.loadingModel || review.idsPath.empty() || review.job.valid())
        throw std::runtime_error("Load an IFC model and choose an IDS file to start validation.");
      review.stop = {};
      review.job = std::async(std::launch::async, [model = *review.model, idsPath = util::pathFromUtf8(review.idsPath),
                                                 stop = review.stop.get_token()] {
        return ids::ValidateFiles(model.path, idsPath, model.fingerprint, stop);
      });
      review.result.reset();
      review.selected.reset();
      review.diagnostic = "Checking IFC information requirements…";
      review.diagnosticIsError = false;
    }
    if (request.selectFinding && review.result) review.selected = request.selectFinding;
    if (request.frameFinding || request.exportBcfPath) {
      if (!review.result || !review.model || review.loadingModel || !subs_.bimManager)
        throw std::runtime_error("The IFC model for this finding is no longer active.");
      const auto row = request.frameFinding ? request.frameFinding : review.selected;
      const auto location = row ? LocateFinding(review.result->report, *row) : IdsFindingLocation{};
      const auto target = location.finding ? FindTarget(*subs_.bimManager, *location.finding) : std::nullopt;
      if (!target) throw std::runtime_error("The finding has no unique drawable IFC occurrence.");
      if (request.frameFinding) {
        focusBimObject(target->object);
        review.diagnostic.clear();
        review.diagnosticIsError = false;
      }
      if (request.exportBcfPath) {
        const auto path = util::pathFromUtf8(*request.exportBcfPath);
        if (!target->uniqueGuid || !HasExtension(path, ".bcfv"))
          throw std::runtime_error("Choose a .bcfv destination for a finding with a unique IFC GlobalId.");
        const auto metadata = subs_.bimManager->metadataForObject(target->object);
        if (!metadata) throw std::runtime_error("The IFC occurrence for this finding is no longer active.");
        const auto& finding = *location.finding;
        auto snapshot = currentViewpointSnapshot(false);
        snapshot.label = "IDS " + location.spec->name + " / " + finding.message;
        snapshot.selectedBimObjectIndex = target->object;
        snapshot.selectedBimGuid = metadata->guid;
        snapshot.selectedBimSourceId = metadata->sourceId;
        snapshot.selectedBimType = metadata->type;
        snapshot.additionalBimSelections.clear();
        ui::bcf::BcfViewpointMarkup markup;
        const auto bounds = subs_.bimManager->elementBoundsForObject(target->object);
        markup.pins.push_back({
            .guid = ui::bcf::StablePinGuid(metadata->guid, metadata->sourceId, snapshot.label),
            .label = snapshot.label, .hasLocation = bounds.valid,
            .location = (bounds.min + bounds.max) * 0.5f,
            .ifcGuid = std::string(metadata->guid), .sourceId = std::string(metadata->sourceId)});
        if (!ui::bcf::SaveVisualizationInfo(snapshot, markup, path))
          throw std::runtime_error("Could not save the IDS finding viewpoint.");
        gui.setStatusMessage("Saved IDS finding viewpoint to " + *request.exportBcfPath);
      }
    }
    if (request.exportJsonPath) {
      if (!review.result) throw std::runtime_error("Complete IDS validation before exporting a report.");
      ids::WriteReport(util::pathFromUtf8(*request.exportJsonPath), *review.result);
      gui.setStatusMessage("Saved IDS report to " + *request.exportJsonPath);
    }
  } catch (const std::exception& error) {
    review.diagnostic = error.what();
    review.diagnosticIsError = true;
  }
  publishBimIdsValidationUi();
}

} // namespace container::renderer
