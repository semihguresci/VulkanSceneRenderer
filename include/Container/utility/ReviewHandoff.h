#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace container::util {

enum class ReviewHandoffStatus { Ready, Missing, Changed, Unreadable, Unsupported, Unresolved };

struct ReviewHandoffFile {
  std::string pointer; // Logical reference in the project or a companion of that reference
  std::string kind;
  std::filesystem::path original;
  std::filesystem::path destination; // Relative to the new directory
  bool included{true};
  bool required{true};
  std::optional<ContentFingerprint> fingerprint; // Observed during preview
  std::optional<ContentFingerprint> expected; // Recorded in the project, if any
  ReviewHandoffStatus status{ReviewHandoffStatus::Ready};
  std::string diagnostic;
  bool operator==(const ReviewHandoffFile&) const = default;
};

struct ReviewHandoffPlan {
  std::filesystem::path projectPath;
  ContentFingerprint projectFingerprint; // Saved manifest before collection
  uint32_t projectVersion{};
  bool includeMedia{};
  bool ready{}; // No blocking dependency or reference issues
  bool complete{}; // Every reference, including optional media, is included
  uint64_t totalBytes{}; // Included payload, including the rewritten project
  std::vector<ReviewHandoffFile> files;
  std::vector<std::string> diagnostics;
  bool operator==(const ReviewHandoffPlan&) const = default;
};

struct ReviewHandoffVerification {
  bool valid{}; // Every included file verified and no undeclared omissions
  bool complete{};
  uint64_t totalBytes{};
  std::vector<std::string> diagnostics;
};

// Invoked on the calling thread during copy. Throwing aborts publication.
using ReviewHandoffProgress = std::function<void(uint64_t copiedBytes, uint64_t totalBytes)>;

[[nodiscard]] const char* ReviewHandoffStatusName(ReviewHandoffStatus status);
[[nodiscard]] ReviewHandoffPlan PreviewReviewHandoff(const std::filesystem::path& project,
    bool includeMedia, std::stop_token stop = {}, std::optional<ContentFingerprint> expected = {});
// A new directory is required. Existing destinations are never replaced.
// Returns the path of the published review.vsrproject.
[[nodiscard]] std::filesystem::path CollectReviewHandoff(const ReviewHandoffPlan& preview,
    const std::filesystem::path& destination, std::stop_token stop = {},
    const ReviewHandoffProgress& progress = {});
[[nodiscard]] ReviewHandoffVerification VerifyReviewHandoff(const std::filesystem::path& directory,
    std::stop_token stop = {});

} // namespace container::util
