#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewHandoff.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <format>
#include <utility>

namespace container::ui {
namespace {

namespace fs = std::filesystem;
using Action = ReviewHandoffRequest::Action;
constexpr ImVec4 warning{1.0f, .77f, .35f, 1.0f};
constexpr ImVec4 success{.45f, .84f, .62f, 1.0f};

std::string FileSize(uint64_t bytes) {
  if (bytes < 1024) return std::format("{} B", bytes);
  const char* units[] = {"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
  double amount = static_cast<double>(bytes);
  for (const auto* unit : units) {
    amount /= 1024.0;
    if (amount < 1024.0) return std::format("{:.2f} {}", amount, unit);
  }
  return std::format("{} B", bytes);
}

void Diagnostics(const std::vector<std::string>& messages) {
  if (messages.empty()) return;
  const float height = ImGui::GetTextLineHeightWithSpacing() *
      static_cast<float>(std::min<size_t>(messages.size() + 1, 4));
  ImGui::BeginChild("##handoffDiagnostics", {0, height});
  for (const auto& message : messages) ImGui::TextWrapped("%s", message.c_str());
  ImGui::EndChild();
}

void PreviewRows(const util::ReviewHandoffPlan& plan) {
  const auto height = ImGui::GetTextLineHeightWithSpacing() *
      static_cast<float>(std::clamp<size_t>(plan.files.size() + 3, 5, 11));
  constexpr auto flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
      ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
  if (!ImGui::BeginTable("##handoffPlan", 8, flags, {0, height})) return;
  const float em = ImGui::GetFontSize();
  ImGui::TableSetupColumn("Status", 0, 7 * em);
  ImGui::TableSetupColumn("Copy", 0, 4 * em);
  ImGui::TableSetupColumn("Kind", 0, 9 * em);
  ImGui::TableSetupColumn("Size", 0, 6 * em);
  ImGui::TableSetupColumn("Destination", 0, 17 * em);
  ImGui::TableSetupColumn("Required", 0, 5 * em);
  ImGui::TableSetupColumn("Original", 0, 24 * em);
  ImGui::TableSetupColumn("SHA-256", 0, 42 * em);
  ImGui::TableSetupScrollFreeze(1, 1);
  ImGui::TableHeadersRow();
  ImGuiListClipper clipper;
  clipper.Begin(static_cast<int>(plan.files.size()));
  while (clipper.Step()) {
    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
      const auto& file = plan.files[i];
      const auto original = util::pathToUtf8(file.original);
      const auto destination = util::pathToUtf8(file.destination);
      const auto* status = util::ReviewHandoffStatusName(file.status);
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::PushID(i);
      const bool problem = file.status != util::ReviewHandoffStatus::Ready;
      if (problem) ImGui::PushStyleColor(ImGuiCol_Text, warning);
      ImGui::Selectable(status, false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_NoAutoClosePopups);
      if (problem) ImGui::PopStyleColor();
      if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(34 * em);
        ImGui::Text("%s · %s", file.kind.c_str(), file.pointer.c_str());
        if (!file.diagnostic.empty()) ImGui::TextUnformatted(file.diagnostic.c_str());
        ImGui::Separator();
        ImGui::Text("Original  %s", original.c_str());
        ImGui::Text("Destination  %s", destination.c_str());
        if (file.fingerprint) {
          ImGui::Text("Observed  %llu bytes", static_cast<unsigned long long>(file.fingerprint->byteSize));
          ImGui::TextUnformatted(file.fingerprint->digest.c_str());
        }
        if (file.expected && file.expected != file.fingerprint) {
          ImGui::Text("Expected  %llu bytes", static_cast<unsigned long long>(file.expected->byteSize));
          ImGui::TextUnformatted(file.expected->digest.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
      }
      ImGui::PopID();
      ImGui::TableNextColumn(); ImGui::TextUnformatted(file.included ? "Yes" : "Omit");
      ImGui::TableNextColumn(); ImGui::TextUnformatted(file.kind.c_str());
      ImGui::TableNextColumn();
      if (file.fingerprint) ImGui::TextUnformatted(FileSize(file.fingerprint->byteSize).c_str());
      else ImGui::TextDisabled("—");
      ImGui::TableNextColumn(); ImGui::TextUnformatted(destination.c_str());
      ImGui::TableNextColumn(); ImGui::TextUnformatted(file.required ? "Yes" : "No");
      ImGui::TableNextColumn(); ImGui::TextUnformatted(original.c_str());
      ImGui::TableNextColumn(); ImGui::TextUnformatted(file.fingerprint ? file.fingerprint->digest.c_str() : "—");
    }
  }
  ImGui::EndTable();
}

void Progress(const ReviewHandoffUiState& state) {
  if (state.stopping) ImGui::TextDisabled("Cancelling…");
  else if (state.running == Action::Preview) ImGui::TextDisabled("Checking project dependencies…");
  else if (state.running == Action::Verify) ImGui::TextDisabled("Checking the handoff manifest and file hashes…");
  else if (state.preview && state.preview->totalBytes) {
    const auto total = state.preview->totalBytes;
    const auto text = state.copiedBytes >= total ? std::string("Verifying copied files…") :
        std::format("Copying {} of {}", FileSize(state.copiedBytes), FileSize(total));
    ImGui::ProgressBar(static_cast<float>(state.copiedBytes) / static_cast<float>(total),
                       {-1, 0}, text.c_str());
  }
}

} // namespace

struct GuiManager::ReviewHandoffPanel {
  bool requested{true}, includeMedia{true}, selectVerify{};
  std::string target, folder, error;
  fs::path suggestedName;

  void directoryInput(bool collect) {
    auto& path = collect ? target : folder;
    const auto* browse = collect ? "Browse parent…" : "Browse folder…";
    const float width = ImGui::CalcTextSize(browse).x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::TextUnformatted(collect ? "New handoff folder" : "Existing handoff folder");
    ImGui::SetNextItemWidth(-width - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::InputText("##directory", &path)) error.clear();
    ImGui::SameLine();
    if (ImGui::Button(browse)) {
      try {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        if (auto directory = PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder)) {
          path = util::pathToUtf8(collect ? *directory / suggestedName : *directory);
          error.clear();
        }
      } catch (const std::exception& e) { error = e.what(); }
    }
  }
};

void GuiManager::openReviewHandoff() {
  reviewHandoffPanel_ = std::make_shared<ReviewHandoffPanel>();
  auto& panel = *reviewHandoffPanel_;
  if (!reviewProjectUiState_.path.empty()) {
    const auto path = util::pathFromUtf8(reviewProjectUiState_.path);
    panel.suggestedName = path.stem();
    panel.suggestedName += "-handoff";
    panel.target = util::pathToUtf8(path.parent_path() / panel.suggestedName);
  }
}

void GuiManager::drawReviewHandoff() {
  if (!reviewHandoffPanel_) return;
  auto& panel = *reviewHandoffPanel_;
  const auto& state = reviewProjectUiState_.handoff;
  const bool busy = state.running.has_value() || reviewHandoffRequest_.has_value();
  constexpr auto title = "Collect Project";
  if (std::exchange(panel.requested, false)) ImGui::OpenPopup(title);
  const auto available = ImGui::GetMainViewport()->WorkSize;
  const auto scale = ImGui::GetStyle().FontScaleDpi;
  ImGui::SetNextWindowSize({std::min(960 * scale, available.x * .95f),
                            std::min(690 * scale, available.y * .95f)}, ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(title)) return;
  const auto request = [&](Action action) {
    try {
      fs::path directory;
      if (action == Action::Collect) directory = util::pathFromUtf8(panel.target);
      if (action == Action::Verify) directory = util::pathFromUtf8(panel.folder);
      reviewHandoffRequest_ = ReviewHandoffRequest{action, state.generation, std::move(directory), panel.includeMedia};
      panel.error.clear();
    } catch (const std::exception& e) { panel.error = e.what(); }
  };
  bool collecting = false;
  ImGui::BeginChild("##handoffBody", {0, -ImGui::GetFrameHeightWithSpacing()});
  if (ImGui::BeginTabBar("##handoffMode")) {
    const bool selectVerify = std::exchange(panel.selectVerify, false);
    if (ImGui::BeginTabItem("Collect files")) {
      collecting = true;
      if (!state.canPreview) {
        ImGui::TextWrapped("Open or save a review project to collect its files. Use Verify folder to check an existing handoff.");
      } else {
        ImGui::TextWrapped("Last saved project  %s", reviewProjectUiState_.path.c_str());
        if (reviewRecoveryUiState_.dirty || reviewRecoveryUiState_.nativeSceneDirty)
          ImGui::TextColored(warning, "Unsaved edits are excluded.");
        ImGui::TextWrapped("Save Project first to include review edits. Export native model edits separately.");
        ImGui::BeginDisabled(busy);
        panel.directoryInput(true);
        ImGui::TextDisabled("Existing folders are never replaced.");
        ImGui::Checkbox("Include recorded videos and camera sessions", &panel.includeMedia);
        if (ImGui::Button("Preview files")) request(Action::Preview);
        ImGui::EndDisabled();
        if (state.preview && state.preview->includeMedia != panel.includeMedia) {
          ImGui::TextWrapped("The recording choice changed. Preview the files again.");
        } else if (state.preview) {
          const auto& plan = *state.preview;
          ImGui::SeparatorText("Dependency preview");
          if (plan.ready)
            ImGui::Text("Project v%u    %zu entries    %s    %llu bytes", plan.projectVersion, plan.files.size(),
                        FileSize(plan.totalBytes).c_str(), static_cast<unsigned long long>(plan.totalBytes));
          else
            ImGui::Text("%zu entries    %s verified so far", plan.files.size(), FileSize(plan.totalBytes).c_str());
          if (!plan.ready)
            ImGui::TextColored(warning, "Resolve required files and preview again.");
          else if (!plan.complete)
            ImGui::TextColored(warning, "Partial handoff. Omitted recordings will be unavailable.");
          else ImGui::TextColored(success, state.publishedProject.empty()
              ? "Ready for a complete offline handoff." : "Complete handoff collected.");
          PreviewRows(plan);
          Diagnostics(plan.diagnostics);
        }
      }
      if (!state.publishedProject.empty()) ImGui::TextWrapped("Collected project  %s", state.publishedProject.c_str());
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Verify folder", nullptr, selectVerify ? ImGuiTabItemFlags_SetSelected : 0)) {
      ImGui::TextWrapped("Check a handoff against its manifest without opening the scene or changing the current project.");
      ImGui::BeginDisabled(busy);
      panel.directoryInput(false);
      ImGui::BeginDisabled(panel.folder.empty());
      if (ImGui::Button("Verify files")) request(Action::Verify);
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      if (state.verification && state.verifiedDirectory == panel.folder) {
        const auto& result = *state.verification;
        ImGui::SeparatorText("Verification");
        if (!result.valid) ImGui::TextColored(warning, "Verification failed.");
        else if (!result.complete) ImGui::TextColored(warning, "Included files verified. This handoff has omissions.");
        else ImGui::TextColored(success, "Complete handoff verified.");
        ImGui::Text("%s    %llu bytes", FileSize(result.totalBytes).c_str(),
                    static_cast<unsigned long long>(result.totalBytes));
        Diagnostics(result.diagnostics);
      }
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  if (!panel.error.empty()) ImGui::TextWrapped("%s", panel.error.c_str());
  else if (!state.diagnostic.empty()) ImGui::TextWrapped("%s", state.diagnostic.c_str());
  ImGui::EndChild();
  if (busy) {
    ImGui::BeginDisabled(state.stopping || !state.running);
    if (ImGui::Button("Cancel")) request(Action::Cancel);
    ImGui::EndDisabled();
    ImGui::SameLine();
    Progress(state);
  } else {
    // Keep publication and cancellation reachable while inspecting long manifests.
    if (collecting && !state.publishedProject.empty()) {
      if (ImGui::Button("Verify collected folder")) {
        panel.folder = util::pathToUtf8(util::pathFromUtf8(state.publishedProject).parent_path());
        panel.selectVerify = true;
        request(Action::Verify);
      }
      ImGui::SameLine();
    } else if (collecting && state.canPreview && state.preview && state.preview->includeMedia == panel.includeMedia) {
      ImGui::BeginDisabled(!state.preview->ready || panel.target.empty());
      if (ImGui::Button(state.preview->complete ? "Collect project" : "Collect without recordings"))
        request(Action::Collect);
      ImGui::EndDisabled();
      ImGui::SameLine();
    }
    if (ImGui::Button("Close")) {
      request(Action::Cancel);
      ImGui::CloseCurrentPopup();
      reviewHandoffPanel_.reset();
    }
  }
  ImGui::EndPopup();
}

} // namespace container::ui
