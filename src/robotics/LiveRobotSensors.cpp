#include "Container/robotics/LiveRobotSensors.h"
#include "Container/robotics/SensorCamera.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <fstream>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace container::robotics {
namespace {

using Json = nlohmann::json;
constexpr std::size_t maxHeaderBytes = 256 * 1024;
constexpr std::uint32_t maxImageAxis = 256;
constexpr std::size_t maxSnapshotBytes = maxHeaderBytes + 1 + std::size_t(maxImageAxis) * maxImageAxis * 7;
constexpr std::size_t maxLidarBearings = 4096;
constexpr std::size_t maxSceneLayers = 256;
constexpr double maxPositionMeters = 100'000'000.0;
constexpr double fullTurn = 2.0 * std::numbers::pi;
constexpr float noReturn = std::numeric_limits<float>::quiet_NaN();

[[noreturn]] void invalid(std::string_view field, std::string_view reason) {
  throw LiveRobotSensorFormatError("Live robot sensors " + std::string(field) + " " + std::string(reason));
}

const Json& field(const Json& object, std::string_view name) {
  const auto it = object.find(name);
  if (it == object.end()) invalid(name, "is required");
  return *it;
}

std::uint64_t unsignedInteger(const Json& value, std::string_view name) {
  if (!value.is_number_unsigned()) invalid(name, "must be an unsigned integer");
  return value.get<std::uint64_t>();
}

std::uint32_t boundedCount(const Json& object, std::string_view name, std::uint32_t maximum) {
  const auto value = unsignedInteger(field(object, name), name);
  if (!value || value > maximum) invalid(name, "is outside the supported range");
  return static_cast<std::uint32_t>(value);
}

double number(const Json& value, std::string_view name) {
  if (!value.is_number()) invalid(name, "must be a number");
  const auto result = value.get<double>();
  if (!std::isfinite(result)) invalid(name, "must be finite");
  return result;
}

std::string text(const Json& value, std::string_view name, std::size_t maximum = 1024) {
  if (!value.is_string()) invalid(name, "must be text");
  const auto& result = value.get_ref<const std::string&>();
  if (result.empty() || result.size() > maximum || result.find_first_not_of(' ') == std::string::npos ||
      std::ranges::any_of(result, [](unsigned char byte) { return byte < 32 || byte == 127; }))
    invalid(name, "must be nonempty bounded text without control characters");
  return result;
}

BimSceneSource readSource(const Json& source) {
  const auto& layers = field(source, "layers");
  if (!layers.is_array() || layers.empty() || layers.size() > maxSceneLayers)
    invalid("sceneSource.layers", "must contain 1..256 ordered source fingerprints");
  BimSceneSource result;
  result.metersPerUnscaledRendererUnit =
      number(field(source, "metersPerUnscaledRendererUnit"), "sceneSource.metersPerUnscaledRendererUnit");
  if (result.metersPerUnscaledRendererUnit <= 0.0)
    invalid("sceneSource.metersPerUnscaledRendererUnit", "must be positive");
  result.layers.reserve(layers.size());
  for (const auto& layer : layers) {
    auto digest = text(field(layer, "sha256"), "sceneSource.layers[].sha256", 64);
    const auto byteSize = unsignedInteger(field(layer, "byteSize"), "sceneSource.layers[].byteSize");
    if (digest.size() != 64 || !byteSize || !std::ranges::all_of(digest, [](char digit) {
          return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
        }))
      invalid("sceneSource.layers", "requires lowercase SHA-256 fingerprints and positive byte sizes");
    result.layers.push_back({std::move(digest), byteSize});
  }
  return result;
}

glm::dmat4 readCameraPose(const Json& pose) {
  if (!pose.is_array() || pose.size() != 4)
    invalid("worldFromCamera", "must contain four column vectors");
  glm::dmat4 result(1.0);
  for (glm::length_t column = 0; column < 4; ++column) {
    const auto& vector = pose[static_cast<std::size_t>(column)];
    if (!vector.is_array() || vector.size() != 4)
      invalid("worldFromCamera", "must contain four column vectors");
    for (glm::length_t row = 0; row < 4; ++row)
      result[column][row] = number(vector[static_cast<std::size_t>(row)], "worldFromCamera");
  }
  for (glm::length_t axis = 0; axis < 3; ++axis)
    if (std::abs(result[3][axis]) > maxPositionMeters)
      invalid("worldFromCamera", "translation exceeds the supported range");
  validateSensorCameraFrame({.worldFromCamera = result});
  return result;
}

std::vector<float> readLidar(const Json& ranges) {
  if (!ranges.is_array() || ranges.size() > maxLidarBearings)
    invalid("lidarRangesMeters", "must be an array with at most 4096 bearings");
  std::vector<float> result;
  result.reserve(ranges.size());
  for (const auto& range : ranges) {
    if (range.is_null()) {
      result.push_back(noReturn);
      continue;
    }
    const auto value = number(range, "lidarRangesMeters");
    if (value < std::numeric_limits<float>::min() || value > std::numeric_limits<float>::max())
      invalid("lidarRangesMeters", "returns must be positive finite float distances");
    result.push_back(static_cast<float>(value));
  }
  return result;
}

LiveRobotSensorFrame readHeader(const Json& header) {
  if (field(header, "schema") != "container.live-robot-sensors" ||
      unsignedInteger(field(header, "version"), "version") != 1)
    invalid("schema", "must be container.live-robot-sensors version 1");

  LiveRobotSensorFrame result;
  result.sequence = unsignedInteger(field(header, "sequence"), "sequence");
  result.tick = unsignedInteger(field(header, "tick"), "tick");
  result.ticksPerSecond = boundedCount(header, "ticksPerSecond", 10'000);
  result.width = boundedCount(header, "width", maxImageAxis);
  result.height = boundedCount(header, "height", maxImageAxis);
  result.fx = number(field(header, "fx"), "fx");
  result.fy = number(field(header, "fy"), "fy");
  result.cx = number(field(header, "cx"), "cx");
  result.cy = number(field(header, "cy"), "cy");
  result.nearMeters = number(field(header, "nearMeters"), "nearMeters");
  result.farMeters = number(field(header, "farMeters"), "farMeters");
  validateSensorCameraSettings({.width = result.width, .height = result.height, .fx = result.fx,
                                .fy = result.fy, .cx = result.cx, .cy = result.cy,
                                .nearMeters = result.nearMeters, .farMeters = result.farMeters});
  result.worldFromCamera = readCameraPose(field(header, "worldFromCamera"));
  const auto& position = field(header, "positionMeters");
  if (!position.is_array() || position.size() != result.positionMeters.size())
    invalid("positionMeters", "must contain three coordinates");
  for (std::size_t axis = 0; axis < result.positionMeters.size(); ++axis) {
    result.positionMeters[axis] = number(position[axis], "positionMeters");
    if (std::abs(result.positionMeters[axis]) > maxPositionMeters)
      invalid("positionMeters", "exceeds the supported range");
  }
  result.yawRadians = number(field(header, "yawRadians"), "yawRadians");
  if (std::abs(result.yawRadians) > 1e9)
    invalid("yawRadians", "exceeds the supported range");
  result.linearMetersPerSecond = number(field(header, "linearMetersPerSecond"), "linearMetersPerSecond");
  result.angularRadiansPerSecond = number(field(header, "angularRadiansPerSecond"), "angularRadiansPerSecond");
  result.lidarRangesMeters = readLidar(field(header, "lidarRangesMeters"));
  result.lidarAngleMinRadians = number(field(header, "lidarAngleMinRadians"), "lidarAngleMinRadians");
  result.lidarAngleIncrementRadians =
      number(field(header, "lidarAngleIncrementRadians"), "lidarAngleIncrementRadians");
  if (std::abs(result.lidarAngleMinRadians) > fullTurn || result.lidarAngleIncrementRadians < 0.0 ||
      result.lidarAngleIncrementRadians > fullTurn ||
      (result.lidarRangesMeters.size() > 1 && result.lidarAngleIncrementRadians == 0.0))
    invalid("LiDAR angles", "are outside the supported scan range");
  result.session = text(field(header, "session"), "session", 128);
  result.robotId = text(field(header, "robotId"), "robotId");
  result.sourceNamespace = text(field(header, "sourceNamespace"), "sourceNamespace");
  result.sceneSource = readSource(field(header, "sceneSource"));
  const auto& contact = field(header, "contact");
  if (!contact.is_null()) result.contact = text(contact, "contact");
  return result;
}

float decodeDepth(const std::uint8_t* bytes) {
  const auto bits = std::uint32_t(bytes[0]) | (std::uint32_t(bytes[1]) << 8) |
                    (std::uint32_t(bytes[2]) << 16) | (std::uint32_t(bytes[3]) << 24);
  return std::bit_cast<float>(bits);
}

} // namespace

std::optional<LiveRobotSensorSnapshotVersion> liveRobotSensorSnapshotVersion(const std::filesystem::path& path,
                                                                            std::error_code& error) {
  const auto modified = std::filesystem::last_write_time(path, error);
  if (error) return std::nullopt;
  const auto bytes = std::filesystem::file_size(path, error);
  if (error) return std::nullopt;
  return LiveRobotSensorSnapshotVersion{modified, bytes};
}

LiveRobotSensorFrame readLiveRobotSensorFrame(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw LiveRobotSensorReadError("Live robot sensors snapshot could not be opened");
  const auto length = input.tellg();
  if (length < 0) throw LiveRobotSensorReadError("Live robot sensors snapshot size could not be read");
  if (length > static_cast<std::streamoff>(maxSnapshotBytes))
    invalid("snapshot", "exceeds the maximum supported size");
  std::string bytes(static_cast<std::size_t>(length), '\0');
  input.seekg(0);
  if (!input.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      input.peek() != std::char_traits<char>::eof() || input.bad())
    throw LiveRobotSensorReadError("Live robot sensors snapshot could not be read completely");

  const auto separator = bytes.find('\n');
  if (separator > maxHeaderBytes)
    invalid("header", "is missing its line terminator or exceeds 256 KiB");
  const auto line = std::string_view(bytes).substr(0, separator);
  if (line.find('\0') != std::string_view::npos) invalid("header", "contains a NUL byte");
  const auto header = Json::parse(line, nullptr, false);
  if (!header.is_object()) invalid("header", "must be a JSON object");
  auto result = readHeader(header);

  const auto pixels = std::size_t(result.width) * result.height;
  const auto rgbBytes = pixels * 3;
  const auto payloadOffset = separator + 1;
  const auto payloadBytes = bytes.size() - payloadOffset;
  if (payloadBytes < rgbBytes + pixels * 4)
    invalid("image payload", "is incomplete");
  if (payloadBytes > rgbBytes + pixels * 4)
    invalid("image payload", "does not match the declared dimensions");
  const auto* payload = reinterpret_cast<const std::uint8_t*>(bytes.data() + payloadOffset);

  result.rgbRgba.resize(pixels * 4);
  result.depthMeters.resize(pixels);
  const auto near = static_cast<float>(result.nearMeters);
  const auto far = static_cast<float>(result.farMeters);
  for (std::size_t pixel = 0; pixel < pixels; ++pixel) {
    auto* rgba = result.rgbRgba.data() + pixel * 4;
    std::copy_n(payload + pixel * 3, 3, rgba);
    rgba[3] = 255;
    const float depth = decodeDepth(payload + rgbBytes + pixel * 4);
    if (!std::isnan(depth) && (!std::isfinite(depth) || depth < near || depth > far))
      invalid("depth", "contains a value outside the camera clipping range");
    result.depthMeters[pixel] = std::isnan(depth) ? noReturn : depth;
  }
  return result;
}

std::vector<std::uint8_t> liveRobotRgbPreviewRgba(const LiveRobotSensorFrame& frame) {
  constexpr std::array<std::array<std::uint8_t, 4>, 2> checker{{
      {88, 96, 108, 255}, {108, 116, 126, 255}}};
  auto rgba = frame.rgbRgba;
  const auto tile = std::max(1u, std::min(frame.width, frame.height) / 16);
  for (std::uint32_t y = 0; y < frame.height; ++y) {
    for (std::uint32_t x = 0; x < frame.width; ++x) {
      const auto pixel = std::size_t(y) * frame.width + x;
      if (!std::isfinite(frame.depthMeters[pixel])) {
        const auto shade = (x / tile + y / tile) % checker.size();
        std::ranges::copy(checker[shade], rgba.data() + pixel * 4);
      }
    }
  }
  return rgba;
}

std::vector<std::uint8_t> liveRobotDepthRgba(const LiveRobotSensorFrame& frame, float shownFarMeters) {
  constexpr std::array<std::uint8_t, 4> noData{29, 38, 53, 255};
  const double far = std::isfinite(shownFarMeters) && shownFarMeters > frame.nearMeters
      ? std::min<double>(shownFarMeters, frame.farMeters) : frame.farMeters;
  std::vector<std::uint8_t> rgba(frame.depthMeters.size() * 4);
  for (std::size_t pixel = 0; pixel < frame.depthMeters.size(); ++pixel) {
    auto* out = rgba.data() + pixel * 4;
    const float depth = frame.depthMeters[pixel];
    if (!std::isfinite(depth) || far <= frame.nearMeters) {
      std::ranges::copy(noData, out);
      continue;
    }
    const double nearWeight = std::clamp((far - depth) / (far - frame.nearMeters), 0.0, 1.0);
    const double location = nearWeight * static_cast<double>(liveRobotDepthPalette.size() - 1);
    const auto lower = std::min(static_cast<std::size_t>(location), liveRobotDepthPalette.size() - 2);
    for (std::size_t channel = 0; channel < 3; ++channel)
      out[channel] = static_cast<std::uint8_t>(
          std::lround(std::lerp(double(liveRobotDepthPalette[lower][channel]),
                                double(liveRobotDepthPalette[lower + 1][channel]),
                                location - static_cast<double>(lower))));
    out[3] = 255;
  }
  return rgba;
}

} // namespace container::robotics
