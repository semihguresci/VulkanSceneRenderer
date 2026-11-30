#include "Container/robotics/CameraPlacement.h"

#include <glm/gtc/quaternion.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace container::robotics {
namespace {

using Triangle = std::array<glm::dvec3, 3>;
using Visibility = CameraTargetVisibility;
using Json = nlohmann::json;

CameraPlacementCandidate camera() {
  return {.name = "Camera A",
          .settings = {.width = 16, .height = 12, .fx = 11, .fy = 9, .cx = 6.0, .cy = 7.5,
                       .nearMeters = 0.2, .farMeters = 8}};
}

std::array<Triangle, 2> plate(double x, double y, double depth, double halfWidth = 0.6, double halfHeight = 0.5) {
  const glm::dvec3 a{x - halfWidth, y - halfHeight, -depth};
  const glm::dvec3 b{x + halfWidth, y - halfHeight, -depth};
  const glm::dvec3 c{x + halfWidth, y + halfHeight, -depth};
  const glm::dvec3 d{x - halfWidth, y + halfHeight, -depth};
  return {Triangle{a, b, c}, Triangle{a, c, d}};
}

class CameraPlacementFile : public testing::Test {
protected:
  void SetUp() override {
    const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
    directory = std::filesystem::temp_directory_path() / ("camera-placement-" + std::to_string(token));
    if (!std::filesystem::create_directory(directory)) {
      directory.clear();
      FAIL() << "Could not create a private test directory";
    }
    recipePath = directory / "placement.json";
    sensorPath = directory / "sensor.json";
  }

  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove(recipePath, ignored);
    std::filesystem::remove(sensorPath, ignored);
    std::filesystem::remove(directory, ignored);
  }

  std::filesystem::path directory;
  std::filesystem::path recipePath;
  std::filesystem::path sensorPath;
};

TEST_F(CameraPlacementFile, SavesLabelReferenceExactPosesAndCaptureCalibration) {
  auto second = camera();
  second.name = "Camera B";
  second.settings = fitCameraPlacementCalibration(second.settings, 24, 18);
  second.frame.worldFromCamera = glm::mat4_cast(glm::angleAxis(0.431, glm::dvec3(0, 1, 0)));
  second.frame.worldFromCamera[3] = {-8.25, 1.25, 77.75, 1.0};
  const CameraPlacementRecipe recipe{
      .labelPath = directory / "models" / "assembly labels.json",
      .labelSha256 = std::string(64, 'f'),
      .candidates = {camera(), second},
      .targetInstanceIds = {0xFFFFFFFFu, 42}};
  writeCameraPlacementRecipe(recipePath, recipe);
  const auto loaded = loadCameraPlacementRecipe(recipePath);
  EXPECT_EQ(loaded.labelPath, recipe.labelPath);
  EXPECT_EQ(loaded.labelSha256, recipe.labelSha256);
  const std::vector<uint32_t> sortedTargets{42, 0xFFFFFFFFu};
  EXPECT_EQ(loaded.targetInstanceIds, sortedTargets);
  ASSERT_EQ(loaded.candidates.size(), 2u);
  EXPECT_EQ(loaded.candidates[1].name, second.name);
  EXPECT_EQ(loaded.candidates[1].frame.worldFromCamera, second.frame.worldFromCamera);
  EXPECT_EQ(sensorCameraProjection(loaded.candidates[1].settings), sensorCameraProjection(second.settings));

  std::ifstream input(recipePath, std::ios::binary);
  const auto serialized = Json::parse(input);
  EXPECT_EQ(serialized.at("labelPath"), "models/assembly labels.json");

  writeCameraPlacementSensorSpec(sensorPath, loaded.candidates[1]);
  const auto playback = loadSensorCameraPlayback(sensorPath);
  ASSERT_EQ(playback.frames.size(), 1u);
  EXPECT_EQ(playback.frames.front().worldFromCamera, second.frame.worldFromCamera);
  EXPECT_EQ(playback.settings.width, second.settings.width);
  EXPECT_EQ(playback.settings.height, second.settings.height);
  EXPECT_EQ(sensorCameraProjection(playback.settings), sensorCameraProjection(second.settings));
}

TEST_F(CameraPlacementFile, RejectsInvalidIdsAndConflictingStaticPoseFields) {
  CameraPlacementRecipe recipe{
      .labelPath = directory / "labels.json", .labelSha256 = std::string(64, 'c'),
      .candidates = {camera()}, .targetInstanceIds = {1, 1}};
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.targetInstanceIds = {0};
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.targetInstanceIds = {1};
  recipe.labelSha256 = "not-a-digest";
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);

  writeCameraPlacementSensorSpec(sensorPath, camera());
  std::ifstream input(sensorPath, std::ios::binary);
  auto spec = Json::parse(input);
  spec["baseFromCamera"] = Json::object();
  EXPECT_THROW((void)parseSensorCameraPlayback(spec.dump()), std::invalid_argument);
  spec.erase("baseFromCamera");
  spec["worldFromCamera"][1][1] = 2.0;
  EXPECT_THROW((void)parseSensorCameraPlayback(spec.dump()), std::invalid_argument);
}

TEST(CameraPlacement, FitsOffCentreCalibrationWithoutChangingImageRays) {
  const auto settings = camera().settings;
  const auto fitted = fitCameraPlacementCalibration(settings, 32, 6);
  EXPECT_EQ(fitted.width, 32u);
  EXPECT_EQ(fitted.height, 6u);
  EXPECT_DOUBLE_EQ(fitted.cx, settings.cx * 2);
  EXPECT_DOUBLE_EQ(fitted.cy, settings.cy * 0.5);
  EXPECT_EQ(sensorCameraProjection(fitted), sensorCameraProjection(settings));
}

TEST(CameraPlacement, UsesLabelCountAsDirectVisibleEvidence) {
  const auto analysis = analyzeCameraTargetVisibility(camera(), {}, {}, 45);
  EXPECT_EQ(analysis.state, Visibility::Visible);
  EXPECT_EQ(analysis.visiblePixels, 45u);
}

TEST(CameraPlacement, DistinguishesOcclusionDepthTieAndNoSample) {
  const auto candidate = camera();
  const auto target = plate(0, 0, 3.0);
  std::vector<float> depth(size_t(candidate.settings.width) * candidate.settings.height, 2.0f);
  const auto blocked = analyzeCameraTargetVisibility(candidate, target, depth, 0);
  EXPECT_EQ(blocked.state, Visibility::Occluded);
  EXPECT_GE(blocked.projectedSamples, 4u);
  EXPECT_EQ(blocked.projectedSamples, blocked.closerDepthSamples);
  EXPECT_EQ(blocked.unresolvedSamples, 0u);

  depth[7 * candidate.settings.width + 6] = 3.0f;
  const auto tie = analyzeCameraTargetVisibility(candidate, target, depth, 0);
  EXPECT_EQ(tie.state, Visibility::Ambiguous);
  EXPECT_EQ(tie.unresolvedSamples, 1u);

  depth[7 * candidate.settings.width + 6] = 0.0f;
  const auto noDepth = analyzeCameraTargetVisibility(candidate, target, depth, 0);
  EXPECT_EQ(noDepth.state, Visibility::Ambiguous);
  EXPECT_EQ(noDepth.unresolvedSamples, 1u);

  const auto missingRaster = analyzeCameraTargetVisibility(candidate, target, {}, 0);
  EXPECT_EQ(missingRaster.state, Visibility::Ambiguous);
}

TEST(CameraPlacement, SeparatesRangeFrameAndSubpixelRejection) {
  const auto candidate = camera();
  const std::vector<float> depth(size_t(candidate.settings.width) * candidate.settings.height, 1.0f);
  EXPECT_EQ(analyzeCameraTargetVisibility(candidate, plate(0, 0, 10), depth, 0).state, Visibility::OutsideRange);
  EXPECT_EQ(analyzeCameraTargetVisibility(candidate, plate(0, 0, -1), depth, 0).state, Visibility::OutsideRange);
  EXPECT_EQ(analyzeCameraTargetVisibility(candidate, plate(15, 0, 5), depth, 0).state, Visibility::OutOfFrame);
  EXPECT_EQ(analyzeCameraTargetVisibility(candidate, plate(0, -15, 5), {}, 0).state, Visibility::OutOfFrame);

  const auto tiny = analyzeCameraTargetVisibility(candidate, plate(0, 0, 5, 0.001, 0.001), depth, 0);
  EXPECT_EQ(tiny.state, Visibility::Ambiguous);
  EXPECT_EQ(tiny.projectedSamples, 0u);
  const auto farEdge = analyzeCameraTargetVisibility(candidate, plate(0, 0, 8.000005, 2, 2), depth, 0);
  EXPECT_EQ(farEdge.state, Visibility::Ambiguous);
}

TEST(CameraPlacement, UsesClosestTargetTriangleForLayeredPixelEvidence) {
  const auto candidate = camera();
  const auto back = plate(0, 0, 3.5, 1.0, 1.0);
  const auto front = plate(0, 0, 2.0, 0.2, 0.2);
  const std::array layered{back[0], back[1], front[0], front[1]};
  const std::vector<float> depth(size_t(candidate.settings.width) * candidate.settings.height, 2.5f);
  EXPECT_EQ(analyzeCameraTargetVisibility(candidate, back, depth, 0).state, Visibility::Occluded);
  const auto result = analyzeCameraTargetVisibility(candidate, layered, depth, 0);
  EXPECT_EQ(result.state, Visibility::Ambiguous);
  EXPECT_GT(result.closerDepthSamples, 0u);
  EXPECT_GT(result.unresolvedSamples, 0u);
}

} // namespace
} // namespace container::robotics
