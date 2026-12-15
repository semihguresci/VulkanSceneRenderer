#include "Container/utility/IfcFederationWorkspace.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "BimCoordinationJson.h"
#include "BimTakeoffJson.h"
#include "BoundedJson.h"
#include "NeuralCaptureSiteLayerJson.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace std::string_view_literals;

constexpr auto kFormat = "VulkanSceneRendererIfcFederation"sv;
constexpr uint32_t kFederationVersion = 1;
constexpr uint32_t kSiteVersion = 2;
constexpr uint32_t kTerrainVersion = 3;
constexpr uint32_t kSectionVersion = 4;
constexpr uint32_t kMapVersion = 5;
constexpr uint32_t kGeologyVersion = 6;
constexpr uint32_t kNeuralCaptureVersion = 7;
constexpr uint32_t kRadianceFieldPlacementVersion = 8;
constexpr uint32_t kGaussianTilesVersion = 9;
constexpr uint32_t kCaptureExclusionRegionsVersion = 10;
constexpr uint32_t kCaptureViewVersion = 11;
constexpr uint32_t kTerrainMapSelectionVersion = 12;
constexpr uint32_t kTakeoffVersion = 13;
constexpr uint32_t kCoordinationVersion = 14;
constexpr size_t kMaxLegacyWorkspaceBytes = 2 * 1024 * 1024;
constexpr size_t kMaxNeuralWorkspaceBytes = 16 * 1024 * 1024;
constexpr size_t kMaxNeuralMetadataBytes = 8 * 1024 * 1024;
constexpr size_t kMaxPathBytes = 32768;
constexpr size_t kMaxKeyBytes = 128;
constexpr size_t kMaxNameBytes = 512;
constexpr size_t kMaxReferenceBytes = 1024;
constexpr size_t kMaxEvidenceBytes = 4096;
constexpr std::array kUnitEvidence{"unknown"sv, "ifc"sv, "manual"sv};
constexpr std::array kCoordinateEvidence{"unknown"sv, "sharedEngineering"sv, "ifcMapConversion"sv, "manual"sv};
constexpr std::array kSiteLayerKinds{"terrain"sv, "imagery"sv, "survey"sv, "vector"sv, "geology"sv, "neuralCapture"sv};
constexpr std::array kSiteAxisOrders{"eastingNorthingHeight"sv, "northingEastingHeight"sv};
constexpr std::array kTerrainRoles{"ground"sv, "surface"sv};

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("IFC federation workspace: " + std::string(reason));
}

[[nodiscard]] bool SafeText(std::string_view text, size_t limit, bool allowEmpty = false) {
  return (allowEmpty || !text.empty()) && text.size() <= limit &&
      std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

[[nodiscard]] std::string GenericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

[[nodiscard]] bool DrivePrefix(std::string_view text) {
  if (text.size() < 2 || text[1] != ':') return false;
  const char prefix = text.front();
  return (prefix >= 'A' && prefix <= 'Z') || (prefix >= 'a' && prefix <= 'z');
}

[[nodiscard]] bool AbsoluteSpelling(std::string_view text) {
  return text.starts_with('/') || (DrivePrefix(text) && text.size() > 2 && text[2] == '/');
}

void ValidatePath(const fs::path& path) {
  const auto text = GenericPath(path);
  if (!SafeText(text, kMaxPathBytes) || path.filename().empty() ||
      path.filename() == "." || path.filename() == ".." ||
      ((path.has_root_name() || DrivePrefix(text)) && !AbsoluteSpelling(text)))
    Invalid("expected a complete file path or a relative filename");
}

[[nodiscard]] fs::path ResolvePath(const fs::path& path, const fs::path& directory) {
  // Retain a rooted path from another OS as a relinking reference.
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path))) return path;
  return (directory / path).lexically_normal();
}

[[nodiscard]] std::string StorePath(const fs::path& path, const fs::path& directory) {
  auto resolved = ResolvePath(path, directory);
  if (!resolved.is_absolute()) return GenericPath(resolved);
  const auto relative = resolved.lexically_relative(directory);
  return GenericPath(relative.empty() ? resolved : relative);
}

[[nodiscard]] bool HasExtension(const fs::path& path, std::string_view wanted) {
  auto extension = GenericPath(path.extension());
  std::ranges::transform(extension, extension.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return extension == wanted;
}

[[nodiscard]] fs::path WorkspaceFile(const fs::path& path) {
  ValidatePath(path);
  if (!HasExtension(path, ".vsrfederation")) Invalid("choose a .vsrfederation file");
  if (!path.is_absolute() && AbsoluteSpelling(GenericPath(path)))
    Invalid("the workspace destination is on an unavailable root");
  return fs::absolute(path).lexically_normal();
}

void ValidateFingerprint(const ContentFingerprint& fingerprint) {
  if (fingerprint.byteSize == 0 || fingerprint.digest.size() != 64 ||
      !std::ranges::all_of(fingerprint.digest, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
      }))
    Invalid("a nonempty IFC revision requires a lowercase SHA-256 fingerprint");
}

template <typename Enum, size_t Count>
[[nodiscard]] std::string_view EnumName(Enum value, const std::array<std::string_view, Count>& names) {
  const auto index = static_cast<size_t>(value);
  if (index >= names.size()) Invalid("unknown workspace enumeration value");
  return names[index];
}

template <typename Enum, size_t Count>
[[nodiscard]] Enum ReadEnum(const Json& value, const std::array<std::string_view, Count>& names) {
  const auto& name = value.get_ref<const std::string&>();
  const auto found = std::ranges::find(names, name);
  if (found == names.end()) Invalid("unknown workspace enumeration value");
  return static_cast<Enum>(found - names.begin());
}

void Fields(const Json& value, size_t count) {
  if (!value.is_object() || value.size() != count) Invalid("unexpected JSON fields");
}

[[nodiscard]] Json WriteFingerprint(const ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

[[nodiscard]] ContentFingerprint ReadFingerprint(const Json& value) {
  Fields(value, 2);
  const auto& size = value.at("byteSize");
  if (!size.is_number_unsigned()) Invalid("a source byte count must be unsigned");
  return {value.at("sha256").get<std::string>(), size.get<uint64_t>()};
}

template <typename T>
[[nodiscard]] Json WriteOptional(const std::optional<T>& value) {
  return value ? Json(*value) : Json(nullptr);
}

[[nodiscard]] double ReadNumber(const Json& value) {
  if (!value.is_number()) Invalid("expected a numeric workspace value");
  return value.get<double>();
}

[[nodiscard]] uint32_t ReadRasterIndex(const Json& value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > UINT32_MAX)
    Invalid("invalid terrain raster dimension or index");
  return value.get<uint32_t>();
}

[[nodiscard]] std::optional<double> ReadScale(const Json& value) {
  return value.is_null() ? std::nullopt : std::optional{ReadNumber(value)};
}

template <size_t Count>
[[nodiscard]] std::array<double, Count> ReadNumbers(const Json& value) {
  if (!value.is_array() || value.size() != Count) Invalid("invalid numeric array length");
  std::array<double, Count> result;
  for (size_t index = 0; index < result.size(); ++index)
    result[index] = ReadNumber(value[index]);
  return result;
}

[[nodiscard]] std::optional<SiteMatrix> ReadMatrix(const Json& value) {
  return value.is_null() ? std::nullopt : std::optional{ReadNumbers<16>(value)};
}

[[nodiscard]] fs::path ReadSourcePath(const Json& value, const fs::path& directory) {
  const auto& storedPath = value.get_ref<const std::string&>();
  if (!SafeText(storedPath, kMaxPathBytes)) Invalid("invalid source path");
  const auto path = pathFromUtf8(storedPath);
  ValidatePath(path);
  return ResolvePath(path, directory);
}

[[nodiscard]] Json WriteSource(const IfcFederationSource& source, const fs::path& directory,
                               bool includeSiteReferences) {
  Json encoded{{"key", source.key}, {"name", source.name}, {"path", StorePath(source.path, directory)},
          {"fingerprint", WriteFingerprint(source.fingerprint)}, {"visible", source.visible},
          {"metresPerSourceUnit", WriteOptional(source.metresPerSourceUnit)},
          {"unitEvidence", EnumName(source.unitEvidence, kUnitEvidence)},
          {"coordinateEvidence", EnumName(source.coordinateEvidence, kCoordinateEvidence)},
          {"coordinateReference", source.coordinateReference},
          {"projectFromSourceMeters", WriteOptional(source.projectFromSourceMeters)},
          {"evidenceNote", source.evidenceNote}};
  if (includeSiteReferences) {
    encoded["horizontalReference"] = source.horizontalReference;
    encoded["verticalReference"] = source.verticalReference;
    encoded["mapMetresPerUnit"] = WriteOptional(source.mapMetresPerUnit);
    encoded["axisOrder"] = "ifcEngineeringXYZ";
    encoded["mapAxisOrder"] = source.mapMetresPerUnit ? Json("eastingNorthingHeight") : Json(nullptr);
  }
  return encoded;
}

[[nodiscard]] IfcFederationSource ReadSource(const Json& value, const fs::path& directory,
                                             bool includeSiteReferences) {
  Fields(value, includeSiteReferences ? 16 : 11);
  IfcFederationSource source{
      .key = value.at("key").get<std::string>(),
      .name = value.at("name").get<std::string>(),
      .path = ReadSourcePath(value.at("path"), directory),
      .fingerprint = ReadFingerprint(value.at("fingerprint")),
      .visible = value.at("visible").get<bool>(),
      .metresPerSourceUnit = ReadScale(value.at("metresPerSourceUnit")),
      .unitEvidence = ReadEnum<IfcFederationUnitEvidence>(value.at("unitEvidence"), kUnitEvidence),
      .coordinateEvidence = ReadEnum<IfcFederationCoordinateEvidence>(value.at("coordinateEvidence"), kCoordinateEvidence),
      .coordinateReference = value.at("coordinateReference").get<std::string>(),
      .projectFromSourceMeters = ReadMatrix(value.at("projectFromSourceMeters")),
      .evidenceNote = value.at("evidenceNote").get<std::string>(),
  };
  if (includeSiteReferences) {
    source.horizontalReference = value.at("horizontalReference").get<std::string>();
    source.verticalReference = value.at("verticalReference").get<std::string>();
    source.mapMetresPerUnit = ReadScale(value.at("mapMetresPerUnit"));
    const auto& mapAxisOrder = value.at("mapAxisOrder");
    if (value.at("axisOrder") != "ifcEngineeringXYZ" ||
        (source.mapMetresPerUnit ? mapAxisOrder != "eastingNorthingHeight" : !mapAxisOrder.is_null()))
      Invalid("unsupported IFC site or map axis order");
  }
  return source;
}

[[nodiscard]] Json WriteSelection(const IfcFederationSelection& selected) {
  return {{"sourceKey", selected.sourceKey}, {"fingerprint", WriteFingerprint(selected.fingerprint)},
          {"ifcGuid", selected.ifcGuid}, {"ifcSourceId", selected.ifcSourceId}};
}

[[nodiscard]] IfcFederationSelection ReadSelection(const Json& value) {
  Fields(value, 4);
  return {.sourceKey = value.at("sourceKey").get<std::string>(),
          .fingerprint = ReadFingerprint(value.at("fingerprint")),
          .ifcGuid = value.at("ifcGuid").get<std::string>(),
          .ifcSourceId = value.at("ifcSourceId").get<std::string>()};
}

[[nodiscard]] Json WriteTerrain(const SiteTerrainSettings& terrain) {
  const auto& window = terrain.window;
  const auto& raster = *terrain.raster;
  return {{"role", EnumName(terrain.role, kTerrainRoles)},
      {"window", {window.x, window.y, window.width, window.height}},
      {"visible", terrain.visible}, {"metresPerElevationUnit", *terrain.metresPerElevationUnit},
      {"raster", {{"width", raster.width}, {"height", raster.height},
          {"tileWidth", raster.tileWidth}, {"tileHeight", raster.tileHeight},
          {"projectedFromSample", raster.projectedFromSample}, {"pixelIsPoint", raster.pixelIsPoint},
          {"hasNoData", raster.hasNoData}, {"noData", WriteOptional(raster.noData)}}}};
}

[[nodiscard]] SiteTerrainSettings ReadTerrain(const Json& value) {
  Fields(value, 5);
  const auto& window = value.at("window");
  if (!window.is_array() || window.size() != 4) Invalid("terrain window needs four indices");
  const auto& raster = value.at("raster");
  Fields(raster, 8);
  return {.role = ReadEnum<SiteTerrainRole>(value.at("role"), kTerrainRoles),
      .window = {ReadRasterIndex(window[0]), ReadRasterIndex(window[1]),
                 ReadRasterIndex(window[2]), ReadRasterIndex(window[3])},
      .visible = value.at("visible").get<bool>(),
      .metresPerElevationUnit = ReadNumber(value.at("metresPerElevationUnit")),
      .raster = SiteTerrainRasterMetadata{
          .width = ReadRasterIndex(raster.at("width")), .height = ReadRasterIndex(raster.at("height")),
          .tileWidth = ReadRasterIndex(raster.at("tileWidth")), .tileHeight = ReadRasterIndex(raster.at("tileHeight")),
          .projectedFromSample = ReadNumbers<6>(raster.at("projectedFromSample")),
          .pixelIsPoint = raster.at("pixelIsPoint").get<bool>(),
          .hasNoData = raster.at("hasNoData").get<bool>(), .noData = ReadScale(raster.at("noData"))}};
}

[[nodiscard]] Json WriteMapLayer(const SiteMapLayerSettings& map) {
  Json value{{"visible", map.visible}, {"opacity", map.opacity}, {"color", map.color},
             {"sourceDate", map.sourceDate}, {"sourceScale", map.sourceScale}};
  if (map.regionalGeology) value["regionalGeology"] = true;
  return value;
}

[[nodiscard]] SiteMapLayerSettings ReadMapLayer(const Json& value, uint64_t edition) {
  const bool hasGeologyRole = edition >= kGeologyVersion && value.contains("regionalGeology");
  Fields(value, hasGeologyRole ? 6 : 5);
  const auto color = ReadNumbers<3>(value.at("color"));
  if (!std::ranges::all_of(color, [](double channel) {
        return channel >= 0 && channel <= 255 && std::floor(channel) == channel;
      })) Invalid("invalid site map layer color");
  return {.visible = value.at("visible").get<bool>(), .opacity = ReadNumber(value.at("opacity")),
          .color = {static_cast<uint8_t>(color[0]), static_cast<uint8_t>(color[1]), static_cast<uint8_t>(color[2])},
          .sourceDate = value.at("sourceDate").get<std::string>(),
          .sourceScale = value.at("sourceScale").get<std::string>(),
          .regionalGeology = hasGeologyRole && value.at("regionalGeology").get<bool>()};
}

[[nodiscard]] Json WriteSite(const SiteWorkspace& site, const fs::path& directory, uint32_t edition) {
  auto layers = Json::array();
  for (const auto& layer : site.layers) {
    Json conversion = nullptr;
    if (layer.heightConversion)
      conversion = {{"offsetMetres", layer.heightConversion->offsetMetres}, {"method", layer.heightConversion->method}};
    Json encoded{{"key", layer.key}, {"name", layer.name}, {"kind", EnumName(layer.kind, kSiteLayerKinds)},
        {"path", StorePath(layer.path, directory)}, {"fingerprint", WriteFingerprint(layer.fingerprint)},
        {"horizontalReference", layer.horizontalReference}, {"verticalReference", layer.verticalReference},
        {"axisOrder", EnumName(layer.axisOrder, kSiteAxisOrders)}, {"metresPerUnit", layer.metresPerUnit},
        {"heightConversion", std::move(conversion)}, {"projectFromSource", layer.projectFromSource}};
    if (edition >= kTerrainVersion) encoded["terrain"] = layer.terrain ? WriteTerrain(*layer.terrain) : Json(nullptr);
    if (edition >= kMapVersion) encoded["map"] = layer.map ? WriteMapLayer(*layer.map) : Json(nullptr);
    if (edition >= kNeuralCaptureVersion)
      encoded["neuralCapture"] = layer.neuralCapture ? detail::WriteSiteNeuralCapture(*layer.neuralCapture) : Json(nullptr);
    layers.push_back(std::move(encoded));
  }
  auto checks = Json::array();
  for (const auto& check : site.checks) {
    checks.push_back({{"name", check.name}, {"layerKey", check.layerKey},
        {"layerFingerprint", WriteFingerprint(check.layerFingerprint)}, {"ifcSourceKey", check.ifcSourceKey},
        {"ifcFingerprint", check.ifcFingerprint ? WriteFingerprint(*check.ifcFingerprint) : Json(nullptr)},
        {"projectMetres", check.projectMetres}, {"layerCoordinates", check.layerCoordinates},
        {"ifcProjectFromSourceMetres", WriteOptional(check.ifcProjectFromSourceMetres)}});
  }
  Json result{{"frame", {{"horizontalReference", site.frame.horizontalReference},
                    {"verticalReference", site.frame.verticalReference},
                    {"originMetres", site.frame.originMetres},
                    {"projectXAngleDegrees", site.frame.projectXAngleDegrees}}},
          {"layers", std::move(layers)}, {"checks", std::move(checks)}};
  if (const auto& section = site.section) {
    result["section"] = {{"terrainLayerKey", section->terrainLayerKey},
        {"startEastNorthMetres", section->startEastNorthMetres},
        {"endEastNorthMetres", section->endEastNorthMetres}};
    if (section->surveyHalfWidthMetres != kDefaultSurveySectionHalfWidthMetres)
      result["section"]["surveyHalfWidthMetres"] = section->surveyHalfWidthMetres;
    if (section->geologyHalfWidthMetres != kDefaultGeologySectionHalfWidthMetres)
      result["section"]["geologyHalfWidthMetres"] = section->geologyHalfWidthMetres;
  }
  if (edition >= kMapVersion) {
    if (!site.section) result["section"] = nullptr;
    if (const auto& pick = site.mapSelection) {
      result["mapSelection"] = {{"eastNorthMetres", pick->eastNorthMetres},
          {"layerKey", pick->layerKey}, {"featureKey", pick->featureKey}};
      if (!pick->terrainLayerKey.empty()) result["mapSelection"]["terrainLayerKey"] = pick->terrainLayerKey;
    } else {
      result["mapSelection"] = nullptr;
    }
  }
  return result;
}

[[nodiscard]] SiteWorkspace ReadSite(const Json& value, const fs::path& directory, uint64_t edition) {
  const bool includeTerrain = edition >= kTerrainVersion;
  const bool includeMap = edition >= kMapVersion;
  const bool includeNeuralCapture = edition >= kNeuralCaptureVersion;
  const bool includeTerrainMapSelection = edition == kTerrainMapSelectionVersion ||
      (edition >= kTakeoffVersion && value.at("mapSelection").contains("terrainLayerKey"));
  Fields(value, includeMap ? 5 : edition >= kSectionVersion ? 4 : 3);
  const auto& frame = value.at("frame");
  Fields(frame, 4);
  SiteWorkspace site{.frame = {
      .horizontalReference = frame.at("horizontalReference").get<std::string>(),
      .verticalReference = frame.at("verticalReference").get<std::string>(),
      .originMetres = ReadNumbers<3>(frame.at("originMetres")),
      .projectXAngleDegrees = ReadNumber(frame.at("projectXAngleDegrees")),
  }};
  if (edition >= kSectionVersion && (!includeMap || !value.at("section").is_null())) {
    const auto& section = value.at("section");
    const bool hasSurveyCorridor = section.contains("surveyHalfWidthMetres");
    const bool hasGeologyCorridor = edition >= kGeologyVersion && section.contains("geologyHalfWidthMetres");
    Fields(section, 3 + hasSurveyCorridor + hasGeologyCorridor);
    site.section = SiteSection{.terrainLayerKey = section.at("terrainLayerKey").get<std::string>(),
        .startEastNorthMetres = ReadNumbers<2>(section.at("startEastNorthMetres")),
        .endEastNorthMetres = ReadNumbers<2>(section.at("endEastNorthMetres")),
        .surveyHalfWidthMetres = hasSurveyCorridor ? ReadNumber(section.at("surveyHalfWidthMetres")) :
                                                   kDefaultSurveySectionHalfWidthMetres,
        .geologyHalfWidthMetres = hasGeologyCorridor ? ReadNumber(section.at("geologyHalfWidthMetres")) :
                                                       kDefaultGeologySectionHalfWidthMetres};
  }
  if (includeMap && !value.at("mapSelection").is_null()) {
    const auto& pick = value.at("mapSelection");
    Fields(pick, includeTerrainMapSelection ? 4 : 3);
    site.mapSelection = SiteMapSelection{.eastNorthMetres = ReadNumbers<2>(pick.at("eastNorthMetres")),
        .layerKey = pick.at("layerKey").get<std::string>(), .featureKey = pick.at("featureKey").get<std::string>(),
        .terrainLayerKey = includeTerrainMapSelection ? pick.at("terrainLayerKey").get<std::string>() : std::string{}};
  }
  if (includeTerrainMapSelection && (!site.mapSelection || site.mapSelection->terrainLayerKey.empty()))
    Invalid("the workspace version requires a linked terrain map selection");
  const auto& layers = value.at("layers");
  const auto& checks = value.at("checks");
  if (!layers.is_array() || !checks.is_array() ||
      layers.size() > kMaxSiteLayers || checks.size() > kMaxSiteChecks)
    Invalid("invalid site layer or control check list");
  site.layers.reserve(layers.size());
  for (const auto& entry : layers) {
    Fields(entry, includeNeuralCapture ? 14 : includeMap ? 13 : includeTerrain ? 12 : 11);
    SiteLayer layer{
        .key = entry.at("key").get<std::string>(),
        .name = entry.at("name").get<std::string>(),
        .kind = ReadEnum<SiteLayerKind>(entry.at("kind"), kSiteLayerKinds),
        .path = ReadSourcePath(entry.at("path"), directory),
        .fingerprint = ReadFingerprint(entry.at("fingerprint")),
        .horizontalReference = entry.at("horizontalReference").get<std::string>(),
        .verticalReference = entry.at("verticalReference").get<std::string>(),
        .axisOrder = ReadEnum<SiteAxisOrder>(entry.at("axisOrder"), kSiteAxisOrders),
        .metresPerUnit = ReadNumber(entry.at("metresPerUnit")),
        .projectFromSource = ReadNumbers<16>(entry.at("projectFromSource")),
    };
    if (layer.kind == SiteLayerKind::Geology && edition < kGeologyVersion)
      Invalid("geology layers require workspace version 6");
    if (layer.kind == SiteLayerKind::NeuralCapture && !includeNeuralCapture)
      Invalid("neural capture layers require workspace version 7");
    const auto& conversion = entry.at("heightConversion");
    if (!conversion.is_null()) {
      Fields(conversion, 2);
      layer.heightConversion = SiteVerticalConversion{ReadNumber(conversion.at("offsetMetres")),
          conversion.at("method").get<std::string>()};
    }
    if (includeTerrain && !entry.at("terrain").is_null())
      layer.terrain = ReadTerrain(entry.at("terrain"));
    if (includeMap && !entry.at("map").is_null())
      layer.map = ReadMapLayer(entry.at("map"), edition);
    if (includeNeuralCapture && !entry.at("neuralCapture").is_null())
      layer.neuralCapture = detail::ReadSiteNeuralCapture(entry.at("neuralCapture"), true,
          edition >= kRadianceFieldPlacementVersion, edition >= kCaptureExclusionRegionsVersion);
    if (layer.neuralCapture && layer.neuralCapture->representation == NeuralCaptureRepresentation::GaussianTiles &&
        edition < kGaussianTilesVersion)
      Invalid("Gaussian tile captures require workspace version 9");
    site.layers.push_back(std::move(layer));
  }
  site.checks.reserve(checks.size());
  for (const auto& entry : checks) {
    Fields(entry, 8);
    SiteCheckPoint check{
        .name = entry.at("name").get<std::string>(),
        .layerKey = entry.at("layerKey").get<std::string>(),
        .layerFingerprint = ReadFingerprint(entry.at("layerFingerprint")),
        .ifcSourceKey = entry.at("ifcSourceKey").get<std::string>(),
        .projectMetres = ReadNumbers<3>(entry.at("projectMetres")),
        .layerCoordinates = ReadNumbers<3>(entry.at("layerCoordinates")),
        .ifcProjectFromSourceMetres = ReadMatrix(entry.at("ifcProjectFromSourceMetres")),
    };
    const auto& fingerprint = entry.at("ifcFingerprint");
    if (!fingerprint.is_null()) check.ifcFingerprint = ReadFingerprint(fingerprint);
    site.checks.push_back(std::move(check));
  }
  return site;
}

[[nodiscard]] std::pair<Json, size_t> ReadDocument(const fs::path& path) {
  // Preflight duplicate fields and depth without a quadratic DOM callback
  // over the product list. Older editions retain their own byte limits below.
  const auto limits = bounded_json::forLaunch({kDefaultReviewProjectBytes, 16, kDefaultReviewProjectBytes});
  try {
    const auto bytes = bounded_json::readFile(path, limits);
    return {bounded_json::parse(bytes, limits), bytes.size()};
  } catch (const bounded_json::Error& error) {
    Invalid(error.what());
  }
}

void GuardSaveDestination(const fs::path& target, const IfcFederationWorkspace& workspace) {
  const auto guard = [&](const fs::path& source) {
    const auto resolved = ResolvePath(source, target.parent_path());
    std::error_code error;
    if (resolved == target || (resolved.is_absolute() && fs::equivalent(target, resolved, error)))
      Invalid("the workspace destination aliases an IFC or site layer source file");
  };
  for (const auto& source : workspace.sources) guard(source.path);
  if (workspace.site) {
    for (const auto& layer : workspace.site->layers) {
      guard(layer.path);
      if (layer.map && layer.kind == SiteLayerKind::Imagery)
        guard(fs::path(layer.path).replace_extension(".pgw"));
      if (layer.neuralCapture) {
        for (const auto& dependency : layer.neuralCapture->dependencies)
          guard(layer.path.parent_path() / dependency.path);
      }
    }
  }
}

} // namespace

bool IsRigidIfcFederationPlacement(const IfcFederationMatrix& matrix) {
  return IsRigidSiteTransform(matrix);
}

void ValidateIfcFederationWorkspace(const IfcFederationWorkspace& workspace) {
  if (!SafeText(workspace.key, kMaxKeyBytes)) Invalid("invalid workspace key");
  if (workspace.sources.size() > kMaxIfcFederationSources) Invalid("too many IFC sources");
  if (workspace.takeoff) takeoff_json::validate(*workspace.takeoff);
  ValidateBimCoordinationChecks(workspace.coordinationChecks);

  std::unordered_set<std::string_view> sourceKeys;
  for (const auto& source : workspace.sources) {
    if (!SafeText(source.key, kMaxKeyBytes) || !sourceKeys.insert(source.key).second)
      Invalid("source keys must be unique and nonempty");
    if (!SafeText(source.name, kMaxNameBytes, true))
      Invalid("invalid source name");
    ValidatePath(source.path);
    if (!HasExtension(source.path, ".ifc")) Invalid("federation sources must be .ifc files");
    ValidateFingerprint(source.fingerprint);

    (void)EnumName(source.unitEvidence, kUnitEvidence);
    const bool unitsKnown = source.unitEvidence != IfcFederationUnitEvidence::Unknown;
    if (source.metresPerSourceUnit.has_value() != unitsKnown)
      Invalid("source unit evidence and scale do not agree");
    if (source.metresPerSourceUnit &&
        (!std::isfinite(*source.metresPerSourceUnit) || *source.metresPerSourceUnit <= 0.0))
      Invalid("the source unit scale must be positive and finite");

    (void)EnumName(source.coordinateEvidence, kCoordinateEvidence);
    if (!SafeText(source.coordinateReference, kMaxReferenceBytes, true) ||
        !SafeText(source.horizontalReference, kMaxReferenceBytes, true) ||
        !SafeText(source.verticalReference, kMaxReferenceBytes, true) ||
        !SafeText(source.evidenceNote, kMaxEvidenceBytes, true))
      Invalid("invalid coordinate evidence text");
    if (source.mapMetresPerUnit &&
        (!std::isfinite(*source.mapMetresPerUnit) || *source.mapMetresPerUnit <= 0.0))
      Invalid("the IFC map unit scale must be positive and finite");
    const bool placed = source.coordinateEvidence != IfcFederationCoordinateEvidence::Unknown;
    if (source.projectFromSourceMeters.has_value() != placed)
      Invalid("coordinate evidence and the source placement do not agree");
    if (source.projectFromSourceMeters && !IsRigidIfcFederationPlacement(*source.projectFromSourceMeters))
      Invalid("source placement must be a finite proper rigid matrix");
  }
  if (workspace.selection) {
    const auto& selection = *workspace.selection;
    if (!sourceKeys.contains(selection.sourceKey))
      Invalid("the selection references an unknown source key");
    ValidateFingerprint(selection.fingerprint);
    if ((!selection.ifcGuid.empty() && !SafeText(selection.ifcGuid, kMaxReferenceBytes)) ||
        (!selection.ifcSourceId.empty() && !SafeText(selection.ifcSourceId, kMaxReferenceBytes)) ||
        (selection.ifcGuid.empty() && selection.ifcSourceId.empty()))
      Invalid("the selection requires a source-qualified IFC occurrence");
  }
  if (workspace.site) {
    ValidateSiteWorkspace(*workspace.site);
    size_t neuralMetadataBytes = 0;
    for (const auto& layer : workspace.site->layers) {
      ValidatePath(layer.path);
      if (layer.map && !HasExtension(layer.path, layer.kind == SiteLayerKind::Imagery ? ".png" : ".geojson"))
        Invalid("map layers need a PNG with .pgw or a projected .geojson file");
      if (layer.kind == SiteLayerKind::Geology && !HasExtension(layer.path, ".vsrgeology"))
        Invalid("geology layers need a .vsrgeology evidence file");
      if (layer.neuralCapture) {
        // Count the same compact representation that the workspace saves.
        const auto size = detail::WriteSiteNeuralCapture(*layer.neuralCapture).dump().size();
        if (size > kMaxNeuralMetadataBytes - neuralMetadataBytes)
          Invalid("neural capture metadata exceeds the 8 MiB workspace limit");
        neuralMetadataBytes += size;
      }
    }
  }
  if (const auto& view = workspace.captureView) {
    if (!workspace.site) Invalid("a saved capture view requires a site frame");
    const auto& site = *workspace.site;
    const auto layer = std::ranges::find(site.layers, view->layerKey, &SiteLayer::key);
    if (layer == site.layers.end() || !layer->neuralCapture || !layer->neuralCapture->visible ||
        std::ranges::find(layer->neuralCapture->cameras, view->cameraId, &SiteNeuralCaptureCamera::id) ==
            layer->neuralCapture->cameras.end())
      Invalid("a saved capture view requires a calibrated camera on a visible capture layer");
  }
}

IfcFederationWorkspace LoadIfcFederationWorkspace(const fs::path& path) {
  const auto file = WorkspaceFile(path);
  try {
    const auto [root, byteSize] = ReadDocument(file);
    const auto& version = root.at("version");
    if (root.at("format").get_ref<const std::string&>() != kFormat ||
        !version.is_number_unsigned())
      Invalid("unsupported format or version");
    const auto edition = version.get<uint64_t>();
    if (edition < kFederationVersion || edition > kCoordinationVersion)
      Invalid("unsupported format or version");
    const bool hasCoordination = edition >= kCoordinationVersion;
    const bool hasTakeoff = edition == kTakeoffVersion || (hasCoordination && root.contains("takeoff"));
    if (edition < kTakeoffVersion && byteSize > kMaxNeuralWorkspaceBytes)
      Invalid("the workspace file exceeds the 16 MiB limit");
    if (edition < kNeuralCaptureVersion && byteSize > kMaxLegacyWorkspaceBytes)
      Invalid("the workspace file exceeds the 2 MiB limit");
    const bool hasSiteReferences = edition >= kSiteVersion;
    const bool hasCaptureView = edition == kCaptureViewVersion ||
        (edition >= kTerrainMapSelectionVersion && root.contains("captureView"));
    Fields(root, 5 + hasSiteReferences + hasCaptureView + hasTakeoff + hasCoordination);
    const auto& sources = root.at("sources");
    if (!sources.is_array() || sources.size() > kMaxIfcFederationSources)
      Invalid("invalid source list or too many IFC sources");
    IfcFederationWorkspace workspace{.key = root.at("key").get<std::string>()};
    workspace.sources.reserve(sources.size());
    for (const auto& source : sources)
      workspace.sources.push_back(ReadSource(source, file.parent_path(), hasSiteReferences));
    const auto& selection = root.at("selection");
    if (!selection.is_null()) workspace.selection = ReadSelection(selection);
    if (hasSiteReferences && !root.at("site").is_null())
      workspace.site = ReadSite(root.at("site"), file.parent_path(), edition);
    if (edition >= kSectionVersion && edition < kTakeoffVersion && !workspace.site)
      Invalid("the workspace version requires a site frame");
    if (edition == kTerrainMapSelectionVersion && byteSize > kMaxLegacyWorkspaceBytes &&
        std::ranges::none_of(workspace.site->layers, [](const auto& layer) { return layer.neuralCapture.has_value(); }))
      Invalid("the workspace file exceeds the 2 MiB limit");
    if (hasTakeoff) workspace.takeoff = takeoff_json::read(root.at("takeoff"));
    if (hasCoordination) workspace.coordinationChecks = coordination_json::read(root.at("coordinationChecks"));
    if (hasCaptureView) {
      const auto& view = root.at("captureView");
      Fields(view, 2);
      workspace.captureView = IfcFederationCaptureView{view.at("layerKey").get<std::string>(),
                                                       view.at("cameraId").get<std::string>()};
    }
    ValidateIfcFederationWorkspace(workspace);
    return workspace;
  } catch (const Json::exception&) {
    Invalid("invalid workspace JSON");
  }
}

void SaveIfcFederationWorkspace(const fs::path& path, const IfcFederationWorkspace& workspace) {
  const auto file = WorkspaceFile(path);
  ValidateIfcFederationWorkspace(workspace);
  GuardSaveDestination(file, workspace);
  const bool includeCoordination = !workspace.coordinationChecks.empty();
  const bool includeSiteReferences = includeCoordination || workspace.takeoff || workspace.site ||
      std::ranges::any_of(workspace.sources, [](const auto& source) {
    return !source.horizontalReference.empty() || !source.verticalReference.empty() || source.mapMetresPerUnit.has_value();
  });
  const bool includeTerrain = workspace.site && std::ranges::any_of(workspace.site->layers,
      [](const auto& layer) { return layer.terrain.has_value(); });
  const bool includeMap = workspace.site && (workspace.site->mapSelection ||
      std::ranges::any_of(workspace.site->layers, [](const auto& layer) { return layer.map.has_value(); }));
  const bool includeTerrainMapSelection = workspace.site && workspace.site->mapSelection &&
      !workspace.site->mapSelection->terrainLayerKey.empty();
  const bool includeGeology = workspace.site &&
      ((workspace.site->section && workspace.site->section->geologyHalfWidthMetres != kDefaultGeologySectionHalfWidthMetres) ||
       std::ranges::any_of(workspace.site->layers, [](const auto& layer) {
         return layer.kind == SiteLayerKind::Geology || (layer.map && layer.map->regionalGeology);
       }));
  const bool includeNeuralCapture = workspace.site && std::ranges::any_of(workspace.site->layers,
      [](const auto& layer) { return layer.kind == SiteLayerKind::NeuralCapture; });
  const bool includeExclusionRegions = includeNeuralCapture && std::ranges::any_of(workspace.site->layers,
      [](const auto& layer) { return layer.neuralCapture && !layer.neuralCapture->exclusionRegions.empty(); });
  const bool includeRadiancePlacement = includeNeuralCapture && std::ranges::any_of(workspace.site->layers,
      [](const auto& layer) {
        return layer.neuralCapture && layer.neuralCapture->placement != SiteNeuralCapturePlacement{};
      });
  auto sources = Json::array();
  for (const auto& source : workspace.sources)
    sources.push_back(WriteSource(source, file.parent_path(), includeSiteReferences));
  const bool includeGaussianTiles = includeNeuralCapture && std::ranges::any_of(workspace.site->layers,
      [](const auto& layer) {
        return layer.neuralCapture && layer.neuralCapture->representation == NeuralCaptureRepresentation::GaussianTiles;
      });
  const auto version = includeCoordination ? kCoordinationVersion : workspace.takeoff ? kTakeoffVersion :
      includeTerrainMapSelection ? kTerrainMapSelectionVersion :
      workspace.captureView ? kCaptureViewVersion :
      includeExclusionRegions ? kCaptureExclusionRegionsVersion : includeGaussianTiles ? kGaussianTilesVersion :
      includeRadiancePlacement ? kRadianceFieldPlacementVersion :
      includeNeuralCapture ? kNeuralCaptureVersion : includeGeology ? kGeologyVersion : includeMap ? kMapVersion :
      workspace.site && workspace.site->section ? kSectionVersion :
      includeTerrain ? kTerrainVersion : includeSiteReferences ? kSiteVersion : kFederationVersion;
  Json root{{"format", kFormat}, {"version", version},
                  {"key", workspace.key},
                  {"sources", std::move(sources)},
                  {"selection", workspace.selection ? WriteSelection(*workspace.selection) : Json(nullptr)}};
  if (includeSiteReferences)
    root["site"] = workspace.site ? WriteSite(*workspace.site, file.parent_path(), version) : Json(nullptr);
  if (const auto& view = workspace.captureView)
    root["captureView"] = {{"layerKey", view->layerKey}, {"cameraId", view->cameraId}};
  if (workspace.takeoff) root["takeoff"] = takeoff_json::write(*workspace.takeoff);
  if (includeCoordination) root["coordinationChecks"] = coordination_json::write(workspace.coordinationChecks);
  const auto bytes = root.dump(includeNeuralCapture || version >= kTakeoffVersion ? -1 : 2) + '\n';
  if (version >= kTakeoffVersion) {
    if (!trustedMetadata() && bytes.size() > kDefaultReviewProjectBytes)
      Invalid(std::string("the workspace exceeds the default 32 MiB size limit") + metadataHint);
  } else {
    if (includeNeuralCapture && bytes.size() > kMaxNeuralWorkspaceBytes)
      Invalid("the workspace file exceeds the 16 MiB limit");
    if (!includeNeuralCapture && bytes.size() > kMaxLegacyWorkspaceBytes)
      Invalid("the workspace file exceeds the 2 MiB limit");
  }
  writeFileAtomically(file, bytes);
}

IfcFederationSourceInspection InspectIfcFederationSource(
    const IfcFederationSource& source, const fs::path& proposedPath, std::stop_token stop) {
  checkModelImportCancellation(stop);
  IfcFederationSourceInspection result{.path = source.path};
  if (!proposedPath.empty()) {
    ValidatePath(proposedPath);
    result.path = ResolvePath(proposedPath, fs::current_path());
  }
  if (!result.path.is_absolute()) {
    result.status = IfcFederationSourceStatus::Missing;
    result.message = "This IFC path is unavailable on this computer.";
    return result;
  }
  std::error_code error;
  const auto status = fs::status(result.path, error);
  if (!fs::is_regular_file(status)) {
    const bool missing = status.type() == fs::file_type::not_found ||
        error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory;
    result.status = missing ? IfcFederationSourceStatus::Missing : IfcFederationSourceStatus::Unreadable;
    result.message = missing ? "IFC source file is missing." : "IFC source is not a readable regular file.";
    return result;
  }
  try {
    result.fingerprint = FingerprintFileContent(result.path, stop);
  } catch (const std::invalid_argument& failure) {
    result.message = failure.what();
    return result;
  }
  if (result.fingerprint == source.fingerprint) {
    result.status = IfcFederationSourceStatus::Identical;
  } else {
    result.status = IfcFederationSourceStatus::Changed;
    result.message = "IFC contents differ from the saved source revision.";
  }
  return result;
}

} // namespace container::util
