#pragma once

#include "Container/utility/ReviewProject.h"

#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace container::util::detail {

struct HandoffCompanions {
  // Relative to the owner folder. Recorded dependencies are listed by the
  // caller and do not appear again here. Directories include empty tracks.
  std::vector<std::filesystem::path> files;
  std::vector<std::filesystem::path> directories;
  std::vector<std::string> diagnostics;
};

// The caller verifies the owner and recorded dependency paths before invoking
// this scan. Newly discovered files must pass the same checks before copying.
[[nodiscard]] HandoffCompanions DiscoverHandoffCompanions(
    const std::filesystem::path& owner, std::string_view kind,
    std::span<const ReviewProjectDependency> dependencies, std::stop_token stop = {});

} // namespace container::util::detail
