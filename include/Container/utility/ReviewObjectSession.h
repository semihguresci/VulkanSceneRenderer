#pragma once

#include "Container/utility/ReviewProject.h"

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>

namespace container::util {

// A binding is sampled from the provider twice, when the request is made
// and at dispatch. A draw index by itself is never an occurrence identity.
struct ReviewObjectOccurrence {
  ReviewSceneAttachment target;
  std::array<double, 16> frame{};
  std::uint64_t providerIdentity{};
  bool operator==(const ReviewObjectOccurrence&) const = default;
};

enum class ReviewObjectOperation {
  Create, Update, Duplicate, Delete, Attach, Rebind, Detach,
  ReplaceAsset, CommitRecording, Undo, Redo, Cancel
};

struct ReviewObjectCommand {
  ReviewObjectOperation operation{};
  std::uint64_t expectedRevision{};
  // Update carries the edited node. Other selected-object operations use its ID.
  ReviewSceneNode node;
  std::optional<ReviewSceneAsset> asset, previousAsset;
  std::optional<ReviewObjectOccurrence> occurrence;
};

enum class ReviewObjectOutcome { Applied, Unchanged, Canceled, Stale, Rejected };

struct ReviewObjectResult {
  ReviewObjectOutcome outcome{};
  std::string message;
  std::uint64_t revision{};
  std::optional<std::uint64_t> selected;
};

// One owner thread. Revisions identify live states and are never serialized.
class ReviewObjectSession {
public:
  using Id = std::uint64_t;
  ReviewObjectSession();
  ReviewObjectSession(const ReviewObjectSession&) = delete;
  ReviewObjectSession& operator=(const ReviewObjectSession&) = delete;

  [[nodiscard]] const ReviewSceneObjects& document() const noexcept { return document_; }
  [[nodiscard]] Id revision() const noexcept { return revision_; }
  [[nodiscard]] std::optional<Id> selected() const noexcept { return selected_; }
  [[nodiscard]] bool select(std::optional<Id> id);
  [[nodiscard]] bool canUndo() const noexcept { return !undo_.empty(); }
  [[nodiscard]] bool canRedo() const noexcept { return !redo_.empty(); }
  [[nodiscard]] bool dirty() const noexcept { return dirty_; }
  void markSaved();
  void restore(ReviewSceneObjects document);

  [[nodiscard]] ReviewObjectResult apply(ReviewObjectCommand command,
      const std::optional<ReviewObjectOccurrence>& current = {});

  // Provider observations refresh the retained pose and playback cursor.
  // They never create a user edit or consume an undo step.
  void observeFallback(std::size_t index, const std::array<double, 16>& world);
  void observeVideoPosition(std::size_t index, std::int64_t position);

private:
  struct Snapshot {
    ReviewSceneObjects document;
    std::optional<Id> selected;
    Id revision, bytes;
  };
  using History = std::deque<Snapshot>;
  void remember(History& history) const;
  void restoreHistory(History& from, History& to);
  [[nodiscard]] ReviewObjectResult result(ReviewObjectOutcome, std::string message = {}) const;

  ReviewSceneObjects document_, saved_;
  bool dirty_{};
  History undo_, redo_;
  std::optional<Id> selected_;
  Id revision_, maxId_{};
  std::map<std::string, Id, std::less<>> recordingRevisions_;
};

} // namespace container::util
