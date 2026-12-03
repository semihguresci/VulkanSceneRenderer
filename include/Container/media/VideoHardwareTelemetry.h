#pragma once

#include "Container/media/VideoHardware.h"

#include <nlohmann/json_fwd.hpp>

namespace container::video {

[[nodiscard]] nlohmann::json videoHardwareTelemetry(const VideoHardwareInfo& info);
[[nodiscard]] std::string videoHardwareLabel(const VideoHardwareInfo& info);

} // namespace container::video
