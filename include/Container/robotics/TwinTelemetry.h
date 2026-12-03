#pragma once

#include "Container/robotics/BimSceneSource.h"

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace container::robotics {

// A measured contact point in building-local REP-103 metres, with an optional
// unit normal in the same frame.
struct TwinRobotContact {
  std::string otherEntityId;
  glm::dvec3 position{0.0};
  std::optional<glm::dvec3> normal{};
  bool operator==(const TwinRobotContact&) const = default;
};

// Building-local REP-103 metres and a yaw about +Z in radians.
struct TwinRobotPose {
  glm::dvec3 position{0.0};
  double yaw{};
  // Each pose replaces the previous contact. An absent contact clears it.
  std::optional<TwinRobotContact> contact{};
  bool operator==(const TwinRobotPose&) const = default;
};

struct TwinSensorStatus {
  std::string state;
  bool operator==(const TwinSensorStatus&) const = default;
};
struct TwinAssetState {
  std::string state;
  bool operator==(const TwinAssetState&) const = default;
};
struct TwinPlannedPath {
  std::vector<glm::dvec3> points;
  bool operator==(const TwinPlannedPath&) const = default;
};
struct TwinRobotHealth {
  std::string state;
  std::optional<double> batteryPercent;
  bool operator==(const TwinRobotHealth&) const = default;
};
struct TwinTaskStatus {
  std::string taskId;
  std::string state;
  std::optional<double> progress;
  bool operator==(const TwinTaskStatus&) const = default;
};
struct TwinOperatorAlarm {
  std::string alarmId, severity, message;
  bool active{};
  glm::dvec3 position{0.0};
  bool operator==(const TwinOperatorAlarm&) const = default;
};
struct TwinSensorFrustum {
  uint32_t width{}, height{};
  double fx{}, fy{}, cx{}, cy{}, nearMeters{}, farMeters{};
  // Rigid building-local metric transform from camera axes +X right, +Y up,
  // and -Z forward. Intrinsics are pixel coordinates from the top-left edge.
  glm::dmat4 worldFromCamera{1.0};
  bool operator==(const TwinSensorFrustum&) const = default;
};
struct TwinOccupancyGrid {
  glm::dvec3 origin{0.0};
  double yaw{}, resolutionMeters{};
  uint32_t width{}, height{};
  // In the grid's local XY plane, +X advances columns and +Y advances rows.
  // The origin is the corner of the first cell. '.' is free, '#' occupied,
  // and '?' unknown.
  std::string cells;
  bool operator==(const TwinOccupancyGrid&) const = default;
};

enum class TwinMeasurementType { Number, State };
enum class TwinMeasurementQuality { Good, Missing, Bad };
using TwinMeasurementValue = std::variant<std::monostate, double, std::string>;

struct TwinEquipmentMeasurement {
  std::string channel, name, unit;
  TwinMeasurementType type{TwinMeasurementType::Number};
  TwinMeasurementQuality quality{TwinMeasurementQuality::Good};
  // Missing has no value. A bad observation can retain a value of the declared type.
  TwinMeasurementValue value;
  bool operator==(const TwinEquipmentMeasurement&) const = default;
};

[[nodiscard]] std::string_view twinMeasurementTypeName(TwinMeasurementType type) noexcept;
[[nodiscard]] std::string_view twinMeasurementQualityName(TwinMeasurementQuality quality) noexcept;
[[nodiscard]] TwinMeasurementType parseTwinMeasurementType(std::string_view name);
[[nodiscard]] TwinMeasurementQuality parseTwinMeasurementQuality(std::string_view name);

using TwinPayload = std::variant<TwinRobotPose, TwinSensorStatus, TwinAssetState, TwinPlannedPath,
                                 TwinRobotHealth, TwinTaskStatus, TwinOperatorAlarm,
                                 TwinSensorFrustum, TwinOccupancyGrid, TwinEquipmentMeasurement>;

struct TwinEvent {
  uint64_t timestampNanoseconds{};
  std::string entityId;
  std::string source;
  TwinPayload payload;
  // Equipment observations retain arrival time in the same clock domain as the
  // source timestamp. Older event kinds have no recorded arrival time.
  std::optional<uint64_t> receivedTimestampNanoseconds;
  bool operator==(const TwinEvent&) const = default;
};

struct TwinRecording {
  std::string sourceNamespace;
  BimSceneSource sceneSource;
  // All timestamps must already use this same clock domain.
  std::string clockId;
  uint64_t staleAfterNanoseconds{2'000'000'000};
  std::vector<TwinEvent> events;
};

struct TwinTrackSample {
  // Holds the latest event at or before the sample time. Only robot position
  // and yaw may be interpolated. Contact, timestamp, and source stay measured.
  TwinEvent event;
  bool stale{};
  // Robot pose tracks retain the observed trail through this time.
  std::vector<glm::dvec3> observedPath;
  std::optional<double> distanceToPlanMeters;
};

struct TwinReplaySample {
  uint64_t timestampNanoseconds{};
  std::vector<TwinTrackSample> tracks;
};

// Validate payloads and sort in canonical order. Reject duplicate timestamps
// on an entity and payload track. Tasks and alarms split by ID. Equipment
// splits by producer and channel and replays on its source timestamp.
void canonicalizeTwinRecording(TwinRecording& recording);

// Validate calibration and return metric REP-103 corners for the full image
// edges, ordered TL, TR, BR, BL on the near plane followed by the far plane.
[[nodiscard]] std::array<glm::dvec3, 8> twinFrustumCorners(const TwinSensorFrustum& frustum);

class TwinReplay {
public:
  explicit TwinReplay(TwinRecording recording);

  [[nodiscard]] const TwinRecording& recording() const noexcept { return recording_; }
  [[nodiscard]] uint64_t firstTimestamp() const noexcept;
  [[nodiscard]] uint64_t lastTimestamp() const noexcept;
  [[nodiscard]] TwinReplaySample sample(uint64_t timestampNanoseconds) const;

private:
  TwinRecording recording_;
  std::vector<std::vector<std::size_t>> tracks_;
};

[[nodiscard]] TwinRecording parseTwinRecording(std::string_view json);
[[nodiscard]] TwinRecording loadTwinRecording(const std::filesystem::path& path);
[[nodiscard]] std::string serializeTwinRecording(const TwinRecording& recording);

} // namespace container::robotics
