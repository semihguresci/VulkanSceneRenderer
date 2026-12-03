#pragma once

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <filesystem>
#include <functional>

namespace container::video {

// Open a new local session, record concurrently from configured camera feeds,
// and finalize each track when the deadline or stop request is reached.
[[nodiscard]] nlohmann::json recordCameraSession(const std::filesystem::path& job,
    std::chrono::seconds duration, const std::filesystem::path& destination,
    const std::function<bool()>& stop = {});

} // namespace container::video
