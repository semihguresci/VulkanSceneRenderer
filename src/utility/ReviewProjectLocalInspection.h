#pragma once

#include "Container/utility/ReviewProject.h"

namespace container::util::detail {

// Check the absolute path before opening it. Missing files on a local path
// remain eligible for the ordinary missing-file diagnostic.
[[nodiscard]] bool IsLocalReviewPath(const std::filesystem::path &path);
[[nodiscard]] std::vector<ReviewProjectLocalCheck> InspectLocalReviewFiles(const ReviewProject &project);
[[nodiscard]] std::string EncodeCollectedProject(const ReviewProject &project, uint32_t &version);

} // namespace container::util::detail
