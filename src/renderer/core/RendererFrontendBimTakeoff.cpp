#include "Container/renderer/core/RendererFrontend.h"

#include "Container/geometry/IfcFederation.h"
#include "Container/geometry/IfcFederationIdentity.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/temporal/TemporalCapture.h"
#include "Container/utility/BimAnalysisJob.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <istream>
#include <set>
#include <stdexcept>

namespace container::renderer {
namespace {

using Command = ui::BimTakeoffCommand;
using Action = Command::Action;
using Replay = temporal::CaptureBimTakeoff;
using Products = std::vector<util::BimTakeoffSource>;
using Choices = std::vector<ui::BimTakeoffChoice>;
using Result = util::BimTakeoffResult;
using Record = util::BimTakeoffRecord;
using Clock = std::chrono::steady_clock;
using Stamps = std::vector<std::filesystem::file_time_type>;

std::vector<util::IfcQuantityProduct> ReadQuantities(
    const std::filesystem::path& path, const util::BimTakeoffRevision& revision, std::stop_token stop) {
  // Parse precisely the bytes that produced the loaded revision. No tessellation
  // or viewport-dependent mesh/visibility traversal enters the takeoff.
  std::string bytes;
  const auto fingerprint = util::FingerprintFileWhileReading(path, [&](std::istream& stream) {
    std::array<char, 65536> block;
    while (stream) {
      util::checkModelImportCancellation(stop);
      stream.read(block.data(), block.size());
      bytes.append(block.data(), static_cast<size_t>(stream.gcount()));
      if (bytes.size() > revision.fingerprint.byteSize)
        throw std::runtime_error("IFC grew on disk. Reload the source before computing.");
    }
  }, stop);
  if (fingerprint != revision.fingerprint)
    throw std::runtime_error("IFC changed on disk. Reload the source before computing.");
  return geometry::ifc::LoadQuantityProductsFromStep(bytes, stop);
}

} // namespace

struct RendererFrontend::BimTakeoffSession {
  struct Input {
    TakeoffInputs sources;
    std::optional<util::BimTakeoffDefinition> definition;
    std::shared_ptr<const Record> previous;
  };
  struct Output {
    std::shared_ptr<const Choices> choices;
    std::shared_ptr<const Result> result;
    Stamps stamps;
    std::optional<Command> handoff;
  };
  using Job = util::BimAnalysisJob<Input, uint64_t, Output>;
  Job job;
  TakeoffInputs sources;
  Stamps stamps;
  Clock::time_point nextCheck{};
  ui::BimTakeoffUiState view;
  bool scan{true};

  bool changedOnDisk() {
    if (stamps.empty() || Clock::now() < nextCheck) return false;
    nextCheck = Clock::now() + std::chrono::seconds(1);
    for (size_t i = 0; i < sources.size(); ++i) {
      const auto& [revision, path] = sources[i];
      std::error_code ec;
      if (std::filesystem::last_write_time(path, ec) != stamps[i] || ec ||
          std::filesystem::file_size(path, ec) != revision.fingerprint.byteSize || ec)
        return true;
    }
    return false;
  }

  static Output run(const Input& input, std::stop_token stop) {
    Products sources;
    Output output;
    std::set<ui::BimTakeoffChoice> keys;
    for (const auto& [revision, path] : input.sources) {
      output.stamps.push_back(std::filesystem::last_write_time(path));
      auto rows = ReadQuantities(path, revision, stop);
      for (const auto& product : rows) {
        util::checkModelImportCancellation(stop);
        for (const auto& q : product.quantities)
          if (!q.set.empty() && !q.name.empty()) keys.insert({q.set, q.name, q.kind});
      }
      if (input.definition) sources.push_back({revision, std::move(rows)});
    }
    output.choices = std::make_shared<Choices>(keys.begin(), keys.end());
    if (input.definition) {
      output.result = std::make_shared<Result>(util::ComputeBimTakeoff(
          *input.definition, sources, input.previous.get(), stop));
      util::ValidateBimTakeoffRecord(output.result->record);
    }
    return output;
  }
};

void RendererFrontend::restoreBimTakeoff(const std::optional<Record>& record) {
  if (!bimTakeoff_ && !record) return;
  if (!bimTakeoff_) bimTakeoff_ = std::make_shared<BimTakeoffSession>();
  auto& session = *bimTakeoff_;
  session.job.cancel();
  const auto generation = session.view.generation + 1;
  session.view = {.generation = generation};
  session.sources.clear();
  session.stamps.clear();
  session.scan = true;
  bimTakeoffRecord_ = record ? std::make_shared<Record>(*record) : nullptr;
  savedBimTakeoff_ = bimTakeoffRecord_;
  bimTakeoffDirty_ = false;
}

void RendererFrontend::processBimTakeoff(const Replay* replay) {
  if (!subs_.guiManager) {
    if (replay) throw std::invalid_argument("Takeoff replay requires the editor.");
    return;
  }
  auto& gui = *subs_.guiManager;
  auto request = gui.consumeBimTakeoffCommand();
  if (!bimTakeoff_ && !request && !gui.bimTakeoffVisible() && !replay) return;
  if (!bimTakeoff_) bimTakeoff_ = std::make_shared<BimTakeoffSession>();
  auto& session = *bimTakeoff_;
  auto& view = session.view;
  auto& job = session.job;
  const bool federated = !ifcFederationWorkspaceKey().empty();
  TakeoffInputs inputs;
  std::string unavailable;
  bool loading = modelLoadPending();
  if (ifcFederationOwnsBimSlot()) {
    loading |= !collectFederatedTakeoffInputs(inputs, unavailable);
  } else if (const auto id = currentConstructionScheduleSource()) {
    const auto source = captureReviewProjectSource(true);
    auto ext = util::pathToUtf8(source.path.extension());
    std::ranges::transform(ext, ext.begin(), [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
    });
    if (ext == ".ifc")
      inputs.emplace_back(util::BimTakeoffRevision{id->sourceKey, id->fingerprint}, source.path);
  }
  if (!loading && (session.sources != inputs || view.federated != federated || view.unavailable != unavailable)) {
    job.cancel();
    ++view.generation;
    session.sources = std::move(inputs);
    session.stamps.clear();
    session.scan = true;
    view.result.reset();
    view.choices.reset();
    view.diagnostic.clear();
    view.federated = federated;
    view.unavailable = std::move(unavailable);
    std::vector<util::BimTakeoffRevision> revisions;
    for (const auto& item : session.sources) revisions.push_back(item.first);
    view.stale = bimTakeoffRecord_ && util::BimTakeoffStale(*bimTakeoffRecord_, revisions);
  }
  view.available = !session.sources.empty();
  if (!loading && gui.bimTakeoffVisible() && session.changedOnDisk()) {
    job.cancel();
    ++view.generation;
    session.stamps.clear();
    view.result.reset();
    view.choices.reset();
    view.stale = bool(bimTakeoffRecord_);
    view.diagnostic = "IFC file changed on disk. Reload the source and recompute.";
  }
  if (!view.available && bimTakeoffRecord_ && !bimTakeoffRecord_->revisions.empty()) view.stale = true;
  view.picked.reset();
  if (!loading && subs_.bimManager && view.available) {
    if (const auto row = subs_.bimManager->metadataForObject(selectedBimObjectIndex_)) {
      const auto id = geometry::ifc::SplitIfcFederationSourceId(row->sourceId);
      if (federated == id.has_value()) {
        const auto raw = id ? id->rawSourceId : row->sourceId;
        if (raw.starts_with('#'))
          view.picked = util::BimTakeoffOccurrence{
              id ? std::string(id->sourceKey) : session.sources.front().first.sourceKey,
              std::string(raw), std::string(row->guid)};
      }
    }
  }

  const auto finish = [&](bool drain) {
    auto completion = job.take(view.generation, drain);
    if (!completion) return;
    if (auto* error = std::get_if<std::exception_ptr>(&completion->outcome)) {
      view.stale = bool(bimTakeoffRecord_);
      session.stamps.clear();
      view.result.reset();
      view.choices.reset();
      ++view.generation;
      std::rethrow_exception(*error);
    }
    if (auto* output = std::get_if<BimTakeoffSession::Output>(&completion->outcome)) {
      if (output->handoff) {
        const auto& target = *output->handoff;
        if (!view.result || view.stale || !view.unavailable.empty())
          throw std::runtime_error("Verify all IFC sources before exporting.");
        util::SaveBimTakeoff(target.destination, *view.result, target.action == Action::ExportCsv);
        view.diagnostic = "Saved " + util::pathToUtf8(target.destination);
        return;
      }
      session.stamps = std::move(output->stamps);
      view.choices = std::move(output->choices);
      if (output->result) {
        view.result = std::move(output->result);
        if (!bimTakeoffRecord_ || *bimTakeoffRecord_ != view.result->record) {
          bimTakeoffRecord_ = std::make_shared<Record>(view.result->record);
          bimTakeoffDirty_ = !savedBimTakeoff_ || *savedBimTakeoff_ != *bimTakeoffRecord_;
        }
        view.stale = false;
      }
      view.diagnostic.clear();
      ++view.generation;
    }
  };
  const auto start = [&](std::optional<util::BimTakeoffDefinition> definition) {
    (void)job.start(view.generation, {session.sources, std::move(definition), bimTakeoffRecord_},
                    BimTakeoffSession::run);
    view.diagnostic.clear();
    session.scan = false;
    if (replay) finish(true);
  };

  try {
    if (loading) {
      if (job.busy() && !job.stopping()) {
        job.cancel();
        ++view.generation;
        session.scan = true;
      }
      if (request || replay) throw std::runtime_error("Wait for the IFC source operation to finish.");
    } else {
      if (request && request->action == Action::Cancel) {
        if (request->generation != view.generation) throw std::runtime_error("The takeoff changed.");
        job.cancel();
        view.diagnostic = "Takeoff cancelled.";
        request.reset();
      }
      finish(replay != nullptr);
      if (replay) {
        gui.openBimTakeoff();
        if (replay->action == Replay::Action::Compute) {
          request = Command{.action = Action::Compute, .generation = view.generation, .definition = replay->definition};
        } else if (replay->action == Replay::Action::Locate) {
          if (!view.result) throw std::runtime_error("No verified takeoff to locate.");
          const auto row = std::ranges::find_if(view.result->contributions, [&](const auto& item) {
            return item.product.sourceKey == replay->sourceKey && item.product.sourceId == replay->sourceId &&
                   item.status == util::BimTakeoffStatus::Included;
          });
          if (row == view.result->contributions.end()) throw std::runtime_error("Unknown takeoff contribution.");
          request = Command{.action = Action::Locate, .generation = view.generation, .target = row->product};
        }
      }
      if (request) {
        if (request->generation != view.generation || job.busy())
          throw std::runtime_error("The takeoff changed. Select the operation again.");
        switch (request->action) {
        case Action::Clear:
          bimTakeoffDirty_ = bool(savedBimTakeoff_);
          bimTakeoffRecord_.reset();
          view.stale = false;
          view.result.reset();
          view.diagnostic.clear();
          ++view.generation;
          break;
        case Action::Scan: session.scan = true; break;
        case Action::Compute:
          if (!view.available && (!view.federated || !view.unavailable.empty()))
            throw std::runtime_error("Restore the IFC source before recomputing.");
          if (view.stale && bimTakeoffRecord_ && request->definition != bimTakeoffRecord_->definition)
            throw std::runtime_error("Recompute the saved scope before editing its definition.");
          start(std::move(request->definition));
          break;
        case Action::Locate: {
          if (!view.result || !subs_.bimManager) throw std::runtime_error("No verified takeoff to locate.");
          const auto& ref = request->target;
          const auto id = federated ? geometry::ifc::QualifyIfcFederationSourceId(ref.sourceKey, ref.sourceId)
                                    : ref.sourceId;
          const auto objects = subs_.bimManager->objectIndicesForSourceId(id);
          bool located = false;
          for (const auto index : objects) {
            const auto row = subs_.bimManager->metadataForObject(index);
            if (row && row->guid == ref.guid) {
              focusBimObject(index);
              located = true;
              view.diagnostic.clear();
              break;
            }
          }
          if (!located)
            throw std::runtime_error("No drawable product. Check IFC source visibility and placement.");
          break;
        }
        case Action::ExportCsv:
        case Action::ExportJson:
          if (!view.result || view.stale || !view.unavailable.empty())
            throw std::runtime_error("Verify all IFC sources before exporting.");
          // A timestamp check cannot detect same-size edits with preserved
          // timestamps. Hash in the worker, then publish only for this generation.
          (void)job.start(view.generation, {session.sources},
              [target = std::move(*request)](const BimTakeoffSession::Input& input, std::stop_token stop) {
                for (const auto& [revision, path] : input.sources)
                  if (util::FingerprintFileContent(path, stop) != revision.fingerprint)
                    throw std::runtime_error("IFC changed on disk. Reload the source before exporting.");
                return BimTakeoffSession::Output{.handoff = target};
              });
          view.diagnostic.clear();
          break;
        case Action::Cancel: break;
        }
      }
      // A stale document may list the old products, but must never silently
      // recompute or export totals for different input revisions.
      if (session.scan && !job.busy() && (gui.bimTakeoffVisible() || bimTakeoffRecord_) &&
          (view.available || (bimTakeoffRecord_ && !view.stale))) {
        if (bimTakeoffRecord_ && !view.stale) start(bimTakeoffRecord_->definition);
        else start(std::nullopt);
      }
    }
  } catch (const std::exception& error) {
    view.diagnostic = error.what();
    if (replay) throw;
  }
  view.busy = job.busy() || loading;
  view.saved = bimTakeoffRecord_;
  view.dirty = bimTakeoffDirty_;
  gui.setBimTakeoffUiState(view);
}

void RendererFrontend::appendBimTakeoffTelemetry(nlohmann::json& json) const {
  if (!bimTakeoff_) return;
  const auto& view = bimTakeoff_->view;
  auto& out = json["bimTakeoff"];
  out = {{"busy", view.busy}, {"stale", view.stale}, {"dirty", bimTakeoffDirty_},
         {"diagnostic", view.diagnostic}, {"verified", bool(view.result)}};
  if (view.picked)
    out["picked"] = {{"sourceKey", view.picked->sourceKey}, {"sourceId", view.picked->sourceId},
                     {"guid", view.picked->guid}};
  if (view.result) {
    const auto& report = *view.result;
    const auto& def = report.record.definition;
    out["set"] = def.set;
    out["name"] = def.name;
    out["unit"] = util::BimTakeoffUnit(def.kind);
    out["coverage"] = {{"included", report.coverage.included}, {"missing", report.coverage.missing},
                       {"invalid", report.coverage.invalid}, {"excluded", report.coverage.excluded},
                       {"unresolved", report.coverage.unresolved}};
    if (report.coverage.included) out["canonicalTotal"] = report.total;
  }
}

} // namespace container::renderer
