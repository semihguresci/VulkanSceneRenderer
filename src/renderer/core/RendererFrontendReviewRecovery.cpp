#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProjectRecovery.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>
#include <vector>

namespace container::renderer {
namespace {

using namespace std::chrono_literals;
using ManualStatus = util::ReviewProjectRecoveryManualStatus;
using Candidate = util::ReviewProjectRecoveryCandidate;
using Inspection = util::ReviewProjectRecoveryInspection;
using Writer = util::ReviewProjectRecoveryWriter;
using Command = ui::ReviewRecoveryCommand;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr auto kProbeInterval = 2s;
constexpr auto kCheckpointInterval = 15s;

template<class T>
bool Ready(std::future<T>& future) {
  return future.valid() && future.wait_for(0s) == std::future_status::ready;
}

struct CheckpointResult {
  util::ContentFingerprint signature;
  bool dirty{};
  bool cleared{};
  std::optional<Candidate> checkpoint;
  std::string diagnostic;
};

std::string TimeLabel(int64_t epochMilliseconds) {
  const auto time = std::chrono::sys_time<std::chrono::milliseconds>{
      std::chrono::milliseconds{epochMilliseconds}};
  return std::format("{:%Y-%m-%d %H:%M:%S} UTC", std::chrono::floor<std::chrono::seconds>(time));
}

std::string ManualStatusText(ManualStatus status) {
  switch (status) {
    case ManualStatus::Untitled: return "Unsaved review. Use Save Project As to keep the recovered edits.";
    case ManualStatus::Unchanged: return "The original manual project revision is still available.";
    case ManualStatus::Changed: return "The manual project changed. Recover into a new project and use Save Project As.";
    case ManualStatus::Missing: return "The manual project file is missing. Use Save Project As.";
    case ManualStatus::Unreadable: return "The manual project file could not be read. Use Save Project As.";
    case ManualStatus::Unverified: return "The manual project revision is unverified. Use Save Project As.";
  }
  return {};
}

ui::ReviewRecoveryInspection DescribeInspection(const Candidate& candidate, const Inspection& inspection) {
  ui::ReviewRecoveryInspection report{.candidateId = candidate.id,
                                      .diagnostic = ManualStatusText(inspection.manualStatus)};
  for (const auto& source : inspection.sources) {
    if (source.status == util::ReviewProjectSourceStatus::Identical) continue;
    report.sourceIssues.push_back(util::pathToUtf8(source.problemPath.empty() ? source.path : source.problemPath)
                                  + " · " + source.message);
  }
  return report;
}

bool SamePath(const fs::path& a, const fs::path& b) {
  std::error_code error;
  return a == b || (!a.empty() && !b.empty() && fs::equivalent(a, b, error));
}

bool HasUntitledReviewContent(const util::ReviewProject& project) {
  return project.takeoff || !project.coordinationChecks.empty() || !project.sceneObjects.nodes.empty() ||
      !project.measurements.empty() || !project.inspectionChecks.empty() ||
      (project.cameraLayout && (!project.cameraLayout->tiles.empty() || project.cameraLayout->sessionAsset));
}

// Like ReviewObjectSession, compare the authored occurrence and local transform.
// Resolving an attachment against a moved native model updates its fallback
// automatically. Keep the actual fallback in every recoverable checkpoint.
util::ContentFingerprint RecoverySignature(util::ReviewProject& snapshot) {
  const auto identity = util::ReviewSceneAttachment{}.fallbackWorld;
  std::vector<std::pair<util::ReviewSceneAttachment*, std::array<double, 16>>> observed;
  for (auto& node : snapshot.sceneObjects.nodes) {
    if (!node.attachment) continue;
    observed.emplace_back(&*node.attachment, node.attachment->fallbackWorld);
    node.attachment->fallbackWorld = identity;
  }
  auto signature = util::FingerprintReviewProject(snapshot);
  for (auto& [attachment, world] : observed) attachment->fallbackWorld = world;
  return signature;
}

} // namespace

struct RendererFrontend::ReviewRecoveryState {
  fs::path root;
  util::ReviewProjectRecoveryBase base;
  std::shared_ptr<Writer> writer;
  std::optional<util::ContentFingerprint> baseline;
  std::optional<util::ContentFingerprint> storedSignature;
  std::optional<Candidate> lastCheckpoint;
  std::optional<Candidate> recoveredFrom;
  bool dirty{};
  bool recovered{};
  Clock::time_point nextProbe{};
  Clock::time_point writtenAt{};
  std::future<CheckpointResult> checkpoint;
  std::future<std::vector<Candidate>> discovery;
  std::future<Inspection> inspection;
  std::vector<Candidate> candidates;
  std::optional<Candidate> inspecting;
  std::optional<ui::ReviewRecoveryInspection> displayedInspection;
  bool applyingInspection{};
  bool offerOnDiscovery{};
  bool offerOnStartup{};
  std::string checkpointDiagnostic;
  std::string browserDiagnostic;

  void discover(bool offer = false) {
    if (discovery.valid()) return;
    offerOnDiscovery = offer;
    discovery = std::async(std::launch::async, [directory = root] {
      return util::FindReviewProjectRecovery(directory);
    });
  }

  void retireRecoveredCheckpoint() {
    if (!recoveredFrom) return;
    try {
      util::DiscardReviewProjectRecovery(root, *recoveredFrom);
      recoveryRemoved(recoveredFrom->id);
      recoveredFrom.reset();
    } catch (const std::exception& error) {
      browserDiagnostic = "The previous recovery session could not be removed. " + std::string(error.what());
    }
  }

  void recoveryRemoved(const std::string& id) {
    std::erase_if(candidates, [&](const Candidate& entry) { return entry.id == id; });
    if (displayedInspection && displayedInspection->candidateId == id)
      displayedInspection.reset();
  }

  void settle(bool wait) {
    if (!checkpoint.valid() || (!wait && !Ready(checkpoint))) return;
    try {
      const auto result = checkpoint.get();
      if (!baseline && !recovered && !result.dirty) baseline = result.signature;
      dirty = result.dirty;
      checkpointDiagnostic = result.diagnostic;
      if (result.checkpoint) {
        storedSignature = result.signature;
        lastCheckpoint = result.checkpoint;
        writtenAt = Clock::now();
        retireRecoveredCheckpoint();
      } else if (result.cleared) {
        storedSignature.reset();
        lastCheckpoint.reset();
      }
    } catch (const std::exception& error) {
      checkpointDiagnostic = "Review checkpoint unavailable. " + std::string(error.what());
    }
  }

  void resetDraft() {
    // The old writer's complete dirty checkpoints remain available once
    // its lease is released. Clean streams contain no recoverable changes.
    writer.reset();
    baseline.reset();
    storedSignature.reset();
    lastCheckpoint.reset();
    recoveredFrom.reset();
    dirty = recovered = false;
    nextProbe = Clock::now() + kProbeInterval;
    writtenAt = {};
    checkpointDiagnostic.clear();
  }
};

void RendererFrontend::initializeReviewRecovery() {
  if (!subs_.guiManager || (!svc_.config.windowVisible && svc_.config.reviewRecoveryDirectory.empty())) return;
  try {
    const auto requested = util::pathFromUtf8(svc_.config.reviewRecoveryDirectory);
    auto root = requested.empty() ? util::DefaultReviewProjectRecoveryRoot() : fs::absolute(requested);
    if (root.empty()) return;
    reviewRecovery_ = std::make_shared<ReviewRecoveryState>();
    reviewRecovery_->root = root.lexically_normal();
    reviewRecovery_->discover(true);
    if (svc_.config.reviewProjectPath.empty()) beginReviewRecoveryContext({});
  } catch (const std::exception& error) {
    if (reviewRecovery_) reviewRecovery_->browserDiagnostic = "Project Recovery unavailable. " + std::string(error.what());
    else subs_.guiManager->setStatusMessage("Project Recovery unavailable. " + std::string(error.what()));
  }
}

bool RendererFrontend::offerRecoveryForUnavailableStartupProject(const fs::path& path, std::string_view error) {
  if (!reviewRecovery_) return false;
  auto& state = *reviewRecovery_;
  try {
    if (state.discovery.valid()) state.candidates = state.discovery.get();
    const auto project = fs::absolute(path).lexically_normal();
    if (std::ranges::none_of(state.candidates, [&](const Candidate& candidate) {
          return SamePath(project, candidate.base.manualProjectPath);
        }))
      return false;
    state.offerOnDiscovery = false;
    state.offerOnStartup = true;
    state.browserDiagnostic = "The startup project could not be opened. " + std::string(error);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

void RendererFrontend::beginReviewRecoveryContext(const util::ReviewProjectRecoveryBase& base,
                                                  const Candidate* recovered) {
  if (!reviewRecovery_) return;
  auto& state = *reviewRecovery_;
  state.settle(true);
  state.resetDraft();
  state.base = base;
  if (recovered) {
    state.recoveredFrom = *recovered;
    state.dirty = state.recovered = true;
    return;
  }
  try {
    if (reviewProject_ || reviewInspection_ || !activePrimaryModelPath_.empty() || !activeAuxiliaryModelPath_.empty()) {
      auto snapshot = captureReviewProjectRecoverySnapshot();
      state.baseline = RecoverySignature(snapshot);
    }
  } catch (const std::exception& error) {
    state.checkpointDiagnostic = "Review checkpoint unavailable. " + std::string(error.what());
  }
}

void RendererFrontend::guardReviewRecoverySaveTarget(const fs::path& path) const {
  if (!reviewRecovery_ || !reviewRecovery_->recovered ||
      !SamePath(path, reviewRecovery_->base.manualProjectPath)) return;
  const auto& expected = reviewRecovery_->base.manualFingerprint;
  std::optional<util::ContentFingerprint> actual;
  try {
    actual = util::FingerprintFileContent(path);
  } catch (const std::exception&) {}
  if (!expected || actual != expected)
    throw std::runtime_error("The original project revision differs from this recovery session. Use Save Project As with a new path.");
}

void RendererFrontend::onReviewProjectManuallySaved(const util::ReviewProjectRecoveryBase& base,
                                                    const util::ReviewProject& saved) {
  if (!reviewRecovery_) return;
  auto& state = *reviewRecovery_;
  state.settle(true);
  // The manual manifest is already durable. A cleanup failure can leave
  // recovery files behind but must never turn this save into a failed save.
  std::string diagnostic;
  try {
    if (state.writer) state.writer->discard();
  } catch (const std::exception& error) {
    diagnostic = "Project saved. Recovery cleanup failed. " + std::string(error.what());
  }
  state.retireRecoveredCheckpoint();
  state.resetDraft();
  state.base = base;
  state.checkpointDiagnostic = std::move(diagnostic);
  try {
    auto recoveryBaseline = saved;
    // Recovery snapshots omit the live playback cursors used by manual Save.
    captureReviewSceneObjects(recoveryBaseline, false);
    captureReviewCameraLayout(recoveryBaseline, false);
    state.baseline = RecoverySignature(recoveryBaseline);
  } catch (const std::exception& error) {
    state.checkpointDiagnostic = "Project saved. The recovery baseline is unavailable. " + std::string(error.what());
  }
}

void RendererFrontend::updateReviewRecovery(bool force) {
  if (!reviewRecovery_ || !ifcFederationWorkspaceKey().empty()) return;
  auto& state = *reviewRecovery_;
  state.settle(force);
  const auto now = Clock::now();
  if (state.checkpoint.valid() || (!force && (modelLoadPending() || now < state.nextProbe)))
    return;
  const bool hasProjectContext = reviewProject_ || reviewInspection_;
  const bool hasRecovery = state.dirty || state.storedSignature.has_value();
  if (!hasProjectContext && activePrimaryModelPath_.empty() && activeAuxiliaryModelPath_.empty() &&
      !hasReviewSceneObjects() && !hasReviewCameraLayout() && !hasRecovery)
    return;
  state.nextProbe = now + kProbeInterval;
  try {
    auto snapshot = captureReviewProjectRecoverySnapshot();
    const bool untitledContent = HasUntitledReviewContent(snapshot);
    const bool hasContent = hasProjectContext || !snapshot.sources.empty() || untitledContent;
    if (!hasContent && !hasRecovery) return;
    if (!state.writer) state.writer = std::make_shared<Writer>(state.root);
    const bool due = force || !state.lastCheckpoint || now - state.writtenAt >= kCheckpointInterval;
    state.checkpoint = std::async(std::launch::async,
        [writer = state.writer, base = state.base, baseline = state.baseline, stored = state.storedSignature,
         recovered = state.recovered, due, hasContent, untitledContent, project = std::move(snapshot)]() mutable {
          CheckpointResult result;
          result.signature = RecoverySignature(project);
          result.dirty = recovered || (hasContent && (baseline ? *baseline != result.signature : untitledContent));
          try {
            if (result.dirty && due && stored != result.signature)
              result.checkpoint = writer->checkpoint(project, base);
            else if (!result.dirty && stored) {
              writer->discard();
              result.cleared = true;
            }
          } catch (const std::exception& error) {
            result.diagnostic = "Review checkpoint unavailable. " + std::string(error.what());
          }
          return result;
        });
    if (force) state.settle(true);
  } catch (const std::exception& error) {
    state.checkpointDiagnostic = "Review checkpoint unavailable. " + std::string(error.what());
  }
}

void RendererFrontend::processReviewRecoveryUi() {
  if (!subs_.guiManager) return;
  ui::ReviewRecoveryUiState display;
  display.nativeSceneDirty = nativeSceneDirty();
  display.dirty = reviewObjectsDirty() || (ifcFederationWorkspaceKey().empty() &&
                                          (bimTakeoffDirty_ || coordinationDirty_));
  if (!reviewRecovery_) {
    subs_.guiManager->setReviewRecoveryUiState(std::move(display));
    return;
  }
  auto& state = *reviewRecovery_;
  auto& gui = *subs_.guiManager;
  try {
    if (Ready(state.discovery)) {
      state.candidates = state.discovery.get();
      state.offerOnStartup = (state.offerOnStartup || state.offerOnDiscovery) && !state.candidates.empty();
      state.offerOnDiscovery = false;
    }
    if (Ready(state.inspection) && !modelLoadPending()) {
      const Candidate candidate = std::move(*state.inspecting);
      state.inspecting.reset();
      auto inspection = state.inspection.get();
      state.displayedInspection = DescribeInspection(candidate, inspection);
      if (state.applyingInspection) {
        const auto target = inspection.manualStatus == ManualStatus::Unchanged
            ? candidate.base.manualProjectPath : fs::path{};
        installReviewProjectSnapshot(std::move(inspection.project), target);
        beginReviewRecoveryContext(candidate.base, &candidate);
        state.offerOnStartup = false;
        gui.setStatusMessage(target.empty() ? "Recovered review edits. Use Save Project As."
                                             : "Recovered review edits. Use Save Project to keep them.");
      }
    }
    if (const auto request = gui.consumeReviewRecoveryRequest()) {
      state.browserDiagnostic.clear();
      if (request->command == Command::Dismiss) {
        state.offerOnStartup = false;
      } else if (request->command == Command::Refresh) {
        state.discover();
      } else if (!state.inspection.valid() && !modelLoadPending()) {
        const auto selected = std::ranges::find(state.candidates, request->candidateId, &Candidate::id);
        if (selected == state.candidates.end()) throw std::runtime_error("The selected checkpoint is unavailable.");
        if (request->command == Command::Discard) {
          const auto discarded = *selected;
          util::DiscardReviewProjectRecovery(state.root, discarded);
          state.recoveryRemoved(discarded.id);
          state.offerOnStartup = false;
        } else {
          state.inspecting = *selected;
          state.applyingInspection = request->command == Command::Recover;
          state.inspection = std::async(std::launch::async, [directory = state.root, candidate = *selected] {
            return util::InspectReviewProjectRecovery(directory, candidate);
          });
        }
      }
    }
  } catch (const std::exception& error) {
    state.browserDiagnostic = "Project Recovery: " + std::string(error.what());
  }

  updateReviewRecovery();
  display.busy = state.discovery.valid() || state.inspection.valid() || modelLoadPending();
  display.offerOnStartup = state.offerOnStartup;
  display.dirty = display.dirty || state.dirty;
  display.recovered = state.recovered;
  display.diagnostic = state.browserDiagnostic.empty() ? state.checkpointDiagnostic : state.browserDiagnostic;
  display.inspection = state.displayedInspection;
  for (const auto& candidate : state.candidates) {
    const auto& path = candidate.base.manualProjectPath;
    auto diagnostic = candidate.unavailableReason;
    if (diagnostic.empty() && candidate.fellBack)
      diagnostic = "The newest checkpoint was incomplete or damaged. This is the last complete checkpoint.";
    display.candidates.push_back({candidate.id, path.empty() ? "Untitled review" : util::pathToUtf8(path.filename()),
        util::pathToUtf8(path), TimeLabel(candidate.epochMilliseconds), std::move(diagnostic),
        !candidate.unavailableReason.empty()});
  }
  gui.setReviewRecoveryUiState(std::move(display));
}

void RendererFrontend::finishReviewRecovery(bool clean) noexcept {
  if (!reviewRecovery_) return;
  try {
    if (clean) updateReviewRecovery(true);
    reviewRecovery_->settle(true);
  } catch (const std::exception&) {}
  reviewRecovery_.reset();
}

void RendererFrontend::appendReviewRecoveryTelemetry(nlohmann::json& output) const {
  output["nativeSceneDirty"] = nativeSceneDirty();
  if (!reviewRecovery_) return;
  const auto& state = *reviewRecovery_;
  auto& json = output["reviewRecovery"];
  json["dirty"] = state.dirty;
  json["recovered"] = state.recovered;
  json["offerOnStartup"] = state.offerOnStartup;
  json["lastCheckpointSequence"] = state.lastCheckpoint ? state.lastCheckpoint->sequence : uint64_t{0};
  json["base"] = util::pathToUtf8(state.base.manualProjectPath);
  json["checkpointDiagnostic"] = state.checkpointDiagnostic;
  json["browserDiagnostic"] = state.browserDiagnostic;
  auto& rows = json["candidates"] = nlohmann::json::array();
  for (const auto& candidate : state.candidates) {
    rows.push_back({{"id", candidate.id}, {"sequence", candidate.sequence},
                    {"base", util::pathToUtf8(candidate.base.manualProjectPath)}, {"fellBack", candidate.fellBack}});
    if (!candidate.unavailableReason.empty()) rows.back()["unavailableReason"] = candidate.unavailableReason;
  }
  if (state.displayedInspection)
    json["inspection"] = {{"id", state.displayedInspection->candidateId},
                          {"diagnostic", state.displayedInspection->diagnostic},
                          {"sourceIssues", state.displayedInspection->sourceIssues}};
}

} // namespace container::renderer
