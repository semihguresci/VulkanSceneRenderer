#pragma once

#include "Container/media/VideoDecoder.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace container::video {

struct CameraSessionTrackId {
  std::string robotId, cameraId;
  bool operator==(const CameraSessionTrackId&) const = default;
};

struct CameraSessionSample {
  nlohmann::json result;
  std::optional<VideoFrame> frame;
};

enum class CameraTimelineStatus { Empty, Unsynchronized, NotStarted, Available, Gap, Ended };
enum class CameraSessionClockDomain { Unmapped, HostReceive, Ros, Rtcp };

struct CameraSessionClockAnchor {
  CameraSessionClockDomain domain{};
  int64_t sourceAnchorNs{}, sessionAnchorNs{};
};

struct CameraSessionTrackInfo {
  CameraSessionTrackId id;
  std::size_t frameCount{};
  bool hasClockMapping{};
  std::optional<int64_t> firstSessionNs, endSessionNs;
  std::optional<int64_t> mediaEndNs;
  CameraSessionClockAnchor clock;
};

struct CameraSessionFrameRef {
  std::size_t frameIndex{}; // Zero-based within the track, including unmapped frames.
  uint32_t segmentOrdinal{};
  uint64_t frameId{};
  int64_t outputPts{}, outputDurationPts{};
  TimeBase timeBase;
  std::optional<int64_t> sessionNs, sessionEndNs;
  // Independent playback clock, concatenated from segment output durations.
  std::optional<int64_t> mediaNs, mediaEndNs;
  // Decoder that produced the frame during recording, when the receipt has it.
  std::optional<VideoHardwareInfo> sourceDecodeHardware;

  [[nodiscard]] std::optional<int64_t> mediaTimeAtSession(int64_t sessionNanoseconds) const;
};

struct CameraSessionTimelineSample {
  CameraTimelineStatus status{CameraTimelineStatus::Empty};
  std::optional<CameraSessionFrameRef> frame;
  // Track-wide index before an independent media gap. The gap has no image.
  std::optional<std::size_t> mediaGapPreviousFrameIndex{};
};

class CameraSessionReader;

// Each worker has its own cursor. Access to the immutable catalog itself can
// be shared by all tiles without sharing their decode state.
class CameraSessionDecodeCursor {
 public:
  void reset() noexcept { *this = {}; }

 private:
  friend class CameraSessionReader;
  const CameraSessionReader* reader_{};
  std::size_t track_{}, segment_{}, frame_{};
  std::unique_ptr<VideoDecoder> decoder_;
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
  [[nodiscard]] bool finalized() const;
  // Paths relative to the session directory. The caller separately verifies
  // session.json. Uncommitted tails are outside the playable inventory.
  [[nodiscard]] std::vector<std::filesystem::path> committedFiles() const;
  [[nodiscard]] std::span<const CameraSessionTrackInfo> tracks() const noexcept;
  [[nodiscard]] std::optional<CameraSessionFrameRef> frame(std::size_t trackIndex, std::size_t frameIndex) const;
  [[nodiscard]] CameraSessionTimelineSample at(std::size_t trackIndex, int64_t sessionNanoseconds) const;
  [[nodiscard]] CameraSessionTimelineSample atMedia(std::size_t trackIndex, int64_t mediaNanoseconds) const;
  // Map a shared cursor when taking a track off the session clock. Gaps that
  // are compressed in media time advance to the next mapped frame.
  [[nodiscard]] std::optional<int64_t> mediaTimeForSession(std::size_t trackIndex, int64_t sessionNanoseconds) const;
  [[nodiscard]] VideoFrame decode(std::size_t trackIndex, std::size_t frameIndex,
                                   CameraSessionDecodeCursor& cursor, std::stop_token stop = {}) const;
  // Session availability is half-open. A requested track is decoded only if
  // the indexed interval contains the requested time and the exact PTS exists.
  [[nodiscard]] CameraSessionSample sample(std::int64_t sessionNanoseconds,
      std::optional<CameraSessionTrackId> decodeTrack = {}, std::stop_token stop = {}) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
