#include "Container/utility/A2uiPanel.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace container::ui::a2ui {
namespace {

struct Interaction {
  std::string surface;
  std::string component;
  std::string value;
};

struct Interactions {
  std::optional<Interaction> selection, number, button;
};

void text(std::string_view value, float width) {
  ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
  ImGui::TextUnformatted(value.data(), value.data() + value.size());
  ImGui::PopTextWrapPos();
}

bool itemDescribed() {
  return ImGui::IsItemFocused() ||
      ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled);
}

void describe(const Component& component, bool show) {
  if (!show || !component.accessibilityDescription || component.accessibilityDescription->empty())
    return;
  if (ImGui::BeginTooltip()) {
    text(*component.accessibilityDescription, ImGui::GetFontSize() * 24);
    ImGui::EndTooltip();
  }
}

// Keep names literal, including "##", while the real ImGui control retains
// its normal appearance, fixed identity and keyboard navigation.
void controlLabel(std::string_view label, ImVec2 padding, ImVec2 align) {
  const auto left = ImGui::GetItemRectMin();
  const auto right = ImGui::GetItemRectMax();
  const auto size = ImGui::CalcTextSize(label.data(), label.data() + label.size());
  const ImVec2 position{
      left.x + padding.x + std::max(0.0f, right.x - left.x - 2 * padding.x - size.x) * align.x,
      left.y + padding.y + std::max(0.0f, right.y - left.y - 2 * padding.y - size.y) * align.y};
  const ImVec4 clip{left.x + padding.x, left.y, right.x - padding.x, right.y};
  ImGui::GetWindowDrawList()->AddText(nullptr, 0, position, ImGui::GetColorU32(ImGuiCol_Text),
                                     label.data(), label.data() + label.size(), 0, &clip);
}

std::string valueText(const nlohmann::json* value) {
  if (!value) return "Value unavailable";
  if (value->is_string()) return value->get<std::string>();
  if (value->is_number() || value->is_boolean()) return value->dump();
  return "Value unavailable";
}

void drawSelection(const Surface& surface, const Component& component, const nlohmann::json* value,
                   float width, std::optional<Interaction>& input) {
  text(component.label, width);
  const auto option = value && value->is_string()
      ? std::ranges::find(component.options, value->get_ref<const std::string&>(), &Option::value)
      : component.options.end();
  const std::string_view preview =
      option == component.options.end() ? std::string_view("No selection") : std::string_view(option->label);
  ImGui::SetNextItemWidth(width);
  const bool open = ImGui::BeginCombo("##selection", nullptr);
  const bool describeControl = itemDescribed();
  if (open) {
    for (auto choice = component.options.begin(); choice != component.options.end(); ++choice) {
      // Option values are authored text and can contain ImGui label markers.
      ImGui::PushID(static_cast<int>(ImHashData(choice->value.data(), choice->value.size())));
      const bool current = choice == option;
      if (ImGui::Selectable("##option", current, 0, ImVec2{0, ImGui::GetTextLineHeight()}))
        input = Interaction{surface.id, component.id, choice->value};
      controlLabel(choice->label, ImVec2{ImGui::GetStyle().FramePadding.x, 0}, ImVec2{0, .5f});
      if (current)
        ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  if (ImGui::BeginComboPreview()) {
    ImGui::TextUnformatted(preview.data(), preview.data() + preview.size());
    ImGui::EndComboPreview();
  }
  describe(component, describeControl);
}

void drawButton(const Surface& surface, const Component& component, float width,
                bool actionsEnabled, std::optional<Interaction>& input) {
  const auto& style = ImGui::GetStyle();
  const auto labelWidth = ImGui::CalcTextSize(component.label.c_str()).x;
  ImGui::BeginDisabled(!actionsEnabled || !component.enabled);
  if (ImGui::Button("##activate", ImVec2{std::min(width, labelWidth + 2 * style.FramePadding.x), 0}))
    input = Interaction{surface.id, component.id, {}};
  controlLabel(component.label, style.FramePadding, style.ButtonTextAlign);
  const bool describeControl = itemDescribed();
  ImGui::EndDisabled();
  describe(component, describeControl);
}

void drawNumberInput(const Surface& surface, const Component& component, const nlohmann::json* value,
                     float width, std::optional<Interaction>& input) {
  text(component.label, width);
  auto draft = value && value->is_string() ? value->get<std::string>() : std::string{};
  ImGui::SetNextItemWidth(width);
  if (ImGui::InputText("##number", &draft))
    input = Interaction{surface.id, component.id, std::move(draft)};
}

void drawComponent(const SurfaceStore& store, const Surface& surface, const Component& component,
                   float width, bool actionsEnabled, Interactions& input) {
  if (component.type == ComponentType::Row || component.type == ComponentType::Column) {
    const auto left = ImGui::GetCursorPosX();
    const auto spacing = ImGui::GetStyle().ItemSpacing.x;
    const float minimumWidth = ImGui::GetFontSize() * 9;
    const size_t columns = component.type == ComponentType::Row && !component.children.empty()
        ? std::clamp(static_cast<size_t>((width + spacing) / (minimumWidth + spacing)),
                     size_t{1}, component.children.size())
        : 1;
    const float childWidth = (width - spacing * static_cast<float>(columns - 1)) / static_cast<float>(columns);
    ImGui::BeginGroup();
    for (size_t index = 0; index < component.children.size(); ++index) {
      const auto child = surface.components.find(component.children[index]);
      if (child == surface.components.end()) continue;
      if (const auto column = index % columns; column != 0)
        ImGui::SameLine(left + static_cast<float>(column) * (childWidth + spacing));
      drawComponent(store, surface, child->second, childWidth, actionsEnabled, input);
    }
    ImGui::EndGroup();
    describe(component, itemDescribed());
    return;
  }

  // The ID path depends only on the active session, surface and component.
  // In particular, groups do not add IDs when a child changes position.
  ImGui::PushID(component.id.c_str());
  ImGui::BeginGroup();
  switch (component.type) {
    case ComponentType::Text:
      text(valueText(store.resolve(surface, component.value)), width);
      describe(component, itemDescribed());
      break;
    case ComponentType::Value: {
      const auto* value = store.resolve(surface, component.value);
      auto display = value && value->is_number_float() && component.unit == "ms"
                         ? std::format("{:.4g}", value->get<double>())
                         : valueText(value);
      if (value && component.unit && !component.unit->empty()) display += " " + *component.unit;
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
      text(component.label, width);
      ImGui::PopStyleColor();
      text(display, width);
      describe(component, itemDescribed());
      break;
    }
    case ComponentType::Select:
      drawSelection(surface, component, store.resolve(surface, component.value), width, input.selection);
      break;
    case ComponentType::NumberInput:
      drawNumberInput(surface, component, store.resolve(surface, component.value), width, input.number);
      break;
    case ComponentType::Button:
      drawButton(surface, component, width, actionsEnabled, input.button);
      break;
    case ComponentType::Row:
    case ComponentType::Column:
      break;
  }
  ImGui::EndGroup();
  ImGui::PopID();
}

} // namespace

void drawSurfaces(SurfaceStore& store, uint64_t generation, const std::function<void(Action)>& onAction,
                  const char* singleSurfaceTitle) {
  if (generation != store.generation()) return;
  Interactions input;
  const auto generationId = std::to_string(generation);
  ImGui::PushID(generationId.c_str());
  for (const auto& [id, surface] : store.surfaces()) {
    ImGui::PushID(id.c_str());
    // A deleted and recreated surface must not inherit its old active widget.
    const auto surfaceGenerationId = std::to_string(surface.generation);
    ImGui::PushID(surfaceGenerationId.c_str());
    ImGui::SeparatorText(singleSurfaceTitle && store.surfaces().size() == 1 ? singleSurfaceTitle : id.c_str());
    if (const auto root = surface.components.find("root"); root != surface.components.end()) {
      drawComponent(store, surface, root->second, std::max(1.0f, ImGui::GetContentRegionAvail().x),
                    static_cast<bool>(onAction), input);
    } else {
      ImGui::TextDisabled("Waiting for surface content.");
    }
    ImGui::PopID();
    ImGui::PopID();
  }
  ImGui::PopID();

  // The reducer or host callback can replace the surface or data model.
  // Handle input only after all borrowed component references are released.
  if (input.selection)
    (void)store.setSelection(generation, input.selection->surface, input.selection->component, input.selection->value);
  if (input.number &&
      !store.setNumberDraft(generation, input.number->surface, input.number->component, input.number->value)) {
    return;
  }
  if (input.button && onAction) {
    if (const auto action = store.activate(generation, input.button->surface, input.button->component))
      onAction(*action);
  }
}

} // namespace container::ui::a2ui
