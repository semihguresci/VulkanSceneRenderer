#include "Container/renderer/core/IfcTerrainLayer.h"
#include "Container/renderer/core/SiteMapDrape.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include <glm/gtc/type_ptr.hpp>

namespace container::renderer {
namespace {

namespace terrain = geometry::terrain;
using Json = nlohmann::json;
constexpr std::string_view kTerrainPrefix = "terrain:";
constexpr uint32_t kDefaultTerrainEdge = 256;

double ResolveElevationUnit(std::optional<double> declared, std::optional<double> authored) {
  if (declared && authored && std::abs(*declared - *authored) > 1e-10 * *authored)
    throw std::runtime_error("The declared elevation units differ from the GeoTIFF metadata.");
  const auto selected = authored ? authored : declared;
  if (!selected || !std::isfinite(*selected) || *selected <= 0.0)
    throw std::runtime_error("Declare metres per elevation unit for this GeoTIFF.");
  return *selected;
}

terrain::RasterWindow ResolveWindow(const util::SiteTerrainWindow& requested,
    const terrain::GeoTiffElevationMetadata& source, size_t availableSamples) {
  terrain::RasterWindow window{requested.x, requested.y, requested.width, requested.height};
  if (window.x >= source.width || window.y >= source.height)
    throw std::runtime_error("The crop starts outside the GeoTIFF.");
  if (window.width == 0 && window.height == 0) {
    window.width = (std::min)(kDefaultTerrainEdge, source.width - window.x);
    window.height = (std::min)(kDefaultTerrainEdge, source.height - window.y);
  }
  if (window.width < 2 || window.height < 2 || window.width > util::kMaxSiteTerrainEdge ||
      window.height > util::kMaxSiteTerrainEdge || window.width > source.width - window.x ||
      window.height > source.height - window.y)
    throw std::runtime_error("Choose a terrain window within the raster with 2 to 1024 samples along each axis.");
  if (size_t(window.width) * window.height > availableSamples)
    throw std::runtime_error("The retained terrain crops would exceed one million samples.");
  return window;
}

util::ContentFingerprint CropFingerprint(const terrain::GeoTiffElevationMetadata& metadata,
    const util::SiteLayer& layer, terrain::RasterElevationWindow& window, std::stop_token stop) {
  const auto& bounds = window.bounds;
  const auto header = Json{{"format", "VSR GeoTIFF crop 1"}, {"shape", {metadata.width, metadata.height}},
      {"tiles", {metadata.tileWidth, metadata.tileHeight}}, {"affine", metadata.projectedFromSample},
      {"point", metadata.pixelIsPoint}, {"nodata", !metadata.noData ? "absent" :
          std::isnan(*metadata.noData) ? "nan" : std::format("{}", *metadata.noData)},
      {"window", {bounds.x, bounds.y, bounds.width, bounds.height}},
      {"horizontal", layer.horizontalReference}, {"vertical", layer.verticalReference},
      {"scale", {layer.metresPerUnit, *layer.terrain->metresPerElevationUnit}}}.dump();
  std::vector<unsigned char> bytes;
  bytes.reserve(header.size() + window.elevation.size() * 9);
  bytes.insert(bytes.end(), header.begin(), header.end());
  for (size_t i = 0; i < window.elevation.size(); ++i) {
    if (i % 4096 == 0) util::checkModelImportCancellation(stop);
    const auto bits = std::bit_cast<uint64_t>(window.elevation[i]);
    bytes.push_back(window.valid[i]);
    for (unsigned shift = 0; shift < 64; shift += 8)
      bytes.push_back(static_cast<unsigned char>(bits >> shift));
  }
  window.peakWorkingBytes = (std::max)(window.peakWorkingBytes,
      bytes.capacity() + header.capacity() + window.elevation.capacity() * sizeof(double) + window.valid.capacity());
  auto fingerprint = util::FingerprintContent(bytes, stop);
  fingerprint.byteSize = metadata.fileByteSize;
  return fingerprint;
}

} // namespace

geometry::TerrainGridView IfcTerrainRaster::grid() const noexcept {
  return {samples.bounds.width, samples.bounds.height, cropAffine, samples.elevation, samples.valid};
}

std::shared_ptr<const IfcTerrainRaster> LoadIfcTerrainRaster(util::SiteLayer& layer,
    const util::SiteFrame& frame, size_t availableSamples, bool verify, std::stop_token stop) {
  auto& settings = *layer.terrain;
  const auto before = std::filesystem::last_write_time(layer.path);
  auto [metadata, samples] = [&] {
    terrain::GeoTiffElevation reader(layer.path, stop);
    auto metadata = reader.metadata();
    if (util::NormalizeSiteReference(metadata.horizontalReference) != util::NormalizeSiteReference(frame.horizontalReference))
      throw std::runtime_error("Reproject the GeoTIFF to the site's horizontal CRS before loading it.");
    if (!layer.horizontalReference.empty() &&
        util::NormalizeSiteReference(layer.horizontalReference) != util::NormalizeSiteReference(metadata.horizontalReference))
      throw std::runtime_error("The declared horizontal CRS differs from the GeoTIFF metadata.");
    layer.horizontalReference = util::NormalizeSiteReference(metadata.horizontalReference);
    layer.axisOrder = util::SiteAxisOrder::EastingNorthingHeight;
    if (metadata.horizontalMetresPerUnit) layer.metresPerUnit = *metadata.horizontalMetresPerUnit;
    const auto vertical = util::NormalizeSiteReference(metadata.verticalReference);
    if (!vertical.empty()) {
      if (!layer.verticalReference.empty() && util::NormalizeSiteReference(layer.verticalReference) != vertical)
        throw std::runtime_error("The declared height reference differs from the GeoTIFF metadata.");
      layer.verticalReference = vertical;
    }
    settings.metresPerElevationUnit = ResolveElevationUnit(settings.metresPerElevationUnit, metadata.elevationMetresPerUnit);
    layer.projectFromSource = util::BuildSiteLayerTransform(frame, layer);
    const auto crop = ResolveWindow(settings.window, metadata, availableSamples);
    auto samples = reader.readWindow(crop, stop);
    return std::pair{std::move(metadata), std::move(samples)};
  }();
  if (std::filesystem::last_write_time(layer.path) != before ||
      std::filesystem::file_size(layer.path) != metadata.fileByteSize)
    throw std::runtime_error("The terrain file changed while its window was being read.");
  const auto fingerprint = CropFingerprint(metadata, layer, samples, stop);
  if (verify && fingerprint != layer.fingerprint)
    throw std::runtime_error("The raster crop differs from the saved terrain revision.");
  layer.fingerprint = fingerprint;
  const auto& bounds = samples.bounds;
  settings.window = {bounds.x, bounds.y, bounds.width, bounds.height};
  settings.raster = util::SiteTerrainRasterMetadata{.width = metadata.width, .height = metadata.height,
      .tileWidth = metadata.tileWidth, .tileHeight = metadata.tileHeight,
      .projectedFromSample = metadata.projectedFromSample, .pixelIsPoint = metadata.pixelIsPoint,
      .hasNoData = metadata.noData.has_value(),
      .noData = metadata.noData && std::isfinite(*metadata.noData) ? metadata.noData : std::nullopt};
  auto cropAffine = metadata.projectedFromSample;
  cropAffine[0] = std::fma(bounds.x, cropAffine[1], std::fma(bounds.y, cropAffine[2], cropAffine[0]));
  cropAffine[3] = std::fma(bounds.x, cropAffine[4], std::fma(bounds.y, cropAffine[5], cropAffine[3]));
  const auto valid = static_cast<size_t>(std::ranges::count(samples.valid, uint8_t{1}));
  return std::make_shared<const IfcTerrainRaster>(IfcTerrainRaster{std::move(samples), cropAffine, valid});
}

std::string IfcTerrainSourceId(std::string_view layerKey) {
  return std::string(kTerrainPrefix) + std::string(layerKey);
}

std::string_view IfcTerrainLayerKey(std::string_view sourceId) noexcept {
  return sourceId.starts_with(kTerrainPrefix) ? sourceId.substr(kTerrainPrefix.size()) : std::string_view{};
}

bool HasQualifiedTerrainHeight(const util::SiteFrame& frame, const util::SiteLayer& layer) {
  return util::CompatibleSiteHeights(frame.verticalReference, layer.verticalReference) ||
      (layer.heightConversion && !util::NormalizeSiteReference(frame.verticalReference).empty() &&
       !util::NormalizeSiteReference(layer.verticalReference).empty());
}

bool AppendIfcTerrainMesh(geometry::dotbim::Model& model,
    std::unordered_map<uint32_t, std::vector<geometry::TriangleLod>>& lods,
    const util::SiteLayer& layer, const IfcTerrainRaster& raster, std::stop_token stop,
    SiteMapTerrainDrape* drape) {
  auto surface = geometry::BuildTerrainSurface(raster.grid(), glm::make_mat4(layer.projectFromSource.data()), stop);
  if (surface.indices.empty()) return false;
  if (surface.vertices.size() > UINT32_MAX - model.vertices.size() ||
      surface.indices.size() > UINT32_MAX - model.indices.size())
    throw std::runtime_error("The terrain would exceed the scene index budget.");
  uint32_t mesh = 0;
  for (const auto& range : model.meshRanges) mesh = (std::max)(mesh, range.meshId);
  if (mesh == UINT32_MAX) throw std::runtime_error("No terrain mesh identifier remains.");
  ++mesh;
  const uint32_t vertexBase = static_cast<uint32_t>(model.vertices.size());
  const uint32_t indexBase = static_cast<uint32_t>(model.indices.size());
  const auto role = layer.terrain->role;
  const bool ground = role == util::SiteTerrainRole::Ground;
  const glm::vec4 color = ground ? glm::vec4(.34f, .42f, .28f, 1.0f)
                                 : glm::vec4(.48f, .38f, .27f, 1.0f);
  const uint32_t material = drape && !drape->atlas.rgba.empty()
      ? ApplySiteMapTerrainDrape(model, surface.vertices, *drape, role, {color.r, color.g, color.b}, stop)
      : UINT32_MAX;
  if (!model.topologyVertexIds.empty()) {
    uint32_t nextTopologyId = 0;
    for (const uint32_t id : model.topologyVertexIds) {
      // IFC uses UINT32_MAX when a vertex has no authored topology witness.
      if (id != UINT32_MAX) nextTopologyId = (std::max)(nextTopologyId, id + 1u);
    }
    if (model.topologyVertexIds.size() != vertexBase || surface.vertices.size() > UINT32_MAX - nextTopologyId)
      throw std::runtime_error("The terrain would exceed the scene topology budget.");
    for (size_t i = 0; i < surface.vertices.size(); ++i)
      model.topologyVertexIds.push_back(nextTopologyId + static_cast<uint32_t>(i));
  }
  glm::vec3 low(std::numeric_limits<float>::max());
  glm::vec3 high(-std::numeric_limits<float>::max());
  for (const auto index : surface.indices) {
    model.indices.push_back(vertexBase + index);
    low = glm::min(low, surface.vertices[index].position);
    high = glm::max(high, surface.vertices[index].position);
  }
  model.vertices.insert(model.vertices.end(), std::make_move_iterator(surface.vertices.begin()),
                         std::make_move_iterator(surface.vertices.end()));
  const auto centre = (glm::dvec3(low) + glm::dvec3(high)) * .5;
  const double radius = glm::length(glm::dvec3(high) - glm::dvec3(low)) * .5;
  if (radius > std::numeric_limits<float>::max())
    throw std::runtime_error("The terrain crop is outside the renderer's local coordinate range.");
  model.meshRanges.push_back({.meshId = mesh, .firstIndex = indexBase,
      .indexCount = static_cast<uint32_t>(surface.indices.size()), .boundsCenter = glm::vec3(centre),
      .boundsRadius = static_cast<float>(radius)});
  model.elements.push_back({.meshId = mesh, .color = color,
      .type = ground ? "Terrain DTM" : "Terrain DSM", .displayName = layer.name,
      .sourceId = IfcTerrainSourceId(layer.key), .doubleSided = true, .materialIndex = material});
  for (auto& level : surface.lods)
    for (auto& index : level.indices) index += vertexBase;
  // Keeping an empty authored list prevents generic simplification of a
  // cropped terrain without a safe reduced-detail representation.
  lods.emplace(mesh, std::move(surface.lods));
  return true;
}

void ExportIfcTerrainSamples(const std::filesystem::path& path, const util::SiteFrame& frame,
    const util::SiteLayer& layer, const IfcTerrainRaster& raster, std::stop_token stop) {
  auto extension = path.extension().string();
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return std::tolower(c); });
  if (extension != ".csv") throw std::runtime_error("Choose a .csv destination for terrain samples.");
  const bool hasHeight = HasQualifiedTerrainHeight(frame, layer);
  const double scale = *layer.terrain->metresPerElevationUnit;
  const double offset = hasHeight && layer.heightConversion ? layer.heightConversion->offsetMetres : 0.0;
  const auto grid = raster.grid();
  const auto& affine = grid.pixelCenterTransform;
  const auto& window = raster.samples.bounds;
  util::streamFileAtomically(path, [&](const auto& write) {
    write("column,row,easting_m,northing_m,elevation_source_units,metres_per_elevation_unit,site_height_m,valid\n");
    std::string chunk;
    constexpr size_t chunkBytes = 64 * 1024;
    chunk.reserve(chunkBytes);
    for (uint32_t row = 0; row < grid.height; ++row) {
      util::checkModelImportCancellation(stop);
      for (uint32_t col = 0; col < grid.width; ++col) {
        const size_t index = size_t(row) * grid.width + col;
        const double east = layer.metresPerUnit * std::fma(col, affine[1], std::fma(row, affine[2], affine[0]));
        const double north = layer.metresPerUnit * std::fma(col, affine[4], std::fma(row, affine[5], affine[3]));
        auto out = std::back_inserter(chunk);
        std::format_to(out, "{},{},{:.17g},{:.17g},", window.x + col, window.y + row, east, north);
        if (grid.valid[index]) std::format_to(out, "{:.17g}", grid.elevations[index]);
        std::format_to(out, ",{:.17g},", scale);
        if (grid.valid[index] && hasHeight) std::format_to(out, "{:.17g}", std::fma(grid.elevations[index], scale, offset));
        std::format_to(out, ",{}\n", grid.valid[index] ? 1 : 0);
        if (chunk.size() >= chunkBytes) {
          write(chunk);
          chunk.clear();
        }
      }
    }
    if (!chunk.empty()) write(chunk);
  }, util::AtomicFilePublication::CreateNew);
}

} // namespace container::renderer
