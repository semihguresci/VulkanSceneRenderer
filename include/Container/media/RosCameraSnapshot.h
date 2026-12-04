#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace container::video {

struct RosCameraStamp {
  std::int32_t seconds{};
  std::uint32_t nanoseconds{};
  bool operator==(const RosCameraStamp&) const = default;
};

struct RosCameraRoi {
  std::uint32_t xOffset{}, yOffset{}, width{}, height{};
  bool doRectify{};
};

struct RosCameraCalibration {
  std::string distortionModel;
  std::vector<double> d;
  std::array<double, 9> k{}, r{};
  std::array<double, 12> p{};
  std::uint32_t binningX{}, binningY{};
  RosCameraRoi roi;
};

struct RosCameraSnapshot {
  std::string robotId, cameraId, session, opticalFrame, calibrationId;
  std::uint64_t sequence{}, receivedUnixNanoseconds{}, droppedImages{};
  std::uint32_t width{}, height{};
  RosCameraStamp acquisitionStamp;
  RosCameraCalibration calibration;
  // Full-resolution opaque RGBA8 in top-left row order.
  std::vector<std::uint8_t> rgba;
};

// An I/O failure that can clear without a new snapshot publication.
class RosCameraSnapshotReadError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Reads one atomically published, bounded RGB CameraInfo snapshot without ROS.
[[nodiscard]] RosCameraSnapshot readRosCameraSnapshot(const std::filesystem::path& path);

} // namespace container::video
