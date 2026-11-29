#include "Container/renderer/bim/MeasurementSurfaceSelection.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace container::renderer {
namespace {

using Face = std::array<uint32_t, 3>;
using PickMode = MeasurementSurfacePickMode;
using Filter = MeasurementSurfaceFilter;

std::vector<MeasurementSurfaceTriangle> MakeTriangles(std::span<const glm::dvec3> vertices,
                                                       std::span<const Face> indices) {
  std::vector<MeasurementSurfaceTriangle> triangles;
  uint32_t id = 100;
  for (const Face &face : indices) {
    triangles.push_back({id++, face, {vertices[face[0]], vertices[face[1]], vertices[face[2]]}});
  }
  return triangles;
}

constexpr std::array kCubeVertices{
    glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(1, 1, 0), glm::dvec3(0, 1, 0),
    glm::dvec3(0, 0, 1), glm::dvec3(1, 0, 1), glm::dvec3(1, 1, 1), glm::dvec3(0, 1, 1),
};
constexpr std::array kCubeFaces{
    Face{0, 3, 2}, Face{0, 2, 1}, Face{4, 5, 6}, Face{4, 6, 7},
    Face{0, 1, 5}, Face{0, 5, 4}, Face{1, 2, 6}, Face{1, 6, 5},
    Face{2, 3, 7}, Face{2, 7, 6}, Face{3, 0, 4}, Face{3, 4, 7},
};

TEST(MeasurementSurfaceTopology, OpenSheetUsesIndexedAdjacencyAndSourceFilters) {
  const MeasurementSurfaceTopology sheet(MakeTriangles(
      std::span{kCubeVertices}.first(4), std::span{kCubeFaces}.first(2)));
  const std::array<uint32_t, 4> one{100u, 100u, 500u, 500u};
  const auto triangle = sheet.analyze(one);
  EXPECT_EQ(triangle.selectedFaces, 1u);
  EXPECT_EQ(triangle.selectedComponents, 1u);
  EXPECT_EQ(triangle.boundaryEdges.size(), 3u);
  EXPECT_EQ(triangle.boundaryLoops, 1u);
  EXPECT_EQ(triangle.sourceOpenComponents, 1u);
  EXPECT_EQ(sheet.pick(100, PickMode::Triangle, Filter::OpenOnly, 0.0),
            (std::vector<uint32_t>{100u}));
  EXPECT_TRUE(sheet.pick(100, PickMode::Triangle, Filter::ClosedOnly, 0.0).empty());
  EXPECT_EQ(sheet.pick(100, PickMode::Patch, Filter::OpenOnly, 0.0),
            (std::vector<uint32_t>{100u, 101u}));
  EXPECT_EQ(sheet.pick(100, PickMode::Shell, Filter::All, 0.0),
            (std::vector<uint32_t>{100u, 101u}));
}

TEST(MeasurementSurfaceTopology, TiltedSheetCountsEachFaceOnceAndMeasuresTruePerimeter) {
  const glm::dvec3 a(2.0, 0.0, 0.0), b(0.0, 1.8, 2.4);
  const std::array vertices{glm::dvec3(0.0), a, a + b, b};
  auto faces = MakeTriangles(vertices, std::span{kCubeFaces}.first(2));
  const auto repeatedSourceFace = faces.front();
  faces.push_back(repeatedSourceFace);
  const MeasurementSurfaceTopology topology(std::move(faces));
  const std::array<uint32_t, 5> selected{101, 100, 500, 100, 101};
  const auto report = topology.analyze(selected);
  EXPECT_EQ(report.selectedFaces, 2u);
  EXPECT_NEAR(report.surfaceArea, 6.0, 1e-12);
  EXPECT_NEAR(report.projectedAreas[0], 3.6, 1e-12);
  EXPECT_NEAR(report.projectedAreas[1], 4.8, 1e-12);
  EXPECT_DOUBLE_EQ(report.projectedAreas[2], 0.0);
  ASSERT_EQ(report.boundaryLoopLengths.size(), 1u);
  EXPECT_EQ(report.boundaryLoops, report.boundaryLoopLengths.size());
  EXPECT_NEAR(report.boundaryLoopLengths.front(), 10.0, 1e-12);
}

TEST(MeasurementSurfaceTopology, PlanarFrameRetainsOuterAndInnerBoundaryLoops) {
  const std::array vertices{
      glm::dvec3(-2, 0, -2), glm::dvec3(2, 0, -2), glm::dvec3(2, 0, 2), glm::dvec3(-2, 0, 2),
      glm::dvec3(-1, 0, -1), glm::dvec3(1, 0, -1), glm::dvec3(1, 0, 1), glm::dvec3(-1, 0, 1),
  };
  const std::array indices{
      Face{0, 1, 5}, Face{0, 5, 4}, Face{1, 2, 6}, Face{1, 6, 5},
      Face{2, 3, 7}, Face{2, 7, 6}, Face{3, 0, 4}, Face{3, 4, 7},
  };
  const MeasurementSurfaceTopology frame(MakeTriangles(vertices, indices));
  const auto patch = frame.pick(100, PickMode::Patch, Filter::All, 0.0);
  const auto report = frame.analyze(patch);
  EXPECT_EQ(report.selectedFaces, 8u);
  EXPECT_EQ(report.selectedComponents, 1u);
  EXPECT_EQ(report.selectedOpenComponents, 1u);
  EXPECT_EQ(report.sourceOpenComponents, 1u);
  EXPECT_EQ(report.boundaryLoops, 2u);
  EXPECT_EQ(report.boundaryEdges.size(), 8u);
  EXPECT_NEAR(report.surfaceArea, 12.0, 1e-12);
  EXPECT_DOUBLE_EQ(report.projectedAreas[0], 0.0);
  EXPECT_NEAR(report.projectedAreas[1], 12.0, 1e-12);
  EXPECT_DOUBLE_EQ(report.projectedAreas[2], 0.0);
  ASSERT_EQ(report.boundaryLoopLengths.size(), 2u);
  const auto [inner, outer] = std::ranges::minmax(report.boundaryLoopLengths);
  EXPECT_DOUBLE_EQ(inner, 8.0);
  EXPECT_DOUBLE_EQ(outer, 16.0);
  EXPECT_EQ(std::ranges::count_if(report.boundaryEdges, [](const auto &edge) {
    return std::max(std::abs(edge[0].x), std::abs(edge[0].z)) == 1.0;
  }), 4);
  EXPECT_TRUE(report.nonManifoldEdges.empty());
}

TEST(MeasurementSurfaceTopology, NonuniformClosedBoxIncludesOverlappingProjectedSides) {
  std::array<glm::dvec3, 8> positions{};
  std::ranges::transform(kCubeVertices, positions.begin(), [](glm::dvec3 point) {
    return glm::dvec3(1e12, -1e12, 1e12) + point * glm::dvec3(2, 3, 4);
  });
  const MeasurementSurfaceTopology box(MakeTriangles(positions, kCubeFaces));
  const auto shell = box.pick(100, PickMode::Shell, Filter::ClosedOnly, 30.0);
  ASSERT_EQ(shell.size(), 12u);
  const auto report = box.analyze(shell);
  EXPECT_NEAR(report.surfaceArea, 52.0, 1e-12);
  EXPECT_NEAR(report.projectedAreas[0], 12.0, 1e-12);
  EXPECT_NEAR(report.projectedAreas[1], 16.0, 1e-12);
  EXPECT_NEAR(report.projectedAreas[2], 24.0, 1e-12);
  EXPECT_EQ(report.boundaryLoops, 0u);
  EXPECT_TRUE(report.boundaryLoopLengths.empty());
}

TEST(MeasurementSurfaceTopology, OpenSelectionOnAClosedBoxRetainsClosedSourceIdentity) {
  const MeasurementSurfaceTopology box(MakeTriangles(kCubeVertices, kCubeFaces));
  const auto whole = box.pick(100, PickMode::Shell, Filter::ClosedOnly, 30.0);
  const auto closed = box.analyze(whole);
  EXPECT_EQ(closed.selectedFaces, 12u);
  EXPECT_EQ(closed.selectedClosedComponents, 1u);
  EXPECT_EQ(closed.sourceClosedComponents, 1u);
  EXPECT_TRUE(closed.boundaryEdges.empty());
  EXPECT_EQ(closed.boundaryLoops, 0u);
  EXPECT_EQ(box.shrink(whole), whole);
  EXPECT_TRUE(box.pick(100, PickMode::Shell, Filter::OpenOnly, 180.0).empty());

  const auto selected = box.pick(100, PickMode::Patch, Filter::ClosedOnly, 30.0);
  EXPECT_EQ(selected, (std::vector<uint32_t>{100u, 101u}));
  const auto patch = box.analyze(selected);
  EXPECT_EQ(patch.selectedOpenComponents, 1u);
  EXPECT_EQ(patch.sourceClosedComponents, 1u);
  EXPECT_EQ(patch.sourceOpenComponents, 0u);
  EXPECT_EQ(patch.boundaryLoops, 1u);
  EXPECT_EQ(patch.boundaryEdges.size(), 4u);
  EXPECT_EQ(box.pick(100, PickMode::Patch, Filter::All, 90.0), whole);
}

TEST(MeasurementSurfaceTopology, MissingFaceExposesOneOpenSourceLoop) {
  const MeasurementSurfaceTopology box(MakeTriangles(kCubeVertices, std::span{kCubeFaces}.first(10)));
  EXPECT_TRUE(box.pick(100, PickMode::Shell, Filter::ClosedOnly, 90.0).empty());
  const auto shell = box.pick(100, PickMode::Shell, Filter::OpenOnly, 90.0);
  const auto report = box.analyze(shell);
  EXPECT_EQ(report.selectedFaces, 10u);
  EXPECT_EQ(report.selectedOpenComponents, 1u);
  EXPECT_EQ(report.sourceOpenComponents, 1u);
  EXPECT_EQ(report.boundaryLoops, 1u);
  EXPECT_EQ(report.boundaryEdges.size(), 4u);
  EXPECT_TRUE(std::ranges::all_of(report.boundaryEdges, [](const auto &edge) {
    return edge[0].x == 0.0 && edge[1].x == 0.0;
  }));
}

TEST(MeasurementSurfaceTopology, ExactOppositeSeamEdgesRestoreAConnectedIndexedBox) {
  auto triangles = MakeTriangles(kCubeVertices, kCubeFaces);
  triangles[0].vertexIds[0] = 8u;
  const MeasurementSurfaceTopology box(triangles);
  const auto whole = box.pick(100, PickMode::Shell, Filter::ClosedOnly, 0.0);
  EXPECT_EQ(whole.size(), 12u);
  EXPECT_EQ(box.pick(100, PickMode::Patch, Filter::All, 0.0),
            (std::vector<uint32_t>{100u, 101u}));
  EXPECT_TRUE(box.analyze(whole).boundaryEdges.empty());

  // Reversing one triangle leaves matching world endpoints, but now the split
  // boundary edges run in the same direction and are deliberately left open.
  std::swap(triangles[0].vertexIds[1], triangles[0].vertexIds[2]);
  std::swap(triangles[0].worldPositions[1], triangles[0].worldPositions[2]);
  const MeasurementSurfaceTopology wrongWinding(std::move(triangles));
  EXPECT_TRUE(wrongWinding.pick(100, PickMode::Shell, Filter::ClosedOnly, 180.0).empty());
  const auto open = wrongWinding.pick(100, PickMode::Shell, Filter::OpenOnly, 180.0);
  EXPECT_EQ(open.size(), 12u);
  EXPECT_EQ(wrongWinding.analyze(open).boundaryEdges.size(), 4u);
}

TEST(MeasurementSurfaceTopology, ExactTouchingPiecesStayIndependent) {
  const std::array vertices{glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0),
                            glm::dvec3(1, 0, 0), glm::dvec3(0, 0, 0), glm::dvec3(0, -1, 0)};
  const std::array indices{Face{0, 1, 2}, Face{3, 4, 5}};
  const MeasurementSurfaceTopology touching(MakeTriangles(vertices, indices));
  EXPECT_EQ(touching.pick(100, PickMode::Shell, Filter::OpenOnly, 180.0),
            (std::vector<uint32_t>{100u}));
  const std::array<uint32_t, 2> both{100u, 101u};
  const auto report = touching.analyze(both);
  EXPECT_EQ(report.selectedComponents, 2u);
  EXPECT_EQ(report.sourceOpenComponents, 2u);
  EXPECT_EQ(report.boundaryEdges.size(), 6u);
  EXPECT_EQ(report.boundaryLoops, 2u);
}

TEST(MeasurementSurfaceTopology, DisplacedSourceRowsDoNotShareVertexIdentities) {
  auto triangles = MakeTriangles(std::span{kCubeVertices}.first(4), std::span{kCubeFaces}.first(2));
  auto displaced = triangles;
  for (auto &triangle : displaced) {
    triangle.id += 100u;
    for (auto &position : triangle.worldPositions) {
      position += glm::dvec3(3.0, 0.0, 2.0);
    }
  }
  triangles.insert(triangles.end(), displaced.begin(), displaced.end());
  const MeasurementSurfaceTopology topology(std::move(triangles));
  EXPECT_EQ(topology.pick(100, PickMode::Shell, Filter::OpenOnly, 0.0),
            (std::vector<uint32_t>{100u, 101u}));
  EXPECT_EQ(topology.pick(200, PickMode::Patch, Filter::OpenOnly, 0.0),
            (std::vector<uint32_t>{200u, 201u}));
  const std::array<uint32_t, 4> all{100u, 101u, 200u, 201u};
  const auto report = topology.analyze(all);
  EXPECT_EQ(report.selectedComponents, 2u);
  EXPECT_EQ(report.sourceOpenComponents, 2u);
  EXPECT_EQ(report.boundaryEdges.size(), 8u);
  EXPECT_EQ(report.boundaryLoops, 2u);
  EXPECT_TRUE(report.nonManifoldEdges.empty());
}

TEST(MeasurementSurfaceTopology, NonManifoldEdgeStopsPatchAndRemainsVisibleInSubset) {
  const std::array vertices{glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0),
                            glm::dvec3(0, -1, 0), glm::dvec3(0, 0, 1)};
  const std::array indices{Face{0, 1, 2}, Face{1, 0, 3}, Face{0, 1, 4}};
  const MeasurementSurfaceTopology fan(MakeTriangles(vertices, indices));
  EXPECT_TRUE(fan.pick(100, PickMode::Shell, Filter::OpenOnly, 180.0).empty());
  EXPECT_TRUE(fan.pick(100, PickMode::Shell, Filter::ClosedOnly, 180.0).empty());
  const auto selected = fan.pick(100, PickMode::Patch, Filter::All, 180.0);
  EXPECT_EQ(selected, (std::vector<uint32_t>{100u}));
  EXPECT_EQ(fan.grow(selected, 180.0), selected);
  const auto patch = fan.analyze(selected);
  EXPECT_EQ(patch.selectedOpenComponents, 1u);
  EXPECT_EQ(patch.sourceNonManifoldComponents, 1u);
  ASSERT_EQ(patch.nonManifoldEdges.size(), 1u);
  EXPECT_EQ(patch.nonManifoldEdges.front(), (std::array{vertices[0], vertices[1]}));

  const auto shell = fan.pick(100, PickMode::Shell, Filter::All, 180.0);
  const auto report = fan.analyze(shell);
  EXPECT_EQ(report.selectedFaces, 3u);
  EXPECT_EQ(report.selectedNonManifoldComponents, 1u);
  EXPECT_EQ(report.nonManifoldEdges.size(), 1u);
  EXPECT_EQ(report.boundaryEdges.size(), 6u);
  EXPECT_EQ(report.boundaryLoops, 0u);
  EXPECT_TRUE(report.boundaryLoopLengths.empty());
  EXPECT_NEAR(report.surfaceArea, 1.5, 1e-12);
}

TEST(MeasurementSurfaceTopology, GrowAndShrinkEditExactlyOneRing) {
  std::array<glm::dvec3, 16> vertices{};
  for (uint32_t y = 0; y < 4; ++y) {
    for (uint32_t x = 0; x < 4; ++x) {
      vertices[y * 4 + x] = {x, y, 0.0};
    }
  }
  std::vector<Face> indices;
  for (uint32_t y = 0; y < 3; ++y) {
    for (uint32_t x = 0; x < 3; ++x) {
      const uint32_t a = y * 4 + x;
      indices.push_back({a, a + 1, a + 5});
      indices.push_back({a, a + 5, a + 4});
    }
  }
  const MeasurementSurfaceTopology grid(MakeTriangles(vertices, indices));
  const std::array<uint32_t, 1> start{108u};
  const auto grown = grid.grow(start, 0.0);
  EXPECT_EQ(grown, (std::vector<uint32_t>{103u, 108u, 109u, 111u}));
  EXPECT_EQ(grid.shrink(grown), (std::vector<uint32_t>{108u}));
}

TEST(MeasurementSurfaceTopology, CreaseAndHighlightedEdgesUseWorldInstancePositions) {
  const std::array local{glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0),
                         glm::dvec3(0, -1, 1)};
  const std::array indices{Face{0, 1, 2}, Face{1, 0, 3}};
  const MeasurementSurfaceTopology untranslated(MakeTriangles(local, indices));
  EXPECT_EQ(untranslated.pick(100, PickMode::Patch, Filter::All, 20.0),
            (std::vector<uint32_t>{100u}));

  std::array<glm::dvec3, 4> world{};
  std::ranges::transform(local, world.begin(), [](glm::dvec3 point) {
    return glm::dvec3(1000.0 + point.z * 0.5, -7.0 + point.y * 4.0, 8.0 - point.x * 2.0);
  });
  const MeasurementSurfaceTopology instance(MakeTriangles(world, indices));
  const auto selected = instance.pick(100, PickMode::Patch, Filter::OpenOnly, 20.0);
  EXPECT_EQ(selected, (std::vector<uint32_t>{100u, 101u}));
  const auto report = instance.analyze(selected);
  EXPECT_EQ(report.boundaryEdges.size(), 4u);
  EXPECT_EQ(report.boundaryLoops, 1u);
  EXPECT_NEAR(report.surfaceArea, 4.0 + std::sqrt(65.0) * 0.5, 1e-12);
  EXPECT_NEAR(report.projectedAreas[0], 0.0, 1e-12);
  EXPECT_NEAR(report.projectedAreas[1], 0.5, 1e-12);
  EXPECT_NEAR(report.projectedAreas[2], 8.0, 1e-12);
  ASSERT_EQ(report.boundaryLoopLengths.size(), 1u);
  EXPECT_NEAR(report.boundaryLoopLengths.front(),
              8.5 + std::sqrt(20.0) + std::sqrt(16.25), 1e-12);
  EXPECT_NE(std::ranges::find(report.boundaryEdges, std::array{world[1], world[2]}),
            report.boundaryEdges.end());
}

TEST(MeasurementSurfaceTopology, ScalesAreaWithoutOverflowingIntermediateEdgeProducts) {
  const auto triangleAt = [](double side) {
    return MeasurementSurfaceTopology({{1, {0, 1, 2},
        {glm::dvec3(0), glm::dvec3(side, 0, 0), glm::dvec3(0, side, 0)}}});
  };
  const std::array<uint32_t, 1> selected{1};
  const auto large = triangleAt(1.5e154).analyze(selected);
  EXPECT_NEAR(large.surfaceArea / 1e308, 1.125, 1e-14);
  EXPECT_NEAR(large.projectedAreas[0] / 1e308, 1.125, 1e-14);
  EXPECT_DOUBLE_EQ(large.projectedAreas[1], 0.0);
  EXPECT_DOUBLE_EQ(large.projectedAreas[2], 0.0);
  ASSERT_EQ(large.boundaryLoopLengths.size(), 1u);
  EXPECT_NEAR(large.boundaryLoopLengths.front() / 1.5e154, 2.0 + std::sqrt(2.0), 1e-14);

  const auto small = triangleAt(1.5e-154).analyze(selected);
  EXPECT_NEAR(small.surfaceArea / 1e-308, 1.125, 1e-14);
  const auto outOfRange = triangleAt(2e154).analyze(selected);
  EXPECT_TRUE(std::isinf(outOfRange.surfaceArea));
  EXPECT_TRUE(std::isinf(outOfRange.projectedAreas[0]));
  EXPECT_DOUBLE_EQ(outOfRange.projectedAreas[1], 0.0);
  EXPECT_DOUBLE_EQ(outOfRange.projectedAreas[2], 0.0);
}

TEST(MeasurementSurfaceTopology, DegenerateAndNonfiniteTrianglesCannotBecomeTopology) {
  auto triangles = MakeTriangles(kCubeVertices, kCubeFaces);
  triangles[0].vertexIds[0] = triangles[0].vertexIds[1];
  triangles[10].worldPositions[0].x = std::numeric_limits<double>::infinity();
  const MeasurementSurfaceTopology topology(std::move(triangles));
  EXPECT_EQ(topology.triangle(100), nullptr);
  EXPECT_EQ(topology.triangle(110), nullptr);
  EXPECT_NE(topology.triangle(111), nullptr);
  EXPECT_TRUE(topology.pick(100, PickMode::Triangle, Filter::All, 0.0).empty());
}

TEST(MeasurementSurfaceSelection, EditsAndUndoesFaceSetsPerOccurrenceAndProvider) {
  using Occurrence = MeasurementSurfaceSelection::Occurrence;
  using Operation = MeasurementSurfaceOperation;
  const Occurrence gltf{false, 3}, secondInstance{false, 4}, bim{true, 3};
  MeasurementSurfaceSelection selection;
  EXPECT_FALSE(selection.undo());
  EXPECT_FALSE(selection.apply(gltf, {10, 13}, Operation::Remove));
  ASSERT_TRUE(selection.apply(gltf, {10, 13}, Operation::Replace));
  const auto original = selection.selected().at(gltf);
  EXPECT_FALSE(selection.apply(gltf, {10, 13}, Operation::Replace));
  ASSERT_TRUE(selection.apply(secondInstance, {10, 13}, Operation::Add));
  ASSERT_TRUE(selection.apply(bim, {10, 13}, Operation::Add));
  EXPECT_EQ(selection.selected().size(), 3u);
  EXPECT_EQ(selection.selected().at(gltf), original);
  ASSERT_TRUE(selection.apply(gltf, {13, 16}, Operation::Add));
  ASSERT_TRUE(selection.apply(gltf, {13}, Operation::Remove));
  EXPECT_EQ(*selection.selected().at(gltf), (std::vector<uint32_t>{10, 16}));
  EXPECT_EQ(*selection.selected().at(secondInstance), *original);
  EXPECT_EQ(*selection.selected().at(bim), *original);
  ASSERT_TRUE(selection.apply(secondInstance, {10, 13}, Operation::Remove));
  EXPECT_FALSE(selection.selected().contains(secondInstance));
  ASSERT_TRUE(selection.undo());
  EXPECT_EQ(*selection.selected().at(secondInstance), *original);
  ASSERT_TRUE(selection.commit({}));
  EXPECT_TRUE(selection.selected().empty());
  ASSERT_TRUE(selection.undo());
  EXPECT_EQ(*selection.selected().at(gltf), (std::vector<uint32_t>{10, 16}));
  EXPECT_EQ(selection.selected().size(), 3u);
}

TEST(MeasurementSurfaceSelection, PublishesOneUndoStepForAllOccurrencesInARegion) {
  const MeasurementSurfaceSelection::Occurrence front{false, 1}, back{true, 1};
  using Operation = MeasurementSurfaceOperation;
  MeasurementSurfaceSelection selection;
  ASSERT_TRUE(selection.apply(front, {0, 3}, Operation::Replace));
  ASSERT_TRUE(selection.apply({{front, {3, 6}}, {back, {0, 3}}}, Operation::Add));
  EXPECT_EQ(*selection.selected().at(front), (std::vector<uint32_t>{0, 3, 6}));
  ASSERT_TRUE(selection.selected().contains(back));
  ASSERT_TRUE(selection.apply({{front, {3}}, {back, {0, 3}}}, Operation::Remove));
  EXPECT_EQ(*selection.selected().at(front), (std::vector<uint32_t>{0, 6}));
  EXPECT_FALSE(selection.selected().contains(back));
  ASSERT_TRUE(selection.undo());
  EXPECT_EQ(*selection.selected().at(front), (std::vector<uint32_t>{0, 3, 6}));
  ASSERT_TRUE(selection.selected().contains(back));
  ASSERT_TRUE(selection.undo());
  EXPECT_EQ(*selection.selected().at(front), (std::vector<uint32_t>{0, 3}));
  EXPECT_FALSE(selection.selected().contains(back));
  ASSERT_TRUE(selection.apply({}, Operation::Replace));
  EXPECT_TRUE(selection.selected().empty());
  ASSERT_TRUE(selection.undo());
  EXPECT_EQ(*selection.selected().at(front), (std::vector<uint32_t>{0, 3}));
}

} // namespace
} // namespace container::renderer
