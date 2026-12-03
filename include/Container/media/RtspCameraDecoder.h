#pragma once

#include "Container/media/VideoDecoder.h"

#include <chrono>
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

struct RtspCameraOptions {
  std::string url;
  std::chrono::milliseconds openTimeout{5000}, readTimeout{2000};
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
  [[nodiscard]] static bool backendAvailable() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
