#include "Container/robotics/LiveRobotSensors.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace container::robotics;
using Json = nlohmann::json;
namespace fs = std::filesystem;

Json cameraHeader() {
  return {
      {"schema", "container.live-robot-sensors"}, {"version", 1}, {"sequence", 8},
      {"tick", 48}, {"ticksPerSecond", 60}, {"width", 3}, {"height", 1},
      {"fx", 2.5}, {"fy", 2.5}, {"cx", 1.5}, {"cy", .5}, {"nearMeters", .05}, {"farMeters", 4.0},
      {"worldFromCamera", {{0., -1., 0., 0.}, {0., 0., 1., 0.}, {-1., 0., 0., 0.}, {5., 0., 2., 1.}}},
      {"positionMeters", {5.0, 0.0, 1.2}}, {"yawRadians", 0.0},
      {"linearMetersPerSecond", .55}, {"angularRadiansPerSecond", -.1},
      {"lidarRangesMeters", {nullptr, 1.25, 6.0}}, {"lidarAngleMinRadians", -.5},
      {"lidarAngleIncrementRadians", .5}, {"session", "session-01"}, {"robotId", "robot/base"},
      {"sourceNamespace", "doorway"}, {"contact", "door-leaf"},
      {"sceneSource", {{"layers", {{{"sha256", std::string(64, 'a')}, {"byteSize", 20}}}},
                       {"metersPerUnscaledRendererUnit", .001}}}};
}

void appendDepth(std::string& bytes, float depth) {
  const auto bits = std::bit_cast<std::uint32_t>(depth);
  for (unsigned shift = 0; shift < 32; shift += 8)
    bytes.push_back(static_cast<char>((bits >> shift) & 0xffu));
}

std::string cameraPayload(float middleDepth = .8f) {
  std::string result("\1\2\3\4\5\6\7\10\11", 9);
  appendDepth(result, std::numeric_limits<float>::quiet_NaN());
  appendDepth(result, middleDepth);
  appendDepth(result, 3.0f);
  return result;
}

class LiveRobotSensors : public testing::Test {
protected:
  fs::path path = fs::path(testing::TempDir()) /
      ("vsr-live-sensors-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".snapshot");

  ~LiveRobotSensors() override {
    std::error_code ignored;
    fs::remove(path, ignored);
  }

  void write(std::string_view bytes) {
    std::ofstream file(path, std::ios::binary);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) throw std::runtime_error("Could not write sensor test file");
  }

  void writeSnapshot(const Json& header) { write(header.dump() + '\n' + cameraPayload()); }
};

TEST_F(LiveRobotSensors, ReadsSynchronizedColorDepthPoseAndLidar) {
  writeSnapshot(cameraHeader());
  const auto frame = readLiveRobotSensorFrame(path);
  EXPECT_EQ(frame.sequence, 8u);
  EXPECT_EQ(frame.tick, 48u);
  EXPECT_EQ(frame.ticksPerSecond, 60u);
  EXPECT_EQ(frame.width, 3u);
  EXPECT_EQ(frame.height, 1u);
  EXPECT_EQ(frame.positionMeters, (std::array{5.0, 0.0, 1.2}));
  EXPECT_EQ(frame.worldFromCamera[3][2], 2.0);
  EXPECT_EQ(frame.contact, "door-leaf");
  EXPECT_EQ(frame.sceneSource.layers[0].digest, std::string(64, 'a'));
  EXPECT_EQ(frame.sceneSource.layers[0].byteSize, 20u);
  EXPECT_EQ(frame.sceneSource.metersPerUnscaledRendererUnit, .001);
  EXPECT_EQ(frame.rgbRgba, (std::vector<std::uint8_t>{1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 255}));
  ASSERT_EQ(frame.depthMeters.size(), 3u);
  EXPECT_TRUE(std::isnan(frame.depthMeters[0]));
  EXPECT_EQ(frame.depthMeters[1], .8f);
  EXPECT_EQ(frame.depthMeters[2], 3.f);
  ASSERT_EQ(frame.lidarRangesMeters.size(), 3u);
  EXPECT_TRUE(std::isnan(frame.lidarRangesMeters[0]));
  EXPECT_EQ(frame.lidarRangesMeters[1], 1.25);
}

TEST_F(LiveRobotSensors, RejectsShortExtraUnterminatedOrOversizedPayloads) {
  const auto header = cameraHeader().dump() + '\n';
  auto partial = cameraPayload();
  partial.pop_back();
  write(header + partial);
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
  write(header + cameraPayload() + ' ');
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
  write(header.substr(0, header.size() - 1));
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
  write(std::string(256 * 1024 + 1, ' ') + header + cameraPayload());
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
}

TEST_F(LiveRobotSensors, RejectsMismatchedDimensionsFingerprintsAndCalibration) {
  auto header = cameraHeader();
  header["width"] = 257;
  writeSnapshot(header);
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
  header = cameraHeader();
  header["sceneSource"]["layers"][0]["sha256"] = "invalid";
  writeSnapshot(header);
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
  header = cameraHeader();
  header["worldFromCamera"][0][1] = -2.;
  writeSnapshot(header);
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::invalid_argument);
  write(cameraHeader().dump() + '\n' + cameraPayload(5.0f));
  EXPECT_THROW(static_cast<void>(readLiveRobotSensorFrame(path)), std::runtime_error);
}

TEST_F(LiveRobotSensors, ColorizesMetricDepthAtSelectedDisplayRangeAndMarksMisses) {
  writeSnapshot(cameraHeader());
  const auto frame = readLiveRobotSensorFrame(path);
  const auto full = liveRobotDepthRgba(frame, 4.0f);
  const auto cropped = liveRobotDepthRgba(frame, 1.0f);
  ASSERT_EQ(full.size(), frame.depthMeters.size() * 4);
  ASSERT_EQ(cropped.size(), full.size());
  EXPECT_EQ((std::vector<std::uint8_t>(full.begin(), full.begin() + 4)),
            (std::vector<std::uint8_t>{29, 38, 53, 255}));
  EXPECT_EQ((std::vector<std::uint8_t>(cropped.begin() + 8, cropped.end())),
            (std::vector<std::uint8_t>{68, 1, 84, 255}));
  EXPECT_NE(full, cropped);
  EXPECT_EQ(liveRobotDepthRgba(frame, 0.0f), full);
}

TEST_F(LiveRobotSensors, RgbPreviewMasksMissesAndPreservesValidBlackReturns) {
  const auto header = cameraHeader().dump() + '\n';
  auto raw = cameraPayload();
  raw.replace(3, 3, 3, '\0');
  const auto missingDepth = raw.substr(9, 4);
  raw.replace(17, 4, missingDepth);
  write(header + raw);

  const auto frame = readLiveRobotSensorFrame(path);
  const auto preview = liveRobotRgbPreviewRgba(frame);
  ASSERT_EQ(preview.size(), 12u);
  EXPECT_EQ(frame.rgbRgba, (std::vector<std::uint8_t>{1, 2, 3, 255, 0, 0, 0, 255, 7, 8, 9, 255}));
  EXPECT_EQ(preview, (std::vector<std::uint8_t>{88, 96, 108, 255, 0, 0, 0, 255, 88, 96, 108, 255}));
}

} // namespace
