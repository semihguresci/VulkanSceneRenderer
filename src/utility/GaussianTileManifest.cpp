#include "Container/utility/GaussianTileManifest.h"

#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <ranges>
#include <span>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

namespace container::util {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr uint64_t kMaxManifestBytes = 4ull * 1024 * 1024;
constexpr uint32_t kMaxTiles = 4096;
constexpr uint32_t kMaxChildren = 64;
constexpr uint32_t kMaxTreeDepth = 16;
constexpr double kMaxCoordinateMetres = 1e9;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Gaussian tiles: " + std::string(reason));
}

void RequireFieldCount(const Json& value, size_t count) {
  if (!value.is_object() || value.size() != count) Invalid("unexpected JSON fields");
}

[[nodiscard]] std::string ReadText(const Json& value, size_t limit, bool allowEmpty = false) {
  const auto& text = value.get_ref<const std::string&>();
  if ((!allowEmpty && text.find_first_not_of(' ') == std::string::npos) || text.size() > limit ||
      std::ranges::any_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }))
    Invalid("invalid text field");
  return text;
}

[[nodiscard]] uint64_t ReadUnsigned(const Json& value) {
  if (!value.is_number_unsigned()) Invalid("expected an unsigned integer");
  return value.get<uint64_t>();
}

[[nodiscard]] uint32_t ReadIndex(const Json& value, size_t count) {
  const auto index = ReadUnsigned(value);
  if (index >= count) Invalid("tile index is outside the manifest");
  return static_cast<uint32_t>(index);
}

[[nodiscard]] double ReadMetres(const Json& value) {
  if (!value.is_number()) Invalid("expected a metre-valued number");
  const auto metres = value.get<double>();
  if (!std::isfinite(metres) || std::abs(metres) > kMaxCoordinateMetres)
    Invalid("metre-valued number is outside the supported range");
  return metres;
}

[[nodiscard]] SitePoint ReadPoint(const Json& value) {
  if (!value.is_array() || value.size() != 3) Invalid("expected three metre coordinates");
  return {ReadMetres(value[0]), ReadMetres(value[1]), ReadMetres(value[2])};
}

[[nodiscard]] std::string AsciiLower(std::string text) {
  std::ranges::transform(text, text.begin(), [](char ch) {
    return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
  });
  return text;
}

[[nodiscard]] bool WindowsDeviceName(std::string_view name) {
  auto stem = AsciiLower(std::string(name.substr(0, name.find('.'))));
  while (!stem.empty() && stem.back() == ' ') stem.pop_back();
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      stem == "conin$" || stem == "conout$") return true;
  if (!stem.starts_with("com") && !stem.starts_with("lpt")) return false;
  const auto suffix = std::string_view(stem).substr(3);
  // Windows also treats UTF-8 superscript 1, 2 and 3 as device suffixes.
  return (suffix.size() == 1 && suffix[0] >= '1' && suffix[0] <= '9') ||
      suffix == "\xc2\xb9" || suffix == "\xc2\xb2" || suffix == "\xc2\xb3";
}

void ValidatePortablePath(std::string_view text) {
  if (text.empty() || text.size() > 4096 || text.find_first_of("\\:*?\"<>|") != std::string_view::npos ||
      std::ranges::any_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }))
    Invalid("tile paths must be local and relative");
  for (const auto& part : text | std::views::split('/')) {
    if (part.empty() || part.back() == '.' || part.back() == ' ' ||
        WindowsDeviceName(std::string_view(part.begin(), part.end())))
      Invalid("tile paths must use portable, nonempty relative components");
  }
  const auto extension = AsciiLower(pathToUtf8(pathFromUtf8(text).extension()));
  if (extension != ".glb" && extension != ".gltf" && extension != ".spz" && extension != ".ply")
    Invalid("unsupported tile payload extension");
}

[[nodiscard]] std::string GenericPath(const fs::path& path) {
  const auto utf8 = path.generic_u8string();
  return {utf8.begin(), utf8.end()};
}

void ValidateFingerprint(const ContentFingerprint& value) {
  if (value.byteSize == 0 || value.byteSize > kMaxGaussianTileInputBytes)
    Invalid("file byte count exceeds the 16 MiB tile input limit");
  if (value.digest.size() != 64 || !std::ranges::all_of(value.digest, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
      }))
    Invalid("tile payloads require a lowercase SHA-256");
}

[[nodiscard]] SiteNeuralCaptureProvenance ReadProvenance(const Json& value) {
  RequireFieldCount(value, 5);
  return {.captureId = ReadText(value.at("captureId"), 256), .method = ReadText(value.at("method"), 256),
      .capturedAt = ReadText(value.at("capturedAt"), 256, true), .producer = ReadText(value.at("producer"), 256),
      .notes = ReadText(value.at("notes"), 4096, true)};
}

[[nodiscard]] GaussianTile ReadTile(const Json& value, size_t count) {
  RequireFieldCount(value, 8);
  GaussianTile tile{.id = ReadText(value.at("id"), 128), .origin = ReadPoint(value.at("origin")),
      .boundsMin = ReadPoint(value.at("boundsMin")), .boundsMax = ReadPoint(value.at("boundsMax")),
      .geometricError = ReadMetres(value.at("geometricError")), .gpuBytes = ReadUnsigned(value.at("gpuBytes"))};
  if (tile.geometricError < 0.0) Invalid("tile geometric error must be nonnegative");
  if (tile.gpuBytes < 60 || tile.gpuBytes > kMaxGaussianTileGpuBytes)
    Invalid("GPU reservation exceeds the 16 MiB decoded tile limit or holds no splats");
  for (size_t axis = 0; axis < tile.origin.size(); ++axis) {
    const auto minimum = tile.origin[axis] + tile.boundsMin[axis];
    const auto maximum = tile.origin[axis] + tile.boundsMax[axis];
    if (tile.boundsMin[axis] > tile.boundsMax[axis] || std::abs(minimum) > kMaxCoordinateMetres ||
        std::abs(maximum) > kMaxCoordinateMetres ||
        (tile.boundsMin[axis] < tile.boundsMax[axis] && minimum == maximum))
      Invalid("invalid tile-local bounds and origin");
  }

  const auto& children = value.at("children");
  if (!children.is_array() || children.size() > kMaxChildren) Invalid("too many children in one tile");
  tile.children.reserve(children.size());
  for (const auto& child : children) tile.children.push_back(ReadIndex(child, count));

  const auto& source = value.at("source");
  RequireFieldCount(source, 2);
  const auto path = ReadText(source.at("path"), 4096);
  ValidatePortablePath(path);
  tile.path = pathFromUtf8(path);
  const auto& fingerprint = source.at("fingerprint");
  RequireFieldCount(fingerprint, 2);
  tile.fingerprint = {ReadText(fingerprint.at("sha256"), 64), ReadUnsigned(fingerprint.at("byteSize"))};
  ValidateFingerprint(tile.fingerprint);
  return tile;
}

void ValidateTree(const GaussianTileManifest& manifest) {
  const auto& tiles = manifest.tiles;
  std::vector<uint32_t> parentCounts(tiles.size());
  for (const auto& tile : tiles) {
    for (const auto childIndex : tile.children) {
      if (++parentCounts[childIndex] != 1 || childIndex == manifest.root)
        Invalid("each non-root tile needs one parent and the root has none");
      const auto& child = tiles[childIndex];
      if (child.geometricError >= tile.geometricError)
        Invalid("child geometric errors must decrease at each level");
      for (size_t axis = 0; axis < tile.origin.size(); ++axis) {
        const auto parentMin = tile.origin[axis] + tile.boundsMin[axis];
        const auto parentMax = tile.origin[axis] + tile.boundsMax[axis];
        const auto childMin = child.origin[axis] + child.boundsMin[axis];
        const auto childMax = child.origin[axis] + child.boundsMax[axis];
        const auto epsilon = 8.0 * std::numeric_limits<double>::epsilon() *
            (std::max)({1.0, std::abs(parentMin), std::abs(parentMax), std::abs(childMin), std::abs(childMax)});
        if (childMin < parentMin - epsilon || childMax > parentMax + epsilon)
          Invalid("child bounds must fit inside the parent's coverage");
      }
    }
  }

  std::vector<std::pair<uint32_t, uint32_t>> frontier{{manifest.root, 1}};
  size_t visited = 0;
  while (!frontier.empty()) {
    const auto [index, depth] = frontier.back();
    frontier.pop_back();
    if (depth > kMaxTreeDepth) Invalid("tile hierarchy is too deep");
    ++visited;
    for (const auto child : tiles[index].children) frontier.emplace_back(child, depth + 1);
  }
  if (visited != tiles.size()) Invalid("tile tree contains unreachable nodes");
}

[[nodiscard]] std::vector<unsigned char> ReadManifest(const fs::path& path) {
  std::error_code error;
  if (!fs::is_regular_file(path, error)) Invalid("tile manifest is not a readable file");
  std::ifstream stream(path, std::ios::binary | std::ios::ate);
  if (!stream) Invalid("could not open the tile manifest");
  const auto size = stream.tellg();
  if (size <= 0 || static_cast<uint64_t>(size) > kMaxManifestBytes)
    Invalid("tile manifest is empty or exceeds the 4 MiB limit");
  std::vector<unsigned char> bytes(static_cast<size_t>(size));
  stream.seekg(0);
  if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())) ||
      stream.peek() != std::char_traits<char>::eof() || stream.bad())
    Invalid("tile manifest could not be read consistently");
  return bytes;
}

} // namespace

GaussianTileManifest LoadGaussianTileManifest(const fs::path& path, std::stop_token stop) {
  checkModelImportCancellation(stop);
  try {
    const auto bytes = ReadManifest(path);
    std::vector<std::unordered_set<std::string>> keys;
    using Event = Json::parse_event_t;
    const auto root = Json::parse(bytes, [&](int depth, Event event, Json& partial) {
      checkModelImportCancellation(stop);
      if (depth > 12) Invalid("tile manifest metadata is nested too deeply");
      if (event == Event::object_start) keys.emplace_back();
      else if (event == Event::object_end) keys.pop_back();
      else if (event == Event::key && !keys.back().insert(partial.get<std::string>()).second)
        Invalid("duplicate JSON field");
      return true;
    });
    RequireFieldCount(root, 5);
    if (root.at("format") != "VulkanSceneRendererGaussianTiles" || ReadUnsigned(root.at("version")) != 1)
      Invalid("unsupported tile manifest format or version");
    const auto& tiles = root.at("tiles");
    if (!tiles.is_array() || tiles.empty() || tiles.size() > kMaxTiles)
      Invalid("expected one to 4096 tiles");
    GaussianTileManifest manifest{.directory = fs::canonical(fs::absolute(path).parent_path()),
        .sourceFingerprint = FingerprintContent(bytes, stop), .provenance = ReadProvenance(root.at("provenance")),
        .root = ReadIndex(root.at("root"), tiles.size())};
    manifest.tiles.reserve(tiles.size());
    std::unordered_set<std::string> ids, paths;
    for (const auto& entry : tiles) {
      auto tile = ReadTile(entry, tiles.size());
      if (!ids.insert(tile.id).second) Invalid("duplicate tile ID");
      if (!paths.insert(AsciiLower(GenericPath(tile.path))).second) Invalid("duplicate tile payload path");
      manifest.tiles.push_back(std::move(tile));
    }
    ValidateTree(manifest);
    checkModelImportCancellation(stop);
    return manifest;
  } catch (const Json::exception& error) {
    Invalid("invalid manifest JSON: " + std::string(error.what()));
  }
}

fs::path ResolveGaussianTileSource(const GaussianTileManifest& manifest, const GaussianTile& tile,
                                   std::stop_token stop) {
  checkModelImportCancellation(stop);
  const auto display = GenericPath(tile.path);
  ValidatePortablePath(display);
  ValidateFingerprint(tile.fingerprint);
  std::error_code error;
  const auto path = fs::canonical(manifest.directory / tile.path, error);
  if (error || !fs::is_regular_file(path, error)) Invalid("asset is missing or unreadable: " + display);
  const auto relative = path.lexically_relative(manifest.directory);
  if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
    Invalid("asset resolves outside the tile directory: " + display);
  if (fs::file_size(path, error) != tile.fingerprint.byteSize || error)
    Invalid("asset byte count changed: " + display);

  const auto actual = FingerprintFileWhileReading(path, [&](std::istream& stream) {
    std::array<char, 64 * 1024> scratch;
    uint64_t remaining = tile.fingerprint.byteSize;
    while (remaining > 0) {
      const auto count = std::min<uint64_t>(remaining, scratch.size());
      if (!stream.read(scratch.data(), static_cast<std::streamsize>(count))) {
        checkModelImportCancellation(stop);
        Invalid("asset byte count changed: " + display);
      }
      remaining -= count;
    }
    if (stream.peek() != std::char_traits<char>::eof()) Invalid("asset byte count changed: " + display);
  }, stop);
  if (actual != tile.fingerprint) Invalid("asset fingerprint changed: " + display);
  return path;
}

} // namespace container::util
