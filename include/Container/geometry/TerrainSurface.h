#pragma once

#include "Container/geometry/GeometryLod.h"
#include "Container/geometry/TerrainSection.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

namespace container::geometry {

inline constexpr std::size_t kMaxTerrainGridSamples = 1'048'576;

struct TerrainGridView {
  uint32_t width{}, height{};
  // (easting origin, easting per column, easting per row, northing origin,
  // northing per column, northing per row). Integer crop-local coordinates
  // address sample centres, independent of the raster's storage tiles.
  std::array<double, 6> pixelCenterTransform{};
  std::span<const double> elevations;
  // Empty means all finite samples are present. Otherwise zero marks NoData.
  std::span<const uint8_t> valid;
};

struct TerrainSurface {
  std::vector<Vertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<TriangleLod> lods;
};

struct TerrainSurfaceHit {
  glm::dvec3 projectPosition;
  double easting{}, northing{}, elevation{};
  double rayParameter{};
};

struct TerrainSightline {
  std::optional<TerrainSurfaceHit> obstruction;
  std::optional<double> firstMissingParameter;
};

enum class TerrainElevationCoverage { Outside, NoData, Covered };

struct TerrainElevationSample {
  TerrainElevationCoverage coverage{TerrainElevationCoverage::Outside};
  double elevation{}; // Valid when coverage is Covered.
};

// The supplied affine maps raw (easting, northing, elevation) to rebased
// project Y-up metres. It accounts for both horizontal and vertical units.
[[nodiscard]] TerrainSurface BuildTerrainSurface(const TerrainGridView& grid,
    const glm::dmat4& projectFromGrid, std::stop_token stop = {});

// Exact valid sample centres return the measured value. Elsewhere, evaluate
// the original centre-to-centre triangles in complete four-sample cells.
// Coverage distinguishes unavailable heights inside the crop from positions
// outside the sample-centre bounds. No sampling extrapolates.
[[nodiscard]] TerrainElevationSample QueryTerrainElevation(const TerrainGridView& grid,
    double easting, double northing);

[[nodiscard]] std::optional<double> SampleTerrainElevation(const TerrainGridView& grid,
    double easting, double northing);

using TerrainHitFilter = std::function<bool(const glm::dvec3& projectPosition)>;

// Pick the first intersection with the complete original raster cells. The
// direction need not be normalized. The parameter is relative to that direction.
// If supplied, the filter receives each candidate's exact project position.
[[nodiscard]] std::optional<TerrainSurfaceHit> PickTerrainSurface(const TerrainGridView& grid,
    const glm::dmat4& projectFromGrid, glm::dvec3 rayOrigin, glm::dvec3 rayDirection);
[[nodiscard]] std::optional<TerrainSurfaceHit> PickTerrainSurface(const TerrainGridView& grid,
    const glm::dmat4& projectFromGrid, glm::dvec3 rayOrigin, glm::dvec3 rayDirection,
    const TerrainHitFilter& includeHit);

// Trace the camera-to-target segment through the original surface triangles.
// Parameters are fractions of the segment. Missing evidence includes areas
// outside the crop and cells without a complete triangle pair. Only missing
// intervals before the first obstruction can affect its identification.
// Ignore contact at the start. Report contact at the target so callers can
// apply their depth tolerance when deciding whether it occludes the target.
[[nodiscard]] TerrainSightline TraceTerrainSightline(const TerrainGridView& grid,
    const glm::dmat4& projectFromGrid, glm::dvec3 projectStart, glm::dvec3 projectEnd);

// Intersect a finite project X/Z line with the original terrain triangles.
// Station zero is the specified start, even when it is outside the crop.
// Missing intervals have no segments. The affine must keep raw elevation
// parallel to project Y so height is single-valued over the horizontal grid.
[[nodiscard]] std::vector<TerrainSectionSegment> BuildTerrainSectionProfile(const TerrainGridView& grid,
    const glm::dmat4& projectFromGrid, glm::dvec2 projectStartXZ, glm::dvec2 projectEndXZ);

} // namespace container::geometry
