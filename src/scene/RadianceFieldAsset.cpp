#include "Container/scene/RadianceFieldAsset.h"

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <istream>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace container::scene {
namespace {

using Byte = unsigned char;
using Point = std::array<double, 3>;

constexpr std::array<Byte, 8> kMagic{'V', 'S', 'R', 'N', 'E', 'R', 'F', 0};
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderBytes = 248;
constexpr uint32_t kMaxCoefficientCount = (kMaxRadianceFieldShDegree + 1) * (kMaxRadianceFieldShDegree + 1);
constexpr size_t kReadChunkBytes = 64 * 1024;
constexpr double kMaxOpticalDepth = 80.0;
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Radiance field: " + std::string(reason));
}

template <typename T>
[[nodiscard]] T ReadLittleEndian(const Byte*& bytes) {
  using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
  Bits bits{};
  for (size_t index = 0; index < sizeof(T); ++index)
    bits |= static_cast<Bits>(bytes[index]) << (8 * index);
  bytes += sizeof(T);
  return std::bit_cast<T>(bits);
}

void ReadBytes(std::istream& stream, std::span<Byte> bytes, std::stop_token stop) {
  while (!bytes.empty()) {
    util::checkModelImportCancellation(stop);
    const auto count = (std::min)(bytes.size(), kReadChunkBytes);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(count))) {
      util::checkModelImportCancellation(stop);
      Invalid("package is truncated or unreadable");
    }
    bytes = bytes.subspan(count);
  }
}

[[nodiscard]] std::string HexDigest(std::span<const Byte, 32> bytes) {
  constexpr std::string_view hex = "0123456789abcdef";
  std::string result;
  result.reserve(2 * bytes.size());
  for (const auto byte : bytes) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 0x0f]);
  }
  return result;
}

[[nodiscard]] bool Finite(const Point& point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

void ValidateTrainingPose(const std::array<double, 16>& pose) {
  if (!std::ranges::all_of(pose, [](double value) { return std::isfinite(value); }) ||
      pose[3] != 0.0 || pose[7] != 0.0 || pose[11] != 0.0 || pose[15] != 1.0)
    Invalid("training pose must be finite and affine");
  const double scale = std::hypot(pose[0], pose[1], pose[2]);
  if (!std::isfinite(scale) || scale <= 0.0) Invalid("training pose must have a positive finite scale");
  std::array<Point, 3> columns;
  for (size_t column = 0; column < columns.size(); ++column)
    for (size_t row = 0; row < columns[column].size(); ++row)
      columns[column][row] = pose[4 * column + row] / scale;
  constexpr double tolerance = 1e-8;
  for (size_t column = 0; column < columns.size(); ++column) {
    for (size_t other = column; other < columns.size(); ++other) {
      const auto& a = columns[column];
      const auto& b = columns[other];
      const double dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
      if (!(std::abs(dot - (column == other ? 1.0 : 0.0)) <= tolerance))
        Invalid("training pose must have a uniform scale and orthogonal axes");
    }
  }
  const auto& [a, b, c] = columns;
  const double determinant = a[0] * (b[1] * c[2] - b[2] * c[1]) +
      a[1] * (b[2] * c[0] - b[0] * c[2]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
  if (!(determinant > 0.0)) Invalid("training pose must preserve handedness");
}

[[nodiscard]] size_t CheckLayout(const RadianceFieldAsset& field) {
  if (field.shDegree > kMaxRadianceFieldShDegree) Invalid("supported spherical harmonic degrees are 0–2");
  size_t valueCount = field.sampleStride();
  for (size_t axis = 0; axis < field.dimensions.size(); ++axis) {
    const auto dimension = field.dimensions[axis];
    if (dimension < 2 || dimension > kMaxRadianceFieldGridEdge) Invalid("supported grid dimensions are 2–192");
    const double extent = field.trainingBoundsMax[axis] - field.trainingBoundsMin[axis];
    if (!std::isfinite(extent) || extent <= 0.0) Invalid("training bounds must have positive finite extent");
    valueCount *= dimension;
  }
  if (valueCount > kMaxRadianceFieldPayloadBytes / sizeof(float)) Invalid("grid exceeds the 64 MiB payload limit");
  return valueCount;
}

[[nodiscard]] RadianceFieldAsset ReadPackage(std::istream& stream, std::stop_token stop) {
  std::array<Byte, kHeaderBytes> header;
  ReadBytes(stream, header, stop);
  if (!std::ranges::equal(kMagic, std::span(header).first(kMagic.size()))) Invalid("unrecognized package signature");
  const auto* next = static_cast<const Byte*>(header.data() + kMagic.size());
  if (ReadLittleEndian<uint32_t>(next) != kVersion) Invalid("unsupported package version");
  if (ReadLittleEndian<uint32_t>(next) != 0) Invalid("unsupported package flags");
  RadianceFieldAsset field;
  for (auto& dimension : field.dimensions) dimension = ReadLittleEndian<uint32_t>(next);
  field.shDegree = ReadLittleEndian<uint32_t>(next);
  const auto payloadBytes = ReadLittleEndian<uint64_t>(next);
  for (auto& coordinate : field.trainingBoundsMin) coordinate = ReadLittleEndian<double>(next);
  for (auto& coordinate : field.trainingBoundsMax) coordinate = ReadLittleEndian<double>(next);
  for (auto& value : field.sourceFromTraining) value = ReadLittleEndian<double>(next);
  const auto expectedHash = HexDigest(std::span<const Byte, 32>(next, 32));
  ValidateTrainingPose(field.sourceFromTraining);
  const auto valueCount = CheckLayout(field);
  if (payloadBytes != valueCount * sizeof(float)) Invalid("payload size does not match the grid layout");

  field.samples.resize(valueCount);
  auto bytes = std::span(reinterpret_cast<Byte*>(field.samples.data()), static_cast<size_t>(payloadBytes));
  ReadBytes(stream, bytes, stop);
  if (stream.peek() != std::char_traits<char>::eof()) Invalid("unexpected data follows the payload");
  util::checkModelImportCancellation(stop);
  if (util::FingerprintContent(bytes, stop).digest != expectedHash) Invalid("payload SHA-256 checksum mismatch");

  const auto stride = field.sampleStride();
  for (size_t vertex = 0; vertex < valueCount; vertex += stride) {
    if ((vertex / stride) % 4096 == 0) util::checkModelImportCancellation(stop);
    for (size_t offset = 0; offset < stride; ++offset) {
      auto& value = field.samples[vertex + offset];
      if constexpr (std::endian::native != std::endian::little) {
        const Byte* position = bytes.data() + sizeof(float) * (vertex + offset);
        value = ReadLittleEndian<float>(position);
      }
      if (!std::isfinite(value)) Invalid("grid samples must be finite");
      if (offset == 0) {
        if (value < 0.f) Invalid("density must be nonnegative");
      } else if (std::abs(value) > kMaxRadianceFieldCoefficientMagnitude || (offset <= 3 && value < 0.f)) {
        Invalid("RGB coefficients exceed the supported range");
      }
    }
  }
  return field;
}

[[nodiscard]] Point NormalizedDirection(Point direction) {
  if (!Finite(direction)) Invalid("ray direction must be finite");
  const double scale = (std::max)({std::abs(direction[0]), std::abs(direction[1]), std::abs(direction[2])});
  if (scale == 0.0) Invalid("ray direction must be nonzero");
  for (auto& value : direction) value /= scale;
  const double norm = std::hypot(direction[0], direction[1], direction[2]);
  for (auto& value : direction) value /= norm;
  return direction;
}

[[nodiscard]] RadianceFieldSample Sample(const RadianceFieldAsset& field, Point position, Point direction) {
  std::array<size_t, 3> low{}, high{};
  Point fraction{};
  for (size_t axis = 0; axis < 3; ++axis) {
    const auto min = field.trainingBoundsMin[axis];
    const auto max = field.trainingBoundsMax[axis];
    if (position[axis] < min || position[axis] > max) return {};
    const auto last = field.dimensions[axis] - 1;
    const double index = std::clamp((position[axis] - min) / (max - min) * last, 0.0, static_cast<double>(last));
    low[axis] = static_cast<size_t>(index);
    high[axis] = (std::min)(low[axis] + 1, static_cast<size_t>(last));
    fraction[axis] = index - static_cast<double>(low[axis]);
  }
  const auto stride = field.sampleStride();
  std::array<double, 1 + 3 * kMaxCoefficientCount> values{};
  for (size_t corner = 0; corner < 8; ++corner) {
    double weight = 1.0;
    std::array<size_t, 3> vertex;
    for (size_t axis = 0; axis < 3; ++axis) {
      const bool upper = (corner & (size_t{1} << axis)) != 0;
      vertex[axis] = upper ? high[axis] : low[axis];
      weight *= upper ? fraction[axis] : 1.0 - fraction[axis];
    }
    const auto base = stride * (vertex[0] + field.dimensions[0] * (vertex[1] + field.dimensions[1] * vertex[2]));
    for (size_t i = 0; i < stride; ++i) values[i] = std::fma(weight, field.samples[base + i], values[i]);
  }

  const auto [x, y, z] = direction;
  // Graphdeco higher spherical harmonics by degree and increasing order. The
  // first RGB triple is already linear DC radiance.
  const std::array basis{1.0, -0.4886025119 * y, 0.4886025119 * z, -0.4886025119 * x,
      1.0925484306 * x * y, -1.0925484306 * y * z,
      0.3153915653 * (2.0 * z * z - x * x - y * y), -1.0925484306 * x * z,
      0.5462742153 * (x * x - y * y)};
  RadianceFieldSample result{.sigma = values[0]};
  for (size_t channel = 0; channel < result.radiance.size(); ++channel) {
    double value = 0.0;
    for (size_t coefficient = 0; coefficient < field.coefficientCount(); ++coefficient)
      value = std::fma(values[1 + 3 * coefficient + channel], basis[coefficient], value);
    result.radiance[channel] = (std::max)(0.0, value);
  }
  return result;
}

} // namespace

RadianceFieldAsset loadRadianceFieldAsset(const std::filesystem::path& path, std::stop_token stop) {
  RadianceFieldAsset field;
  auto fingerprint = util::FingerprintFileWhileReading(path, [&](std::istream& stream) {
    field = ReadPackage(stream, stop);
  }, stop);
  field.sourceFingerprint = std::move(fingerprint);
  return field;
}

RadianceFieldSample sampleRadianceField(const RadianceFieldAsset& field, Point position, Point rayDirection) {
  if (field.samples.size() != CheckLayout(field)) Invalid("sample count does not match the grid layout");
  if (!Finite(position)) Invalid("sample position must be finite");
  return Sample(field, position, NormalizedDirection(rayDirection));
}

RadianceFieldIntegration marchRadianceField(const RadianceFieldAsset& field, Point origin, Point rayDirection,
                                          uint32_t stepCount, double maxDistance) {
  if (field.samples.size() != CheckLayout(field)) Invalid("sample count does not match the grid layout");
  if (!Finite(origin) || std::isnan(maxDistance) || maxDistance < 0.0 ||
      stepCount == 0 || stepCount > kMaxRadianceFieldMarchSteps)
    Invalid("invalid reference ray origin, distance or step count");
  const auto direction = NormalizedDirection(rayDirection);
  double start = 0.0, end = maxDistance;
  for (size_t axis = 0; axis < 3; ++axis) {
    const double min = field.trainingBoundsMin[axis], max = field.trainingBoundsMax[axis];
    if (direction[axis] == 0.0) {
      if (origin[axis] < min || origin[axis] > max) return {};
      continue;
    }
    const double first = (min - origin[axis]) / direction[axis];
    const double last = (max - origin[axis]) / direction[axis];
    start = (std::max)(start, (std::min)(first, last));
    end = (std::min)(end, (std::max)(first, last));
  }
  if (!(start < end)) return {};
  if (!std::isfinite(end)) Invalid("clipped ray exceeds the finite training distance range");

  RadianceFieldIntegration result;
  const double step = (end - start) / stepCount;
  double transmittance = 1.0;
  for (uint32_t index = 0; index < stepCount; ++index) {
    const double distance = std::fma(static_cast<double>(index) + 0.5, step, start);
    Point position;
    for (size_t axis = 0; axis < 3; ++axis) {
      position[axis] = std::clamp(std::fma(distance, direction[axis], origin[axis]),
          field.trainingBoundsMin[axis], field.trainingBoundsMax[axis]);
    }
    const auto sample = Sample(field, position, direction);
    const double opacity = -std::expm1(-(std::min)(kMaxOpticalDepth, sample.sigma * step));
    const double weight = opacity * transmittance;
    result.opacity += weight;
    for (size_t channel = 0; channel < result.premultipliedRadiance.size(); ++channel)
      result.premultipliedRadiance[channel] = std::fma(weight, sample.radiance[channel],
          result.premultipliedRadiance[channel]);
    transmittance *= 1.0 - opacity;
  }
  return result;
}

} // namespace container::scene
