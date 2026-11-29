#include "Container/renderer/bim/MeasurementRegionSelection.h"

#include <gtest/gtest.h>
#include <glm/geometric.hpp>

#include <array>
#include <limits>

namespace container::renderer {
namespace {

using Occurrence = MeasurementSurfaceSelection::Occurrence;
using Target = MeasurementRegionTarget;
using Visibility = MeasurementRegionVisibility;
using Rule = MeasurementRegionBoxRule;

constexpr glm::ivec2 kExtent{100, 100};
const glm::dmat4 kProjection(1.0);
constexpr Occurrence kFront{false, 4u};
constexpr Occurrence kBack{true, 4u};
constexpr Occurrence kOther{false, 8u};

std::array<glm::dvec2, 4> Rectangle(double left, double top, double right, double bottom) {
  return {{{left, top}, {right, top}, {right, bottom}, {left, bottom}}};
}

MeasurementRegionFace ScreenFace(Occurrence occurrence, uint32_t id, double depth,
    const std::array<glm::dvec2, 3> &points = {{{0, 0}, {0, 100}, {100, 0}}}) {
  MeasurementRegionFace face{.occurrence = occurrence, .id = id};
  for (size_t i = 0; i < points.size(); ++i) {
    face.worldPositions[i] = {2.0 * points[i].x / kExtent.x - 1.0,
                              1.0 - 2.0 * points[i].y / kExtent.y, depth};
  }
  return face;
}

MeasurementRegionHits Select(std::span<const MeasurementRegionFace> faces,
                             std::span<const glm::dvec2> polygon, Visibility visibility,
                             Target target = Target::Faces) {
  return SelectMeasurementScreenRegion(faces, polygon, kProjection, kExtent, target, visibility);
}

TEST(MeasurementRegionSelection, VisiblePicksNearestAndThroughKeepsOverlappingOccurrences) {
  const std::array faces{ScreenFace(kBack, 23, 0.3), ScreenFace(kFront, 11, 0.8)};
  const auto region = Rectangle(20, 20, 27, 26);
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kFront, {11u}}}));
  EXPECT_EQ(Select(faces, region, Visibility::Through),
            (MeasurementRegionHits{{kFront, {11u}}, {kBack, {23u}}}));
}

TEST(MeasurementRegionSelection, RasterUsesSlopedDepthAtEachCoveredPixel) {
  auto slope = ScreenFace(kFront, 2, 0.2);
  slope.worldPositions[2].z = 0.95;
  const std::array faces{ScreenFace(kBack, 7, 0.5), slope};
  EXPECT_EQ(Select(faces, Rectangle(10, 4, 20, 7), Visibility::Visible),
            (MeasurementRegionHits{{kBack, {7u}}}));
  EXPECT_EQ(Select(faces, Rectangle(60, 4, 70, 7), Visibility::Visible),
            (MeasurementRegionHits{{kFront, {2u}}}));
  EXPECT_EQ(Select(faces, Rectangle(10, 4, 70, 7), Visibility::Visible),
            (MeasurementRegionHits{{kFront, {2u}}, {kBack, {7u}}}));
}

TEST(MeasurementRegionSelection, OccludersNeedNotBeSelectableButMustBeDisplayed) {
  auto blocker = ScreenFace(kFront, 1, 0.8);
  blocker.selectable = false;
  std::array faces{blocker, ScreenFace(kBack, 2, 0.4)};
  const auto region = Rectangle(20, 20, 28, 28);
  EXPECT_TRUE(Select(faces, region, Visibility::Visible).empty());
  EXPECT_EQ(Select(faces, region, Visibility::Through), (MeasurementRegionHits{{kBack, {2u}}}));
  faces[0].displayed = false;
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kBack, {2u}}}));
}

TEST(MeasurementRegionSelection, VisibleUsesCullModeAndReproducibleCoplanarTies) {
  auto front = ScreenFace(kFront, 1, 0.8);
  front.cullMode = MeasurementTriangleCullMode::Front;
  std::array faces{ScreenFace(kBack, 2, 0.4), front};
  const auto region = Rectangle(20, 20, 28, 28);
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kBack, {2u}}}));
  EXPECT_EQ(Select(faces, region, Visibility::Through),
            (MeasurementRegionHits{{kFront, {1u}}, {kBack, {2u}}}));
  faces[1].cullMode = MeasurementTriangleCullMode::Back;
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kFront, {1u}}}));
  faces[0] = ScreenFace(kBack, 2, 0.8);
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kFront, {1u}}}));
  std::swap(faces[0], faces[1]);
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kFront, {1u}}}));
}

TEST(MeasurementRegionSelection, OccurrenceHitExpandsToAllAuthoredSiblingFaces) {
  auto hidden = ScreenFace(kFront, 1, 0.9);
  hidden.displayed = false;
  const auto outside = ScreenFace(kFront, 20, 0.9, {{{90, 90}, {95, 95}, {95, 90}}});
  const std::array faces{ScreenFace(kFront, 10, 0.8), hidden, outside, outside};
  const auto region = Rectangle(20, 20, 28, 28);
  EXPECT_EQ(Select(faces, region, Visibility::Visible), (MeasurementRegionHits{{kFront, {10u}}}));
  EXPECT_EQ(Select(faces, region, Visibility::Visible, Target::Occurrences),
            (MeasurementRegionHits{{kFront, {1u, 10u, 20u}}}));
}

TEST(MeasurementRegionSelection, ThroughIncludesCrossingTrianglesAndInclusiveContacts) {
  const std::array crossing{ScreenFace(kFront, 5, 0.7, {{{5, 48}, {95, 48}, {8, 52}}})};
  EXPECT_EQ(Select(crossing, Rectangle(48, 20, 52, 80), Visibility::Through),
            (MeasurementRegionHits{{kFront, {5u}}}));

  const std::array touching{ScreenFace(kFront, 6, 0.7, {{{15, 10}, {13, 7}, {18, 7}}})};
  EXPECT_EQ(Select(touching, Rectangle(10, 10, 20, 20), Visibility::Through),
            (MeasurementRegionHits{{kFront, {6u}}}));
  EXPECT_TRUE(Select(touching, Rectangle(10, 10, 20, 20), Visibility::Visible).empty());

  const std::array subpixel{ScreenFace(kFront, 7, 0.7,
      {{{10.1, 10.1}, {10.2, 10.1}, {10.1, 10.2}}})};
  EXPECT_EQ(Select(subpixel, Rectangle(10, 10, 11, 11), Visibility::Through),
            (MeasurementRegionHits{{kFront, {7u}}}));
  EXPECT_TRUE(Select(subpixel, Rectangle(10, 10, 11, 11), Visibility::Visible).empty());
}

TEST(MeasurementRegionSelection, LassoUsesConcaveAndSelfCrossingEvenOddInterior) {
  const std::array<glm::dvec2, 6> concave{{{15, 15}, {85, 15}, {85, 30},
                                           {30, 30}, {30, 85}, {15, 85}}};
  const std::array concaveFaces{
      ScreenFace(kFront, 1, 0.5, {{{18, 60}, {26, 70}, {26, 60}}}),
      ScreenFace(kBack, 2, 0.5, {{{55, 55}, {65, 65}, {65, 55}}}),
  };
  const std::array<glm::dvec2, 4> crossed{{{10, 10}, {80, 80}, {10, 80}, {80, 10}}};
  const std::array crossedFaces{
      ScreenFace(kFront, 3, 0.5, {{{42, 18}, {49, 26}, {49, 18}}}),
      ScreenFace(kBack, 4, 0.5, {{{42, 66}, {49, 74}, {49, 66}}}),
      ScreenFace(kOther, 5, 0.5, {{{14, 41}, {21, 49}, {21, 41}}}),
  };
  for (const auto visibility : {Visibility::Visible, Visibility::Through}) {
    EXPECT_EQ(Select(concaveFaces, concave, visibility), (MeasurementRegionHits{{kFront, {1u}}}));
    EXPECT_EQ(Select(crossedFaces, crossed, visibility),
              (MeasurementRegionHits{{kFront, {3u}}, {kBack, {4u}}}));
  }
}

TEST(MeasurementRegionSelection, ScreenRespectsFrustumAndWorldClipping) {
  const std::array faces{ScreenFace(kFront, 1, 0.8), ScreenFace(kBack, 2, 0.3),
                         ScreenFace(kOther, 3, -0.01), ScreenFace(kOther, 4, 1.01)};
  const auto left = Rectangle(20, 20, 25, 25);
  const auto right = Rectangle(55, 20, 60, 25);
  const std::array plane{glm::dvec4(1, 0, 0, 0)};
  // World region x in [-.75,-.4], y in [.4,.75], z in [.6,1].
  const std::array invertedBox{glm::dvec4(1, 0, 0, .75), glm::dvec4(-1, 0, 0, -.4),
                                glm::dvec4(0, 1, 0, -.4), glm::dvec4(0, -1, 0, .75),
                                glm::dvec4(0, 0, 1, -.6), glm::dvec4(0, 0, -1, 1)};
  for (const auto visibility : {Visibility::Visible, Visibility::Through}) {
    EXPECT_TRUE(SelectMeasurementScreenRegion(faces, left, kProjection, kExtent,
                                              Target::Faces, visibility, plane).empty());
    EXPECT_EQ(SelectMeasurementScreenRegion(faces, left, kProjection, kExtent,
                                            Target::Faces, visibility, {}, invertedBox),
              (MeasurementRegionHits{{kBack, {2u}}}));
  }
  EXPECT_EQ(SelectMeasurementScreenRegion(faces, right, kProjection, kExtent,
                                          Target::Faces, Visibility::Through, plane),
            (MeasurementRegionHits{{kFront, {1u}}, {kBack, {2u}}}));
}

TEST(MeasurementRegionSelection, RotatedBoxContainsOnlyEntireOccurrences) {
  const MeasurementRegionBox box{.center = {3, -4, 2}, .rotationDegrees = {30, 10, 55},
                                  .dimensions = {2, 4, 2}};
  const auto axes = MeasurementRegionBoxAxes(box);
  ASSERT_TRUE(axes);
  const auto make = [&](Occurrence occurrence, uint32_t id,
                        std::array<glm::dvec3, 3> local) {
    for (auto &vertex : local) {
      vertex = box.center + *axes * vertex;
    }
    return MeasurementRegionFace{.occurrence = occurrence, .id = id, .worldPositions = local};
  };
  auto partlyOutside = make(kFront, 1, {{{-.2, .1, 0}, {2, .1, 0}, {0, 1, 0}}});
  partlyOutside.displayed = false;
  const std::array faces{
      make(kFront, 3, {{{-.7, -.2, 0}, {.7, -.2, 0}, {0, 1, 0}}}),
      partlyOutside,
      make(kBack, 2, {{{1, 0, 0}, {1, 1, 0}, {1, 0, .5}}}),
  };
  EXPECT_EQ(SelectMeasurementBox(faces, box, Target::Faces, Rule::Contained),
            (MeasurementRegionHits{{kFront, {3u}}, {kBack, {2u}}}));
  EXPECT_EQ(SelectMeasurementBox(faces, box, Target::Occurrences, Rule::Contained),
            (MeasurementRegionHits{{kBack, {2u}}}));
  EXPECT_EQ(SelectMeasurementBox(faces, box, Target::Occurrences, Rule::Intersects),
            (MeasurementRegionHits{{kFront, {1u, 3u}}, {kBack, {2u}}}));
}

TEST(MeasurementRegionSelection, BoxIntersectionRejectsSeparationsAndFindsNoVertexCrossings) {
  const MeasurementRegionBox box{.dimensions = {2, 2, 2}};
  const std::array faces{
      MeasurementRegionFace{.occurrence = kFront, .id = 7,
          .worldPositions = {{{-3, -.25, 0}, {3, -.25, 0}, {0, 3, 0}}}},
      MeasurementRegionFace{.occurrence = kOther, .id = 8,
          .worldPositions = {{{3, -.25, 0}, {-.25, 3, 0}, {3, 3, 0}}}},
  };
  EXPECT_EQ(SelectMeasurementBox(faces, box, Target::Faces, Rule::Intersects),
            (MeasurementRegionHits{{kFront, {7u}}}));
  EXPECT_TRUE(SelectMeasurementBox(faces, box, Target::Faces, Rule::Contained).empty());
}

TEST(MeasurementRegionSelection, BoxAxesUseWorldEulerOrderAndRejectInvalidInputs) {
  const auto axes = MeasurementRegionBoxAxes({.rotationDegrees = {90, 0, 90}});
  ASSERT_TRUE(axes);
  EXPECT_NEAR(glm::length((*axes)[0] - glm::dvec3(0, 1, 0)), 0.0, 1e-12);
  EXPECT_NEAR(glm::length((*axes)[1] - glm::dvec3(0, 0, 1)), 0.0, 1e-12);
  EXPECT_NEAR(glm::length((*axes)[2] - glm::dvec3(1, 0, 0)), 0.0, 1e-12);
  EXPECT_FALSE(MeasurementRegionBoxAxes({.dimensions = {0, 2, 2}}));
  EXPECT_FALSE(MeasurementRegionBoxAxes({.rotationDegrees = {
      std::numeric_limits<double>::infinity(), 0, 0}}));
}

} // namespace
} // namespace container::renderer
