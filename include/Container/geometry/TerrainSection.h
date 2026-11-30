#pragma once

namespace container::geometry {

struct TerrainSectionSegment {
  double fromStationMetres{}, toStationMetres{};
  double fromProjectHeightMetres{}, toProjectHeightMetres{};
};

} // namespace container::geometry
