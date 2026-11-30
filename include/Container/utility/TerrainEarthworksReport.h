#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <filesystem>
#include <stop_token>

namespace container::geometry {
struct TerrainEarthworksResult;
}

namespace container::util {

struct EarthworksSource {
  SiteLayer layer;
  // The exact crop affine submitted to the analysis, in east/north metres.
  std::array<double, 6> cropPixelCenterTransformMetres{};
};

void SaveTerrainEarthworksReport(const std::filesystem::path& path,
    const geometry::TerrainEarthworksResult& result, const SiteFrame& frame,
    const EarthworksSource& existing, const EarthworksSource& proposed, std::stop_token stop = {});

} // namespace container::util
