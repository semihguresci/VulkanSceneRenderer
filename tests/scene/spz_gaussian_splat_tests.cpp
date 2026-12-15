#include "Container/scene/SpzGaussianSplat.h"
#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>
#include <miniz.h>
#include <zstd.h>

#include <array>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace container::scene {
namespace {

using Bytes = std::vector<unsigned char>;
using Streams = std::array<Bytes, 6>;
constexpr uintmax_t kInputBudget = 8u * 1024u * 1024u;

void appendLittle(Bytes& out, uint64_t value, size_t count) {
  for (size_t i = 0; i < count; ++i)
    out.push_back(static_cast<unsigned char>(value >> (8u * i)));
}

Bytes makeHeader(uint32_t version, uint32_t count, unsigned char degree = 3, unsigned char flags = 0) {
  Bytes bytes{'N', 'G', 'S', 'P'};
  appendLittle(bytes, version, 4);
  appendLittle(bytes, count, 4);
  bytes.insert(bytes.end(), {degree, 12, flags, 0});
  return bytes;
}

uint32_t samplePackedRotation() {
  // Omitted component is Y. X and W are positive and Z is negative.
  return (1u << 30u) | (181u << 20u) | ((512u + 260u) << 10u) | 50u;
}

Streams makeStreams(uint32_t version, uint8_t degree = 3) {
  Streams streams;
  for (int32_t coordinate : {-6144, 1024, 8192, 16384, -120, -11800})
    appendLittle(streams[0], static_cast<uint32_t>(coordinate), 3);
  streams[1] = {120, 255};
  streams[2] = {100, 137, 155, 180, 90, 128};
  streams[3] = {128, 144, 152, 156, 160, 164};
  if (version == 2) {
    streams[4] = {128, 128, 218, 255, 128, 128};
  } else {
    appendLittle(streams[4], samplePackedRotation(), 4);
    appendLittle(streams[4], 3u << 30u, 4);
  }
  const size_t higherValues = 3u * ((degree + 1u) * (degree + 1u) - 1u);
  for (size_t i = 0; i < higherValues * 2u; ++i)
    streams[5].push_back(static_cast<unsigned char>(96u + i));
  return streams;
}

Bytes gzip(std::span<const unsigned char> plain, bool optionalHeader = false) {
  Bytes bytes{0x1f, 0x8b, 8, static_cast<unsigned char>(optionalHeader ? 0x1e : 0), 0, 0, 0, 0, 0, 255};
  if (optionalHeader) {
    // FEXTRA, FNAME, FCOMMENT and FHCRC in that order.
    bytes.insert(bytes.end(), {2, 0, 0xa1, 0xb2, 'f', 0, 'c', 0});
    appendLittle(bytes, mz_crc32(MZ_CRC32_INIT, bytes.data(), bytes.size()), 2);
  }
  mz_stream stream{};
  if (mz_deflateInit2(&stream, MZ_DEFAULT_COMPRESSION, MZ_DEFLATED,
                      -MZ_DEFAULT_WINDOW_BITS, 8, MZ_DEFAULT_STRATEGY) != MZ_OK)
    throw std::runtime_error("test could not initialize deflate");
  Bytes body(mz_deflateBound(&stream, static_cast<mz_ulong>(plain.size())));
  stream.next_in = plain.data();
  stream.avail_in = static_cast<unsigned>(plain.size());
  stream.next_out = body.data();
  stream.avail_out = static_cast<unsigned>(body.size());
  const auto status = mz_deflate(&stream, MZ_FINISH);
  const auto written = static_cast<size_t>(stream.total_out);
  mz_deflateEnd(&stream);
  if (status != MZ_STREAM_END) throw std::runtime_error("test could not create gzip member");
  bytes.insert(bytes.end(), body.begin(), body.begin() + static_cast<std::ptrdiff_t>(written));
  appendLittle(bytes, mz_crc32(MZ_CRC32_INIT, plain.data(), plain.size()), 4);
  appendLittle(bytes, plain.size(), 4);
  return bytes;
}

Bytes legacy(uint32_t version, const Streams& streams, uint32_t count = 2,
             uint8_t degree = 3, uint8_t flags = 0, bool optionalHeader = false) {
  auto bytes = makeHeader(version, count, degree, flags);
  for (const auto& stream : streams)
    bytes.insert(bytes.end(), stream.begin(), stream.end());
  return gzip(bytes, optionalHeader);
}

Bytes ngsp(const Streams& streams, uint32_t count = 2, uint8_t degree = 3) {
  auto bytes = makeHeader(4, count, degree);
  bytes[15] = static_cast<unsigned char>(degree == 0 ? 5 : 6);
  appendLittle(bytes, 32, 4);
  bytes.resize(32, 0);
  std::vector<Bytes> compressed;
  for (const auto& stream : streams) {
    if (stream.empty()) continue;
    Bytes frame(ZSTD_compressBound(stream.size()));
    const auto used = ZSTD_compress(frame.data(), frame.size(), stream.data(), stream.size(), 1);
    if (ZSTD_isError(used)) throw std::runtime_error("test could not create Zstd frame");
    frame.resize(used);
    appendLittle(bytes, frame.size(), 8);
    appendLittle(bytes, stream.size(), 8);
    compressed.push_back(std::move(frame));
  }
  for (const auto& frame : compressed)
    bytes.insert(bytes.end(), frame.begin(), frame.end());
  return bytes;
}

class SpzGaussianSplatTests : public testing::Test {
protected:
  void SetUp() override {
    const auto clock = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() / ("container-splat-" + std::to_string(clock) + ".spz");
  }

  void TearDown() override {
    std::error_code error;
    std::filesystem::remove(path, error);
  }

  void write(const Bytes& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    if (!output) throw std::runtime_error("could not write SPZ fixture");
  }

  GaussianSplatAsset load(const Bytes& bytes, uintmax_t budget = kInputBudget, std::stop_token stop = {}) {
    write(bytes);
    return loadGaussianSplatSpz(path, budget, stop);
  }

  void reject(const Bytes& bytes, std::string_view diagnostic, uintmax_t budget = kInputBudget) {
    try {
      (void)load(bytes, budget);
      ADD_FAILURE() << "Expected SPZ diagnostic containing " << diagnostic;
    } catch (const std::runtime_error& error) {
      EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
    }
  }

  std::filesystem::path path;
};

TEST_F(SpzGaussianSplatTests, DecodesAllNativeVersionsAndCompleteHarmonics) {
  for (uint32_t version : {2u, 3u, 4u}) {
    SCOPED_TRACE(version);
    const auto streams = makeStreams(version);
    const auto bytes = version == 4 ? ngsp(streams) : legacy(version, streams, 2, 3, 1, version == 2);
    const auto asset = load(bytes);
    ASSERT_EQ(asset.fields.size(), 1u);
    const auto& field = asset.fields.front();
    EXPECT_EQ(field.colorSpace, GaussianSplatColorSpace::Srgb);
    EXPECT_EQ(field.coefficientCount, 16u);
    ASSERT_EQ(field.splats.size(), 2u);
    ASSERT_EQ(field.coefficients.size(), 32u);
    const auto& point = field.splats[0];
    EXPECT_EQ(point.position, (glm::vec3{-1.5f, 0.25f, 2.0f}));
    EXPECT_EQ(field.splats[1].position, (glm::vec3{4.0f, -120.0f / 4096.0f, -11800.0f / 4096.0f}));
    EXPECT_NEAR(point.scale.x, std::exp(-2.0f), 1e-6f);
    EXPECT_NEAR(point.scale.y, std::exp(-1.0f), 1e-6f);
    EXPECT_NEAR(point.scale.z, std::exp(-0.5f), 1e-6f);
    EXPECT_NEAR(point.opacity, 120.0f / 255.0f, 1e-6f);
    EXPECT_FLOAT_EQ(field.splats[1].opacity, 1.0f);
    EXPECT_NEAR(glm::length(point.rotation), 1.0f, 1e-6f);
    if (version == 2) {
      EXPECT_NEAR(point.rotation.z, 181.0f / 255.0f, 1e-6f);
      EXPECT_NEAR(point.rotation.w, 0.704f, 0.002f);
      EXPECT_NEAR(field.splats[1].rotation.x, 1.0f, 2e-5f);
    } else {
      EXPECT_NEAR(point.rotation.x, 0.25046f, 1e-5f);
      EXPECT_NEAR(point.rotation.y, 0.89612f, 1e-5f);
      EXPECT_NEAR(point.rotation.z, -0.35978f, 1e-5f);
      EXPECT_NEAR(point.rotation.w, 0.06919f, 1e-5f);
      EXPECT_EQ(field.splats[1].rotation, (glm::quat{1, 0, 0, 0}));
    }
    EXPECT_NEAR(field.coefficients[0].x, (100.0f / 255.0f - 0.5f) / 0.15f, 1e-6f);
    EXPECT_NEAR(field.coefficients[0].z, (155.0f / 255.0f - 0.5f) / 0.15f, 1e-6f);
    EXPECT_EQ(field.coefficients[1], (glm::vec3{-32.0f / 128, -31.0f / 128, -30.0f / 128}));
    EXPECT_EQ(field.coefficients[15], (glm::vec3{10.0f / 128, 11.0f / 128, 12.0f / 128}));
    EXPECT_EQ(field.coefficients[17], (glm::vec3{13.0f / 128, 14.0f / 128, 15.0f / 128}));
    EXPECT_EQ(field.coefficients[31], (glm::vec3{55.0f / 128, 56.0f / 128, 57.0f / 128}));
    EXPECT_TRUE(field.bounds.valid);
    EXPECT_LT(field.bounds.min.x, point.position.x);
    EXPECT_GT(field.bounds.max.x, field.splats[1].position.x);
  }
}

TEST_F(SpzGaussianSplatTests, HandlesEverySupportedHarmonicLayout) {
  for (uint8_t degree : std::array<uint8_t, 3>{0, 1, 2}) {
    SCOPED_TRACE(degree);
    const auto asset = load(ngsp(makeStreams(4, degree), 2, degree));
    ASSERT_EQ(asset.fields.size(), 1u);
    EXPECT_EQ(asset.fields[0].coefficientCount, (degree + 1u) * (degree + 1u));
    EXPECT_EQ(asset.fields[0].coefficients.size(), 2u * (degree + 1u) * (degree + 1u));
  }
}

TEST_F(SpzGaussianSplatTests, StreamsLargeAttributesAcrossInputAndOutputChunks) {
  constexpr uint32_t count = 16000;
  Streams streams;
  streams[0].resize(9u * count);
  streams[1].assign(count, 200);
  streams[2].assign(3u * count, 130);
  streams[3].assign(3u * count, 160);
  streams[4].resize(4u * count);
  for (size_t i = 0; i < count; ++i)
    streams[4][4u * i + 3] = 0xc0;
  streams[5].resize(45u * count);
  uint32_t random = 786113u;
  for (auto& value : streams[5]) {
    random ^= random << 13u;
    random ^= random >> 17u;
    random ^= random << 5u;
    value = static_cast<unsigned char>(random);
  }
  for (const auto& [version, bytes] :
       {std::pair{3, legacy(3, streams, count)}, std::pair{4, ngsp(streams, count)}}) {
    ASSERT_GT(bytes.size(), 64u * 1024u);
    write(bytes);
    const auto start = std::chrono::steady_clock::now();
    const auto asset = loadGaussianSplatSpz(path, kInputBudget);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    const auto key = "spz_v" + std::to_string(version);
    RecordProperty(key + "_file_bytes", static_cast<int>(bytes.size()));
    RecordProperty(key + "_cpu_load_ms", std::to_string(elapsed.count()));
    ASSERT_EQ(asset.fields.size(), 1u);
    const auto& field = asset.fields.front();
    ASSERT_EQ(field.splats.size(), count);
    ASSERT_EQ(field.coefficients.size(), 16u * count);
    EXPECT_EQ(field.coefficients.back().z, (streams[5].back() - 128.0f) / 128.0f);
  }
}

TEST_F(SpzGaussianSplatTests, RejectsTruncationChecksumFailuresAndConcatenatedGzipMembers) {
  const auto good = legacy(3, makeStreams(3));
  auto bad = good;
  bad[bad.size() - 8] ^= 0x01;
  reject(bad, "checksum");
  bad = good;
  bad.erase(bad.begin() + 20, bad.begin() + 25);
  reject(bad, "gzip");
  bad = good;
  bad.insert(bad.end(), good.begin(), good.end());
  reject(bad, "multiple members");
  bad = good;
  bad.back() ^= 0x01;
  reject(bad, "length");
}

TEST_F(SpzGaussianSplatTests, RejectsMismatchedZstdStreamsAndInvalidDirectoryEntries) {
  const auto good = ngsp(makeStreams(4));
  auto bad = good;
  bad.pop_back();
  reject(bad, "directory");
  bad = good;
  bad[40] = 17;
  reject(bad, "attribute");
  bad = good;
  bad[15] = 7;
  reject(bad, "directory");
  bad = good;
  bad[32 + 6 * 16] = 0xff; // First Zstd frame's magic.
  reject(bad, "Zstd stream");
  auto streams = makeStreams(4);
  streams[2].pop_back();
  bad = ngsp(streams);
  bad[32 + 2 * 16 + 8] = 6; // Pretend the short stream has the full expected shape.
  reject(bad, "frame size");
}

TEST_F(SpzGaussianSplatTests, RejectsUnsupportedVariantsAndLimitsAllocationBeforeReadingData) {
  const auto streams = makeStreams(3);
  reject(legacy(1, streams), "version 1");
  reject(legacy(3, streams, 2, 4), "harmonic degree");
  reject(legacy(3, streams, 2, 3, 2), "vendor extensions");
  reject(legacy(3, streams, 0), "no splats");
  reject(legacy(3, streams, std::numeric_limits<uint32_t>::max()), "import budget");
  auto bad = ngsp(makeStreams(4));
  bad[14] = 0x02;
  reject(bad, "coordinate overrides");
  auto rotations = streams;
  rotations[4][0] = rotations[4][1] = rotations[4][2] = rotations[4][3] = 0xff;
  reject(legacy(3, rotations), "unit quaternion");
  const auto good = legacy(3, streams);
  reject(good, "input byte budget", good.size() - 1u);
  std::stop_source cancel;
  cancel.request_stop();
  EXPECT_THROW((void)load(good, kInputBudget, cancel.get_token()), util::ModelImportCancelled);
}

TEST_F(SpzGaussianSplatTests, AccountsForPackedAndDecodedBytesSeparatelyFromGpuPayload) {
  constexpr auto decoded = sizeof(GaussianSplatField) + 2 * (20 + sizeof(GaussianSplat) + sizeof(glm::vec3));
  constexpr auto gpu = 2 * gaussianSplatGpuBytesPerPoint(1);
  for (const auto& fixture : {legacy(3, makeStreams(3, 0), 2, 0), ngsp(makeStreams(4, 0), 2, 0)}) {
    write(fixture);
    EXPECT_THROW((void)loadGaussianSplatSpz(path, kInputBudget, {}, {}, gpu, 0), std::runtime_error);
    EXPECT_THROW((void)loadGaussianSplatSpz(path, kInputBudget, {}, {}, gpu, decoded - 1), std::runtime_error);
    EXPECT_THROW((void)loadGaussianSplatSpz(path, kInputBudget, {}, {}, gpu - 1, decoded), std::runtime_error);
    EXPECT_EQ(loadGaussianSplatSpz(path, kInputBudget, {}, {}, gpu, decoded).splatCount(), 2);
  }
}

TEST_F(SpzGaussianSplatTests, TrustedLargeClaimsStillRequireTheCorrectEncodedPayload) {
  // Deliberately keep the file tiny so a malformed 720 MB GPU payload can
  // exercise both profiles without allocating the advertised buffers.
  constexpr auto unlimited = std::numeric_limits<size_t>::max();
  reject(legacy(3, makeStreams(3, 0), 12'000'000, 0), "import budget");
  try {
    (void)loadGaussianSplatSpz(path, kInputBudget, {}, {}, unlimited, unlimited);
    FAIL() << "Expected the gzip length check";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string_view(error.what()).find("gzip length"), std::string_view::npos) << error.what();
  }
}

} // namespace
} // namespace container::scene
