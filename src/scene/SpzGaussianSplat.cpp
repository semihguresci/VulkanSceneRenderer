#include "Container/scene/SpzGaussianSplat.h"

#include "GaussianSplatBounds.h"

#include "Container/utility/ModelImportCancellation.h"

#include <miniz.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace container::scene {
namespace {

using Byte = unsigned char;
constexpr uint32_t kSpzMagic = 0x5053474e;
constexpr size_t kChunkBytes = 64u * 1024u;
constexpr size_t kLegacyHeaderBytes = 16;
constexpr size_t kZstdHeaderBytes = 32;
constexpr size_t kGzipTrailerBytes = 8;
constexpr int kZstdMaxWindowLog = 26;
constexpr uint8_t kAntialiasedFlag = 0x1;
constexpr uint8_t kExtensionFlag = 0x2;

[[noreturn]] void fail(std::string_view message) {
  throw std::runtime_error("Gaussian splats: SPZ " + std::string(message));
}

template<class UInt, size_t Width = sizeof(UInt)>
UInt littleEndian(const Byte* data) {
  static_assert(Width <= sizeof(UInt));
  UInt value{};
  for (size_t i = 0; i < Width; ++i)
    value |= static_cast<UInt>(static_cast<UInt>(data[i]) << (8u * i));
  return value;
}

class Input {
public:
  Input(const std::filesystem::path& path, uintmax_t maxBytes)
      : file_(path, std::ios::binary | std::ios::ate) {
    if (!file_) fail("cannot open file");
    const auto size = static_cast<std::streamoff>(file_.tellg());
    if (size < 0 || static_cast<uintmax_t>(size) > maxBytes ||
        static_cast<uintmax_t>(size) > std::numeric_limits<size_t>::max())
      fail("file exceeds the input byte budget");
    size_ = static_cast<size_t>(size);
    seek(0);
  }

  [[nodiscard]] size_t size() const { return size_; }
  [[nodiscard]] size_t position() const { return position_; }
  [[nodiscard]] size_t remaining() const { return size_ - position_; }

  void seek(size_t position) {
    if (position > size_ || !file_.seekg(static_cast<std::streamoff>(position)))
      fail("cannot seek in file");
    position_ = position;
  }

  void read(std::span<Byte> out) {
    if (out.empty()) return;
    if (out.size() > remaining() ||
        !file_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())))
      fail("file is truncated or unreadable");
    position_ += out.size();
  }

private:
  std::ifstream file_;
  size_t size_{};
  size_t position_{};
};

struct Layout {
  uint32_t version{};
  size_t count{};
  unsigned fractionalBits{};
  uint32_t coefficientCount{};
  size_t rotationBytes{};
  std::array<size_t, 6> streamBytes{};

  [[nodiscard]] size_t payloadBytes() const {
    return std::accumulate(streamBytes.begin(), streamBytes.end(), size_t{0});
  }

  [[nodiscard]] size_t streamCount() const { return coefficientCount == 1 ? 5u : 6u; }

  [[nodiscard]] std::span<Byte> stream(std::span<Byte> bytes, size_t index) const {
    size_t offset{};
    for (size_t i = 0; i < index; ++i)
      offset += streamBytes[i];
    return bytes.subspan(offset, streamBytes[index]);
  }
};

Layout readLayout(std::span<const Byte> bytes, bool zstd, size_t maxGpuBytes, size_t maxDecodedBytes) {
  const auto* header = bytes.data();
  if (littleEndian<uint32_t>(header) != kSpzMagic)
    fail("payload is missing its NGSP signature");
  const auto version = littleEndian<uint32_t>(header + 4);
  if (zstd ? version != 4 : version != 2 && version != 3)
    fail("version " + std::to_string(version) + " uses an unsupported encoding (gzip 2 or 3, Zstd 4)");
  const auto count = littleEndian<uint32_t>(header + 8);
  const auto degree = header[12];
  const auto fractionalBits = header[13];
  const auto flags = header[14];
  if (count == 0) fail("file contains no splats");
  if (degree > 3) fail("spherical harmonic degree exceeds the supported range 0-3");
  if (fractionalBits > 30) fail("position precision exceeds the supported range of 30 fractional bits");
  if ((flags & kExtensionFlag) != 0)
    fail("vendor extensions, including coordinate overrides, are unsupported");
  if ((flags & ~kAntialiasedFlag) != 0 || (!zstd && header[15] != 0))
    fail("header flags or reserved bytes are unsupported");

  const uint32_t coefficientCount = (static_cast<uint32_t>(degree) + 1u) * (degree + 1u);
  if (count > maxGpuBytes / gaussianSplatGpuBytesPerPoint(coefficientCount))
    fail("declared splats exceed the GPU payload budget");
  const size_t rotations = version == 2 ? 3u : 4u;
  const size_t higherCoefficients = 3u * (coefficientCount - 1u);
  const size_t encodedPerSplat = 16u + rotations + higherCoefficients;
  const size_t decodedPerSplat = sizeof(GaussianSplat) + coefficientCount * sizeof(glm::vec3);
  if (maxDecodedBytes < sizeof(GaussianSplatField) ||
      count > (maxDecodedBytes - sizeof(GaussianSplatField)) / (encodedPerSplat + decodedPerSplat))
    fail("packed and decoded splats exceed the import budget");
  return {version, count, fractionalBits, coefficientCount, rotations,
      {size_t{count} * 9u, count, size_t{count} * 3u, size_t{count} * 3u,
       size_t{count} * rotations, size_t{count} * higherCoefficients}};
}

void readGzipHeader(Input& input, size_t bodyEnd) {
  const size_t headerLimit = (std::min)(bodyEnd, kChunkBytes);
  mz_ulong crc = MZ_CRC32_INIT;
  const auto readHeader = [&](std::span<Byte> bytes) {
    if (input.position() > headerLimit || bytes.size() > headerLimit - input.position())
      fail("gzip header is too large or truncated");
    input.read(bytes);
    crc = mz_crc32(crc, bytes.data(), bytes.size());
  };
  std::array<Byte, 10> fixed{};
  readHeader(fixed);
  const auto flags = fixed[3];
  if (fixed[0] != 0x1f || fixed[1] != 0x8b || fixed[2] != 8 || (flags & 0xe0) != 0)
    fail("gzip header or compression method is invalid");
  if ((flags & 0x4) != 0) {
    std::array<Byte, 2> length{};
    readHeader(length);
    std::array<Byte, 4096> extra{};
    size_t remaining = littleEndian<uint16_t>(length.data());
    while (remaining != 0) {
      const auto chunk = (std::min)(remaining, extra.size());
      readHeader(std::span(extra).first(chunk));
      remaining -= chunk;
    }
  }
  for (const auto flag : {0x8, 0x10}) {
    if ((flags & flag) == 0) continue;
    std::array<Byte, 1> character{};
    do {
      readHeader(character);
    } while (character[0] != 0);
  }
  if ((flags & 0x2) != 0) {
    const auto expected = static_cast<uint16_t>(crc);
    std::array<Byte, 2> checksum{};
    readHeader(checksum);
    if (littleEndian<uint16_t>(checksum.data()) != expected)
      fail("gzip header checksum is invalid");
  }
}

class GzipReader {
public:
  GzipReader(Input& input, size_t bodyEnd, std::stop_token stop)
      : input_(input), bodyEnd_(bodyEnd), stop_(stop) {
    if (mz_inflateInit2(&stream_, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK)
      fail("could not initialize the gzip decoder");
  }
  GzipReader(const GzipReader&) = delete;
  GzipReader& operator=(const GzipReader&) = delete;
  ~GzipReader() { mz_inflateEnd(&stream_); }

  void read(std::span<Byte> out) {
    while (!out.empty()) {
      if (ended_) fail("gzip payload is shorter than its splat layout");
      out = out.subspan(pump(out.first((std::min)(out.size(), kChunkBytes))));
    }
  }

  void finish(uint32_t expectedCrc) {
    std::array<Byte, 1> extra{};
    while (!ended_) {
      if (pump(extra) != 0) fail("gzip payload exceeds its splat layout");
    }
    if (input_.position() != bodyEnd_ || stream_.avail_in != 0)
      fail("gzip file has trailing data or multiple members");
    if (static_cast<uint32_t>(crc_) != expectedCrc)
      fail("gzip payload checksum is invalid");
  }

private:
  size_t pump(std::span<Byte> out) {
    util::checkModelImportCancellation(stop_);
    if (stream_.avail_in == 0 && input_.position() < bodyEnd_) {
      const auto count = (std::min)(buffer_.size(), bodyEnd_ - input_.position());
      input_.read(std::span(buffer_).first(count));
      stream_.next_in = buffer_.data();
      stream_.avail_in = static_cast<unsigned int>(count);
    }
    const auto oldInput = stream_.avail_in;
    stream_.next_out = out.data();
    stream_.avail_out = static_cast<unsigned int>(out.size());
    const auto status = mz_inflate(&stream_, MZ_NO_FLUSH);
    ended_ = status == MZ_STREAM_END;
    const auto count = out.size() - stream_.avail_out;
    if (!ended_ && (status != MZ_OK || (count == 0 && stream_.avail_in == oldInput)))
      fail("gzip payload is truncated or corrupt");
    crc_ = mz_crc32(crc_, out.data(), count);
    return count;
  }

  Input& input_;
  size_t bodyEnd_;
  std::stop_token stop_;
  std::array<Byte, kChunkBytes> buffer_;
  mz_stream stream_{};
  mz_ulong crc_ = MZ_CRC32_INIT;
  bool ended_ = false;
};

struct PackedSplats {
  Layout layout;
  std::vector<Byte> bytes;
};

PackedSplats readGzip(Input& input, std::stop_token stop, size_t maxGpuBytes, size_t maxDecodedBytes) {
  if (input.size() < 10u + kGzipTrailerBytes) fail("gzip file is truncated");
  const auto bodyEnd = input.size() - kGzipTrailerBytes;
  input.seek(bodyEnd);
  std::array<Byte, kGzipTrailerBytes> trailer{};
  input.read(trailer);
  input.seek(0);
  readGzipHeader(input, bodyEnd);
  GzipReader reader(input, bodyEnd, stop);
  std::array<Byte, kLegacyHeaderBytes> header{};
  reader.read(header);
  const auto layout = readLayout(header, false, maxGpuBytes, maxDecodedBytes);
  // RFC 1952 ISIZE records the uncompressed length modulo 2^32. The reader
  // still enforces the full expected length, checksum and end of stream.
  if (littleEndian<uint32_t>(trailer.data() + 4) != static_cast<uint32_t>(kLegacyHeaderBytes + layout.payloadBytes()))
    fail("gzip length does not match the splat layout");
  std::vector<Byte> bytes(layout.payloadBytes());
  reader.read(bytes);
  reader.finish(littleEndian<uint32_t>(trailer.data()));
  return {layout, std::move(bytes)};
}

void checkZstd(size_t status) {
  if (ZSTD_isError(status))
    fail("Zstd stream " + std::string(ZSTD_getErrorName(status)));
}

void readZstdStream(Input& input, size_t compressedBytes, std::span<Byte> decoded,
                    ZSTD_DCtx* decoder, std::stop_token stop) {
  checkZstd(ZSTD_DCtx_reset(decoder, ZSTD_reset_session_only));
  std::array<Byte, kChunkBytes> encoded;
  ZSTD_inBuffer buffer{encoded.data(), 0, 0};
  std::array<Byte, 1> extra{};
  for (;;) {
    util::checkModelImportCancellation(stop);
    if (buffer.pos == buffer.size && compressedBytes != 0) {
      const auto count = (std::min)(compressedBytes, encoded.size());
      input.read(std::span(encoded).first(count));
      buffer = {encoded.data(), count, 0};
      compressedBytes -= count;
    }
    const auto available = decoded.empty() ? std::span<Byte>(extra) :
        decoded.first((std::min)(decoded.size(), kChunkBytes));
    ZSTD_outBuffer out{available.data(), available.size(), 0};
    const auto oldInput = buffer.pos;
    const auto status = ZSTD_decompressStream(decoder, &out, &buffer);
    checkZstd(status);
    if (out.pos > decoded.size()) fail("Zstd stream exceeds its declared attribute size");
    decoded = decoded.subspan(out.pos);
    if (status == 0) {
      if (!decoded.empty() || compressedBytes != 0 || buffer.pos != buffer.size)
        fail("Zstd frame size does not match its declared attribute size");
      return;
    }
    if (out.pos == 0 && oldInput == buffer.pos)
      fail("Zstd stream is truncated");
  }
}

PackedSplats readZstd(Input& input, std::stop_token stop, size_t maxGpuBytes, size_t maxDecodedBytes) {
  std::array<Byte, kZstdHeaderBytes> header{};
  input.read(header);
  const auto layout = readLayout(header, true, maxGpuBytes, maxDecodedBytes);
  if (header[15] != layout.streamCount() ||
      littleEndian<uint32_t>(header.data() + 16) != kZstdHeaderBytes ||
      std::ranges::any_of(std::span(header).subspan(20), [](Byte b) { return b != 0; }))
    fail("Zstd header directory or reserved bytes are invalid");
  std::array<size_t, 6> sizes{};
  for (size_t i = 0; i < layout.streamCount(); ++i) {
    std::array<Byte, 16> entry{};
    input.read(entry);
    const auto compressed = littleEndian<uint64_t>(entry.data());
    const auto uncompressed = littleEndian<uint64_t>(entry.data() + 8);
    if (compressed == 0 || compressed > input.remaining() || uncompressed != layout.streamBytes[i])
      fail("Zstd directory entry does not match the attribute's splat layout");
    sizes[i] = static_cast<size_t>(compressed);
  }
  size_t remaining = input.remaining();
  for (const auto size : sizes) {
    if (size > remaining) fail("Zstd directory extends past the file");
    remaining -= size;
  }
  if (remaining != 0) fail("Zstd directory leaves trailing data");

  const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> decoder(ZSTD_createDCtx(), ZSTD_freeDCtx);
  if (!decoder) fail("could not initialize the Zstd decoder");
  checkZstd(ZSTD_DCtx_setParameter(decoder.get(), ZSTD_d_windowLogMax, kZstdMaxWindowLog));
  std::vector<Byte> bytes(layout.payloadBytes());
  for (size_t i = 0; i < layout.streamCount(); ++i)
    readZstdStream(input, sizes[i], layout.stream(bytes, i), decoder.get(), stop);
  return {layout, std::move(bytes)};
}

double decodePosition(const Byte* data, unsigned fractionalBits) {
  const auto packed = static_cast<int32_t>(littleEndian<uint32_t, 3>(data));
  const auto signedValue = packed >= (1 << 23) ? packed - (1 << 24) : packed;
  return std::ldexp(static_cast<double>(signedValue), -static_cast<int>(fractionalBits));
}

glm::quat decodeRotation(const Byte* data, uint32_t version) {
  glm::dvec4 components(0.0);
  unsigned omitted = 3;
  if (version == 2) {
    for (glm::length_t i = 0; i < 3; ++i)
      components[i] = data[i] * (2.0 / 255.0) - 1.0;
  } else {
    auto packed = littleEndian<uint32_t>(data);
    omitted = packed >> 30u;
    constexpr double magnitudeScale = 0.7071067811865475244 / 511.0;
    // The last packed component occupies the least significant bits.
    for (glm::length_t i = 3; i >= 0; --i) {
      if (static_cast<unsigned>(i) == omitted) continue;
      const double magnitude = static_cast<double>(packed & 511u) * magnitudeScale;
      components[i] = (packed & 512u) != 0 ? -magnitude : magnitude;
      packed >>= 10u;
    }
  }
  const auto squaredLength = glm::dot(components, components);
  // Rounding the first three coordinates of a v2 half turn can push their
  // length just over one. Reconstruct w at zero and renormalize that case.
  if (squaredLength > (version == 2 ? 1.015 : 1.0))
    fail("rotation components cannot form a unit quaternion");
  components[static_cast<glm::length_t>(omitted)] = std::sqrt((std::max)(0.0, 1.0 - squaredLength));
  components = glm::normalize(components);
  return glm::quat(static_cast<float>(components.w), static_cast<float>(components.x),
                   static_cast<float>(components.y), static_cast<float>(components.z));
}

GaussianSplatAsset unpack(PackedSplats packed, std::stop_token stop, const glm::dvec3& sourceOrigin) {
  const auto& layout = packed.layout;
  const auto positions = layout.stream(packed.bytes, 0);
  const auto opacity = layout.stream(packed.bytes, 1);
  const auto color = layout.stream(packed.bytes, 2);
  const auto scales = layout.stream(packed.bytes, 3);
  const auto rotations = layout.stream(packed.bytes, 4);
  const auto harmonics = layout.stream(packed.bytes, 5);
  GaussianSplatAsset asset;
  auto& field = asset.fields.emplace_back();
  field.coefficientCount = layout.coefficientCount;
  field.splats.reserve(layout.count);
  field.coefficients.reserve(layout.count * layout.coefficientCount);
  for (size_t i = 0; i < layout.count; ++i) {
    if ((i & 4095u) == 0) util::checkModelImportCancellation(stop);
    GaussianSplat splat{};
    glm::vec3 dc;
    for (glm::length_t axis = 0; axis < 3; ++axis) {
      const size_t component = 3u * i + static_cast<size_t>(axis);
      const auto position = decodePosition(positions.data() + 3u * component, layout.fractionalBits)
          - sourceOrigin[axis];
      if (!std::isfinite(position) || std::abs(position) > std::numeric_limits<float>::max())
        fail("rebased position exceeds the floating-point range");
      splat.position[axis] = static_cast<float>(position);
      splat.scale[axis] = std::exp(scales[component] * (1.0f / 16.0f) - 10.0f);
      dc[axis] = (color[component] * (1.0f / 255.0f) - 0.5f) / 0.15f;
    }
    splat.rotation = decodeRotation(rotations.data() + i * layout.rotationBytes, layout.version);
    splat.opacity = opacity[i] * (1.0f / 255.0f);
    detail::expandGaussianSplatBounds(field.bounds, splat);
    field.splats.push_back(splat);
    field.coefficients.push_back(dc);
    for (size_t j = 0; j + 1 < layout.coefficientCount; ++j) {
      const size_t at = 3u * (i * (layout.coefficientCount - 1u) + j);
      field.coefficients.emplace_back((harmonics[at] - 128.0f) / 128.0f,
          (harmonics[at + 1] - 128.0f) / 128.0f, (harmonics[at + 2] - 128.0f) / 128.0f);
    }
  }
  util::checkModelImportCancellation(stop);
  return asset;
}

} // namespace

GaussianSplatAsset loadGaussianSplatSpz(const std::filesystem::path& path, uintmax_t maxInputBytes,
                                       std::stop_token stop, const glm::dvec3& sourceOrigin,
                                       size_t maxGpuBytes, size_t maxDecodedBytes) {
  util::checkModelImportCancellation(stop);
  Input input(path, maxInputBytes);
  std::array<Byte, 4> signature{};
  input.read(signature);
  input.seek(0);
  if (signature[0] == 0x1f && signature[1] == 0x8b)
    return unpack(readGzip(input, stop, maxGpuBytes, maxDecodedBytes), stop, sourceOrigin);
  if (littleEndian<uint32_t>(signature.data()) == kSpzMagic)
    return unpack(readZstd(input, stop, maxGpuBytes, maxDecodedBytes), stop, sourceOrigin);
  fail("file signature is unrecognized (expected gzip or NGSP)");
}

} // namespace container::scene
