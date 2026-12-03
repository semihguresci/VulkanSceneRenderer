#pragma once

#include "Container/robotics/TwinHistory.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace container::app {

struct BimTwinHistoryWindow {
  robotics::TwinHistoryRange range;
  std::shared_ptr<const robotics::TwinReplay> replay;
};

struct BimTwinHistoryOpen {
  std::shared_ptr<const robotics::TwinHistoryInfo> info;
  BimTwinHistoryWindow loaded;
};

inline robotics::TwinHistoryRange bimTwinHistoryWindow(const robotics::TwinHistoryInfo& info, uint64_t time) {
  constexpr uint64_t windowNanoseconds = 10'000'000'000;
  const auto first = info.firstTimestampNanoseconds;
  const auto last = info.lastTimestampNanoseconds;
  const auto offset = std::clamp(time, first, last) - first;
  const auto start = first + (offset / windowNanoseconds) * windowNanoseconds;
  return {.firstTimestampNanoseconds = start,
          .lastTimestampNanoseconds = start + std::min(windowNanoseconds - 1, last - start)};
}

inline BimTwinHistoryWindow loadBimTwinHistoryWindow(const std::filesystem::path& path,
    const robotics::TwinHistoryInfo& info, robotics::TwinHistoryRange window, std::optional<uint64_t> fallbackTime = {}) {
  robotics::TwinRecording recording;
  try {
    recording = robotics::readTwinHistoryWindow(path, window);
  } catch (const robotics::TwinHistoryWindowLimit&) {
    if (!fallbackTime || window.firstTimestampNanoseconds == window.lastTimestampNanoseconds)
      throw;
    window.firstTimestampNanoseconds = window.lastTimestampNanoseconds = *fallbackTime;
    recording = robotics::readTwinHistoryWindow(path, window);
  }
  const auto& expected = info.metadata;
  if (recording.sourceNamespace != expected.sourceNamespace || recording.clockId != expected.clockId ||
      recording.sceneSource.layers != expected.sceneSource.layers ||
      recording.sceneSource.metersPerUnscaledRendererUnit != expected.sceneSource.metersPerUnscaledRendererUnit ||
      recording.staleAfterNanoseconds != expected.staleAfterNanoseconds)
    throw std::runtime_error("The history now uses a different BIM source, scale, clock or staleness threshold. Reopen it.");
  return {std::move(window), std::make_shared<const robotics::TwinReplay>(std::move(recording))};
}

inline BimTwinHistoryOpen openBimTwinHistory(const std::filesystem::path& path, std::optional<uint64_t> start = {}) {
  auto info = std::make_shared<const robotics::TwinHistoryInfo>(robotics::readTwinHistoryInfo(path));
  const auto first = info->firstTimestampNanoseconds;
  const auto time = std::clamp(start.value_or(first), first, info->lastTimestampNanoseconds);
  auto loaded = loadBimTwinHistoryWindow(path, *info, bimTwinHistoryWindow(*info, time), time);
  return {std::move(info), std::move(loaded)};
}

} // namespace container::app
