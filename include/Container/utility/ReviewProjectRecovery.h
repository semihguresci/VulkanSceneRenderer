#pragma once

#include "Container/utility/ReviewProject.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace container::util {

struct ReviewProjectRecoveryBase {
  std::filesystem::path manualProjectPath;
  std::optional<ContentFingerprint> manualFingerprint;
  bool operator==(const ReviewProjectRecoveryBase &) const = default;
};

struct ReviewProjectRecoveryCandidate {
  std::string id;
  uint64_t sequence{};
  int64_t epochMilliseconds{};
  ReviewProjectRecoveryBase base;
  bool fellBack{};
  // A size-blocked generation is listed without opening or trusting its payload.
  std::string unavailableReason{};
  bool operator==(const ReviewProjectRecoveryCandidate &) const = default;
};

enum class ReviewProjectRecoveryManualStatus { Untitled, Unchanged, Changed, Missing, Unreadable, Unverified };

struct ReviewProjectRecoveryInspection {
  ReviewProject project;
  ReviewProjectRecoveryManualStatus manualStatus{ReviewProjectRecoveryManualStatus::Untitled};
  std::vector<ReviewProjectSourceInspection> sources;
};

// One writer owns a private checkpoint stream. Methods are called serially.
// Destruction releases the process lease. Call discard on a clean close or
// manual save to retire the current stream before making new checkpoints.
class ReviewProjectRecoveryWriter {
public:
  explicit ReviewProjectRecoveryWriter(const std::filesystem::path &root);
  ~ReviewProjectRecoveryWriter();

  ReviewProjectRecoveryWriter(const ReviewProjectRecoveryWriter &) = delete;
  ReviewProjectRecoveryWriter &operator=(const ReviewProjectRecoveryWriter &) = delete;

  ReviewProjectRecoveryCandidate checkpoint(const ReviewProject &project,
                                             const ReviewProjectRecoveryBase &base = {});
  void discard();

private:
  struct State;
  std::unique_ptr<State> state_;
};

[[nodiscard]] std::filesystem::path DefaultReviewProjectRecoveryRoot();

// Lists the newest complete or size-blocked checkpoint of each inactive writer.
[[nodiscard]] std::vector<ReviewProjectRecoveryCandidate> FindReviewProjectRecovery(
    const std::filesystem::path &root);

[[nodiscard]] ReviewProjectRecoveryInspection InspectReviewProjectRecovery(
    const std::filesystem::path &root, const ReviewProjectRecoveryCandidate &candidate);

void DiscardReviewProjectRecovery(const std::filesystem::path &root, const ReviewProjectRecoveryCandidate &candidate);

}  // namespace container::util
