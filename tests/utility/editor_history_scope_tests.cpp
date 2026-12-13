#include "Container/utility/EditorHistoryScope.h"

#include <gtest/gtest.h>

namespace {
using Scope = container::ui::EditorHistoryScope;
using container::ui::EditorHistoryAvailability;
using container::ui::routeEditorHistory;

TEST(EditorHistoryScope, MenuAndToolbarRetainEachFocusedWorkspace) {
  constexpr EditorHistoryAvailability scene{true, false}, objects{false, true}, recipe{true, true};
  for (const auto focus : {Scope::Scene, Scope::AuthoredObjects, Scope::DatasetRecipe}) {
    const auto keyboard = routeEditorHistory(Scope::Scene, focus, false, scene, objects, recipe);
    EXPECT_EQ(keyboard.scope, focus);
    EXPECT_EQ(keyboard.canUndo, focus != Scope::AuthoredObjects);
    EXPECT_EQ(keyboard.canRedo, focus != Scope::Scene);
    const auto menu = routeEditorHistory(keyboard.scope, std::nullopt, false, scene, objects, recipe);
    EXPECT_EQ(menu.scope, keyboard.scope);
    EXPECT_EQ(menu.canUndo, keyboard.canUndo);
    EXPECT_EQ(menu.canRedo, keyboard.canRedo);
  }
}

TEST(EditorHistoryScope, AnEmptyOrBusyDocumentNeverFallsThroughToSceneHistory) {
  for (const auto focus : {Scope::AuthoredObjects, Scope::DatasetRecipe}) {
    const auto disabled = routeEditorHistory(Scope::Scene, focus, false, {true, true}, {}, {});
    EXPECT_EQ(disabled.scope, focus);
    EXPECT_FALSE(disabled.canUndo);
    EXPECT_FALSE(disabled.canRedo);
    const auto menu = routeEditorHistory(disabled.scope, std::nullopt, false, {true, true}, {}, {});
    EXPECT_FALSE(menu.canUndo);
    EXPECT_FALSE(menu.canRedo);
    const auto viewport = routeEditorHistory(disabled.scope, Scope::Scene, false, {true, true}, {}, {});
    EXPECT_EQ(viewport.scope, Scope::Scene);
    EXPECT_TRUE(viewport.canUndo);
    EXPECT_TRUE(viewport.canRedo);
  }
}

TEST(EditorHistoryScope, EditingTextTemporarilyOwnsBothChordsWithoutLosingDocumentFocus) {
  constexpr EditorHistoryAvailability both{true, true};
  for (const auto focus : {Scope::Scene, Scope::AuthoredObjects, Scope::DatasetRecipe}) {
    const auto input = routeEditorHistory(Scope::Scene, focus, true, both, both, both);
    EXPECT_EQ(input.scope, focus);
    EXPECT_FALSE(input.canUndo);
    EXPECT_FALSE(input.canRedo);
    const auto resumed = routeEditorHistory(input.scope, std::nullopt, false, both, both, both);
    EXPECT_EQ(resumed.scope, focus);
    EXPECT_TRUE(resumed.canUndo);
    EXPECT_TRUE(resumed.canRedo);
  }
}
} // namespace
