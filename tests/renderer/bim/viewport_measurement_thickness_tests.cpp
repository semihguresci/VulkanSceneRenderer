#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementThickness.h"

#include <glm/geometric.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

namespace container::renderer {
namespace {

using Status = MeasurementThicknessStatus;
using Corners = std::array<uint32_t, 3>;

constexpr std::array kBoxPositions{
    glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(1, 1, 0), glm::dvec3(0, 1, 0),
    glm::dvec3(0, 0, 1), glm::dvec3(1, 0, 1), glm::dvec3(1, 1, 1), glm::dvec3(0, 1, 1),
};
constexpr std::array kBoxFaces{
    Corners{0, 3, 2}, Corners{0, 2, 1}, Corners{4, 5, 6}, Corners{4, 6, 7},
    Corners{0, 1, 5}, Corners{0, 5, 4}, Corners{1, 2, 6}, Corners{1, 6, 5},
    Corners{2, 3, 7}, Corners{2, 7, 6}, Corners{3, 0, 4}, Corners{3, 4, 7},
};
constexpr glm::dvec3 kEntry(0.5, 0.25, 0.25);

struct SourceMesh {
  std::vector<MeasurementSurfaceTriangle> triangles;
  uint32_t vertexBase{};

  void append(std::span<const glm::dvec3> vertices, std::span<const Corners> faces) {
    for (const auto &indices : faces) {
      triangles.push_back({static_cast<uint32_t>(triangles.size()),
          {vertexBase + indices[0], vertexBase + indices[1], vertexBase + indices[2]},
          {vertices[indices[0]], vertices[indices[1]], vertices[indices[2]]}});
    }
    vertexBase += static_cast<uint32_t>(vertices.size());
  }

  void box(glm::dvec3 base, glm::dvec3 dimensions) {
    auto points = kBoxPositions;
    for (auto &point : points) point = base + point * dimensions;
    append(points, kBoxFaces);
  }
};

void ExpectWitness(const MeasurementSurfaceTopology &topology, const MeasurementThicknessEndpoint &endpoint) {
  const auto *triangle = topology.triangle(endpoint.face);
  ASSERT_TRUE(triangle);
  const auto weights = endpoint.barycentric;
  EXPECT_NEAR(weights.x + weights.y + weights.z, 1.0, 1e-12);
  const auto a = triangle->worldPositions[0];
  const auto expected = a + (triangle->worldPositions[1] - a) * weights.y +
                      (triangle->worldPositions[2] - a) * weights.z;
  EXPECT_LT(glm::length(endpoint.worldPosition - expected), 1e-12);
}

TEST(ViewportMeasurementThickness, FourMillimetreSlabHasFiveMillimetreObliqueChord) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.02, 0.02, 0.004});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto validated = ValidateSelectedSolidVolume(topology, topology.allFaceIds());
  ASSERT_EQ(validated.solids.size(), 1u);
  const auto normal = MeasureViewportThickness(topology, validated, 0u, kEntry);
  ASSERT_TRUE(normal.valid()) << MeasurementThicknessStatusText(normal.status);
  EXPECT_NEAR(normal.distance, 0.004, 1e-12);
  EXPECT_EQ(normal.direction, glm::dvec3(0.0, 0.0, 1.0));
  EXPECT_EQ(normal.exit.face, 3u);
  ExpectWitness(topology, normal.entry);
  ExpectWitness(topology, normal.exit);

  const auto oblique = MeasureViewportThickness(topology, validated, 0u, kEntry, glm::dvec3(6.0, 0.0, 8.0));
  ASSERT_TRUE(oblique.valid()) << MeasurementThicknessStatusText(oblique.status);
  EXPECT_NEAR(oblique.distance, 0.005, 1e-12);
  EXPECT_NEAR(oblique.exit.worldPosition.x - oblique.entry.worldPosition.x, 0.003, 1e-12);
  EXPECT_NEAR(oblique.exit.worldPosition.z - oblique.entry.worldPosition.z, 0.004, 1e-12);
  ExpectWitness(topology, oblique.exit);
}

TEST(ViewportMeasurementThickness, TessellationDiagonalsRetainSupportWhileCreasesAndCornersAreAmbiguous) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.02, 0.02, 0.004});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto validated = ValidateSelectedSolidVolume(topology, topology.allFaceIds());
  const auto diagonal = MeasureViewportThickness(topology, validated, 0u, {0.5, 0.0, 0.5});
  ASSERT_TRUE(diagonal.valid()) << MeasurementThicknessStatusText(diagonal.status);
  EXPECT_NEAR(diagonal.distance, 0.004, 1e-12);
  EXPECT_EQ(diagonal.exit.face, 2u);
  ExpectWitness(topology, diagonal.exit);

  EXPECT_EQ(MeasureViewportThickness(topology, validated, 1u, {0.5, 0.0, 0.5}).status,
            Status::EntryOnEdge);
  EXPECT_EQ(MeasureViewportThickness(topology, validated, 0u, {1.0, 0.0, 0.0}).status,
            Status::EntryOnEdge);
  const auto crease = MeasureViewportThickness(topology, validated, 0u, kEntry, glm::dvec3(-0.005, 0.0, 0.004));
  EXPECT_EQ(crease.status, Status::AmbiguousExit);
  EXPECT_EQ(crease.distance, 0.0);
}

TEST(ViewportMeasurementThickness, InvalidOutwardAndGrazingDirectionsAreExplicit) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.02, 0.02, 0.004});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto validated = ValidateSelectedSolidVolume(topology, topology.allFaceIds());
  const auto status = [&](glm::dvec3 direction) {
    return MeasureViewportThickness(topology, validated, 0u, kEntry, direction).status;
  };
  EXPECT_EQ(status({0.0, 0.0, -1.0}), Status::PointsOutOfMaterial);
  EXPECT_EQ(status({1.0, 0.0, 1e-9}), Status::Grazing);
  EXPECT_EQ(status({0.0, 0.0, 0.0}), Status::InvalidDirection);
  EXPECT_EQ(status({0.0, std::numeric_limits<double>::infinity(), 1.0}), Status::InvalidDirection);
  EXPECT_EQ(MeasureViewportThickness(topology, validated, 0u, {0.5, 0.5, 0.4}).status,
            Status::InvalidEntry);
}

TEST(ViewportMeasurementThickness, NearTangentCrossingRequiresAgreementAcrossATessellationDiagonal) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.02, 0.02, 0.004});
  for (auto &face : mesh.triangles) {
    for (size_t corner = 0; corner < face.vertexIds.size(); ++corner) {
      if (face.vertexIds[corner] == 1u) face.worldPositions[corner].z += 2e-8;
    }
  }
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto validated = ValidateSelectedSolidVolume(topology, topology.allFaceIds());
  constexpr glm::dvec3 diagonal(0.5, 0.0, 0.5);
  EXPECT_TRUE(MeasureViewportThickness(topology, validated, 0u, diagonal).valid());
  // The ray enters the picked triangle's plane but points below the tiny
  // upward bend of its nearly coplanar neighbor.
  const auto grazing = MeasureViewportThickness(topology, validated, 0u, diagonal, glm::dvec3(1.0, 0.0, 3e-7));
  EXPECT_EQ(grazing.status, Status::Grazing);
}

TEST(ViewportMeasurementThickness, NestedVoidStopsTheIntervalBeforeAnIndependentMaterialIsland) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.04, 0.04, 0.024});
  mesh.box({0.005, 0.005, 0.004}, {0.03, 0.03, 0.016});
  mesh.box({0.008, 0.01, 0.010}, {0.02, 0.02, 0.004});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto faces = topology.allFaceIds();
  const auto firstWall = MeasureViewportThickness(topology, faces, 0u, kEntry);
  ASSERT_TRUE(firstWall.valid()) << MeasurementThicknessStatusText(firstWall.status);
  EXPECT_NEAR(firstWall.distance, 0.004, 1e-12);
  EXPECT_EQ(firstWall.exit.face, 12u);
  const auto fromCavity = MeasureViewportThickness(topology, faces, 12u, kEntry);
  ASSERT_TRUE(fromCavity.valid()) << MeasurementThicknessStatusText(fromCavity.status);
  EXPECT_EQ(fromCavity.direction, glm::dvec3(0.0, 0.0, -1.0));
  EXPECT_NEAR(fromCavity.distance, 0.004, 1e-12);
  EXPECT_EQ(fromCavity.exit.face, 0u);
  ExpectWitness(topology, firstWall.exit);
  ExpectWitness(topology, fromCavity.exit);
}

TEST(ViewportMeasurementThickness, HollowTubeStopsAtTheInnerWallBeforeCrossingItsBore) {
  constexpr uint32_t sections = 24;
  constexpr double outer = 0.01, inner = 0.006;
  std::vector<glm::dvec3> vertices;
  std::vector<Corners> faces;
  for (uint32_t i = 0; i < sections; ++i) {
    const double angle = 2.0 * std::numbers::pi * i / sections;
    const glm::dvec3 direction(std::cos(angle), std::sin(angle), 0.0);
    vertices.push_back(outer * direction);
    vertices.push_back(outer * direction + glm::dvec3(0.0, 0.0, 0.020));
    vertices.push_back(inner * direction);
    vertices.push_back(inner * direction + glm::dvec3(0.0, 0.0, 0.020));
    const uint32_t a = 4 * i, b = 4 * ((i + 1) % sections);
    const auto quad = [&](uint32_t p, uint32_t q, uint32_t r, uint32_t s) {
      faces.push_back({p, q, r});
      faces.push_back({p, r, s});
    };
    quad(a, a + 1, b + 1, b);
    quad(a + 2, b + 2, b + 3, a + 3);
    quad(a, b, b + 2, a + 2);
    quad(a + 1, a + 3, b + 3, b + 1);
  }
  SourceMesh mesh;
  mesh.append(vertices, faces);
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto thickness = MeasureViewportThickness(topology, topology.allFaceIds(), 0u, {0.25, 0.25, 0.5});
  ASSERT_TRUE(thickness.valid()) << MeasurementThicknessStatusText(thickness.status);
  // The picked face is a mesh chord, whose inward radial direction measures
  // the difference in the apothems, not the radii of the analytic cylinders.
  EXPECT_NEAR(thickness.distance, (outer - inner) * std::cos(std::numbers::pi / sections), 1e-12);
  EXPECT_TRUE(thickness.exit.face == 2u || thickness.exit.face == 3u);
  ExpectWitness(topology, thickness.exit);
}

TEST(ViewportMeasurementThickness, MirroredFarPlacementStillUsesTheMaterialSide) {
  SourceMesh mesh;
  mesh.box({1e8, -2e8, 3e8}, {0.02, 0.02, -0.004});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  const auto result = MeasureViewportThickness(topology, topology.allFaceIds(), 0u, kEntry);
  ASSERT_TRUE(result.valid()) << MeasurementThicknessStatusText(result.status);
  EXPECT_EQ(result.direction, glm::dvec3(0.0, 0.0, -1.0));
  EXPECT_NEAR(result.distance, 0.004, 1e-7);
  ExpectWitness(topology, result.exit);
}

TEST(ViewportMeasurementThickness, AdjacentPlateIsNeverUsedWhenThePickedSolidLosesItsExit) {
  SourceMesh mesh;
  mesh.box(glm::dvec3(0.0), {0.02, 0.02, 0.004});
  mesh.box({0.0, 0.0, 0.005}, {0.02, 0.02, 0.010});
  const MeasurementSurfaceTopology topology(std::move(mesh.triangles));
  auto ids = topology.allFaceIds();
  auto validated = ValidateSelectedSolidVolume(topology, ids);
  ASSERT_EQ(validated.solids.size(), 2u);
  const auto correct = MeasureViewportThickness(topology, validated, 0u, kEntry);
  ASSERT_TRUE(correct.valid());
  EXPECT_NEAR(correct.distance, 0.004, 1e-12);
  EXPECT_LT(correct.exit.face, 12u);

  const auto removeExit = [](uint32_t face) { return face == 2u || face == 3u; };
  std::erase_if(ids, removeExit);
  const auto open = MeasureViewportThickness(topology, ids, 0u, kEntry);
  EXPECT_EQ(open.status, Status::InvalidSolid);
  EXPECT_EQ(open.solidStatus, MeasurementSolidVolumeStatus::Open);

  // Simulate a lost ray witness after validation to exercise the separate
  // defensive failure path. Even then a neighboring closed solid is excluded.
  auto solid = std::ranges::find(validated.solids, 0u, &MeasurementValidatedMaterialSolid::seedFace);
  ASSERT_NE(solid, validated.solids.end());
  std::erase_if(solid->exterior, [&](const auto &face) { return removeExit(face.sourceFace); });
  const auto missing = MeasureViewportThickness(topology, validated, 0u, kEntry);
  EXPECT_EQ(missing.status, Status::MissingExit);
  EXPECT_EQ(missing.exit.face, std::numeric_limits<uint32_t>::max());
}

} // namespace
} // namespace container::renderer
