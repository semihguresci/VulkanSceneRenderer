#include "Container/robotics/PhotoRegistration.h"

#include <gtest/gtest.h>
#include <glm/geometric.hpp>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::robotics {
namespace {

SensorCameraSettings calibration() {
  return {.width = 6048, .height = 4032, .fx = 3610.25, .fy = 3531.5, .cx = 3191.625, .cy = 1931.75,
          .distortion = SensorCameraDistortion{.k1 = .16, .k2 = -.04, .p1 = .002, .p2 = -.003, .k3 = .01}};
}

glm::dmat4 knownCamera() {
  const auto rotation = glm::angleAxis(.45, glm::normalize(glm::dvec3(3.0, -4.0, 7.0)));
  auto camera = glm::mat4_cast(rotation);
  camera[3] = {64131.75, 314.125, -63317.5, 1.0};
  return camera;
}

// Render the ideal landmark points independently of the registration API.
// Camera coordinates here use +Y up, so pixel rows increase toward -Y.
glm::dvec2 referencePixel(const SensorCameraSettings& settings, glm::dvec3 point) {
  const double u = point.x / -point.z, v = point.y / point.z;
  const double radiusSquared = u * u + v * v;
  const auto distortion = settings.distortion.value_or(SensorCameraDistortion{});
  const double radial = 1.0 + distortion.k1 * radiusSquared + distortion.k2 * std::pow(radiusSquared, 2) +
      distortion.k3 * std::pow(radiusSquared, 3);
  const double x = u * radial + 2.0 * distortion.p1 * u * v + distortion.p2 * (3.0 * u * u + v * v);
  const double y = v * radial + 2.0 * distortion.p2 * u * v + distortion.p1 * (u * u + 3.0 * v * v);
  return {settings.cx + settings.fx * x, settings.cy + settings.fy * y};
}

const std::array<glm::dvec3, 10> kLandmarks{{
    {-1.35, -1.02, -4.1}, {.71, -.85, -3.2}, {1.38, .56, -4.7}, {-.82, .72, -3.6},
    {-1.55, .4, -5.7}, {.7, -.75, -5.9}, {.3, 1.35, -6.2}, {1.52, -.11, -7.6},
    {-.28, -.16, -3.1}, {-.75, .75, -5.3}}};

std::vector<PhotoRegistrationPoint> knownPairs(const SensorCameraSettings& settings, const glm::dmat4& camera) {
  std::vector<PhotoRegistrationPoint> result;
  for (size_t i = 0; i < kLandmarks.size(); ++i) {
    const auto point = kLandmarks[i];
    result.push_back({glm::dvec3(camera * glm::dvec4(point, 1.0)), referencePixel(settings, point), i >= 8});
  }
  return result;
}

void expectPose(const glm::dmat4& expected, const glm::dmat4& fitted) {
  EXPECT_LT(glm::length(glm::dvec3(expected[3] - fitted[3])), 1e-7);
  for (glm::length_t axis = 0; axis < 3; ++axis)
    EXPECT_LT(glm::length(glm::dvec3(expected[axis] - fitted[axis])), 1e-8);
  EXPECT_NO_THROW(validateSensorCameraFrame({.worldFromCamera = fitted}));
}

TEST(PhotoRegistrationTests, RecoversCameraAndReportsOnlyIndependentCheckError) {
  const auto settings = calibration();
  const auto camera = knownCamera();
  auto points = knownPairs(settings, camera);
  const auto baseline = solvePhotoRegistration(settings, points);
  expectPose(camera, baseline.projectFromCamera);
  EXPECT_EQ(baseline.inlierCount, 8u);
  EXPECT_LT(baseline.inlierRmsPixels, 1e-6);
  ASSERT_TRUE(baseline.checkRmsPixels);
  EXPECT_LT(*baseline.checkRmsPixels, 1e-6);
  EXPECT_FALSE(baseline.residuals[8].inlier);
  EXPECT_FALSE(baseline.residuals[9].inlier);

  points[8].imagePixel += glm::dvec2(2.0, -1.0);
  points[9].imagePixel += glm::dvec2(-1.0, 3.0);
  const auto withheld = solvePhotoRegistration(settings, points);
  EXPECT_EQ(withheld.projectFromCamera, baseline.projectFromCamera);
  ASSERT_TRUE(withheld.checkRmsPixels);
  EXPECT_NEAR(*withheld.checkRmsPixels, std::sqrt(7.5), 1e-6);
  EXPECT_NEAR(withheld.residuals[8].errorPixels, std::sqrt(5.0), 1e-6);
  EXPECT_NEAR(withheld.residuals[9].errorPixels, std::sqrt(10.0), 1e-6);
}

TEST(PhotoRegistrationTests, RejectsBadCorrespondenceAndFindsSamePoseOnRepeat) {
  const auto settings = calibration();
  const auto camera = knownCamera();
  auto points = knownPairs(settings, camera);
  points[3].imagePixel += glm::dvec2(87.0, -113.0);
  const auto fit = solvePhotoRegistration(settings, points);
  const auto repeated = solvePhotoRegistration(settings, points);
  expectPose(camera, fit.projectFromCamera);
  EXPECT_EQ(fit.projectFromCamera, repeated.projectFromCamera);
  ASSERT_EQ(fit.residuals.size(), points.size());
  EXPECT_EQ(fit.inlierCount, 7u);
  EXPECT_TRUE(fit.residuals[3].projectable);
  EXPECT_FALSE(fit.residuals[3].inlier);
  EXPECT_GT(fit.residuals[3].errorPixels, 100.0);
}

TEST(PhotoRegistrationTests, DistantBadModelPointCannotCollapseTheFitBaseline) {
  const auto settings = calibration();
  const auto camera = knownCamera();
  auto points = knownPairs(settings, camera);
  points[2].projectMetres += glm::dvec3(480000.0, -31200.0, 180000.0);
  const auto fit = solvePhotoRegistration(settings, points);
  expectPose(camera, fit.projectFromCamera);
  EXPECT_EQ(fit.inlierCount, 7u);
  EXPECT_FALSE(fit.residuals[2].inlier);
}

TEST(PhotoRegistrationTests, ReportsBehindCameraCheckWithoutInventingAnError) {
  const auto settings = calibration();
  const auto camera = knownCamera();
  auto points = knownPairs(settings, camera);
  points.back().projectMetres = glm::dvec3(camera * glm::dvec4(0.0, 0.0, 10.0, 1.0));
  const auto fit = solvePhotoRegistration(settings, points);
  expectPose(camera, fit.projectFromCamera);
  EXPECT_EQ(fit.inlierCount, 8u);
  EXPECT_FALSE(fit.residuals.back().projectable);
  EXPECT_FALSE(fit.residuals.back().inlier);
  EXPECT_DOUBLE_EQ(fit.residuals.back().errorPixels, 0.0);
  ASSERT_TRUE(fit.checkRmsPixels);
  EXPECT_LT(*fit.checkRmsPixels, 1e-6);
}

TEST(PhotoRegistrationTests, RejectsRepeatsCoplanarAndNearlyCoplanarLandmarks) {
  const auto settings = calibration();
  const auto camera = knownCamera();
  auto points = knownPairs(settings, camera);
  points[1].imagePixel = points[0].imagePixel;
  EXPECT_THROW((void)solvePhotoRegistration(settings, points), std::invalid_argument);

  points = knownPairs(settings, camera);
  points[1].projectMetres = points[0].projectMetres;
  EXPECT_THROW((void)solvePhotoRegistration(settings, points), std::invalid_argument);

  for (const double relief : {0.0, 1e-5}) {
    for (size_t i = 0; i < points.size(); ++i) {
      auto local = kLandmarks[i];
      local.z = -5.0 + relief * local.z;
      points[i].projectMetres = glm::dvec3(camera * glm::dvec4(local, 1.0));
      points[i].imagePixel = referencePixel(settings, local);
    }
    EXPECT_THROW((void)solvePhotoRegistration(settings, points), std::invalid_argument);
  }
}

TEST(PhotoRegistrationTests, RejectsInvalidCalibrationAndPixelsOutsideRecordedGrid) {
  auto settings = calibration();
  const auto points = knownPairs(settings, knownCamera());
  EXPECT_NO_THROW(validatePhotoRegistrationCalibration(settings));
  settings.width = 0;
  EXPECT_THROW((void)solvePhotoRegistration(settings, points), std::invalid_argument);
  settings = calibration();
  settings.fx = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW((void)solvePhotoRegistration(settings, points), std::invalid_argument);
  settings = calibration();
  EXPECT_THROW((void)solvePhotoRegistration(settings, points, 101.0), std::invalid_argument);
  auto badPixel = points;
  badPixel[4].imagePixel.x = settings.width;
  EXPECT_THROW((void)solvePhotoRegistration(settings, badPixel), std::invalid_argument);
  EXPECT_THROW((void)solvePhotoRegistration(settings, std::span(points).first(5)), std::invalid_argument);
}

TEST(PhotoRegistrationTests, BrownConradyGridRoundTripsAndSingularPointsAreRejected) {
  auto settings = calibration();
  for (const glm::dvec2 p : {glm::dvec2{502.5, 110.5}, {5175.5, 3012.5}, {3191.625, 1931.75}}) {
    const auto distorted = distortPhotoPixel(settings, p);
    ASSERT_TRUE(distorted);
    const auto undistorted = undistortPhotoPixel(settings, *distorted);
    ASSERT_TRUE(undistorted);
    EXPECT_LT(glm::length(*undistorted - p), 1e-6);
  }
  settings.distortion = SensorCameraDistortion{.k1 = -2.0};
  EXPECT_FALSE(distortPhotoPixel(settings, {settings.cx + settings.fx, settings.cy}));
}

} // namespace
} // namespace container::robotics
