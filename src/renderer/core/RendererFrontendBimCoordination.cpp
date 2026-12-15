#include "Container/renderer/core/RendererFrontend.h"

#include "Container/geometry/IfcFederation.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/utility/BimCoordinationReport.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewProject.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace container::renderer {
namespace {
using Action = ui::BimCoordinationCommand::Action;
using Check = util::BimCoordinationCheck;
using Occurrence = util::BimCoordinationOccurrence;
using Members = std::vector<ui::BimHardClashElementRef>;

Occurrence occurrence(const BimElementMetadataView& row, std::string_view localKey) {
  const auto id = geometry::ifc::SplitIfcFederationSourceId(row.sourceId);
  return {std::string(id ? id->sourceKey : localKey),
          std::string(id ? id->rawSourceId : row.sourceId), std::string(row.guid)};
}

std::vector<util::BimCoordinationProduct> collectProducts(const BimManager& model, std::string_view localKey) {
  std::vector<util::BimCoordinationProduct> products;
  std::unordered_set<std::string_view> seen;
  for (const auto& row : model.elementMetadata()) {
    // A material split is still one occurrence. Use source IDs here because two
    // different STEP records can carry the same GlobalId in a malformed input.
    if (!row.sourceId.empty() && !seen.insert(row.sourceId).second) continue;
    auto id = occurrence(row, localKey);
    if (!id.sourceKey.empty())
      products.push_back({std::move(id), std::string(row.type)});
  }
  return products;
}

util::BimCoordinationGroup makeGroup(const ui::BimHardClashGroup& input,
                                     const std::vector<std::string>& keys,
                                     const std::vector<util::BimCoordinationProduct>& products) {
  if (const auto* category = std::get_if<std::string>(&input.members))
    return {.category = *category, .sourceKeys = keys};
  util::BimCoordinationGroup group;
  std::unordered_multimap<std::string_view, const Occurrence*> byGuid;
  for (const auto& product : products) byGuid.emplace(product.occurrence.guid, &product.occurrence);
  std::unordered_set<const Occurrence*> added;
  for (const auto& ref : std::get<Members>(input.members)) {
    const auto id = geometry::ifc::SplitIfcFederationSourceId(ref.sourceId);
    const auto raw = id ? id->rawSourceId : std::string_view(ref.sourceId);
    if (ref.guid.empty()) throw std::invalid_argument("Each saved member needs an IFC GlobalId.");
    const Occurrence* match = nullptr;
    const auto [first, end] = byGuid.equal_range(ref.guid);
    for (auto it = first; it != end; ++it) {
      const auto& item = *it->second;
      if ((id && item.sourceKey != id->sourceKey) || (!raw.empty() && item.sourceId != raw)) continue;
      if (match) throw std::invalid_argument("Ambiguous GlobalId. Select the occurrence from its source.");
      match = &item;
    }
    if (!match) throw std::invalid_argument("Missing selection member " + ref.guid + ". Refresh the set.");
    if (added.insert(match).second) group.members.push_back(*match);
  }
  return group;
}

ui::BimHardClashGroup liveGroup(const std::vector<Occurrence>& members, bool federated) {
  Members refs;
  refs.reserve(members.size());
  for (const auto& member : members) {
    auto sourceId = federated ? geometry::ifc::QualifyIfcFederationSourceId(member.sourceKey, member.sourceId)
                              : member.sourceId;
    refs.push_back({member.guid, std::move(sourceId)});
  }
  return {std::move(refs)};
}

void populateEvidence(util::BimCoordinationRun& run, const BimManager& model, const BimHardClashResult& result) {
  const auto key = run.sources.size() == 1 ? run.sources.front().sourceKey : std::string{};
  const auto rows = model.elementMetadata();
  const auto at = [&](uint32_t index) { return occurrence(rows[index], key); };
  const auto point = [](glm::dvec3 value) { return std::array{value.x, value.y, value.z}; };
  const double scale = model.modelMetersPerRendererUnit().value();
  run.checkedPairs = result.checkedPairs;
  run.limited = result.pairLimitReached;
  if (run.limited) run.diagnostics.emplace_back("Work limit reached. Remaining pairs were not checked.");
  for (const auto& element : result.skipped) {
    const auto& item = run.skipped.emplace_back(at(element.objectIndex));
    run.diagnostics.push_back(item.sourceKey + " / " + item.sourceId + "  " + element.reason);
  }
  for (const auto& [first, second] : result.failedPairs)
    run.failedPairs.push_back({at(first), at(second)});
  for (const auto& hit : result.hits) {
    util::BimCoordinationHit value;
    value.pair = {at(hit.firstObjectIndex), at(hit.secondObjectIndex)};
    value.position = point(hit.position);
    value.volume = hit.volume * scale * scale * scale;
    if (const auto& gap = hit.clearance) {
      value.clearanceMeters = gap->distance * scale;
      value.relation = gap->relation == BimClearanceRelation::Gap ? "Gap" :
                       gap->relation == BimClearanceRelation::Contact ? "Contact" : "Penetration";
      value.firstPoint = point(gap->first);
      value.secondPoint = point(gap->second);
    }
    run.hits.push_back(std::move(value));
  }
}
} // namespace

void RendererFrontend::restoreBimCoordination(const CoordinationChecks& checks) {
  if (pendingCoordination_) cancelBimClash();
  pendingCoordination_.reset();
  coordinationRunId_.clear();
  coordinationChecks_ = std::make_shared<CoordinationChecks>(checks);
  coordinationDirty_ = false;
  publishBimCoordination();
}

void RendererFrontend::publishBimCoordination(std::string focusId) {
  if (!subs_.guiManager) return;
  const bool live = !pendingCoordination_ && bimClash_.result() && bimClashMatchesScene();
  subs_.guiManager->setBimCoordinationState(coordinationChecks_, live ? coordinationRunId_ : std::string{},
                                           coordinationDirty_, std::move(focusId));
}

void RendererFrontend::finishBimCoordination() {
  auto run = std::move(*pendingCoordination_);
  pendingCoordination_.reset();
  try {
    if (bimClashMatchesScene() && bimClash_.result()) {
      populateEvidence(run, *subs_.bimManager, *bimClash_.result());
    } else {
      run.cancelled = bimClash_.status() == BimClashAnalysis::Status::Cancelled;
      run.failed = !run.cancelled;
      run.diagnostics.push_back(bimClash_.message().empty() ? "No current geometry result." : bimClash_.message());
      for (auto& ch : run.diagnostics.back())
        if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) ch = ' ';
    }
    auto next = std::make_shared<CoordinationChecks>(*coordinationChecks_);
    const auto check = std::ranges::find(*next, coordinationRunId_, &Check::id);
    if (check == next->end()) throw std::logic_error("The coordination check is no longer available.");
    util::RecordBimCoordinationRun(*check, std::move(run));
    coordinationChecks_ = std::move(next);
    coordinationDirty_ = true;
  } catch (const std::exception& e) {
    coordinationRunId_.clear();
    if (subs_.guiManager) subs_.guiManager->setStatusMessage(e.what());
  }
}

void RendererFrontend::executeBimCoordination(const ui::BimCoordinationCommand& command) {
  pollBimClash();
  if (bimClash_.busy() || modelLoadPending())
    throw std::runtime_error("Wait for the active check or model load to finish.");
  if (command.expected && command.expected != coordinationChecks_)
    throw std::runtime_error("The coordination history changed. Select the finding again.");
  auto next = std::make_shared<CoordinationChecks>(*coordinationChecks_);
  const auto check = std::ranges::find(*next, command.id, &Check::id);
  if (command.action != Action::Create && check == next->end())
    throw std::invalid_argument("Select a saved coordination check.");
  std::string focus;
  switch (command.action) {
  case Action::Create:
  case Action::Run: {
    const bool federated = ifcFederationOwnsBimSlot();
    std::vector<std::string> keys;
    util::BimCoordinationRun run;
    std::string localKey;
    if (federated) {
      collectFederatedCoordinationInputs(run.sources, keys);
    } else if (const auto id = currentConstructionScheduleSource()) {
      localKey = id->sourceKey;
      keys.push_back(localKey);
      const auto source = captureReviewProjectSource(true);
      const auto& xyz = source.placementTranslation;
      const auto pose = std::format("standalone/{}/{}/{}/{}/{}", source.importScale,
          subs_.bimManager->modelMetersPerRendererUnit().value_or(0.0), xyz[0], xyz[1], xyz[2]);
      run.sources.push_back({localKey, id->fingerprint, util::FingerprintContent(
          {reinterpret_cast<const unsigned char*>(pose.data()), pose.size()}).digest});
    }
    const auto* model = subs_.bimManager.get();
    const auto scale = model ? model->modelMetersPerRendererUnit() : std::nullopt;
    const bool ready = !run.sources.empty() && model && model->hasScene() &&
                       scale && std::isfinite(*scale) && *scale > 0;
    if (!ready) {
      if (command.action == Action::Create)
        throw std::invalid_argument("Open a placed IFC model with verified length units to save a check.");
      run.failed = true;
      run.diagnostics.emplace_back("No placed, visible source with verified length units. Restore the inputs.");
      coordinationRunId_.clear();
      util::RecordBimCoordinationRun(*check, std::move(run));
      break;
    }
    const auto products = collectProducts(*model, localKey);
    if (command.action == Action::Create) {
      const auto& groups = command.groups.value();
      const auto threshold = groups.minimumClearanceMeters;
      util::BimCoordinationDefinition definition{makeGroup(groups.first, keys, products),
          makeGroup(groups.second, keys, products), threshold, threshold ? std::min(1e-6, *threshold * 1e-3) : 0.0};
      focus = util::CreateBimCoordinationCheck(*next, command.name, std::move(definition)).id;
      break;
    }
    util::ResolveBimCoordinationGroups(check->definition, products, run);
    startBimClash({liveGroup(run.first, federated), liveGroup(run.second, federated),
                   check->definition.minimumClearanceMeters}, check->definition.toleranceMeters);
    coordinationRunId_ = command.id;
    pendingCoordination_ = std::move(run);
    if (!bimClash_.busy()) finishBimCoordination();
    return;
  }
  case Action::Rename:
    util::RenameBimCoordinationCheck(*check, command.name);
    focus = check->id;
    break;
  case Action::Duplicate:
    focus = util::DuplicateBimCoordinationCheck(*next, check->id, command.name).id;
    break;
  case Action::Delete:
    util::DeleteBimCoordinationCheck(*next, command.id);
    if (coordinationRunId_ == command.id) coordinationRunId_.clear();
    break;
  case Action::Report:
    util::SaveBimCoordinationReport(util::pathFromUtf8(command.path), *check);
    if (subs_.guiManager) subs_.guiManager->setStatusMessage("Saved coordination report to " + command.path);
    return;
  case Action::Review:
  case Action::Frame:
  case Action::Topic: {
    if (coordinationRunId_ != check->id || !bimClashMatchesScene() || !bimClash_.result() ||
        !check->latest || command.finding >= check->findings.size())
      throw std::runtime_error("Run the saved check on the current model before reviewing this finding.");
    auto& finding = check->findings[command.finding];
    const auto& hits = check->latest->hits;
    const auto found = std::ranges::find_if(hits, [&](const auto& hit) {
      return util::SameBimCoordinationPair(finding.pair(), hit.pair);
    });
    if (!finding.current || found == hits.end())
      throw std::runtime_error("This pair has no current observation.");
    if (command.action == Action::Review) {
      util::ReviewBimCoordinationFinding(finding, command.disposition, command.note);
    } else {
      const auto row = static_cast<size_t>(found - hits.begin());
      selectBimClash(row);
      if (command.action == Action::Frame) return;
      saveBimClashViewpoint(row, util::pathFromUtf8(command.path), &*check, &finding);
      if (subs_.guiManager) subs_.guiManager->setStatusMessage("Saved linked BCF topic " + finding.topicGuid);
    }
    break;
  }
  }
  coordinationChecks_ = std::move(next);
  coordinationDirty_ = true;
  publishBimCoordination(std::move(focus));
}

} // namespace container::renderer
