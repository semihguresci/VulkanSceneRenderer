#pragma once

#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoSampleAspectRatio.h"

#include <chrono>
#include <functional>
#include <stdexcept>

namespace container::video {

enum class RtspCameraErrorCode { Unavailable, InvalidConfig, Cancelled, Timeout, Connection, Unsupported, Limit };

class RtspCameraError : public std::runtime_error {
 public:
  explicit RtspCameraError(RtspCameraErrorCode code);
  [[nodiscard]] RtspCameraErrorCode code() const noexcept { return code_; }

 private:
  RtspCameraErrorCode code_;
};

struct CameraH264Parameters {
  uint32_t width{}, height{};
  TimeBase timeBase;
  std::vector<uint8_t> extradata; // Annex B SPS/PPS.
};

struct CameraH264Packet {
  std::shared_ptr<const CameraH264Parameters> parameters;
  std::vector<uint8_t> bytes; // One demuxed H.264 access unit.
  bool keyFrame{}, idr{};
  std::optional<int64_t> pts, dts, durationPts;
  std::chrono::steady_clock::time_point received;
  std::chrono::system_clock::time_point receivedWall;
  std::optional<std::chrono::system_clock::time_point> acquired;
};

struct RtspCameraOptions {
  std::string url;
  std::chrono::milliseconds openTimeout{5000}, readTimeout{2000};
  // Called on the camera worker before passing an access unit to the decoder.
  // Keep the callback bounded. Other camera workers continue independently.
  std::function<void(CameraH264Packet)> packetTap;
  std::optional<VideoHardwareOptions> hardware;
};

struct RtspCameraFrame {
  uint32_t width{}, height{};
  std::vector<uint8_t> rgba; // Top-left packed RGBA8.
  std::optional<int64_t> pts;
  TimeBase timeBase;
  std::chrono::steady_clock::time_point received;
  std::chrono::system_clock::time_point receivedWall;
  // When false, the paired host clocks were read at decoder output.
  bool receiveIsPacket{};
  // Sender sampling time mapped by an RTCP sender report when available.
  std::optional<std::chrono::system_clock::time_point> acquired;
  VideoHardwareInfo hardware;
  // Display width / height of the decoded image. Zero means unknown.
  double displayAspectRatio{};
  VideoSampleAspectRatio sampleAspectRatio;
};

// Confine each decoder to its owning worker. A timed-out or cancelled read
// ends that connection. Construct a fresh decoder before reconnecting.
class RtspCameraDecoder {
 public:
  explicit RtspCameraDecoder(const RtspCameraOptions& options, std::stop_token stop = {});
  ~RtspCameraDecoder();
  RtspCameraDecoder(const RtspCameraDecoder&) = delete;
  RtspCameraDecoder& operator=(const RtspCameraDecoder&) = delete;

  [[nodiscard]] std::optional<RtspCameraFrame> next(std::stop_token stop = {});
  [[nodiscard]] const VideoHardwareInfo& hardwareInfo() const noexcept;
  [[nodiscard]] static bool backendAvailable() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
