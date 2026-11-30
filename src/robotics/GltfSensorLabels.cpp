#include "Container/robotics/GltfSensorLabels.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace container::robotics {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::string_view kSchema = "container.gltf-sensor-labels";
constexpr size_t kMaxBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxEntries = 65'536;
constexpr size_t kMaxEvents = 2'000'000;
constexpr size_t kMaxDepth = 8;
constexpr size_t kMaxPathBytes = 4096;
constexpr size_t kMaxNameBytes = 512;

[[noreturn]] void invalid(std::string_view reason) {
  throw std::invalid_argument("glTF sensor labels: " + std::string(reason));
}

[[noreturn]] void stale(std::string_view reason) {
  throw std::invalid_argument("glTF sensor label map is stale: " + std::string(reason));
}

bool safeText(std::string_view text, size_t limit) {
  return !text.empty() && text.size() <= limit &&
      std::ranges::none_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
}

void checkFingerprint(const util::ContentFingerprint& fingerprint) {
  if (fingerprint.digest.size() != 64 || !std::ranges::all_of(fingerprint.digest, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      }))
    invalid("expected a lowercase SHA-256 fingerprint");
}

bool validScale(double scale) {
  return scale > 0 && scale <= std::numeric_limits<float>::max() && static_cast<float>(scale) > 0;
}

std::string genericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

fs::path readRelativePath(std::string_view text) {
  if (!safeText(text, kMaxPathBytes) || text.starts_with('/') || text.starts_with('\\') ||
      (text.size() >= 2 && text[1] == ':'))
    invalid("source dependency path must be a bounded relative file path");
  auto path = fs::path(std::u8string(text.begin(), text.end())).lexically_normal();
  if (path.has_root_path() || !path.has_filename() || path.filename() == "." || path.filename() == "..")
    invalid("source dependency path must name a relative file");
  return path;
}

void checkKeys(const Json& value, std::initializer_list<std::string_view> keys, std::string_view context) {
  if (!value.is_object()) invalid("expected an object for " + std::string(context));
  for (auto entry = value.begin(); entry != value.end(); ++entry)
    if (std::ranges::find(keys, std::string_view(entry.key())) == keys.end())
      invalid("unknown field " + std::string(context) + "." + entry.key());
}

const Json& required(const Json& object, const char* key) {
  const auto found = object.find(key);
  if (found == object.end()) invalid("missing field " + std::string(key));
  return *found;
}

template <class Integer>
Integer readUnsigned(const Json& object, const char* key) {
  const auto& value = required(object, key);
  if (!value.is_number_unsigned() || value.get<uint64_t>() > std::numeric_limits<Integer>::max())
    invalid("expected an unsigned integer in range for " + std::string(key));
  return value.get<Integer>();
}

const Json& readArray(const Json& object, const char* key) {
  const auto& value = required(object, key);
  if (!value.is_array() || value.size() > kMaxEntries)
    invalid("expected an array within the entry limit for " + std::string(key));
  return value;
}

util::ContentFingerprint readFingerprint(const Json& object) {
  return {required(object, "sha256").get<std::string>(), readUnsigned<uint64_t>(object, "byteSize")};
}

Json writeFingerprint(const util::ContentFingerprint& fingerprint) {
  return {{"sha256", fingerprint.digest}, {"byteSize", fingerprint.byteSize}};
}

void canonicalizeSource(geometry::GltfSourceInventory& source, double metersPerSourceUnit) {
  if (!validScale(metersPerSourceUnit))
    invalid("metersPerSourceUnit must be positive and representable as a finite renderer scale");
  if (source.dependencies.size() > kMaxEntries) invalid("the source dependency table exceeds the entry limit");
  checkFingerprint(source.primary);

  for (auto& entry : source.dependencies) {
    entry.relativePath = readRelativePath(genericPath(entry.relativePath));
    checkFingerprint(entry.fingerprint);
  }
  const auto dependencyKey = &geometry::GltfSourceDependency::relativePath;
  std::ranges::sort(source.dependencies, {}, dependencyKey);
  if (std::ranges::adjacent_find(source.dependencies, {}, dependencyKey) != source.dependencies.end())
    invalid("duplicate source dependency path");
}

Json writeSource(const geometry::GltfSourceInventory& source, double metersPerSourceUnit, uint32_t sceneIndex) {
  Json dependencies = Json::array();
  for (const auto& entry : source.dependencies) {
    auto item = writeFingerprint(entry.fingerprint);
    item["path"] = genericPath(entry.relativePath);
    dependencies.push_back(std::move(item));
  }
  return {{"primary", writeFingerprint(source.primary)}, {"dependencies", std::move(dependencies)},
      {"metersPerSourceUnit", metersPerSourceUnit}, {"sceneIndex", sceneIndex}};
}

void canonicalize(GltfSensorLabelMap& labels) {
  canonicalizeSource(labels.source, labels.metersPerSourceUnit);
  if (labels.classes.size() > kMaxEntries || labels.instances.size() > kMaxEntries ||
      labels.classes.empty() || labels.instances.empty())
    invalid("the class or instance table is invalid or exceeds the entry limit");

  std::set<uint32_t> classIds;
  {
    std::set<std::string_view> classNames;
    for (const auto& entry : labels.classes) {
      if (!entry.semanticId || !classIds.insert(entry.semanticId).second)
        invalid("semantic IDs must be positive and unique");
      if (!safeText(entry.name, kMaxNameBytes) || entry.name.find_first_not_of(' ') == std::string::npos ||
          !classNames.insert(entry.name).second)
        invalid("semantic class names must be nonblank and unique");
    }
  }
  std::ranges::sort(labels.classes, {}, &GltfSensorClass::semanticId);
  std::set<uint32_t> instanceIds;
  for (const auto& entry : labels.instances) {
    if (!entry.instanceId || !instanceIds.insert(entry.instanceId).second)
      invalid("instance IDs must be positive and unique");
    if (!classIds.contains(entry.semanticId)) invalid("instance references an undefined semantic class");
  }
  const auto identity = &GltfSensorInstance::source;
  std::ranges::sort(labels.instances, {}, identity);
  if (std::ranges::adjacent_find(labels.instances, {}, identity) != labels.instances.end())
    invalid("duplicate authored glTF node and instance identity");
  const auto mixedKinds = std::ranges::adjacent_find(labels.instances, [](const auto& first, const auto& second) {
    return first.source.nodeIndex == second.source.nodeIndex && !first.source.instanceIndex;
  });
  if (mixedKinds != labels.instances.end()) invalid("one node cannot have both ordinary and instanced labels");
}

} // namespace

GltfSensorLabelMap parseGltfSensorLabels(std::string_view json) {
  if (json.empty() || json.size() > kMaxBytes) invalid("JSON size is outside the supported range");
  try {
    size_t eventCount = 0;
    std::array<std::set<std::string>, kMaxDepth + 2> keys;
    const auto document = Json::parse(json, [&](int depth, Json::parse_event_t event, Json& value) {
      if (++eventCount > kMaxEvents || depth < 0 || static_cast<size_t>(depth) > kMaxDepth)
        invalid("JSON exceeds the nesting or event limit");
      const auto level = static_cast<size_t>(depth);
      if (event == Json::parse_event_t::object_start) keys[level + 1].clear();
      if (event == Json::parse_event_t::key && !keys[level].insert(value.get<std::string>()).second)
        invalid("duplicate JSON field");
      return true;
    });
    checkKeys(document, {"schema", "version", "backgroundId", "source", "classes", "instances"}, "label map");
    const auto& schema = required(document, "schema");
    if (!schema.is_string() || schema.get_ref<const std::string&>() != kSchema ||
        readUnsigned<uint32_t>(document, "version") != 1)
      invalid("unsupported schema or version");
    if (document.contains("backgroundId") && readUnsigned<uint32_t>(document, "backgroundId") != 0)
      invalid("backgroundId must be zero");

    GltfSensorLabelMap result;
    const auto& source = required(document, "source");
    checkKeys(source, {"primary", "dependencies", "metersPerSourceUnit", "sceneIndex"}, "source");
    const auto& primary = required(source, "primary");
    checkKeys(primary, {"sha256", "byteSize"}, "source.primary");
    result.source.primary = readFingerprint(primary);
    const auto& scale = required(source, "metersPerSourceUnit");
    if (!scale.is_number()) invalid("metersPerSourceUnit must be a number");
    result.metersPerSourceUnit = scale.get<double>();
    result.sceneIndex = readUnsigned<uint32_t>(source, "sceneIndex");
    const auto& dependencies = readArray(source, "dependencies");
    result.source.dependencies.reserve(dependencies.size());
    for (const auto& entry : dependencies) {
      checkKeys(entry, {"path", "sha256", "byteSize"}, "source dependency");
      result.source.dependencies.push_back({
          readRelativePath(required(entry, "path").get_ref<const std::string&>()), readFingerprint(entry)});
    }
    const auto& classes = readArray(document, "classes");
    result.classes.reserve(classes.size());
    for (const auto& entry : classes) {
      checkKeys(entry, {"semanticId", "name"}, "class");
      result.classes.push_back({readUnsigned<uint32_t>(entry, "semanticId"), required(entry, "name").get<std::string>()});
    }
    const auto& instances = readArray(document, "instances");
    result.instances.reserve(instances.size());
    for (const auto& entry : instances) {
      checkKeys(entry, {"nodeIndex", "instanceIndex", "instanceId", "semanticId"}, "instance");
      GltfSensorLabelIdentity identity{.nodeIndex = readUnsigned<uint32_t>(entry, "nodeIndex")};
      if (entry.contains("instanceIndex") && !entry["instanceIndex"].is_null())
        identity.instanceIndex = readUnsigned<uint32_t>(entry, "instanceIndex");
      result.instances.push_back({identity, readUnsigned<uint32_t>(entry, "instanceId"),
                                  readUnsigned<uint32_t>(entry, "semanticId")});
    }
    canonicalize(result);
    return result;
  } catch (const Json::exception& error) {
    invalid(error.what());
  }
}

GltfSensorLabelMap readGltfSensorLabels(const fs::path& path) {
  std::error_code error;
  const auto size = fs::file_size(path, error);
  if (error) invalid("could not inspect label map file: " + genericPath(path));
  if (!size || size > kMaxBytes) invalid("label map file size is outside the supported range");
  std::ifstream file(path, std::ios::binary);
  std::string bytes(static_cast<size_t>(size), '\0');
  if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      file.peek() != std::ifstream::traits_type::eof() || file.bad())
    invalid("could not read the complete label map file: " + genericPath(path));
  return parseGltfSensorLabels(bytes);
}

Json gltfSensorLabelSourceJson(const GltfSensorLabelMap& labels) {
  auto source = labels.source;
  canonicalizeSource(source, labels.metersPerSourceUnit);
  return writeSource(source, labels.metersPerSourceUnit, labels.sceneIndex);
}

std::string serializeGltfSensorLabelManifest(const GltfSensorLabelMap& labels) {
  auto ordered = labels;
  canonicalize(ordered);
  Json classes = Json::array(), instances = Json::array();
  for (const auto& entry : ordered.classes)
    classes.push_back({{"semanticId", entry.semanticId}, {"name", entry.name}});
  for (const auto& entry : ordered.instances)
    instances.push_back({{"nodeIndex", entry.source.nodeIndex},
        {"instanceIndex", entry.source.instanceIndex ? Json(*entry.source.instanceIndex) : Json(nullptr)},
        {"instanceId", entry.instanceId}, {"semanticId", entry.semanticId}});
  const Json document{{"schema", kSchema}, {"version", 1}, {"backgroundId", 0},
      {"source", writeSource(ordered.source, ordered.metersPerSourceUnit, ordered.sceneIndex)},
      {"classes", std::move(classes)}, {"instances", std::move(instances)}};
  auto result = document.dump(2) + '\n';
  if (result.size() > kMaxBytes) result = document.dump() + '\n';
  if (result.size() > kMaxBytes) invalid("serialized label map exceeds its size limit");
  return result;
}

void validateGltfSensorLabelsSource(const GltfSensorLabelMap& labels,
    const geometry::GltfSourceInventory& inventory, double metersPerSourceUnit, uint32_t sceneIndex) {
  if (labels.source.primary != inventory.primary) stale("the primary glTF fingerprint changed");
  if (labels.sceneIndex != sceneIndex) stale("the selected glTF scene differs");
  // Import scale is stored as float by the renderer. Compare the exact
  // effective scale while allowing a decimal sidecar value such as 0.001.
  if (!validScale(labels.metersPerSourceUnit) || !validScale(metersPerSourceUnit) ||
      static_cast<float>(labels.metersPerSourceUnit) != static_cast<float>(metersPerSourceUnit))
    stale("metersPerSourceUnit differs from the active import scale");
  const auto& expected = labels.source.dependencies;
  if (expected.size() != inventory.dependencies.size()) stale("the external dependency inventory changed");
  std::map<fs::path, const util::ContentFingerprint*> captured;
  for (const auto& entry : inventory.dependencies)
    if (!captured.try_emplace(entry.relativePath.lexically_normal(), &entry.fingerprint).second)
      stale("the loaded external dependency inventory is ambiguous");
  for (const auto& entry : expected) {
    const auto found = captured.find(entry.relativePath);
    if (found == captured.end() || *found->second != entry.fingerprint)
      stale("external dependency changed: " + genericPath(entry.relativePath));
    captured.erase(found);
  }
}

const GltfSensorInstance* findGltfSensorInstance(
    const GltfSensorLabelMap& labels, GltfSensorLabelIdentity identity) noexcept {
  const auto found = std::ranges::lower_bound(labels.instances, identity, {}, &GltfSensorInstance::source);
  return found != labels.instances.end() && found->source == identity ? &*found : nullptr;
}

} // namespace container::robotics
