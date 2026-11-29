#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace container::util {

inline constexpr std::size_t kMaximumPipelineCacheBytes = 32u * 1024u * 1024u;

struct PipelineCacheCompatibility {
  std::uint32_t vendorId{};
  std::uint32_t deviceId{};
  std::uint32_t driverVersion{};
  std::array<std::uint8_t, 16> uuid{};
};

enum class PipelineCacheLoadStatus {
  Missing, Loaded, Invalid, Incompatible, Oversized, Unavailable
};

struct PipelineCacheLoad {
  PipelineCacheLoadStatus status{PipelineCacheLoadStatus::Missing};
  std::vector<std::uint8_t> bytes;
};

enum class PipelineCachePublishStatus {
  Stored, Unchanged, Preserved, Invalid, Unavailable
};

[[nodiscard]] std::string_view pipelineCacheLoadStatusName(PipelineCacheLoadStatus status) noexcept;
[[nodiscard]] std::string_view pipelineCachePublishStatusName(PipelineCachePublishStatus status) noexcept;

[[nodiscard]] std::filesystem::path defaultPipelineCacheDirectory() noexcept;
[[nodiscard]] std::filesystem::path pipelineCacheFile(
    const std::filesystem::path& directory, const PipelineCacheCompatibility& compatibility);

[[nodiscard]] PipelineCacheLoad loadPipelineCache(
    const std::filesystem::path& path, const PipelineCacheCompatibility& compatibility) noexcept;

// Pass the load result from before compilation. A successful compiler retry
// can replace that snapshot, including data the driver rejected. A different
// compatible cache published while compilation ran is preserved.
[[nodiscard]] PipelineCachePublishStatus publishPipelineCache(
    const std::filesystem::path& path, const PipelineCacheCompatibility& compatibility,
    std::span<const std::uint8_t> bytes, const PipelineCacheLoad& previous) noexcept;

// An already missing entry counts as a successful reset.
[[nodiscard]] bool resetPipelineCache(const std::filesystem::path& path) noexcept;

} // namespace container::util
