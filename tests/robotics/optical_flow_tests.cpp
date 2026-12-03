#include "Container/robotics/OpticalFlow.h"
#include "Container/robotics/SensorCamera.h"

#include <glm/gtc/matrix_transform.hpp>
#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace {

using namespace container::robotics;
using enum OpticalFlowStatus;

SensorCameraSettings calibration(uint32_t width = 8, uint32_t height = 1) {
  return {.width = width, .height = height, .fx = 8, .fy = 8, .cx = width / 2.0, .cy = height / 2.0,
          .nearMeters = 0.125, .farMeters = 16.0};
}

constexpr SensorCameraFrame early{.tick = 2, .seconds = 0.1, .sampleIndex = 0};
constexpr SensorCameraFrame later{.tick = 9, .seconds = 0.45, .sampleIndex = 1};

void check(const OpticalFlowPlane& plane, size_t index, OpticalFlowStatus status, double u = 0, double v = 0,
           double tolerance = 0.0) {
  ASSERT_LT(index, plane.status.size());
  ASSERT_LT(index, plane.uPixels.size());
  ASSERT_LT(index, plane.vPixels.size());
  EXPECT_EQ(plane.status[index], uint32_t(status)) << "pixel " << index;
  if (status == Valid) {
    EXPECT_NEAR(plane.uPixels[index], u, tolerance) << "pixel " << index;
    EXPECT_NEAR(plane.vPixels[index], v, tolerance) << "pixel " << index;
  } else {
    EXPECT_TRUE(std::isnan(plane.uPixels[index])) << "pixel " << index;
    EXPECT_TRUE(std::isnan(plane.vPixels[index])) << "pixel " << index;
  }
}

TEST(OpticalFlow, KeepsValidZeroAndDistinguishesUnavailableSourceAndDestinationEvidence) {
  const auto camera = calibration(10);
  std::vector<OpticalFlowSurfacePixel> a(camera.width, {4, 1}), b = a;
  a[1] = {};
  a[2] = {0, 1};
  a[3] = {std::numeric_limits<float>::quiet_NaN(), 1};
  a[4] = {4, 0};
  b[5] = {};
  b[6] = {8, 1};
  b[7] = {4, 2};
  b[8] = {2, 1};
  b[9] = {4, 0};
  const auto result = computeOpticalFlow(camera, {early, a, {}}, {later, b, {}});
  check(result.forward, 0, Valid);
  check(result.backward, 0, Valid);
  check(result.forward, 1, Background);
  check(result.forward, 2, InvalidSourceDepth);
  check(result.forward, 3, InvalidSourceDepth);
  check(result.forward, 4, Unresolved);
  check(result.forward, 5, MissingDestinationDepth);
  check(result.backward, 5, Background);
  check(result.forward, 6, Unresolved);
  check(result.backward, 6, Occluded);
  check(result.forward, 7, Unresolved);
  check(result.forward, 8, Occluded);
  check(result.forward, 9, Unresolved);
}

TEST(OpticalFlow, TranslatedPlaneHasAnalyticFlowAndExactRoundTripAcrossMultipleTicks) {
  const auto camera = calibration(8, 6);
  const std::vector<OpticalFlowSurfacePixel> plane(size_t(camera.width) * camera.height, {2, 3});
  const std::array start{OpticalFlowRigidPose{3, glm::translate(glm::dmat4(1), glm::dvec3(.25, -.25, 0))}};
  const std::array end{OpticalFlowRigidPose{3, glm::translate(glm::dmat4(1), glm::dvec3(.75, 0, 0))}};
  const auto result = computeOpticalFlow(camera, {early, plane, start}, {later, plane, end});
  for (uint32_t y = 0; y < camera.height; ++y) {
    for (uint32_t x = 0; x < camera.width; ++x) {
      const auto i = size_t(y) * camera.width + x;
      if (x + 2 < camera.width && y > 0) {
        check(result.forward, i, Valid, 2, -1);
        const auto j = size_t(y - 1) * camera.width + x + 2;
        check(result.backward, j, Valid, -2, 1);
        EXPECT_EQ(x + result.forward.uPixels[i] + result.backward.uPixels[j], x);
        EXPECT_EQ(y + result.forward.vPixels[i] + result.backward.vPixels[j], y);
      } else {
        check(result.forward, i, OutOfView);
      }
      if (x < 2 || y + 1 == camera.height) check(result.backward, i, OutOfView);
    }
  }
}

// Independently intersect each physical camera ray with the transformed plane.
// The affine transformation maps the authored plane Z=-3 to the world.
std::vector<OpticalFlowSurfacePixel> observePlane(const SensorCameraSettings& camera, const glm::dmat4& worldFromCamera,
                                                  const glm::dmat4& worldFromAuthored) {
  const glm::dvec3 position(worldFromCamera[3]);
  const glm::dvec3 planeNormal(worldFromAuthored[2]);
  const glm::dvec3 pointOnPlane = glm::dvec3(worldFromAuthored[3]) - planeNormal * 3.0;
  std::vector<OpticalFlowSurfacePixel> surfaces;
  surfaces.reserve(size_t(camera.width) * camera.height);
  for (uint32_t row = 0; row < camera.height; ++row) {
    for (uint32_t column = 0; column < camera.width; ++column) {
      const glm::dvec3 ray = glm::dvec3(worldFromCamera[0]) * ((column + .5 - camera.cx) / camera.fx)
                          + glm::dvec3(worldFromCamera[1]) * ((camera.cy - row - .5) / camera.fy)
                          - glm::dvec3(worldFromCamera[2]);
      const double depth = glm::dot(planeNormal, pointOnPlane - position) / glm::dot(planeNormal, ray);
      surfaces.push_back({float(depth), 7});
    }
  }
  return surfaces;
}

glm::dvec2 planeReprojection(const SensorCameraSettings& camera, const glm::dmat4& sourceCamera,
                             const glm::dmat4& targetCamera, const glm::dmat4& startPlane,
                             const glm::dmat4& endPlane, glm::dvec2 source, double srcDepth) {
  const glm::dvec3 relativeToAuthoredOrigin = glm::dvec3(sourceCamera[3]) - glm::dvec3(startPlane[3])
      + glm::dvec3(sourceCamera[0]) * (srcDepth * (source.x - camera.cx) / camera.fx)
      + glm::dvec3(sourceCamera[1]) * (srcDepth * (camera.cy - source.y) / camera.fy)
      - glm::dvec3(sourceCamera[2]) * srcDepth;
  const glm::dvec3 targetRay = glm::dvec3(endPlane[3]) - glm::dvec3(targetCamera[3])
      + glm::dvec3(endPlane[0]) * glm::dot(glm::dvec3(startPlane[0]), relativeToAuthoredOrigin)
      + glm::dvec3(endPlane[1]) * glm::dot(glm::dvec3(startPlane[1]), relativeToAuthoredOrigin)
      + glm::dvec3(endPlane[2]) * glm::dot(glm::dvec3(startPlane[2]), relativeToAuthoredOrigin);
  const double targetDepth = -glm::dot(glm::dvec3(targetCamera[2]), targetRay);
  return {camera.cx + camera.fx * glm::dot(glm::dvec3(targetCamera[0]), targetRay) / targetDepth,
          camera.cy - camera.fy * glm::dot(glm::dvec3(targetCamera[1]), targetRay) / targetDepth};
}

TEST(OpticalFlow, MatchesIndependentSubpixelReprojectionWithMovingCameraAndRotatedPart) {
  auto camera = calibration(17, 15);
  camera.fx = 22.0;
  camera.fy = 23.0;
  camera.cx = 8.15;
  camera.cy = 7.65;
  auto first = early;
  first.worldFromCamera = glm::rotate(glm::dmat4(1), .07, glm::dvec3(0, 0, 1));
  auto second = later;
  second.worldFromCamera = glm::rotate(glm::translate(glm::dmat4(1), glm::dvec3(.12, -.08, .1)),
                                        .045, glm::dvec3(0, 1, 0));
  const glm::dmat4 initialPlane = glm::rotate(glm::dmat4(1), .16, glm::dvec3(1, 0, 0));
  const glm::dmat4 finalPlane = glm::rotate(glm::translate(glm::dmat4(1), glm::dvec3(.18, .07, -.15)),
                                           -.17, glm::dvec3(0, 1, 0));
  const std::array start{OpticalFlowRigidPose{7, initialPlane}};
  const std::array end{OpticalFlowRigidPose{7, finalPlane}};
  const auto a = observePlane(camera, first.worldFromCamera, initialPlane);
  const auto b = observePlane(camera, second.worldFromCamera, finalPlane);
  const auto result = computeOpticalFlow(camera, {first, a, start}, {second, b, end});
  for (uint32_t row : {5u, 7u, 9u}) {
    for (uint32_t column : {6u, 8u, 10u}) {
      const glm::dvec2 pixel(column + .5, row + .5);
      const auto index = size_t(row) * camera.width + column;
      const auto f = planeReprojection(camera, first.worldFromCamera, second.worldFromCamera, initialPlane, finalPlane,
                                       pixel, a[index].axialDepthMeters) - pixel;
      const auto r = planeReprojection(camera, second.worldFromCamera, first.worldFromCamera, finalPlane, initialPlane,
                                       pixel, b[index].axialDepthMeters) - pixel;
      check(result.forward, index, Valid, f.x, f.y, 1e-6);
      check(result.backward, index, Valid, r.x, r.y, 1e-6);
    }
  }
}

TEST(OpticalFlow, MovingForegroundOccludesDifferentWallPixelsInEachDirection) {
  const auto camera = calibration();
  std::vector<OpticalFlowSurfacePixel> a(camera.width, {4, 1}), b = a;
  a[2] = a[3] = {2, 2};
  b[4] = b[5] = {2, 2};
  const std::array start{OpticalFlowRigidPose{2}};
  const std::array end{OpticalFlowRigidPose{2, glm::translate(glm::dmat4(1), glm::dvec3(.5, 0, 0))}};
  const auto result = computeOpticalFlow(camera, {early, a, start}, {later, b, end});
  check(result.forward, 0, Valid);
  check(result.backward, 0, Valid);
  for (size_t offset = 0; offset < 2; ++offset) {
    check(result.forward, 2 + offset, Valid, 2, 0);
    check(result.backward, 4 + offset, Valid, -2, 0);
    check(result.forward, 4 + offset, Occluded);
    check(result.backward, 2 + offset, Occluded);
  }
}

TEST(OpticalFlow, UsesNearestRayAtInstanceAndSameInstanceDepthDiscontinuities) {
  const auto camera = calibration(4);
  const std::vector<OpticalFlowSurfacePixel> a(camera.width, {4, 1});
  const std::vector<OpticalFlowSurfacePixel> b{{4, 1}, {2, 1}, {4, 1}, {4, 9}};
  const std::array start{OpticalFlowRigidPose{1}};
  const std::array end{OpticalFlowRigidPose{1, glm::translate(glm::dmat4(1), glm::dvec3(.25, 0, 0))}};
  const auto result = computeOpticalFlow(camera, {early, a, start}, {later, b, end});
  check(result.forward, 0, Occluded);
  check(result.forward, 1, Valid, .5, 0);
  check(result.forward, 2, Unresolved);
  check(result.forward, 3, OutOfView);
}

TEST(OpticalFlow, RejectsInvalidCalibrationTrajectoriesAndPoseMaps) {
  const auto camera = calibration();
  const std::vector<OpticalFlowSurfacePixel> plane(camera.width, {2, 1});
  const std::array start{OpticalFlowRigidPose{1}, OpticalFlowRigidPose{2}};
  const std::array reordered{OpticalFlowRigidPose{2}, OpticalFlowRigidPose{1}};
  const std::array mismatched{OpticalFlowRigidPose{1}, OpticalFlowRigidPose{3}};
  const std::array duplicate{OpticalFlowRigidPose{1}, OpticalFlowRigidPose{1}};
  const std::array zero{OpticalFlowRigidPose{0}};
  auto nonRigid = start;
  nonRigid.front().worldFromAuthoredWorld[0][0] = 2;
  EXPECT_NO_THROW((void)computeOpticalFlow(camera, {early, plane, start}, {later, plane, reordered}));
  EXPECT_THROW((void)computeOpticalFlow(camera, {early, plane, start}, {later, plane, mismatched}), std::invalid_argument);
  EXPECT_THROW((void)computeOpticalFlow(camera, {early, plane, start}, {later, plane, duplicate}), std::invalid_argument);
  EXPECT_THROW((void)computeOpticalFlow(camera, {early, plane, start}, {later, plane, nonRigid}), std::invalid_argument);
  EXPECT_THROW((void)computeOpticalFlow(camera, {early, plane, zero}, {later, plane, zero}), std::invalid_argument);
  EXPECT_THROW((void)computeOpticalFlow(camera, {later, plane, {}}, {early, plane, {}}), std::invalid_argument);
  EXPECT_THROW((void)computeOpticalFlow(camera, {early, plane, {}}, {later, {}, {}}), std::invalid_argument);
  auto other = camera;
  other.distortion = SensorCameraDistortion{.k1 = .1};
  EXPECT_THROW((void)computeOpticalFlow(other, {early, plane, {}}, {later, plane, {}}), std::invalid_argument);
}

} // namespace
