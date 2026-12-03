#include "Container/robotics/SensorCamera.h"
#include "Container/robotics/StereoCorrespondence.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <stdexcept>

namespace {

using namespace container::robotics;
using enum StereoMatchStatus;

SensorCameraSettings calibration(uint32_t width = 9, uint32_t height = 1) {
  return {.width = width, .height = height, .fx = 8, .fy = 8, .cx = width / 2.0, .cy = height / 2.0,
          .nearMeters = .125, .farMeters = 16};
}

void expectPixel(const StereoDisparityPlane& plane, size_t index, StereoMatchStatus status, float disparity = 0) {
  ASSERT_LT(index, plane.status.size());
  ASSERT_LT(index, plane.disparityPixels.size());
  EXPECT_EQ(plane.status[index], uint32_t(status)) << "pixel " << index;
  if (status == Valid) EXPECT_NEAR(plane.disparityPixels[index], disparity, 2e-6) << "pixel " << index;
  else EXPECT_TRUE(std::isnan(plane.disparityPixels[index])) << "pixel " << index;
}

TEST(StereoCorrespondence, ParallelPlaneMatchesFocalLengthTimesBaselineOverAxialDepth) {
  const auto settings = calibration(5, 3);
  const std::vector<StereoSurfacePixel> surface(settings.width * settings.height, {2, 1});
  const auto result = computeStereoCorrespondence(settings, settings, .5, surface, surface);
  for (uint32_t row = 0; row < settings.height; ++row) {
    for (uint32_t column = 0; column < settings.width; ++column) {
      const auto index = size_t(row) * settings.width + column;
      expectPixel(result.left, index, column < 2 ? OutOfImage : Valid, 2);
      expectPixel(result.right, index, column >= 3 ? OutOfImage : Valid, -2);
    }
  }
}

TEST(StereoCorrespondence, DifferentHorizontalPrincipalPointsCanProduceValidZero) {
  const auto left = calibration(5);
  auto right = left;
  right.cx += 2;
  const std::vector<StereoSurfacePixel> surface(left.width, {2, 3});
  const auto result = computeStereoCorrespondence(left, right, .5, surface, surface);
  for (uint32_t column = 0; column < left.width; ++column) {
    expectPixel(result.left, column, Valid, 0);
    expectPixel(result.right, column, Valid, 0);
  }

  right.cx += .25;
  const auto signedResult = computeStereoCorrespondence(left, right, .5, surface, surface);
  expectPixel(signedResult.left, 2, Valid, -.25f);
  expectPixel(signedResult.right, 2, Valid, .25f);
}

TEST(StereoCorrespondence, ForegroundOccludesDifferentBackgroundPixelsInEachDirection) {
  const auto settings = calibration();
  std::vector<StereoSurfacePixel> left(settings.width, {4, 1}), right = left;
  // The foreground disparities are 2 pixels and the background disparities
  // are 1 pixel. The same blade covers different background rays in the two eyes.
  left[3] = left[4] = {2, 2};
  right[1] = right[2] = {2, 2};
  const auto result = computeStereoCorrespondence(settings, settings, .5, left, right);
  expectPixel(result.left, 2, Occluded);
  expectPixel(result.right, 3, Occluded);
  expectPixel(result.left, 3, Valid, 2);
  expectPixel(result.right, 2, Valid, -2);
  expectPixel(result.left, 1, Valid, 1);
  expectPixel(result.right, 4, Valid, -1);
}

TEST(StereoCorrespondence, SubpixelReprojectionMatchesAnIndependentlySampledSlopingPlane) {
  const auto settings = calibration();
  constexpr double baseline = .6;
  std::vector<StereoSurfacePixel> left, right;
  // Intersect each eye's physical ray with the world plane 0.1 X + Z = 3.
  const auto depthOnPlane = [&](double u, double eyeX) {
    const double rayX = (u - settings.cx) / settings.fx;
    return (3.0 - 0.1 * eyeX) / (1.0 + 0.1 * rayX);
  };
  for (uint32_t column = 0; column < settings.width; ++column) {
    left.push_back({float(depthOnPlane(column + .5, 0)), 1});
    right.push_back({float(depthOnPlane(column + .5, baseline)), 1});
  }
  const auto result = computeStereoCorrespondence(settings, settings, baseline, left, right);
  for (uint32_t column : {3u, 4u, 5u}) {
    const double u = column + .5;
    const auto worldX = [&](double z, double eyeX) {
      return eyeX + z * (u - settings.cx) / settings.fx;
    };
    const auto project = [&](double x, double z, double eyeX) {
      return settings.cx + settings.fx * (x - eyeX) / z;
    };
    const double leftZ = depthOnPlane(u, 0), rightZ = depthOnPlane(u, baseline);
    expectPixel(result.left, column, Valid, float(u - project(worldX(leftZ, 0), leftZ, baseline)));
    expectPixel(result.right, column, Valid, float(u - project(worldX(rightZ, baseline), rightZ, 0)));
  }
}

TEST(StereoCorrespondence, ClassifiesInvalidDepthAndUnresolvedOpposingEvidenceSeparately) {
  const auto settings = calibration(12);
  std::vector<StereoSurfacePixel> left(settings.width, {4, 1}), right = left;
  right[1].axialDepthMeters = 0;
  right[2].axialDepthMeters = 8;
  right[3].objectId = 99;
  right[4].objectId = 0; // A missing label is not missing depth.
  left[6].axialDepthMeters = 0;
  left[7].axialDepthMeters = -1;
  left[8].axialDepthMeters = std::numeric_limits<float>::quiet_NaN();
  left[9].axialDepthMeters = std::numeric_limits<float>::infinity();
  left[10].axialDepthMeters = .0625;
  left[11].axialDepthMeters = 32;
  const auto result = computeStereoCorrespondence(settings, settings, .5, left, right);
  expectPixel(result.left, 2, InvalidTargetDepth);
  expectPixel(result.left, 3, Unresolved);
  expectPixel(result.left, 4, Unresolved);
  expectPixel(result.left, 5, Valid, 1);
  for (size_t column = 6; column < left.size(); ++column)
    expectPixel(result.left, column, InvalidSourceDepth);

  // The far clipping plane itself survives and can be matched.
  const std::vector<StereoSurfacePixel> far(settings.width, {16, 3});
  const auto farResult = computeStereoCorrespondence(settings, settings, 2, far, far);
  expectPixel(farResult.left, 2, Valid, 1);
}

TEST(StereoCorrespondence, ImageFootprintAndDepthDiscontinuitiesUseDeterministicNearestTaps) {
  const auto settings = calibration(5);
  const std::vector<StereoSurfacePixel> left(settings.width, {2, 1});
  auto right = left;
  right[1] = {1, 1}; // Large depth jump despite the same occurrence ID.
  right[2] = {3, 5}; // Different occurrence across the next boundary.
  const auto result = computeStereoCorrespondence(settings, settings, .125, left, right);
  expectPixel(result.left, 0, Valid, .5f); // Projected x = 0 belongs to pixel 0.
  expectPixel(result.left, 1, Occluded);   // x = 1 ties toward the nearer depth at pixel 1.
  expectPixel(result.left, 2, Unresolved); // x = 2 chooses pixel 2 without blending.
  expectPixel(result.right, 4, OutOfImage); // Projected x = width is outside.
}

TEST(StereoCorrespondence, RejectsInconsistentRigCalibrationAndDepthGridSizes) {
  const auto settings = calibration();
  const std::vector<StereoSurfacePixel> surface(settings.width, {2, 1});
  const auto verify = [&](const SensorCameraSettings& other, double baseline) {
    EXPECT_THROW((void)computeStereoCorrespondence(settings, other, baseline, surface, surface), std::invalid_argument);
  };
  auto other = settings;
  ++other.width;
  verify(other, .5);
  other = settings;
  other.cy += .1;
  verify(other, .5);
  other = settings;
  other.fx += 1;
  verify(other, .5);
  other = settings;
  other.farMeters += 1;
  verify(other, .5);
  other = settings;
  other.distortion = SensorCameraDistortion{.k1 = .1};
  verify(other, .5);
  for (double baseline : {0.0, -.5, std::numeric_limits<double>::infinity()}) verify(settings, baseline);
  EXPECT_THROW((void)computeStereoCorrespondence(settings, settings, .5, surface, {}), std::invalid_argument);
}

} // namespace
