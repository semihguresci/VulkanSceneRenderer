#pragma once

#include "Container/geometry/TerrainSurface.h"

#include <string>

namespace container::geometry {

inline constexpr std::size_t kMaxTerrainEarthworksBoundaryVertices = 64;
inline constexpr std::size_t kMaxTerrainEarthworksGridCells = 65'536;

struct TerrainEarthworksSurface {
  // Both grids must use the same projected eastings and northings in metres.
  TerrainGridView grid;
  double metresPerElevationUnit{1.0};
  double heightOffsetMetres{};
};

struct TerrainEarthworksSettings {
  // Simple closed ring of eastings and northings. The first vertex is implicit
  // after the last vertex. Either winding is accepted.
  std::vector<std::array<double, 2>> boundaryMetres;
  double cellSizeMetres{1.0};
  double toleranceMetres{};
};

struct TerrainEarthworksCell {
  double boundaryAreaSquareMetres{};
  double coveredAreaSquareMetres{};
  double unknownAreaSquareMetres{};
  double cutCubicMetres{};
  double fillCubicMetres{};
  // Proposed minus existing over the covered area, before applying tolerance.
  // Zero when coveredAreaSquareMetres is zero.
  double meanDifferenceMetres{};
};

struct TerrainEarthworksResult {
  TerrainEarthworksSettings settings;
  std::array<double, 2> originMetres{};
  uint32_t width{}, height{};
  // Row-major, south to north, from the southwest corner at originMetres.
  std::vector<TerrainEarthworksCell> cells;
  TerrainEarthworksCell totals;
};

// Integrates both original raster triangulations over their common support and
// the boundary. Complete four-sample cells contribute. The tolerance suppresses
// differences within ±tolerance, inclusive. Outside it, the full depth counts.
// On validation failure or cancellation, result remains unchanged.
[[nodiscard]] bool AnalyzeTerrainEarthworks(const TerrainEarthworksSurface& existing,
    const TerrainEarthworksSurface& proposed, const TerrainEarthworksSettings& settings,
    TerrainEarthworksResult& result, std::string& error, std::stop_token stop = {});

} // namespace container::geometry
