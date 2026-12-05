#include "Container/utility/DatasetCaptureReview.h"

#include "Container/media/RecordedVideoSource.h"
#include "Container/robotics/GltfSensorLabels.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>
#include <tinyexr.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace container::dataset {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr auto metadataBytes = 2ull * 1024 * 1024;
constexpr auto labelBytes = 64ull * 1024 * 1024;
constexpr auto maxImageExtent = 8192u;
constexpr auto maxImagePixels = 8'388'608u;
constexpr auto maxDisplayExtent = 1024u;
constexpr auto maxFrames = 1024u;
constexpr auto maxExrHeader = 64u * 1024;
constexpr auto chunkHeaderBytes = 8u;
constexpr auto pixelBytes = 4u;

[[noreturn]] void invalid(const fs::path& path, std::string_view message) {
  throw std::invalid_argument(util::pathToUtf8(path) + ": " + std::string(message));
}

void require(bool condition, const fs::path& path, std::string_view message) {
  if (!condition) invalid(path, message);
}

void requireFile(const fs::path& path) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  require(!error && fs::is_regular_file(status), path, "missing or unreadable recorded file");
}

Json readObject(const fs::path& path, uint64_t limit) {
  requireFile(path);
  const auto length = fs::file_size(path);
  require(length != 0 && length <= limit, path, "JSON file exceeds the review size limit or is empty");
  std::string bytes(static_cast<size_t>(length), '\0');
  std::ifstream input(path, std::ios::binary);
  require(bool(input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) &&
          input.peek() == std::char_traits<char>::eof() && !input.bad(), path, "could not read complete JSON file");
  try {
    std::vector<std::set<std::string>> keys;
    size_t events = 0;
    auto result = Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json& value) {
      require(depth >= 0 && depth <= 48 && ++events <= 4'000'000, path, "JSON exceeds the nesting or entry limit");
      if (event == Json::parse_event_t::object_start) keys.emplace_back();
      if (event == Json::parse_event_t::object_end) keys.pop_back();
      if (event == Json::parse_event_t::key)
        require(keys.back().insert(value.get<std::string>()).second, path, "JSON contains a duplicate key");
      return true;
    });
    require(result.is_object(), path, "expected a JSON object");
    return result;
  } catch (const Json::exception& error) {
    invalid(path, error.what());
  }
}

uint64_t natural64(const Json& value, uint64_t minimum, uint64_t maximum, const fs::path& path, std::string_view name) {
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>() < 0))
    invalid(path, std::string(name) + " must be an unsigned integer");
  const auto number = value.get<uint64_t>();
  if (number < minimum || number > maximum)
    invalid(path, std::string(name) + " is outside the supported range");
  return number;
}

uint32_t natural(const Json& value, uint32_t minimum, uint32_t maximum, const fs::path& path, std::string_view name) {
  return static_cast<uint32_t>(natural64(value, minimum, maximum, path, name));
}

uint32_t natural(const Json& object, std::string_view name, uint32_t minimum, uint32_t maximum, const fs::path& path) {
  const auto found = object.find(name);
  if (found == object.end()) invalid(path, std::string("missing ") + std::string(name));
  return natural(*found, minimum, maximum, path, name);
}

double finiteNumber(const Json& object, std::string_view name, const fs::path& path) {
  const auto found = object.find(name);
  if (found == object.end() || !found->is_number() || !std::isfinite(found->get<double>()))
    invalid(path, std::string(name) + " must be a finite number");
  return found->get<double>();
}

struct Manifest {
  Json document;
  uint32_t version{}, count{};
  bool normals{};
  [[nodiscard]] bool gltf() const { return version == 2; }
  [[nodiscard]] const char* kind() const { return gltf() ? "gltf" : "bim"; }
  [[nodiscard]] const char* classChannel() const { return gltf() ? "ClassID" : "SemanticID"; }
};

Manifest readManifest(const fs::path& directory) {
  require(!directory.empty(), directory, "choose a recorded sensor dataset folder");
  const auto path = directory / "dataset.json";
  auto manifest = readObject(path, metadataBytes);
  require(manifest.value("schema", Json()) == "container.sensor-camera-dataset", path,
          "expected a completed calibrated sensor camera dataset");
  const auto version = natural(manifest, "version", 1, 2, path);
  const auto count = natural(manifest, "frameCount", 1, maxFrames, path);
  const bool gltf = version == 2;
  require(manifest.value("sourceKind", gltf ? Json() : Json("bim")) == (gltf ? "gltf" : "bim"), path,
          "source kind does not match the dataset version");
  require(manifest.value("labels", Json()) == "labels.json" &&
          manifest.value("frameImagePattern", Json()) == "frame-%08d.exr" &&
          manifest.value("frameMetadataPattern", Json()) == "frame-%08d.json", path,
          "unexpected recorded labels or frame filenames");
  require(manifest.value("colorSpace", Json()) == "linear-sRGB" &&
          manifest.value("depthUnits", Json()) == "metres" &&
          manifest.value("pixelOrigin", gltf ? Json() : Json("top-left")) == "top-left", path,
          "expected linear-sRGB, metric depth and a top-left image origin");
  const auto ids = manifest.find("idChannels");
  if (gltf || ids != manifest.end()) {
    const Json expected{{"instance", "InstanceID"}, {"class", gltf ? "ClassID" : "SemanticID"},
                        {"type", "UINT"}, {"background", 0}};
    require(ids != manifest.end() && *ids == expected && (*ids)["background"].is_number_integer(), path,
            "expected integer class and instance channels with background ID zero");
  }
  const auto normals = manifest.find("normals");
  if (normals != manifest.end())
    require(gltf && normals->is_object() && normals->value("channels", Json()) == Json::array({"N.X", "N.Y", "N.Z"}) &&
            normals->value("type", Json()) == "FLOAT" && normals->value("space", Json()) == "REP-103 world",
            path, "unexpected world normal channel declaration");
  const bool hasNormals = normals != manifest.end();
  return {std::move(manifest), version, count, hasNormals};
}

std::string splitName(const Json& value, const fs::path& path) {
  if (value == "validation") return "val";
  require(value == "train" || value == "val" || value == "test", path, "invalid split name");
  return value.get<std::string>();
}

std::string frameSplit(const Manifest& manifest, const Json& metadata, uint32_t index, const fs::path& path) {
  std::string result;
  const auto recorded = manifest.document.find("splits");
  if (recorded != manifest.document.end()) {
    require(recorded->is_object(), path, "dataset splits must map names to frame index lists");
    std::vector<bool> assigned(manifest.count);
    for (const auto& [key, list] : recorded->items()) {
      const auto name = splitName(key, path);
      require(list.is_array() && list.size() <= manifest.count, path, "invalid dataset split frame list");
      for (const auto& value : list) {
        const auto assignedIndex = natural(value, 0, manifest.count - 1, path, "split frame index");
        require(!assigned[assignedIndex], path, "frame appears more than once in dataset splits");
        assigned[assignedIndex] = true;
        if (assignedIndex == index) result = name;
      }
    }
  }
  const auto override = metadata.find("split");
  if (override != metadata.end()) {
    const auto name = splitName(*override, path);
    require(result.empty() || result == name, path, "frame split does not match its dataset assignment");
    return name;
  }
  // An annotation export can supply the split for a frame omitted by the recording.
  return result;
}

using InstanceClasses = std::unordered_map<uint32_t, uint32_t>;

InstanceClasses readLabels(const Manifest& manifest, CaptureReviewFrame& frame) {
  const auto path = frame.directory / "labels.json";
  InstanceClasses result;
  if (manifest.gltf()) {
    requireFile(path);
    const auto labels = [&] {
      try {
        return robotics::readGltfSensorLabels(path);
      } catch (const std::exception& error) {
        invalid(path, error.what());
      }
    }();
    require(robotics::gltfSensorLabelSourceJson(labels) == manifest.document.value("sceneSource", Json()), path,
            "label source does not match the recorded glTF source");
    for (const auto& item : labels.classes) frame.classNames.emplace(item.semanticId, item.name);
    result.reserve(labels.instances.size());
    for (const auto& item : labels.instances) result.emplace(item.instanceId, item.semanticId);
  } else {
    const auto document = readObject(path, labelBytes);
    require(document.value("schema", Json()) == "container.bim-sensor-labels", path, "expected BIM sensor labels");
    natural(document, "version", 1, 1, path);
    natural(document, "backgroundId", 0, 0, path);
    const auto classes = document.find("classes");
    const auto instances = document.find("instances");
    require(classes != document.end() && classes->is_array() && instances != document.end() && instances->is_array(),
            path, "missing BIM class or instance label table");
    constexpr auto maxId = std::numeric_limits<uint32_t>::max();
    for (const auto& item : *classes) {
      const auto id = natural(item, "semanticId", 1, maxId, path);
      const auto name = item.value("ifcClass", Json());
      require(name.is_string(), path, "missing IFC class name");
      const auto& text = name.get_ref<const std::string&>();
      require(!text.empty() && text.size() <= 512 &&
              std::ranges::none_of(text, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }) &&
              frame.classNames.emplace(id, text).second, path, "invalid or duplicate BIM semantic label");
    }
    result.reserve(instances->size());
    for (const auto& item : *instances) {
      const auto instance = natural(item, "instanceId", 1, maxId, path);
      const auto semantic = natural(item, "semanticId", 1, maxId, path);
      require(frame.classNames.contains(semantic) && result.emplace(instance, semantic).second, path,
              "unknown semantic class or duplicate BIM instance label");
    }
  }
  return result;
}

enum Plane : size_t { Red, Green, Blue, MetricDepth, ClassIds, InstanceIds, TruthDepth, NormalX, NormalY, NormalZ, PlaneCount };
struct Channel {
  const char* name;
  int pixelType;
  bool present;
};
using ChannelLayout = std::array<Channel, PlaneCount>;

ChannelLayout frameLayout(const Manifest& manifest, const fs::path& path, const Json& metadata) {
  const auto channels = metadata.find("channels");
  require(channels != metadata.end() && channels->is_object(), path, "missing recorded channel declarations");
  constexpr auto fp = TINYEXR_PIXELTYPE_FLOAT;
  constexpr auto ui = TINYEXR_PIXELTYPE_UINT;
  const ChannelLayout expected{{
      {"R", fp, true}, {"G", fp, true}, {"B", fp, true}, {"Z", fp, true}, {manifest.classChannel(), ui, true},
      {"InstanceID", ui, true}, {"GroundTruthZ", fp, channels->contains("GroundTruthZ")},
      {"N.X", fp, manifest.normals}, {"N.Y", fp, manifest.normals}, {"N.Z", fp, manifest.normals},
  }};
  require(channels->size() == static_cast<size_t>(std::ranges::count(expected, true, &Channel::present)), path,
          "recorded channels differ from the dataset declaration");
  require(!manifest.normals || metadata.value("normalSpace", Json()) == "REP-103 world", path,
          "recorded normals do not use the dataset's REP-103 world axes");
  for (const auto& channel : expected) {
    if (!channel.present) continue;
    const auto value = channels->find(channel.name);
    if (value == channels->end() || !value->is_string())
      invalid(path, std::string("missing declaration for ") + channel.name);
    const auto& format = value->get_ref<const std::string&>();
    bool matches = channel.pixelType == ui ? format == "UINT" : format.contains("FLOAT");
    const std::string_view name = channel.name;
    if (name == "R" || name == "G" || name == "B") matches = format == "scene-linear FLOAT";
    if (name == "Z" || name == "GroundTruthZ") matches = format.starts_with("axial metres FLOAT");
    if (!matches) invalid(path, std::string("unexpected units or pixel type for ") + channel.name);
  }
  return expected;
}

struct FrameInfo {
  std::string stem;
  fs::path metadataPath, imagePath;
  Json metadata;
  uint32_t width{}, height{};
  double nearMeters{}, farMeters{};
  ChannelLayout channels;
};

FrameInfo readFrameInfo(const Manifest& manifest, const fs::path& directory, uint32_t index) {
  require(index < manifest.count, directory, "frame index is outside the completed dataset");
  FrameInfo frame;
  const auto digits = std::to_string(index);
  frame.stem = "frame-" + std::string(8 - digits.size(), '0') + digits;
  frame.metadataPath = directory / (frame.stem + ".json");
  frame.imagePath = directory / (frame.stem + ".exr");
  const auto& path = frame.metadataPath;
  frame.metadata = readObject(path, metadataBytes);
  const auto& metadata = frame.metadata;
  require(metadata.value("schema", Json()) == "container.sensor-camera-frame" &&
          metadata.value("sourceKind", Json("bim")) == manifest.kind() &&
          metadata.value("imageOrigin", Json()) == "top-left", path, "frame source or origin differs from the dataset");
  natural(metadata, "version", manifest.version, manifest.version, path);
  natural(metadata, "sampleIndex", index, index, path);
  natural(metadata, "backgroundId", 0, 0, path);
  const auto intrinsics = metadata.find("intrinsics");
  require(intrinsics != metadata.end() && intrinsics->is_object(), path, "missing camera intrinsics");
  frame.width = natural(*intrinsics, "width", 1, maxImageExtent, path);
  frame.height = natural(*intrinsics, "height", 1, maxImageExtent, path);
  require(frame.width * frame.height <= maxImagePixels, path, "frame exceeds the recorded camera pixel limit");
  frame.nearMeters = finiteNumber(*intrinsics, "nearMeters", path);
  frame.farMeters = finiteNumber(*intrinsics, "farMeters", path);
  require(frame.nearMeters > 0.0 && frame.nearMeters < frame.farMeters &&
          frame.farMeters <= std::numeric_limits<float>::max() && float(frame.nearMeters) > 0.f &&
          float(frame.farMeters) > float(frame.nearMeters), path, "invalid metric depth range");
  frame.channels = frameLayout(manifest, path, metadata);
  return frame;
}

template<typename Word>
Word littleEndian(const unsigned char* bytes) {
  Word value;
  std::memcpy(&value, bytes, sizeof(value));
  if constexpr (std::endian::native == std::endian::big) return std::byteswap(value);
  return value;
}

struct ExrHeader {
  EXRHeader value;
  ExrHeader() { InitEXRHeader(&value); }
  ~ExrHeader() { FreeEXRHeader(&value); }
};

// SensorCameraDataset and the annotation exporter share an uncompressed,
// increasing-Y scanline contract. Validate the header with TinyEXR, then
// stream each scanline so even the largest frame needs only one source row.
class Scanlines {
public:
  Scanlines(const fs::path& path, uint32_t width, uint32_t height, const ChannelLayout& channels) : path_(path) {
    requireFile(path_);
    input_.open(path_, std::ios::binary | std::ios::ate);
    require(bool(input_), path_, "could not open camera EXR");
    const auto length = input_.tellg();
    require(length >= 8, path_, "truncated camera EXR");
    const auto size = static_cast<uint64_t>(length);
    std::vector<unsigned char> prefix(static_cast<size_t>(std::min<uint64_t>(size, maxExrHeader)));
    input_.seekg(0);
    read(prefix);

    EXRVersion version{};
    require(ParseEXRVersionFromMemory(&version, prefix.data(), prefix.size()) == TINYEXR_SUCCESS &&
            version.version == 2 && !version.tiled && !version.multipart && !version.non_image && !version.long_name,
            path_, "expected a single-part scanline OpenEXR version 2");
    ExrHeader header;
    const char* error = nullptr;
    const int status = ParseEXRHeaderFromMemory(&header.value, &version, prefix.data(), prefix.size(), &error);
    const std::unique_ptr<const char, decltype(&FreeEXRErrorMessage)> message(error, &FreeEXRErrorMessage);
    if (status != TINYEXR_SUCCESS) invalid(path_, message ? message.get() : "invalid OpenEXR header");
    const auto& exr = header.value;
    const auto windowMatches = [&](const EXRBox2i& window) {
      return window.min_x == 0 && window.min_y == 0 &&
          window.max_x == static_cast<int>(width) - 1 && window.max_y == static_cast<int>(height) - 1;
    };
    require(windowMatches(exr.data_window) && windowMatches(exr.display_window), path_,
            "EXR image dimensions or origin differ from the recorded camera");
    require(exr.compression_type == TINYEXR_COMPRESSIONTYPE_NONE && exr.line_order == 0, path_,
            "expected uncompressed camera scanlines in increasing row order");
    require(exr.num_channels == std::ranges::count(channels, true, &Channel::present), path_,
            "EXR channel count differs from the recorded camera");
    for (int plane = 0; plane < exr.num_channels; ++plane) {
      const auto& info = exr.channels[plane];
      const auto expected = std::ranges::find(channels, std::string_view(info.name), &Channel::name);
      require(expected != channels.end() && expected->present &&
              exr.pixel_types[plane] == expected->pixelType &&
              info.x_sampling == 1 && info.y_sampling == 1, path_, "unexpected EXR channel, pixel type or sampling");
      auto& offset = offsets_[static_cast<size_t>(expected - channels.begin())];
      require(offset == 0, path_, "duplicate EXR channel");
      offset = chunkHeaderBytes + static_cast<size_t>(plane) * width * pixelBytes;
    }

    const auto tableStart = uint64_t(exr.header_len) + 8;
    const auto tableBytes = size_t(height) * 8;
    const auto firstRow = tableStart + tableBytes;
    const auto rowBytes = chunkHeaderBytes + size_t(width) * pixelBytes * static_cast<size_t>(exr.num_channels);
    require(exr.header_len != 0 && tableStart <= prefix.size() && size == firstRow + height * rowBytes,
            path_, "invalid EXR header, table or scanline payload size");
    input_.seekg(static_cast<std::streamoff>(tableStart));
    std::vector<unsigned char> table(tableBytes);
    read(table);
    for (uint32_t y = 0; y < height; ++y)
      require(littleEndian<uint64_t>(table.data() + size_t(y) * 8) == firstRow + size_t(y) * rowBytes,
              path_, "invalid EXR scanline offset");
    row_.resize(rowBytes);
  }

  void next(uint32_t y) {
    read(row_);
    require(littleEndian<uint32_t>(row_.data()) == y &&
            littleEndian<uint32_t>(row_.data() + 4) == row_.size() - chunkHeaderBytes,
            path_, "invalid EXR scanline index or byte count");
  }

  [[nodiscard]] uint32_t id(Plane plane, uint32_t x) const {
    return littleEndian<uint32_t>(row_.data() + offsets_[plane] + size_t(x) * pixelBytes);
  }

  [[nodiscard]] float sample(Plane plane, uint32_t x) const { return std::bit_cast<float>(id(plane, x)); }

private:
  void read(std::span<unsigned char> bytes) {
    require(bool(input_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))),
            path_, "truncated or unreadable OpenEXR data");
  }

  fs::path path_;
  std::ifstream input_;
  std::array<size_t, PlaneCount> offsets_{};
  std::vector<unsigned char> row_;
};

uint8_t channelByte(double value) {
  return static_cast<uint8_t>(std::lround(255.0 * std::clamp(value, 0.0, 1.0)));
}

uint8_t displayRgb(double value) {
  const auto linear = std::clamp(value, 0.0, 1.0);
  return channelByte(linear <= 0.0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1.0 / 2.4) - 0.055);
}

void paint(std::vector<std::byte>& pixels, size_t offset, std::array<uint8_t, 3> color) {
  std::transform(color.begin(), color.end(), pixels.begin() + static_cast<std::ptrdiff_t>(offset),
                 [](uint8_t value) { return std::byte{value}; });
  pixels[offset + 3] = std::byte{255};
}

void decodeFrame(CaptureReviewFrame& frame, const fs::path& path, const InstanceClasses& labels,
    const ChannelLayout& channels) {
  Scanlines source(path, frame.width, frame.height, channels);
  const size_t count = size_t(frame.width) * frame.height;
  frame.depth.resize(count);
  frame.classIds.resize(count);
  frame.instanceIds.resize(count);
  frame.missingDepth.resize(count);
  const auto divisor = std::max({frame.width, frame.height, maxDisplayExtent});
  const auto displayExtent = [divisor](uint32_t n) {
    return std::max(1u, (n * maxDisplayExtent + divisor / 2) / divisor);
  };
  frame.displayWidth = displayExtent(frame.width);
  frame.displayHeight = displayExtent(frame.height);
  const auto displayBytes = size_t(frame.displayWidth) * frame.displayHeight * 4;
  auto& [rgb, depth, classes, instances, normals] = frame.images;
  for (auto* image : {&rgb, &depth, &classes, &instances}) image->resize(displayBytes);
  if (channels[NormalX].present) normals.resize(displayBytes);

  const auto validDepth = [&](float z) {
    return z == 0.f || (z >= frame.nearMeters && z <= frame.farMeters);
  };
  const double logRange = std::log(frame.farMeters / frame.nearMeters);
  uint32_t displayY = 0;
  for (uint32_t y = 0; y < frame.height; ++y) {
    source.next(y);
    const auto row = size_t(y) * frame.width;
    for (uint32_t x = 0; x < frame.width; ++x) {
      const auto z = source.sample(MetricDepth, x);
      const auto truth = channels[TruthDepth].present ? source.sample(TruthDepth, x) : z;
      const auto semantic = source.id(ClassIds, x);
      const auto instance = source.id(InstanceIds, x);
      const auto label = labels.find(instance);
      const bool validLabel = instance == 0 ? semantic == 0 : label != labels.end() && label->second == semantic;
      const bool validRgb = std::isfinite(source.sample(Red, x)) && std::isfinite(source.sample(Green, x)) &&
                            std::isfinite(source.sample(Blue, x));
      const bool validNormal = normals.empty() ||
          (std::isfinite(source.sample(NormalX, x)) && std::isfinite(source.sample(NormalY, x)) &&
           std::isfinite(source.sample(NormalZ, x)));
      if (!(validDepth(z) && validDepth(truth) && validLabel && validRgb && validNormal))
        invalid(path, "invalid metric depth, color, normal or label at pixel (" + std::to_string(x) + ", " +
                std::to_string(y) + ")");
      const size_t offset = row + x;
      frame.depth[offset] = z;
      frame.classIds[offset] = semantic;
      frame.instanceIds[offset] = instance;
      frame.missingDepth[offset] = z == 0.f && (truth > 0.f || instance != 0);
    }

    if (displayY == frame.displayHeight || displayY * frame.height / frame.displayHeight != y) continue;
    for (uint32_t displayX = 0; displayX < frame.displayWidth; ++displayX) {
      const auto x = displayX * frame.width / frame.displayWidth;
      const size_t sourceOffset = row + x;
      const size_t outputOffset = (size_t(displayY) * frame.displayWidth + displayX) * 4;
      paint(rgb, outputOffset, {displayRgb(source.sample(Red, x)), displayRgb(source.sample(Green, x)),
                                displayRgb(source.sample(Blue, x))});
      const auto z = frame.depth[sourceOffset];
      // Log spacing keeps nearby objects readable when the calibrated far plane is distant.
      const auto shade = z > 0.f ? channelByte(1.0 - 0.9 * std::log(z / frame.nearMeters) / logRange) : uint8_t{0};
      paint(depth, outputOffset, {shade, shade, shade});
      paint(classes, outputOffset, captureReviewIdColor(frame.classIds[sourceOffset]));
      paint(instances, outputOffset, captureReviewIdColor(frame.instanceIds[sourceOffset]));
      if (!normals.empty()) {
        const std::array<uint8_t, 3> color = z > 0.f || frame.missingDepth[sourceOffset]
            ? std::array{channelByte(0.5 * source.sample(NormalX, x) + 0.5),
                         channelByte(0.5 * source.sample(NormalY, x) + 0.5),
                         channelByte(0.5 * source.sample(NormalZ, x) + 0.5)}
            : std::array<uint8_t, 3>{};
        paint(normals, outputOffset, color);
      }
    }
    ++displayY;
  }
}

} // namespace

uint32_t captureReviewFrameCount(const fs::path& directory) {
  return readManifest(directory).count;
}

CaptureReviewFrame loadCaptureReviewFrame(const fs::path& directory, uint32_t index, std::string sampleId) {
  const auto manifest = readManifest(directory);
  const auto info = readFrameInfo(manifest, directory, index);
  CaptureReviewFrame frame;
  frame.directory = directory;
  frame.sampleId = sampleId.empty() ? info.stem : std::move(sampleId);
  frame.sourceKind = manifest.kind();
  frame.split = frameSplit(manifest, info.metadata, index, info.metadataPath);
  frame.frameIndex = index;
  frame.width = info.width;
  frame.height = info.height;
  frame.nearMeters = info.nearMeters;
  frame.farMeters = info.farMeters;
  const auto labels = readLabels(manifest, frame);
  decodeFrame(frame, info.imagePath, labels, info.channels);
  return frame;
}

std::array<uint8_t, 3> captureReviewIdColor(uint32_t id) noexcept {
  if (id == 0) return {19, 23, 31};
  constexpr std::array<std::array<uint8_t, 3>, 12> palette{{
      {92, 176, 230}, {255, 158, 77}, {82, 205, 162}, {226, 129, 173},
      {172, 150, 247}, {238, 204, 90}, {138, 200, 89}, {244, 115, 113},
      {68, 204, 217}, {202, 180, 236}, {255, 187, 157}, {171, 209, 137},
  }};
  const uint32_t mixed = (id ^ (id >> 16)) * 0x7feb352du;
  return palette[(mixed ^ (mixed >> 15)) % palette.size()];
}

} // namespace container::dataset

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

std::optional<TimeBase> manifestTiming(const Json& document, const fs::path& path) {
  const auto timing = document.find("timing");
  if (timing == document.end()) return std::nullopt;
  dataset::require(timing->is_object(), path, "invalid recorded camera timing metadata");
  if (!timing->contains("ticksPerSecond")) return std::nullopt;
  const auto rate = dataset::natural(*timing, "ticksPerSecond", 1, std::numeric_limits<int32_t>::max(), path);
  return TimeBase{1, static_cast<int32_t>(rate)};
}

bool sameTimeBase(TimeBase first, TimeBase second) {
  return int64_t(first.numerator) * second.denominator == int64_t(second.numerator) * first.denominator;
}

TimeBase resolvedTiming(const Json& document, const fs::path& path, std::optional<TimeBase> declared) {
  auto recorded = manifestTiming(document, path);
  if (const auto flow = document.find("opticalFlow"); flow != document.end() && flow->is_object()) {
    if (const auto flowTiming = manifestTiming(*flow, path)) {
      dataset::require(!recorded || sameTimeBase(*recorded, *flowTiming), path,
                       "recorded camera and optical-flow clocks disagree");
      recorded = flowTiming;
    }
  }
  if (declared) {
    dataset::require(declared->numerator > 0 && declared->denominator > 0, path,
                     "sourceTimeBase must have a positive numerator and denominator");
    dataset::require(!recorded || sameTimeBase(*recorded, *declared), path,
                     "sourceTimeBase disagrees with the recorded camera clock");
    const auto divisor = std::gcd(declared->numerator, declared->denominator);
    declared = TimeBase{declared->numerator / divisor, declared->denominator / divisor};
  }
  if (recorded) return *recorded;
  if (declared) return *declared;
  dataset::invalid(path, "camera capture has no exact tick rate; set sourceTimeBase in the video export job");
}

void checkStopped(const std::function<bool()>& stop) {
  if (stop && stop()) throw RecordedVideoReadCancelled();
}

} // namespace

struct RecordedVideoSource::Impl {
  Impl(const fs::path& sourceDirectory, std::optional<TimeBase> declared)
      : directory(fs::absolute(sourceDirectory).lexically_normal()), manifest(dataset::readManifest(directory)),
        timing(resolvedTiming(manifest.document, directory / "dataset.json", declared)) {
    dataset::requireFile(directory / "labels.json");
  }

  fs::path directory;
  dataset::Manifest manifest;
  TimeBase timing;
  uint32_t index{};
  std::optional<uint64_t> previousTick;
};

RecordedVideoSource::RecordedVideoSource(const fs::path& directory, std::optional<TimeBase> tickTimeBase)
    : impl_(std::make_unique<Impl>(directory, tickTimeBase)) {}

RecordedVideoSource::~RecordedVideoSource() = default;

TimeBase RecordedVideoSource::timeBase() const noexcept { return impl_->timing; }

uint32_t RecordedVideoSource::frameCount() const noexcept { return impl_->manifest.count; }

std::optional<RecordedVideoFrame> RecordedVideoSource::next(std::stop_token stop) {
  return nextCancellable([stop] { return stop.stop_requested(); });
}

std::optional<RecordedVideoFrame> RecordedVideoSource::nextCancellable(const std::function<bool()>& stop) {
  checkStopped(stop);
  auto& state = *impl_;
  if (state.index == state.manifest.count) return std::nullopt;
  const auto info = dataset::readFrameInfo(state.manifest, state.directory, state.index);
  const auto recordedTick = info.metadata.find("tick");
  dataset::require(recordedTick != info.metadata.end(), info.metadataPath, "missing camera capture tick");
  const auto tick = dataset::natural64(*recordedTick, 0, std::numeric_limits<uint64_t>::max(),
                                      info.metadataPath, "tick");
  dataset::require(!state.previousTick || tick > *state.previousTick, info.metadataPath,
                   "recorded camera ticks must increase strictly");
  const auto recordedSeconds = dataset::finiteNumber(info.metadata, "seconds", info.metadataPath);
  const auto expected = static_cast<double>(tick) * state.timing.numerator / state.timing.denominator;
  const auto tolerance = 8 * std::numeric_limits<double>::epsilon() * std::abs(expected);
  dataset::require(recordedSeconds >= 0.0 && std::abs(recordedSeconds - expected) <= tolerance,
                   info.metadataPath, "recorded camera tick and seconds disagree with the source time base");

  dataset::Scanlines source(info.imagePath, info.width, info.height, info.channels);
  RecordedVideoFrame frame{.width = info.width, .height = info.height, .tick = tick, .sampleIndex = state.index};
  frame.rgba.resize(size_t(frame.width) * frame.height * 4);
  size_t offset = 0;
  for (uint32_t y = 0; y < frame.height; ++y) {
    checkStopped(stop);
    source.next(y);
    for (uint32_t x = 0; x < frame.width; ++x) {
      const auto red = source.sample(dataset::Red, x);
      const auto green = source.sample(dataset::Green, x);
      const auto blue = source.sample(dataset::Blue, x);
      dataset::require(std::isfinite(red) && std::isfinite(green) && std::isfinite(blue), info.imagePath,
                       "nonfinite recorded camera RGB sample");
      frame.rgba[offset++] = dataset::displayRgb(red);
      frame.rgba[offset++] = dataset::displayRgb(green);
      frame.rgba[offset++] = dataset::displayRgb(blue);
      frame.rgba[offset++] = 255;
    }
  }
  checkStopped(stop);
  state.previousTick = tick;
  ++state.index;
  return frame;
}

} // namespace container::video
