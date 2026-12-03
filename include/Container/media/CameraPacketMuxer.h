#pragma once

#include "Container/media/RtspCameraDecoder.h"
#include "Container/media/VideoEncoder.h"

namespace container::video {

// MP4 remux of independently decodable, non-reordered H.264 Baseline GOPs.
// The recorder owns the path and publishes it only after finish succeeds.
class CameraPacketMuxer {
 public:
  CameraPacketMuxer(const std::filesystem::path& stagedOutput, const CameraH264Parameters& parameters,
                    uint64_t maxOutputBytes);
  ~CameraPacketMuxer();
  CameraPacketMuxer(const CameraPacketMuxer&) = delete;
  CameraPacketMuxer& operator=(const CameraPacketMuxer&) = delete;

  [[nodiscard]] TimeBase outputTimeBase() const noexcept;
  [[nodiscard]] uint64_t bytesWritten() const noexcept;
  // Durations use the source time base. Output begins at zero and the
  // timestamp returned here uses the actual muxer time base.
  [[nodiscard]] VideoEncoderTimestamp append(const CameraH264Packet& packet, int64_t durationPts);
  void finish();

  [[nodiscard]] static bool backendAvailable() noexcept;
  [[nodiscard]] static bool canStart(const CameraH264Packet& packet) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
