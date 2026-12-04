#pragma once

#include <filesystem>
#include <string_view>

namespace container::capture {

struct Options;

namespace detail {

struct CaptureBuildIdentity {
  std::string_view revision;
  std::string_view configuration;
};

int diagnoseCapture(const std::filesystem::path& report, const std::filesystem::path& recipe,
                    const std::filesystem::path& datasetOutput, const Options& options, CaptureBuildIdentity build);

} // namespace detail
} // namespace container::capture
