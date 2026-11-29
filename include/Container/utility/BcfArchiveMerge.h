#pragma once

#include "Container/utility/BcfArchiveFiles.h"

#include <span>
#include <string>
#include <vector>

namespace container::ui::bcf {

enum class BcfMergeSide { Left, Right };

struct BcfMergeChoice {
  std::string key;
  BcfMergeSide side;
};

struct BcfMergeConflict {
  std::string key;
  std::string location;
  std::string left;
  std::string right;
};

struct BcfArchiveMergeResult {
  std::vector<BcfArchiveFile> files;
  std::vector<BcfMergeConflict> conflicts;
  std::vector<std::string> unresolved;
  std::vector<std::string> added;
  std::vector<std::string> unchanged;
};

// The input archives are untouched. Output files are available once the
// preview has no structural problems and every conflict has a decision.
[[nodiscard]] BcfArchiveMergeResult MergeBcfArchiveEntries(
    std::span<const BcfArchiveFile> left,
    std::span<const BcfArchiveFile> right,
    std::span<const BcfMergeChoice> choices = {});

}  // namespace container::ui::bcf
