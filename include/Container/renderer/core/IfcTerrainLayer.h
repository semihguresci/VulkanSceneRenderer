#pragma once

#include "Container/geometry/DotBimLoader.h"
#include "Container/geometry/TerrainSurface.h"
#include "Container/geometry/terrain/GeoTiffElevation.h"
#include "Container/utility/SiteReferenceFrame.h"

#include <memory>
#include <unordered_map>

namespace container::renderer {

struct SiteMapTerrainDrape;

struct IfcTerrainRaster {
  geometry::terrain::RasterElevationWindow samples;
  std::array<double, 6> cropAffine;
  size_t validSamples{};
  [[nodiscard]] geometry::TerrainGridView grid() const noexcept;
};

[[nodiscard]] std::shared_ptr<const IfcTerrainRaster> LoadIfcTerrainRaster(
    util::SiteLayer& layer, const util::SiteFrame& frame, size_t availableSamples,
    bool verify, std::stop_token stop);

[[nodiscard]] bool AppendIfcTerrainMesh(geometry::dotbim::Model& model,
    std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>>& lods,
    const util::SiteLayer& layer, const IfcTerrainRaster& raster, std::stop_token stop,
    SiteMapTerrainDrape* drape = nullptr);

[[nodiscard]] std::string IfcTerrainSourceId(std::string_view layerKey);
[[nodiscard]] std::string_view IfcTerrainLayerKey(std::string_view sourceId) noexcept;
[[nodiscard]] bool HasQualifiedTerrainHeight(const util::SiteFrame& frame, const util::SiteLayer& layer);

void ExportIfcTerrainSamples(const std::filesystem::path& path, const util::SiteFrame& frame,
    const util::SiteLayer& layer, const IfcTerrainRaster& raster, std::stop_token stop);

} // namespace container::renderer
