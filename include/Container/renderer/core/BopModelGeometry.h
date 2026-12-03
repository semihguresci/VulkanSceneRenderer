#pragma once

#include "Container/geometry/Vertex.h"

#include <glm/mat4x4.hpp>

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace container::renderer {

// An annotated triangle draw from the calibrated renderer's current scene.
// The transform already contains the glTF import scale in metric world units.
struct BopGeometryDraw {
  uint32_t instanceId{}, firstIndex{}, indexCount{};
  glm::dmat4 rendererFromPrimitive{1.};
  bool doubleSided{};
};

struct BopGeometryModel {
  uint32_t modelId{};
  std::vector<glm::dvec3> positionsMeters;
  std::vector<glm::dvec3> normals;
  std::vector<uint32_t> indices;
  std::vector<bool> doubleSided; // One flag per triangle.
};

struct BopGeometryInstance {
  uint32_t instanceId{}, modelId{};
  glm::dmat4 worldFromModel{1.}; // Column-major rigid pose in metric REP-103.
};

struct BopGeometry {
  std::vector<BopGeometryModel> models;
  std::vector<BopGeometryInstance> instances;
};

// A model frame follows the first glTF primitive's X, -Z, Y axes and uses
// the baked model's AABB centre as its origin. All magnitude, shear and
// reflection belong to the geometry. Its world placement stays rigid.
[[nodiscard]] BopGeometry buildBopGeometry(std::span<const geometry::Vertex> vertices,
                                           std::span<const uint32_t> sourceIndices,
                                           std::span<const BopGeometryDraw> draws);

// Write the native capture's millimetre PLY models and versioned geometry
// manifest. The downstream exporter uses these assets alongside RGB-D and
// isolated mask records generated at the calibrated capture poses.
void writeBopGeometry(const BopGeometry& geometry, const std::filesystem::path& captureDirectory);

} // namespace container::renderer
