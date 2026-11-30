#include "Container/geometry/terrain/GeoTiffElevation.h"

#include "Container/utility/ModelImportCancellation.h"

#include <miniz.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>
#include <list>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace container::geometry::terrain {
namespace {

constexpr uint32_t kMaxTileEdge = 1024;
constexpr uint64_t kMaxCropSamples = 4'194'304;
constexpr std::size_t kCacheBytes = 16 * 1024 * 1024;
constexpr std::size_t kCacheTiles = 64;
constexpr uint64_t kMaxFields = 1024;
constexpr std::size_t kMaxDirectories = 64;

[[noreturn]] void invalid(std::string_view detail) {
  throw std::runtime_error("GeoTIFF elevation: " + std::string(detail));
}

enum Tag : uint16_t {
  NewSubfileType = 254, ImageWidth = 256, ImageLength = 257,
  BitsPerSample = 258, Compression = 259, Photometric = 262,
  FillOrder = 266, StripOffsets = 273, Orientation = 274,
  SamplesPerPixel = 277, StripByteCounts = 279, PlanarConfig = 284,
  Predictor = 317, TileWidth = 322, TileLength = 323, TileOffsets = 324,
  TileByteCounts = 325, SubIFDs = 330, ExtraSamples = 338,
  SampleFormat = 339, ModelPixelScale = 33550, ModelTiepoint = 33922,
  ModelTransformation = 34264, GeoKeyDirectory = 34735,
  GdalMetadata = 42112, GdalNoData = 42113,
};

enum FieldType : uint16_t {
  Ascii = 2, Short = 3, Long = 4, Double = 12, Ifd = 13, Long8 = 16, Ifd8 = 18,
};

struct Field {
  uint16_t type{};
  uint64_t count{};
  std::array<uint8_t, 8> value{};
};

struct Directory {
  std::unordered_map<uint16_t, Field> fields;
  uint64_t next{};
};

struct TiffFile {
  explicit TiffFile(const std::filesystem::path& path) : stream(path, std::ios::binary | std::ios::ate) {
    if (!stream) invalid("cannot open the local raster file.");
    const auto end = stream.tellg();
    if (end < 8) invalid("the TIFF header is incomplete.");
    size = static_cast<uint64_t>(end);
    auto header = read<8>(0);
    little = header[0] == 'I' && header[1] == 'I';
    if (!little && (header[0] != 'M' || header[1] != 'M'))
      invalid("the TIFF byte order is invalid.");
    const auto magic = integer(header, 2, 2);
    if (magic == 42) {
      first = integer(header, 4, 4);
      return;
    }
    if (magic != 43 || integer(header, 4, 2) != 8 || integer(header, 6, 2) != 0)
      invalid("unsupported TIFF version or BigTIFF offset size.");
    big = true;
    first = integer(read<8>(8), 0, 8);
  }

  [[nodiscard]] uint64_t integer(std::span<const uint8_t> bytes, size_t start, size_t count) const {
    uint64_t value = 0;
    for (size_t index = 0; index < count; ++index) {
      const auto from = little ? start + count - index - 1 : start + index;
      value = (value << 8) | bytes[from];
    }
    return value;
  }

  void spanAt(uint64_t offset, uint64_t count) const {
    if (offset > size || count > size - offset) invalid("a TIFF record is outside the file.");
  }

  void readAt(uint64_t offset, std::span<uint8_t> output) {
    spanAt(offset, output.size_bytes());
    stream.clear();
    stream.seekg(static_cast<std::streamoff>(offset));
    stream.read(reinterpret_cast<char*>(output.data()), static_cast<std::streamsize>(output.size_bytes()));
    if (!stream) invalid("a TIFF record could not be read or the source changed.");
  }

  template<std::size_t Count>
  [[nodiscard]] std::array<uint8_t, Count> read(uint64_t offset) {
    std::array<uint8_t, Count> result{};
    readAt(offset, result);
    return result;
  }

  [[nodiscard]] Directory directory(uint64_t offset) {
    const uint64_t countBytes = big ? 8 : 2;
    const uint64_t fieldBytes = big ? 20 : 12;
    const uint64_t pointerBytes = big ? 8 : 4;
    if (offset < (big ? 16u : 8u)) invalid("the TIFF image directory offset is invalid.");
    const uint64_t count = big ? integer(read<8>(offset), 0, 8) : integer(read<2>(offset), 0, 2);
    if (count == 0 || count > kMaxFields) invalid("the TIFF image directory tag limit was exceeded.");
    spanAt(offset, countBytes + count * fieldBytes + pointerBytes);
    Directory directory;
    directory.fields.reserve(static_cast<std::size_t>(count));
    for (uint64_t index = 0; index < count; ++index) {
      std::array<uint8_t, 20> entry{};
      readAt(offset + countBytes + index * fieldBytes, std::span(entry).first(static_cast<size_t>(fieldBytes)));
      const auto tag = static_cast<uint16_t>(integer(entry, 0, 2));
      Field field{.type = static_cast<uint16_t>(integer(entry, 2, 2)), .count = integer(entry, 4, big ? 8 : 4)};
      std::copy_n(entry.begin() + (big ? 12 : 8), static_cast<size_t>(pointerBytes), field.value.begin());
      if (!directory.fields.emplace(tag, field).second) invalid("a TIFF tag occurs twice in the image directory.");
    }
    const auto next = offset + countBytes + count * fieldBytes;
    directory.next = big ? integer(read<8>(next), 0, 8) : integer(read<4>(next), 0, 4);
    return directory;
  }

  [[nodiscard]] uint64_t storage(const Field& field, size_t elementBytes) const {
    if (field.count == 0 || field.count > std::numeric_limits<uint64_t>::max() / elementBytes)
      invalid("a TIFF tag size is invalid.");
    const auto bytes = field.count * elementBytes;
    const size_t inlineBytes = big ? 8 : 4;
    if (bytes <= inlineBytes) return 0;
    const auto offset = integer(field.value, 0, inlineBytes);
    if (offset < (big ? 16u : 8u)) invalid("a TIFF tag offset is invalid.");
    spanAt(offset, bytes);
    return offset;
  }

  [[nodiscard]] uint64_t entry(const Field& field, uint64_t index, size_t elementBytes) {
    if (index >= field.count) invalid("a TIFF tag index is outside its field.");
    const auto offset = storage(field, elementBytes);
    if (!offset) return integer(field.value, static_cast<size_t>(index) * elementBytes, elementBytes);
    std::array<uint8_t, 8> bytes{};
    readAt(offset + index * elementBytes, std::span(bytes).first(elementBytes));
    return integer(bytes, 0, elementBytes);
  }

  [[nodiscard]] uint64_t unsignedEntry(const Field& field, uint64_t index = 0) {
    switch (field.type) {
    case Short: return entry(field, index, 2);
    case Long: case Ifd: return entry(field, index, 4);
    case Long8: case Ifd8:
      if (big) return entry(field, index, 8);
      break;
    }
    invalid("an unsigned TIFF tag has an unsupported field type.");
  }

  [[nodiscard]] std::vector<double> doubles(const Field& field, size_t count) {
    if (field.type != Double || field.count != count) invalid("the GeoTIFF affine tag is malformed.");
    std::vector<double> values;
    values.reserve(count);
    for (size_t index = 0; index < count; ++index) {
      const double value = std::bit_cast<double>(entry(field, index, 8));
      if (!std::isfinite(value)) invalid("the GeoTIFF affine must contain finite values.");
      values.push_back(value);
    }
    return values;
  }

  [[nodiscard]] std::string ascii(const Field& field, size_t limit) {
    if (field.type != Ascii || field.count < 1 || field.count > limit) invalid("an ASCII TIFF tag has an invalid size or type.");
    std::string result(static_cast<std::size_t>(field.count), '\0');
    const auto offset = storage(field, 1);
    if (offset) {
      readAt(offset, {reinterpret_cast<uint8_t*>(result.data()), result.size()});
    } else {
      std::copy_n(field.value.begin(), result.size(), result.begin());
    }
    if (result.back() != '\0') invalid("an ASCII TIFF tag is missing its NUL terminator.");
    while (!result.empty() && result.back() == '\0') result.pop_back();
    if (result.find('\0') != std::string::npos) invalid("an elevation metadata tag contains unexpected NUL text.");
    return result;
  }

  std::ifstream stream;
  uint64_t size{}, first{};
  bool little{}, big{};
};

const Field* field(const Directory& directory, Tag tag) {
  const auto found = directory.fields.find(tag);
  return found == directory.fields.end() ? nullptr : &found->second;
}

uint64_t scalar(TiffFile& file, const Directory& directory, Tag tag, uint64_t fallback = 0) {
  const auto* value = field(directory, tag);
  if (!value) return fallback;
  if (value->count != 1) invalid("a scalar TIFF tag must contain one value.");
  return file.unsignedEntry(*value);
}

uint32_t imageDimension(TiffFile& file, const Directory& directory, Tag tag,
                        uint32_t maximum = std::numeric_limits<uint32_t>::max()) {
  const auto value = scalar(file, directory, tag);
  if (value == 0 || value > maximum) invalid("an image or tile dimension is unsupported.");
  return static_cast<uint32_t>(value);
}

std::string_view trimmed(std::string_view text) {
  constexpr std::string_view white = " \t\r\n";
  const auto first = text.find_first_not_of(white);
  if (first == std::string_view::npos) return {};
  return text.substr(first, text.find_last_not_of(white) - first + 1);
}

double noDataValue(std::string_view text) {
  text = trimmed(text);
  if (text.starts_with('+')) text.remove_prefix(1);
  if (text.empty()) invalid("GDAL NoData has an invalid value.");
  double value{};
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) invalid("GDAL NoData has an invalid value.");
  return value;
}

std::optional<double> linearUnit(uint16_t code) {
  switch (code) {
  case 9001: return 1.0;
  case 9002: return 0.3048;
  case 9003: return 1200.0 / 3937.0;
  default: return std::nullopt;
  }
}

std::optional<double> gdalElevationUnit(std::string_view metadata) {
  std::optional<double> result;
  while (true) {
    const auto begin = metadata.find("<Item ");
    if (begin == std::string_view::npos) return result;
    const auto headerEnd = metadata.find('>', begin);
    const auto end = metadata.find("</Item>", begin);
    if (headerEnd == std::string_view::npos || end == std::string_view::npos || headerEnd > end)
      invalid("malformed GDAL elevation metadata.");
    const auto header = metadata.substr(begin, headerEnd - begin);
    const auto value = trimmed(metadata.substr(headerEnd + 1, end - headerEnd - 1));
    if (header.contains("name=\"SCALE\"") || header.contains("name=\"OFFSET\"") ||
        header.contains("role=\"scale\"") || header.contains("role=\"offset\""))
      invalid("GDAL elevation scale/offset needs offline conversion into physical source samples.");
    if (header.contains("name=\"UNITTYPE\"") || header.contains("role=\"unittype\"")) {
      std::string unit(value);
      std::ranges::transform(unit, unit.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
      });
      if (unit == "m" || unit == "meter" || unit == "metre" || unit == "meters" || unit == "metres") result = 1.0;
      else if (unit == "ft" || unit == "foot" || unit == "feet") result = 0.3048;
      else if (unit == "us survey foot" || unit == "us survey feet" || unit == "us-ft") result = 1200.0 / 3937.0;
    }
    metadata.remove_prefix(end + 7);
  }
}

struct GeoKey {
  uint16_t location{}, count{}, offset{};
};

std::unordered_map<uint16_t, GeoKey> geoKeys(TiffFile& file, const Directory& directory) {
  const auto* keys = field(directory, GeoKeyDirectory);
  if (!keys || keys->type != Short || keys->count < 4 || keys->count > 4096)
    invalid("a projected GeoTIFF key directory is required.");
  const auto key = [&](uint64_t index) { return static_cast<uint16_t>(file.unsignedEntry(*keys, index)); };
  const auto count = key(3);
  if (key(0) != 1 || key(1) != 1 || key(2) > 1 || count > (keys->count - 4) / 4)
    invalid("unsupported GeoTIFF key-directory version or size.");
  std::unordered_map<uint16_t, GeoKey> result;
  for (uint64_t index = 4, end = 4 + uint64_t(count) * 4; index < end; index += 4) {
    if (!result.emplace(key(index), GeoKey{key(index + 1), key(index + 2), key(index + 3)}).second)
      invalid("a GeoTIFF key occurs twice.");
  }
  return result;
}

uint16_t geoShort(const std::unordered_map<uint16_t, GeoKey>& keys, uint16_t id, uint16_t fallback = 0) {
  const auto found = keys.find(id);
  if (found == keys.end()) return fallback;
  const auto& key = found->second;
  if (key.location != 0 || key.count != 1) invalid("a required GeoTIFF key has an unsupported storage type.");
  return key.offset;
}

std::array<double, 6> sampleAffine(TiffFile& file, const Directory& directory, bool point) {
  const auto* transform = field(directory, ModelTransformation);
  const auto* scales = field(directory, ModelPixelScale);
  const auto* ties = field(directory, ModelTiepoint);
  std::array<double, 6> affine{};
  if (transform && !scales && !ties) {
    const auto matrix = file.doubles(*transform, 16);
    if (matrix[12] != 0 || matrix[13] != 0 || matrix[14] != 0 || matrix[15] != 1)
      invalid("the GeoTIFF model transformation is not affine.");
    affine = {matrix[3], matrix[0], matrix[1], matrix[7], matrix[4], matrix[5]};
  } else if (!transform && scales && ties) {
    const auto scale = file.doubles(*scales, 3);
    const auto tie = file.doubles(*ties, 6);
    affine = {std::fma(-tie[0], scale[0], tie[3]), scale[0], 0,
              std::fma(tie[1], scale[1], tie[4]), 0, -scale[1]};
  } else {
    invalid("supply one GeoTIFF affine or one tie point with pixel scale.");
  }
  if (!point) {
    affine[0] += 0.5 * affine[1] + 0.5 * affine[2];
    affine[3] += 0.5 * affine[4] + 0.5 * affine[5];
  }
  const double scale = (std::max)({std::abs(affine[1]), std::abs(affine[2]), std::abs(affine[4]), std::abs(affine[5])});
  if (!std::ranges::all_of(affine, [](double v) { return std::isfinite(v); }) || scale == 0 ||
      std::abs((affine[1] / scale) * (affine[5] / scale) - (affine[2] / scale) * (affine[4] / scale)) < 1e-12)
    invalid("the GeoTIFF projected affine is singular or outside the numeric range.");
  return affine;
}

std::string epsgReference(uint16_t code) {
  return code > 0 && code < 32767 ? "EPSG:" + std::to_string(code) : std::string{};
}

struct TileLayout {
  Field offsets, byteCounts;
  uint32_t width{}, height{};
  uint64_t columns{}, rows{};
  size_t decodedBytes{};
  uint64_t format{}, bits{}, compression{}, predictor{}, fillOrder{};
};

TileLayout tileLayout(TiffFile& file, const Directory& image, uint32_t width, uint32_t height, bool mask) {
  if (scalar(file, image, SamplesPerPixel, 1) != 1 || scalar(file, image, PlanarConfig, 1) != 1 ||
      scalar(file, image, Orientation, 1) != 1 || field(image, ExtraSamples) ||
      field(image, StripOffsets) || field(image, StripByteCounts))
    invalid("single-band tiled data in top-left TIFF orientation is required.");
  const auto photometric = scalar(file, image, Photometric);
  if (photometric != (mask ? 4u : 1u))
    invalid(mask ? "the internal mask must declare TIFF transparency." : "a single elevation band must use MINISBLACK.");
  TileLayout layout;
  layout.width = imageDimension(file, image, TileWidth, kMaxTileEdge);
  layout.height = imageDimension(file, image, TileLength, kMaxTileEdge);
  if (layout.width % 16 || layout.height % 16) invalid("TIFF tile dimensions must be multiples of sixteen.");
  layout.bits = scalar(file, image, BitsPerSample, 1);
  layout.format = scalar(file, image, SampleFormat, 1);
  layout.compression = scalar(file, image, Compression, 1);
  layout.predictor = scalar(file, image, Predictor, 1);
  layout.fillOrder = scalar(file, image, FillOrder, 1);
  if (layout.compression != 1 && layout.compression != 8 && layout.compression != 32946)
    invalid("only uncompressed and Deflate TIFF tiles are supported.");
  if (mask) {
    if (layout.bits != 1 || layout.format != 1 || layout.predictor != 1 ||
        (layout.fillOrder != 1 && layout.fillOrder != 2))
      invalid("use a tiled one-bit Deflate or uncompressed TIFF mask.");
    layout.decodedBytes = static_cast<size_t>(layout.width / 8) * layout.height;
  } else {
    const bool floating = layout.format == 3 && (layout.bits == 32 || layout.bits == 64);
    const bool integral = (layout.format == 1 || layout.format == 2) &&
                          (layout.bits == 8 || layout.bits == 16 || layout.bits == 32);
    if ((!floating && !integral) || layout.fillOrder != 1 ||
        !(layout.predictor == 1 || (layout.compression != 1 &&
          ((integral && layout.predictor == 2) || (floating && layout.predictor == 3)))))
      invalid("unsupported TIFF elevation sample format or predictor.");
    layout.decodedBytes = static_cast<size_t>(layout.width) * layout.height * static_cast<size_t>(layout.bits / 8);
  }
  layout.columns = (uint64_t(width) + layout.width - 1) / layout.width;
  layout.rows = (uint64_t(height) + layout.height - 1) / layout.height;
  const auto* offsets = field(image, TileOffsets);
  const auto* counts = field(image, TileByteCounts);
  if (!offsets || !counts || offsets->count != layout.columns * layout.rows || offsets->count != counts->count)
    invalid("TIFF tile offsets and byte counts must cover the raster.");
  const auto checkStorage = [&](const Field& table) {
    switch (table.type) {
    case Short: static_cast<void>(file.storage(table, 2)); return;
    case Long: static_cast<void>(file.storage(table, 4)); return;
    case Long8: if (file.big) { static_cast<void>(file.storage(table, 8)); return; } break;
    }
    invalid("a TIFF tile index has an unsupported integer type.");
  };
  checkStorage(*offsets);
  checkStorage(*counts);
  layout.offsets = *offsets;
  layout.byteCounts = *counts;
  return layout;
}

struct CachedTile {
  uint64_t index{};
  std::vector<uint8_t> samples, mask;
  [[nodiscard]] size_t bytes() const { return samples.capacity() + mask.capacity(); }
};

} // namespace

struct GeoTiffElevation::Data {
  explicit Data(const std::filesystem::path& path, std::stop_token stop) : file(path) {
    util::checkModelImportCancellation(stop);
    auto externalMask = path;
    externalMask += ".msk";
    if (std::filesystem::exists(externalMask))
      invalid("external TIFF masks require offline preparation into an internal mask or NoData.");
    auto auxiliary = path;
    auxiliary += ".aux.xml";
    if (std::filesystem::exists(auxiliary))
      invalid("TIFF sidecar metadata requires offline preparation into the source file.");

    const auto image = file.directory(file.first);
    if (scalar(file, image, NewSubfileType) != 0) invalid("the first TIFF directory must be the full-resolution elevation band.");
    metadata.width = imageDimension(file, image, ImageWidth);
    metadata.height = imageDimension(file, image, ImageLength);
    metadata.fileByteSize = file.size;
    elevation = tileLayout(file, image, metadata.width, metadata.height, false);
    metadata.tileWidth = elevation.width;
    metadata.tileHeight = elevation.height;
    readCoordinates(image);
    readValidity(image);
    readRelatedDirectories(image, stop);
  }

  void readCoordinates(const Directory& image) {
    const auto keys = geoKeys(file, image);
    if (geoShort(keys, 1024) != 1) invalid("a projected CRS is required. Reproject geographic rasters offline.");
    const auto rasterType = geoShort(keys, 1025, 1);
    if (rasterType != 1 && rasterType != 2) invalid("unsupported GeoTIFF pixel-is-area/point convention.");
    metadata.pixelIsPoint = rasterType == 2;
    metadata.projectedFromSample = sampleAffine(file, image, metadata.pixelIsPoint);
    metadata.horizontalReference = epsgReference(geoShort(keys, 3072));
    if (metadata.horizontalReference.empty()) invalid("a known projected EPSG identifier is required.");
    metadata.verticalReference = epsgReference(geoShort(keys, 4096));
    metadata.horizontalMetresPerUnit = linearUnit(geoShort(keys, 3076));
    metadata.elevationMetresPerUnit = linearUnit(geoShort(keys, 4099));
    if (const auto* properties = field(image, GdalMetadata)) {
      const auto gdalUnits = gdalElevationUnit(file.ascii(*properties, 64 * 1024));
      if (gdalUnits && metadata.elevationMetresPerUnit && *gdalUnits != *metadata.elevationMetresPerUnit)
        invalid("the GeoTIFF and GDAL elevation unit declarations disagree.");
      if (gdalUnits) metadata.elevationMetresPerUnit = gdalUnits;
    }
  }

  void readValidity(const Directory& image) {
    if (const auto* tag = field(image, GdalNoData)) {
      double noData = noDataValue(file.ascii(*tag, 256));
      if (elevation.format == 3 && elevation.bits == 32 && std::isfinite(noData)) {
        if (std::abs(noData) > std::numeric_limits<float>::max())
          invalid("the NoData value is outside the Float32 sample range.");
        noData = static_cast<float>(noData);
      }
      metadata.noData = noData;
    }
  }

  void readRelatedDirectories(const Directory& primary, std::stop_token stop) {
    std::unordered_set<uint64_t> visited{file.first};
    std::vector<uint64_t> pending;
    const auto enqueue = [&](const Directory& directory) {
      const auto push = [&](uint64_t offset) {
        if (!offset) invalid("a related TIFF image directory has no offset.");
        if (pending.size() + visited.size() >= kMaxDirectories) invalid("the TIFF image directory limit was exceeded.");
        pending.push_back(offset);
      };
      if (directory.next) push(directory.next);
      if (const auto* subIfds = field(directory, SubIFDs)) {
        if (subIfds->count == 0 || subIfds->count >= kMaxDirectories)
          invalid("the TIFF SubIFD list has an invalid size.");
        for (uint64_t index = 0; index < subIfds->count; ++index) push(file.unsignedEntry(*subIfds, index));
      }
    };
    enqueue(primary);
    while (!pending.empty()) {
      util::checkModelImportCancellation(stop);
      const auto offset = pending.back();
      pending.pop_back();
      if (!visited.insert(offset).second) invalid("TIFF image directory references must be unique and acyclic.");
      const auto directory = file.directory(offset);
      const auto type = scalar(file, directory, NewSubfileType);
      const auto width = imageDimension(file, directory, ImageWidth);
      const auto height = imageDimension(file, directory, ImageLength);
      if ((type == 1 || type == 5) && width <= metadata.width && height <= metadata.height &&
          (width < metadata.width || height < metadata.height)) {
        // Display LOD is generated from the selected full-resolution crop.
        // Existing prefiltered overviews are never used for picking or export.
      } else if (type == 4 && width == metadata.width && height == metadata.height && !mask) {
        mask = tileLayout(file, directory, width, height, true);
        if (mask->width != elevation.width || mask->height != elevation.height)
          invalid("the internal mask must have the same tiling as the elevation band.");
      } else {
        invalid("unsupported secondary TIFF image or internal mask.");
      }
      enqueue(directory);
    }
  }

  [[nodiscard]] std::vector<uint8_t> decode(const TileLayout& layout, uint64_t index,
      RasterElevationWindow& stats, size_t temporaryBytes) {
    const auto offset = file.unsignedEntry(layout.offsets, index);
    const auto count = file.unsignedEntry(layout.byteCounts, index);
    if (!offset || !count) invalid("sparse or missing TIFF tile data requires offline preparation.");
    if (offset < (file.big ? 16u : 8u)) invalid("the TIFF tile offset points into the file header.");
    const size_t decodedBytes = layout.decodedBytes;
    if (count > decodedBytes + decodedBytes / 100 + 65536)
      invalid("the TIFF compressed tile exceeds the supported bound.");
    file.spanAt(offset, count);
    std::vector<uint8_t> bytes(decodedBytes);
    if (layout.compression == 1) {
      if (count != bytes.size()) invalid("the uncompressed TIFF tile size is incorrect.");
      file.readAt(offset, bytes);
      recordPeak(stats, temporaryBytes + bytes.capacity());
    } else {
      std::vector<uint8_t> compressed(static_cast<size_t>(count));
      tinfl_decompressor reader;
      tinfl_init(&reader);
      recordPeak(stats, temporaryBytes + bytes.capacity() + compressed.capacity() + sizeof(reader));
      file.readAt(offset, compressed);
      size_t decodedCount = bytes.size();
      size_t usedCount = compressed.size();
      if (tinfl_decompress(&reader, compressed.data(), &usedCount, bytes.data(), bytes.data(), &decodedCount,
                          TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF) != TINFL_STATUS_DONE ||
          decodedCount != bytes.size() || usedCount != compressed.size())
        invalid("the TIFF Deflate tile is corrupt or has an incorrect expanded size.");
    }
    if (layout.predictor == 3) {
      const auto sampleBytes = static_cast<size_t>(layout.bits / 8);
      std::vector<uint8_t> planes(layout.width * sampleBytes);
      recordPeak(stats, temporaryBytes + bytes.capacity() + planes.capacity());
      for (uint32_t y = 0; y < layout.height; ++y) {
        auto row = std::span(bytes).subspan(y * planes.size(), planes.size());
        uint8_t previous = 0;
        for (size_t index = 0; index < row.size(); ++index) {
          previous = static_cast<uint8_t>(previous + row[index]);
          planes[index] = previous;
        }
        for (size_t x = 0; x < layout.width; ++x) {
          for (size_t byte = 0; byte < sampleBytes; ++byte) {
            const size_t plane = file.little ? sampleBytes - 1 - byte : byte;
            row[x * sampleBytes + byte] = planes[plane * layout.width + x];
          }
        }
      }
    } else if (layout.predictor == 2) {
      const auto sampleBytes = static_cast<size_t>(layout.bits / 8);
      for (uint32_t y = 0; y < layout.height; ++y) {
        auto row = std::span(bytes).subspan(static_cast<size_t>(y) * layout.width * sampleBytes,
                                            layout.width * sampleBytes);
        uint64_t previous = 0;
        for (size_t x = 0; x < layout.width; ++x) {
          previous += file.integer(row, x * sampleBytes, sampleBytes);
          for (size_t byte = 0; byte < sampleBytes; ++byte) {
            const size_t significance = file.little ? byte : sampleBytes - 1 - byte;
            row[x * sampleBytes + byte] = static_cast<uint8_t>(previous >> (8 * significance));
          }
        }
      }
    }
    return bytes;
  }

  void recordPeak(RasterElevationWindow& output, size_t temporaryBytes = 0) const {
    const size_t resultBytes = output.valid.capacity() + output.elevation.capacity() * sizeof(double);
    output.peakWorkingBytes = (std::max)(output.peakWorkingBytes, resultBytes + cacheBytes + temporaryBytes);
  }

  [[nodiscard]] const CachedTile& tile(uint64_t index, RasterElevationWindow& output) {
    const auto found = std::ranges::find(cache, index, &CachedTile::index);
    if (found != cache.end()) {
      cache.splice(cache.begin(), cache, found);
      ++output.cacheHits;
      return cache.front();
    }
    CachedTile loaded{.index = index};
    loaded.samples = decode(elevation, index, output, 0);
    if (mask) loaded.mask = decode(*mask, index, output, loaded.samples.capacity());
    while (!cache.empty() && (cacheBytes + loaded.bytes() > kCacheBytes || cache.size() >= kCacheTiles)) {
      cacheBytes -= cache.back().bytes();
      cache.pop_back();
    }
    cache.push_front(std::move(loaded));
    cacheBytes += cache.front().bytes();
    ++output.tilesRead;
    return cache.front();
  }

  [[nodiscard]] double sample(const CachedTile& tile, size_t index) const {
    const auto bytes = static_cast<size_t>(elevation.bits / 8);
    const auto value = file.integer(tile.samples, index * bytes, bytes);
    if (elevation.format == 3) return bytes == 4 ? std::bit_cast<float>(static_cast<uint32_t>(value))
                                                  : std::bit_cast<double>(value);
    if (elevation.format == 1) return static_cast<double>(value);
    if (bytes == 1) return std::bit_cast<int8_t>(static_cast<uint8_t>(value));
    if (bytes == 2) return std::bit_cast<int16_t>(static_cast<uint16_t>(value));
    return std::bit_cast<int32_t>(static_cast<uint32_t>(value));
  }

  [[nodiscard]] bool valid(const CachedTile& tile, uint32_t localX, uint32_t localY) const {
    if (!mask) return true;
    const uint8_t value = tile.mask[static_cast<size_t>(localY) * (elevation.width / 8) + localX / 8];
    const uint32_t bit = mask->fillOrder == 1 ? 7 - localX % 8 : localX % 8;
    return (value & (1u << bit)) != 0;
  }

  TiffFile file;
  GeoTiffElevationMetadata metadata;
  TileLayout elevation;
  std::optional<TileLayout> mask;
  std::mutex mutex;
  std::list<CachedTile> cache;
  size_t cacheBytes{};
};

GeoTiffElevation::GeoTiffElevation(const std::filesystem::path& path, std::stop_token stop) {
  util::checkModelImportCancellation(stop);
  data_ = std::make_unique<Data>(path, stop);
}
GeoTiffElevation::~GeoTiffElevation() = default;
GeoTiffElevation::GeoTiffElevation(GeoTiffElevation&&) noexcept = default;
GeoTiffElevation& GeoTiffElevation::operator=(GeoTiffElevation&&) noexcept = default;

const GeoTiffElevationMetadata& GeoTiffElevation::metadata() const { return data_->metadata; }

RasterElevationWindow GeoTiffElevation::readWindow(RasterWindow bounds, std::stop_token stop) const {
  auto& data = *data_;
  util::checkModelImportCancellation(stop);
  const auto& metadata = data.metadata;
  const uint64_t endX = uint64_t(bounds.x) + bounds.width;
  const uint64_t endY = uint64_t(bounds.y) + bounds.height;
  const uint64_t samples = uint64_t(bounds.width) * bounds.height;
  if (samples == 0 || samples > kMaxCropSamples || endX > metadata.width || endY > metadata.height)
    invalid("the crop is outside the source or exceeds the four-million-sample limit.");

  std::lock_guard lock(data.mutex);
  util::checkModelImportCancellation(stop);
  RasterElevationWindow output{.bounds = bounds};
  output.elevation.resize(static_cast<size_t>(samples));
  output.valid.resize(static_cast<size_t>(samples));
  data.recordPeak(output);

  const uint64_t lastTileX = (endX - 1) / metadata.tileWidth;
  const uint64_t lastTileY = (endY - 1) / metadata.tileHeight;
  for (uint64_t tileY = bounds.y / metadata.tileHeight; tileY <= lastTileY; ++tileY) {
    const uint64_t startY = tileY * metadata.tileHeight;
    const auto top = (std::max)(uint64_t(bounds.y), startY);
    const auto bottom = (std::min)(endY, startY + metadata.tileHeight);
    for (uint64_t tileX = bounds.x / metadata.tileWidth; tileX <= lastTileX; ++tileX) {
      util::checkModelImportCancellation(stop);
      const auto& tile = data.tile(tileY * data.elevation.columns + tileX, output);
      const uint64_t startX = tileX * metadata.tileWidth;
      const auto left = (std::max)(uint64_t(bounds.x), startX);
      const auto right = (std::min)(endX, startX + metadata.tileWidth);
      for (uint64_t y = top; y < bottom; ++y) {
        const auto localY = static_cast<uint32_t>(y - startY);
        for (uint64_t x = left; x < right; ++x) {
          const auto localX = static_cast<uint32_t>(x - startX);
          if (!data.valid(tile, localX, localY)) continue;
          const auto value = data.sample(tile, localY * metadata.tileWidth + localX);
          if (!std::isfinite(value) || (metadata.noData && value == *metadata.noData)) continue;
          const auto index = static_cast<size_t>((y - bounds.y) * bounds.width + x - bounds.x);
          output.elevation[index] = value;
          output.valid[index] = 1;
        }
      }
    }
  }
  return output;
}

} // namespace container::geometry::terrain
