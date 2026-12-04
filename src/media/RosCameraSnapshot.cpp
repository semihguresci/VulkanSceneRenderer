#include "Container/media/RosCameraSnapshot.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>

namespace container::video {
namespace {

using Json = nlohmann::json;
constexpr std::array<std::uint8_t, 8> kMagic{'V', 'S', 'R', 'C', 'A', 'M', '1', 0};
constexpr std::size_t kMaxHeaderBytes = 16 * 1024;
constexpr std::uint32_t kMaxImageAxis = 8192;
constexpr std::size_t kMaxImagePixels = 8'388'608;

[[noreturn]] void invalid(std::string_view message) {
  throw std::runtime_error("ROS camera snapshot: " + std::string(message));
}

[[noreturn]] void unreadable(std::string_view message) {
  throw RosCameraSnapshotReadError("ROS camera snapshot: " + std::string(message));
}

void readBytes(std::istream& input, std::span<std::uint8_t> bytes) {
  if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
    if (input.bad() || !input.eof()) unreadable("file could not be read");
    invalid("file is incomplete");
  }
}

const Json& field(const Json& value, std::string_view name) {
  const auto found = value.find(name);
  if (found == value.end()) invalid("missing " + std::string(name));
  return *found;
}

std::uint64_t unsignedValue(const Json& value, std::string_view name, std::uint64_t minimum,
                            std::uint64_t maximum) {
  if (!value.is_number_unsigned()) invalid(std::string(name) + " must be an unsigned integer");
  const auto result = value.get<std::uint64_t>();
  if (result < minimum || result > maximum) invalid(std::string(name) + " is outside the supported range");
  return result;
}

std::uint32_t uint32Field(const Json& object, std::string_view name, std::uint32_t minimum = 0,
                          std::uint32_t maximum = (std::numeric_limits<std::uint32_t>::max)()) {
  return static_cast<std::uint32_t>(unsignedValue(field(object, name), name, minimum, maximum));
}

std::uint64_t uint64Field(const Json& object, std::string_view name, std::uint64_t minimum = 0) {
  return unsignedValue(field(object, name), name, minimum, (std::numeric_limits<std::uint64_t>::max)());
}

std::int32_t stampSeconds(const Json& value) {
  if (value.is_number_unsigned())
    return static_cast<std::int32_t>(unsignedValue(value, "stamp seconds", 0,
                                                 (std::numeric_limits<std::int32_t>::max)()));
  if (!value.is_number_integer()) invalid("stamp seconds must be a signed 32-bit integer");
  const auto seconds = value.get<std::int64_t>();
  if (seconds < (std::numeric_limits<std::int32_t>::min)() || seconds > (std::numeric_limits<std::int32_t>::max)())
    invalid("stamp seconds is outside the supported range");
  return static_cast<std::int32_t>(seconds);
}

const std::string& stringField(const Json& object, std::string_view name) {
  const auto& value = field(object, name);
  if (!value.is_string()) invalid(std::string(name) + " must be text");
  return value.get_ref<const std::string&>();
}

bool idHead(char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
      (value >= '0' && value <= '9') || value == '_';
}

std::string identifier(const Json& object, std::string_view name, bool optical = false, bool emptyAllowed = false) {
  const auto& value = stringField(object, name);
  if (emptyAllowed && value.empty()) return {};
  auto part = std::string_view(value);
  if (optical && part.starts_with('/')) part.remove_prefix(1);
  if (value.size() > 128 || part.empty() || !idHead(part.front()) ||
      !std::ranges::all_of(part, [](char item) { return idHead(item) || item == '.' || item == '/' || item == '-'; }))
    invalid(std::string(name) + " must be a nonempty bounded identifier");
  return value;
}

std::string lowerHex(const Json& object, std::string_view name, std::size_t size) {
  const auto& value = stringField(object, name);
  if (value.size() != size || !std::ranges::all_of(value, [](char digit) {
        return (digit >= '0' && digit <= '9') || (digit >= 'a' && digit <= 'f');
      }))
    invalid(std::string(name) + " has an invalid hexadecimal identity");
  return value;
}

void calibrationNumbers(const Json& value, std::span<double> result, std::string_view name) {
  if (!value.is_array() || value.size() != result.size())
    invalid(std::string("calibration ") + std::string(name) + " has an unexpected length");
  for (std::size_t index = 0; index < result.size(); ++index) {
    if (!value[index].is_number()) invalid("calibration values must be finite numbers");
    const auto number = value[index].get<double>();
    if (!std::isfinite(number)) invalid("calibration values must be finite numbers");
    result[index] = number;
  }
}

RosCameraCalibration readCalibration(const Json& value) {
  RosCameraCalibration result;
  result.distortionModel = identifier(value, "distortionModel", false, true);
  calibrationNumbers(field(value, "k"), result.k, "K");
  if (result.k[0] <= 0 || result.k[4] <= 0) invalid("calibration focal lengths must be positive");
  const auto& distortion = field(value, "d");
  if (!distortion.is_array() || distortion.size() > 64) invalid("calibration D has an unexpected length");
  result.d.resize(distortion.size());
  calibrationNumbers(distortion, result.d, "D");
  calibrationNumbers(field(value, "r"), result.r, "R");
  calibrationNumbers(field(value, "p"), result.p, "P");
  result.binningX = uint32Field(value, "binningX");
  result.binningY = uint32Field(value, "binningY");
  const auto& roi = field(value, "roi");
  const auto& rectify = field(roi, "doRectify");
  if (!rectify.is_boolean()) invalid("ROI doRectify must be boolean");
  result.roi = {uint32Field(roi, "xOffset"), uint32Field(roi, "yOffset"), uint32Field(roi, "width"),
                uint32Field(roi, "height"), rectify.get<bool>()};
  return result;
}

Json parseHeader(std::span<const std::uint8_t> bytes) {
  if (std::ranges::find(bytes, 0) != bytes.end()) invalid("JSON header contains a NUL byte");
  std::size_t events = 0;
  std::vector<std::set<std::string>> keys;
  const auto validate = [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth > 8 || ++events > 2048) invalid("JSON header exceeds nesting or entry limits");
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::object_end) keys.pop_back();
    if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
      invalid("JSON header contains a duplicate key");
    return true;
  };
  try {
    auto result = Json::parse(bytes.begin(), bytes.end(), validate);
    if (!result.is_object()) invalid("JSON header must be an object");
    return result;
  } catch (const Json::exception&) {
    invalid("JSON header is malformed");
  }
}

RosCameraSnapshot readMetadata(const Json& value) {
  if (stringField(value, "schema") != "container.ros-camera-snapshot" ||
      uint32Field(value, "version") != 1 || stringField(value, "encoding") != "rgb8")
    invalid("unsupported schema, version or encoding");
  RosCameraSnapshot result;
  result.robotId = identifier(value, "robotId");
  result.cameraId = identifier(value, "cameraId");
  result.session = lowerHex(value, "session", 32);
  result.opticalFrame = identifier(value, "opticalFrame", true);
  result.calibrationId = lowerHex(value, "calibrationId", 64);
  result.sequence = uint64Field(value, "sequence", 1);
  result.receivedUnixNanoseconds = uint64Field(value, "receivedUnixNanoseconds", 1);
  result.droppedImages = uint64Field(value, "droppedImages");
  result.width = uint32Field(value, "width", 1, kMaxImageAxis);
  result.height = uint32Field(value, "height", 1, kMaxImageAxis);
  if (std::size_t(result.width) * result.height > kMaxImagePixels) invalid("image exceeds the pixel limit");
  const auto& stamp = field(value, "acquisitionStamp");
  result.acquisitionStamp = {stampSeconds(field(stamp, "seconds")), uint32Field(stamp, "nanoseconds", 0, 999'999'999)};
  result.calibration = readCalibration(field(value, "calibration"));
  return result;
}

} // namespace

RosCameraSnapshot readRosCameraSnapshot(const std::filesystem::path& path) {
  std::error_code error;
  const auto status = std::filesystem::symlink_status(path, error);
  if (error) unreadable("file status could not be read");
  if (!std::filesystem::is_regular_file(status))
    invalid("file is missing or is not a regular file");
  std::ifstream input(path, std::ios::binary);
  if (!input) unreadable("file could not be opened");
  std::array<std::uint8_t, kMagic.size() + 4> prefix{};
  readBytes(input, prefix);
  if (!std::equal(kMagic.begin(), kMagic.end(), prefix.begin())) invalid("file has an invalid signature");
  const auto length = std::span(prefix).subspan(kMagic.size());
  const auto headerSize = std::uint32_t(length[0]) | (std::uint32_t(length[1]) << 8) |
                          (std::uint32_t(length[2]) << 16) | (std::uint32_t(length[3]) << 24);
  if (!headerSize || headerSize > kMaxHeaderBytes) invalid("JSON header exceeds its size limit or is empty");
  std::vector<std::uint8_t> header(headerSize);
  readBytes(input, header);
  auto result = readMetadata(parseHeader(header));
  result.rgba.resize(std::size_t(result.width) * result.height * 4);
  std::vector<std::uint8_t> row(std::size_t(result.width) * 3);
  auto* output = result.rgba.data();
  for (std::uint32_t y = 0; y < result.height; ++y) {
    readBytes(input, row);
    for (std::uint32_t x = 0; x < result.width; ++x) {
      std::copy_n(row.data() + std::size_t(x) * 3, 3, output);
      output[3] = 255;
      output += 4;
    }
  }
  const auto trailing = input.peek();
  if (input.bad() || (input.fail() && !input.eof())) unreadable("file could not be read");
  if (trailing != std::char_traits<char>::eof())
    invalid("image payload does not match the declared dimensions");
  return result;
}

} // namespace container::video
