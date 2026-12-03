#pragma once

#include "Container/utility/ReviewProject.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace container::ui {

inline constexpr char kReviewSceneObjectWindow[] = "Authored objects";

enum class ReviewSceneObjectAction { Create, Update, Duplicate, Delete, Undo, Redo };

struct ReviewSceneObjectRequest {
  ReviewSceneObjectAction action{};
  util::ReviewSceneNode node;
  std::filesystem::path assetPath;
};

class ReviewSceneObjectControls {
public:
  void drawCreateMenu();
  void draw(const util::ReviewSceneObjects& objects, std::string_view status,
            bool canUndo = true, bool canRedo = true);
  [[nodiscard]] std::vector<ReviewSceneObjectRequest> consumeRequests();
  void select(std::optional<std::uint64_t> id);
  [[nodiscard]] std::optional<std::uint64_t> selectedNode() const noexcept { return selected_; }
  void setVisible(bool visible) noexcept;
  [[nodiscard]] bool visible() const noexcept { return open_; }

private:
  void drawAssetCreation(const util::ReviewSceneObjects& objects);
  void drawObjectList(const util::ReviewSceneObjects& objects);
  void drawInspector(const util::ReviewSceneObjects& objects);
  void drawVertices();
  void resetDraft(const util::ReviewSceneNode& node);

  std::vector<ReviewSceneObjectRequest> requests_;
  std::optional<std::uint64_t> selected_;
  std::optional<util::ReviewSceneNode> committed_;
  util::ReviewSceneNode draft_;
  std::array<double, 3> rotation_{}, scale_{1.0, 1.0, 1.0};
  std::size_t vertex_{};
  std::optional<util::ReviewSceneNodeKind> newAssetKind_;
  std::optional<std::string> newAssetId_;
  std::string newAssetPath_;
  std::string pathError_;
  bool open_{};
  bool requestFocus_{};
};

} // namespace container::ui
