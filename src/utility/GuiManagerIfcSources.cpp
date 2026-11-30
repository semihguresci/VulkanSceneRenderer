#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <glm/gtc/quaternion.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

namespace container::ui {
namespace {

constexpr char kIfcSourcesWindow[] = "IFC Sources";
constexpr std::string_view kIfcWorkspaceExtension = ".vsrfederation";

bool HasSourceExtension(std::string_view path, std::string_view extension) {
  if (path.size() < extension.size()) return false;
  return std::ranges::equal(path.substr(path.size() - extension.size()), extension, [](char lhs, char rhs) {
    if (lhs >= 'A' && lhs <= 'Z') lhs = static_cast<char>(lhs + ('a' - 'A'));
    return lhs == rhs;
  });
}

std::optional<std::string> BrowseIfcSource(std::string &errorMessage) {
  try {
    auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
    if (const auto path = PickNativeModelPath(owner, NativeModelPickerMode::OpenModel)) {
      auto text = util::pathToUtf8(*path);
      if (HasSourceExtension(text, ".ifc")) {
        errorMessage.clear();
        return text;
      }
      errorMessage = "Choose an IFC (.ifc) file.";
    }
  } catch (const std::exception &error) {
    errorMessage = error.what();
  }
  return std::nullopt;
}

bool EditIfcVector(const char *id, std::array<double, 3> &values) {
  ImGui::PushID(id);
  bool edited{};
  if (ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 24.0f) {
    ImGui::SetNextItemWidth(-1.0f);
    edited = ImGui::InputScalarN("##XYZ", ImGuiDataType_Double, values.data(), 3, nullptr, nullptr, "%.15g");
  } else {
    constexpr std::array axes{"X", "Y", "Z"};
    for (size_t index = 0; index < axes.size(); ++index) {
      ImGui::SetNextItemWidth(-ImGui::CalcTextSize(axes[index]).x - ImGui::GetStyle().ItemInnerSpacing.x);
      edited |= ImGui::InputDouble(axes[index], &values[index], 0.0, 0.0, "%.15g");
    }
  }
  ImGui::PopID();
  return edited;
}

} // namespace

void GuiManager::openIfcSources() {
  ifcSourcesVisible_ = true;
  ifcSourcesFocus_ = true;
}

void GuiManager::selectIfcSource(const IfcSourcesUiRow &source) {
  if (selectedIfcSourceKey_ != source.key) {
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  }
  selectedIfcSourceKey_ = source.key;
  ifcSourceName_ = source.name;
  const glm::dmat4 placement = source.projectFromSourceMetres.value_or(glm::dmat4(1.0));
  const auto angles = glm::degrees(glm::eulerAngles(glm::quat_cast(glm::dmat3(placement))));
  ifcTranslationMetres_ = {placement[3].x, placement[3].y, placement[3].z};
  ifcRotationDegrees_ = {angles.x, angles.y, angles.z};
  ifcRotationEdited_ = false;
  ifcDeclareUnits_ = source.unitManual || !source.metresPerSourceUnit;
  ifcMetresPerSourceUnit_ = source.metresPerSourceUnit.value_or(0.0);
}

void GuiManager::setIfcSourcesUiState(IfcSourcesUiState state) {
  const auto previous = std::ranges::find(ifcSourcesUiState_.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
  const auto current = std::ranges::find(state.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
  if (state.workspacePath != ifcSourcesUiState_.workspacePath && !state.workspacePath.empty())
    ifcWorkspacePath_ = state.workspacePath;
  if (state.rows.empty()) {
    selectedIfcSourceKey_.clear();
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  } else if (current == state.rows.end()) {
    selectIfcSource(state.rows.front());
  } else if (previous == ifcSourcesUiState_.rows.end() || state.documentGeneration != ifcSourcesUiState_.documentGeneration ||
             current->name != previous->name || current->projectFromSourceMetres != previous->projectFromSourceMetres ||
             current->metresPerSourceUnit != previous->metresPerSourceUnit || current->unitManual != previous->unitManual) {
    selectIfcSource(*current);
  }
  if (previous != ifcSourcesUiState_.rows.end() && current != state.rows.end() && current->path != previous->path) {
    ifcRelinkPath_.clear();
    ifcRelinkPickerError_.clear();
  }
  ifcSourcesUiState_ = std::move(state);
}

std::optional<IfcSourcesRequest> GuiManager::consumeIfcSourcesRequest() {
  return std::exchange(ifcSourcesRequest_, std::nullopt);
}

void GuiManager::drawIfcSources(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !ifcSourcesVisible_) return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGuiID dockId{};
  if (const auto *sceneControls = ImGui::FindWindowByName("Scene Controls"))
    dockId = sceneControls->DockId;
  else if (const auto *settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls")))
    dockId = settings->DockId;
  if (dockId) {
    ImGui::SetNextWindowDockID(dockId, ImGuiCond_FirstUseEver);
  } else {
    const auto panel = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
        {workArea.position + glm::vec2(16.0f * dpi), glm::vec2(460.0f, 680.0f) * dpi});
    ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  }
  if (std::exchange(ifcSourcesFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kIfcSourcesWindow, &ifcSourcesVisible_)) {
    ImGui::End();
    return;
  }

  const auto &state = ifcSourcesUiState_;
  const float width = ImGui::GetContentRegionAvail().x;
  const float right = ImGui::GetCursorScreenPos().x + width;
  const auto &style = ImGui::GetStyle();
  const auto submit = [&](IfcSourcesRequest request) {
    request.documentGeneration = state.documentGeneration;
    ifcSourcesRequest_ = std::move(request);
  };
  const auto sameLineIfFits = [&](const char *label) {
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
        2.0f * style.FramePadding.x <= right)
      ImGui::SameLine();
  };

  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  ImGui::SetNextItemWidth(-1.0f);
  const bool addByPath = ImGui::InputTextWithHint("##IfcSourcePath", "IFC file path", &ifcAddPath_, ImGuiInputTextFlags_EnterReturnsTrue);
  if (ImGui::IsItemEdited()) ifcSourcesPickerError_.clear();
  if (ImGui::Button("Browse IFC...")) {
    if (auto path = BrowseIfcSource(ifcSourcesPickerError_)) {
      ifcAddPath_ = std::move(*path);
      submit({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
    }
  }
  sameLineIfFits("Add IFC");
  ImGui::BeginDisabled(ifcAddPath_.empty());
  const bool addClicked = ImGui::Button("Add IFC");
  ImGui::EndDisabled();
  if ((addClicked || addByPath) && !ifcAddPath_.empty()) {
    if (HasSourceExtension(ifcAddPath_, ".ifc")) {
      submit({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
      ifcSourcesPickerError_.clear();
    } else {
      ifcSourcesPickerError_ = "Choose an IFC (.ifc) file.";
    }
  }
  ImGui::EndDisabled();
  if (!ifcSourcesPickerError_.empty()) ImGui::TextWrapped("%s", ifcSourcesPickerError_.c_str());
  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.49f, 1.0f));
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError) ImGui::PopStyleColor();
  }
  if (state.busy && ImGui::Button("Cancel")) submit({.command = IfcSourcesCommand::Cancel});

  if (state.rows.empty()) {
    ImGui::TextWrapped("Add an IFC source or open a federation workspace.");
  } else {
    const bool showStatus = width >= ImGui::GetFontSize() * 21.0f;
    const auto rowCount = std::min(state.rows.size() + 1, size_t{7});
    const float tableHeight = static_cast<float>(rowCount) * (ImGui::GetFrameHeight() + 2.0f * style.CellPadding.y);
    constexpr auto tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
        ImGuiTableFlags_NoSavedSettings;
    if (ImGui::BeginTable("##IfcSourceRows", showStatus ? 3 : 2, tableFlags, {0.0f, tableHeight})) {
      ImGui::TableSetupColumn("Show", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
      if (showStatus) ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8.0f);
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(state.rows.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const auto &source = state.rows[static_cast<size_t>(index)];
          const auto &label = source.name.empty() ? source.key : source.name;
          ImGui::PushID(source.key.c_str());
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          bool visible = source.visible;
          ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
          if (ImGui::Checkbox("##IfcSourceVisible", &visible))
            submit({.command = IfcSourcesCommand::SetVisibility, .sourceKey = source.key, .visible = visible});
          ImGui::EndDisabled();
          ImGui::SetItemTooltip("Show %s", label.c_str());
          ImGui::TableNextColumn();
          ImGui::AlignTextToFramePadding();
          const auto position = ImGui::GetCursorScreenPos();
          const float nameWidth = ImGui::GetContentRegionAvail().x;
          if (ImGui::Selectable("##IfcSourceRow", selectedIfcSourceKey_ == source.key) && selectedIfcSourceKey_ != source.key)
            selectIfcSource(source);
          ImGui::SetItemTooltip("%s", source.path.c_str());
          auto *draw = ImGui::GetWindowDrawList();
          draw->PushClipRect(position, {position.x + nameWidth, position.y + ImGui::GetFrameHeight()}, true);
          draw->AddText({position.x, position.y + style.FramePadding.y}, ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
          draw->PopClipRect();
          if (showStatus) {
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(source.status.c_str());
            if (!source.diagnostic.empty()) ImGui::SetItemTooltip("%s", source.diagnostic.c_str());
          }
          ImGui::PopID();
        }
      }
      ImGui::EndTable();
    }
  }

  if (const auto selected = std::ranges::find(state.rows, selectedIfcSourceKey_, &IfcSourcesUiRow::key);
      selected != state.rows.end()) {
    const auto &source = *selected;
    ImGui::SeparatorText("Selected source");
    ImGui::TextWrapped("%s", source.path.c_str());
    if (!source.status.empty()) ImGui::TextDisabled("%s", source.status.c_str());
    if (!source.diagnostic.empty()) ImGui::TextWrapped("%s", source.diagnostic.c_str());
    ImGui::BeginDisabled(state.busy || source.busy || ifcSourcesRequest_.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    const bool renameByEnter = ImGui::InputTextWithHint("##IfcSourceName", "Discipline name", &ifcSourceName_, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool canRename = ifcSourceName_.find_first_not_of(" \r\t\n") != std::string::npos && ifcSourceName_ != source.name;
    ImGui::BeginDisabled(!canRename);
    const bool renameClicked = ImGui::Button("Rename");
    ImGui::EndDisabled();
    if (canRename && (renameClicked || renameByEnter))
      submit({.command = IfcSourcesCommand::Rename, .sourceKey = source.key, .name = ifcSourceName_});
    sameLineIfFits("Reload source");
    if (ImGui::Button("Reload source")) submit({.command = IfcSourcesCommand::Reload, .sourceKey = source.key});
    if (ImGui::TreeNode("Relink source...")) {
      ImGui::SetNextItemWidth(-1.0f);
      const bool relinkByEnter = ImGui::InputTextWithHint("##IfcRelinkPath", "Replacement IFC file path",
          &ifcRelinkPath_, ImGuiInputTextFlags_EnterReturnsTrue);
      if (ImGui::IsItemEdited()) ifcRelinkPickerError_.clear();
      if (ImGui::Button("Browse replacement...")) {
        if (auto path = BrowseIfcSource(ifcRelinkPickerError_)) ifcRelinkPath_ = std::move(*path);
      }
      sameLineIfFits("Relink source");
      const bool canRelink = HasSourceExtension(ifcRelinkPath_, ".ifc");
      ImGui::BeginDisabled(!canRelink);
      const bool relinkClicked = ImGui::Button("Relink source");
      ImGui::EndDisabled();
      if (canRelink && (relinkClicked || relinkByEnter))
        submit({.command = IfcSourcesCommand::Reload, .sourceKey = source.key, .path = ifcRelinkPath_});
      if (!ifcRelinkPickerError_.empty()) {
        ImGui::TextWrapped("%s", ifcRelinkPickerError_.c_str());
      } else if (!ifcRelinkPath_.empty() && !canRelink) {
        ImGui::TextWrapped("Choose an IFC (.ifc) file.");
      }
      ImGui::TreePop();
    }
    ImGui::EndDisabled();

    if (ImGui::TreeNodeEx("Units and placement", source.placed ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
      if (source.metresPerSourceUnit)
        ImGui::TextWrapped("%.12g metres per source unit (%s)", *source.metresPerSourceUnit,
                           source.unitManual ? "declared" : "IFC units");
      else
        ImGui::TextWrapped("Source length units are unavailable. Declare metres per source unit to place this model.");
      ImGui::TextWrapped("%s", source.coordinateEvidence.empty() ? "Coordinate evidence unavailable" : source.coordinateEvidence.c_str());

      ImGui::BeginDisabled(state.busy || source.busy || ifcSourcesRequest_.has_value());
      ImGui::Checkbox("Declare source units", &ifcDeclareUnits_);
      if (ifcDeclareUnits_) {
        ImGui::TextUnformatted("Metres per source unit");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputDouble("##IfcDeclaredUnit", &ifcMetresPerSourceUnit_, 0.0, 0.0, "%.12g");
        ImGui::SetItemTooltip("Enter 0.001 for a model authored in millimetres.");
      }
      ImGui::TextUnformatted("Translation XYZ (project metres)");
      EditIfcVector("Translation", ifcTranslationMetres_);
      ImGui::TextUnformatted("Rotation XYZ (degrees)");
      ImGui::SetItemTooltip("Rotate about X, then Y, then Z in the right-handed Y-up project frame.");
      ifcRotationEdited_ |= EditIfcVector("Rotation", ifcRotationDegrees_);

      const bool validUnit = ifcDeclareUnits_ ? std::isfinite(ifcMetresPerSourceUnit_) && ifcMetresPerSourceUnit_ > 0.0
                                               : source.metresPerSourceUnit.has_value() && !source.unitManual;
      const auto finite = [](double value) { return std::isfinite(value); };
      const bool validTransform = std::ranges::all_of(ifcTranslationMetres_, finite) &&
          std::ranges::all_of(ifcRotationDegrees_, finite);
      if (!validUnit || !validTransform) ImGui::TextWrapped("Placement requires finite coordinates and known positive source units.");
      ImGui::BeginDisabled(!validUnit || !validTransform);
      if (ImGui::Button("Apply placement")) {
        auto placement = source.projectFromSourceMetres.value_or(glm::dmat4(1.0));
        if (ifcRotationEdited_) {
          const glm::dvec3 rotation(ifcRotationDegrees_[0], ifcRotationDegrees_[1], ifcRotationDegrees_[2]);
          placement = glm::mat4_cast(glm::dquat(glm::radians(rotation)));
        }
        placement[3] = {ifcTranslationMetres_[0], ifcTranslationMetres_[1], ifcTranslationMetres_[2], 1.0};
        submit({.command = IfcSourcesCommand::ApplyPlacement, .sourceKey = source.key,
                .projectFromSourceMetres = placement,
                .declaredMetresPerSourceUnit = ifcDeclareUnits_ ? std::optional{ifcMetresPerSourceUnit_} : std::nullopt});
      }
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
  }

  if (ImGui::CollapsingHeader("Federation workspace", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##IfcWorkspacePath", "Workspace path (.vsrfederation)", &ifcWorkspacePath_);
    const bool validPath = HasSourceExtension(ifcWorkspacePath_, kIfcWorkspaceExtension);
    ImGui::BeginDisabled(!validPath);
    if (ImGui::Button("Open workspace")) submit({.command = IfcSourcesCommand::Open, .path = ifcWorkspacePath_});
    sameLineIfFits("Save workspace");
    ImGui::BeginDisabled(state.rows.empty());
    if (ImGui::Button("Save workspace")) submit({.command = IfcSourcesCommand::Save, .path = ifcWorkspacePath_});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!state.rows.empty() || !state.workspacePath.empty()) {
      sameLineIfFits("Close workspace");
      if (ImGui::Button("Close workspace")) submit({.command = IfcSourcesCommand::Close});
    }
    ImGui::EndDisabled();
    if (!validPath) ImGui::TextWrapped("Enter a .vsrfederation path.");
  }
  ImGui::End();
}

} // namespace container::ui
