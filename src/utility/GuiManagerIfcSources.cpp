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
#include <iterator>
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

constexpr std::array kProjectAxes{"X", "Y", "Z"};
constexpr std::array kSiteAxes{"East", "North", "Height"};
constexpr std::array kNorthFirstAxes{"North", "East", "Height"};

bool EditIfcVector(const char *id, std::array<double, 3> &values,
                   const std::array<const char *, 3> &axes = kProjectAxes) {
  ImGui::PushID(id);
  bool edited{};
  if (ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 24.0f) {
    ImGui::SetNextItemWidth(-1.0f);
    edited = ImGui::InputScalarN("##XYZ", ImGuiDataType_Double, values.data(), 3, nullptr, nullptr, "%.15g");
  } else {
    for (size_t index = 0; index < axes.size(); ++index) {
      ImGui::SetNextItemWidth(-ImGui::CalcTextSize(axes[index]).x - ImGui::GetStyle().ItemInnerSpacing.x);
      edited |= ImGui::InputDouble(axes[index], &values[index], 0.0, 0.0, "%.15g");
    }
  }
  ImGui::PopID();
  return edited;
}

bool FiniteSitePoint(const util::SitePoint &point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

bool HasSiteText(std::string_view text) {
  return text.find_first_not_of(" \r\t\n") != std::string_view::npos;
}

bool SiteTextInput(const char *label, std::string &value) {
  ImGui::TextWrapped("%s", label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-1.0f);
  const bool edited = ImGui::InputText("##Value", &value);
  ImGui::PopID();
  return edited;
}

void SiteNumberInput(const char *label, double &value) {
  ImGui::TextWrapped("%s", label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputDouble("##Value", &value, 0.0, 0.0, "%.15g");
  ImGui::PopID();
}

constexpr std::array kSiteLayerNames{"Terrain", "Imagery", "Survey"};
constexpr std::array kSiteAxisLabels{"Easting, northing, height", "Northing, easting, height"};
constexpr std::array kTerrainRoleNames{"Ground (DTM)", "Surface (DSM)"};

bool IsTerrainPath(std::string_view path) {
  return HasSourceExtension(path, ".tif") || HasSourceExtension(path, ".tiff");
}

bool SameTerrainOptions(const util::SiteTerrainSettings &lhs, const util::SiteTerrainSettings &rhs) {
  const auto &a = lhs.window;
  const auto &b = rhs.window;
  return lhs.role == rhs.role && lhs.metresPerElevationUnit == rhs.metresPerElevationUnit &&
      a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

bool ValidTerrainWindow(const util::SiteTerrainWindow &window) {
  return (window.x == 0u && window.y == 0u && window.width == 0u && window.height == 0u) ||
      (window.width > 0u && window.height > 0u);
}

void EditTerrainSettings(util::SiteTerrainSettings &settings) {
  ImGui::TextUnformatted("Terrain role");
  int role = static_cast<int>(settings.role);
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::Combo("##TerrainRole", &role, kTerrainRoleNames.data(), static_cast<int>(kTerrainRoleNames.size())))
    settings.role = static_cast<util::SiteTerrainRole>(role);

  ImGui::TextWrapped("Raster window in pixels. Leave all four fields at zero for a top-left preview of up to 256 × 256 samples.");
  const std::array labels{"First column", "First row", "Columns", "Rows"};
  const std::array fields{&settings.window.x, &settings.window.y, &settings.window.width, &settings.window.height};
  const bool columns = ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 20.0f &&
      ImGui::BeginTable("TerrainWindowInputs", 2, ImGuiTableFlags_SizingStretchSame);
  for (size_t i = 0; i < fields.size(); ++i) {
    if (columns) ImGui::TableNextColumn();
    ImGui::TextUnformatted(labels[i]);
    ImGui::PushID(labels[i]);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputScalar("##Pixels", ImGuiDataType_U32, fields[i]);
    ImGui::PopID();
  }
  if (columns) ImGui::EndTable();
  if (!ValidTerrainWindow(settings.window))
    ImGui::TextWrapped("Set both window dimensions or leave all fields at zero.");

  bool declared = settings.metresPerElevationUnit.has_value();
  if (ImGui::Checkbox("Declare elevation units", &declared)) {
    if (declared) settings.metresPerElevationUnit = 1.0;
    else settings.metresPerElevationUnit.reset();
  }
  ImGui::SetItemTooltip("Use this when the GeoTIFF does not declare elevation units.");
  if (settings.metresPerElevationUnit)
    SiteNumberInput("Metres per elevation unit", *settings.metresPerElevationUnit);
}

bool ValidTerrainSettings(const util::SiteTerrainSettings &settings) {
  return ValidTerrainWindow(settings.window) && (!settings.metresPerElevationUnit ||
      (*settings.metresPerElevationUnit > 0.0 && std::isfinite(*settings.metresPerElevationUnit)));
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
  const bool sourceWorkspaceChanged = state.rows.empty() != ifcSourcesUiState_.rows.empty() ||
      (!state.rows.empty() && state.rows.front().key != ifcSourcesUiState_.rows.front().key);
  const auto &oldSite = ifcSourcesUiState_.site;
  const bool siteWorkspaceChanged = sourceWorkspaceChanged || state.site.has_value() != oldSite.has_value() ||
      (!state.workspacePath.empty() && !ifcSourcesUiState_.workspacePath.empty() &&
       state.workspacePath != ifcSourcesUiState_.workspacePath);
  const bool frameChanged = state.site && oldSite && state.site->frame != oldSite->frame;
  if (siteWorkspaceChanged || frameChanged) {
    ifcSiteFrameDraft_ = state.site ? state.site->frame : util::SiteFrame{};
  }
  if (siteWorkspaceChanged) {
    ifcSiteLayerDraft_ = {};
    ifcSiteLayerPath_.clear();
    ifcSiteCheckDraft_ = {};
    ifcSiteCheckLayerKey_.clear();
    ifcSiteCheckUsePick_ = false;
    ifcTerrainLayerDrafts_.clear();
    ifcTerrainPickerError_.clear();
  } else if (state.site) {
    std::erase_if(ifcTerrainLayerDrafts_, [&](const IfcTerrainLayerDraft &draft) {
      return std::ranges::find(state.site->layers, draft.key, &util::SiteLayer::key) == state.site->layers.end();
    });
  }
  if (state.site && (siteWorkspaceChanged || frameChanged) && ifcSiteLayerDraft_.horizontalReference.empty())
    ifcSiteLayerDraft_.horizontalReference = state.site->frame.horizontalReference;
  ifcSourcesUiState_ = std::move(state);
}

std::optional<IfcSourcesRequest> GuiManager::consumeIfcSourcesRequest() {
  return std::exchange(ifcSourcesRequest_, std::nullopt);
}

void GuiManager::queueIfcSourcesRequest(IfcSourcesRequest request) {
  request.documentGeneration = ifcSourcesUiState_.documentGeneration;
  ifcSourcesRequest_ = std::move(request);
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
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
    }
  }
  sameLineIfFits("Add IFC");
  ImGui::BeginDisabled(ifcAddPath_.empty());
  const bool addClicked = ImGui::Button("Add IFC");
  ImGui::EndDisabled();
  if ((addClicked || addByPath) && !ifcAddPath_.empty()) {
    if (HasSourceExtension(ifcAddPath_, ".ifc")) {
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Add, .path = ifcAddPath_, .visible = true});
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
  if (state.busy && ImGui::Button("Cancel")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Cancel});

  if (state.rows.empty()) {
    ImGui::TextWrapped(state.site ? "Add an IFC source to this site workspace." : "Add an IFC source or open a federation workspace.");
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
            queueIfcSourcesRequest({.command = IfcSourcesCommand::SetVisibility, .sourceKey = source.key, .visible = visible});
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
      queueIfcSourcesRequest({.command = IfcSourcesCommand::Rename, .sourceKey = source.key, .name = ifcSourceName_});
    sameLineIfFits("Reload source");
    if (ImGui::Button("Reload source")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Reload, .sourceKey = source.key});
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
        queueIfcSourcesRequest({.command = IfcSourcesCommand::Reload, .sourceKey = source.key, .path = ifcRelinkPath_});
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
      if (!source.horizontalReference.empty())
        ImGui::TextWrapped("Map CRS: %s", source.horizontalReference.c_str());
      if (!source.horizontalReference.empty() || !source.verticalReference.empty())
        ImGui::TextWrapped("Map height reference: %s", source.verticalReference.empty() ? "Unknown" : source.verticalReference.c_str());
      if (source.mapMetresPerUnit)
        ImGui::TextWrapped("Map units: %.12g metres per unit", *source.mapMetresPerUnit);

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
        queueIfcSourcesRequest({.command = IfcSourcesCommand::ApplyPlacement, .sourceKey = source.key,
                .projectFromSourceMetres = placement,
                .declaredMetresPerSourceUnit = ifcDeclareUnits_ ? std::optional{ifcMetresPerSourceUnit_} : std::nullopt});
      }
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
  }

  drawIfcSiteFrame();

  if (ImGui::CollapsingHeader("Federation workspace", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##IfcWorkspacePath", "Workspace path (.vsrfederation)", &ifcWorkspacePath_);
    const bool validPath = HasSourceExtension(ifcWorkspacePath_, kIfcWorkspaceExtension);
    ImGui::BeginDisabled(!validPath);
    if (ImGui::Button("Open workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Open, .path = ifcWorkspacePath_});
    sameLineIfFits("Save workspace");
    ImGui::BeginDisabled(state.rows.empty() && !state.site);
    if (ImGui::Button("Save workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Save, .path = ifcWorkspacePath_});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!state.rows.empty() || state.site || !state.workspacePath.empty()) {
      sameLineIfFits("Close workspace");
      if (ImGui::Button("Close workspace")) queueIfcSourcesRequest({.command = IfcSourcesCommand::Close});
    }
    ImGui::EndDisabled();
    if (!validPath) ImGui::TextWrapped("Enter a .vsrfederation path.");
  }
  ImGui::End();
}

void GuiManager::drawIfcSiteFrame() {
  if (!ImGui::CollapsingHeader("Site frame")) return;

  const auto &state = ifcSourcesUiState_;
  if (state.site) {
    const auto &frame = state.site->frame;
    ImGui::TextWrapped("Projected CRS: %s", frame.horizontalReference.c_str());
    ImGui::TextWrapped("Vertical reference: %s", frame.verticalReference.empty() ? "Unknown" : frame.verticalReference.c_str());
    ImGui::TextWrapped("Origin (m): E %.12g, N %.12g, H %.12g",
        frame.originMetres[0], frame.originMetres[1], frame.originMetres[2]);
    ImGui::TextWrapped("Project +X: %.12g degrees from east toward north", frame.projectXAngleDegrees);
  }
  if (ImGui::TreeNodeEx("Frame definition", state.site ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
    auto &draft = ifcSiteFrameDraft_;
    SiteTextInput("Projected horizontal CRS", draft.horizontalReference);
    SiteTextInput("Vertical reference (empty if unknown)", draft.verticalReference);
    ImGui::TextWrapped("Site origin East, North, Height (m)");
    EditIfcVector("Site origin", draft.originMetres, kSiteAxes);
    SiteNumberInput("Project +X angle (degrees)", draft.projectXAngleDegrees);
    ImGui::SetItemTooltip("Positive angles turn from easting toward northing. Project coordinates use +Y up.");
    const bool valid = HasSiteText(draft.horizontalReference) && FiniteSitePoint(draft.originMetres) &&
        std::isfinite(draft.projectXAngleDegrees);
    ImGui::BeginDisabled(!valid);
    if (ImGui::Button("Apply site frame"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetSiteFrame, .siteFrame = draft});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::TreePop();
  }

  if (!state.site) return;
  drawIfcTerrainPick();
  if (ImGui::TreeNode("Layer references")) {
    drawIfcSiteLayers(*state.site);
    ImGui::TreePop();
  }
  if (ImGui::TreeNode("Control checks")) {
    drawIfcSiteChecks(*state.site);
    ImGui::TreePop();
  }
}

void GuiManager::drawIfcSiteLayers(const util::SiteWorkspace &site) {
  const auto &state = ifcSourcesUiState_;
  ImGui::TextWrapped("Register local terrain, imagery, or survey files in the site's projected CRS. "
                     "Reproject data in another CRS before registering it.");
  for (size_t index = 0; index < site.layers.size(); ++index) {
    const auto &layer = site.layers[index];
    ImGui::PushID(layer.key.c_str());
    std::string label = layer.name.empty() ? util::pathToUtf8(layer.path.filename()) : layer.name;
    if (label.empty()) label = layer.key;
    if (layer.terrain) label = std::string(kTerrainRoleNames[static_cast<size_t>(layer.terrain->role)]) + " / " + label;
    const bool open = ImGui::TreeNodeEx("LayerReference", 0, "%s", label.c_str());
    if (open) {
      ImGui::TextWrapped("%s", util::pathToUtf8(layer.path).c_str());
      if (index < state.siteLayerDiagnostics.size() && !state.siteLayerDiagnostics[index].empty())
        ImGui::TextWrapped("%s", state.siteLayerDiagnostics[index].c_str());
      ImGui::TextWrapped("%s: %s", kSiteLayerNames[static_cast<size_t>(layer.kind)], layer.horizontalReference.c_str());
      ImGui::TextWrapped("Axis order: %s", kSiteAxisLabels[static_cast<size_t>(layer.axisOrder)]);
      ImGui::TextWrapped("Scale: %.12g metres per unit", layer.metresPerUnit);
      ImGui::TextWrapped("Vertical reference: %s", layer.verticalReference.empty() ? "Unknown" : layer.verticalReference.c_str());
      if (layer.heightConversion)
        ImGui::TextWrapped("Height offset to site: %+.12g m (%s)",
            layer.heightConversion->offsetMetres, layer.heightConversion->method.c_str());
      if (layer.kind == util::SiteLayerKind::Terrain) drawIfcTerrainLayer(layer);
      if (!layer.fingerprint.digest.empty() && ImGui::TreeNode("Source fingerprint and placement")) {
        ImGui::TextWrapped("SHA-256: %s", layer.fingerprint.digest.c_str());
        ImGui::TextWrapped("Transform from layer coordinates to project XYZ (m)");
        const auto &matrix = layer.projectFromSource;
        for (size_t row = 0; row < 3; ++row)
          ImGui::TextWrapped("%s: %.12g, %.12g, %.12g, %.12g", kProjectAxes[row],
              matrix[row], matrix[4 + row], matrix[8 + row], matrix[12 + row]);
        ImGui::TreePop();
      }
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      if (ImGui::SmallButton("Remove layer"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteLayer, .sourceKey = layer.key});
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::PopID();
  }

  if (site.layers.size() >= util::kMaxSiteLayers || !ImGui::TreeNodeEx("Register layer", site.layers.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    return;
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  auto &draft = ifcSiteLayerDraft_;
  if (SiteTextInput("Local file path", ifcSiteLayerPath_)) ifcTerrainPickerError_.clear();
  SiteTextInput("Layer name (optional)", draft.name);
  ImGui::TextUnformatted("Layer kind");
  int kind = static_cast<int>(draft.kind);
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::Combo("##LayerKind", &kind, kSiteLayerNames.data(), static_cast<int>(kSiteLayerNames.size())))
    draft.kind = static_cast<util::SiteLayerKind>(kind);
  const bool terrain = draft.kind == util::SiteLayerKind::Terrain;
  if (terrain) {
    if (ImGui::Button("Browse GeoTIFF...")) {
      try {
        auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
        if (const auto path = PickNativeTerrainPath(owner)) {
          ifcSiteLayerPath_ = util::pathToUtf8(*path);
          ifcTerrainPickerError_.clear();
        }
      } catch (const std::exception &error) {
        ifcTerrainPickerError_ = error.what();
      }
    }
    if (!ifcTerrainPickerError_.empty()) ImGui::TextWrapped("%s", ifcTerrainPickerError_.c_str());
    if (!ifcSiteLayerPath_.empty() && !IsTerrainPath(ifcSiteLayerPath_))
      ImGui::TextWrapped("Choose a local .tif or .tiff elevation file.");
    if (!draft.terrain) draft.terrain.emplace();
    EditTerrainSettings(*draft.terrain);
  }
  SiteTextInput("Layer horizontal CRS", draft.horizontalReference);
  SiteTextInput("Layer vertical reference (empty if unknown)", draft.verticalReference);
  if (terrain) {
    ImGui::TextWrapped("GeoTIFF coordinate order: easting, northing, elevation");
    SiteNumberInput("Metres per horizontal map unit", draft.metresPerUnit);
  } else {
    ImGui::TextUnformatted("Source coordinate order");
    int axisOrder = static_cast<int>(draft.axisOrder);
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("##AxisOrder", &axisOrder, kSiteAxisLabels.data(), static_cast<int>(kSiteAxisLabels.size())))
      draft.axisOrder = static_cast<util::SiteAxisOrder>(axisOrder);
    SiteNumberInput("Metres per layer unit", draft.metresPerUnit);
  }

  const bool knownVerticalReferences = HasSiteText(site.frame.verticalReference) && HasSiteText(draft.verticalReference);
  const bool compatibleHeight = util::CompatibleSiteHeights(site.frame.verticalReference, draft.verticalReference);
  const bool canConvertHeight = knownVerticalReferences && !compatibleHeight;
  if (canConvertHeight) {
    bool convert = draft.heightConversion.has_value();
    if (ImGui::Checkbox("Document a height offset", &convert)) {
      if (convert) draft.heightConversion.emplace();
      else draft.heightConversion.reset();
    }
    if (auto &conversion = draft.heightConversion) {
      SiteNumberInput("Add to layer height (m)", conversion->offsetMetres);
      SiteTextInput("Offset method or evidence", conversion->method);
    }
  }
  if (!compatibleHeight && !(canConvertHeight && draft.heightConversion))
    ImGui::TextWrapped("Height comparisons are unavailable with these references.");

  const bool matchingCrs = HasSiteText(draft.horizontalReference) &&
      util::NormalizeSiteReference(draft.horizontalReference) == util::NormalizeSiteReference(site.frame.horizontalReference);
  if (HasSiteText(draft.horizontalReference) && !matchingCrs)
    ImGui::TextWrapped("Use a file in the site CRS or reproject it first.");
  const bool validConversion = !canConvertHeight || !draft.heightConversion ||
      (std::isfinite(draft.heightConversion->offsetMetres) && HasSiteText(draft.heightConversion->method));
  const bool rasterInputValid = !terrain || (IsTerrainPath(ifcSiteLayerPath_) && ValidTerrainSettings(*draft.terrain));
  const bool canRegister = matchingCrs && HasSiteText(ifcSiteLayerPath_) &&
      draft.metresPerUnit > 0.0 && std::isfinite(draft.metresPerUnit) && validConversion && rasterInputValid;
  ImGui::BeginDisabled(!canRegister);
  if (ImGui::Button("Register layer")) {
    auto layer = draft;
    if (!canConvertHeight) layer.heightConversion.reset();
    if (terrain) layer.axisOrder = util::SiteAxisOrder::EastingNorthingHeight;
    else layer.terrain.reset();
    queueIfcSourcesRequest({.command = IfcSourcesCommand::AddSiteLayer, .path = ifcSiteLayerPath_, .siteLayer = std::move(layer)});
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  ImGui::TreePop();
}

void GuiManager::drawIfcTerrainLayer(const util::SiteLayer &layer) {
  const auto &state = ifcSourcesUiState_;
  const auto stats = std::ranges::find(state.terrainLayers, layer.key, &IfcTerrainLayerUiState::key);
  if (stats != state.terrainLayers.end()) {
    if (!stats->status.empty()) ImGui::TextWrapped("Terrain: %s", stats->status.c_str());
    if (!stats->diagnostic.empty()) ImGui::TextWrapped("%s", stats->diagnostic.c_str());
  }

  if (const auto &terrain = layer.terrain) {
    const auto &window = terrain->window;
    ImGui::TextWrapped("Window: col %u, row %u, %u × %u samples", window.x, window.y, window.width, window.height);
    if (terrain->metresPerElevationUnit)
      ImGui::TextWrapped("Elevation scale: %.12g metres per source unit", *terrain->metresPerElevationUnit);
    if (const auto &raster = terrain->raster;
        raster && ImGui::TreeNode("GeoTIFF metadata")) {
      ImGui::TextWrapped("Raster: %u × %u samples, tiles %u × %u",
          raster->width, raster->height, raster->tileWidth, raster->tileHeight);
      ImGui::TextWrapped("%s. Coordinates and samples use pixel centers.",
          raster->pixelIsPoint ? "PixelIsPoint" : "PixelIsArea");
      if (raster->noData) ImGui::TextWrapped("Source NoData value: %.12g", *raster->noData);
      else if (raster->hasNoData) ImGui::TextUnformatted("Source NoData mask is present.");
      else ImGui::TextUnformatted("No NoData value declared.");
      const auto &transform = raster->projectedFromSample;
      ImGui::TextWrapped("Pixel-center affine (map units, origin / column / row)");
      ImGui::TextWrapped("E: %.12g, %.12g, %.12g", transform[0], transform[1], transform[2]);
      ImGui::TextWrapped("N: %.12g, %.12g, %.12g", transform[3], transform[4], transform[5]);
      ImGui::TreePop();
    }
  }
  const bool sampled = stats != state.terrainLayers.end() && stats->totalSamples != 0u;
  if (sampled) {
    ImGui::TextWrapped("Resolution: %.9g m / column, %.9g m / row",
        stats->columnResolutionMetres, stats->rowResolutionMetres);
    ImGui::TextWrapped("Valid samples: %llu / %llu",
        static_cast<unsigned long long>(stats->validSamples), static_cast<unsigned long long>(stats->totalSamples));
    ImGui::TextWrapped("Tiles decoded: %llu   Cache hits: %llu",
        static_cast<unsigned long long>(stats->tilesRead), static_cast<unsigned long long>(stats->cacheHits));
    constexpr double bytesPerMiB = 1024.0 * 1024.0;
    ImGui::TextWrapped("Peak raster working memory: %.3f MiB", static_cast<double>(stats->peakWorkingBytes) / bytesPerMiB);
    if (stats->displayDetail == 0u) ImGui::TextUnformatted("Display LOD: full resolution");
    else ImGui::TextWrapped("Display LOD: %u", stats->displayDetail);
  }

  auto draft = std::ranges::find(ifcTerrainLayerDrafts_, layer.key, &IfcTerrainLayerDraft::key);
  if (draft == ifcTerrainLayerDrafts_.end()) {
    ifcTerrainLayerDrafts_.push_back({.key = layer.key,
        .applied = layer.terrain, .settings = layer.terrain.value_or(util::SiteTerrainSettings{})});
    draft = std::prev(ifcTerrainLayerDrafts_.end());
  }
  if (draft->applied.has_value() != layer.terrain.has_value() ||
      (draft->applied && !SameTerrainOptions(*draft->applied, *layer.terrain))) {
    draft->applied = layer.terrain;
    draft->settings = layer.terrain.value_or(util::SiteTerrainSettings{});
  }

  const bool hasTerrain = layer.terrain.has_value();
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  if (hasTerrain) {
    bool visible = layer.terrain->visible;
    if (ImGui::Checkbox("Show terrain", &visible)) {
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetTerrainVisibility, .sourceKey = layer.key, .visible = visible});
    }
  }
  if (ImGui::TreeNodeEx("Raster settings", hasTerrain ? 0 : ImGuiTreeNodeFlags_DefaultOpen)) {
    EditTerrainSettings(draft->settings);
    const bool geoTiff = IsTerrainPath(util::pathToUtf8(layer.path));
    if (!geoTiff) ImGui::TextWrapped("A local .tif or .tiff elevation file is required to load a raster window.");
    bool withinRaster = true;
    if (hasTerrain && layer.terrain->raster && draft->settings.window.width != 0u) {
      const auto &window = draft->settings.window;
      const auto &raster = *layer.terrain->raster;
      withinRaster = uint64_t(window.x) + window.width <= raster.width &&
          uint64_t(window.y) + window.height <= raster.height;
      if (!withinRaster) ImGui::TextWrapped("The window extends beyond the source raster.");
    }
    ImGui::BeginDisabled(!geoTiff || !withinRaster || !ValidTerrainSettings(draft->settings));
    if (ImGui::Button(hasTerrain ? "Update raster window" : "Load raster window")) {
      auto settings = draft->settings;
      settings.visible = !hasTerrain || layer.terrain->visible;
      settings.raster.reset();
      queueIfcSourcesRequest({.command = IfcSourcesCommand::SetTerrainWindow, .sourceKey = layer.key,
                             .terrainSettings = std::move(settings)});
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  if (sampled && ImGui::TreeNode("Export elevation samples")) {
    ImGui::TextWrapped("Export cell-center samples and validity at the loaded window's native resolution.");
    SiteTextInput("CSV destination", draft->exportPath);
    ImGui::BeginDisabled(!HasSourceExtension(draft->exportPath, ".csv"));
    if (ImGui::Button("Export terrain samples"))
      queueIfcSourcesRequest({.command = IfcSourcesCommand::ExportTerrainSamples, .sourceKey = layer.key, .path = draft->exportPath});
    ImGui::EndDisabled();
    ImGui::TreePop();
  }
  ImGui::EndDisabled();
}

void GuiManager::drawIfcTerrainPick() {
  const auto &state = ifcSourcesUiState_;
  if (!state.terrainPick) return;
  const auto &pick = *state.terrainPick;
  const auto layer = std::ranges::find(state.site->layers, pick.key, &util::SiteLayer::key);
  if (layer == state.site->layers.end() || !layer->terrain || !layer->terrain->visible) return;
  ImGui::SeparatorText("Terrain pick");
  ImGui::TextWrapped("%s", pick.name.c_str());
  ImGui::TextWrapped("Project XYZ (m, +Y up): %.12g, %.12g, %.12g",
      pick.projectMetres[0], pick.projectMetres[1], pick.projectMetres[2]);
  ImGui::TextWrapped("Site easting: %.12g m", pick.siteMetres[0]);
  ImGui::TextWrapped("Site northing: %.12g m", pick.siteMetres[1]);
  ImGui::TextWrapped("Elevation: %.12g source units", pick.rawElevation);
  ImGui::SetItemTooltip("Terrain picks use the native sample window and valid cells.");
  if (pick.heightVerified)
    ImGui::TextWrapped("Site height: %.12g m (%s)", pick.siteMetres[2], state.site->frame.verticalReference.c_str());
  else
    ImGui::TextWrapped("Site height unavailable. The terrain height datum is unverified.");
}

void GuiManager::drawIfcSiteChecks(const util::SiteWorkspace &site) {
  const auto &state = ifcSourcesUiState_;
  for (size_t index = 0; index < site.checks.size(); ++index) {
    const auto &check = site.checks[index];
    ImGui::PushID(static_cast<int>(index));
    if (ImGui::TreeNodeEx("SavedControlCheck", 0, "%s", check.name.c_str())) {
      const auto layer = std::ranges::find(site.layers, check.layerKey, &util::SiteLayer::key);
      if (layer != site.layers.end())
        ImGui::TextWrapped("Layer: %s", layer->name.c_str());
      if (index < state.siteCheckResiduals.size() && state.siteCheckResiduals[index]) {
        const auto &residual = *state.siteCheckResiduals[index];
        ImGui::TextWrapped("Horizontal residual: %.9g m", residual.horizontalMetres);
        ImGui::TextWrapped("Layer minus project: E %+.9g m, N %+.9g m",
            residual.deltaEastMetres, residual.deltaNorthMetres);
        if (residual.verticalMetres)
          ImGui::TextWrapped("Vertical residual (layer minus project): %+.9g m", *residual.verticalMetres);
        else
          ImGui::TextWrapped("Vertical residual unavailable. %s", residual.verticalDiagnostic.c_str());
      } else {
        ImGui::TextWrapped("Stale control check. Its layer or IFC witness could not be verified.");
      }
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      if (ImGui::SmallButton("Remove control check"))
        queueIfcSourcesRequest({.command = IfcSourcesCommand::RemoveSiteCheck, .siteCheckIndex = index});
      ImGui::EndDisabled();
      ImGui::TreePop();
    }
    ImGui::PopID();
  }

  if (site.layers.empty()) {
    ImGui::TextWrapped("Register a layer to compare a project point with a surveyed point.");
    return;
  }
  if (site.checks.size() >= util::kMaxSiteChecks || !ImGui::TreeNodeEx("New control check", site.checks.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0))
    return;
  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  auto layer = std::ranges::find(site.layers, ifcSiteCheckLayerKey_, &util::SiteLayer::key);
  if (layer == site.layers.end()) {
    layer = site.layers.begin();
    ifcSiteCheckLayerKey_ = layer->key;
  }
  ImGui::TextUnformatted("Source layer");
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::BeginCombo("##CheckLayer", layer->name.c_str())) {
    for (auto entry = site.layers.begin(); entry != site.layers.end(); ++entry) {
      ImGui::PushID(entry->key.c_str());
      if (ImGui::Selectable(entry->name.c_str(), entry == layer)) {
        layer = entry;
        ifcSiteCheckLayerKey_ = entry->key;
      }
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  const auto layerIndex = static_cast<size_t>(layer - site.layers.begin());
  const bool usableLayer = layerIndex >= state.siteLayerDiagnostics.size() || state.siteLayerDiagnostics[layerIndex].empty();
  if (!usableLayer) ImGui::TextWrapped("%s", state.siteLayerDiagnostics[layerIndex].c_str());

  auto &draft = ifcSiteCheckDraft_;
  SiteTextInput("Control check name", draft.name);
  ImGui::BeginDisabled(!state.pickedProjectMetres && !ifcSiteCheckUsePick_);
  ImGui::Checkbox("Use BIM pick", &ifcSiteCheckUsePick_);
  ImGui::EndDisabled();
  if (ifcSiteCheckUsePick_ && !state.pickedProjectMetres)
    ImGui::TextWrapped("Pick an IFC point in the viewport.");
  const auto &project = ifcSiteCheckUsePick_ && state.pickedProjectMetres ? *state.pickedProjectMetres : draft.projectMetres;
  if (ifcSiteCheckUsePick_) {
    if (state.pickedProjectMetres)
      ImGui::TextWrapped("Picked project XYZ (m): %.12g, %.12g, %.12g", project[0], project[1], project[2]);
  } else {
    ImGui::TextUnformatted("Project XYZ (m, +Y up)");
    EditIfcVector("Project check point", draft.projectMetres);
  }
  if (layer->terrain)
    ImGui::TextWrapped("Observation (east and north in map units, height in elevation units)");
  else
    ImGui::TextWrapped("Observation in layer units (%s)", kSiteAxisLabels[static_cast<size_t>(layer->axisOrder)]);
  EditIfcVector("Layer check point", draft.layerCoordinates,
      layer->axisOrder == util::SiteAxisOrder::EastingNorthingHeight ? kSiteAxes : kNorthFirstAxes);
  const bool valid = usableLayer && HasSiteText(draft.name) && FiniteSitePoint(project) && FiniteSitePoint(draft.layerCoordinates) &&
      (!ifcSiteCheckUsePick_ || state.pickedProjectMetres.has_value());
  ImGui::BeginDisabled(!valid);
  if (ImGui::Button("Save control check")) {
    auto check = draft;
    check.projectMetres = project;
    check.layerKey = layer->key;
    queueIfcSourcesRequest({.command = IfcSourcesCommand::SaveSiteCheck, .siteCheck = std::move(check), .useSitePick = ifcSiteCheckUsePick_});
  }
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  ImGui::TreePop();
}

} // namespace container::ui
