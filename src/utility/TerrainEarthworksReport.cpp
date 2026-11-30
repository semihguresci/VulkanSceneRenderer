#include "Container/utility/TerrainEarthworksReport.h"

#include "Container/geometry/TerrainEarthworks.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

fs::path ReportFile(const fs::path& path) {
  auto extension = pathToUtf8(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
  });
  if (extension != ".json" || (path.has_root_name() && !path.is_absolute()))
    throw std::invalid_argument("Choose a local .json destination for the cut and fill report.");
  return fs::absolute(path).lexically_normal();
}

std::string InputReference(const fs::path& destination, const fs::path& source) {
  const auto input = fs::absolute(source).lexically_normal();
  std::error_code error;
  if (input == destination || fs::equivalent(input, destination, error))
    throw std::invalid_argument("The cut and fill report destination aliases an input file.");
  const auto relative = input.lexically_relative(destination.parent_path());
  const auto utf8 = (relative.empty() ? input : relative).generic_u8string();
  return {utf8.begin(), utf8.end()};
}

Json SourceMetadata(const fs::path& file, const SiteFrame& frame, const EarthworksSource& source) {
  const auto& layer = source.layer;
  if (layer.kind != SiteLayerKind::Terrain || layer.key.empty() || layer.path.empty() || !layer.terrain ||
      layer.terrain->role != SiteTerrainRole::Ground || !layer.terrain->raster ||
      layer.fingerprint.digest.size() != 64 || layer.fingerprint.byteSize == 0 ||
      layer.axisOrder != SiteAxisOrder::EastingNorthingHeight ||
      !std::ranges::all_of(source.cropPixelCenterTransformMetres, [](double value) { return std::isfinite(value); }) ||
      NormalizeSiteReference(layer.verticalReference).empty() ||
      (!CompatibleSiteHeights(frame.verticalReference, layer.verticalReference) && !layer.heightConversion))
    throw std::invalid_argument("The cut and fill report requires two qualified ground crop snapshots.");
  // Apply the same unit, reference and conversion checks as terrain placement.
  (void)BuildSiteLayerTransform(frame, layer);

  const auto& terrain = *layer.terrain;
  const auto& window = terrain.window;
  const auto& raster = *terrain.raster;
  const auto& fingerprint = layer.fingerprint;
  const double offsetMetres = layer.heightConversion ? layer.heightConversion->offsetMetres : 0.0;
  const auto path = InputReference(file, layer.path);
  return {{"layerKey", layer.key}, {"name", layer.name}, {"path", path}, {"role", "ground"},
      {"cropFingerprint", {{"sha256", fingerprint.digest}, {"sourceFileByteSize", fingerprint.byteSize},
                           {"scope", "VSR GeoTIFF crop 1"}}},
      {"horizontalReference", layer.horizontalReference}, {"verticalReference", layer.verticalReference},
      {"horizontalMetresPerUnit", layer.metresPerUnit}, {"elevationMetresPerUnit", *terrain.metresPerElevationUnit},
      {"heightOffsetToSiteDatumMetres", offsetMetres},
      {"heightConversionMethod", layer.heightConversion ? Json(layer.heightConversion->method) : Json(nullptr)},
      {"window", {{"x", window.x}, {"y", window.y}, {"width", window.width}, {"height", window.height}}},
      {"raster", {{"width", raster.width}, {"height", raster.height}, {"tileWidth", raster.tileWidth},
                  {"tileHeight", raster.tileHeight}, {"pixelIsPoint", raster.pixelIsPoint},
                  {"hasNoData", raster.hasNoData}, {"noData", raster.noData ? Json(*raster.noData) : Json(nullptr)},
                  {"pixelCenterTransformNativeUnits", raster.projectedFromSample}}},
      {"cropPixelCenterTransformMetres", source.cropPixelCenterTransformMetres}};
}

Json Quantities(const geometry::TerrainEarthworksCell& cell) {
  const std::array quantities{cell.boundaryAreaSquareMetres, cell.coveredAreaSquareMetres,
                              cell.unknownAreaSquareMetres, cell.cutCubicMetres, cell.fillCubicMetres};
  if (!std::ranges::all_of(quantities, [](double value) { return std::isfinite(value) && value >= 0.0; }) ||
      (cell.coveredAreaSquareMetres > 0.0 && !std::isfinite(cell.meanDifferenceMetres)))
    throw std::invalid_argument("The cut and fill report contains invalid quantities.");
  return {{"boundaryAreaSquareMetres", cell.boundaryAreaSquareMetres},
      {"coveredAreaSquareMetres", cell.coveredAreaSquareMetres}, {"unknownAreaSquareMetres", cell.unknownAreaSquareMetres},
      {"cutCubicMetres", cell.cutCubicMetres}, {"fillCubicMetres", cell.fillCubicMetres},
      {"netCubicMetres", cell.fillCubicMetres - cell.cutCubicMetres},
      {"meanDifferenceMetres", cell.coveredAreaSquareMetres > 0.0 ? Json(cell.meanDifferenceMetres) : Json(nullptr)}};
}

} // namespace

void SaveTerrainEarthworksReport(const fs::path& path, const geometry::TerrainEarthworksResult& result,
    const SiteFrame& frame, const EarthworksSource& existing, const EarthworksSource& proposed,
    std::stop_token stop) {
  checkModelImportCancellation(stop);
  const auto& settings = result.settings;
  if (existing.layer.key == proposed.layer.key || NormalizeSiteReference(frame.verticalReference).empty() ||
      result.width == 0 || result.height == 0 || result.cells.size() != uint64_t(result.width) * result.height ||
      settings.boundaryMetres.size() < 3 || !std::isfinite(settings.cellSizeMetres) || settings.cellSizeMetres <= 0.0 ||
      !std::isfinite(settings.toleranceMetres) || settings.toleranceMetres < 0.0)
    throw std::invalid_argument("The cut and fill report requires a comparison with qualified inputs and a valid grid.");

  const auto file = ReportFile(path);
  const Json metadata{{"format", "VulkanSceneRendererTerrainEarthworks"}, {"version", 1},
      {"siteFrame", {{"horizontalReference", frame.horizontalReference}, {"verticalReference", frame.verticalReference},
                     {"originMetres", frame.originMetres}, {"projectXAngleDegrees", frame.projectXAngleDegrees}}},
      {"sources", {{"existing", SourceMetadata(file, frame, existing)}, {"proposed", SourceMetadata(file, frame, proposed)}}},
      {"settings", {{"boundaryEastNorthMetres", settings.boundaryMetres}, {"cellSizeMetres", settings.cellSizeMetres},
                    {"toleranceMetres", settings.toleranceMetres}}},
      {"grid", {{"originEastNorthMetres", result.originMetres}, {"width", result.width}, {"height", result.height},
                 {"originConvention", "Southwest corner of the first cell"},
                 {"cellOrder", "Row-major from the southwest, columns eastward and rows northward"}}},
      {"conventions", {{"cropAffine", "Pixel-centre coefficients E0, Ecol, Erow, N0, Ncol, Nrow"},
          {"difference", "Proposed minus existing in metres. Cut is negative depth and fill is positive depth."},
          {"volume", "Cut and fill are positive magnitudes in cubic metres. Net is fill minus cut."},
          {"area", "Planimetric projected square metres"},
          {"interpolation", "Original samples triangulated from upper left to lower right in each complete raster cell"},
          {"boundary", "Clip the source triangles to each reporting cell and to the site boundary, including partial cells"},
          {"coverage", "Both source rasters need four valid corner samples in their contributing cells. "
                       "NoData and areas outside either sample-centre extent are unknown."},
          {"tolerance", "Ignore depths at or within the threshold. Integrate the full signed depth outside it."},
          {"meanDifference", "Area-weighted signed depth over covered ground before tolerance, or null if uncovered"}}},
      {"totals", Quantities(result.totals)}};

  // Stream the row-major grid so large reports need only a small write buffer.
  auto header = metadata.dump(2);
  header.resize(header.size() - 2); // Remove the final newline and closing brace.
  streamFileAtomically(file, [&](const auto& write) {
    write(header);
    write(",\n  \"cells\": [\n");
    constexpr size_t chunkBytes = 64 * 1024;
    std::string chunk;
    chunk.reserve(chunkBytes);
    for (size_t index = 0; index < result.cells.size(); ++index) {
      checkModelImportCancellation(stop);
      if (index != 0) chunk.append(",\n");
      chunk.append("    ");
      chunk.append(Quantities(result.cells[index]).dump());
      if (chunk.size() >= chunkBytes) {
        write(chunk);
        chunk.clear();
      }
    }
    chunk.append("\n  ]\n}\n");
    checkModelImportCancellation(stop);
    write(chunk);
  });
}

} // namespace container::util
