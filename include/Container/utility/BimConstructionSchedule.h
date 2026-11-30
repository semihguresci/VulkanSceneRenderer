#pragma once

#include "Container/utility/ContentFingerprint.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace container::util {

inline constexpr size_t kMaxBimScheduleTasks = 16384;
inline constexpr size_t kMaxBimScheduleBindingsPerTask = 4096;
inline constexpr size_t kMaxBimScheduleBindings = 65536;
inline constexpr size_t kMaxBimScheduleTaskIdBytes = 128;
inline constexpr size_t kMaxBimScheduleGuidBytes = 128;
inline constexpr size_t kMaxBimScheduleSourceIdBytes = 1024;
inline constexpr size_t kMaxBimScheduleCsvBytes = 8 * 1024 * 1024;

enum class BimTaskAction { Install, Remove, Temporary };
enum class BimScheduleTrack { Planned, Actual };
enum class BimSchedulePresence { Present, Absent, Unknown };
enum class BimScheduleTaskState { Pending, InProgress, Complete, Unknown };

struct BimScheduleBinding {
  std::string ifcGuid;
  std::string ifcSourceId;
  bool operator==(const BimScheduleBinding&) const = default;
};

struct BimScheduleTask {
  std::string id;
  BimTaskAction action{BimTaskAction::Install};
  // ISO Gregorian days relative to 1970-01-01.
  int32_t plannedStart{}, plannedFinish{};
  std::optional<int32_t> actualStart, actualFinish;
  std::vector<BimScheduleBinding> bindings;
  bool operator==(const BimScheduleTask&) const = default;
};

struct BimConstructionSchedule {
  std::string sourceKey;
  ContentFingerprint sourceRevision;
  std::vector<BimScheduleTask> tasks;
  int32_t date{};
  BimScheduleTrack track{BimScheduleTrack::Planned};
  bool enabled{};
  bool operator==(const BimConstructionSchedule&) const = default;
};

// Throws std::runtime_error for malformed input. CSV diagnostics identify a physical row number.
[[nodiscard]] std::vector<BimScheduleTask> ParseBimConstructionScheduleCsv(std::string_view csv);
void ValidateBimConstructionScheduleTasks(std::span<const BimScheduleTask> tasks);
[[nodiscard]] int32_t ParseBimScheduleDate(std::string_view date);
[[nodiscard]] std::string FormatBimScheduleDate(int32_t day);

// Both planned dates and any recorded actual dates expand the available timeline.
[[nodiscard]] std::pair<int32_t, int32_t> BimScheduleDateRange(std::span<const BimScheduleTask> tasks);
// Missing actual dates or no bound tasks preserve the underlying model's visibility.
[[nodiscard]] BimSchedulePresence EvaluateBimSchedulePresence(std::span<const BimScheduleTask* const> tasks,
                                                            int32_t day, BimScheduleTrack track);
[[nodiscard]] BimScheduleTaskState EvaluateBimScheduleTaskState(const BimScheduleTask& task,
                                                              int32_t day, BimScheduleTrack track);

} // namespace container::util
