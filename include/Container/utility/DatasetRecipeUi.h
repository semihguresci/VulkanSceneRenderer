#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace container::dataset {
struct RecipeDraft;
}

namespace container::ui {

struct DatasetRecipeState {
  std::shared_ptr<const dataset::RecipeDraft> draft;
  std::string sceneName, status, fieldError, previewSampleId;
  bool canCreate{}, canUseViewportCamera{}, canUndo{}, canRedo{}, busy{}, dirty{};
  std::optional<uint32_t> activeSourceIndex, selectedNode, selectedInstance;
  uint64_t previewTextureId{};
  uint32_t previewWidth{}, previewHeight{};
};

struct DatasetRecipeRequest {
  enum class Command { Create, Open, Save, Preview, Edit, UseViewportCamera, Undo, Redo };
  Command command{};
  std::filesystem::path path;
  std::shared_ptr<const dataset::RecipeDraft> draft;
  uint32_t ordinal{}, sourceIndex{};
  bool discardChanges{};
};

struct DatasetRecipePanelState;

} // namespace container::ui
