#include "Container/renderer/bim/BimClearanceTriangle.h"

#include <glm/geometric.hpp>

#include <gtest/gtest.h>

#include <cmath>

namespace container::renderer {
namespace {

using Triangle = std::array<glm::dvec3, 3>;

constexpr Triangle kFloor{{{0, 0, 0}, {3, 0, 0}, {0, 3, 0}}};

void ExpectPoint(glm::dvec3 measured, glm::dvec3 expected, double tolerance = 1e-13) {
  for (int axis = 0; axis < 3; ++axis) EXPECT_NEAR(measured[axis], expected[axis], tolerance);
}

TEST(BimClearanceTriangleTest, PairsThePointAndItsProjectionOnParallelFaces) {
  const Triangle raised{{{0.5, 0.5, .014}, {1.5, 0.5, .014}, {.5, 1.5, .014}}};
  const auto result = ClosestBimClearanceTrianglePair(kFloor, raised);
  EXPECT_NEAR(result.squaredDistance, .014 * .014, 1e-17);
  EXPECT_NEAR(result.first.z, 0.0, 1e-14);
  EXPECT_DOUBLE_EQ(result.second.z, .014);
  EXPECT_NEAR(result.first.x, result.second.x, 1e-14);
  EXPECT_NEAR(result.first.y, result.second.y, 1e-14);
  const auto swapped = ClosestBimClearanceTrianglePair(raised, kFloor);
  EXPECT_NEAR(swapped.squaredDistance, result.squaredDistance, 1e-17);
  EXPECT_DOUBLE_EQ(swapped.first.z, .014);
  EXPECT_NEAR(swapped.second.z, 0.0, 1e-14);
}

TEST(BimClearanceTriangleTest, FindsBothWitnessesInsideSkewEdges) {
  const Triangle first{{{-2, 0, 0}, {2, 0, 0}, {0, -2, -2}}};
  const Triangle second{{{0, -2, 1}, {0, 2, 1}, {0, 0, 3}}};
  const auto result = ClosestBimClearanceTrianglePair(first, second);
  EXPECT_DOUBLE_EQ(result.squaredDistance, 1.0);
  ExpectPoint(result.first, {0, 0, 0});
  ExpectPoint(result.second, {0, 0, 1});

  const auto u = glm::normalize(glm::dvec3(1, 2, 3));
  const auto v = glm::normalize(glm::cross(u, glm::dvec3(0, 1, 0)));
  const auto w = glm::cross(u, v);
  const glm::dvec3 offset(1e7, -1e7, 4e6);
  const auto transform = [&](glm::dvec3 point) { return offset + u * point.x + v * point.y + w * point.z; };
  const auto rotated = ClosestBimClearanceTrianglePair(
      {transform(first[0]), transform(first[1]), transform(first[2])},
      {transform(second[0]), transform(second[1]), transform(second[2])});
  EXPECT_NEAR(rotated.squaredDistance, 1.0, 3e-9);
  ExpectPoint(rotated.first, transform({0, 0, 0}), 3e-9);
  ExpectPoint(rotated.second, transform({0, 0, 1}), 3e-9);
}

TEST(BimClearanceTriangleTest, FindsIntersectionsThatHaveNoContainedVertex) {
  const Triangle crossing{{{.5, .5, -1}, {.5, .5, 1}, {2, .5, -1}}};
  const auto pierce = ClosestBimClearanceTrianglePair(crossing, kFloor);
  EXPECT_DOUBLE_EQ(pierce.squaredDistance, 0.0);
  ExpectPoint(pierce.first, {.5, .5, 0});
  ExpectPoint(pierce.first, pierce.second);

  const Triangle up{{{0, 2, 0}, {-2, -1, 0}, {2, -1, 0}}};
  const Triangle down{{{0, -2, 0}, {-2, 1, 0}, {2, 1, 0}}};
  const auto coplanar = ClosestBimClearanceTrianglePair(up, down);
  EXPECT_DOUBLE_EQ(coplanar.squaredDistance, 0.0);
  EXPECT_DOUBLE_EQ(coplanar.first.z, 0.0);
  ExpectPoint(coplanar.first, coplanar.second);
}

TEST(BimClearanceTriangleTest, IdentifiesExactContactAndKeepsSmallParallelGapsPositive) {
  const Triangle corner{{{0, 0, 0}, {-1, 0, 0}, {0, -1, 0}}};
  const auto touch = ClosestBimClearanceTrianglePair(kFloor, corner);
  EXPECT_DOUBLE_EQ(touch.squaredDistance, 0.0);
  ExpectPoint(touch.first, {0, 0, 0});
  ExpectPoint(touch.second, touch.first);

  auto shifted = kFloor;
  for (auto& vertex : shifted) vertex.z += 1e-15;
  const auto gap = ClosestBimClearanceTrianglePair(kFloor, shifted);
  EXPECT_NEAR(gap.squaredDistance, 1e-30, 1e-43);
  EXPECT_GT(gap.second.z - gap.first.z, 0.0);
}

TEST(BimClearanceTriangleTest, DoesNotUseOverlappingAabbsAsSurfaceDistances) {
  const Triangle low{{{0, 0, 0}, {2, 0, 0}, {0, 2, 0}}};
  const Triangle high{{{2, 2, 0}, {.85, 2, 0}, {2, .85, 0}}};
  const auto result = ClosestBimClearanceTrianglePair(low, high);
  EXPECT_NEAR(result.squaredDistance, .85 * .85 / 2.0, 1e-15);
  EXPECT_NEAR(result.first.x + result.first.y, 2.0, 1e-14);
  EXPECT_NEAR(result.second.x + result.second.y, 2.85, 1e-14);
}

TEST(BimClearanceTriangleTest, HandlesSkinnyFacesAndNearlyParallelEdges) {
  const Triangle skinny{{{0, 0, 0}, {1, 1, 0}, {2, 2 + 0x1p-42, 0}}};
  const auto inside = skinny[0] * .25 + skinny[1] * .25 + skinny[2] * .5;
  const Triangle tip{{inside + glm::dvec3(0, 0, .25), {1, 0, .5}, {1, 1, .5}}};
  const auto skinnyGap = ClosestBimClearanceTrianglePair(skinny, tip);
  EXPECT_DOUBLE_EQ(skinnyGap.squaredDistance, .25 * .25);
  ExpectPoint(skinnyGap.first, inside);
  ExpectPoint(skinnyGap.second, tip.front());

  const Triangle first{{{-1, 0, 0}, {1, 0, 0}, {0, -1, -1}}};
  const Triangle second{{{-1, -1e-9, 1e-13}, {1, 1e-9, 1e-13}, {0, 1, 1}}};
  const auto edgeGap = ClosestBimClearanceTrianglePair(first, second);
  EXPECT_NEAR(edgeGap.squaredDistance, 1e-26, 1e-39);
  ExpectPoint(edgeGap.first, {0, 0, 0});
  ExpectPoint(edgeGap.second, {0, 0, 1e-13});
}

} // namespace
} // namespace container::renderer
