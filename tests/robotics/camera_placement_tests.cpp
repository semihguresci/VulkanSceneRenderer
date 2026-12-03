#include "Container/robotics/CameraPlacement.h"

#include <glm/gtc/quaternion.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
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

  CameraPlacementRecipe outdoorRecipe() const {
    return {.candidates = {camera()}, .targetInstanceIds = {8, 2},
            .outdoor = CameraPlacementOutdoor{
                .workspacePath = directory / "site" / "district.vsrfederation",
                .workspaceFingerprint = {std::string(64, 'a'), 818},
                .ground = {"ground-v1", {std::string(64, 'b'), 112}},
                .surface = CameraPlacementTerrainLayerRef{"surface-v2", {std::string(64, 'c'), 412}},
                .surfaceDate = "2024-02-29", .cameraBudget = 2}};
  }

  CameraPlacementRecipe bimRecipe() const {
    auto alternative = camera();
    alternative.name = "High-resolution lens";
    alternative.settings = fitCameraPlacementCalibration(alternative.settings, 128, 96);
    alternative.includedInLayout = false;
    return {.candidates = {camera(), alternative}, .targetInstanceIds = {8, 2},
            .bimLayout = CameraPlacementBimLayout{
                .sourcePath = directory / "site" / "inspection-room.IFC",
                .sourceFingerprint = {std::string(64, 'e'), 932},
                .cameraBudget = 2,
                .targets = {{8, 2.5, 120.0, 2, 0.6}, {2, 1.0, 60.0, 1, 0.9}}}};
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
  EXPECT_EQ(serialized.at("version"), 1);
  EXPECT_FALSE(serialized.contains("outdoor"));
  EXPECT_FALSE(serialized.contains("bimLayout"));
  EXPECT_FALSE(serialized.at("candidates").at(0).contains("includedInLayout"));
  EXPECT_TRUE(loaded.candidates.front().includedInLayout);
  EXPECT_EQ(serialized.at("labelPath"), "models/assembly labels.json");

  writeCameraPlacementSensorSpec(sensorPath, loaded.candidates[1]);
  const auto playback = loadSensorCameraPlayback(sensorPath);
  ASSERT_EQ(playback.frames.size(), 1u);
  EXPECT_EQ(playback.frames.front().worldFromCamera, second.frame.worldFromCamera);
  EXPECT_EQ(playback.settings.width, second.settings.width);
  EXPECT_EQ(playback.settings.height, second.settings.height);
  EXPECT_EQ(sensorCameraProjection(playback.settings), sensorCameraProjection(second.settings));
}

TEST_F(CameraPlacementFile, SavesAnExactOutdoorScenarioAndKeepsTheDatedDsmInGroundOnlyMode) {
  auto recipe = outdoorRecipe();
  recipe.candidates.front().frame.worldFromCamera[3] = {23.5, 65.0, 7.25, 1.0};
  writeCameraPlacementRecipe(recipePath, recipe);
  auto loaded = loadCameraPlacementRecipe(recipePath);
  ASSERT_TRUE(loaded.outdoor.has_value());
  EXPECT_EQ(loaded.outdoor, recipe.outdoor);
  EXPECT_FALSE(loaded.outdoor->includeSurface);
  EXPECT_TRUE(loaded.labelPath.empty());
  EXPECT_TRUE(loaded.labelSha256.empty());
  EXPECT_EQ(loaded.targetInstanceIds, (std::vector<uint32_t>{2, 8}));
  ASSERT_EQ(loaded.candidates.size(), 1u);
  EXPECT_EQ(loaded.candidates.front().frame.worldFromCamera, recipe.candidates.front().frame.worldFromCamera);
  EXPECT_EQ(sensorCameraProjection(loaded.candidates.front().settings),
            sensorCameraProjection(recipe.candidates.front().settings));

  std::ifstream input(recipePath, std::ios::binary);
  const auto serialized = Json::parse(input);
  EXPECT_EQ(serialized.at("version"), 2);
  EXPECT_FALSE(serialized.contains("labelPath"));
  EXPECT_FALSE(serialized.contains("bimLayout"));
  EXPECT_FALSE(serialized.at("candidates").at(0).contains("includedInLayout"));
  EXPECT_TRUE(loaded.candidates.front().includedInLayout);
  EXPECT_EQ(serialized.at("outdoor").at("workspace").at("path"), "site/district.vsrfederation");
  input.close();

  recipe.outdoor->includeSurface = true;
  writeCameraPlacementRecipe(recipePath, recipe);
  const auto relocated = directory.parent_path() / (directory.filename().string() + "-relocated");
  std::filesystem::rename(directory, relocated);
  directory = relocated;
  recipePath = directory / recipePath.filename();
  sensorPath = directory / sensorPath.filename();
  recipe.outdoor->workspacePath = directory / "site" / "district.vsrfederation";
  loaded = loadCameraPlacementRecipe(recipePath);
  EXPECT_EQ(loaded.outdoor, recipe.outdoor);
}

TEST_F(CameraPlacementFile, RejectsInconsistentOutdoorModesAndUnversionedLayerEvidence) {
  auto recipe = outdoorRecipe();
  recipe.outdoor->surfaceDate = "2025-02-29";
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.outdoor->surfaceDate = "2025";
  recipe.outdoor->surface->key = recipe.outdoor->ground.key;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.outdoor->surface.reset();
  recipe.outdoor->surfaceDate.clear();
  recipe.outdoor->includeSurface = true;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.outdoor->includeSurface = false;
  recipe.outdoor->ground.fingerprint.byteSize = 0;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.outdoor->ground.fingerprint.byteSize = 12;
  recipe.outdoor->cameraBudget = 0;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.outdoor->cameraBudget = 1;
  recipe.labelPath = directory / "labels.json";
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.labelPath.clear();

  writeCameraPlacementRecipe(recipePath, recipe);
  EXPECT_EQ(loadCameraPlacementRecipe(recipePath).outdoor, recipe.outdoor);
  std::ifstream input(recipePath, std::ios::binary);
  auto serialized = Json::parse(input);
  input.close();
  serialized["outdoor"]["cameraBudget"] = -1;
  std::ofstream(recipePath, std::ios::binary | std::ios::trunc) << serialized.dump();
  EXPECT_THROW((void)loadCameraPlacementRecipe(recipePath), std::invalid_argument);
}

TEST_F(CameraPlacementFile, KeepsTheReferencedWorkspaceWhenTheOutputAliasesIt) {
  auto recipe = outdoorRecipe();
  recipe.outdoor->workspacePath = directory / "original.vsrfederation";
  std::ofstream(recipe.outdoor->workspacePath, std::ios::binary) << "workspace witness";
  const auto fingerprint = util::FingerprintFileContent(recipe.outdoor->workspacePath);
  recipe.outdoor->workspaceFingerprint = fingerprint;
  EXPECT_THROW(writeCameraPlacementRecipe(recipe.outdoor->workspacePath, recipe), std::invalid_argument);
  EXPECT_EQ(util::FingerprintFileContent(recipe.outdoor->workspacePath), fingerprint);
  std::filesystem::remove(recipe.outdoor->workspacePath);
}

TEST_F(CameraPlacementFile, SavesWeightedIndoorLayoutAndRelocatesThePinnedIfcSource) {
  const auto recipe = bimRecipe();
  writeCameraPlacementRecipe(recipePath, recipe);
  std::ifstream input(recipePath, std::ios::binary);
  const auto document = Json::parse(input);
  input.close();
  EXPECT_EQ(document.at("version"), 3);
  EXPECT_TRUE(document.at("outdoor").is_null());
  EXPECT_EQ(document.at("bimLayout").at("source").at("path"), "site/inspection-room.IFC");
  EXPECT_EQ(document.at("targetInstanceIds"), Json::array({2, 8}));
  EXPECT_EQ(document.at("bimLayout").at("targets").at(1).at("weight"), 2.5);
  EXPECT_EQ(document.at("candidates").at(1).at("includedInLayout"), false);

  const auto relocated = directory.parent_path() / (directory.filename().string() + "-relocated");
  std::filesystem::rename(directory, relocated);
  directory = relocated;
  recipePath = directory / recipePath.filename();
  const auto loaded = loadCameraPlacementRecipe(recipePath);
  EXPECT_FALSE(loaded.outdoor);
  ASSERT_TRUE(loaded.bimLayout);
  EXPECT_EQ(loaded.bimLayout->sourcePath, directory / "site" / "inspection-room.IFC");
  EXPECT_EQ(loaded.bimLayout->sourceFingerprint, recipe.bimLayout->sourceFingerprint);
  EXPECT_EQ(loaded.bimLayout->cameraBudget, 2u);
  EXPECT_EQ(loaded.bimLayout->targets, (std::vector{recipe.bimLayout->targets[1], recipe.bimLayout->targets[0]}));
  ASSERT_EQ(loaded.candidates.size(), 2u);
  EXPECT_TRUE(loaded.candidates[0].includedInLayout);
  EXPECT_FALSE(loaded.candidates[1].includedInLayout);
  EXPECT_EQ(loaded.candidates[1].settings.width, 128u);
}

TEST_F(CameraPlacementFile, BimLayoutAndOutdoorScenarioMustPinTheSameWorkspaceAndBudget) {
  auto recipe = outdoorRecipe();
  recipe.bimLayout = bimRecipe().bimLayout;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->sourcePath = recipe.outdoor->workspacePath;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->sourceFingerprint = recipe.outdoor->workspaceFingerprint;
  recipe.bimLayout->cameraBudget = 1;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->cameraBudget = 2;
  writeCameraPlacementRecipe(recipePath, recipe);
  const auto loaded = loadCameraPlacementRecipe(recipePath);
  EXPECT_EQ(loaded.outdoor, recipe.outdoor);
  ASSERT_TRUE(loaded.bimLayout);
  EXPECT_EQ(loaded.bimLayout->sourcePath, loaded.outdoor->workspacePath);
}

TEST_F(CameraPlacementFile, RejectsInvalidOrMismatchedBimRequirementsAndProtectsTheSource) {
  auto recipe = bimRecipe();
  recipe.bimLayout->targets[1].instanceId = 8;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->targets[1].instanceId = 2;
  recipe.bimLayout->targets[1].weight = 0.0;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->targets[1].weight = 1.0;
  recipe.bimLayout->targets[1].minimumPixelsPerMetre = std::numeric_limits<double>::infinity();
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->targets[1].minimumPixelsPerMetre = 60.0;
  recipe.bimLayout->targets[1].requiredFraction = 1.01;
  EXPECT_THROW(writeCameraPlacementRecipe(recipePath, recipe), std::invalid_argument);
  recipe.bimLayout->targets[1].requiredFraction = 1.0;
  writeCameraPlacementRecipe(recipePath, recipe);
  std::ifstream input(recipePath, std::ios::binary);
  auto document = Json::parse(input);
  input.close();
  document["bimLayout"]["targets"][1]["requiredViews"] = 33;
  std::ofstream(recipePath, std::ios::binary | std::ios::trunc) << document.dump();
  EXPECT_THROW((void)loadCameraPlacementRecipe(recipePath), std::invalid_argument);
  document["bimLayout"]["targets"][1]["requiredViews"] = 2;
  document["candidates"][1]["includedInLayout"] = 0;
  std::ofstream(recipePath, std::ios::binary | std::ios::trunc) << document.dump();
  EXPECT_THROW((void)loadCameraPlacementRecipe(recipePath), std::invalid_argument);

  recipe.bimLayout->sourcePath = directory / "room.ifc";
  std::ofstream(recipe.bimLayout->sourcePath, std::ios::binary) << "IFC source witness";
  const auto fingerprint = util::FingerprintFileContent(recipe.bimLayout->sourcePath);
  recipe.bimLayout->sourceFingerprint = fingerprint;
  EXPECT_THROW(writeCameraPlacementRecipe(recipe.bimLayout->sourcePath, recipe), std::invalid_argument);
  EXPECT_EQ(util::FingerprintFileContent(recipe.bimLayout->sourcePath), fingerprint);
  std::filesystem::remove(recipe.bimLayout->sourcePath);
}

TEST(CameraPlacement, AcceptsKnownSurfaceDatePrecision) {
  EXPECT_TRUE(isCameraPlacementSurfaceDate("2024"));
  EXPECT_TRUE(isCameraPlacementSurfaceDate("2024-09"));
  EXPECT_TRUE(isCameraPlacementSurfaceDate("2000-02-29"));
  EXPECT_FALSE(isCameraPlacementSurfaceDate("1900-02-29"));
  EXPECT_FALSE(isCameraPlacementSurfaceDate("2024-04-31"));
  EXPECT_FALSE(isCameraPlacementSurfaceDate("2024-00"));
  EXPECT_FALSE(isCameraPlacementSurfaceDate("2024-9"));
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

TEST(CameraPlacement, OutdoorVisibilityUsesRecordedRaysAndConclusiveTerrainBeforeMissingData) {
  const auto candidate = camera();
  const auto& optics = candidate.settings;
  const auto target = plate(0, 0, 3.0);
  std::vector<uint32_t> ids(size_t(optics.width) * optics.height);
  std::vector<float> depths(ids.size());
  // Populate the measured centre samples of the model-only plate.
  for (uint32_t row = 0; row < optics.height; ++row) {
    for (uint32_t col = 0; col < optics.width; ++col) {
      const auto x = (col + 0.5 - optics.cx) * 3 / optics.fx;
      const auto y = (optics.cy - row - 0.5) * 3 / optics.fy;
      if (std::abs(x) < 0.6 && std::abs(y) < 0.5) {
        const auto i = size_t(row) * optics.width + col;
        ids[i] = 8;
        depths[i] = 3.0f;
      }
    }
  }
  const auto run = [&](const CameraPlacementTerrainQuery& query) {
    return analyzeOutdoorCameraTargetVisibility(candidate, target, depths, ids, 8, query);
  };
  const auto clear = run([](auto from, auto to) {
    EXPECT_EQ(from, glm::dvec3(0));
    EXPECT_LT(to.z, -2.999);
    return CameraPlacementTerrainRay{};
  });
  ASSERT_GT(clear.renderedVisiblePixels, 4u);
  EXPECT_EQ(clear.state, Visibility::Visible);
  EXPECT_EQ(clear.visiblePixels, clear.renderedVisiblePixels);

  const auto gap = run([](auto, auto) { return CameraPlacementTerrainRay{.missingElevation = true}; });
  EXPECT_EQ(gap.state, Visibility::Unknown);
  EXPECT_EQ(gap.visiblePixels, 0u);
  EXPECT_EQ(gap.missingElevationSamples, gap.projectedSamples);
  EXPECT_EQ(gap.renderedVisiblePixels, clear.renderedVisiblePixels);

  const auto ridge = run([](auto from, auto to) {
    return CameraPlacementTerrainRay{.obstruction = CameraCoverageObstruction{
        CameraCoverageObstructionKind::Ground, (from + to) * 0.5}, .missingElevation = true};
  });
  EXPECT_EQ(ridge.state, Visibility::Occluded);
  ASSERT_TRUE(ridge.obstruction);
  EXPECT_EQ(ridge.obstruction->kind, CameraCoverageObstructionKind::Ground);
  EXPECT_EQ(ridge.closerDepthSamples, ridge.projectedSamples);
  EXPECT_EQ(ridge.unresolvedSamples, 0u);

  const auto coincidentSurface = run([](auto, auto to) {
    return CameraPlacementTerrainRay{.obstruction = CameraCoverageObstruction{
        CameraCoverageObstructionKind::Surface, to}};
  });
  EXPECT_EQ(coincidentSurface.state, Visibility::Visible);
  EXPECT_FALSE(coincidentSurface.obstruction);
}

TEST(CameraPlacement, OutdoorModelDepthCanProveOcclusionWithoutTerrainCoverage) {
  const auto candidate = camera();
  const auto target = plate(0, 0, 3.0);
  const size_t count = size_t(candidate.settings.width) * candidate.settings.height;
  const std::vector<uint32_t> ids(count, 7);
  const std::vector<float> depth(count, 2.0f);
  const auto result = analyzeOutdoorCameraTargetVisibility(candidate, target, depth, ids, 8,
      [](auto, auto) { return CameraPlacementTerrainRay{.missingElevation = true}; });
  EXPECT_EQ(result.state, Visibility::Occluded);
  ASSERT_TRUE(result.obstruction);
  EXPECT_EQ(result.obstruction->kind, CameraCoverageObstructionKind::Model);
  EXPECT_DOUBLE_EQ(result.obstruction->worldMetres.z, -2.0);
  EXPECT_EQ(result.projectedSamples, result.closerDepthSamples);
  EXPECT_EQ(result.missingElevationSamples, 0u);
  EXPECT_THROW((void)analyzeOutdoorCameraTargetVisibility(candidate, target, depth, {}, 8,
      [](auto, auto) { return CameraPlacementTerrainRay{}; }), std::invalid_argument);
}

TEST(CameraPlacement, LayoutScoresVerifiedCoverageOnceAndBreaksTiesByInputOrder) {
  const std::array targets{CameraPlacementCoverageTarget{9, 3.0}, CameraPlacementCoverageTarget{12, 2.0},
                           CameraPlacementCoverageTarget{22, 2.0}, CameraPlacementCoverageTarget{41, 5.0}};
  const CameraTargetVisibilityResult visible{.state = Visibility::Visible};
  const CameraTargetVisibilityResult unknown{.state = Visibility::Unknown, .renderedVisiblePixels = 200};
  const CameraTargetVisibilityResult occluded{.state = Visibility::Occluded};
  const std::array evidence{
      visible, visible, unknown, unknown,
      visible, unknown, visible, unknown,
      occluded, visible, unknown, unknown};
  const auto layout = selectCameraPlacementLayout(targets, evidence, 3, 3);
  ASSERT_EQ(layout.steps.size(), 2u);
  EXPECT_EQ(layout.steps[0].candidateIndex, 0u);
  EXPECT_EQ(layout.steps[0].newlyCoveredTargetIds, (std::vector<uint32_t>{9, 12}));
  EXPECT_DOUBLE_EQ(layout.steps[0].gain, 5.0);
  EXPECT_EQ(layout.steps[1].candidateIndex, 1u);
  EXPECT_EQ(layout.steps[1].newlyCoveredTargetIds, (std::vector<uint32_t>{22}));
  EXPECT_DOUBLE_EQ(layout.steps[1].gain, 2.0);
  EXPECT_DOUBLE_EQ(layout.coveredWeight, 7.0);
  EXPECT_EQ(layout.uncoveredTargetIds, (std::vector<uint32_t>{41}));
  const auto oneCamera = selectCameraPlacementLayout(targets, evidence, 3, 1);
  EXPECT_DOUBLE_EQ(oneCamera.coveredWeight, 5.0);
  EXPECT_EQ(oneCamera.uncoveredTargetIds, (std::vector<uint32_t>{22, 41}));
  EXPECT_THROW((void)selectCameraPlacementLayout(targets, evidence, 3, 4), std::invalid_argument);
}

} // namespace
} // namespace container::robotics
