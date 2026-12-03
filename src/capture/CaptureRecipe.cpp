#include "CaptureRecipe.h"

#include "Container/capture/LocalCapture.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace container::capture::detail {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using util::ContentFingerprint;
constexpr std::string_view recipeSchema = "container.sensor-capture-recipe";
constexpr uint32_t maxSamples = 1'000'000;
constexpr uint32_t maxIndex = std::numeric_limits<int32_t>::max();
constexpr size_t maxEntries = 65'536;
constexpr size_t maxMetadata = 16 * 1024 * 1024;
constexpr size_t maxGltfJson = 128 * 1024 * 1024;
constexpr double maxFloat = std::numeric_limits<float>::max();
constexpr double minNormalFloat = std::numeric_limits<float>::min();

[[noreturn]] void invalid(std::string_view context, std::string_view message) {
  throw CaptureError(ErrorCode::InvalidRecipe, std::string(context) + ": " + std::string(message));
}

void require(bool condition, std::string_view context, std::string_view message) {
  if (!condition) invalid(context, message);
}

void version(const Json& value, std::string_view schema, std::string_view context) {
  if (!value.is_object() || !value.contains("schema") || !value["schema"].is_string() ||
      value["schema"].get_ref<const std::string&>() != schema ||
      !value.contains("version") || !value["version"].is_number_integer() || value["version"] != 1) {
    throw CaptureError(ErrorCode::IncompatibleVersion, std::string(context) +
        ": expected " + std::string(schema) + " version 1");
  }
}

void keys(const Json& value, std::string_view context,
          std::initializer_list<std::string_view> required,
          std::initializer_list<std::string_view> optional = {}) {
  require(value.is_object(), context, "expected an object");
  for (const auto name : required)
    if (!value.contains(name)) invalid(context, "missing field " + std::string(name));
  for (auto item = value.begin(); item != value.end(); ++item)
    if (std::ranges::find(required, std::string_view(item.key())) == required.end() &&
        std::ranges::find(optional, std::string_view(item.key())) == optional.end())
      invalid(context, "unknown field " + item.key());
}

const Json& array(const Json& value, std::string_view context,
                  size_t minimum = 0, size_t maximum = maxEntries) {
  require(value.is_array() && value.size() >= minimum && value.size() <= maximum,
          context, "array size outside supported limits");
  return value;
}

const Json& fieldOr(const Json& object, std::string_view key, const Json& fallback) {
  const auto item = object.find(key);
  return item == object.end() ? fallback : *item;
}

uint64_t integer(const Json& value, std::string_view context, uint64_t minimum, uint64_t maximum) {
  require(value.is_number_integer() && (value.is_number_unsigned() || value.get<int64_t>() >= 0),
          context, "expected an unsigned integer");
  const auto result = value.get<uint64_t>();
  require(result >= minimum && result <= maximum, context, "integer outside supported range");
  return result;
}

double number(const Json& value, std::string_view context, double minimum, double maximum) {
  require(value.is_number(), context, "expected a number");
  const auto result = value.get<double>();
  require(std::isfinite(result) && result >= minimum && result <= maximum,
          context, "number outside supported range");
  return result;
}

const std::string& string(const Json& value, std::string_view context) {
  require(value.is_string(), context, "expected a string");
  return value.get_ref<const std::string&>();
}

bool asciiAlnum(unsigned char ch) {
  return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

bool identifier(std::string_view value) {
  return !value.empty() && value.size() <= 64 && asciiAlnum(value.front()) &&
         std::ranges::all_of(value, [](unsigned char ch) { return asciiAlnum(ch) || ch == '_' || ch == '-'; });
}

std::string lowerAscii(std::string text) {
  for (auto& ch : text)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  return text;
}

bool controlledText(std::string_view value) {
  return std::ranges::any_of(value, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

// JSON strings are already validated UTF-8. Count Unicode characters rather than
// encoded bytes in names and paths, matching the version-1 recipe limits.
size_t stringLength(std::string_view value) {
  return static_cast<size_t>(std::ranges::count_if(value, [](unsigned char ch) { return (ch & 0xc0) != 0x80; }));
}

bool nonblank(std::string_view value) {
  // Python's Unicode whitespace set, with C0 controls already rejected.
  constexpr std::array<std::string_view, 20> whitespace{
      " ", "\xc2\x85", "\xc2\xa0", "\xe1\x9a\x80", "\xe2\x80\x80", "\xe2\x80\x81",
      "\xe2\x80\x82", "\xe2\x80\x83", "\xe2\x80\x84", "\xe2\x80\x85", "\xe2\x80\x86",
      "\xe2\x80\x87", "\xe2\x80\x88", "\xe2\x80\x89", "\xe2\x80\x8a", "\xe2\x80\xa8",
      "\xe2\x80\xa9", "\xe2\x80\xaf", "\xe2\x81\x9f", "\xe3\x80\x80"};
  while (!value.empty()) {
    const auto space = std::ranges::find_if(whitespace, [&](auto prefix) { return value.starts_with(prefix); });
    if (space == whitespace.end()) return true;
    value.remove_prefix(space->size());
  }
  return false;
}

const std::string& name(const Json& value, std::string_view context) {
  const auto& text = string(value, context);
  require(stringLength(text) <= 512 && !controlledText(text) && nonblank(text),
          context, "expected nonblank text without control characters");
  return text;
}

std::optional<uint64_t> decimal(std::string_view value, size_t maximumDigits) {
  if (value.empty() || value.size() > maximumDigits || (value.front() == '0' && value.size() > 1))
    return std::nullopt;
  uint64_t parsed{};
  const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (result.ec != std::errc{} || result.ptr != value.data() + value.size()) return std::nullopt;
  return parsed;
}

uint64_t recipeSeed(const Json& value) {
  if (!value.is_string()) return integer(value, "seed", 0, std::numeric_limits<uint64_t>::max());
  const auto parsed = decimal(string(value, "seed"), 20);
  require(parsed.has_value(), "seed", "expected a decimal uint64");
  return *parsed;
}

std::vector<std::string_view> components(std::string_view path) {
  std::vector<std::string_view> parts;
  for (;;) {
    const auto separator = path.find('/');
    parts.push_back(path.substr(0, separator));
    if (separator == std::string_view::npos) return parts;
    path.remove_prefix(separator + 1);
  }
}

std::string genericPath(const fs::path& path) {
  const auto encoded = path.generic_u8string();
  return {encoded.begin(), encoded.end()};
}

bool sameComponent(const fs::path& lhs, const fs::path& rhs) {
#ifdef _WIN32
  return CompareStringOrdinal(lhs.c_str(), static_cast<int>(lhs.native().size()),
                              rhs.c_str(), static_cast<int>(rhs.native().size()), TRUE) == CSTR_EQUAL;
#else
  return lhs == rhs;
#endif
}

fs::path packageReference(std::string_view reference, std::string_view context, bool allowParent = false) {
  require(!reference.empty() && stringLength(reference) <= 4096 && !controlledText(reference) &&
          reference.find_first_of("\\:") == std::string_view::npos,
          context, "expected a relative file path with forward slashes");
  const auto parts = components(reference);
  const auto filePart = [](std::string_view value) { return !value.empty() && value != "." && value != ".."; };
  require(!parts.front().empty() && filePart(parts.back()) &&
          (allowParent || std::ranges::all_of(parts, filePart)), context, "expected a relative file");
  return util::pathFromUtf8(reference);
}

fs::path packageFile(const fs::path& root, const fs::path& base, std::string_view reference,
                     std::string_view context, bool allowParent = false) {
  std::error_code error;
  const auto resolved = fs::canonical(base / packageReference(reference, context, allowParent), error);
  require(!error && fs::is_regular_file(resolved, error), context, "file does not exist: " + std::string(reference));
  const auto matching = std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end(), sameComponent);
  require(matching.first == root.end() && matching.second != resolved.end(), context,
          "file must resolve inside the recipe directory: " + std::string(reference));
  return resolved;
}

Json parse(std::string_view bytes, std::string_view context) {
  try {
    constexpr size_t maxDepth = 1024;
    std::vector<std::set<std::string>> names;
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
      const auto level = static_cast<size_t>(depth);
      if (level >= maxDepth) invalid(context, "JSON exceeds the nesting limit");
      if (event == Json::parse_event_t::object_start) {
        if (names.size() < level + 2) names.resize(level + 2);
        names[level + 1].clear();
      }
      if (event == Json::parse_event_t::key && !names[level].insert(value.get<std::string>()).second)
        invalid(context, "duplicate JSON field " + value.get<std::string>());
      return true;
    });
  } catch (const Json::exception& error) {
    invalid(context, error.what());
  }
}

std::string readBounded(std::istream& stream, size_t size, std::string_view context) {
  std::string bytes(size, '\0');
  stream.read(bytes.data(), static_cast<std::streamsize>(size));
  require(!stream.bad(), context, "could not read file");
  bytes.resize(static_cast<size_t>(stream.gcount()));
  return bytes;
}

Json fingerprintJson(const ContentFingerprint& input) {
  return {{"sha256", input.digest}, {"byteSize", input.byteSize}};
}

Json documentFingerprint(std::string_view bytes) {
  return fingerprintJson(util::FingerprintContent(std::span(
      reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size())));
}

Json draftFingerprint(const Json& document, std::string_view context) {
  const auto bytes = serializeRecipeDocument(document);
  require(bytes.size() <= maxMetadata, context, "JSON exceeds the 16 MiB limit");
  return documentFingerprint(bytes);
}

std::pair<Json, Json> readDocument(const fs::path& path, std::string_view context) {
  std::error_code error;
  const auto size = fs::file_size(path, error);
  require(!error, context, "could not read file " + util::pathToUtf8(path));
  require(size <= maxMetadata, context, "JSON exceeds the 16 MiB limit");
  std::ifstream stream(path, std::ios::binary);
  require(stream.is_open(), context, "could not open file " + util::pathToUtf8(path));
  const auto bytes = readBounded(stream, static_cast<size_t>(size) + 1, context);
  require(bytes.size() == size, context, "JSON file size changed while reading");
  return {parse(bytes, context), documentFingerprint(bytes)};
}

void checkFingerprint(const Json& expected, const Json& computed, std::string_view context) {
  keys(expected, context, {"sha256", "byteSize"});
  static_cast<void>(integer(expected["byteSize"], context, 0, std::numeric_limits<uint64_t>::max()));
  require(expected == computed, context, "SHA-256 or byte size does not match the labelled file");
}

using ClassMap = std::map<uint32_t, std::string>;

ClassMap classes(const Json& entries, std::string_view context) {
  ClassMap result;
  std::set<std::string> names;
  for (const auto& entry : array(entries, context, 1)) {
    keys(entry, context, {"semanticId", "name"});
    const auto id = static_cast<uint32_t>(integer(entry["semanticId"], context, 1, UINT32_MAX));
    auto label = name(entry["name"], context);
    require(names.insert(label).second && result.emplace(id, std::move(label)).second,
            context, "duplicate class ID or name");
  }
  return result;
}

struct Range { double low{}, high{}; };
struct Pose {
  std::array<Range, 3> xyz, rpy;
  std::optional<uint32_t> nodeIndex;
};
struct Camera {
  Json intrinsics;
  Pose pose;
  std::map<std::string, std::map<std::string, Range>> noise;
};

Range range(const Json& value, std::string_view context, double minimum, double maximum) {
  array(value, context, 2, 2);
  const Range result{number(value[0], context, minimum, maximum), number(value[1], context, minimum, maximum)};
  require(result.low <= result.high, context, "range minimum exceeds maximum");
  return result;
}

std::array<Range, 3> axisRanges(const Json& value, std::string_view context, double limit) {
  array(value, context, 3, 3);
  std::array<Range, 3> result;
  for (size_t axis = 0; axis < result.size(); ++axis)
    result[axis] = range(value[axis], context, -limit, limit);
  return result;
}

Pose pose(const Json& value, std::string_view context, bool allowNode = false) {
  if (allowNode) keys(value, context, {"xyz", "rpy"}, {"nodeIndex"});
  else keys(value, context, {"xyz", "rpy"});
  Pose result{axisRanges(value["xyz"], std::string(context) + ".xyz", 1e6),
              axisRanges(value["rpy"], std::string(context) + ".rpy", 2 * std::numbers::pi), std::nullopt};
  if (value.contains("nodeIndex"))
    result.nodeIndex = static_cast<uint32_t>(integer(value["nodeIndex"], context, 0, maxIndex));
  return result;
}

Camera camera(const Json& value) {
  keys(value, "camera", {"intrinsics", "worldFromBase"}, {"depthNoise", "rgbNoise"});
  const auto& intrinsics = value["intrinsics"];
  keys(intrinsics, "camera.intrinsics", {"width", "height", "fx", "fy", "cx", "cy", "nearMeters", "farMeters"});
  const auto width = integer(intrinsics["width"], "camera.intrinsics.width", 1, 8192);
  const auto height = integer(intrinsics["height"], "camera.intrinsics.height", 1, 8192);
  require(width * height <= 8'388'608, "camera.intrinsics", "image exceeds the 8388608 pixel limit");
  for (const auto& [focalKey, offsetKey, size] : {std::tuple{"fx", "cx", width}, {"fy", "cy", height}}) {
    const auto extent = static_cast<double>(size);
    const auto upper = maxFloat * (extent / 2);
    const auto focal = number(intrinsics[focalKey], focalKey, 0, upper);
    require(static_cast<float>(2 * (focal / extent)) > 0, focalKey, "projection scale must be positive in float32");
    const auto offset = number(intrinsics[offsetKey], offsetKey, -upper, upper);
    require(std::abs(2 * (offset / extent) - 1) <= maxFloat, offsetKey, "projection offset must be finite");
  }
  const auto nearMeters = number(intrinsics["nearMeters"], "camera.intrinsics.nearMeters", 0, maxFloat);
  const auto farMeters = number(intrinsics["farMeters"], "camera.intrinsics.farMeters", 0, maxFloat);
  require(static_cast<float>(nearMeters) > 0 && static_cast<float>(nearMeters) < static_cast<float>(farMeters),
          "camera.intrinsics", "require 0 < nearMeters < farMeters in float32");
  const auto coefficient = nearMeters / (farMeters - nearMeters);
  for (auto depth : {coefficient, nearMeters * (1 + coefficient)})
    require(depth <= maxFloat && static_cast<float>(depth) > 0, "camera.intrinsics", "invalid depth projection");
  Camera result{intrinsics, pose(value["worldFromBase"], "camera.worldFromBase"), {}};
  if (value.contains("depthNoise")) {
    const auto& noise = value["depthNoise"];
    keys(noise, "camera.depthNoise", {"stdDevMeters", "dropoutProbability"});
    result.noise["depthNoise"] = {
        {"stdDevMeters", range(noise["stdDevMeters"], "camera.depthNoise.stdDevMeters", 0, 10)},
        {"dropoutProbability", range(noise["dropoutProbability"], "camera.depthNoise.dropoutProbability", 0, 1)}};
  }
  if (value.contains("rgbNoise")) {
    const auto& noise = value["rgbNoise"];
    keys(noise, "camera.rgbNoise", {"stdDevLinear"});
    result.noise["rgbNoise"] = {{"stdDevLinear", range(noise["stdDevLinear"], "camera.rgbNoise.stdDevLinear", 0, 1)}};
  }
  return result;
}

std::array<double, 3> colorVector(const Json& value, std::string_view context, double minimum) {
  array(value, context, 3, 3);
  std::array<double, 3> result;
  for (size_t axis = 0; axis < result.size(); ++axis) {
    const auto component = number(value[axis], context, minimum, 1);
    require(component == 0 || std::abs(component) >= minNormalFloat, context, "component must fit normal float32");
    result[axis] = component;
  }
  return result;
}

std::pair<Json, Json> appearance(const Json& value) {
  keys(value, "appearance", {"lighting", "backgrounds"});
  std::set<std::string> names;
  auto lights = Json::array();
  for (const auto& entry : array(value["lighting"], "appearance.lighting", 1)) {
    keys(entry, "appearance.lighting", {"name"}, {"direction", "color", "intensity", "environmentIntensity"});
    const auto& lightName = name(entry["name"], "appearance.lighting.name");
    require(names.insert(lightName).second, "appearance.lighting.name", "duplicate light choice name");
    Json light{{"name", lightName}};
    if (entry.contains("direction")) {
      const auto direction = colorVector(entry["direction"], "appearance.lighting.direction", -1);
      require(std::hypot(direction[0], direction[1], direction[2]) >= 0.001,
              "appearance.lighting.direction", "must have length of at least 0.001");
      light["direction"] = direction;
    }
    if (entry.contains("color")) light["color"] = colorVector(entry["color"], "appearance.lighting.color", 0);
    for (const auto* key : {"intensity", "environmentIntensity"})
      if (entry.contains(key)) light[key] = number(entry[key], key, 0, 16);
    lights.push_back(std::move(light));
  }
  auto backgrounds = Json::array();
  for (const auto& entry : array(value["backgrounds"], "appearance.backgrounds", 1))
    backgrounds.push_back(entry.is_null() ? Json{} : Json(colorVector(entry, "appearance.backgrounds", 0)));
  return {std::move(lights), std::move(backgrounds)};
}

uint32_t readLittleEndian(std::string_view bytes) {
  uint32_t result{};
  for (uint32_t i = 0; i < 4; ++i) result |= uint32_t(static_cast<unsigned char>(bytes[i])) << (8 * i);
  return result;
}

Json gltfJson(const fs::path& path, uint64_t size) {
  const auto context = util::pathToUtf8(path);
  std::ifstream stream(path, std::ios::binary);
  require(stream.is_open(), context, "could not open the glTF asset");
  std::string bytes;
  if (lowerAscii(util::pathToUtf8(path.extension())) == ".glb") {
    const auto header = readBounded(stream, 20, context);
    require(header.size() == 20 && size >= 20, context, "incomplete GLB header");
    const auto chunk = readLittleEndian(std::string_view(header).substr(12));
    require(header.starts_with("glTF") && readLittleEndian(std::string_view(header).substr(4)) == 2 &&
            readLittleEndian(std::string_view(header).substr(8)) == size && header.substr(16) == "JSON" &&
            chunk && chunk % 4 == 0 && chunk <= std::min<uint64_t>(size - 20, maxGltfJson),
            context, "invalid or oversized GLB JSON chunk");
    bytes = readBounded(stream, chunk, context);
    require(bytes.size() == chunk, context, "truncated GLB JSON chunk");
  } else {
    require(size <= maxGltfJson, context, "glTF JSON exceeds the 128 MiB limit");
    bytes = readBounded(stream, static_cast<size_t>(size) + 1, context);
    require(bytes.size() == size, context, "glTF JSON size changed while reading");
  }
  auto document = parse(bytes, context);
  require(document.is_object() && document.contains("asset") && document["asset"].is_object() &&
          document["asset"].contains("version") && document["asset"]["version"] == "2.0",
          context, "expected a glTF 2.0 asset");
  return document;
}

void checkScene(const Json& document, uint32_t sceneIndex, const std::set<uint32_t>& targets,
                const std::vector<int32_t>& variants) {
  const auto emptyArray = Json::array();
  const auto emptyObject = Json::object();
  const auto& scenes = array(fieldOr(document, "scenes", emptyArray), "asset.scenes", 1, maxIndex);
  require(sceneIndex < scenes.size(), "sceneIndex", "does not exist in the glTF asset");
  const auto& extensions = fieldOr(document, "extensions", emptyObject);
  require(extensions.is_object(), "asset.extensions", "expected an object");
  const auto& variantExtension = fieldOr(extensions, "KHR_materials_variants", emptyObject);
  require(variantExtension.is_object(), "asset.KHR_materials_variants", "expected an object");
  const auto& available = array(fieldOr(variantExtension, "variants", emptyArray), "asset.variants", 0, maxIndex);
  for (const auto variant : variants)
    require(variant < static_cast<int32_t>(available.size()), "materialVariants", "variant is unavailable");
  if (targets.empty()) return;

  const auto& nodes = array(fieldOr(document, "nodes", emptyArray), "asset.nodes", 1, maxIndex);
  const auto& scene = scenes[sceneIndex];
  require(scene.is_object(), "asset.scenes", "expected an active scene object");
  std::vector<std::pair<uint32_t, bool>> pending;
  const auto append = [&](const Json& children, bool ancestorTargeted) {
    for (const auto& node : array(children, "asset.scene.nodes", 0, maxIndex))
      pending.emplace_back(integer(node, "asset.node index", 0, nodes.size() - 1), ancestorTargeted);
  };
  append(fieldOr(scene, "nodes", emptyArray), false);
  std::vector<bool> visited(nodes.size());
  size_t found{};
  while (!pending.empty()) {
    const auto [index, ancestorTargeted] = pending.back();
    pending.pop_back();
    require(!visited[index], "asset.nodes", "node must have one path from the active scene root");
    visited[index] = true;
    const auto targeted = targets.contains(index);
    require(!(targeted && ancestorTargeted), "objectPoses", "node overlaps an ancestor pose target");
    if (targeted) ++found;
    require(nodes[index].is_object(), "asset.nodes", "expected a node object");
    append(fieldOr(nodes[index], "children", emptyArray), targeted || ancestorTargeted);
  }
  require(found == targets.size(), "objectPoses", "one or more nodes are outside the active scene");
}

std::string uriPath(std::string_view encoded) {
  std::string decoded;
  decoded.reserve(encoded.size());
  for (size_t index = 0; index < encoded.size(); ++index) {
    if (encoded[index] == '%' && encoded.size() - index >= 3) {
      unsigned escaped{};
      const char* begin = encoded.data() + index + 1;
      const auto result = std::from_chars(begin, begin + 2, escaped, 16);
      if (result.ec == std::errc{} && result.ptr == begin + 2) {
        decoded.push_back(static_cast<char>(escaped));
        index += 2;
        continue;
      }
    }
    decoded.push_back(encoded[index]);
  }
  return decoded;
}

void checkResources(const fs::path& root, const fs::path& assetPath, const Json& gltf,
                    const std::set<fs::path>& dependencies) {
  const auto empty = Json::array();
  for (const auto* key : {"buffers", "images"}) {
    const auto context = std::string("asset.") + key;
    for (const auto& entry : array(fieldOr(gltf, key, empty), context, 0, maxIndex)) {
      require(entry.is_object(), context, "expected an object");
      if (!entry.contains("uri")) continue;
      const auto& uri = string(entry["uri"], context);
      if (uri.starts_with("data:")) continue;
      const auto decoded = uriPath(uri);
      // Strict UTF-8 is required after decoding percent escapes as well.
      try { static_cast<void>(Json(decoded).dump()); }
      catch (const Json::exception&) { invalid(context, "file URI is not valid UTF-8"); }
      const auto path = packageFile(root, assetPath.parent_path(), decoded, context, true);
      require(dependencies.contains(path), context, "missing label dependency fingerprint for " + uri);
    }
  }
}

struct Source {
  fs::path assetPath, labelsPath;
  uint32_t count{}, endOrdinal{};
  std::vector<Pose> poses;
  std::vector<int32_t> variants;
  Json receipt;
  Json sceneSource;
};

Source source(const fs::path& root, const Json& value, const ClassMap& classMap,
              const Json* draftLabels, std::vector<Json>* documents) {
  keys(value, "source", {"id", "group", "asset", "labels", "sceneIndex", "metersPerSourceUnit", "sampleCount"},
       {"materialVariants", "objectPoses"});
  const auto& id = string(value["id"], "source.id");
  const auto& group = string(value["group"], "source.group");
  require(identifier(id) && identifier(group), "source", "invalid source ID or group");
  Source result;
  result.count = static_cast<uint32_t>(integer(value["sampleCount"], "source.sampleCount", 1, maxSamples));
  const auto scene = static_cast<uint32_t>(integer(value["sceneIndex"], "source.sceneIndex", 0, maxIndex));
  const auto scale = number(value["metersPerSourceUnit"], "source.metersPerSourceUnit", minNormalFloat, maxFloat);
  const auto defaultVariants = Json::array({-1});
  std::set<int32_t> seenVariants;
  for (const auto& entry : array(fieldOr(value, "materialVariants", defaultVariants), "materialVariants", 1)) {
    const auto variant = entry.is_number_integer() && entry == -1 ? -1 :
        static_cast<int32_t>(integer(entry, "materialVariants", 0, maxIndex));
    require(seenVariants.insert(variant).second, "materialVariants", "duplicate material variant");
    result.variants.push_back(variant);
  }
  const auto empty = Json::array();
  std::set<uint32_t> targets;
  for (const auto& entry : array(fieldOr(value, "objectPoses", empty), "objectPoses", 0, 1024)) {
    auto target = pose(entry, "objectPoses", true);
    require(targets.insert(target.nodeIndex.value_or(UINT32_MAX)).second, "objectPoses", "duplicate root or node target");
    result.poses.push_back(std::move(target));
  }
  require(!targets.contains(UINT32_MAX) || result.poses.size() == 1,
          "objectPoses", "cannot combine the assembly root with node targets");
  targets.erase(UINT32_MAX);
  std::ranges::sort(result.poses, {}, &Pose::nodeIndex);

  result.assetPath = packageFile(root, root, string(value["asset"], "source.asset"), "source.asset");
  const auto& labelReference = string(value["labels"], "source.labels");
  result.labelsPath = draftLabels ? root / packageReference(labelReference, "source.labels")
                                 : packageFile(root, root, labelReference, "source.labels");
  const auto extension = lowerAscii(util::pathToUtf8(result.assetPath.extension()));
  require(extension == ".gltf" || extension == ".glb", "source.asset", "expected a glTF or GLB file");
  const auto asset = util::FingerprintFileContent(result.assetPath);
  const auto [labels, labelHash] = draftLabels ? std::pair{*draftLabels, draftFingerprint(*draftLabels, "source.labels")}
                                              : readDocument(result.labelsPath, "source.labels");
  version(labels, "container.gltf-sensor-labels", "source.labels");
  for (const auto& [classId, className] : classes(fieldOr(labels, "classes", empty), "source.labels.classes")) {
    const auto expected = classMap.find(classId);
    require(expected != classMap.end() && expected->second == className, "source.labels.classes",
            "every label class must match the recipe class map");
  }
  const auto emptyObject = Json::object();
  result.sceneSource = fieldOr(labels, "source", emptyObject);
  auto& labelSource = result.sceneSource;
  keys(labelSource, "labels.source", {"primary", "dependencies", "metersPerSourceUnit", "sceneIndex"});
  checkFingerprint(labelSource["primary"], fingerprintJson(asset), "labels.source.primary");
  require(integer(labelSource["sceneIndex"], "labels.source.sceneIndex", 0, maxIndex) == scene,
          "labels.source.sceneIndex", "does not match the recipe scene");
  const auto labelScale = number(labelSource["metersPerSourceUnit"], "labels.source.metersPerSourceUnit", 0, maxFloat);
  require(static_cast<float>(scale) == static_cast<float>(labelScale), "labels.source.metersPerSourceUnit",
          "does not match the recipe import scale");
  std::set<fs::path> seenDependencies;
  auto& dependencies = labelSource["dependencies"];
  array(dependencies, "labels.source.dependencies");
  for (auto& entry : dependencies) {
    keys(entry, "labels.source.dependencies", {"path", "sha256", "byteSize"});
    const auto& reference = string(entry["path"], "labels.source.dependencies.path");
    const auto context = "labels.source.dependencies " + reference;
    const auto path = packageFile(root, result.assetPath.parent_path(), reference, context, true);
    require(seenDependencies.insert(path).second, context, "duplicate dependency file");
    checkFingerprint({{"sha256", entry["sha256"]}, {"byteSize", entry["byteSize"]}},
                     fingerprintJson(util::FingerprintFileContent(path)), context);
    entry["path"] = genericPath(util::pathFromUtf8(reference).lexically_normal());
  }
  std::ranges::sort(dependencies.get_ref<Json::array_t&>(), [](const Json& a, const Json& b) {
    return components(a["path"].get_ref<const std::string&>()) < components(b["path"].get_ref<const std::string&>());
  });
  const auto gltf = gltfJson(result.assetPath, asset.byteSize);
  checkScene(gltf, scene, targets, result.variants);
  checkResources(root, result.assetPath, gltf, seenDependencies);
  auto assetReceipt = fingerprintJson(asset);
  assetReceipt["path"] = value["asset"];
  auto labelReceipt = labelHash;
  labelReceipt["path"] = value["labels"];
  result.receipt = {{"id", id}, {"group", group}, {"sceneIndex", scene}, {"metersPerSourceUnit", scale},
                    {"asset", std::move(assetReceipt)}, {"labels", std::move(labelReceipt)},
                    {"dependencies", dependencies}};
  if (documents) documents->push_back(labels);
  return result;
}

uint64_t draw(uint64_t seed, std::string_view domain, std::string_view label) {
  const char prefix[] = "container.sensor-capture-recipe.v1\0";
  std::string bytes(prefix, sizeof(prefix) - 1);
  bytes.append(domain);
  bytes.push_back('\0');
  for (int shift = 56; shift >= 0; shift -= 8) bytes.push_back(static_cast<char>((seed >> shift) & 0xff));
  bytes.append(label);
  const auto digest = util::FingerprintContent(
      std::span(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size())).digest;
  uint64_t value{};
  std::from_chars(digest.data(), digest.data() + 16, value, 16);
  return value;
}

double sampleRange(const Range& bounds, uint64_t seed, std::string_view label) {
  const auto fraction = static_cast<double>(draw(seed, "range", label) >> 11) * 0x1.0p-53;
  // v1's Python sampler rounds the multiply before adding the lower bound.
  const volatile double offset = (bounds.high - bounds.low) * fraction;
  return bounds.low + offset;
}

Json samplePose(const Pose& poseValue, uint64_t seed, std::string_view label) {
  Json result = Json::object();
  for (const auto& [parameter, ranges] : {std::pair{"xyz", &poseValue.xyz}, {"rpy", &poseValue.rpy}}) {
    std::array<double, 3> coordinates;
    for (size_t axis = 0; axis < coordinates.size(); ++axis)
      coordinates[axis] = sampleRange((*ranges)[axis], seed,
          std::string(label) + "." + parameter + "." + std::to_string(axis));
    result[parameter] = coordinates;
  }
  if (poseValue.nodeIndex) result["nodeIndex"] = *poseValue.nodeIndex;
  return result;
}

size_t choice(uint64_t seed, std::string_view label, size_t count) {
  // Choice tables are bounded by maxEntries. Compute the high 64 bits of
  // draw * count with two portable 32-bit limbs to match Python's integer draw.
  const auto value = draw(seed, "choice", label);
  return static_cast<size_t>(((value >> 32) * count + (((value & 0xffffffffu) * count) >> 32)) >> 32);
}

} // namespace

std::string serializeRecipeDocument(const Json& document) {
  return document.dump(2) + '\n';
}

struct Recipe::Impl {
  uint64_t seed{};
  uint32_t sampleCount{};
  Json receipt, classReceipt, splits, lighting, backgrounds, channels;
  Camera camera;
  std::map<std::string, Source, std::less<>> sources;
  std::vector<const Source*> ordered;

  explicit Impl(const fs::path& path, RecipeDocuments* authored) {
    std::error_code error;
    const auto file = fs::canonical(path, error);
    require(!error, "recipe", "file does not exist: " + util::pathToUtf8(path));
    const auto [document, digest] = readDocument(file, "recipe");
    load(file.parent_path(), document, digest, nullptr, {}, authored);
  }

  Impl(const fs::path& directory, const Json& document, const Json& taxonomy, std::span<const Json> labels) {
    std::error_code error;
    const auto root = fs::canonical(directory, error);
    require(!error && fs::is_directory(root), "recipe", "package directory does not exist");
    load(root, document, draftFingerprint(document, "recipe"), &taxonomy, labels, nullptr);
  }

  void load(const fs::path& root, const Json& document, const Json& digest,
            const Json* taxonomy, std::span<const Json> labels, RecipeDocuments* authored) {
    version(document, recipeSchema, "recipe");
    keys(document, "recipe", {"schema", "version", "units", "seed", "classMap", "camera", "channels",
                              "sources", "splits", "appearance"});
    require(document["units"] == Json{{"length", "meters"}, {"angle", "radians"}, {"worldFrame", "REP-103"}},
            "units", "expected meters, radians and REP-103");
    seed = recipeSeed(document["seed"]);
    receipt = digest;
    receipt["schema"] = recipeSchema;
    receipt["version"] = 1;
    receipt["seed"] = std::to_string(seed);
    const auto& classReference = string(document["classMap"], "classMap");
    if (taxonomy) static_cast<void>(packageReference(classReference, "classMap"));
    auto [classDocument, classHash] = taxonomy ? std::pair{*taxonomy, draftFingerprint(*taxonomy, "classMap")}
        : readDocument(packageFile(root, root, classReference, "classMap"), "classMap");
    version(classDocument, "container.sensor-class-map", "classMap");
    keys(classDocument, "classMap", {"schema", "version", "classes"});
    const auto classMap = classes(classDocument["classes"], "classMap.classes");
    classReceipt = std::move(classHash);
    classReceipt["path"] = classReference;
    if (authored) *authored = {document, std::move(classDocument), {}};

    camera = detail::camera(document["camera"]);
    std::tie(lighting, backgrounds) = appearance(document["appearance"]);
    const auto& requestedChannels = array(document["channels"], "channels", 4, 5);
    std::set<std::string> requested;
    for (const auto& entry : requestedChannels)
      require(requested.insert(string(entry, "channels")).second, "channels", "duplicate output channel");
    channels = Json::array({"RGB", "Z", "InstanceID", "ClassID"});
    if (requested.contains("N")) channels.push_back("N");
    for (const auto& entry : channels) requested.erase(entry.get<std::string>());
    require(requested.empty() && channels.size() == requestedChannels.size(), "channels",
            "must contain RGB, Z, InstanceID and ClassID, optionally N");

    std::set<std::string> groups, foldedGroups, foldedSources;
    std::map<std::string, std::string> assetGroups;
    const auto& entries = array(document["sources"], "sources", 1);
    require(!taxonomy || labels.size() == entries.size(), "sources", "expected one label map per source");
    for (size_t index = 0; index < entries.size(); ++index) {
      auto item = source(root, entries[index], classMap, taxonomy ? &labels[index] : nullptr,
                         authored ? &authored->labels : nullptr);
      const auto id = item.receipt["id"].get<std::string>();
      const auto& group = item.receipt["group"].get_ref<const std::string&>();
      require(foldedSources.insert(lowerAscii(id)).second, "sources", "duplicate source ID");
      if (groups.insert(group).second)
        require(foldedGroups.insert(lowerAscii(group)).second, "sources", "group names must differ by more than case");
      const auto foundGroup = assetGroups.try_emplace(item.receipt["asset"]["sha256"].get<std::string>(), group).first;
      require(foundGroup->second == group, "sources", "identical glTF source files must use the same group");
      sampleCount += item.count;
      require(sampleCount <= maxSamples, "sources", "total sample count exceeds 1000000");
      sources.emplace(id, std::move(item));
    }
    splits = document["splits"];
    require(splits.is_object() && splits.size() == groups.size(), "splits", "expected one split per group");
    for (const auto& group : groups) {
      require(splits.contains(group), "splits", "missing group " + group);
      const auto& split = string(splits[group], "splits");
      require(split == "train" || split == "test" || split == "val" || split == "validation",
              "splits", "expected train, validation, val or test");
      if (split == "validation") splits[group] = "val";
    }
    uint32_t end{};
    ordered.reserve(sources.size());
    for (auto& [id, item] : sources) {
      end += item.count;
      item.endOrdinal = end;
      ordered.push_back(&item);
    }
  }
};

Recipe::Recipe(const fs::path& path, RecipeDocuments* documents) {
  try {
    impl_ = std::make_unique<Impl>(path, documents);
  } catch (const CaptureError&) {
    throw;
  } catch (const std::exception& error) {
    invalid("recipe", error.what());
  }
}

Recipe::Recipe(const fs::path& packageRoot, const Json& document,
               const Json& taxonomy, std::span<const Json> labels) {
  try {
    impl_ = std::make_unique<Impl>(packageRoot, document, taxonomy, labels);
  } catch (const CaptureError&) {
    throw;
  } catch (const std::exception& error) {
    invalid("recipe", error.what());
  }
}

Recipe::~Recipe() = default;
Recipe::Recipe(Recipe&&) noexcept = default;
Recipe& Recipe::operator=(Recipe&&) noexcept = default;

Json Recipe::batchInputs() const {
  auto sources = Json::array();
  for (const auto* source : impl_->ordered) {
    auto receipt = source->receipt;
    receipt["sampleCount"] = source->count;
    receipt["split"] = impl_->splits[receipt["group"].get_ref<const std::string&>()];
    sources.push_back(std::move(receipt));
  }
  return {{"recipe", impl_->receipt}, {"classMap", impl_->classReceipt},
          {"sources", std::move(sources)}, {"sampleCount", impl_->sampleCount}};
}

uint32_t Recipe::sampleCount() const { return impl_->sampleCount; }

std::string Recipe::sampleId(uint32_t ordinal) const {
  require(ordinal < impl_->sampleCount, "sampleId", "sample ordinal outside the recipe");
  const auto* source = *std::ranges::upper_bound(impl_->ordered, ordinal, {}, &Source::endOrdinal);
  return source->receipt["id"].get<std::string>() + ":" + std::to_string(ordinal - (source->endOrdinal - source->count));
}

SamplePlan Recipe::sample(std::string_view sampleId) const {
  const auto separator = sampleId.find(':');
  const auto sourceIt = impl_->sources.find(sampleId.substr(0, separator));
  const auto index = separator == std::string_view::npos ? std::nullopt : decimal(sampleId.substr(separator + 1), 7);
  require(sourceIt != impl_->sources.end() && index && *index < sourceIt->second.count,
          "sampleId", "unknown sample " + std::string(sampleId));
  const auto& source = sourceIt->second;
  const auto seed = draw(impl_->seed, "sample", sampleId);
  Json camera{{"schema", "container.sensor-camera"}, {"version", 1}, {"intrinsics", impl_->camera.intrinsics},
              {"worldFromBase", samplePose(impl_->camera.pose, seed, "camera")},
              {"timing", {{"ticksPerSecond", 60}, {"framesPerSecondMilliHz", 1000}, {"firstTick", 0}, {"lastTick", 0}}}};
  for (const auto& [section, fields] : impl_->camera.noise) {
    auto& noise = camera[section];
    for (const auto& [field, bounds] : fields) noise[field] = sampleRange(bounds, seed, section + "." + field);
    noise["seed"] = draw(seed, "noise", section);
  }
  Json objectPose;
  if (!source.poses.empty()) {
    auto poses = Json::array();
    for (const auto& pose : source.poses)
      poses.push_back(samplePose(pose, seed, "object." + (pose.nodeIndex ? std::to_string(*pose.nodeIndex) : "root")));
    objectPose = {{"schema", "container.sensor-gltf-object-pose"}, {"version", 1}, {"poses", std::move(poses)}};
  }
  auto channels = impl_->channels;
  if ((camera.contains("rgbNoise") && camera["rgbNoise"]["stdDevLinear"].get<double>() > 0) ||
      (camera.contains("depthNoise") && camera["depthNoise"]["dropoutProbability"].get<double>() > 0))
    channels.push_back("GroundTruthZ");
  return {source.assetPath, source.labelsPath,
          {{"sampleId", sampleId}, {"sampleIndex", *index}, {"sampleSeed", std::to_string(seed)},
           {"recipe", impl_->receipt}, {"classMap", impl_->classReceipt}, {"source", source.receipt},
           {"sceneSource", source.sceneSource}, {"camera", std::move(camera)}, {"objectPose", std::move(objectPose)},
           {"lighting", impl_->lighting[choice(seed, "lighting", impl_->lighting.size())]},
           {"materialVariant", source.variants[choice(seed, "material", source.variants.size())]},
           {"background", impl_->backgrounds[choice(seed, "background", impl_->backgrounds.size())]},
           {"channels", std::move(channels)}, {"split", impl_->splits[source.receipt["group"].get_ref<const std::string&>()]}}};
}

} // namespace container::capture::detail
