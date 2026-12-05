#include "Container/utility/SiteReferenceFrame.h"
#include "Container/utility/NeuralCaptureSiteLayer.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <ranges>
#include <stdexcept>
#include <unordered_map>

namespace container::util {
namespace {

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Site reference: " + std::string(reason));
}

[[nodiscard]] bool Finite(const SitePoint& point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

[[nodiscard]] bool SiteSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

[[nodiscard]] bool SafeText(std::string_view text, size_t maximum, bool allowEmpty = false) {
  return (allowEmpty || !text.empty()) && text.size() <= maximum &&
      std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

void ValidateFingerprint(const ContentFingerprint& value) {
  if (value.byteSize == 0 || value.digest.size() != 64 ||
      !std::ranges::all_of(value.digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    Invalid("a source witness requires a nonempty file and a lowercase SHA-256 digest");
}

struct Rotation {
  double cosine;
  double sine;
};

[[nodiscard]] Rotation SiteRotation(double degrees) {
  const double angle = std::remainder(degrees, 360.0);
  if (angle == 0.0) return {1.0, 0.0};
  if (angle == 90.0) return {0.0, 1.0};
  if (angle == -90.0) return {0.0, -1.0};
  if (std::abs(angle) == 180.0) return {-1.0, 0.0};
  const double radians = angle * (std::numbers::pi / 180.0);
  return {std::cos(radians), std::sin(radians)};
}

// Used in both directions: the orthogonal two-dimensional map includes
// renderer Z pointing south when the project X angle is zero.
[[nodiscard]] std::array<double, 2> RotateHorizontal(Rotation rotation, double first, double second) {
  return {std::fma(rotation.cosine, first, rotation.sine * second),
          std::fma(rotation.sine, first, -rotation.cosine * second)};
}

[[nodiscard]] std::array<size_t, 2> EastNorthAxisOrder(SiteAxisOrder order) {
  switch (order) {
  case SiteAxisOrder::EastingNorthingHeight: return {0, 1};
  case SiteAxisOrder::NorthingEastingHeight: return {1, 0};
  }
  Invalid("unknown site layer axis order");
}

void ValidateLayerCoordinates(const SiteFrame& frame, const SiteLayer& layer) {
  if (!SafeText(layer.horizontalReference, 1024) ||
      NormalizeSiteReference(layer.horizontalReference) != NormalizeSiteReference(frame.horizontalReference))
    Invalid("layer and site need the same named projected horizontal reference");
  if (!SafeText(layer.verticalReference, 1024, true))
    Invalid("invalid layer height reference");
  if (!std::isfinite(layer.metresPerUnit) || layer.metresPerUnit <= 0.0)
    Invalid("site layer units require a positive finite metre scale");
  if (layer.terrain && (!layer.terrain->metresPerElevationUnit ||
      !std::isfinite(*layer.terrain->metresPerElevationUnit) || *layer.terrain->metresPerElevationUnit <= 0.0))
    Invalid("terrain requires a positive finite elevation metre scale");
  if (layer.heightConversion &&
      (!std::isfinite(layer.heightConversion->offsetMetres) ||
       !SafeText(layer.heightConversion->method, 4096) ||
       std::ranges::all_of(layer.heightConversion->method, SiteSpace)))
    Invalid("a height conversion requires a finite offset and a documented method");
}

[[nodiscard]] double QualifiedHeightOffset(const SiteFrame& frame, const SiteLayer& layer) {
  if (!layer.heightConversion || NormalizeSiteReference(frame.verticalReference).empty() ||
      NormalizeSiteReference(layer.verticalReference).empty())
    return 0.0;
  return layer.heightConversion->offsetMetres;
}

[[nodiscard]] bool MatchesReceipt(const SiteMatrix& actual, const SiteMatrix& expected,
                                  const SiteFrame& frame, const SiteLayer& layer) {
  // Small library trigonometry differences can be amplified by a large site
  // origin even when its rotated translation is close to zero.
  constexpr double tolerance = 8.0 * std::numeric_limits<double>::epsilon();
  const double translationScale = (std::max)({std::abs(frame.originMetres[0]),
      std::abs(frame.originMetres[1]), std::abs(frame.originMetres[2]),
      std::abs(QualifiedHeightOffset(frame, layer))});
  for (size_t index = 0; index < actual.size(); ++index) {
    if (!std::isfinite(actual[index])) return false;
    if (index % 4 == 3) {
      if (actual[index] != expected[index]) return false;
    } else {
      const double magnitude = (std::max)(std::abs(expected[index]),
          index < 12 ? layer.metresPerUnit : translationScale);
      if (std::abs(actual[index] - expected[index]) > tolerance * magnitude)
        return false;
    }
  }
  return true;
}

} // namespace

bool CompatibleSiteHeights(std::string_view first, std::string_view second) {
  const auto normalized = NormalizeSiteReference(first);
  return !normalized.empty() && normalized == NormalizeSiteReference(second);
}

bool CanDocumentSiteHeightConversion(const SiteFrame& frame, const SiteLayer& layer) {
  const auto siteDatum = NormalizeSiteReference(frame.verticalReference);
  const auto sourceDatum = NormalizeSiteReference(layer.verticalReference);
  return !layer.map && layer.kind != SiteLayerKind::NeuralCapture &&
      !siteDatum.empty() && !sourceDatum.empty() && siteDatum != sourceDatum;
}

bool IsRigidSiteTransform(const SiteMatrix& matrix) {
  if (!std::ranges::all_of(matrix, [](double value) { return std::isfinite(value); }) ||
      matrix[3] != 0.0 || matrix[7] != 0.0 || matrix[11] != 0.0 || matrix[15] != 1.0)
    return false;

  constexpr double tolerance = 1e-8;
  for (size_t column = 0; column < 3; ++column) {
    for (size_t other = column; other < 3; ++other) {
      double dot = 0.0;
      for (size_t row = 0; row < 3; ++row)
        dot += matrix[4 * column + row] * matrix[4 * other + row];
      if (!(std::abs(dot - (column == other ? 1.0 : 0.0)) <= tolerance))
        return false;
    }
  }
  const double determinant =
      matrix[0] * (matrix[5] * matrix[10] - matrix[6] * matrix[9]) +
      matrix[1] * (matrix[6] * matrix[8] - matrix[4] * matrix[10]) +
      matrix[2] * (matrix[4] * matrix[9] - matrix[5] * matrix[8]);
  return determinant > 0.0;
}

void ValidateSiteFrame(const SiteFrame& frame) {
  if (!SafeText(frame.horizontalReference, 1024) ||
      NormalizeSiteReference(frame.horizontalReference).empty())
    Invalid("a site frame needs a named projected horizontal reference");
  if (!SafeText(frame.verticalReference, 1024, true))
    Invalid("invalid site height reference");
  if (!Finite(frame.originMetres) || !std::isfinite(frame.projectXAngleDegrees))
    Invalid("site origin and orientation must be finite");
}

SitePoint SiteCoordinates(const SiteFrame& frame, SitePoint project) {
  ValidateSiteFrame(frame);
  if (!Finite(project)) Invalid("project coordinates must be finite");
  const auto [east, north] = RotateHorizontal(SiteRotation(frame.projectXAngleDegrees), project[0], project[2]);
  const SitePoint result{frame.originMetres[0] + east, frame.originMetres[1] + north,
                         frame.originMetres[2] + project[1]};
  if (!Finite(result)) Invalid("site coordinates exceed the finite numeric range");
  return result;
}

SitePoint ProjectCoordinates(const SiteFrame& frame, SitePoint enh) {
  ValidateSiteFrame(frame);
  if (!Finite(enh)) Invalid("site coordinates must be finite");
  const auto [x, z] = RotateHorizontal(SiteRotation(frame.projectXAngleDegrees),
      enh[0] - frame.originMetres[0], enh[1] - frame.originMetres[1]);
  const SitePoint result{x, enh[2] - frame.originMetres[2], z};
  if (!Finite(result)) Invalid("project coordinates exceed the finite numeric range");
  return result;
}

SiteMatrix BuildSiteLayerTransform(const SiteFrame& frame, const SiteLayer& layer) {
  if (layer.kind == SiteLayerKind::NeuralCapture) return BuildSiteNeuralCaptureTransform(frame, layer);
  ValidateSiteFrame(frame);
  ValidateLayerCoordinates(frame, layer);
  const auto [eastAxis, northAxis] = EastNorthAxisOrder(layer.axisOrder);
  const auto rotation = SiteRotation(frame.projectXAngleDegrees);
  const auto [x, z] = RotateHorizontal(rotation, -frame.originMetres[0], -frame.originMetres[1]);
  const auto scale = layer.metresPerUnit;
  SiteMatrix matrix{};
  matrix[4 * eastAxis] = rotation.cosine * scale;
  matrix[4 * eastAxis + 2] = rotation.sine * scale;
  matrix[4 * northAxis] = rotation.sine * scale;
  matrix[4 * northAxis + 2] = -rotation.cosine * scale;
  matrix[9] = layer.terrain ? *layer.terrain->metresPerElevationUnit : scale;
  matrix[12] = x;
  matrix[13] = QualifiedHeightOffset(frame, layer) - frame.originMetres[2];
  matrix[14] = z;
  matrix[15] = 1.0;
  if (!std::ranges::all_of(matrix, [](double value) { return std::isfinite(value); }))
    Invalid("site layer placement exceeds the finite numeric range");
  return matrix;
}

SiteResidual CompareSitePoint(const SiteFrame& frame, const SiteLayer& layer,
    SitePoint projectMetres, SitePoint layerCoordinates, std::string_view projectVerticalReference) {
  if (layer.kind == SiteLayerKind::NeuralCapture) Invalid("use the capture's surveyed control residuals");
  ValidateSiteFrame(frame);
  ValidateLayerCoordinates(frame, layer);
  if (!Finite(projectMetres) || !Finite(layerCoordinates)) Invalid("control point coordinates must be finite");
  const auto [eastAxis, northAxis] = EastNorthAxisOrder(layer.axisOrder);
  const auto [east, north] = RotateHorizontal(SiteRotation(frame.projectXAngleDegrees),
                                               projectMetres[0], projectMetres[2]);
  const SitePoint projectAtSite{frame.originMetres[0] + east, frame.originMetres[1] + north,
                                frame.originMetres[2] + projectMetres[1]};
  const SitePoint layerAtSite{layerCoordinates[eastAxis] * layer.metresPerUnit,
      layerCoordinates[northAxis] * layer.metresPerUnit,
      std::fma(layerCoordinates[2], layer.metresPerUnit, QualifiedHeightOffset(frame, layer))};
  if (!Finite(projectAtSite) || !Finite(layerAtSite))
    Invalid("control point coordinates exceed the finite site range");
  const double deltaEast = std::fma(layerCoordinates[eastAxis], layer.metresPerUnit, -frame.originMetres[0]) - east;
  const double deltaNorth = std::fma(layerCoordinates[northAxis], layer.metresPerUnit, -frame.originMetres[1]) - north;
  SiteResidual result{.deltaEastMetres = deltaEast, .deltaNorthMetres = deltaNorth,
                      .horizontalMetres = std::hypot(deltaEast, deltaNorth)};
  if (!std::isfinite(result.horizontalMetres)) Invalid("horizontal residual exceeds the finite numeric range");

  const auto siteHeight = NormalizeSiteReference(frame.verticalReference);
  const auto projectHeight = NormalizeSiteReference(projectVerticalReference);
  const auto layerHeight = NormalizeSiteReference(layer.verticalReference);
  if (siteHeight.empty()) {
    result.verticalDiagnostic = "Site height reference is unknown.";
  } else if (projectHeight.empty()) {
    result.verticalDiagnostic = "Project point height reference is unknown.";
  } else if (projectHeight != siteHeight) {
    result.verticalDiagnostic = "Project point and site use different height references.";
  } else if (layerHeight.empty()) {
    result.verticalDiagnostic = "Layer height reference is unknown.";
  } else if (layerHeight != siteHeight && !layer.heightConversion) {
    result.verticalDiagnostic = "Layer and site use different height references without a documented conversion.";
  } else {
    const double elevationScale = layer.terrain ? *layer.terrain->metresPerElevationUnit : layer.metresPerUnit;
    const double height = std::fma(layerCoordinates[2], elevationScale, -frame.originMetres[2]);
    const double residual = (height - projectMetres[1]) + QualifiedHeightOffset(frame, layer);
    if (!std::isfinite(residual)) Invalid("vertical residual exceeds the finite numeric range");
    result.verticalMetres = residual;
    if (layer.heightConversion) result.verticalDiagnostic = layer.heightConversion->method;
  }
  return result;
}

void ValidateSiteWorkspace(const SiteWorkspace& workspace) {
  ValidateSiteFrame(workspace.frame);
  if (workspace.layers.size() > kMaxSiteLayers || workspace.checks.size() > kMaxSiteChecks)
    Invalid("too many site layers or control checks");

  std::unordered_map<std::string_view, const SiteLayer*> layers;
  size_t terrainSamples = 0;
  for (const auto& layer : workspace.layers) {
    if (!SafeText(layer.key, 128) || !layers.try_emplace(layer.key, &layer).second ||
        !SafeText(layer.name, 512, true))
      Invalid("site layer keys must be unique and nonempty and names must be valid");
    if (layer.kind != SiteLayerKind::Terrain && layer.kind != SiteLayerKind::Imagery &&
        layer.kind != SiteLayerKind::Survey && layer.kind != SiteLayerKind::Vector &&
        layer.kind != SiteLayerKind::Geology && layer.kind != SiteLayerKind::NeuralCapture)
      Invalid("unknown site layer kind");
    if (layer.path.empty() || layer.path.filename().empty() ||
        layer.path.filename() == "." || layer.path.filename() == "..")
      Invalid("a site layer needs a file path");
    ValidateFingerprint(layer.fingerprint);
    if (layer.kind == SiteLayerKind::NeuralCapture) {
      ValidateSiteNeuralCapture(workspace.frame, layer);
      continue;
    }
    if (layer.neuralCapture) Invalid("capture metadata requires a neural capture layer");
    if (layer.kind == SiteLayerKind::Geology) {
      const auto horizontal = NormalizeSiteReference(layer.horizontalReference);
      if (layer.axisOrder != SiteAxisOrder::EastingNorthingHeight || layer.metresPerUnit != 1.0 ||
          NormalizeSiteReference(layer.verticalReference).empty() ||
          (horizontal.starts_with("EPSG:") && !IsSiteMapEpsgLabel(horizontal)))
        Invalid("geology links need projected ENH metre coordinates and a named height reference");
    }
    if (layer.kind == SiteLayerKind::Vector && !layer.map)
      Invalid("a vector layer needs map presentation settings");
    if (const auto& map = layer.map) {
      if ((layer.kind != SiteLayerKind::Imagery && layer.kind != SiteLayerKind::Vector) ||
          layer.terrain || layer.axisOrder != SiteAxisOrder::EastingNorthingHeight ||
          layer.metresPerUnit != 1.0 || !layer.verticalReference.empty() || layer.heightConversion)
        Invalid("map overlays need horizontal easting/northing coordinates in metres");
      if (!IsSiteMapEpsgLabel(NormalizeSiteReference(layer.horizontalReference)))
        Invalid("map overlays need a projected EPSG reference");
      if (map->regionalGeology && layer.kind != SiteLayerKind::Vector)
        Invalid("regional geology context needs a vector overlay");
      if (!std::isfinite(map->opacity) || map->opacity < 0.0 || map->opacity > 1.0 ||
          !SafeText(map->sourceDate, 128, true) || !SafeText(map->sourceScale, 128, true))
        Invalid("invalid site map appearance or source metadata");
    }
    if (layer.terrain) {
      const auto& terrain = *layer.terrain;
      if (layer.kind != SiteLayerKind::Terrain || layer.axisOrder != SiteAxisOrder::EastingNorthingHeight ||
          (terrain.role != SiteTerrainRole::Ground && terrain.role != SiteTerrainRole::Surface) || !terrain.raster)
        Invalid("a terrain raster needs its DTM or DSM role, georeference and easting/northing axis order");
      const auto& raster = *terrain.raster;
      const auto& window = terrain.window;
      const auto& affine = raster.projectedFromSample;
      const double determinant = affine[1] * affine[5] - affine[2] * affine[4];
      if (!raster.width || !raster.height || !raster.tileWidth || !raster.tileHeight ||
          !std::ranges::all_of(affine, [](double value) { return std::isfinite(value); }) ||
          !std::isfinite(determinant) || determinant == 0.0 ||
          (raster.noData && (!raster.hasNoData || !std::isfinite(*raster.noData))) ||
          window.width < 2 || window.height < 2 || window.width > kMaxSiteTerrainEdge ||
          window.height > kMaxSiteTerrainEdge || window.x >= raster.width || window.y >= raster.height ||
          window.width > raster.width - window.x || window.height > raster.height - window.y)
        Invalid("the terrain crop or raster metadata is invalid");
      terrainSamples += size_t(window.width) * window.height;
      if (terrainSamples > kMaxSiteTerrainSamples) Invalid("the workspace exceeds its terrain sample budget");
    }
    if (!MatchesReceipt(layer.projectFromSource, BuildSiteLayerTransform(workspace.frame, layer),
                        workspace.frame, layer))
      Invalid("the stored site layer transform does not match its registration");
  }
  if (const auto& selection = workspace.mapSelection) {
    const auto& en = selection->eastNorthMetres;
    const auto projected = ProjectCoordinates(workspace.frame, {en[0], en[1], workspace.frame.originMetres[2]});
    if (!Finite(projected) || selection->layerKey.empty() != selection->featureKey.empty())
      Invalid("invalid site map selection");
    if (!selection->layerKey.empty()) {
      const auto layer = layers.find(selection->layerKey);
      if (layer == layers.end() || layer->second->kind != SiteLayerKind::Vector ||
          !SafeText(selection->featureKey, 2048))
        Invalid("a selected map feature needs its registered vector layer and identifier");
    }
    if (!selection->terrainLayerKey.empty()) {
      const auto layer = layers.find(selection->terrainLayerKey);
      if (layer == layers.end() || !layer->second->terrain)
        Invalid("a linked terrain map selection needs its registered terrain layer");
    }
  }
  if (const auto& section = workspace.section) {
    if (!std::isfinite(section->surveyHalfWidthMetres) || section->surveyHalfWidthMetres < 0.0)
      Invalid("a site section survey corridor needs a finite, non-negative half-width");
    if (!std::isfinite(section->geologyHalfWidthMetres) || section->geologyHalfWidthMetres < 0.0)
      Invalid("a site section geology corridor needs a finite, non-negative half-width");
    const auto layer = layers.find(section->terrainLayerKey);
    if (layer == layers.end() || !layer->second->terrain)
      Invalid("a site section needs a registered terrain crop");
    const auto project = [&](const std::array<double, 2>& endpoint) {
      return ProjectCoordinates(workspace.frame, {endpoint[0], endpoint[1], workspace.frame.originMetres[2]});
    };
    const auto start = project(section->startEastNorthMetres);
    const auto end = project(section->endEastNorthMetres);
    const double length = std::hypot(end[0] - start[0], end[2] - start[2]);
    if (!Finite(start) || !Finite(end) || !std::isfinite(length) || length < 1e-6)
      Invalid("a site section needs two distinct, finite endpoints");
  }
  for (const auto& check : workspace.checks) {
    const auto layer = layers.find(check.layerKey);
    if (!SafeText(check.name, 512) || layer == layers.end() || layer->second->kind == SiteLayerKind::Geology ||
        layer->second->kind == SiteLayerKind::NeuralCapture ||
        !Finite(check.projectMetres) || !Finite(check.layerCoordinates))
      Invalid("a control check needs a name, a known layer and finite coordinates");
    ValidateFingerprint(check.layerFingerprint);
    const bool hasIfc = !check.ifcSourceKey.empty();
    if (hasIfc != check.ifcFingerprint.has_value() || hasIfc != check.ifcProjectFromSourceMetres.has_value())
      Invalid("an IFC control check needs the source key, revision and placement witness together");
    if (hasIfc) {
      if (!SafeText(check.ifcSourceKey, 128) || !IsRigidSiteTransform(*check.ifcProjectFromSourceMetres))
        Invalid("invalid IFC control check source or placement witness");
      ValidateFingerprint(*check.ifcFingerprint);
    }
    (void)CompareSitePoint(workspace.frame, *layer->second, check.projectMetres,
                          check.layerCoordinates, workspace.frame.verticalReference);
  }
}

} // namespace container::util
