#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <format>
#include <utility>

namespace container::ui {
void GuiManager::openBimCoordination() {
  coordinationVisible_ = coordinationFocus_ = true;
}

void GuiManager::setBimCoordinationState(std::shared_ptr<const CoordinationChecks> checks,
                                         std::string liveId, bool dirty, std::string focusId) {
  coordinationDirty_ = dirty;
  coordinationLiveId_ = std::move(liveId);
  if (coordinationChecks_ == checks && focusId.empty()) return;
  coordinationChecks_ = std::move(checks);
  if (!focusId.empty()) {
    coordinationId_ = std::move(focusId);
    coordinationNewName_.clear();
    openBimCoordination();
  }
  coordinationSelection_.reset();
  coordinationNote_.clear();
  const auto& list = *coordinationChecks_;
  const auto it = std::ranges::find(list, coordinationId_, &util::BimCoordinationCheck::id);
  if (it == list.end()) coordinationId_ = list.empty() ? "" : list.front().id;
  coordinationName_ = list.empty() ? "" : (it == list.end() ? list.front().name : it->name);
}

namespace {
using Action = BimCoordinationCommand::Action;
using Check = util::BimCoordinationCheck;

void sameLineIfRoom(const char* label) {
  const auto& style = ImGui::GetStyle();
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
          2 * style.FramePadding.x < ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
    ImGui::SameLine();
}

std::string groupSummary(const util::BimCoordinationGroup& group) {
  return group.category.empty() ? std::format("{} selected", group.members.size()) : group.category;
}

std::string valueLabel(const std::optional<util::BimCoordinationEvidence>& value) {
  if (!value) return "—";
  const auto& hit = value->hit;
  return hit.clearanceMeters ? std::format("{:.4g} mm {}", *hit.clearanceMeters * 1000, hit.relation)
                             : std::format("{:.5g} m³", hit.volume);
}

void definitionDetails(const Check& check) {
  const auto& def = check.definition;
  ImGui::TextWrapped("%s  /  %s", groupSummary(def.first).c_str(), groupSummary(def.second).c_str());
  if (def.minimumClearanceMeters)
    ImGui::TextWrapped("Minimum %.6g mm   ·   Tolerance %.6g mm", *def.minimumClearanceMeters * 1000,
                       def.toleranceMeters * 1000);
  else ImGui::TextDisabled("Hard clash   ·   Positive intersection volume");
  if (ImGui::TreeNode("Scope and revisions")) {
    ImGui::TextWrapped("Check ID   %s", check.id.c_str());
    for (const auto* group : {&def.first, &def.second}) {
      ImGui::TextUnformatted(group == &def.first ? "Group A" : "Group B");
      for (const auto& source : group->sourceKeys) ImGui::BulletText("%s", source.c_str());
      for (const auto& ref : group->members)
        ImGui::BulletText("%s   %s   %s", ref.sourceKey.c_str(), ref.sourceId.c_str(), ref.guid.c_str());
    }
    if (check.latest) {
      for (const auto& source : check.latest->sources) {
        ImGui::TextWrapped("%s   %llu bytes", source.sourceKey.c_str(),
                           static_cast<unsigned long long>(source.fingerprint.byteSize));
        ImGui::TextWrapped("Revision   %s", source.fingerprint.digest.c_str());
        ImGui::TextWrapped("Placement   %s", source.placementRevision.c_str());
      }
      if (const auto* baseline = util::LastCompleteBimCoordinationRun(check))
        ImGui::Text("Last complete run   %llu", static_cast<unsigned long long>(baseline->revision));
    }
    ImGui::TreePop();
  }
}

void pathPicker(const char* id, std::string& path, bool topic) {
  ImGui::PushID(id);
  struct PopId { ~PopId() { ImGui::PopID(); } } scope;
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##path", topic ? "Archive path (.bcfzip)" : "New report path (.json)", &path);
  auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
  if (ImGui::Button("Choose folder")) {
    if (auto folder = PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder))
      path = util::pathToUtf8(*folder / (topic ? "coordination.bcfzip" : "coordination.json"));
  }
  if (topic) {
    sameLineIfRoom("Existing archive");
    if (ImGui::Button("Existing archive")) {
      if (auto existing = PickNativeBcfArchivePath(owner)) path = util::pathToUtf8(*existing);
    }
  }
}
} // namespace

void GuiManager::drawBimCoordination() {
  if (!coordinationVisible_) return;
  if (std::exchange(coordinationFocus_, false)) ImGui::SetNextWindowFocus();
  ImGui::SetNextWindowSize({750, 730}, ImGuiCond_FirstUseEver);
  if (!ImGui::Begin("Coordination checks", &coordinationVisible_,
                    coordinationDirty_ ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None)) {
    ImGui::End();
    return;
  }
  if (!coordinationChecks_ || coordinationChecks_->empty()) {
    ImGui::TextWrapped("In Hard Clashes and Clearance, choose two categories or selection sets, "
                       "enter a check name and choose Save named check.");
    ImGui::End();
    return;
  }
  const auto& list = *coordinationChecks_;
  const auto selected = [&]() -> const Check& {
    return *std::ranges::find(list, coordinationId_, &Check::id);
  };
  const auto command = [&](Action action) -> BimCoordinationCommand& {
    return coordinationCommand_.emplace(BimCoordinationCommand{.action = action, .expected = coordinationChecks_,
        .id = coordinationId_, .finding = coordinationSelection_.value_or(0)});
  };
  const bool busy = bimHardClashState_.running;
  if (busy) {
    ImGui::TextUnformatted("Checking model…");
    ImGui::SameLine();
    if (ImGui::SmallButton("Cancel")) bimHardClashCancelRequest_ = true;
  }
  ImGui::BeginDisabled(busy);
  ImGui::SetNextItemWidth(-1);
  if (ImGui::BeginCombo("##savedCheck", selected().name.c_str())) {
    for (const auto& item : list) {
      ImGui::PushID(item.id.c_str());
      if (ImGui::Selectable(item.name.c_str(), item.id == coordinationId_)) {
        coordinationId_ = item.id;
        coordinationSelection_.reset();
        coordinationName_ = item.name;
        coordinationNote_.clear();
      }
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  const auto& check = selected();
  definitionDetails(check);
  if (ImGui::Button("Run saved check")) command(Action::Run);
  sameLineIfRoom("Manage");
  if (ImGui::Button("Manage")) ImGui::OpenPopup("Check options");
  if (ImGui::BeginPopup("Check options")) {
    ImGui::InputText("Name", &coordinationName_);
    ImGui::BeginDisabled(coordinationName_.empty() || coordinationName_ == check.name);
    for (const auto action : {Action::Rename, Action::Duplicate}) {
      if (ImGui::Button(action == Action::Rename ? "Rename" : "Duplicate definition")) {
        command(action).name = coordinationName_;
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
    }
    ImGui::EndDisabled();
    if (ImGui::Button("Delete…")) ImGui::OpenPopup("Delete check");
    if (ImGui::BeginPopup("Delete check")) {
      ImGui::TextUnformatted("Delete this definition and its review history?");
      if (ImGui::Button("Delete check")) {
        command(Action::Delete);
        ImGui::CloseCurrentPopup();
      }
      ImGui::SameLine();
      if (ImGui::Button("Keep")) ImGui::CloseCurrentPopup();
      ImGui::EndPopup();
    }
    ImGui::EndPopup();
  }
  if (coordinationDirty_) ImGui::TextWrapped("Save the project or IFC workspace to keep these changes.");
  if (!check.latest) {
    ImGui::EndDisabled();
    ImGui::End();
    return;
  }
  const auto& run = *check.latest;
  const bool live = coordinationLiveId_ == check.id;
  const char* status = run.cancelled ? "Cancelled" : run.failed ? "Failed" :
                       util::BimCoordinationRunComplete(run) ? "Complete" : "Partial";
  ImGui::SeparatorText("Coverage");
  ImGui::TextWrapped("Run %llu   ·   %s   ·   %zu tested   ·   %zu skipped   ·   %zu failed",
      static_cast<unsigned long long>(run.revision), status, run.checkedPairs,
      run.skipped.size(), run.failedPairs.size());
  if (!live) ImGui::TextWrapped("Saved evidence. Rerun to frame, review or update a topic on this model.");
  if (!run.diagnostics.empty() && ImGui::TreeNode("Coverage details")) {
    for (const auto& line : run.diagnostics) ImGui::TextWrapped("%s", line.c_str());
    ImGui::TreePop();
  }
  if (ImGui::TreeNode("Export run report")) {
    try { pathPicker("report", coordinationReportPath_, false); }
    catch (const std::exception& e) { setStatusMessage(e.what()); }
    sameLineIfRoom("Export JSON");
    ImGui::BeginDisabled(coordinationReportPath_.empty());
    if (ImGui::Button("Export JSON")) command(Action::Report).path = coordinationReportPath_;
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  ImGui::SeparatorText("Findings");
  ImGui::SetNextItemWidth(-1);
  if (ImGui::Combo("##lifecycle", &coordinationLifecycleFilter_,
                   "All detection states\0New\0Persistent\0Resolved\0Not rechecked\0"))
    coordinationSelection_.reset();
  ImGui::SetNextItemWidth(-1);
  if (ImGui::Combo("##review", &coordinationReviewFilter_,
                   "All reviews\0Open\0In review\0Accepted\0Rejected\0Changed evidence\0"))
    coordinationSelection_.reset();
  std::vector<size_t> rows;
  for (size_t i = 0; i < check.findings.size(); ++i) {
    const auto& f = check.findings[i];
    if (coordinationLifecycleFilter_ && coordinationLifecycleFilter_ != 1 + static_cast<int>(f.lifecycle)) continue;
    if (coordinationReviewFilter_ == 5 ? !f.needsReview :
        coordinationReviewFilter_ && coordinationReviewFilter_ != 1 + static_cast<int>(f.disposition())) continue;
    rows.push_back(i);
  }
  ImGui::TextDisabled("%zu of %zu findings", rows.size(), check.findings.size());
  const float line = ImGui::GetTextLineHeightWithSpacing();
  if (ImGui::BeginTable("##comparison", 5, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
        ImGuiTableFlags_SizingFixedFit, {0, 9 * line})) {
    ImGui::TableSetupColumn("Detection", 0, 110);
    ImGui::TableSetupColumn("Review", 0, 110);
    ImGui::TableSetupColumn("Pair", 0, 200);
    ImGui::TableSetupColumn("Before", 0, 110);
    ImGui::TableSetupColumn("Current", 0, 110);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto index = rows[i];
        const auto& finding = check.findings[index];
        const auto& pair = finding.pair();
        ImGui::PushID(i);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (ImGui::Selectable(util::BimCoordinationLifecycleName(finding.lifecycle),
                              coordinationSelection_ == index, ImGuiSelectableFlags_SpanAllColumns)) {
          coordinationSelection_ = index;
          coordinationNote_ = finding.reviews.empty() ? "" : finding.reviews.back().note;
          coordinationDisposition_ = static_cast<int>(finding.disposition());
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%s%s", util::BimCoordinationDispositionName(finding.disposition()),
                    finding.needsReview ? "  *" : "");
        ImGui::TableSetColumnIndex(2);
        ImGui::Text("%s %s / %s %s", pair.first.sourceKey.c_str(), pair.first.sourceId.c_str(),
                    pair.second.sourceKey.c_str(), pair.second.sourceId.c_str());
        ImGui::TableSetColumnIndex(3);
        ImGui::TextUnformatted(valueLabel(finding.before).c_str());
        ImGui::TableSetColumnIndex(4);
        ImGui::TextUnformatted(valueLabel(finding.current).c_str());
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }
  if (coordinationSelection_) {
    const auto& f = check.findings[*coordinationSelection_];
    const auto& pair = f.pair();
    for (const auto* ref : {&pair.first, &pair.second})
      ImGui::TextWrapped("%s   %s   %s", ref->sourceKey.c_str(), ref->sourceId.c_str(), ref->guid.c_str());
    if (f.needsReview) ImGui::TextWrapped("* Evidence changed since the last review. Confirm the disposition.");
    if (!f.topicGuid.empty()) ImGui::TextWrapped("BCF topic   %s", f.topicGuid.c_str());
    if (!f.reviews.empty() && ImGui::TreeNode("Reviewer history")) {
      for (const auto& review : f.reviews) {
        ImGui::TextWrapped("Run %llu   ·   %s", static_cast<unsigned long long>(review.evidence.revision),
                           util::BimCoordinationDispositionName(review.disposition));
        ImGui::TextWrapped("%s", review.note.c_str());
      }
      ImGui::TreePop();
    }
    ImGui::BeginDisabled(!live || !f.current);
    if (ImGui::Button("Frame pair")) {
      bimLayerVisibilityState_.clashLayerVisible = true;
      command(Action::Frame);
    }
    ImGui::SetNextItemWidth(-1);
    ImGui::Combo("##disposition", &coordinationDisposition_, "Open\0In review\0Accepted\0Rejected\0");
    ImGui::InputTextMultiline("##note", &coordinationNote_, {-1, 3 * line});
    if (ImGui::Button("Save review")) {
      auto& request = command(Action::Review);
      request.note = coordinationNote_;
      request.disposition = static_cast<util::BimCoordinationDisposition>(coordinationDisposition_);
    }
    if (ImGui::TreeNode("Linked BCF archive")) {
      try { pathPicker("topic", coordinationTopicPath_, true); }
      catch (const std::exception& e) { setStatusMessage(e.what()); }
      ImGui::TextWrapped("Writes the saved review and viewpoint to a BCF 3.0 archive. "
                         "Existing topics keep their previous comments and attachments.");
      ImGui::BeginDisabled(coordinationTopicPath_.empty());
      if (ImGui::Button(f.topicGuid.empty() ? "Create linked topic" : "Update linked topic"))
        command(Action::Topic).path = coordinationTopicPath_;
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::EndDisabled();
  }
  ImGui::EndDisabled();
  ImGui::End();
}

} // namespace container::ui
