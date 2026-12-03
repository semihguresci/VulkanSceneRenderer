#include "Container/utility/GuiManager.h"

#include "Container/utility/BimEquipmentUi.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <exception>
#include <format>
#include <span>
#include <string_view>
#include <utility>

namespace container::ui {

struct BimEquipmentPanelState {
  using Key = std::pair<std::string, std::string>;
  std::filesystem::path observedBindingsPath, observedRecordingPath;
  std::string bindingsPath, recordingPath, pickerError;
  robotics::TwinEquipmentBinding draft;
  std::optional<Key> editing, reading;
  std::optional<BimEquipmentRequest> replacingBindings;
  bool follow{};
};

namespace {

using Binding = robotics::TwinEquipmentBinding;
using Measurement = robotics::TwinEquipmentMeasurement;
using Type = robotics::TwinMeasurementType;
using Quality = robotics::TwinMeasurementQuality;
using Resolution = robotics::TwinEquipmentResolution::Status;
using Panel = BimEquipmentPanelState;
using Request = BimEquipmentRequest;
using Command = Request::Command;
using Picker = NativeBimEquipmentPickerMode;

constexpr ImVec4 goodColor{.55f, .84f, .68f, 1.f};
constexpr ImVec4 warningColor{1.f, .77f, .48f, 1.f};
constexpr ImVec4 errorColor{1.f, .62f, .56f, 1.f};
constexpr ImVec4 inactiveColor{.68f, .73f, .80f, 1.f};

template<class Row>
bool matches(const Row& row, const Panel::Key& key) {
  return row.source == key.first && row.channel == key.second;
}

bool blank(std::string_view text) {
  return text.find_first_not_of(" \t\r\n") == std::string_view::npos;
}

void sameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

bool button(const char* label, bool enabled) {
  ImGui::BeginDisabled(!enabled);
  const bool pressed = ImGui::Button(label);
  ImGui::EndDisabled();
  return pressed;
}

bool navFocus(const char* label) {
  const auto& navigation = *ImGui::GetCurrentContext();
  return navigation.NavWindow == ImGui::GetCurrentWindow() && navigation.NavId == ImGui::GetID(label);
}

bool selectableText(const char* id, const std::string& text, bool selected) {
  const auto position = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::Selectable(id, selected, ImGuiSelectableFlags_SpanAllColumns);
  ImGui::GetWindowDrawList()->AddText(position, ImGui::GetColorU32(ImGuiCol_Text), text.c_str());
  return clicked;
}

void syncPath(std::string& field, std::filesystem::path& observed, const std::filesystem::path& path) {
  if (observed == path) return;
  field = util::pathToUtf8(path);
  observed = path;
}

void pathField(const char* label, const char* id, std::string& value, Panel& panel, bool focus) {
  ImGui::TextUnformatted(label);
  if (focus) ImGui::SetKeyboardFocusHere();
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::InputText(id, &value)) panel.pickerError.clear();
}

void textField(const char* label, const char* id, std::string& value, bool focus = false) {
  ImGui::TextUnformatted(label);
  if (focus) ImGui::SetKeyboardFocusHere();
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputText(id, &value);
}

void showError(const std::string& message) {
  if (message.empty()) return;
  ImGui::PushStyleColor(ImGuiCol_Text, errorColor);
  ImGui::TextWrapped("%s", message.c_str());
  ImGui::PopStyleColor();
}

template<class Action>
void usePath(Panel& panel, Action action) {
  try {
    action();
    panel.pickerError.clear();
  } catch (const std::exception& error) {
    panel.pickerError = error.what();
  }
}

void openPicker(Panel& panel, Picker mode, const auto& accept) {
  usePath(panel, [&] {
    auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
    if (auto path = PickNativeBimEquipmentPath(owner, mode)) accept(std::move(*path));
  });
}

void selectedAsset(const BimEquipmentState& state) {
  if (!state.selectedAsset) {
    ImGui::TextDisabled("Select a BIM occurrence to inspect its equipment.");
    return;
  }
  const auto& asset = *state.selectedAsset;
  ImGui::TextWrapped("%s", state.selectedLabel.empty() ? asset.entityId.c_str() : state.selectedLabel.c_str());
  ImGui::TextWrapped("Occurrence  %s", asset.entityId.c_str());
  if (!asset.ifcGuid.empty()) ImGui::TextWrapped("IFC GUID  %s", asset.ifcGuid.c_str());
}

const Measurement* measurement(const BimEquipmentReadingRow& row) {
  return row.event ? std::get_if<Measurement>(&row.event->payload) : nullptr;
}

struct StatusText {
  const char* label;
  ImVec4 color;
};

StatusText readingQuality(const BimEquipmentReadingRow& row) {
  const auto* value = measurement(row);
  if (!value) return {"Missing", inactiveColor};
  if (row.stale) return {"Stale", warningColor};
  switch (value->quality) {
    case Quality::Good: return {"Good", goodColor};
    case Quality::Missing: return {"Missing", inactiveColor};
    case Quality::Bad: return {"Bad", errorColor};
  }
  return {"Unknown", inactiveColor};
}

std::string valueText(const BimEquipmentReadingRow& row, bool exact = false) {
  const auto* value = measurement(row);
  if (!value) return "—";
  std::string result;
  if (const auto* number = std::get_if<double>(&value->value))
    result = exact ? std::format("{:.17g}", *number) : std::format("{:.8g}", *number);
  else if (const auto* discrete = std::get_if<std::string>(&value->value))
    result = *discrete;
  else
    return "—";
  if (!value->unit.empty()) result += ' ' + value->unit;
  return result;
}

void readingDetail(const BimEquipmentReadingRow& row) {
  ImGui::TextWrapped("%s · %s", row.source.c_str(), row.channel.c_str());
  if (const auto* value = measurement(row)) {
    ImGui::TextWrapped("Source  %llu ns", static_cast<unsigned long long>(row.event->timestampNanoseconds));
    if (const auto received = row.event->receivedTimestampNanoseconds)
      ImGui::TextWrapped("Received  %llu ns", static_cast<unsigned long long>(*received));
    if (row.stale) {
      const auto reported = robotics::twinMeasurementQualityName(value->quality);
      ImGui::TextDisabled("Reported quality  %.*s", static_cast<int>(reported.size()), reported.data());
    }
  }
}

void drawReadings(const BimEquipmentState& state, Panel& panel) {
  if (!ImGui::CollapsingHeader("Readings", ImGuiTreeNodeFlags_DefaultOpen)) return;
  if (!state.clockId.empty()) {
    ImGui::TextWrapped("%s · %s", state.following ? "Following latest" : "Replay", state.clockId.c_str());
    if (state.sampleTimestampNanoseconds)
      ImGui::TextDisabled("Cursor  %llu ns", static_cast<unsigned long long>(*state.sampleTimestampNanoseconds));
  }
  if (!state.readings || state.readings->empty()) {
    if (state.selectedAsset) ImGui::TextDisabled("No equipment channels for this occurrence.");
    return;
  }
  const auto& rows = *state.readings;
  auto selected = rows.cbegin();
  if (panel.reading) {
    const auto found = std::ranges::find_if(rows, [&](const auto& row) { return matches(row, *panel.reading); });
    if (found != rows.cend()) selected = found;
  }
  const float rowHeight = ImGui::GetTextLineHeightWithSpacing();
  const bool scrolling = rows.size() > 5;
  const ImVec2 tableSize{0.f, scrolling ? 6.5f * rowHeight : 0.f};
  const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp |
                     (scrolling ? ImGuiTableFlags_ScrollY : 0);
  if (ImGui::BeginTable("##EquipmentReadings", 3, flags, tableSize)) {
    ImGui::TableSetupColumn("Measurement", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn("Quality", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Quality").x);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto row = rows.cbegin() + i;
        const auto* value = measurement(*row);
        const auto& name = value ? value->name : row->name;
        ImGui::PushID(i);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (selectableText("##Select reading", name, row == selected)) {
          selected = row;
          panel.reading = Panel::Key{row->source, row->channel};
        }
        if (ImGui::BeginItemTooltip()) {
          ImGui::TextUnformatted(name.c_str());
          readingDetail(*row);
          ImGui::EndTooltip();
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::TextUnformatted(valueText(*row).c_str());
        ImGui::SetItemTooltip("%s", valueText(*row, true).c_str());
        ImGui::TableSetColumnIndex(2);
        const auto quality = readingQuality(*row);
        ImGui::TextColored(quality.color, "%s", quality.label);
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }
  readingDetail(*selected);
}

void drawRecording(const BimEquipmentState& state, Panel& panel, std::vector<Request>& requests) {
  if (!ImGui::CollapsingHeader("Recording")) return;
  const bool canOpen = !state.busy && !blank(panel.recordingPath);
  const bool focus = (!canOpen && navFocus("Open recording")) || (state.busy && navFocus("Browse recording…"));
  pathField("Recording file", "##EquipmentRecordingPath", panel.recordingPath, panel, focus);
  ImGui::SetItemTooltip("Open a JSON recording or a SQLite telemetry history.");
  ImGui::Checkbox("Follow JSON snapshots", &panel.follow);
  ImGui::SetItemTooltip("Read new snapshots as the JSON recording changes.");
  const auto submit = [&](std::filesystem::path path) {
    requests.push_back({.command = Command::OpenRecording, .path = std::move(path), .follow = panel.follow});
  };
  if (button("Open recording", canOpen))
    usePath(panel, [&] { submit(util::pathFromUtf8(panel.recordingPath)); });
  sameLineIfFits("Browse recording…");
  if (button("Browse recording…", !state.busy)) openPicker(panel, Picker::OpenRecording, submit);
  if (!state.recordingStatus.empty()) ImGui::TextWrapped("%s", state.recordingStatus.c_str());
}

StatusText bindingStatus(Resolution status) {
  switch (status) {
    case Resolution::Resolved: return {"Resolved", goodColor};
    case Resolution::Unknown: return {"Unresolved", warningColor};
    case Resolution::Ambiguous: return {"Ambiguous", warningColor};
    case Resolution::Mismatch: return {"Mismatch", errorColor};
  }
  return {"Unresolved", warningColor};
}

void drawBindingRows(std::span<const BimEquipmentBindingRow> rows, Panel& panel) {
  if (rows.empty()) return;
  const bool scrolling = rows.size() > 5;
  const ImVec2 tableSize{0.f, scrolling ? 6.5f * ImGui::GetTextLineHeightWithSpacing() : 0.f};
  const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp |
                     (scrolling ? ImGuiTableFlags_ScrollY : 0);
  if (ImGui::BeginTable("##EquipmentBindings", 3, flags, tableSize)) {
    ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn("Channel", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Unresolved").x);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
      for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
        const auto& row = rows[static_cast<std::size_t>(i)];
        const auto& binding = row.binding;
        ImGui::PushID(i);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (selectableText("##Edit binding row", binding.source, panel.editing && matches(binding, *panel.editing))) {
          panel.editing = Panel::Key{binding.source, binding.channel};
          panel.draft = binding;
        }
        if (ImGui::BeginItemTooltip()) {
          ImGui::Text("%s · %s", binding.source.c_str(), binding.channel.c_str());
          if (!row.resolution.entityId.empty()) ImGui::TextUnformatted(row.resolution.entityId.c_str());
          if (!row.resolution.diagnostic.empty()) ImGui::TextUnformatted(row.resolution.diagnostic.c_str());
          ImGui::EndTooltip();
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::TextUnformatted(binding.channel.c_str());
        ImGui::TableSetColumnIndex(2);
        const auto status = bindingStatus(row.resolution.status);
        ImGui::TextColored(status.color, "%s", status.label);
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }
}

void drawBindingsFile(const BimEquipmentState& state, Panel& panel, std::vector<Request>& requests) {
  const bool idle = !state.busy;
  const bool canOpen = idle && !blank(panel.bindingsPath);
  const bool canSave = idle && state.bindings && (!blank(panel.bindingsPath) || !state.bindingsPath.empty());
  const bool canSaveAs = idle && static_cast<bool>(state.bindings);
  const bool focus = (!canOpen && navFocus("Open bindings")) || (!idle && navFocus("Browse bindings…")) ||
      (!canSave && navFocus("Save bindings")) || (!canSaveAs && navFocus("Save as…"));
  pathField("Bindings file", "##EquipmentBindingsPath", panel.bindingsPath, panel, focus);
  const auto open = [&](std::filesystem::path path) {
    Request request{.command = Command::OpenBindings, .path = std::move(path)};
    if (state.dirty) {
      panel.replacingBindings = std::move(request);
      ImGui::OpenPopup("Unsaved equipment bindings");
    } else {
      requests.push_back(std::move(request));
    }
  };
  if (button("Open bindings", canOpen)) usePath(panel, [&] { open(util::pathFromUtf8(panel.bindingsPath)); });
  sameLineIfFits("Browse bindings…");
  if (button("Browse bindings…", idle)) openPicker(panel, Picker::OpenBindings, open);
  sameLineIfFits("Save bindings");
  const auto save = [&](std::filesystem::path path) {
    requests.push_back({.command = Command::SaveBindings, .path = std::move(path)});
  };
  if (button("Save bindings", canSave)) usePath(panel, [&] {
    save(blank(panel.bindingsPath) ? std::filesystem::path{} : util::pathFromUtf8(panel.bindingsPath));
  });
  sameLineIfFits("Save as…");
  if (button("Save as…", canSaveAs)) openPicker(panel, Picker::SaveBindings, save);
  if (state.dirty) ImGui::TextColored(warningColor, "Unsaved changes");
  if (!state.status.empty()) ImGui::TextWrapped("%s", state.status.c_str());

  if (ImGui::BeginPopupModal("Unsaved equipment bindings", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 27.f);
    ImGui::TextUnformatted("Discard unsaved binding changes and open the selected file?");
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Keep editing")) {
      panel.replacingBindings.reset();
      ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();
    ImGui::SameLine();
    if (ImGui::Button("Discard and open")) {
      if (panel.replacingBindings) {
        panel.replacingBindings->discardChanges = true;
        requests.push_back(std::move(*panel.replacingBindings));
        panel.replacingBindings.reset();
      }
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
}

void drawBindingEditor(const BimEquipmentState& state, Panel& panel, std::vector<Request>& requests) {
  const auto rows = state.bindings ? std::span<const BimEquipmentBindingRow>(*state.bindings)
                                  : std::span<const BimEquipmentBindingRow>{};
  const auto edited = panel.editing ? std::ranges::find_if(rows, [&](const auto& row) {
    return matches(row.binding, *panel.editing);
  }) : rows.end();
  const bool editing = edited != rows.end();
  const bool showRebind = editing && (!state.selectedAsset || state.selectedAsset->entityId != edited->binding.entityId);
  const bool focusSource = (state.busy && navFocus("New binding")) ||
      (!editing && (navFocus("Update binding") || navFocus("Remove binding"))) ||
      ((!showRebind || !state.selectedAsset || state.busy) && navFocus("Rebind to selected"));
  if (!editing) panel.editing.reset();

  if (editing) {
    const auto& target = edited->binding;
    const auto& resolved = edited->resolution;
    if (!resolved.entityId.empty()) ImGui::TextWrapped("Bound occurrence  %s", resolved.entityId.c_str());
    else if (!target.entityId.empty()) ImGui::TextWrapped("Bound occurrence  %s", target.entityId.c_str());
    if (!target.ifcGuid.empty()) ImGui::TextWrapped("Bound IFC GUID  %s", target.ifcGuid.c_str());
    showError(resolved.diagnostic);
  }
  const bool fieldsValid = !blank(panel.draft.source) && !blank(panel.draft.channel) && !blank(panel.draft.name);
  const auto key = Panel::Key{panel.draft.source, panel.draft.channel};
  const auto duplicate = std::ranges::find_if(rows, [&](const auto& row) { return matches(row.binding, key); });
  const bool duplicateKey = duplicate != rows.end() && duplicate != edited;
  const bool canEdit = fieldsValid && !duplicateKey && !state.busy;
  const bool canBind = canEdit && static_cast<bool>(state.selectedAsset);
  const bool focusChannel = (!canBind && navFocus("Bind selected")) ||
      (!canEdit && navFocus("Update binding")) || (state.busy && navFocus("Remove binding"));

  const float availableWidth = ImGui::GetContentRegionAvail().x;
  const bool wide = availableWidth > 18.f * ImGui::GetFontSize();
  if (ImGui::BeginTable("##EquipmentBindingFields", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame)) {
    ImGui::TableNextColumn();
    textField("Source", "##EquipmentSource", panel.draft.source, focusSource);
    ImGui::TableNextColumn();
    textField("Channel", "##EquipmentChannel", panel.draft.channel, focusChannel);
    ImGui::TableNextColumn();
    textField("Measurement name", "##EquipmentName", panel.draft.name);
    ImGui::TableNextColumn();
    textField("Unit", "##EquipmentUnit", panel.draft.unit);
    ImGui::EndTable();
  }
  ImGui::TextUnformatted("Value type");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##EquipmentType", panel.draft.type == Type::Number ? "Number" : "Discrete state")) {
    for (const auto type : {Type::Number, Type::State}) {
      const bool current = panel.draft.type == type;
      if (ImGui::Selectable(type == Type::Number ? "Number" : "Discrete state", current)) panel.draft.type = type;
      if (current) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }

  const auto submit = [&](Command command, bool bindSelected) {
    Request request{.command = command, .binding = panel.draft, .bindSelected = bindSelected};
    if (panel.editing) {
      request.originalSource = panel.editing->first;
      request.originalChannel = panel.editing->second;
    }
    requests.push_back(std::move(request));
  };
  if (editing) {
    if (button("Update binding", canEdit)) {
      submit(Command::Upsert, false);
      if (key != *panel.editing) panel.editing.reset();
    }
    if (showRebind) {
      sameLineIfFits("Rebind to selected");
      if (button("Rebind to selected", canBind)) {
        submit(Command::Upsert, true);
        if (key != *panel.editing) panel.editing.reset();
      }
    }
    sameLineIfFits("Remove binding");
    if (button("Remove binding", !state.busy)) submit(Command::Remove, false);
    sameLineIfFits("New binding");
    if (button("New binding", !state.busy)) {
      panel.editing.reset();
      panel.draft = {};
    }
  } else {
    if (button("Bind selected", canBind)) submit(Command::Upsert, true);
  }
  if (duplicateKey) ImGui::TextWrapped("Select the existing row to edit it, or enter another channel.");
  drawBindingRows(rows, panel);
}

} // namespace

void GuiManager::drawBimEquipmentPanel() {
  if (!initialized_ || !imguiFrameOpen_ || !bimEquipmentVisible_) return;
  if (!bimEquipmentPanel_) bimEquipmentPanel_ = std::make_shared<BimEquipmentPanelState>();
  auto& panel = *bimEquipmentPanel_;
  const auto& state = bimEquipmentState_;

  if (panel.observedBindingsPath != state.bindingsPath) {
    syncPath(panel.bindingsPath, panel.observedBindingsPath, state.bindingsPath);
    panel.editing.reset();
    panel.draft = {};
  }
  if (panel.observedRecordingPath != state.recordingPath) {
    syncPath(panel.recordingPath, panel.observedRecordingPath, state.recordingPath);
    panel.follow = state.following;
  }

  const auto* controls = ImGui::FindWindowByName("Scene Controls");
  const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID dock = controls ? controls->DockId : settings ? settings->DockId : 0;
  if (dock && ImGui::DockBuilderGetNode(dock)) ImGui::SetNextWindowDockID(dock, ImGuiCond_FirstUseEver);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({std::min(500.f * dpi, work.x), std::min(735.f * dpi, work.y)}, ImGuiCond_FirstUseEver);
  if (std::exchange(bimEquipmentFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (ImGui::Begin(kBimEquipmentWindow, &bimEquipmentVisible_)) {
    selectedAsset(state);
    drawReadings(state, panel);
    drawRecording(state, panel, bimEquipmentRequests_);
    if (ImGui::CollapsingHeader("Bindings", ImGuiTreeNodeFlags_DefaultOpen)) {
      drawBindingsFile(state, panel, bimEquipmentRequests_);
      drawBindingEditor(state, panel, bimEquipmentRequests_);
    }
    showError(panel.pickerError);
  }
  ImGui::End();
}

} // namespace container::ui
