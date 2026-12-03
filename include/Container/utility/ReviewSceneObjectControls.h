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

enum class ReviewSceneObjectAction {
  Create, Update, Duplicate, Delete, Undo, Redo,
  AttachToOccurrence, RebindToOccurrence, DetachFromOccurrence,
  InspectAssetReplacement, RelinkMatchingAsset, UseAssetRevision,
  ToggleVideoPlayback, SeekVideoPanel
};

struct ReviewSceneObjectRequest {
  ReviewSceneObjectAction action{};
  util::ReviewSceneNode node;
  std::filesystem::path assetPath;
  std::uint64_t candidateToken{};
  std::int64_t videoPositionNs{};
};

enum class ReviewSceneAttachmentState { Free, Resolved, Unresolved, Stale };
enum class ReviewSceneAssetCandidateState { None, Inspecting, Matching, Changed, Unavailable };

struct ReviewSceneAssetCandidate {
  std::uint64_t token{};
  ReviewSceneAssetCandidateState state{ReviewSceneAssetCandidateState::None};
  std::string detail;
};

struct ReviewSceneObjectContext {
  std::uint64_t nodeId{};
  ReviewSceneAttachmentState attachment{ReviewSceneAttachmentState::Free};
  bool canAttach{};
  std::string selectionLabel, attachmentDetail, assetDetail;
  ReviewSceneAssetCandidate candidate;
  std::string videoStatus, videoDetail;
  std::optional<std::int64_t> videoPresentedNs;
  bool videoPlaying{}, canPlayVideo{}, canSeekVideo{};
};

class ReviewSceneObjectControls {
public:
  void drawCreateMenu();
  void draw(const util::ReviewSceneObjects& objects, std::string_view status,
            bool canUndo = true, bool canRedo = true, const ReviewSceneObjectContext& context = {});
  [[nodiscard]] std::vector<ReviewSceneObjectRequest> consumeRequests();
  void select(std::optional<std::uint64_t> id);
  [[nodiscard]] std::optional<std::uint64_t> selectedNode() const noexcept { return selected_; }
  void setVisible(bool visible) noexcept;
  [[nodiscard]] bool visible() const noexcept { return open_; }

private:
  void drawAssetCreation(const util::ReviewSceneObjects& objects);
  void drawObjectList(const util::ReviewSceneObjects& objects);
  void drawInspector(const util::ReviewSceneObjects& objects, const ReviewSceneObjectContext& context);
  void drawAttachment(const util::ReviewSceneNode& node, const ReviewSceneObjectContext* context, bool dirty);
  void drawAssetRelink(const util::ReviewSceneNode& node, const util::ReviewSceneAsset& asset,
                       const ReviewSceneObjectContext* context, bool dirty);
  void drawVideoControls(const util::ReviewSceneNode& node, const ReviewSceneObjectContext* context, bool dirty);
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
  std::string relinkAsset_, relinkPath_, inspectedRelinkPath_, relinkPathError_;
  std::uint64_t priorRelinkToken_{};
  std::optional<std::string> videoSeekDraft_;
  bool open_{};
  bool requestFocus_{};
};

} // namespace container::ui
