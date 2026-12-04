#pragma once

#include "Container/robotics/BimSceneSource.h"

#include <glm/mat4x4.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace container::robotics {

struct LiveRobotSensorFrame {
  std::uint64_t sequence{};
  std::uint64_t tick{};
  std::uint32_t ticksPerSecond{};
  std::uint32_t width{};
  std::uint32_t height{};
  double fx{};
  double fy{};
  double cx{};
  double cy{};
  double nearMeters{};
  double farMeters{};
  glm::dmat4 worldFromCamera{1.0};
  std::array<double, 3> positionMeters{};
  double yawRadians{};
  double linearMetersPerSecond{};
  double angularRadiansPerSecond{};
  double lidarAngleMinRadians{};
  double lidarAngleIncrementRadians{};
  std::string session;
  std::string robotId;
  std::string sourceNamespace;
  BimSceneSource sceneSource;
  std::optional<std::string> contact;
  std::vector<float> lidarRangesMeters;
  std::vector<std::uint8_t> rgbRgba;
  std::vector<float> depthMeters;
};

class LiveRobotSensorFormatError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class LiveRobotSensorReadError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct LiveRobotSensorSnapshotVersion {
  std::filesystem::file_time_type modified;
  std::uintmax_t bytes{};
  bool operator==(const LiveRobotSensorSnapshotVersion&) const = default;
};

[[nodiscard]] std::optional<LiveRobotSensorSnapshotVersion> liveRobotSensorSnapshotVersion(
    const std::filesystem::path& path, std::error_code& error);

// Reads one complete atomic snapshot. Misses are quiet NaNs in depth and LiDAR.
[[nodiscard]] LiveRobotSensorFrame readLiveRobotSensorFrame(const std::filesystem::path& path);
// The preview masks missing surface returns. The snapshot's RGB samples stay intact.
[[nodiscard]] std::vector<std::uint8_t> liveRobotRgbPreviewRgba(const LiveRobotSensorFrame& frame);
// Viridis stops ordered from far (purple) to near (yellow).
inline constexpr std::array liveRobotDepthPalette{
    std::array<std::uint8_t, 3>{68, 1, 84}, std::array<std::uint8_t, 3>{59, 82, 139},
    std::array<std::uint8_t, 3>{33, 145, 140}, std::array<std::uint8_t, 3>{94, 201, 98},
    std::array<std::uint8_t, 3>{253, 231, 37}};
[[nodiscard]] std::vector<std::uint8_t> liveRobotDepthRgba(const LiveRobotSensorFrame& frame,
                                                         float shownFarMeters);

} // namespace container::robotics
