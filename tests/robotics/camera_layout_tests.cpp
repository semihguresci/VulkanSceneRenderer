#include "Container/robotics/CameraLayout.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <stdexcept>

namespace container::robotics {
namespace {

using State = CameraLayoutSampleState;
using Triangle = std::array<glm::dvec3, 3>;

CameraPlacementCandidate cameraAt(double x) {
  CameraPlacementCandidate camera{
      .name = "Mount", .settings = {.width = 16, .height = 12, .fx = 8, .fy = 8, .cx = 8, .cy = 6,
                                   .nearMeters = 0.1, .farMeters = 10}};
  camera.frame.worldFromCamera[3].x = x;
  return camera;
}

TEST(CameraLayout, SamplesTargetAreaInsteadOfGivingEachTriangleEqualWeight) {
  const std::array triangles{
      Triangle{{{0, 0, -2}, {2, 0, -2}, {0, 1, -2}}},
      Triangle{{{3, 0, -2}, {9, 0, -2}, {3, 1, -2}}},
      Triangle{{{0, 0, -2}, {0, 0, -2}, {0, 0, -2}}}};
  const auto samples = sampleCameraLayoutSurface(triangles);
  const auto repeated = sampleCameraLayoutSurface(triangles);
  ASSERT_EQ(samples.size(), kCameraLayoutSamplesPerTarget);
  ASSERT_EQ(repeated.size(), samples.size());
  EXPECT_EQ(std::ranges::count_if(samples, [](const auto& sample) { return sample.position.x < 2; }), 16);
  for (size_t index = 0; index < samples.size(); ++index) {
    EXPECT_EQ(repeated[index].position, samples[index].position);
    EXPECT_EQ(samples[index].unitNormal, glm::dvec3(0, 0, 1));
    EXPECT_EQ(samples[index].position.z, -2);
  }
  auto invalid = triangles;
  invalid[0][0].x = std::numeric_limits<double>::quiet_NaN();
  EXPECT_TRUE(sampleCameraLayoutSurface(invalid).empty());
}

TEST(CameraLayout, UsesAuthoredResolutionAndDepthOnTheSamplePlaneAtThePixelCentre) {
  const auto camera = cameraAt(0);
  const auto authored = fitCameraPlacementCalibration(camera.settings, 160, 120);
  const std::array samples{CameraLayoutSurfaceSample{{0.01, 0.09, -2}, glm::normalize(glm::dvec3(1, 0, 1))}};
  const float centreDepth = 1.99f / (1.0f - 0.0625f);
  std::vector<float> depth(16 * 12);
  std::vector<uint32_t> ids(depth.size());
  const size_t centre = 5 * 16 + 8;
  depth[centre] = centreDepth;
  ids[centre] = 12;

  const auto covered = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 22.0);
  EXPECT_EQ(covered.samples, (std::vector{State::Covered}));
  EXPECT_EQ(covered.predictedVisible, 1u);
  EXPECT_EQ(covered.renderedVisible, 1u);
  EXPECT_EQ(covered.disagreements, 0u);

  const auto density = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 34.0);
  EXPECT_EQ(density.samples, (std::vector{State::LowDensity}));
  EXPECT_EQ(evaluateCameraLayoutSurface(camera, camera.settings, samples, depth, ids, 12, 22.0).samples,
            (std::vector{State::LowDensity}));

  ids[centre] = 4;
  const auto disagreement = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 22.0);
  EXPECT_EQ(disagreement.samples, (std::vector{State::Disagrees}));
  EXPECT_EQ(disagreement.predictedVisible, 1u);
  EXPECT_EQ(disagreement.renderedVisible, 0u);
  EXPECT_EQ(disagreement.disagreements, 1u);

  // An ID match alone cannot credit the back face hidden by the same element.
  ids[centre] = 12;
  depth[centre] = 1.0f;
  const auto occluded = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 22.0);
  EXPECT_EQ(occluded.samples, (std::vector{State::Occluded}));
  EXPECT_EQ(occluded.predictedVisible, 0u);
  EXPECT_EQ(occluded.renderedVisible, 0u);

  depth[centre] = centreDepth;
  const auto missing = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 22.0,
      [](glm::dvec3, glm::dvec3) { return CameraPlacementTerrainRay{.missingElevation = true}; });
  EXPECT_EQ(missing.samples, (std::vector{State::Unknown}));
  const auto terrain = evaluateCameraLayoutSurface(camera, authored, samples, depth, ids, 12, 22.0,
      [](glm::dvec3 from, glm::dvec3 to) {
        return CameraPlacementTerrainRay{
            .obstruction = CameraCoverageObstruction{CameraCoverageObstructionKind::Ground, (from + to) / 2.0},
            .missingElevation = true};
      });
  EXPECT_EQ(terrain.samples, (std::vector{State::Occluded}));
}

TEST(CameraLayout, RanksAnOccludedRoomAgainstAllFeasibleCameraPairs) {
  const std::array targets{
      CameraLayoutTarget{{.instanceId = 10, .weight = 3, .requiredViews = 2, .requiredFraction = 0.5}, 4},
      CameraLayoutTarget{{.instanceId = 20, .weight = 2}, 2}};
  const std::array cameras{cameraAt(0), cameraAt(1), cameraAt(2)};
  const std::array evidence{
      CameraLayoutCameraEvidence{{State::Covered, State::Covered, State::Occluded, State::Unknown}},
      CameraLayoutCameraEvidence{{State::Covered, State::Occluded}},
      CameraLayoutCameraEvidence{{State::Covered, State::Covered, State::Covered, State::Covered}},
      CameraLayoutCameraEvidence{{State::Occluded, State::Covered}},
      CameraLayoutCameraEvidence{{State::Covered, State::Occluded, State::Covered, State::Occluded}},
      CameraLayoutCameraEvidence{{State::Covered, State::Covered}}};

  const auto result = selectCameraLayout(targets, evidence, cameras, 2);
  double exhaustive = 0.0;
  for (size_t left = 0; left < cameras.size(); ++left)
    for (size_t right = left + 1; right < cameras.size(); ++right)
      exhaustive = std::max(exhaustive, scoreCameraLayout(targets, evidence, cameras, std::array{left, right}));
  ASSERT_EQ(result.steps.size(), 2u);
  EXPECT_EQ(result.steps[0].candidateIndex, 2u);
  EXPECT_DOUBLE_EQ(result.steps[0].gain, 2.75);
  EXPECT_EQ(result.steps[1].candidateIndex, 1u);
  EXPECT_DOUBLE_EQ(result.steps[1].gain, 1.50);
  EXPECT_DOUBLE_EQ(result.score, exhaustive);
  ASSERT_EQ(result.targets.size(), 2u);
  EXPECT_EQ(result.targets[0].verifiedViews, (std::vector<uint8_t>{2, 1, 2, 1}));
  EXPECT_EQ(result.targets[0].metSamples, 2u);
  EXPECT_EQ(result.targets[0].blindSamples, 2u);
  EXPECT_EQ(result.targets[1].metSamples, 2u);
}

TEST(CameraLayout, RaycastVisibilityRequiresMatchingTargetAndSampleDepth) {
  const auto camera = cameraAt(0);
  const std::array samples{CameraLayoutSurfaceSample{{0.01, 0.09, -2}, glm::normalize(glm::dvec3(1, 0, 1))}};
  const double centreDepth = 1.99 / (1.0 - 0.0625);
  const auto hit = [&](double depth, const char* id) {
    return [&, depth, id](glm::dvec3 from, glm::dvec3 along) -> std::optional<LidarHit> {
      EXPECT_NEAR(from.z, -0.1, 1e-12);
      EXPECT_NEAR(along.z, -9.9, 1e-12);
      return LidarHit{(-depth - from.z) / along.z, id};
    };
  };
  const auto clear = evaluateCameraLayoutRaycastSurface(camera, samples, "panel", 2.2, hit(centreDepth, "panel"));
  EXPECT_EQ(clear.samples, (std::vector{State::Covered}));
  EXPECT_EQ(clear.predictedVisible, 1u);
  EXPECT_EQ(clear.renderedVisible, 0u);
  EXPECT_EQ(evaluateCameraLayoutRaycastSurface(camera, samples, "panel", 2.2, hit(1.0, "wall")).samples,
            (std::vector{State::Occluded}));
  EXPECT_EQ(evaluateCameraLayoutRaycastSurface(camera, samples, "panel", 2.2, hit(1.0, "panel")).samples,
            (std::vector{State::Occluded}));
  EXPECT_EQ(evaluateCameraLayoutRaycastSurface(camera, samples, "panel", 2.2, hit(centreDepth, "wall")).samples,
            (std::vector{State::Unknown}));
  EXPECT_EQ(evaluateCameraLayoutRaycastSurface(camera, samples, "panel", 3.4, hit(centreDepth, "panel")).samples,
            (std::vector{State::LowDensity}));
}

TEST(CameraLayout, CoLocatedLensesCannotSatisfyRedundancyAndUnknownsAreReported) {
  const std::array targets{CameraLayoutTarget{{.instanceId = 10, .weight = 4, .requiredViews = 2}, 2}};
  std::array cameras{cameraAt(0), cameraAt(0.0005), cameraAt(1), cameraAt(2)};
  cameras.back().includedInLayout = false;
  const std::array evidence{
      CameraLayoutCameraEvidence{{State::Covered, State::Covered}},
      CameraLayoutCameraEvidence{{State::Covered, State::Covered}},
      CameraLayoutCameraEvidence{{State::Unknown, State::Covered}},
      CameraLayoutCameraEvidence{}};
  const auto result = selectCameraLayout(targets, evidence, cameras, 4);
  ASSERT_EQ(result.steps.size(), 2u);
  EXPECT_EQ(result.steps[0].candidateIndex, 0u);
  EXPECT_EQ(result.steps[1].candidateIndex, 2u);
  EXPECT_DOUBLE_EQ(result.score, 3.0);
  ASSERT_EQ(result.targets.size(), 1u);
  EXPECT_EQ(result.targets[0].metSamples, 1u);
  EXPECT_EQ(result.targets[0].unknownSamples, 1u);
  EXPECT_EQ(result.targets[0].blindSamples, 0u);
  EXPECT_THROW((void)scoreCameraLayout(targets, evidence, cameras, std::array<size_t, 2>{0, 1}),
               std::invalid_argument);
  EXPECT_THROW((void)scoreCameraLayout(targets, evidence, cameras, std::array<size_t, 1>{3}),
               std::invalid_argument);
}

TEST(CameraLayout, LargerScenarioImprovesOnEqualCameraUniformPlacement) {
  constexpr size_t cameraCount = 24;
  constexpr size_t targetCount = 48;
  constexpr size_t budget = 4;
  std::vector<CameraPlacementCandidate> cameras;
  std::vector<CameraLayoutTarget> targets;
  std::vector<CameraLayoutCameraEvidence> evidence;
  for (uint32_t item = 0; item < targetCount; ++item)
    targets.push_back({{.instanceId = item + 1, .weight = double(item % 4 + 1)}, kCameraLayoutSamplesPerTarget});
  for (size_t camera = 0; camera < cameraCount; ++camera) {
    cameras.push_back(cameraAt(double(camera)));
    for (size_t target = 0; target < targetCount; ++target) {
      auto& samples = evidence.emplace_back().samples;
      const auto bay = target / (targetCount / budget);
      for (size_t sample = 0; sample < kCameraLayoutSamplesPerTarget; ++sample) {
        const bool sameBay = camera / (cameraCount / budget) == bay;
        const bool visible = sameBay && sample < 16 + 8 * (camera % (cameraCount / budget));
        samples.push_back(visible ? State::Covered : State::Occluded);
      }
    }
  }

  const auto start = std::chrono::steady_clock::now();
  const auto optimized = selectCameraLayout(targets, evidence, cameras, budget);
  const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
  const std::array<size_t, budget> uniform{0, 6, 12, 18};
  const auto uniformScore = scoreCameraLayout(targets, evidence, cameras, uniform);
  ASSERT_EQ(optimized.steps.size(), budget);
  EXPECT_DOUBLE_EQ(optimized.score, 105);
  EXPECT_DOUBLE_EQ(uniformScore, 30);
  RecordProperty("selection_ms", std::to_string(elapsed.count()));
  RecordProperty("uniform_score", std::to_string(uniformScore));
  RecordProperty("optimized_score", std::to_string(optimized.score));
}

} // namespace
} // namespace container::robotics
