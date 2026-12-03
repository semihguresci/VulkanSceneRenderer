#pragma once

#include <filesystem>

namespace container::capture {

struct Options;

namespace detail {

int diagnoseCapture(const std::filesystem::path& report, const std::filesystem::path& recipe,
                    const std::filesystem::path& datasetOutput, const Options& options);

} // namespace detail
} // namespace container::capture
