#pragma once

#include "Container/media/VideoDecoder.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

namespace container::video {

struct CameraSessionTrackId {
  std::string robotId, cameraId;
  bool operator==(const CameraSessionTrackId&) const = default;
};

struct CameraSessionSample {
  nlohmann::json result;
  std::optional<VideoFrame> frame;
};

// Reads committed segments of a bounded local v1 archive. Opening and metadata
// queries do not require a media decoder. No source file is modified.
class CameraSessionReader {
public:
  explicit CameraSessionReader(const std::filesystem::path& directory);
  ~CameraSessionReader();
  CameraSessionReader(const CameraSessionReader&) = delete;
  CameraSessionReader& operator=(const CameraSessionReader&) = delete;

  [[nodiscard]] nlohmann::json describe() const;
  // Session availability is half-open. A requested track is decoded only if
  // the indexed interval contains the requested time and the exact PTS exists.
  [[nodiscard]] CameraSessionSample sample(std::int64_t sessionNanoseconds,
      std::optional<CameraSessionTrackId> decodeTrack = {}, std::stop_token stop = {}) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
