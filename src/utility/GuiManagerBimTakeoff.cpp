#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <format>
#include <utility>

namespace container::ui {
namespace {
using Action = BimTakeoffCommand::Action;
using Status = util::BimTakeoffStatus;

constexpr const char* groupings[] = {"Source", "IFC class", "Object type", "Storey"};
constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
    ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
    ImGuiTableFlags_SizingFixedFit;

void SameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
          2 * style.FramePadding.x < ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
    ImGui::SameLine();
}

const char* DisplayUnit(util::BimQuantityKind kind) {
  if (kind == util::BimQuantityKind::Volume) return "m³";
  if (kind == util::BimQuantityKind::Area) return "m²";
  return util::BimTakeoffUnit(kind);
}

std::string Title(const std::string& set, const std::string& name, util::BimQuantityKind kind) {
  return set.empty() ? "Select an authored quantity" :
      std::format("{} / {}  ({})", set, name, DisplayUnit(kind));
}

void SourceTable(const util::BimTakeoffRecord& record) {
  if (!ImGui::TreeNode("Verified input revisions")) return;
  for (const auto& source : record.revisions) {
    ImGui::Text("%s  ·  %llu bytes", source.sourceKey.c_str(),
                static_cast<unsigned long long>(source.fingerprint.byteSize));
    ImGui::TextWrapped("%s", source.fingerprint.digest.c_str());
  }
  ImGui::TreePop();
}

void Occurrences(const char* id, const std::vector<util::BimTakeoffOccurrence>& products) {
  if (products.empty()) return;
  ImGui::BeginChild(id, {0, 5 * ImGui::GetTextLineHeightWithSpacing()}, ImGuiChildFlags_Borders,
                    ImGuiWindowFlags_HorizontalScrollbar);
  ImGuiListClipper clipper;
  clipper.Begin(static_cast<int>(products.size()));
  while (clipper.Step()) {
    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
      const auto& product = products[i];
      ImGui::Text("%s   %s   %s", product.sourceKey.c_str(), product.sourceId.c_str(), product.guid.c_str());
    }
  }
  ImGui::EndChild();
}

} // namespace

void GuiManager::setBimTakeoffUiState(BimTakeoffUiState state) {
  if (state.saved != bimTakeoffState_.saved || (state.stale && !bimTakeoffState_.stale) ||
      (!state.saved && state.choices != bimTakeoffState_.choices)) {
    bimTakeoffDraft_ = state.saved ? state.saved->definition : util::BimTakeoffDefinition{};
    bimTakeoffError_.clear();
  }
  if (state.result != bimTakeoffState_.result)
    bimTakeoffGroup_ = state.result && !state.result->groups.empty() ? state.result->groups.front().key : "";
  bimTakeoffState_ = std::move(state);
}

void GuiManager::openBimTakeoff() {
  bimTakeoffVisible_ = bimTakeoffFocus_ = true;
}

std::optional<BimTakeoffCommand> GuiManager::consumeBimTakeoffCommand() {
  return std::exchange(bimTakeoffCommand_, std::nullopt);
}

void GuiManager::drawBimTakeoff() {
  if (!bimTakeoffVisible_) return;
  const auto& view = bimTakeoffState_;
  auto& draft = bimTakeoffDraft_;
  const auto command = [&](Action action) -> BimTakeoffCommand& {
    return bimTakeoffCommand_.emplace(BimTakeoffCommand{.action = action, .generation = view.generation});
  };
  if (std::exchange(bimTakeoffFocus_, false)) ImGui::SetNextWindowFocus();
  ImGui::SetNextWindowSize({720, 620}, ImGuiCond_FirstUseEver);
  if (!ImGui::Begin("IFC quantity takeoff", &bimTakeoffVisible_,
                    view.dirty ? ImGuiWindowFlags_UnsavedDocument : ImGuiWindowFlags_None)) {
    ImGui::End();
    return;
  }

  if (view.busy) {
    ImGui::TextDisabled("Reading IFC sources…");
    ImGui::SameLine();
    if (ImGui::SmallButton("Cancel")) command(Action::Cancel);
  } else if (!view.available) {
    ImGui::TextWrapped("Open a native IFC or an IFC workspace to read authored product quantities.");
  }
  if (!view.diagnostic.empty()) ImGui::TextWrapped("%s", view.diagnostic.c_str());
  if (!view.unavailable.empty())
    ImGui::TextWrapped("Partial scope. Restore these IFC sources to include them in totals and enable export: %s",
                       view.unavailable.c_str());
  if (view.stale) {
    ImGui::TextColored({1, .77f, .35f, 1}, "Stale takeoff");
    ImGui::TextWrapped("The last verified inputs are unavailable or have changed. Check the source revisions and recompute to update totals.");
    if (view.saved && ImGui::TreeNode("Saved product references")) {
      Occurrences("##previous", view.saved->occurrences);
      Occurrences("##unresolved", view.saved->unresolved);
      ImGui::TreePop();
    }
  }
  if (view.saved) SourceTable(*view.saved);
  ImGui::BeginDisabled(view.busy);
  if (!view.result || ImGui::CollapsingHeader("Quantity and scope")) {
    if (!view.result) ImGui::SeparatorText("Quantity and scope");
    ImGui::BeginDisabled(view.stale);
    if (view.choices && view.choices->empty())
      ImGui::TextWrapped("These sources contain no supported authored scalar quantities.");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##quantity", Title(draft.set, draft.name, draft.kind).c_str())) {
      if (view.choices) {
        int id = 0;
        for (const auto& q : *view.choices) {
          ImGui::PushID(id++);
          const bool active = q.set == draft.set && q.name == draft.name && q.kind == draft.kind;
          if (ImGui::Selectable(Title(q.set, q.name, q.kind).c_str(), active)) {
            draft.set = q.set;
            draft.name = q.name;
            draft.kind = q.kind;
          }
          if (active) ImGui::SetItemDefaultFocus();
          ImGui::PopID();
        }
      }
      ImGui::EndCombo();
    }
    int by = static_cast<int>(draft.grouping);
    ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 5);
    if (ImGui::Combo("Group by", &by, groupings, IM_ARRAYSIZE(groupings)))
      draft.grouping = static_cast<util::BimTakeoffGrouping>(by);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##scope", "Filter source, product, GUID, class, type or storey", &draft.filter);
    if (draft.selected.empty()) ImGui::TextDisabled("All products in verified IFC sources");
    else ImGui::Text("%zu picked products", draft.selected.size());
    const auto& picked = view.picked;
    const bool inScope = picked && std::ranges::contains(draft.selected, *picked);
    ImGui::BeginDisabled(!picked || view.stale);
    if (ImGui::Button(inScope ? "Remove picked product" : "Add picked product") && picked) {
      if (inScope) std::erase(draft.selected, *picked);
      else draft.selected.push_back(*picked);
    }
    ImGui::EndDisabled();
    if (!draft.selected.empty()) {
      SameLineIfFits("Use all products");
      if (ImGui::Button("Use all products")) draft.selected.clear();
      if (ImGui::TreeNode("Selected occurrences")) {
        Occurrences("##scope-products", draft.selected);
        ImGui::TreePop();
      }
    }
    if (view.federated) ImGui::TextWrapped("Hidden and unplaced sources contribute when their IFC files are verified.");
    ImGui::EndDisabled();
    ImGui::BeginDisabled(draft.name.empty() || (!view.available && (!view.saved || !view.federated || !view.unavailable.empty())));
    if (ImGui::Button(view.saved ? "Recompute" : "Compute takeoff"))
      command(Action::Compute).definition = view.stale && view.saved ? view.saved->definition : draft;
    ImGui::EndDisabled();
    SameLineIfFits("Read sources");
    if (ImGui::Button("Read sources")) command(Action::Scan);
    if (view.saved) {
      SameLineIfFits("Clear takeoff");
      if (ImGui::Button("Clear takeoff")) ImGui::OpenPopup("Clear saved takeoff?");
      if (ImGui::BeginPopupModal("Clear saved takeoff?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("Remove this definition and its saved references from the document?");
        if (ImGui::Button("Remove")) {
          command(Action::Clear);
          ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
      }
    }
  } else {
    ImGui::TextWrapped("%s", Title(draft.set, draft.name, draft.kind).c_str());
    if (!draft.filter.empty()) ImGui::TextWrapped("Filter: %s", draft.filter.c_str());
    if (!draft.selected.empty()) ImGui::Text("%zu picked products", draft.selected.size());
  }
  if (view.dirty)
    ImGui::TextWrapped("%s", view.federated ? "Save the IFC workspace to keep this change." :
                                              "Use File > Save Project to keep this change.");
  if (view.result && !view.stale) {
    if (draft != view.result->record.definition) {
      ImGui::TextWrapped("The definition has changed. Recompute to show updated results.");
      if (ImGui::Button("Restore verified definition")) draft = view.result->record.definition;
    } else {
      drawBimTakeoffResults();
      ImGui::SeparatorText("Export verified report");
      ImGui::SetNextItemWidth(-1);
      ImGui::InputTextWithHint("##export", "Destination without extension", &bimTakeoffExportBase_);
      if (ImGui::Button("Browse folder")) {
        try {
          auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
          if (auto folder = PickNativeModelPath(owner, NativeModelPickerMode::SelectFolder))
            bimTakeoffExportBase_ = util::pathToUtf8(*folder / "ifc-takeoff");
          bimTakeoffError_.clear();
        } catch (const std::exception& e) { bimTakeoffError_ = e.what(); }
      }
      ImGui::BeginDisabled(bimTakeoffExportBase_.empty() || !view.unavailable.empty());
      for (bool csv : {true, false}) {
        const auto label = csv ? "Save CSV" : "Save JSON";
        SameLineIfFits(label);
        if (ImGui::Button(label)) {
          try {
            auto path = util::pathFromUtf8(bimTakeoffExportBase_ + (csv ? ".csv" : ".json"));
            command(csv ? Action::ExportCsv : Action::ExportJson).destination = std::move(path);
            bimTakeoffError_.clear();
          } catch (const std::exception& e) { bimTakeoffError_ = e.what(); }
        }
      }
      ImGui::EndDisabled();
      if (!bimTakeoffError_.empty()) ImGui::TextWrapped("%s", bimTakeoffError_.c_str());
    }
  }
  ImGui::EndDisabled();
  ImGui::End();
}

void GuiManager::drawBimTakeoffResults() {
  const auto& state = bimTakeoffState_;
  const auto& result = *state.result;
  const auto& counts = result.coverage;
  const auto unit = DisplayUnit(result.record.definition.kind);
  const auto height = ImGui::GetTextLineHeightWithSpacing();
  ImGui::SeparatorText("Authored total");
  if (counts.included) ImGui::Text("%.15g %s", result.total, unit);
  else ImGui::TextDisabled("Unavailable");
  ImGui::TextWrapped("Included %zu    Missing %zu    Invalid %zu    Excluded %zu    Unresolved %zu",
                     counts.included, counts.missing, counts.invalid, counts.excluded, counts.unresolved);
  if (result.groups.empty()) return;
  if (ImGui::BeginTable("##groups", 5, tableFlags, {0, height * std::clamp(result.groups.size() + 2, size_t{4}, size_t{9})})) {
    ImGui::TableSetupColumn(groupings[static_cast<int>(result.record.definition.grouping)], 0, 112);
    ImGui::TableSetupColumn("Total", 0, 78);
    ImGui::TableSetupColumn("Included", 0, 74);
    ImGui::TableSetupColumn("Missing", 0, 70);
    ImGui::TableSetupColumn("Invalid", 0, 65);
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(result.groups.size()));
    while (clipper.Step()) {
      for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
        const auto& group = result.groups[n];
        ImGui::PushID(n);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        if (ImGui::Selectable(group.key.empty() ? "(unspecified)" : group.key.c_str(), group.key == bimTakeoffGroup_,
                              ImGuiSelectableFlags_SpanAllColumns)) bimTakeoffGroup_ = group.key;
        ImGui::TableNextColumn();
        if (group.coverage.included) ImGui::Text("%.15g %s", group.total, unit);
        else ImGui::TextDisabled("Unavailable");
        ImGui::TableNextColumn(); ImGui::Text("%zu", group.coverage.included);
        ImGui::TableNextColumn(); ImGui::Text("%zu", group.coverage.missing);
        ImGui::TableNextColumn(); ImGui::Text("%zu", group.coverage.invalid);
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }
  const auto group = std::ranges::find(result.groups, bimTakeoffGroup_, &util::BimTakeoffGroup::key);
  if (group == result.groups.end()) return;
  ImGui::SeparatorText("Products · select a row to locate");
  const auto lines = std::clamp(group->contributions.size() + 2, size_t{4}, size_t{9});
  if (ImGui::BeginTable("##contributions", 7, tableFlags, {0, height * lines})) {
    ImGui::TableSetupColumn("Source / STEP", 0, 126);
    ImGui::TableSetupColumn("Canonical", 0, 92);
    ImGui::TableSetupColumn("Status", 0, 88);
    ImGui::TableSetupColumn("Product", 0, 180);
    ImGui::TableSetupColumn("Authored", 0, 135);
    ImGui::TableSetupColumn("IFC datatype", 0, 180);
    ImGui::TableSetupColumn("GlobalId", 0, 210);
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(group->contributions.size()));
    while (clipper.Step()) {
      for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
        const auto& row = result.contributions[group->contributions[n]];
        const auto& ref = row.product;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(n);
        const auto label = ref.sourceKey + " / " + ref.sourceId;
        const auto flags = ImGuiSelectableFlags_SpanAllColumns |
            (row.status == Status::Unresolved ? ImGuiSelectableFlags_Disabled : 0);
        if (ImGui::Selectable(label.c_str(), state.picked == ref, flags))
          bimTakeoffCommand_ = BimTakeoffCommand{.action = Action::Locate, .generation = state.generation, .target = ref};
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
          if (!row.diagnostic.empty()) ImGui::SetTooltip("%s", row.diagnostic.c_str());
          else if (row.quantity)
            ImGui::SetTooltip("%s  /  %s\n%s %s  (%s)", label.c_str(), row.name.c_str(),
                              row.quantity->originalValue.c_str(), row.quantity->originalUnit.c_str(),
                              row.quantity->explicitUnit ? "explicit unit" : "project default or dimensionless");
        }
        ImGui::PopID();
        ImGui::TableNextColumn();
        if (row.status == Status::Included) ImGui::Text("%.15g %s", *row.quantity->canonicalValue, unit);
        else ImGui::TextDisabled("—");
        ImGui::TableNextColumn(); ImGui::TextUnformatted(util::BimTakeoffStatusName(row.status));
        ImGui::TableNextColumn(); ImGui::TextUnformatted(row.name.c_str());
        if (row.quantity) {
          const auto& q = *row.quantity;
          ImGui::TableNextColumn();
          ImGui::Text("%s %s", q.originalValue.c_str(), q.originalUnit.c_str());
          ImGui::TableNextColumn(); ImGui::TextUnformatted(q.datatype.c_str());
        }
        ImGui::TableSetColumnIndex(6);
        ImGui::TextUnformatted(ref.guid.c_str());
      }
    }
    ImGui::EndTable();
  }
}

} // namespace container::ui
