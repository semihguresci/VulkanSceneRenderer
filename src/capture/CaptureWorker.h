#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

namespace container::capture::detail {

struct SamplePlan;

inline constexpr std::uint32_t windowsPathTooLongExitStatus = 0xC0000106u; // STATUS_NAME_TOO_LONG

class RendererStartupError : public std::runtime_error {
 public:
  RendererStartupError(std::uint32_t status, const char* message)
      : std::runtime_error(message), exitStatus(status) {}

  const std::uint32_t exitStatus;
};

inline constexpr std::array<std::string_view, 4> datasetFiles{
    "labels.json", "frame-00000000.json", "frame-00000000.exr", "dataset.json"};

[[nodiscard]] nlohmann::json rendererIdentity(const std::filesystem::path& renderer);
[[nodiscard]] nlohmann::json probeDatasetRuntime(const std::filesystem::path& renderer,
                                                const std::filesystem::path& staging);
[[nodiscard]] nlohmann::json readRecordedSample(const std::filesystem::path& directory);
[[nodiscard]] nlohmann::json verifyPublishedSample(const std::filesystem::path& directory,
    const SamplePlan& sample, const nlohmann::json& executable, bool headless);
[[nodiscard]] nlohmann::json stageSample(const SamplePlan& sample, const std::filesystem::path& renderer,
    const std::filesystem::path& staging, const nlohmann::json& executable,
    const std::filesystem::path& log, bool headless, bool validation);

} // namespace container::capture::detail
