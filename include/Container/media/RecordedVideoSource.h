#pragma once

#include "Container/media/VideoDecoder.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <vector>

namespace container::video {

struct RecordedVideoFrame {
  std::uint32_t width{}, height{};
  std::uint64_t tick{}, sampleIndex{};
  // Full-resolution opaque RGBA8, top-left row order, encoded as sRGB.
  std::vector<std::uint8_t> rgba;
};

class RecordedVideoReadCancelled final : public std::runtime_error {
public:
  RecordedVideoReadCancelled() : std::runtime_error("Recorded video reading was cancelled.") {}
};

// Reads a completed mono sensor-camera dataset (v1 BIM or v2 glTF). Native
// timing takes precedence and any supplied tick base must agree with it.
// The reader owns no pixel sequence and never writes to the source files.
class RecordedVideoSource {
public:
  explicit RecordedVideoSource(const std::filesystem::path& directory,
                               std::optional<TimeBase> tickTimeBase = {});
  ~RecordedVideoSource();
  RecordedVideoSource(const RecordedVideoSource&) = delete;
  RecordedVideoSource& operator=(const RecordedVideoSource&) = delete;

  [[nodiscard]] TimeBase timeBase() const noexcept;
  [[nodiscard]] std::uint32_t frameCount() const noexcept;
  // nullopt means end of sequence. Malformed files and cancellation throw.
  [[nodiscard]] std::optional<RecordedVideoFrame> next(std::stop_token stop = {});
  // Evaluate the caller's stop predicate on the reading thread at the same checkpoints.
  [[nodiscard]] std::optional<RecordedVideoFrame> nextCancellable(const std::function<bool()>& stop);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
