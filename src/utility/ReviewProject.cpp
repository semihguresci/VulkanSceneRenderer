#include "Container/utility/ReviewProject.h"

#include "Container/utility/AtomicFile.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewScenePlacement.h"
#include "BimCoordinationJson.h"
#include "BimTakeoffJson.h"
#include "BoundedJson.h"
#include "ReviewProjectLocalInspection.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <numbers>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::string_view kFormat = "VulkanSceneRendererReviewProject";
constexpr uint32_t kVersionBeforeCircles = 3;
constexpr uint32_t kCircleVersion = 4;
constexpr uint32_t kThicknessVersion = 5;
constexpr uint32_t kInspectionVersion = 6;
constexpr uint32_t kExplosionVersion = 7;
constexpr uint32_t kAssemblyPartsVersion = 8;
constexpr uint32_t kConstructionScheduleVersion = 9;
constexpr uint32_t kSceneObjectsVersion = 10;
constexpr uint32_t kSceneAttachmentsVersion = 11;
constexpr uint32_t kCameraProjectsVersion = 12;
constexpr uint32_t kInspectionEvidenceVersion = 13;
constexpr uint32_t kArchiveEndVersion = 14;
constexpr uint32_t kTakeoffVersion = 15;
constexpr uint32_t kCoordinationVersion = 16;
constexpr size_t kMaxProjectBytes = kDefaultReviewProjectBytes;
constexpr size_t kMaxPathBytes = 32768;
constexpr size_t kMaxSources = 1024;
constexpr size_t kMaxDependencies = 65536;
constexpr size_t kMaxAnnotations = 4096;
constexpr size_t kMaxMeasurements = 16384;
constexpr size_t kMaxMeasurementAnchors = 65536;
constexpr size_t kMaxSceneTextTotalBytes = 4 * 1024 * 1024;
constexpr size_t kMaxSceneNodeDepth = 256;

using namespace std::string_view_literals;
constexpr std::array kMeasurementKinds{"twoPoint"sv, "chained"sv, "pointAngle"sv, "edgeAngle"sv,
    "faceAngle"sv, "planarArea"sv, "surfaceArea"sv, "solidVolume"sv, "regionArea"sv, "regionVolume"sv,
    "circle"sv, "thickness"sv};
constexpr std::array kMeasurementStatuses{"verified"sv, "unverified"sv, "sourceChanged"sv, "unresolved"sv, "ambiguous"sv};
constexpr std::array kMeasurementStatusLabels{"Verified"sv, "Unverified"sv, "Source changed"sv, "Unresolved"sv, "Ambiguous"sv};
constexpr std::array kDisplayUnits{"m"sv, "cm"sv, "mm"sv, "deg"sv, "rad"sv};
constexpr std::array kCanonicalUnits{"m"sv, "scene units"sv, "rad"sv, "m^2"sv, "scene units^2"sv, "m^3"sv, "scene units^3"sv};
constexpr std::array kCalibrationStatuses{"known"sv, "declared"sv, "unknown"sv, "incompatible"sv};
constexpr std::array kSnapKinds{"hitPoint"sv, "vertex"sv, "edge"sv, "edgeMidpoint"sv,
    "faceInterior"sv, "boundsCorner"sv, "boundsCenter"sv};
constexpr std::array kMeasurementPlanes{"asDrawn"sv, "xy"sv, "xz"sv, "yz"sv};
constexpr std::array kCircleModes{"rimPoints"sv, "closedBoundary"sv};
constexpr std::array kThicknessModes{"inwardNormal"sv, "explicitWorld"sv};
constexpr std::array kBimScheduleTracks{"planned"sv, "actual"sv};
constexpr std::array kBimScheduleActions{"install"sv, "remove"sv, "temporary"sv};
constexpr std::array kSceneAssetKinds{"gltf"sv, "bim"sv, "image"sv, "videoFile"sv, "cameraSession"sv};
constexpr std::array kSceneNodeKinds{"model"sv, "point"sv, "polyline"sv, "sign"sv, "image"sv, "note"sv, "video"sv};
constexpr std::array kCameraSources{"live"sv, "file"sv, "archive"sv};
constexpr std::array kInspectionUnits{"m"sv, "cm"sv, "mm"sv, "m^2"sv, "cm^2"sv, "mm^2"sv,
                                     "m^3"sv, "cm^3"sv, "mm^3"sv, "deg"sv, "rad"sv};
constexpr std::array kInspectionCanonicalUnits{"m"sv, "m"sv, "m"sv, "m^2"sv, "m^2"sv, "m^2"sv,
                                              "m^3"sv, "m^3"sv, "m^3"sv, "rad"sv, "rad"sv};
constexpr std::array kInspectionOrigins{"modelGeometry"sv, "registeredSurvey"sv};
constexpr std::array kInspectionOutcomes{"pass"sv, "belowLowerLimit"sv, "aboveUpperLimit"sv, "indeterminate"sv};
constexpr std::array kInspectionReasons{"none"sv, "invalidRule"sv, "missingObservation"sv, "unverifiedObservation"sv,
    "sourceChanged"sv, "unresolvedObservation"sv, "ambiguousObservation"sv, "unknownUnits"sv,
    "incompatibleUnits"sv, "unregisteredSurvey"sv, "invalidValue"sv};

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Review project: " + std::string(reason));
}

// Keep locations in the native reader. Normal load/save calls leave the
// report null and never have to allocate diagnostic strings.
struct ProjectLocation {
  ReviewProjectValidation *report{};

  void at(std::string_view pointer, std::optional<size_t> index = {}) const {
    if (!report) return;
    report->pointer = pointer;
    if (index) report->pointer += "/" + std::to_string(*index);
  }

  void start(ReviewProjectValidationStage stage) const {
    if (!report) return;
    report->stage = stage;
    report->pointer.clear();
  }
};

bool SafeText(std::string_view text, size_t limit) {
  return !text.empty() && text.size() <= limit &&
         std::ranges::none_of(text, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}

std::string GenericPath(const fs::path &path) {
  const auto encoded = path.generic_u8string();
  return {encoded.begin(), encoded.end()};
}

// A fully rooted path from another OS can be kept for manual relinking. It
// must never be joined to the local project directory as a relative path.
bool IsAbsoluteSpelling(std::string_view text) {
  if (text.starts_with('/')) return true;
  if (text.size() < 3 || text[1] != ':' || text[2] != '/') return false;
  const char drive = text[0];
  return (drive >= 'A' && drive <= 'Z') || (drive >= 'a' && drive <= 'z');
}

void ValidatePath(const fs::path &path) {
  const auto text = GenericPath(path);
  if (!SafeText(text, kMaxPathBytes) || path.filename().empty() || path.filename() == "." ||
      path.filename() == ".." || (path.has_root_name() && !IsAbsoluteSpelling(text)))
    Invalid("expected a file path with a complete root or a relative path");
}

fs::path ResolvePath(const fs::path &path, const fs::path &directory) {
  const auto text = GenericPath(path);
  if (!path.is_absolute() && IsAbsoluteSpelling(text)) return path;
  return (directory / path).lexically_normal();
}

std::string StorePath(const fs::path &path, const fs::path &directory) {
  const auto absolute = ResolvePath(path, directory);
  const auto relative = absolute.lexically_relative(directory);
  return GenericPath(!absolute.is_absolute() || relative.empty() ? absolute : relative);
}

fs::path ReadPath(const Json &value) {
  const auto &text = value.get_ref<const std::string &>();
  if (!SafeText(text, kMaxPathBytes)) Invalid("file path is empty, too long, or contains control characters");
  auto path = pathFromUtf8(text);
  ValidatePath(path);
  return path.lexically_normal();
}

fs::path ProjectFile(const fs::path &path) {
  ValidatePath(path);
  return fs::absolute(path).lexically_normal();
}

void ValidateFingerprint(const ContentFingerprint &fingerprint) {
  if (fingerprint.digest.size() != 64 || !std::ranges::all_of(fingerprint.digest, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      })) Invalid("expected a lowercase SHA-256 fingerprint");
}

void Fields(const Json &object, size_t count, std::string_view name) {
  if (!object.is_object() || object.size() != count) Invalid("invalid " + std::string(name) + " fields");
}

template <typename Integer>
Integer ReadUnsigned(const Json &value) {
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<Integer>::max())
    Invalid("invalid unsigned index, size, or version");
  return value.get<Integer>();
}

int64_t ReadNanoseconds(const Json &value) {
  if (!value.is_number_integer() ||
      (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())))
    Invalid("expected a signed 64-bit nanosecond position");
  return value.get<int64_t>();
}

std::optional<uint32_t> ReadIndex(const Json &value) {
  if (value.is_null()) return std::nullopt;
  return ReadUnsigned<uint32_t>(value);
}

double ReadNumber(const Json &value) {
  if (!value.is_number()) Invalid("expected a numeric field");
  const double number = value.get<double>();
  if (!std::isfinite(number)) Invalid("expected a finite number");
  return number;
}

std::optional<double> ReadOptionalNumber(const Json &value) {
  if (value.is_null()) return std::nullopt;
  return ReadNumber(value);
}

template <typename Enum, size_t Size>
std::string_view EnumName(Enum value, const std::array<std::string_view, Size> &names) {
  const auto index = static_cast<size_t>(value);
  if (index >= names.size()) Invalid("invalid measurement enum value");
  return names[index];
}

template <typename Enum, size_t Size>
Enum ReadEnum(const Json &value, const std::array<std::string_view, Size> &names,
              std::string_view error = "unknown measurement kind, status, or unit") {
  const auto entry = std::ranges::find(names, value.get_ref<const std::string &>());
  if (entry == names.end()) Invalid(error);
  return static_cast<Enum>(entry - names.begin());
}

template <typename T>
Json WriteOptional(std::optional<T> number) {
  return number ? Json(*number) : Json(nullptr);
}

ContentFingerprint ReadFingerprint(const Json &value) {
  Fields(value, 2, "fingerprint");
  ContentFingerprint fingerprint{value.at("sha256").get<std::string>(), ReadUnsigned<uint64_t>(value.at("byteSize"))};
  ValidateFingerprint(fingerprint);
  return fingerprint;
}

Json WriteFingerprint(const ContentFingerprint &fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

std::vector<ReviewProjectDependency> ReadDependencies(const Json &dependencies, size_t &remainingDeps) {
  if (!dependencies.is_array() || dependencies.size() > remainingDeps) Invalid("too many dependencies");
  remainingDeps -= dependencies.size();
  std::vector<ReviewProjectDependency> result;
  result.reserve(dependencies.size());
  for (const auto &dependency : dependencies) {
    Fields(dependency, 2, "dependency");
    result.push_back({ReadPath(dependency.at("path")), ReadFingerprint(dependency.at("fingerprint"))});
  }
  return result;
}

Json WriteDependencies(const std::vector<ReviewProjectDependency> &dependencies) {
  auto result = Json::array();
  for (const auto &dependency : dependencies)
    result.push_back({{"path", GenericPath(dependency.path.lexically_normal())},
                      {"fingerprint", WriteFingerprint(dependency.fingerprint)}});
  return result;
}

std::string_view KindName(ReviewProjectSourceKind kind) {
  switch (kind) {
    case ReviewProjectSourceKind::PrimaryGltf: return "primaryGltf";
    case ReviewProjectSourceKind::BimModel: return "bimModel";
  }
  Invalid("unsupported source type");
}

ReviewProjectSourceKind ReadKind(const Json &value) {
  const auto &kind = value.get_ref<const std::string &>();
  if (kind == KindName(ReviewProjectSourceKind::PrimaryGltf)) return ReviewProjectSourceKind::PrimaryGltf;
  if (kind == KindName(ReviewProjectSourceKind::BimModel)) return ReviewProjectSourceKind::BimModel;
  Invalid("unsupported source type");
}

ReviewProjectSource ReadSource(const Json &value, const fs::path &directory, size_t &remainingDeps) {
  Fields(value, 10, "source");
  ReviewProjectSource source;
  source.key = value.at("key").get<std::string>();
  source.kind = ReadKind(value.at("kind"));
  source.path = ResolvePath(ReadPath(value.at("path")), directory);
  source.fingerprint = ReadFingerprint(value.at("fingerprint"));
  source.importScale = ReadNumber(value.at("importScale"));
  const auto &unit = value.at("metresPerSourceUnit");
  if (!unit.is_null()) source.metresPerSourceUnit = ReadNumber(unit);
  const auto &placement = value.at("placementTranslation");
  if (!placement.is_array() || placement.size() != source.placementTranslation.size())
    Invalid("placement translation requires three numeric coordinates");
  for (size_t i = 0; i < placement.size(); ++i) source.placementTranslation[i] = ReadNumber(placement[i]);
  source.gltfScene = ReadIndex(value.at("gltfScene"));
  const auto &matrix = value.at("placementMatrix");
  if (!matrix.is_null()) {
    auto &entries = source.placementMatrix.emplace();
    if (!matrix.is_array() || matrix.size() != entries.size()) Invalid("placement matrix requires 16 numbers");
    for (size_t i = 0; i < entries.size(); ++i) entries[i] = ReadNumber(matrix[i]);
  }

  source.dependencies = ReadDependencies(value.at("dependencies"), remainingDeps);
  return source;
}

Json WriteSource(const ReviewProjectSource &source, const fs::path &directory) {
  return {{"key", source.key}, {"kind", KindName(source.kind)}, {"path", StorePath(source.path, directory)},
          {"fingerprint", WriteFingerprint(source.fingerprint)}, {"importScale", source.importScale},
          {"metresPerSourceUnit", WriteOptional(source.metresPerSourceUnit)},
          {"placementTranslation", source.placementTranslation}, {"gltfScene", WriteOptional(source.gltfScene)},
          {"placementMatrix", WriteOptional(source.placementMatrix)}, {"dependencies", WriteDependencies(source.dependencies)}};
}

template <size_t Size>
std::array<double, Size> ReadSceneCoordinates(const Json &value, std::string_view field) {
  if (!value.is_array() || value.size() != Size) Invalid("invalid authored " + std::string(field));
  std::array<double, Size> result;
  for (size_t i = 0; i < Size; ++i) result[i] = ReadNumber(value[i]);
  return result;
}

bool HasSceneAttachments(const ReviewSceneObjects &objects) {
  return std::ranges::any_of(objects.nodes, [](const auto &node) { return node.attachment.has_value(); });
}

bool IsRecordingAsset(ReviewSceneAssetKind kind) {
  return kind == ReviewSceneAssetKind::VideoFile || kind == ReviewSceneAssetKind::CameraSession;
}

bool HasSceneMedia(const ReviewSceneObjects &objects) {
  return std::ranges::any_of(objects.assets, [](const auto &asset) { return IsRecordingAsset(asset.kind); }) ||
      std::ranges::any_of(objects.nodes, [](const auto &node) { return node.video.has_value(); });
}

ReviewSceneAttachment ReadSceneAttachment(const Json &value) {
  Fields(value, 5, "authored attachment");
  const auto &instance = value.at("instance");
  return {.instance = instance.is_null() ? std::nullopt : std::optional{ReadUnsigned<uint64_t>(instance)},
          .sourceKey = value.at("sourceKey").get<std::string>(),
          .revision = ReadFingerprint(value.at("revision")),
          .occurrence = value.at("occurrence").get<std::string>(),
          .fallbackWorld = ReadSceneCoordinates<16>(value.at("fallbackWorld"), "attachment fallback transform")};
}

ReviewSceneVideo ReadSceneVideo(const Json &value) {
  Fields(value, 6, "authored video");
  if (value.at("capturePolicy") != "reviewOverlay") Invalid("unknown authored video capture policy");
  return {.robotId = value.at("robotId").get<std::string>(),
          .cameraId = value.at("cameraId").get<std::string>(),
          .positionNs = ReadNanoseconds(value.at("positionNs")),
          .sessionTime = value.at("sessionTime").get<bool>(),
          .speed = ReadNumber(value.at("speed"))};
}

ReviewSceneObjects ReadSceneObjects(const Json &value, const fs::path &directory, size_t &remainingDeps,
                                   uint32_t version, ProjectLocation location) {
  Fields(value, 2, "authored scene objects");
  const auto &assets = value.at("assets");
  const auto &nodes = value.at("nodes");
  if (!assets.is_array() || !nodes.is_array() || assets.size() > kMaxReviewSceneAssets ||
      nodes.size() > kMaxReviewSceneNodes || (assets.empty() && nodes.empty()))
    Invalid("expected a bounded nonempty authored scene");
  ReviewSceneObjects objects;
  objects.assets.reserve(assets.size());
  objects.nodes.reserve(nodes.size());
  for (const auto &asset : assets) {
    location.at("/sceneObjects/assets", objects.assets.size());
    Fields(asset, 9, "authored asset");
    objects.assets.push_back({
        .id = asset.at("id").get<std::string>(),
        .kind = ReadEnum<ReviewSceneAssetKind>(asset.at("kind"), kSceneAssetKinds, "unknown authored asset kind"),
        .path = ResolvePath(ReadPath(asset.at("path")), directory),
        .fingerprint = ReadFingerprint(asset.at("fingerprint")),
        .dependencies = ReadDependencies(asset.at("dependencies"), remainingDeps),
        .metresPerSourceUnit = ReadOptionalNumber(asset.at("metresPerSourceUnit")),
        .gltfScene = ReadIndex(asset.at("gltfScene")),
        .width = ReadUnsigned<uint32_t>(asset.at("width")), .height = ReadUnsigned<uint32_t>(asset.at("height")),
    });
  }
  size_t remainingVertices = kMaxReviewSceneVertices;
  for (const auto &node : nodes) {
    location.at("/sceneObjects/nodes", objects.nodes.size());
    const bool hasAttachment = version >= kSceneAttachmentsVersion && node.contains("attachment");
    const bool hasVideo = version >= kCameraProjectsVersion && node.contains("video");
    Fields(node, 10 + hasAttachment + hasVideo, "authored node");
    const auto &parent = node.at("parent");
    const auto &asset = node.at("asset");
    const auto &vertices = node.at("vertices");
    if (!vertices.is_array() || vertices.size() > kMaxReviewSceneVerticesPerNode || vertices.size() > remainingVertices)
      Invalid("too many authored vertices");
    remainingVertices -= vertices.size();
    ReviewSceneNode object{
        .id = ReadUnsigned<uint64_t>(node.at("id")), .name = node.at("name").get<std::string>(),
        .kind = ReadEnum<ReviewSceneNodeKind>(node.at("kind"), kSceneNodeKinds, "unknown authored node kind"),
        .visible = node.at("visible").get<bool>(),
        .parent = parent.is_null() ? std::nullopt : std::optional{ReadUnsigned<uint64_t>(parent)},
        .asset = asset.is_null() ? std::nullopt : std::optional{asset.get<std::string>()},
        .localTransform = ReadSceneCoordinates<16>(node.at("localTransform"), "local transform"),
        .vertices = {}, .text = node.at("text").get<std::string>(),
        .dimensions = ReadSceneCoordinates<2>(node.at("dimensions"), "dimensions"),
    };
    object.vertices.reserve(vertices.size());
    for (const auto &vertex : vertices) object.vertices.push_back(ReadSceneCoordinates<3>(vertex, "vertex"));
    if (hasAttachment) object.attachment = ReadSceneAttachment(node.at("attachment"));
    if (hasVideo) object.video = ReadSceneVideo(node.at("video"));
    objects.nodes.push_back(std::move(object));
  }
  if (version == kSceneAttachmentsVersion && !HasSceneAttachments(objects))
    Invalid("project version 11 requires an authored attachment");
  if (version < kCameraProjectsVersion && HasSceneMedia(objects)) Invalid("recorded media requires project version 12");
  return objects;
}

Json WriteSceneObjects(const ReviewSceneObjects &objects, const fs::path &directory) {
  auto assets = Json::array();
  auto nodes = Json::array();
  for (const auto &asset : objects.assets) {
    assets.push_back({{"id", asset.id}, {"kind", EnumName(asset.kind, kSceneAssetKinds)},
        {"path", StorePath(asset.path, directory)}, {"fingerprint", WriteFingerprint(asset.fingerprint)},
        {"dependencies", WriteDependencies(asset.dependencies)},
        {"metresPerSourceUnit", WriteOptional(asset.metresPerSourceUnit)}, {"gltfScene", WriteOptional(asset.gltfScene)},
        {"width", asset.width}, {"height", asset.height}});
  }
  for (const auto &node : objects.nodes) {
    Json encoded{{"id", node.id}, {"name", node.name}, {"kind", EnumName(node.kind, kSceneNodeKinds)},
        {"visible", node.visible}, {"parent", WriteOptional(node.parent)}, {"asset", WriteOptional(node.asset)},
        {"localTransform", node.localTransform}, {"vertices", node.vertices},
        {"text", node.text}, {"dimensions", node.dimensions}};
    if (const auto &attachment = node.attachment) {
      encoded["attachment"] = {{"instance", WriteOptional(attachment->instance)}, {"sourceKey", attachment->sourceKey},
          {"revision", WriteFingerprint(attachment->revision)}, {"occurrence", attachment->occurrence},
          {"fallbackWorld", attachment->fallbackWorld}};
    }
    if (const auto &video = node.video) {
      encoded["video"] = {{"robotId", video->robotId}, {"cameraId", video->cameraId}, {"positionNs", video->positionNs},
          {"sessionTime", video->sessionTime}, {"speed", video->speed}, {"capturePolicy", "reviewOverlay"}};
    }
    nodes.push_back(std::move(encoded));
  }
  return {{"assets", std::move(assets)}, {"nodes", std::move(nodes)}};
}

bool HasHeldArchiveEnd(const ReviewCameraLayout &layout) {
  return std::ranges::any_of(layout.tiles, &ReviewCameraTile::holdLastFrameAtEnd);
}

ReviewCameraLayout ReadCameraLayout(const Json &value, uint32_t version) {
  Fields(value, 8, "camera layout");
  if (value.at("capturePolicy") != "operatorUi") Invalid("unknown camera layout capture policy");
  const auto &tiles = value.at("tiles");
  if (!tiles.is_array() || tiles.size() > kMaxReviewCameraTiles) Invalid("too many camera layout tiles");
  const auto &asset = value.at("sessionAsset");
  const auto &pinned = value.at("pinnedTile");
  ReviewCameraLayout layout{
      .sessionAsset = asset.is_null() ? std::nullopt : std::optional{asset.get<std::string>()},
      .pinnedTile = pinned.is_null() ? std::nullopt : std::optional{ReadUnsigned<uint64_t>(pinned)},
      .columns = ReadUnsigned<uint32_t>(value.at("columns")), .visible = value.at("visible").get<bool>(),
      .sessionPositionNs = ReadNanoseconds(value.at("sessionPositionNs")),
      .sessionSpeed = ReadNumber(value.at("sessionSpeed")),
  };
  layout.tiles.reserve(tiles.size());
  for (const auto &tile : tiles) {
    const bool hasEndHold = version >= kArchiveEndVersion && tile.contains("holdLastFrameAtEnd");
    Fields(tile, hasEndHold ? 9 : 8, "camera tile");
    const auto &recording = tile.at("asset");
    layout.tiles.push_back({
        .id = ReadUnsigned<uint64_t>(tile.at("id")),
        .source = ReadEnum<ReviewCameraSource>(tile.at("source"), kCameraSources, "unknown camera tile source"),
        .asset = recording.is_null() ? std::nullopt : std::optional{recording.get<std::string>()},
        .robotId = tile.at("robotId").get<std::string>(), .cameraId = tile.at("cameraId").get<std::string>(),
        .positionNs = ReadNanoseconds(tile.at("positionNs")), .followSession = tile.at("followSession").get<bool>(),
        .speed = ReadNumber(tile.at("speed")), .holdLastFrameAtEnd = hasEndHold && tile.at("holdLastFrameAtEnd").get<bool>(),
    });
  }
  return layout;
}

Json WriteCameraLayout(const ReviewCameraLayout &layout) {
  auto tiles = Json::array();
  for (const auto &tile : layout.tiles) {
    Json encoded{{"id", tile.id}, {"source", EnumName(tile.source, kCameraSources)},
        {"asset", WriteOptional(tile.asset)}, {"robotId", tile.robotId}, {"cameraId", tile.cameraId},
        {"positionNs", tile.positionNs}, {"followSession", tile.followSession}, {"speed", tile.speed}};
    if (tile.holdLastFrameAtEnd) encoded["holdLastFrameAtEnd"] = true;
    tiles.push_back(std::move(encoded));
  }
  return {{"tiles", std::move(tiles)}, {"sessionAsset", WriteOptional(layout.sessionAsset)},
      {"pinnedTile", WriteOptional(layout.pinnedTile)}, {"columns", layout.columns}, {"visible", layout.visible},
      {"sessionPositionNs", layout.sessionPositionNs}, {"sessionSpeed", layout.sessionSpeed}, {"capturePolicy", "operatorUi"}};
}

std::vector<ReviewInspectionEvidence> ReadInspectionEvidence(const Json &value) {
  if (!value.is_array() || value.empty() || value.size() > kMaxMeasurements)
    Invalid("expected a bounded nonempty inspection evidence table");
  std::vector<ReviewInspectionEvidence> evidence;
  evidence.reserve(value.size());
  for (const auto &row : value) {
    Fields(row, 7, "inspection evidence");
    evidence.push_back({
        .measurementId = ReadUnsigned<uint32_t>(row.at("measurementId")),
        .sessionAsset = row.at("sessionAsset").get<std::string>(),
        .revision = ReadFingerprint(row.at("revision")),
        .robotId = row.at("robotId").get<std::string>(),
        .cameraId = row.at("cameraId").get<std::string>(),
        .timeNs = ReadNanoseconds(row.at("timeNs")),
        .sessionTime = row.at("sessionTime").get<bool>(),
    });
  }
  return evidence;
}

Json WriteInspectionEvidence(const std::vector<ReviewInspectionEvidence> &evidence) {
  auto rows = Json::array();
  for (const auto &row : evidence) {
    rows.push_back({{"measurementId", row.measurementId}, {"sessionAsset", row.sessionAsset},
        {"revision", WriteFingerprint(row.revision)}, {"robotId", row.robotId}, {"cameraId", row.cameraId},
        {"timeNs", row.timeNs}, {"sessionTime", row.sessionTime}});
  }
  return rows;
}

ReviewProjectSelection ReadSelection(const Json &value) {
  Fields(value, 8, "selection");
  return {.sourceKey = value.at("sourceKey").get<std::string>(),
          .fingerprint = ReadFingerprint(value.at("fingerprint")),
          .ifcGuid = value.at("ifcGuid").get<std::string>(), .ifcSourceId = value.at("ifcSourceId").get<std::string>(),
          .gltfSourceNode = ReadIndex(value.at("gltfSourceNode")), .gltfPrimitive = ReadIndex(value.at("gltfPrimitive")),
          .gltfInstance = ReadIndex(value.at("gltfInstance")), .gltfScene = ReadIndex(value.at("gltfScene"))};
}

Json WriteSelection(const ReviewProjectSelection &selection) {
  return {{"sourceKey", selection.sourceKey}, {"fingerprint", WriteFingerprint(selection.fingerprint)},
          {"ifcGuid", selection.ifcGuid}, {"ifcSourceId", selection.ifcSourceId},
          {"gltfSourceNode", WriteOptional(selection.gltfSourceNode)}, {"gltfPrimitive", WriteOptional(selection.gltfPrimitive)},
          {"gltfInstance", WriteOptional(selection.gltfInstance)}, {"gltfScene", WriteOptional(selection.gltfScene)}};
}

ReviewExplosionView ReadExplosionView(const Json &value, size_t &remainingRules) {
  Fields(value, 3, "exploded view");
  ReviewExplosionView view{.name = value.at("name").get<std::string>(), .amount = ReadNumber(value.at("amount"))};
  const auto &rules = value.at("rules");
  if (!rules.is_array() || rules.size() > kMaxReviewExplosionRulesPerView || rules.size() > remainingRules)
    Invalid("too many exploded view rules");
  remainingRules -= rules.size();
  view.rules.reserve(rules.size());
  for (const auto &rule : rules) {
    Fields(rule, 3, "exploded view rule");
    const auto &direction = rule.at("direction");
    if (!direction.is_array() || direction.size() != 3) Invalid("exploded view direction requires three coordinates");
    view.rules.push_back({.occurrence = ReadSelection(rule.at("occurrence")),
                          .direction = {ReadNumber(direction[0]), ReadNumber(direction[1]), ReadNumber(direction[2])},
                          .distance = ReadNumber(rule.at("distance"))});
  }
  return view;
}

Json WriteExplosionView(const ReviewExplosionView &view) {
  Json rules = Json::array();
  for (const auto &rule : view.rules) {
    rules.push_back({{"occurrence", WriteSelection(rule.occurrence)}, {"direction", rule.direction},
                     {"distance", rule.distance}});
  }
  return {{"name", view.name}, {"amount", view.amount}, {"rules", std::move(rules)}};
}

ReviewAssemblyParts ReadAssemblyParts(const Json &value, size_t &remainingMappings, size_t &remainingItems) {
  Fields(value, 6, "assembly parts scope");
  ReviewAssemblyParts scope{
      .sourceKey = value.at("sourceKey").get<std::string>(),
      .revision = ReadFingerprint(value.at("revision")),
      .scene = ReadUnsigned<uint32_t>(value.at("scene")),
      .calloutsVisible = value.at("calloutsVisible").get<bool>()};
  const auto &mappings = value.at("mappings");
  const auto &items = value.at("itemNumbers");
  if (!mappings.is_array() || mappings.size() > remainingMappings) Invalid("too many assembly part mappings");
  if (!items.is_array() || items.size() > remainingItems) Invalid("too many assembly item numbers");
  remainingMappings -= mappings.size();
  remainingItems -= items.size();
  scope.mappings.reserve(mappings.size());
  for (const auto &mapping : mappings) {
    Fields(mapping, 2, "assembly part mapping");
    scope.mappings.push_back({.mesh = ReadUnsigned<uint32_t>(mapping.at("mesh")),
                              .partId = mapping.at("partId").get<std::string>()});
  }
  scope.itemNumbers.reserve(items.size());
  for (const auto &item : items) {
    Fields(item, 2, "assembly item number");
    scope.itemNumbers.push_back({.key = item.at("key").get<std::string>(),
                                 .itemNumber = ReadUnsigned<uint32_t>(item.at("itemNumber"))});
  }
  return scope;
}

Json WriteAssemblyParts(const ReviewAssemblyParts &scope) {
  Json mappings = Json::array();
  for (const auto &mapping : scope.mappings)
    mappings.push_back({{"mesh", mapping.mesh}, {"partId", mapping.partId}});
  Json items = Json::array();
  for (const auto &item : scope.itemNumbers)
    items.push_back({{"key", item.key}, {"itemNumber", item.itemNumber}});
  return {{"sourceKey", scope.sourceKey}, {"revision", WriteFingerprint(scope.revision)},
          {"scene", scope.scene}, {"calloutsVisible", scope.calloutsVisible},
          {"mappings", std::move(mappings)}, {"itemNumbers", std::move(items)}};
}

int32_t ReadConstructionScheduleDate(const Json &value) {
  try {
    return ParseBimScheduleDate(value.get_ref<const std::string &>());
  } catch (const std::runtime_error &error) {
    Invalid(error.what());
  }
}

std::optional<int32_t> ReadOptionalConstructionScheduleDate(const Json &value) {
  if (value.is_null()) return std::nullopt;
  return ReadConstructionScheduleDate(value);
}

BimConstructionSchedule ReadConstructionSchedule(const Json &value) {
  Fields(value, 6, "construction schedule");
  BimConstructionSchedule schedule{
      .sourceKey = value.at("sourceKey").get<std::string>(),
      .sourceRevision = ReadFingerprint(value.at("sourceRevision")),
      .date = ReadConstructionScheduleDate(value.at("date")),
      .track = ReadEnum<BimScheduleTrack>(value.at("track"), kBimScheduleTracks, "unknown construction schedule track"),
      .enabled = value.at("enabled").get<bool>()};
  const auto &tasks = value.at("tasks");
  if (!tasks.is_array() || tasks.size() > kMaxBimScheduleTasks)
    Invalid("too many construction schedule tasks");
  schedule.tasks.reserve(tasks.size());
  size_t remainingBindings = kMaxBimScheduleBindings;
  for (const auto &row : tasks) {
    Fields(row, 7, "construction schedule task");
    BimScheduleTask task{
        .id = row.at("id").get<std::string>(),
        .action = ReadEnum<BimTaskAction>(row.at("action"), kBimScheduleActions, "unknown construction schedule task action"),
        .plannedStart = ReadConstructionScheduleDate(row.at("plannedStart")),
        .plannedFinish = ReadConstructionScheduleDate(row.at("plannedFinish")),
        .actualStart = ReadOptionalConstructionScheduleDate(row.at("actualStart")),
        .actualFinish = ReadOptionalConstructionScheduleDate(row.at("actualFinish"))};
    const auto &bindings = row.at("bindings");
    if (!bindings.is_array() || bindings.size() > kMaxBimScheduleBindingsPerTask || bindings.size() > remainingBindings)
      Invalid("too many construction schedule bindings");
    remainingBindings -= bindings.size();
    task.bindings.reserve(bindings.size());
    for (const auto &binding : bindings) {
      Fields(binding, 2, "construction schedule binding");
      task.bindings.push_back({binding.at("ifcGuid").get<std::string>(), binding.at("ifcSourceId").get<std::string>()});
    }
    schedule.tasks.push_back(std::move(task));
  }
  return schedule;
}

Json WriteConstructionSchedule(const BimConstructionSchedule &schedule) {
  const auto writeOptionalDate = [](std::optional<int32_t> date) {
    return date ? Json(FormatBimScheduleDate(*date)) : Json(nullptr);
  };
  Json tasks = Json::array();
  for (const auto &task : schedule.tasks) {
    Json bindings = Json::array();
    for (const auto &binding : task.bindings)
      bindings.push_back({{"ifcGuid", binding.ifcGuid}, {"ifcSourceId", binding.ifcSourceId}});
    tasks.push_back({{"id", task.id}, {"action", EnumName(task.action, kBimScheduleActions)},
                     {"plannedStart", FormatBimScheduleDate(task.plannedStart)},
                     {"plannedFinish", FormatBimScheduleDate(task.plannedFinish)},
                     {"actualStart", writeOptionalDate(task.actualStart)},
                     {"actualFinish", writeOptionalDate(task.actualFinish)}, {"bindings", std::move(bindings)}});
  }
  return {{"sourceKey", schedule.sourceKey}, {"sourceRevision", WriteFingerprint(schedule.sourceRevision)},
          {"tasks", std::move(tasks)}, {"date", FormatBimScheduleDate(schedule.date)},
          {"track", EnumName(schedule.track, kBimScheduleTracks)}, {"enabled", schedule.enabled}};
}

ReviewMeasurementPoint ReadPoint(const Json &value) {
  if (!value.is_array() || value.size() != 3) Invalid("measurement point requires three coordinates");
  return {ReadNumber(value[0]), ReadNumber(value[1]), ReadNumber(value[2])};
}

template <size_t Size>
std::array<ReviewMeasurementPoint, Size> ReadPoints(const Json &value) {
  if (!value.is_array() || value.size() != Size) Invalid("invalid measurement edge or face corners");
  std::array<ReviewMeasurementPoint, Size> points;
  for (size_t index = 0; index < points.size(); ++index) points[index] = ReadPoint(value[index]);
  return points;
}

ReviewMeasurementAnchorSource ReadAnchorSource(const Json &value) {
  Fields(value, 6, "measurement source witness");
  ReviewMeasurementAnchorSource source{
      .object = ReadSelection(value.at("object")), .triangle = ReadUnsigned<uint32_t>(value.at("triangle")),
      .ifcSourceElement = ReadIndex(value.at("ifcSourceElement")), .localFace = ReadPoints<3>(value.at("localFace")),
      .barycentric = ReadPoint(value.at("barycentric"))};
  const auto &edge = value.at("edgeCorners");
  if (!edge.is_null()) {
    if (!edge.is_array() || edge.size() != 2) Invalid("measurement edge witness requires two corner indices");
    source.edgeCorners = std::array{ReadUnsigned<uint32_t>(edge[0]), ReadUnsigned<uint32_t>(edge[1])};
  }
  return source;
}

Json WriteAnchorSource(const ReviewMeasurementAnchorSource &source) {
  return {{"object", WriteSelection(source.object)}, {"triangle", source.triangle},
          {"ifcSourceElement", WriteOptional(source.ifcSourceElement)}, {"localFace", source.localFace},
          {"barycentric", source.barycentric}, {"edgeCorners", WriteOptional(source.edgeCorners)}};
}

ReviewMeasurementAnchor ReadAnchor(const Json &value) {
  Fields(value, 9, "measurement anchor");
  ReviewMeasurementAnchor anchor{
      .worldPosition = ReadPoint(value.at("worldPosition")), .fromGeometry = value.at("fromGeometry").get<bool>(),
      .snapKind = ReadEnum<ReviewMeasurementSnapKind>(value.at("snapKind"), kSnapKinds),
      .occurrenceLabel = value.at("occurrenceLabel").get<std::string>(),
      .metersPerRendererUnit = ReadOptionalNumber(value.at("metersPerRendererUnit")),
      .status = ReadEnum<ReviewMeasurementStatus>(value.at("status"), kMeasurementStatuses)};
  if (const auto &edge = value.at("worldEdge"); !edge.is_null()) anchor.worldEdge = ReadPoints<2>(edge);
  if (const auto &face = value.at("worldFace"); !face.is_null()) anchor.worldFace = ReadPoints<3>(face);
  if (const auto &source = value.at("source"); !source.is_null()) anchor.source = ReadAnchorSource(source);
  return anchor;
}

Json WriteAnchor(const ReviewMeasurementAnchor &anchor) {
  return {{"worldPosition", anchor.worldPosition}, {"fromGeometry", anchor.fromGeometry},
          {"snapKind", EnumName(anchor.snapKind, kSnapKinds)}, {"occurrenceLabel", anchor.occurrenceLabel},
          {"metersPerRendererUnit", WriteOptional(anchor.metersPerRendererUnit)},
          {"worldEdge", WriteOptional(anchor.worldEdge)}, {"worldFace", WriteOptional(anchor.worldFace)},
          {"source", anchor.source ? WriteAnchorSource(*anchor.source) : Json(nullptr)},
          {"status", EnumName(anchor.status, kMeasurementStatuses)}};
}

Json WriteAnchors(std::span<const ReviewMeasurementAnchor> anchors) {
  Json result = Json::array();
  for (const auto &anchor : anchors) result.push_back(WriteAnchor(anchor));
  return result;
}

ReviewMeasurementRegionBox ReadRegionBox(const Json &value) {
  Fields(value, 3, "measurement region box");
  return {.center = ReadPoint(value.at("center")), .rotationDegrees = ReadPoint(value.at("rotationDegrees")),
          .dimensions = ReadPoint(value.at("dimensions"))};
}

Json WriteRegionBox(const ReviewMeasurementRegionBox &box) {
  return {{"center", box.center}, {"rotationDegrees", box.rotationDegrees}, {"dimensions", box.dimensions}};
}

ReviewMeasurementCircle ReadCircle(const Json &value) {
  Fields(value, 11, "circle annotation");
  return {.mode = ReadEnum<ReviewMeasurementCircleMode>(value.at("mode"), kCircleModes),
          .center = ReadPoint(value.at("center")), .axis = ReadPoint(value.at("axis")),
          .radius = ReadNumber(value.at("radius")), .radialRms = ReadNumber(value.at("radialRms")),
          .radialMaximum = ReadNumber(value.at("radialMaximum")),
          .planarityMaximum = ReadNumber(value.at("planarityMaximum")),
          .radialTolerance = ReadNumber(value.at("radialTolerance")),
          .planarityTolerance = ReadNumber(value.at("planarityTolerance")),
          .coverageDegrees = ReadNumber(value.at("coverageDegrees")),
          .sampleCount = ReadUnsigned<uint32_t>(value.at("sampleCount"))};
}

Json WriteCircle(const ReviewMeasurementCircle &circle) {
  return {{"mode", EnumName(circle.mode, kCircleModes)}, {"center", circle.center}, {"axis", circle.axis},
          {"radius", circle.radius}, {"radialRms", circle.radialRms}, {"radialMaximum", circle.radialMaximum},
          {"planarityMaximum", circle.planarityMaximum}, {"radialTolerance", circle.radialTolerance},
          {"planarityTolerance", circle.planarityTolerance}, {"coverageDegrees", circle.coverageDegrees},
          {"sampleCount", circle.sampleCount}};
}

ReviewMeasurementThickness ReadThickness(const Json &value) {
  Fields(value, 2, "thickness annotation");
  return {.mode = ReadEnum<ReviewMeasurementThicknessMode>(value.at("mode"), kThicknessModes),
          .direction = ReadPoint(value.at("direction"))};
}

Json WriteThickness(const ReviewMeasurementThickness &thickness) {
  return {{"mode", EnumName(thickness.mode, kThicknessModes)}, {"direction", thickness.direction}};
}

ReviewMeasurement ReadMeasurement(const Json &value, size_t &remainingAnchors, uint32_t version) {
  const auto kind = ReadEnum<ReviewMeasurementKind>(value.at("kind"), kMeasurementKinds);
  const bool circle = kind == ReviewMeasurementKind::Circle;
  const bool thickness = kind == ReviewMeasurementKind::Thickness;
  if (circle && version < kCircleVersion) Invalid("circle annotations require project version 4 or later");
  if (thickness && version < kThicknessVersion) Invalid("thickness annotations require project version 5 or later");
  Fields(value, version == 2 ? 13 : (circle || thickness) ? 17 : 16, "measurement annotation");
  ReviewMeasurement result{
      .id = ReadUnsigned<uint32_t>(value.at("id")), .name = value.at("name").get<std::string>(),
      .kind = kind, .visible = value.at("visible").get<bool>(),
      .displayUnit = ReadEnum<ReviewMeasurementDisplayUnit>(value.at("displayUnit"), kDisplayUnits),
      .canonicalUnit = ReadEnum<ReviewMeasurementCanonicalUnit>(value.at("canonicalUnit"), kCanonicalUnits),
      .canonicalValue = ReadNumber(value.at("canonicalValue")),
      .horizontalDistance = ReadOptionalNumber(value.at("horizontalDistance")),
      .elevationDelta = ReadOptionalNumber(value.at("elevationDelta")),
      .calibrationStatus = ReadEnum<ReviewMeasurementCalibrationStatus>(value.at("calibrationStatus"), kCalibrationStatuses),
      .metersPerRendererUnit = ReadOptionalNumber(value.at("metersPerRendererUnit")),
      .status = ReadEnum<ReviewMeasurementStatus>(value.at("status"), kMeasurementStatuses)};
  const auto &anchors = value.at("anchors");
  if (!anchors.is_array() || anchors.size() > remainingAnchors) Invalid("too many measurement anchors");
  remainingAnchors -= anchors.size();
  result.anchors.reserve(anchors.size());
  for (const auto &anchor : anchors) result.anchors.push_back(ReadAnchor(anchor));
  if (version == 2) {
    // Version 2 shipped ruler and angle annotations. Retain any numeric area
    // or volume record, but its missing measurement definition was not verified.
    if (result.kind >= ReviewMeasurementKind::PlanarArea && result.status == ReviewMeasurementStatus::Verified)
      result.status = ReviewMeasurementStatus::Unverified;
  } else {
    const auto &loops = value.at("loopVertexCounts");
    if (!loops.is_array() || loops.size() > kMaxReviewMeasurementPlanarVertices / 3)
      Invalid("too many planar measurement loops");
    result.loopVertexCounts.reserve(loops.size());
    for (const auto &count : loops) result.loopVertexCounts.push_back(ReadUnsigned<uint32_t>(count));
    result.plane = ReadEnum<ReviewMeasurementPlane>(value.at("plane"), kMeasurementPlanes);
    if (const auto &box = value.at("regionBox"); !box.is_null()) result.regionBox = ReadRegionBox(box);
  }
  if (circle) result.circle = ReadCircle(value.at("circle"));
  if (thickness) result.thickness = ReadThickness(value.at("thickness"));
  return result;
}

Json WriteMeasurement(const ReviewMeasurement &measurement) {
  Json result{{"id", measurement.id}, {"name", measurement.name}, {"kind", EnumName(measurement.kind, kMeasurementKinds)},
          {"visible", measurement.visible}, {"displayUnit", EnumName(measurement.displayUnit, kDisplayUnits)},
          {"canonicalUnit", EnumName(measurement.canonicalUnit, kCanonicalUnits)}, {"canonicalValue", measurement.canonicalValue},
          {"horizontalDistance", WriteOptional(measurement.horizontalDistance)},
          {"elevationDelta", WriteOptional(measurement.elevationDelta)},
          {"calibrationStatus", EnumName(measurement.calibrationStatus, kCalibrationStatuses)},
          {"metersPerRendererUnit", WriteOptional(measurement.metersPerRendererUnit)},
          {"anchors", WriteAnchors(measurement.anchors)}, {"status", EnumName(measurement.status, kMeasurementStatuses)},
          {"loopVertexCounts", measurement.loopVertexCounts}, {"plane", EnumName(measurement.plane, kMeasurementPlanes)},
          {"regionBox", measurement.regionBox ? WriteRegionBox(*measurement.regionBox) : Json(nullptr)}};
  if (measurement.circle) result["circle"] = WriteCircle(*measurement.circle);
  if (measurement.thickness) result["thickness"] = WriteThickness(*measurement.thickness);
  return result;
}

InspectionObservationProvenance ReadInspectionProvenance(const Json &value) {
  Fields(value, 4, "inspection provenance");
  InspectionObservationProvenance provenance{
      .origin = ReadEnum<InspectionObservationOrigin>(value.at("origin"), kInspectionOrigins),
      .reference = value.at("reference").get<std::string>(),
      .registration = value.at("registration").get<std::string>()};
  const auto &sources = value.at("sources");
  if (!sources.is_array() || sources.size() > kMaxSources) Invalid("too many inspection source revisions");
  for (const auto &source : sources) {
    Fields(source, 2, "inspection source revision");
    provenance.sources.push_back({source.at("sourceKey").get<std::string>(), ReadFingerprint(source.at("fingerprint"))});
  }
  return provenance;
}

Json WriteInspectionProvenance(const InspectionObservationProvenance &provenance) {
  Json sources = Json::array();
  for (const auto &source : provenance.sources)
    sources.push_back({{"sourceKey", source.sourceKey}, {"fingerprint", WriteFingerprint(source.fingerprint)}});
  return {{"origin", EnumName(provenance.origin, kInspectionOrigins)}, {"sources", std::move(sources)},
          {"reference", provenance.reference}, {"registration", provenance.registration}};
}

InspectionSurveyObservation ReadInspectionSurvey(const Json &value) {
  Fields(value, 4, "inspection survey observation");
  return {.value = ReadNumber(value.at("value")), .unit = ReadEnum<InspectionUnit>(value.at("unit"), kInspectionUnits),
          .verified = value.at("verified").get<bool>(), .provenance = ReadInspectionProvenance(value.at("provenance"))};
}

Json WriteInspectionSurvey(const InspectionSurveyObservation &survey) {
  return {{"value", survey.value}, {"unit", EnumName(survey.unit, kInspectionUnits)}, {"verified", survey.verified},
          {"provenance", WriteInspectionProvenance(survey.provenance)}};
}

InspectionCharacteristic ReadInspectionCharacteristic(const Json &value) {
  Fields(value, 11, "inspection characteristic");
  InspectionCharacteristic check{
      .id = ReadUnsigned<uint32_t>(value.at("id")), .name = value.at("name").get<std::string>(),
      .unit = ReadEnum<InspectionUnit>(value.at("unit"), kInspectionUnits), .nominal = ReadNumber(value.at("nominal")),
      .lowerDeviation = ReadNumber(value.at("lowerDeviation")), .upperDeviation = ReadNumber(value.at("upperDeviation")),
      .includeLower = value.at("includeLower").get<bool>(), .includeUpper = value.at("includeUpper").get<bool>(),
      .measurementId = ReadIndex(value.at("measurementId"))};
  if (const auto &survey = value.at("survey"); !survey.is_null()) check.survey = ReadInspectionSurvey(survey);
  if (const auto &baseline = value.at("baseline"); !baseline.is_null()) check.baseline = ReadInspectionProvenance(baseline);
  return check;
}

Json WriteInspectionCharacteristic(const InspectionCharacteristic &check) {
  return {{"id", check.id}, {"name", check.name}, {"unit", EnumName(check.unit, kInspectionUnits)},
          {"nominal", check.nominal}, {"lowerDeviation", check.lowerDeviation}, {"upperDeviation", check.upperDeviation},
          {"includeLower", check.includeLower}, {"includeUpper", check.includeUpper},
          {"measurementId", WriteOptional(check.measurementId)},
          {"survey", check.survey ? WriteInspectionSurvey(*check.survey) : Json(nullptr)},
          {"baseline", check.baseline ? WriteInspectionProvenance(*check.baseline) : Json(nullptr)}};
}

ReviewProjectSourceKind ObjectReferenceKind(const ReviewProjectSelection &object) {
  if (!SafeText(object.sourceKey, 128)) Invalid("object reference requires a source key");
  ValidateFingerprint(object.fingerprint);
  const bool hasBim = !object.ifcGuid.empty() || !object.ifcSourceId.empty();
  const bool hasGltf = object.gltfSourceNode || object.gltfPrimitive || object.gltfInstance || object.gltfScene;
  if (object.gltfSourceNode && !hasBim) return ReviewProjectSourceKind::PrimaryGltf;
  if (hasBim && !hasGltf &&
      (object.ifcGuid.empty() || SafeText(object.ifcGuid, 256)) &&
      (object.ifcSourceId.empty() || SafeText(object.ifcSourceId, 1024))) return ReviewProjectSourceKind::BimModel;
  Invalid("object reference requires an authored glTF node, IFC GUID or BIM source ID");
}

bool FinitePoint(const ReviewMeasurementPoint &point) {
  return std::ranges::all_of(point, [](double component) { return std::isfinite(component); });
}

bool PositiveScale(std::optional<double> scale) {
  return !scale || (std::isfinite(*scale) && *scale > 0.0);
}

void ValidateMeasurementAnchor(const ReviewMeasurementAnchor &anchor) {
  (void)EnumName(anchor.snapKind, kSnapKinds);
  (void)EnumName(anchor.status, kMeasurementStatuses);
  if (!FinitePoint(anchor.worldPosition) || !PositiveScale(anchor.metersPerRendererUnit) ||
      (!anchor.occurrenceLabel.empty() && !SafeText(anchor.occurrenceLabel, 4096)) ||
      (anchor.worldEdge && !std::ranges::all_of(*anchor.worldEdge, FinitePoint)) ||
      (anchor.worldFace && !std::ranges::all_of(*anchor.worldFace, FinitePoint)))
    Invalid("invalid measurement anchor coordinates, scale or label");
  if (!anchor.source) return;
  const auto &source = *anchor.source;
  const auto kind = ObjectReferenceKind(source.object);
  if (!anchor.fromGeometry || !std::ranges::all_of(source.localFace, FinitePoint) ||
      (source.ifcSourceElement && kind != ReviewProjectSourceKind::BimModel))
    Invalid("invalid measurement source face witness");
  constexpr double tolerance = 1e-8;
  const auto &weights = source.barycentric;
  if (!FinitePoint(weights) || std::abs(weights[0] + weights[1] + weights[2] - 1.0) > tolerance ||
      std::ranges::any_of(weights, [](double weight) { return weight < -tolerance || weight > 1.0 + tolerance; }))
    Invalid("measurement barycentric weights must lie on the source triangle");
  if (source.edgeCorners) {
    const auto [first, second] = *source.edgeCorners;
    if (first > 2 || second > 2 || first == second) Invalid("invalid measurement edge corner indices");
  }
}

enum class Quantity { Length, Angle, Area, Volume };

Quantity MeasurementQuantity(ReviewMeasurementKind kind) {
  switch (kind) {
    case ReviewMeasurementKind::TwoPoint:
    case ReviewMeasurementKind::Chained:
    case ReviewMeasurementKind::Circle:
    case ReviewMeasurementKind::Thickness: return Quantity::Length;
    case ReviewMeasurementKind::PointAngle:
    case ReviewMeasurementKind::EdgeAngle:
    case ReviewMeasurementKind::FaceAngle: return Quantity::Angle;
    case ReviewMeasurementKind::PlanarArea:
    case ReviewMeasurementKind::SurfaceArea:
    case ReviewMeasurementKind::RegionArea: return Quantity::Area;
    case ReviewMeasurementKind::SolidVolume:
    case ReviewMeasurementKind::RegionVolume: return Quantity::Volume;
  }
  Invalid("unsupported measurement kind");
}

ReviewMeasurementCanonicalUnit CanonicalUnit(Quantity quantity, bool calibrated) {
  using Unit = ReviewMeasurementCanonicalUnit;
  switch (quantity) {
    case Quantity::Length: return calibrated ? Unit::Meters : Unit::RendererUnits;
    case Quantity::Angle: return Unit::Radians;
    case Quantity::Area: return calibrated ? Unit::SquareMeters : Unit::SquareRendererUnits;
    case Quantity::Volume: return calibrated ? Unit::CubicMeters : Unit::CubicRendererUnits;
  }
  Invalid("unsupported measurement quantity");
}

void ValidateCircle(const ReviewMeasurement &measurement) {
  const auto &circle = *measurement.circle;
  (void)EnumName(circle.mode, kCircleModes);
  const auto [x, y, z] = circle.axis;
  const double axisSquared = x * x + y * y + z * z;
  if (!FinitePoint(circle.center) || !FinitePoint(circle.axis) || std::abs(axisSquared - 1.0) > 1e-8 ||
      !std::isfinite(circle.radius) || circle.radius <= 0.0 ||
      !std::isfinite(circle.coverageDegrees) || circle.coverageDegrees <= 0.0 || circle.coverageDegrees > 360.0)
    Invalid("circle requires a finite center, unit axis, positive radius and valid arc coverage");
  const std::array residuals{circle.radialRms, circle.radialMaximum, circle.planarityMaximum};
  const auto exceeds = [](double measured, double limit) {
    return measured - limit > 1e-12 * limit;
  };
  if (std::ranges::any_of(residuals, [](double value) { return !std::isfinite(value) || value < 0.0; }) ||
      !std::isfinite(circle.radialTolerance) || circle.radialTolerance <= 0.0 ||
      !std::isfinite(circle.planarityTolerance) || circle.planarityTolerance <= 0.0 ||
      exceeds(circle.radialRms, circle.radialMaximum) || exceeds(circle.radialMaximum, circle.radialTolerance) ||
      exceeds(circle.planarityMaximum, circle.planarityTolerance))
    Invalid("circle residuals must be finite and within their fit tolerances");
  const double diameter = 2.0 * (circle.radius * measurement.metersPerRendererUnit.value_or(1.0));
  if (!std::isfinite(diameter) || diameter <= 0.0 || measurement.canonicalValue <= 0.0 ||
      std::abs(diameter - measurement.canonicalValue) > 1e-12 * diameter ||
      measurement.horizontalDistance || measurement.elevationDelta)
    Invalid("circle canonical value must match its calibrated diameter");
  const auto count = measurement.anchors.size();
  const uint32_t minimumSamples = circle.mode == ReviewMeasurementCircleMode::ClosedBoundary ? 6 : 3;
  if (count > kMaxReviewMeasurementCircleSamples || circle.sampleCount < minimumSamples || circle.sampleCount > count)
    Invalid("invalid circle sample count");
  if (std::ranges::any_of(measurement.anchors, [&](const auto &anchor) {
        return !anchor.fromGeometry || (measurement.status == ReviewMeasurementStatus::Verified && !anchor.source);
      })) Invalid("a circle requires source geometry samples");
  if (circle.mode == ReviewMeasurementCircleMode::ClosedBoundary &&
      !HasClosedReviewMeasurementBoundary(measurement.anchors))
    Invalid("a closed circle boundary requires continuous directed source edges");
}

void ValidateThickness(const ReviewMeasurement &measurement) {
  const auto &thickness = *measurement.thickness;
  (void)EnumName(thickness.mode, kThicknessModes);
  const auto [x, y, z] = thickness.direction;
  if (!FinitePoint(thickness.direction) || std::abs(std::hypot(x, y, z) - 1.0) > 1e-9)
    Invalid("thickness requires a unit world direction from entry to exit");
  if (measurement.anchors.size() != 2 || std::ranges::any_of(measurement.anchors, [](const auto &anchor) {
        return !anchor.fromGeometry || !anchor.source || !FinitePoint(anchor.worldPosition);
      })) Invalid("thickness requires two source-bound surface anchors");
  const auto &entry = measurement.anchors[0];
  const auto &exit = measurement.anchors[1];
  const auto &first = entry.source->object;
  const auto &second = exit.source->object;
  // IFC material pieces and glTF primitives have separate raw source faces.
  // Live revalidation also checks the canonical occurrence and selected solid.
  if (first.sourceKey != second.sourceKey || first.fingerprint != second.fingerprint ||
      first.ifcGuid != second.ifcGuid || first.ifcSourceId != second.ifcSourceId ||
      first.gltfSourceNode != second.gltfSourceNode || first.gltfScene != second.gltfScene ||
      first.gltfInstance != second.gltfInstance)
    Invalid("thickness requires an entry and exit on the same source occurrence");

  const double distance = measurement.canonicalValue / measurement.metersPerRendererUnit.value_or(1.0);
  if (!std::isfinite(distance) || distance <= 0.0 || measurement.horizontalDistance || measurement.elevationDelta ||
      entry.worldPosition == exit.worldPosition)
    Invalid("thickness requires a positive calibrated entry-to-exit distance");
  for (size_t axis = 0; axis < thickness.direction.size(); ++axis) {
    // Allow rounding when reconstructing independently picked triangles in a
    // translated world frame, and when converting through the declared scale.
    const double magnitude = std::max(std::abs(entry.worldPosition[axis]), std::abs(exit.worldPosition[axis]));
    const double tolerance = 1e-9 * distance + 8.0 * std::numeric_limits<double>::epsilon() * magnitude;
    const double delta = exit.worldPosition[axis] - entry.worldPosition[axis];
    if (!(std::abs(delta - distance * thickness.direction[axis]) <= tolerance))
      Invalid("thickness direction and distance do not match the captured surfaces");
  }
}

void ValidateMeasurementShape(const ReviewMeasurement &measurement, bool legacyShape) {
  using Kind = ReviewMeasurementKind;
  const auto kind = measurement.kind;
  const bool planar = kind == Kind::PlanarArea;
  const bool region = kind == Kind::RegionArea || kind == Kind::RegionVolume;
  const bool mesh = region || kind == Kind::SurfaceArea || kind == Kind::SolidVolume;
  const bool verified = measurement.status == ReviewMeasurementStatus::Verified;
  const bool projected = measurement.plane != ReviewMeasurementPlane::AsDrawn;
  (void)EnumName(measurement.plane, kMeasurementPlanes);
  if ((kind == Kind::Circle) != measurement.circle.has_value() ||
      (kind == Kind::Thickness) != measurement.thickness.has_value() ||
      (!planar && !measurement.loopVertexCounts.empty()) || (!region && measurement.regionBox) ||
      (projected && !planar && kind != Kind::SurfaceArea)) Invalid("measurement shape does not match its kind");
  if (measurement.circle) ValidateCircle(measurement);
  if (measurement.thickness) ValidateThickness(measurement);

  const size_t count = measurement.anchors.size();
  if (planar && !measurement.loopVertexCounts.empty()) {
    if (count > kMaxReviewMeasurementPlanarVertices) Invalid("too many planar measurement vertices");
    size_t remaining = count;
    for (uint32_t vertices : measurement.loopVertexCounts) {
      if (vertices < 3 || vertices > remaining) Invalid("planar loop counts must partition the measurement anchors");
      remaining -= vertices;
    }
    if (remaining) Invalid("planar loop counts must account for every measurement anchor");
  } else if (planar && (verified || projected)) {
    Invalid("a verified or projected planar measurement requires its loop definition");
  }

  if (measurement.regionBox) {
    const auto &box = *measurement.regionBox;
    if (!FinitePoint(box.center) || !FinitePoint(box.rotationDegrees) || !FinitePoint(box.dimensions) ||
        std::ranges::any_of(box.dimensions, [](double dimension) { return dimension <= 0.0; }))
      Invalid("measurement region box requires finite coordinates and positive full dimensions");
  } else if (region && verified) {
    Invalid("a verified region measurement requires its oriented box");
  }

  if (!mesh || legacyShape) return;
  if (count > kMaxReviewMeasurementMeshFaces) Invalid("too many source faces for a mesh measurement");
  if (verified || projected || measurement.regionBox) {
    if (measurement.anchors.empty() || std::ranges::any_of(measurement.anchors, [](const auto &anchor) {
          return !anchor.source.has_value();
        })) Invalid("a mesh measurement requires a source witness for each selected face");
  }
}

void ValidateMeasurements(std::span<const ReviewMeasurement> measurements, bool legacyShape = false) {
  if (measurements.size() > kMaxMeasurements) Invalid("too many measurement annotations");
  size_t remainingAnchors = kMaxMeasurementAnchors;
  std::unordered_set<uint32_t> ids;
  for (const auto &measurement : measurements) {
    if (!measurement.id || !ids.insert(measurement.id).second || !SafeText(measurement.name, 512))
      Invalid("measurement IDs must be unique and positive, with a nonempty name");
    const auto quantity = MeasurementQuantity(measurement.kind);
    (void)EnumName(measurement.displayUnit, kDisplayUnits);
    (void)EnumName(measurement.calibrationStatus, kCalibrationStatuses);
    (void)EnumName(measurement.status, kMeasurementStatuses);
    const bool angleDisplay = measurement.displayUnit == ReviewMeasurementDisplayUnit::Degrees ||
                              measurement.displayUnit == ReviewMeasurementDisplayUnit::Radians;
    const bool calibrated = measurement.calibrationStatus == ReviewMeasurementCalibrationStatus::Known ||
                            measurement.calibrationStatus == ReviewMeasurementCalibrationStatus::Declared;
    if (angleDisplay != (quantity == Quantity::Angle) || calibrated != measurement.metersPerRendererUnit.has_value() ||
        !PositiveScale(measurement.metersPerRendererUnit) || measurement.canonicalUnit != CanonicalUnit(quantity, calibrated))
      Invalid("inconsistent measurement units or calibration");
    if (!std::isfinite(measurement.canonicalValue) || measurement.canonicalValue < 0.0 ||
        (measurement.horizontalDistance && (!std::isfinite(*measurement.horizontalDistance) || *measurement.horizontalDistance < 0.0)) ||
        (measurement.elevationDelta && !std::isfinite(*measurement.elevationDelta)) ||
        (quantity != Quantity::Length && (measurement.horizontalDistance || measurement.elevationDelta)))
      Invalid("invalid canonical measurement value");
    const size_t count = measurement.anchors.size();
    if (count > remainingAnchors) Invalid("too many measurement anchors");
    remainingAnchors -= count;
    using Kind = ReviewMeasurementKind;
    if (((measurement.kind == Kind::TwoPoint || measurement.kind == Kind::EdgeAngle || measurement.kind == Kind::FaceAngle) && count != 2) ||
        (measurement.kind == Kind::Chained && count < 2) || (measurement.kind == Kind::PointAngle && count != 3) ||
        (measurement.kind == Kind::PlanarArea && count < 3)) Invalid("invalid anchor count for measurement kind");
    ValidateMeasurementShape(measurement, legacyShape);
    for (const auto &anchor : measurement.anchors) {
      ValidateMeasurementAnchor(anchor);
      if ((measurement.kind == Kind::EdgeAngle && !anchor.worldEdge) ||
          (measurement.kind == Kind::FaceAngle && !anchor.worldFace)) Invalid("angle measurement lacks its source edge or face");
    }
  }
}

void ValidateInspectionProvenance(const InspectionObservationProvenance &provenance, size_t &remainingRevisions,
                                  bool requireRegisteredSurvey) {
  (void)EnumName(provenance.origin, kInspectionOrigins);
  if ((!provenance.reference.empty() && !SafeText(provenance.reference, 4096)) ||
      (!provenance.registration.empty() && !SafeText(provenance.registration, 4096)) ||
      (provenance.origin == InspectionObservationOrigin::ModelGeometry && !provenance.registration.empty()))
    Invalid("invalid inspection source reference or registration");
  if (provenance.sources.size() > kMaxSources || provenance.sources.size() > remainingRevisions)
    Invalid("too many inspection source revisions");
  remainingRevisions -= provenance.sources.size();
  std::set<std::tuple<std::string_view, std::string_view, uint64_t>> seen;
  size_t surveyDatasets{}, surveyObservations{};
  for (const auto &source : provenance.sources) {
    if (!SafeText(source.sourceKey, 128)) Invalid("invalid inspection source key");
    ValidateFingerprint(source.fingerprint);
    if (!seen.emplace(source.sourceKey, source.fingerprint.digest, source.fingerprint.byteSize).second)
      Invalid("duplicate inspection source revision");
    surveyDatasets += source.sourceKey == kInspectionSurveyDatasetSourceKey;
    surveyObservations += source.sourceKey == kInspectionSurveyObservationSourceKey;
  }
  if (requireRegisteredSurvey && (provenance.reference.empty() || provenance.registration.empty() ||
                                  surveyDatasets != 1 || surveyObservations != 1))
    Invalid("registered survey data requires the observation and dataset revisions, reference and registration");
}

void ValidateInspectionCharacteristics(std::span<const InspectionCharacteristic> checks) {
  if (checks.size() > kMaxInspectionChecks) Invalid("too many inspection characteristics");
  size_t remainingRevisions = kMaxDependencies;
  std::unordered_set<uint32_t> ids;
  for (const auto &check : checks) {
    if (!check.id || check.id == std::numeric_limits<uint32_t>::max() || !ids.insert(check.id).second ||
        !SafeText(check.name, 512) || !IsValidInspectionRule(check))
      Invalid("invalid or duplicate inspection characteristic");
    if (check.measurementId && (!*check.measurementId || *check.measurementId == std::numeric_limits<uint32_t>::max() || check.survey))
      Invalid("inspection characteristic requires at most one observation attachment");
    if (check.survey) {
      const auto &survey = *check.survey;
      (void)EnumName(survey.unit, kInspectionUnits);
      if (!std::isfinite(survey.value) || survey.provenance.origin != InspectionObservationOrigin::RegisteredSurvey)
        Invalid("invalid registered survey observation");
      ValidateInspectionProvenance(survey.provenance, remainingRevisions, survey.verified);
    }
    if (check.baseline)
      ValidateInspectionProvenance(*check.baseline, remainingRevisions,
          check.baseline->origin == InspectionObservationOrigin::RegisteredSurvey);
  }
}

void ValidateExplosionViews(std::span<const ReviewExplosionView> views,
                            const std::unordered_map<std::string_view, ReviewProjectSourceKind> &sourceKinds) {
  if (views.size() > kMaxReviewExplosionViews) Invalid("too many named exploded views");
  std::unordered_set<std::string_view> names;
  size_t remainingRules = kMaxReviewExplosionRules;
  for (const auto &view : views) {
    if (!SafeText(view.name, kMaxReviewExplosionViewNameBytes) || view.name.find_first_not_of(' ') == std::string::npos ||
        !names.insert(view.name).second) Invalid("exploded view names must be unique and nonempty");
    if (!std::isfinite(view.amount) || view.amount < 0.0 || view.amount > 1.0)
      Invalid("exploded view amount must be between zero and one");
    if (view.rules.size() > kMaxReviewExplosionRulesPerView || view.rules.size() > remainingRules)
      Invalid("too many exploded view rules");
    remainingRules -= view.rules.size();
    std::set<std::tuple<std::string_view, uint32_t, uint32_t, std::optional<uint32_t>, std::optional<uint32_t>>>
        occurrences;
    for (const auto &rule : view.rules) {
      const auto &occurrence = rule.occurrence;
      const auto source = sourceKinds.find(occurrence.sourceKey);
      if (source == sourceKinds.end() || source->second != ReviewProjectSourceKind::PrimaryGltf ||
          ObjectReferenceKind(occurrence) != ReviewProjectSourceKind::PrimaryGltf || !occurrence.gltfScene)
        Invalid("exploded view rules require a project glTF source, source scene and authored node");
      if (!occurrences.emplace(occurrence.sourceKey, *occurrence.gltfScene, *occurrence.gltfSourceNode,
                               occurrence.gltfPrimitive, occurrence.gltfInstance).second)
        Invalid("duplicate exploded view occurrence");
      if (!FinitePoint(rule.direction) || !std::isfinite(rule.distance) || rule.distance < 0.0 ||
          (rule.distance > 0.0 && rule.direction == std::array{0.0, 0.0, 0.0}))
        Invalid("exploded view rules require finite directions and nonnegative distances, with a direction for movement");
    }
  }
}

void ValidateAssemblyParts(std::span<const ReviewAssemblyParts> scopes,
                           const std::unordered_map<std::string_view, ReviewProjectSourceKind> &sourceKinds) {
  if (scopes.size() > kMaxReviewAssemblyPartsScopes) Invalid("too many assembly parts scopes");
  std::set<std::pair<std::string_view, uint32_t>> scopeKeys;
  size_t remainingMappings = kMaxReviewAssemblyPartMappings;
  size_t remainingItems = kMaxReviewAssemblyItemNumbers;
  for (const auto &scope : scopes) {
    const auto source = sourceKinds.find(scope.sourceKey);
    if (source == sourceKinds.end() || source->second != ReviewProjectSourceKind::PrimaryGltf)
      Invalid("assembly parts require a project glTF source and source scene");
    if (!scopeKeys.emplace(scope.sourceKey, scope.scene).second) Invalid("duplicate assembly parts scope");
    // A historical revision is valid. The editor keeps its mappings unbound
    // when the active source no longer has the same content fingerprint.
    ValidateFingerprint(scope.revision);
    if (scope.mappings.size() > remainingMappings) Invalid("too many assembly part mappings");
    if (scope.itemNumbers.size() > remainingItems) Invalid("too many assembly item numbers");
    remainingMappings -= scope.mappings.size();
    remainingItems -= scope.itemNumbers.size();

    std::unordered_set<uint32_t> meshes;
    for (const auto &mapping : scope.mappings) {
      if (!meshes.insert(mapping.mesh).second) Invalid("duplicate assembly part mesh mapping");
      if (!SafeText(mapping.partId, kMaxReviewAssemblyPartIdBytes) ||
          mapping.partId.find_first_not_of(' ') == std::string::npos)
        Invalid("invalid assembly part ID");
    }
    std::unordered_set<std::string_view> itemKeys;
    std::unordered_set<uint32_t> itemNumbers;
    for (const auto &item : scope.itemNumbers) {
      if (!SafeText(item.key, kMaxReviewAssemblyItemKeyBytes) || item.key.find_first_not_of(' ') == std::string::npos ||
          !itemKeys.insert(item.key).second)
        Invalid("assembly item keys must be unique and nonempty");
      if (!item.itemNumber || !itemNumbers.insert(item.itemNumber).second)
        Invalid("assembly item numbers must be positive and unique");
    }
  }
}

void ValidateConstructionSchedule(const BimConstructionSchedule &schedule,
                                  const std::unordered_map<std::string_view, ReviewProjectSourceKind> &sourceKinds) {
  const auto source = sourceKinds.find(schedule.sourceKey);
  if (source == sourceKinds.end() || source->second != ReviewProjectSourceKind::BimModel)
    Invalid("construction schedules require a project IFC source");
  // Validate the original revision without rebinding it to the current source.
  // Playback separately requires an exact verified revision.
  ValidateFingerprint(schedule.sourceRevision);
  if (schedule.track != BimScheduleTrack::Planned && schedule.track != BimScheduleTrack::Actual)
    Invalid("unknown construction schedule track");
  try {
    (void)FormatBimScheduleDate(schedule.date);
    ValidateBimConstructionScheduleTasks(schedule.tasks);
  } catch (const std::runtime_error &error) {
    Invalid(error.what());
  }
}

void ValidateDependencies(const std::vector<ReviewProjectDependency> &entries, size_t &remainingDeps) {
  if (entries.size() > remainingDeps) Invalid("too many dependencies");
  remainingDeps -= entries.size();
  std::unordered_set<std::string> paths;
  for (const auto &dependency : entries) {
    ValidatePath(dependency.path);
    ValidateFingerprint(dependency.fingerprint);
    if (!paths.insert(GenericPath(dependency.path.lexically_normal())).second) Invalid("duplicate source dependency");
  }
}

bool ValidSceneUtf8(std::string_view text, bool multiline) {
  for (size_t position = 0; position < text.size();) {
    const auto first = static_cast<unsigned char>(text[position++]);
    if (first < 0x80) {
      if (first == 0x7f || (first < 0x20 &&
          !(multiline && (first == '\n' || first == '\r' || first == '\t')))) return false;
      continue;
    }
    if (first < 0xc2 || first > 0xf4) return false;
    const size_t following = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
    if (following > text.size() - position) return false;
    const auto second = static_cast<unsigned char>(text[position]);
    if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second > 0x9f) ||
        (first == 0xf0 && second < 0x90) || (first == 0xf4 && second > 0x8f)) return false;
    for (size_t i = 0; i < following; ++i) {
      const auto continuation = static_cast<unsigned char>(text[position++]);
      if ((continuation & 0xc0) != 0x80) return false;
    }
  }
  return true;
}

void ValidateSceneTransform(const std::array<double, 16> &matrix,
                            std::string_view label = "authored local transform") {
  const auto issue = InspectReviewScenePlacement(matrix);
  if (issue == ReviewScenePlacementIssue::InvalidAffine)
    Invalid(std::string(label) + " must be a bounded affine matrix");
  if (issue == ReviewScenePlacementIssue::DegenerateBasis)
    Invalid(std::string(label) + " must be invertible");
}

bool ValidPlaybackSpeed(double speed) {
  return std::isfinite(speed) && speed >= 0.125 && speed <= 8.0;
}

bool ValidCameraId(std::string_view id) {
  return SafeText(id, 128) && ValidSceneUtf8(id, false);
}

bool ValidLiveCameraId(std::string_view id) {
  return ValidCameraId(id) && std::ranges::all_of(id, [](unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
        ch == '_' || ch == '-' || ch == '.' || ch == '/';
  });
}

bool LocalMediaPath(const fs::path &path) {
  const auto text = GenericPath(path);
  const bool drive = text.size() >= 3 && text[1] == ':' && IsAbsoluteSpelling(text);
  return text.find(':', drive ? 2 : 0) == std::string::npos;
}

void ValidateRecordingAsset(const ReviewSceneAsset &asset) {
  if (!LocalMediaPath(asset.path) || asset.metresPerSourceUnit || asset.width || asset.height)
    Invalid("a recorded media asset requires a local file path and has no model or image metadata");
  if (asset.kind == ReviewSceneAssetKind::VideoFile) {
    auto suffix = GenericPath(asset.path.extension());
    std::ranges::transform(suffix, suffix.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if ((suffix != ".mp4" && suffix != ".mkv") || !asset.dependencies.empty())
      Invalid("a video file must be MP4 or Matroska and have no external dependencies");
    return;
  }
  if (asset.path.filename() != "session.json")
    Invalid("a camera recording session must reference its session.json manifest");
  for (const auto &dependency : asset.dependencies) {
    const auto relative = dependency.path.lexically_normal();
    if (relative.empty() || !LocalMediaPath(relative) || relative.has_root_path() ||
        IsAbsoluteSpelling(GenericPath(relative)) || *relative.begin() == ".." || relative == "session.json")
      Invalid("a camera recording dependency must reference a file inside its session directory");
  }
}

void ValidateSceneObjects(const ReviewSceneObjects &objects, size_t &remainingDeps, ProjectLocation location = {}) {
  if (objects.assets.size() > kMaxReviewSceneAssets || objects.nodes.size() > kMaxReviewSceneNodes)
    Invalid("too many authored assets or nodes");
  std::unordered_map<std::string_view, ReviewSceneAssetKind> assets;
  assets.reserve(objects.assets.size());
  for (const auto &asset : objects.assets) {
    location.at("/sceneObjects/assets", assets.size());
    (void)EnumName(asset.kind, kSceneAssetKinds);
    if (!SafeText(asset.id, 128) || !ValidSceneUtf8(asset.id, false) || !assets.emplace(asset.id, asset.kind).second)
      Invalid("authored asset IDs must be unique nonempty text");
    ValidatePath(asset.path);
    ValidateFingerprint(asset.fingerprint);
    ValidateDependencies(asset.dependencies, remainingDeps);
    if (asset.metresPerSourceUnit &&
        (*asset.metresPerSourceUnit <= 0.0 || !BoundedReviewSceneCoordinate(*asset.metresPerSourceUnit)))
      Invalid("authored model unit scale must be positive and finite");
    if (asset.kind != ReviewSceneAssetKind::Gltf && asset.gltfScene)
      Invalid("authored source scene index requires a glTF asset");
    if (asset.kind == ReviewSceneAssetKind::Image) {
      if (asset.metresPerSourceUnit || !asset.width || !asset.height || asset.width > 8192 || asset.height > 8192 ||
          uint64_t(asset.width) * asset.height > 16'777'216)
        Invalid("authored image needs bounded pixel dimensions and no model unit scale");
    } else if (IsRecordingAsset(asset.kind)) {
      ValidateRecordingAsset(asset);
    } else if (asset.width || asset.height) {
      Invalid("authored model assets do not have image dimensions");
    }
  }

  size_t remainingVertices = kMaxReviewSceneVertices;
  size_t remainingText = kMaxSceneTextTotalBytes;
  std::unordered_map<uint64_t, size_t> indices;
  indices.reserve(objects.nodes.size());
  for (size_t i = 0; i < objects.nodes.size(); ++i) {
    location.at("/sceneObjects/nodes", i);
    const auto &node = objects.nodes[i];
    using Kind = ReviewSceneNodeKind;
    (void)EnumName(node.kind, kSceneNodeKinds);
    if (!node.id || !indices.emplace(node.id, i).second) Invalid("authored node IDs must be unique and positive");
    if (!SafeText(node.name, 512) || !ValidSceneUtf8(node.name, false)) Invalid("authored node needs a valid name");
    ValidateSceneTransform(node.localTransform);
    if (const auto &attachment = node.attachment) {
      if (node.kind == Kind::Model || node.parent) Invalid("an authored attachment requires an unparented overlay");
      if (attachment->instance && !*attachment->instance) Invalid("authored attachment instance ID must be positive");
      if (!SafeText(attachment->sourceKey, 128) || !ValidSceneUtf8(attachment->sourceKey, false))
        Invalid("authored attachment requires a valid source key");
      if (!SafeText(attachment->occurrence, kMaxReviewSceneOccurrenceBytes) ||
          !ValidSceneUtf8(attachment->occurrence, false))
        Invalid("authored attachment requires a bounded occurrence identifier");
      ValidateFingerprint(attachment->revision);
      ValidateSceneTransform(attachment->fallbackWorld, "authored attachment fallback transform");
    }
    if (!std::ranges::all_of(node.dimensions, [](double size) { return size > 0.0 && BoundedReviewSceneCoordinate(size); }))
      Invalid("authored dimensions must be positive and finite");

    using Asset = ReviewSceneAssetKind;
    const auto asset = node.asset ? assets.find(*node.asset) : assets.end();
    if (node.kind == Kind::Model) {
      if (asset == assets.end() || (asset->second != Asset::Gltf && asset->second != Asset::Bim))
        Invalid("authored model node requires a compatible asset");
    } else if (node.kind == Kind::Image) {
      if (asset == assets.end() || asset->second != Asset::Image) Invalid("authored image node requires an image asset");
    } else if (node.kind == Kind::Video) {
      if (asset == assets.end() || !IsRecordingAsset(asset->second) || !node.video)
        Invalid("authored video node requires a recording asset and playback settings");
      const auto &video = *node.video;
      if (!ValidPlaybackSpeed(video.speed)) Invalid("authored video playback speed must be from 0.125 to 8");
      if (asset->second == Asset::CameraSession) {
        if (!ValidCameraId(video.robotId) || !ValidCameraId(video.cameraId))
          Invalid("authored session video requires a robot and camera ID");
      } else if (!video.robotId.empty() || !video.cameraId.empty() || video.sessionTime) {
        Invalid("an authored video file uses its standalone timeline");
      }
    } else if (node.asset) {
      Invalid("only authored model, image and video nodes can reference assets");
    }
    if (node.video && node.kind != Kind::Video) Invalid("playback settings apply only to authored video nodes");

    if (node.vertices.size() > kMaxReviewSceneVerticesPerNode || node.vertices.size() > remainingVertices)
      Invalid("too many authored vertices");
    remainingVertices -= node.vertices.size();
    if (node.kind == Kind::Polyline) {
      if (node.vertices.size() < 2 || std::ranges::adjacent_find(node.vertices) != node.vertices.end())
        Invalid("authored polyline needs at least two vertices with distinct adjacent positions");
    } else if (node.vertices.size() > (node.kind == Kind::Point ? 1u : 0u)) {
      Invalid("authored vertices apply only to points and polylines");
    }
    for (const auto &vertex : node.vertices)
      if (!std::ranges::all_of(vertex, BoundedReviewSceneCoordinate)) Invalid("authored vertex must be finite and bounded");

    if (node.text.size() > kMaxReviewSceneTextBytes || node.text.size() > remainingText || !ValidSceneUtf8(node.text, true))
      Invalid("authored text exceeds its size limit or contains invalid characters");
    remainingText -= node.text.size();
    if (!node.text.empty() && node.kind != Kind::Sign && node.kind != Kind::Note)
      Invalid("authored text applies only to signs and notes");
  }

  // Each walk ends at a root or a previously validated ancestor. Unfinished
  // visits in the current chain detect both self-parenting and longer cycles.
  std::vector<size_t> depth(objects.nodes.size());
  std::vector<bool> visiting(objects.nodes.size());
  std::vector<size_t> chain;
  for (size_t i = 0; i < objects.nodes.size(); ++i) {
    chain.clear();
    auto current = i;
    while (!depth[current]) {
      location.at("/sceneObjects/nodes", current);
      if (visiting[current]) Invalid("authored node hierarchy contains a cycle");
      visiting[current] = true;
      chain.push_back(current);
      if (chain.size() > kMaxSceneNodeDepth) Invalid("authored node hierarchy is too deep");
      const auto &node = objects.nodes[current];
      auto ancestor = node.parent;
      if (node.attachment) ancestor = node.attachment->instance;
      if (!ancestor) break;
      const auto found = indices.find(*ancestor);
      if (found == indices.end()) {
        if (node.parent) Invalid("authored node references an unknown parent");
        break;  // A missing model instance leaves the attachment unresolved.
      }
      if (node.attachment && objects.nodes[found->second].kind != ReviewSceneNodeKind::Model)
        Invalid("authored attachment instance is not a model");
      current = found->second;
    }
    auto ancestorDepth = depth[current];
    for (auto entry = chain.rbegin(); entry != chain.rend(); ++entry) {
      if (++ancestorDepth > kMaxSceneNodeDepth) Invalid("authored node hierarchy is too deep");
      depth[*entry] = ancestorDepth;
      visiting[*entry] = false;
    }
  }
}

void ValidateCameraLayout(const ReviewCameraLayout &layout, const ReviewSceneObjects &objects) {
  if (layout.tiles.size() > kMaxReviewCameraTiles || layout.columns < 1 || layout.columns > 4)
    Invalid("a camera layout allows up to eight tiles in one to four columns");
  if (!ValidPlaybackSpeed(layout.sessionSpeed)) Invalid("camera session playback speed must be from 0.125 to 8");
  const auto assetIs = [&](const std::optional<std::string> &key, ReviewSceneAssetKind kind) {
    if (!key) return false;
    const auto found = std::ranges::find(objects.assets, *key, &ReviewSceneAsset::id);
    return found != objects.assets.end() && found->kind == kind;
  };
  if (layout.sessionAsset && !assetIs(layout.sessionAsset, ReviewSceneAssetKind::CameraSession))
    Invalid("a camera layout session requires a camera session asset");

  std::unordered_set<uint64_t> ids;
  for (const auto &tile : layout.tiles) {
    (void)EnumName(tile.source, kCameraSources);
    if (!tile.id || !ids.insert(tile.id).second) Invalid("camera tile IDs must be unique and positive");
    if (!ValidPlaybackSpeed(tile.speed)) Invalid("camera tile playback speed must be from 0.125 to 8");
    if (tile.followSession && !layout.sessionAsset) Invalid("a following camera tile requires a layout session");
    if (tile.holdLastFrameAtEnd && (tile.source != ReviewCameraSource::Archive || tile.followSession || tile.positionNs <= 0))
      Invalid("only an independent archive tile at its media endpoint can hold its final frame");
    switch (tile.source) {
      case ReviewCameraSource::Live:
        if (tile.asset || !ValidLiveCameraId(tile.robotId) || !ValidLiveCameraId(tile.cameraId) ||
            tile.positionNs != 0 || tile.speed != 1.0)
          Invalid("a live camera tile stores only a configured robot and camera identity");
        break;
      case ReviewCameraSource::File:
        if (!assetIs(tile.asset, ReviewSceneAssetKind::VideoFile) || !tile.robotId.empty() || !tile.cameraId.empty() ||
            tile.followSession)
          Invalid("a file camera tile requires a standalone video file asset");
        break;
      case ReviewCameraSource::Archive:
        if (!tile.asset || tile.asset != layout.sessionAsset || !ValidCameraId(tile.robotId) || !ValidCameraId(tile.cameraId))
          Invalid("an archive camera tile requires a robot and camera ID in the layout session");
        break;
    }
  }
  if (layout.pinnedTile && !ids.contains(*layout.pinnedTile)) Invalid("the pinned camera tile is missing");
}

void ValidateInspectionEvidence(const ReviewProject &project) {
  if (project.inspectionEvidence.empty()) return;
  if (project.inspectionEvidence.size() > project.measurements.size())
    Invalid("inspection evidence must reference distinct saved measurements");
  std::unordered_set<uint32_t> measurementIds;
  measurementIds.reserve(project.measurements.size());
  for (const auto &measurement : project.measurements) measurementIds.insert(measurement.id);
  std::unordered_set<std::string_view> sessions;
  for (const auto &asset : project.sceneObjects.assets)
    if (asset.kind == ReviewSceneAssetKind::CameraSession) sessions.insert(asset.id);

  for (const auto &row : project.inspectionEvidence) {
    if (!row.measurementId || !measurementIds.erase(row.measurementId))
      Invalid("inspection evidence requires an existing measurement ID with no other camera evidence");
    if (!sessions.contains(row.sessionAsset)) Invalid("inspection evidence requires a camera session asset");
    ValidateFingerprint(row.revision);
    if (!ValidCameraId(row.robotId) || !ValidCameraId(row.cameraId))
      Invalid("inspection evidence requires a robot and camera ID");
    if (row.timeNs < 0) Invalid("inspection evidence time must be nonnegative");
  }
}

void ValidateProject(const ReviewProject &project, bool legacyMeasurementShapes = false,
                     ProjectLocation location = {}) {
  if (project.sources.size() > kMaxSources || project.annotationPaths.size() > kMaxAnnotations)
    Invalid("too many sources or annotation references");
  size_t remainingDeps = kMaxDependencies;
  std::unordered_map<std::string_view, ReviewProjectSourceKind> sourceKinds;
  for (const auto &source : project.sources) {
    location.at("/sources", sourceKinds.size());
    (void)KindName(source.kind);
    if (!SafeText(source.key, 128) || !sourceKinds.emplace(source.key, source.kind).second)
      Invalid("source keys must be unique and nonempty");
    ValidatePath(source.path);
    ValidateFingerprint(source.fingerprint);
    if (!std::isfinite(source.importScale) || source.importScale <= 0.0) Invalid("import scale must be positive and finite");
    if (source.metresPerSourceUnit && (!std::isfinite(*source.metresPerSourceUnit) || *source.metresPerSourceUnit <= 0.0))
      Invalid("source unit scale must be positive and finite");
    if (!std::ranges::all_of(source.placementTranslation, [](double value) { return std::isfinite(value); }))
      Invalid("placement translation must be finite");
    if (source.kind != ReviewProjectSourceKind::PrimaryGltf && (source.gltfScene || source.placementMatrix))
      Invalid("a glTF scene or root placement matrix requires a glTF source");
    if (source.placementMatrix) {
      const auto &matrix = *source.placementMatrix;
      if (!std::ranges::all_of(matrix, [](double value) { return std::isfinite(value); }) ||
          matrix[3] != 0.0 || matrix[7] != 0.0 || matrix[11] != 0.0 || matrix[15] != 1.0)
        Invalid("placement matrix must be finite and affine");
    }
    ValidateDependencies(source.dependencies, remainingDeps);
  }
  location.at("/sceneObjects");
  ValidateSceneObjects(project.sceneObjects, remainingDeps, location);
  location.at("/cameraLayout");
  if (project.cameraLayout) ValidateCameraLayout(*project.cameraLayout, project.sceneObjects);
  location.at("/annotationPaths");
  for (const auto &annotation : project.annotationPaths) ValidatePath(annotation);
  location.at("/measurements");
  ValidateMeasurements(project.measurements, legacyMeasurementShapes);
  location.at("/inspectionEvidence");
  ValidateInspectionEvidence(project);
  location.at("/inspectionChecks");
  ValidateInspectionCharacteristics(project.inspectionChecks);
  location.at("/explosionViews");
  ValidateExplosionViews(project.explosionViews, sourceKinds);
  location.at("/assemblyParts");
  ValidateAssemblyParts(project.assemblyParts, sourceKinds);
  location.at("/constructionSchedule");
  if (project.constructionSchedule) ValidateConstructionSchedule(*project.constructionSchedule, sourceKinds);
  location.at("/takeoff");
  if (project.takeoff) takeoff_json::validate(*project.takeoff);
  location.at("/coordinationChecks");
  ValidateBimCoordinationChecks(project.coordinationChecks);
  if (!project.selection) return;
  location.at("/selection");
  const auto &selection = *project.selection;
  const auto source = sourceKinds.find(selection.sourceKey);
  if (source == sourceKinds.end()) Invalid("selection references an unknown source key");
  if (source->second != ObjectReferenceKind(selection)) Invalid("selection does not match its source kind");
}

bool FileAlias(const fs::path &first, const fs::path &second) {
  std::error_code error;
  return first == second || (second.is_absolute() && fs::equivalent(first, second, error));
}

fs::path DependencyDirectory(const fs::path &source) {
  const auto parent = fs::absolute(source).parent_path();
  std::error_code error;
  const auto canonical = fs::weakly_canonical(parent, error);
  return error ? parent : canonical;
}

void ValidateSaveTarget(const fs::path &target, const ReviewProject &project) {
  for (const auto &source : project.sources) {
    const auto path = ResolvePath(source.path, target.parent_path());
    if (FileAlias(target, path)) Invalid("the project destination is a model source file");
    for (const auto &dependency : source.dependencies) {
      if (FileAlias(target, ResolvePath(dependency.path, DependencyDirectory(path))))
        Invalid("the project destination is a model dependency file");
    }
  }
  for (const auto &asset : project.sceneObjects.assets) {
    const auto path = ResolvePath(asset.path, target.parent_path());
    if (FileAlias(target, path)) Invalid("the project destination is an authored asset file");
    for (const auto &dependency : asset.dependencies) {
      if (FileAlias(target, ResolvePath(dependency.path, DependencyDirectory(path))))
        Invalid("the project destination is an authored asset dependency file");
    }
  }
  for (const auto &annotation : project.annotationPaths) {
    if (FileAlias(target, ResolvePath(annotation, target.parent_path())))
      Invalid("the project destination is a review annotation file");
  }
}

ContentFingerprint FingerprintBytes(std::string_view bytes) {
  return FingerprintContent({reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size()});
}

Json ReadDocument(const fs::path &path, ContentFingerprint *fingerprint, ProjectLocation location) {
  // A v16 document can contain all 18 root fields. Its deepest path is a
  // reviewed finding's evidence, including the pair and source fingerprints.
  const auto limits = bounded_json::forLaunch({kMaxProjectBytes, 11, kMaxProjectBytes, 64, 18});
  try {
    const auto bytes = bounded_json::readFile(path, limits);
    location.start(ReviewProjectValidationStage::Structure);
    auto root = bounded_json::parse(bytes, limits);
    if (fingerprint) *fingerprint = FingerprintBytes(bytes);
    return root;
  } catch (const bounded_json::Error &error) {
    if (error.reason != bounded_json::Failure::Io) location.start(ReviewProjectValidationStage::Structure);
    Invalid(pathToUtf8(path) + ": " + error.what());
  }
}

std::string EncodeReviewProject(const ReviewProject &project, const fs::path &directory, int indent,
                                uint32_t *encodedVersion = nullptr) {
  ValidateProject(project);
  Json sources = Json::array();
  Json annotations = Json::array();
  Json measurements = Json::array();
  for (const auto &source : project.sources) sources.push_back(WriteSource(source, directory));
  for (const auto &annotation : project.annotationPaths) annotations.push_back(StorePath(annotation, directory));
  uint32_t version = kVersionBeforeCircles;
  for (const auto &measurement : project.measurements) {
    if (measurement.circle) version = std::max(version, kCircleVersion);
    if (measurement.thickness) version = kThicknessVersion;
    measurements.push_back(WriteMeasurement(measurement));
  }
  if (!project.inspectionChecks.empty()) version = kInspectionVersion;
  if (!project.explosionViews.empty()) version = kExplosionVersion;
  if (!project.assemblyParts.empty()) version = kAssemblyPartsVersion;
  if (project.constructionSchedule) version = kConstructionScheduleVersion;
  const bool hasSceneObjects = !project.sceneObjects.assets.empty() || !project.sceneObjects.nodes.empty();
  if (hasSceneObjects) version = HasSceneAttachments(project.sceneObjects) ? kSceneAttachmentsVersion : kSceneObjectsVersion;
  if (project.cameraLayout || HasSceneMedia(project.sceneObjects)) version = kCameraProjectsVersion;
  if (!project.inspectionEvidence.empty()) version = kInspectionEvidenceVersion;
  if (project.cameraLayout && HasHeldArchiveEnd(*project.cameraLayout)) version = kArchiveEndVersion;
  if (project.takeoff) version = kTakeoffVersion;
  if (!project.coordinationChecks.empty()) version = kCoordinationVersion;
  if (encodedVersion) *encodedVersion = version;
  Json root{{"format", kFormat}, {"version", version}, {"sources", std::move(sources)},
                  {"viewpointXml", project.viewpointXml}, {"viewpointStateXml", project.viewpointStateXml},
                  {"selection", project.selection ? WriteSelection(*project.selection) : Json(nullptr)},
                  {"annotationPaths", std::move(annotations)}, {"measurements", std::move(measurements)}};
  if (version >= kInspectionVersion) {
    auto &checks = root["inspectionChecks"];
    checks = Json::array();
    for (const auto &check : project.inspectionChecks) checks.push_back(WriteInspectionCharacteristic(check));
  }
  if (version >= kExplosionVersion) {
    auto &views = root["explosionViews"];
    views = Json::array();
    for (const auto &view : project.explosionViews) views.push_back(WriteExplosionView(view));
  }
  if (version >= kAssemblyPartsVersion) {
    auto &scopes = root["assemblyParts"];
    scopes = Json::array();
    for (const auto &scope : project.assemblyParts) scopes.push_back(WriteAssemblyParts(scope));
  }
  if (project.constructionSchedule)
    root["constructionSchedule"] = WriteConstructionSchedule(*project.constructionSchedule);
  if (hasSceneObjects)
    root["sceneObjects"] = WriteSceneObjects(project.sceneObjects, directory);
  if (project.cameraLayout)
    root["cameraLayout"] = WriteCameraLayout(*project.cameraLayout);
  if (!project.inspectionEvidence.empty())
    root["inspectionEvidence"] = WriteInspectionEvidence(project.inspectionEvidence);
  if (project.takeoff)
    root["takeoff"] = takeoff_json::write(*project.takeoff);
  if (!project.coordinationChecks.empty())
    root["coordinationChecks"] = coordination_json::write(project.coordinationChecks);
  auto bytes = root.dump(indent) + '\n';
  if (bytes.size() > kMaxProjectBytes && !trustedMetadata())
    Invalid(std::string("the file exceeds the default 32 MiB size limit") + metadataHint);
  return bytes;
}

std::optional<ContentFingerprint> ProbeFile(const fs::path &path, ReviewProjectSourceInspection &inspection,
                                            std::stop_token stop) {
  checkModelImportCancellation(stop);
  if (!path.is_absolute()) {
    inspection.status = ReviewProjectSourceStatus::Missing;
    inspection.problemPath = path;
    inspection.message = "This file path is unavailable on this computer";
    return std::nullopt;
  }
  std::error_code error;
  const auto status = fs::status(path, error);
  if (!fs::is_regular_file(status)) {
    inspection.problemPath = path;
    if (status.type() == fs::file_type::not_found || error == std::errc::no_such_file_or_directory ||
        error == std::errc::not_a_directory) {
      inspection.status = ReviewProjectSourceStatus::Missing;
      inspection.message = "File is missing";
    } else {
      inspection.status = ReviewProjectSourceStatus::Unreadable;
      inspection.message = "File is not a readable regular file";
    }
    return std::nullopt;
  }
  try {
    return FingerprintFileContent(path, stop);
  } catch (const std::invalid_argument &error) {
    inspection.status = ReviewProjectSourceStatus::Unreadable;
    inspection.problemPath = path;
    inspection.message = error.what();
    return std::nullopt;
  }
}

ContentFingerprint FingerprintReviewSourceContent(const ContentFingerprint &primary,
                                                   std::span<const ReviewProjectDependency> sourceDependencies) {
  if (sourceDependencies.empty()) return primary;
  std::vector<std::pair<std::string, const ContentFingerprint *>> dependencies;
  dependencies.reserve(sourceDependencies.size());
  for (const auto &dependency : sourceDependencies)
    dependencies.emplace_back(GenericPath(dependency.path.lexically_normal()), &dependency.fingerprint);
  std::ranges::sort(dependencies, {}, &decltype(dependencies)::value_type::first);
  std::string revision = "VulkanSceneRenderer review source revision 1\n";
  const auto appendFingerprint = [&](const ContentFingerprint &fingerprint) {
    revision += fingerprint.digest;
    revision += '\n';
    revision += std::to_string(fingerprint.byteSize);
    revision += '\n';
  };
  appendFingerprint(primary);
  for (const auto &[path, fingerprint] : dependencies) {
    revision += std::to_string(path.size());
    revision += ':';
    revision += path;
    revision += '\n';
    appendFingerprint(*fingerprint);
  }
  return FingerprintBytes(revision);
}

}  // namespace

ContentFingerprint ReviewProjectSourceRevision(const ReviewProjectSource &source) {
  return FingerprintReviewSourceContent(source.fingerprint, source.dependencies);
}

ContentFingerprint ReviewSceneAssetRevision(const ReviewSceneAsset &asset) {
  const Json revision{{"format", "container.review-scene-asset-revision"}, {"version", 1},
      {"inputs", WriteFingerprint(FingerprintReviewSourceContent(asset.fingerprint, asset.dependencies))},
      {"kind", EnumName(asset.kind, kSceneAssetKinds)}, {"metresPerSourceUnit", WriteOptional(asset.metresPerSourceUnit)},
      {"gltfScene", WriteOptional(asset.gltfScene)}, {"width", asset.width}, {"height", asset.height}};
  return FingerprintBytes(revision.dump());
}

ReviewProjectSourceInspection InspectReviewProjectSource(const ReviewProjectSource &source,
                                                         const fs::path &proposedPath, std::stop_token stop) {
  ReviewProjectSourceInspection inspection;
  inspection.path = source.path;
  if (!proposedPath.empty()) {
    ValidatePath(proposedPath);
    inspection.path = ResolvePath(proposedPath, fs::current_path());
  }
  inspection.fingerprint = ProbeFile(inspection.path, inspection, stop);
  if (!inspection.fingerprint) return inspection;
  if (*inspection.fingerprint != source.fingerprint) {
    inspection.status = ReviewProjectSourceStatus::Changed;
    inspection.problemPath = inspection.path;
    inspection.message = "Source contents differ from the saved revision";
    return inspection;
  }
  const auto directory = source.dependencies.empty() ? fs::path{} : DependencyDirectory(inspection.path);
  for (const auto &dependency : source.dependencies) {
    const auto dependencyPath = ResolvePath(dependency.path, directory);
    const auto actual = ProbeFile(dependencyPath, inspection, stop);
    if (!actual) return inspection;
    if (*actual != dependency.fingerprint) {
      inspection.status = ReviewProjectSourceStatus::Changed;
      inspection.problemPath = dependencyPath;
      inspection.message = "A source dependency differs from the saved revision";
      return inspection;
    }
  }
  inspection.status = ReviewProjectSourceStatus::Identical;
  return inspection;
}

namespace {

ReviewProject ReadReviewProject(const fs::path &path, ContentFingerprint *fileFingerprint,
                                ProjectLocation location) {
  const auto file = ProjectFile(path);
  try {
    ContentFingerprint observed;
    const auto root = ReadDocument(file, fileFingerprint ? &observed : nullptr, location);
    if (!root.is_object()) Invalid("invalid manifest fields");
    location.at("/version");
    const auto version = ReadUnsigned<uint32_t>(root.at("version"));
    if (location.report) location.report->projectVersion = version;
    if (version < 1 || version > kCoordinationVersion)
      Invalid("unsupported project version, expected 1 through " + std::to_string(kCoordinationVersion));
    location.at("/format");
    if (root.at("format").get_ref<const std::string &>() != kFormat)
      Invalid("expected the VulkanSceneRendererReviewProject format marker");
    location.at("");
    const bool hasSceneObjects = version >= kCameraProjectsVersion ? root.contains("sceneObjects") : version >= kSceneObjectsVersion;
    const bool hasCameraLayout = version >= kCameraProjectsVersion && root.contains("cameraLayout");
    const bool hasInspectionEvidence = version == kInspectionEvidenceVersion ||
        (version > kInspectionEvidenceVersion && root.contains("inspectionEvidence"));
    const bool hasSchedule = version == kConstructionScheduleVersion ||
        (version >= kSceneObjectsVersion && root.contains("constructionSchedule"));
    const bool hasCoordination = version >= kCoordinationVersion;
    const bool hasTakeoff = version == kTakeoffVersion || (hasCoordination && root.contains("takeoff"));
    Fields(root, 7 + (version >= 2) + (version >= kInspectionVersion) +
           (version >= kExplosionVersion) + (version >= kAssemblyPartsVersion) +
           hasSchedule + hasSceneObjects + hasCameraLayout + hasInspectionEvidence + hasTakeoff +
           hasCoordination, "manifest");
    ReviewProject project;
    location.at("/viewpointXml");
    project.viewpointXml = root.at("viewpointXml").get<std::string>();
    location.at("/viewpointStateXml");
    project.viewpointStateXml = root.at("viewpointStateXml").get<std::string>();
    location.at("/selection");
    const auto &selection = root.at("selection");
    if (!selection.is_null()) project.selection = ReadSelection(selection);
    size_t remainingDeps = kMaxDependencies;
    location.at("/sources");
    const auto &sources = root.at("sources");
    if (!sources.is_array() || sources.size() > kMaxSources) Invalid("expected an array of up to 1024 sources");
    for (const auto &source : sources) {
      location.at("/sources", project.sources.size());
      project.sources.push_back(ReadSource(source, file.parent_path(), remainingDeps));
    }
    location.at("/annotationPaths");
    const auto &annotations = root.at("annotationPaths");
    if (!annotations.is_array() || annotations.size() > kMaxAnnotations)
      Invalid("expected an array of up to 4096 annotation paths");
    for (const auto &annotation : annotations) {
      location.at("/annotationPaths", project.annotationPaths.size());
      project.annotationPaths.push_back(ResolvePath(ReadPath(annotation), file.parent_path()));
    }
    if (version >= 2) {
      location.at("/measurements");
      const auto &measurements = root.at("measurements");
      if (!measurements.is_array() || measurements.size() > kMaxMeasurements) Invalid("too many measurement annotations");
      size_t remainingAnchors = kMaxMeasurementAnchors;
      project.measurements.reserve(measurements.size());
      for (const auto &measurement : measurements) {
        location.at("/measurements", project.measurements.size());
        project.measurements.push_back(ReadMeasurement(measurement, remainingAnchors, version));
      }
    }
    if (version >= kInspectionVersion) {
      location.at("/inspectionChecks");
      const auto &checks = root.at("inspectionChecks");
      if (!checks.is_array() || checks.size() > kMaxInspectionChecks) Invalid("too many inspection characteristics");
      project.inspectionChecks.reserve(checks.size());
      for (const auto &check : checks) project.inspectionChecks.push_back(ReadInspectionCharacteristic(check));
    }
    if (version >= kExplosionVersion) {
      location.at("/explosionViews");
      const auto &views = root.at("explosionViews");
      if (!views.is_array() || views.size() > kMaxReviewExplosionViews) Invalid("too many named exploded views");
      project.explosionViews.reserve(views.size());
      size_t remainingRules = kMaxReviewExplosionRules;
      for (const auto &view : views) project.explosionViews.push_back(ReadExplosionView(view, remainingRules));
    }
    if (version >= kAssemblyPartsVersion) {
      location.at("/assemblyParts");
      const auto &scopes = root.at("assemblyParts");
      if (!scopes.is_array() || scopes.size() > kMaxReviewAssemblyPartsScopes)
        Invalid("too many assembly parts scopes");
      project.assemblyParts.reserve(scopes.size());
      size_t remainingMappings = kMaxReviewAssemblyPartMappings;
      size_t remainingItems = kMaxReviewAssemblyItemNumbers;
      for (const auto &scope : scopes)
        project.assemblyParts.push_back(ReadAssemblyParts(scope, remainingMappings, remainingItems));
    }
    location.at("/constructionSchedule");
    if (hasSchedule)
      project.constructionSchedule = ReadConstructionSchedule(root.at("constructionSchedule"));
    location.at("/sceneObjects");
    if (hasSceneObjects)
      project.sceneObjects = ReadSceneObjects(root.at("sceneObjects"), file.parent_path(), remainingDeps, version, location);
    location.at("/cameraLayout");
    if (hasCameraLayout)
      project.cameraLayout = ReadCameraLayout(root.at("cameraLayout"), version);
    if (version == kCameraProjectsVersion && !hasCameraLayout && !HasSceneMedia(project.sceneObjects))
      Invalid("project version 12 requires camera or video content");
    if (version == kArchiveEndVersion && (!project.cameraLayout || !HasHeldArchiveEnd(*project.cameraLayout)))
      Invalid("project version 14 requires a camera tile holding the archive end");
    location.at("/inspectionEvidence");
    if (hasInspectionEvidence)
      project.inspectionEvidence = ReadInspectionEvidence(root.at("inspectionEvidence"));
    location.at("/takeoff");
    if (hasTakeoff)
      project.takeoff = takeoff_json::read(root.at("takeoff"));
    location.at("/coordinationChecks");
    if (hasCoordination)
      project.coordinationChecks = coordination_json::read(root.at("coordinationChecks"));
    location.start(ReviewProjectValidationStage::Semantic);
    ValidateProject(project, version == 2, location);
    if (fileFingerprint) *fileFingerprint = std::move(observed);
    location.start(ReviewProjectValidationStage::Valid);
    return project;
  } catch (const Json::exception &error) {
    Invalid(error.what());
  }
}

}  // namespace

ReviewProject LoadReviewProject(const fs::path &path, ContentFingerprint *fileFingerprint) {
  return ReadReviewProject(path, fileFingerprint, {});
}

std::string detail::EncodeCollectedProject(const ReviewProject &project, uint32_t &version) {
  // All owners have already been assigned paths relative to the handoff root.
  return EncodeReviewProject(project, fs::current_path(), 2, &version);
}

ReviewProjectValidation ValidateReviewProjectFile(const fs::path &path, bool inspectLocal) {
  ReviewProjectValidation report;
  ReviewProject project;
  try {
    const auto file = fs::absolute(path);
    if (!detail::IsLocalReviewPath(file))
      Invalid("choose a local project file without redirected paths");
    std::error_code error;
    if (!fs::is_regular_file(file.lexically_normal(), error))
      Invalid("choose an existing, readable project file");
    project = ReadReviewProject(file, nullptr, {&report});
  } catch (const std::invalid_argument &error) {
    report.message = error.what();
    return report;
  } catch (const std::system_error &error) {
    report.message = error.what();
    return report;
  }
  if (inspectLocal) {
    report.checks = detail::InspectLocalReviewFiles(project);
    report.inspected = true;
  }
  return report;
}

void ValidateReviewSceneObjects(const ReviewSceneObjects &objects) {
  size_t remainingDeps = kMaxDependencies;
  ValidateSceneObjects(objects, remainingDeps);
}

void SaveReviewProject(const fs::path &path, const ReviewProject &project, ContentFingerprint *fileFingerprint) {
  const auto file = ProjectFile(path);
  ValidateSaveTarget(file, project);
  try {
    const auto bytes = EncodeReviewProject(project, file.parent_path(), 2);
    ContentFingerprint observed;
    if (fileFingerprint) observed = FingerprintBytes(bytes);
    writeFileAtomically(file, bytes);
    if (fileFingerprint) *fileFingerprint = std::move(observed);
  } catch (const Json::exception &error) {
    Invalid(error.what());
  }
}

ContentFingerprint FingerprintReviewProject(const ReviewProject &project) {
  try {
    return FingerprintBytes(EncodeReviewProject(project, fs::current_path(), -1));
  } catch (const Json::exception &error) {
    Invalid(error.what());
  }
}

namespace {

void WriteCsvText(std::ostream &out, std::string_view text, bool userText = false) {
  out << '"';
  if (userText) {
    const auto first = text.find_first_not_of(' ');
    if (first != std::string_view::npos && std::string_view("=+-@").find(text[first]) != std::string_view::npos)
      out << '\'';
  }
  for (const char character : text) {
    if (character == '"') out << '"';
    out << character;
  }
  out << '"';
}

struct DisplayedMeasurement {
  double value{};
  std::string unit;
};

DisplayedMeasurement DisplayMeasurement(const ReviewMeasurement &measurement) {
  using Unit = ReviewMeasurementDisplayUnit;
  const auto quantity = MeasurementQuantity(measurement.kind);
  if (quantity == Quantity::Angle) {
    if (measurement.displayUnit == Unit::Degrees)
      return {measurement.canonicalValue * (180.0 / std::numbers::pi), "deg"};
    return {measurement.canonicalValue, "rad"};
  }
  if (!measurement.metersPerRendererUnit)
    return {measurement.canonicalValue, std::string(EnumName(measurement.canonicalUnit, kCanonicalUnits))};
  constexpr std::array factors{1.0, 100.0, 1000.0};
  const double linear = factors[static_cast<size_t>(measurement.displayUnit)];
  auto label = std::string(EnumName(measurement.displayUnit, kDisplayUnits));
  if (quantity == Quantity::Area) return {measurement.canonicalValue * linear * linear, label + "^2"};
  if (quantity == Quantity::Volume) return {measurement.canonicalValue * linear * linear * linear, label + "^3"};
  return {measurement.canonicalValue * linear, std::move(label)};
}

}  // namespace

bool HasClosedReviewMeasurementBoundary(std::span<const ReviewMeasurementAnchor> anchors) {
  if (anchors.size() < 3 || !anchors.back().worldEdge) return false;
  const auto *previous = &*anchors.back().worldEdge;
  for (const auto &anchor : anchors) {
    if (!anchor.fromGeometry || anchor.snapKind != ReviewMeasurementSnapKind::Vertex ||
        !anchor.source || !anchor.source->edgeCorners || !anchor.worldEdge)
      return false;
    const auto [firstCorner, lastCorner] = *anchor.source->edgeCorners;
    if (firstCorner >= 3 || lastCorner >= 3 || firstCorner == lastCorner) return false;
    ReviewMeasurementPoint startWeights{};
    startWeights[firstCorner] = 1.0;
    const auto &edge = *anchor.worldEdge;
    if (anchor.source->barycentric != startWeights || anchor.worldPosition != edge[0] ||
        edge[0] == edge[1] || !FinitePoint(edge[0]) || !FinitePoint(edge[1]))
      return false;

    // Adjacent source faces reconstruct their corners with different triangle
    // origins. Allow double rounding in those reconstructions, independently
    // of the circle fit's geometric tolerance.
    for (size_t axis = 0; axis < edge[0].size(); ++axis) {
      const double magnitude = std::max({std::abs((*previous)[0][axis]), std::abs((*previous)[1][axis]),
                                        std::abs(edge[0][axis]), std::abs(edge[1][axis])});
      const double tolerance = 8.0 * std::numeric_limits<double>::epsilon() * magnitude;
      if (!(std::abs((*previous)[1][axis] - edge[0][axis]) <= tolerance)) return false;
    }
    previous = &edge;
  }
  return true;
}

std::string_view ReviewMeasurementStatusLabel(ReviewMeasurementStatus status) {
  return EnumName(status, kMeasurementStatusLabels);
}

std::string ExportReviewMeasurementsCsv(std::span<const ReviewMeasurement> measurements) {
  ValidateMeasurements(measurements);
  const bool hasCircles = std::ranges::any_of(measurements, [](const auto &measurement) {
    return measurement.circle.has_value();
  });
  const bool hasThickness = std::ranges::any_of(measurements, [](const auto &measurement) {
    return measurement.thickness.has_value();
  });
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(std::numeric_limits<double>::max_digits10)
      << "id,name,kind,visible,status,canonical_value,canonical_unit,display_value,display_unit,"
         "horizontal_canonical,elevation_canonical,calibration,meters_per_renderer_unit,anchors_json,"
         "plane,loop_vertex_counts_json,region_box_json";
  if (hasCircles) out << ",circle_renderer_units_json,circle_sample_count";
  if (hasThickness) out << ",thickness_mode,thickness_direction_world_json";
  out << "\r\n";
  for (const auto &measurement : measurements) {
    const auto display = DisplayMeasurement(measurement);
    out << measurement.id << ',';
    WriteCsvText(out, measurement.name, true);
    out << ',' << EnumName(measurement.kind, kMeasurementKinds) << ',' << (measurement.visible ? "yes" : "no") << ',';
    WriteCsvText(out, ReviewMeasurementStatusLabel(measurement.status));
    out << ',' << measurement.canonicalValue << ',';
    WriteCsvText(out, EnumName(measurement.canonicalUnit, kCanonicalUnits));
    out << ',';
    if (std::isfinite(display.value)) out << display.value;
    out << ',';
    WriteCsvText(out, display.unit);
    out << ',';
    if (measurement.horizontalDistance) out << *measurement.horizontalDistance;
    out << ',';
    if (measurement.elevationDelta) out << *measurement.elevationDelta;
    out << ',' << EnumName(measurement.calibrationStatus, kCalibrationStatuses) << ',';
    if (measurement.metersPerRendererUnit) out << *measurement.metersPerRendererUnit;
    out << ',';
    WriteCsvText(out, WriteAnchors(measurement.anchors).dump());
    out << ',';
    if (measurement.kind == ReviewMeasurementKind::PlanarArea || measurement.kind == ReviewMeasurementKind::SurfaceArea)
      WriteCsvText(out, EnumName(measurement.plane, kMeasurementPlanes));
    out << ',';
    if (measurement.kind == ReviewMeasurementKind::PlanarArea)
      WriteCsvText(out, Json(measurement.loopVertexCounts).dump());
    out << ',';
    if (measurement.regionBox) WriteCsvText(out, WriteRegionBox(*measurement.regionBox).dump());
    if (hasCircles) {
      out << ',';
      if (measurement.circle) {
        WriteCsvText(out, WriteCircle(*measurement.circle).dump());
        out << ',' << measurement.circle->sampleCount;
      } else {
        out << ',';
      }
    }
    if (hasThickness) {
      out << ',';
      if (measurement.thickness) WriteCsvText(out, EnumName(measurement.thickness->mode, kThicknessModes));
      out << ',';
      if (measurement.thickness) WriteCsvText(out, Json(measurement.thickness->direction).dump());
    }
    out << "\r\n";
  }
  auto csv = std::move(out).str();
  if (csv.size() > kMaxProjectBytes) Invalid("the measurement table exceeds the 32 MiB size limit");
  return csv;
}

std::string ExportReviewInspectionCsv(const ReviewProject &project) {
  ValidateMeasurements(project.measurements);
  ValidateInspectionCharacteristics(project.inspectionChecks);
  std::unordered_map<uint32_t, const ReviewMeasurement *> measurements;
  for (const auto &measurement : project.measurements) measurements.emplace(measurement.id, &measurement);

  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::setprecision(std::numeric_limits<double>::max_digits10)
      << "id,name,unit,nominal,lower_deviation,upper_deviation,include_lower,include_upper,"
         "lower_limit,upper_limit,measured,signed_deviation,canonical_unit,canonical_nominal,canonical_lower_limit,"
         "canonical_upper_limit,canonical_measured,canonical_signed_deviation,outcome,indeterminate_reason,"
         "observation_origin,measurement_id,measurement_kind,measurement_status,baseline_provenance_json,"
         "current_provenance_json,different_source_revision\r\n";
  const auto writeNumber = [&](std::optional<double> value) {
    if (value) out << *value;
    out << ',';
  };
  for (const auto &check : project.inspectionChecks) {
    const auto found = check.measurementId ? measurements.find(*check.measurementId) : measurements.end();
    const auto *measurement = found != measurements.end() ? found->second : nullptr;
    const auto evaluation = EvaluateInspectionCharacteristic(check, measurement);
    const auto canonical = [&](std::optional<double> value) {
      return value ? CanonicalInspectionValue(*value, check.unit) : std::nullopt;
    };
    const auto nominalCanonical = canonical(check.nominal);
    std::optional<double> measuredCanonical;
    // Use the exact model observation used by the comparison. Converting back
    // from the presentation unit can change a value close to either bound.
    if (evaluation.measured) {
      if (check.survey) measuredCanonical = CanonicalInspectionValue(check.survey->value, check.survey->unit);
      else if (measurement) measuredCanonical = measurement->canonicalValue;
    }
    out << check.id << ',';
    WriteCsvText(out, check.name, true);
    out << ',';
    WriteCsvText(out, EnumName(check.unit, kInspectionUnits));
    out << ',' << check.nominal << ',' << check.lowerDeviation << ',' << check.upperDeviation << ','
        << (check.includeLower ? "true" : "false") << ',' << (check.includeUpper ? "true" : "false") << ',';
    writeNumber(evaluation.lowerLimit);
    writeNumber(evaluation.upperLimit);
    writeNumber(evaluation.measured);
    writeNumber(evaluation.signedDeviation);
    WriteCsvText(out, EnumName(check.unit, kInspectionCanonicalUnits));
    out << ',';
    writeNumber(nominalCanonical);
    writeNumber(canonical(evaluation.lowerLimit));
    writeNumber(canonical(evaluation.upperLimit));
    writeNumber(measuredCanonical);
    writeNumber(measuredCanonical && nominalCanonical ? std::optional{*measuredCanonical - *nominalCanonical}
                                                     : std::nullopt);
    out << EnumName(evaluation.outcome, kInspectionOutcomes) << ',' << EnumName(evaluation.reason, kInspectionReasons) << ',';
    if (evaluation.provenance) out << EnumName(evaluation.provenance->origin, kInspectionOrigins);
    else if (check.survey) out << EnumName(InspectionObservationOrigin::RegisteredSurvey, kInspectionOrigins);
    else if (check.measurementId) out << EnumName(InspectionObservationOrigin::ModelGeometry, kInspectionOrigins);
    out << ',';
    if (check.measurementId) out << *check.measurementId;
    out << ',';
    if (measurement) out << EnumName(measurement->kind, kMeasurementKinds);
    out << ',';
    if (measurement) out << EnumName(measurement->status, kMeasurementStatuses);
    out << ',';
    if (check.baseline) WriteCsvText(out, WriteInspectionProvenance(*check.baseline).dump());
    out << ',';
    if (evaluation.provenance) WriteCsvText(out, WriteInspectionProvenance(*evaluation.provenance).dump());
    out << ',';
    if (check.baseline && evaluation.provenance) out << (evaluation.differentSourceRevision ? "true" : "false");
    out << "\r\n";
  }
  auto csv = std::move(out).str();
  if (csv.size() > kMaxProjectBytes) Invalid("the inspection table exceeds the 32 MiB size limit");
  return csv;
}

namespace {

fs::path ReviewCsvTarget(const fs::path &path, const ReviewProject &project) {
  const auto file = ProjectFile(path);
  auto extension = GenericPath(file.extension());
  std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (extension != ".csv") Invalid("review table destination requires a .csv extension");
  ValidateSaveTarget(file, project);
  return file;
}

}  // namespace

void SaveReviewMeasurementsCsv(const fs::path &path, const ReviewProject &project) {
  const auto file = ReviewCsvTarget(path, project);
  writeFileAtomically(file, ExportReviewMeasurementsCsv(project.measurements));
}

void SaveReviewInspectionCsv(const fs::path &path, const ReviewProject &project, const fs::path &projectPath,
                             bool replaceExisting) {
  const auto file = ReviewCsvTarget(path, project);
  if (!projectPath.empty() && FileAlias(file, ProjectFile(projectPath)))
    Invalid("the inspection table destination is the review project file");
  writeFileAtomically(file, ExportReviewInspectionCsv(project),
                      replaceExisting ? AtomicFilePublication::ReplaceExisting : AtomicFilePublication::CreateNew);
}

}  // namespace container::util
