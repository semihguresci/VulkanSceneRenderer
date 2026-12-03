#pragma once

#include "Container/robotics/TwinTelemetry.h"

#include <stdexcept>

namespace container::robotics {

struct TwinHistoryInfo {
  // The metadata contains no events. Read a bounded window to retrieve events.
  TwinRecording metadata;
  uint64_t firstTimestampNanoseconds{}, lastTimestampNanoseconds{}, eventCount{};
  uint32_t recordingVersion{1};
};

struct TwinHistoryRange {
  // Inclusive source timestamp bounds. Empty asset and channel select all tracks.
  uint64_t firstTimestampNanoseconds{}, lastTimestampNanoseconds{};
  std::string asset, channel;
  bool includeContext{true};
};

class TwinHistoryWindowLimit : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

[[nodiscard]] bool twinHistoryAvailable() noexcept;
[[nodiscard]] TwinHistoryInfo readTwinHistoryInfo(const std::filesystem::path& path);
// Context includes the preceding observation on each selected track, with
// additional preceding trail points and the following pose on robot tracks.
[[nodiscard]] TwinRecording readTwinHistoryWindow(const std::filesystem::path& path, const TwinHistoryRange& range);
// Returns the number of new events. Matching retransmissions retain the
// previously recorded receipt time. Any conflict rolls back the entire batch.
[[nodiscard]] uint64_t appendTwinHistory(const std::filesystem::path& path, TwinRecording recording);

} // namespace container::robotics
