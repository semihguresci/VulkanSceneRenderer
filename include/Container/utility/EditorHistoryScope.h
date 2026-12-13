#pragma once

#include <optional>

namespace container::ui {

enum class EditorHistoryScope { Scene, AuthoredObjects, DatasetRecipe };

struct EditorHistoryAvailability {
  bool canUndo{}, canRedo{};
};

struct EditorHistoryRoute {
  EditorHistoryScope scope{};
  bool canUndo{}, canRedo{};
};

// Menus and transient controls have no document of their own. Retain the
// workspace that opened them, even if its history is empty or unavailable.
[[nodiscard]] constexpr EditorHistoryRoute routeEditorHistory(
    EditorHistoryScope previous, std::optional<EditorHistoryScope> focused, bool textInputActive,
    EditorHistoryAvailability scene, EditorHistoryAvailability objects, EditorHistoryAvailability recipe) {
  const auto scope = focused.value_or(previous);
  if (textInputActive) return {scope};
  const auto state = scope == EditorHistoryScope::DatasetRecipe ? recipe :
                     scope == EditorHistoryScope::AuthoredObjects ? objects : scene;
  return {scope, state.canUndo, state.canRedo};
}

} // namespace container::ui
