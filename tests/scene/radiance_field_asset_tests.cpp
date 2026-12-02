#include "Container/scene/RadianceFieldAsset.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace container::scene {
namespace {

using Byte = unsigned char;
using Bytes = std::vector<Byte>;
using Point = std::array<double, 3>;

constexpr size_t kPayload = 248;
constexpr size_t kDigest = 216;
constexpr std::array<double, 16> kSourceFromTraining{
    0, 0, -2, 0, 0, 2, 0, 0, 2, 0, 0, 0, 500003.125, 6.25, 5712291.75, 1};

template <typename T>
void Store(Bytes& bytes, size_t offset, T value) {
  using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
  const auto bits = std::bit_cast<Bits>(value);
  for (size_t byte = 0; byte < sizeof(T); ++byte)
    bytes[offset + byte] = static_cast<Byte>(bits >> (8 * byte));
}

void SetChecksum(Bytes& package) {
  const auto digest = util::FingerprintContent(std::span(package).subspan(kPayload)).digest;
  const auto nibble = [](char hex) { return hex <= '9' ? hex - '0' : hex - 'a' + 10; };
  for (size_t byte = 0; byte < 32; ++byte) {
    package[kDigest + byte] = static_cast<Byte>(nibble(digest[2 * byte]) * 16 + nibble(digest[2 * byte + 1]));
  }
}

[[nodiscard]] Bytes Package(uint32_t degree = 0, float sigma = 2.f) {
  const uint32_t stride = 1 + 3 * (degree + 1) * (degree + 1);
  Bytes package(kPayload + 8 * stride * sizeof(float), 0);
  constexpr std::string_view magic = "VSRNERF";
  for (size_t i = 0; i < magic.size(); ++i) package[i] = static_cast<Byte>(magic[i]);
  Store(package, 8, 1u);
  for (size_t axis = 0; axis < 3; ++axis) {
    Store(package, 16 + 4 * axis, 2u);
    Store(package, 64 + 8 * axis, 1.0);
  }
  Store(package, 28, degree);
  Store(package, 32, static_cast<uint64_t>(package.size() - kPayload));
  for (size_t i = 0; i < kSourceFromTraining.size(); ++i)
    Store(package, 88 + 8 * i, kSourceFromTraining[i]);
  for (size_t vertex = 0; vertex < 8; ++vertex) {
    const auto offset = kPayload + vertex * stride * sizeof(float);
    Store(package, offset, sigma);
    Store(package, offset + 4, 0.25f);
    Store(package, offset + 8, 0.5f);
    Store(package, offset + 12, 1.5f);
  }
  SetChecksum(package);
  return package;
}

class RadianceFieldAssetTest : public testing::Test {
protected:
  void SetUp() override {
    static std::atomic_uint64_t serial{};
    path_ = std::filesystem::temp_directory_path() /
        ("container-radiance-field-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         "-" + std::to_string(++serial) + ".vsrnerf");
  }

  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  void write(const Bytes& package) const {
    std::ofstream file(path_, std::ios::binary);
    ASSERT_TRUE(file.write(reinterpret_cast<const char*>(package.data()),
        static_cast<std::streamsize>(package.size())));
  }

  void expectInvalid(const Bytes& package, std::string_view diagnostic) const {
    write(package);
    try {
      (void)loadRadianceFieldAsset(path_);
      ADD_FAILURE() << "Malformed package accepted";
    } catch (const std::invalid_argument& error) {
      EXPECT_NE(std::string_view(error.what()).find(diagnostic), std::string_view::npos) << error.what();
    }
  }

  std::filesystem::path path_;
};

TEST_F(RadianceFieldAssetTest, DecodesPlacementAndFingerprintsThePublishedBytes) {
  const auto bytes = Package();
  write(bytes);
  const auto field = loadRadianceFieldAsset(path_);
  EXPECT_EQ(field.dimensions, (std::array<uint32_t, 3>{2, 2, 2}));
  EXPECT_EQ(field.shDegree, 0u);
  EXPECT_EQ(field.sampleStride(), 4u);
  EXPECT_EQ(field.trainingBoundsMin, Point{});
  EXPECT_EQ(field.trainingBoundsMax, (Point{1.0, 1.0, 1.0}));
  EXPECT_EQ(field.sourceFromTraining, kSourceFromTraining);
  EXPECT_EQ(field.sourceFingerprint, util::FingerprintContent(bytes));
  const auto sample = sampleRadianceField(field, {0.5, 0.5, 0.5}, {0, 0, 2});
  EXPECT_DOUBLE_EQ(sample.sigma, 2.0);
  EXPECT_EQ(sample.radiance, (Point{0.25, 0.5, 1.5}));
  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)loadRadianceFieldAsset(path_, stop.get_token()), util::ModelImportCancelled);
}

TEST_F(RadianceFieldAssetTest, InterpolatesDensityAndEvaluatesSignedDirectionalCoefficients) {
  auto bytes = Package(2);
  constexpr size_t stride = 28;
  for (size_t vertex = 0; vertex < 8; ++vertex) {
    const auto offset = kPayload + vertex * stride * sizeof(float);
    Store(bytes, offset, static_cast<float>(vertex));
    Store(bytes, offset + (1 + 3 * 2) * sizeof(float), 0.5f);
    Store(bytes, offset + (1 + 3 * 6 + 1) * sizeof(float), -0.5f);
  }
  SetChecksum(bytes);
  write(bytes);
  const auto field = loadRadianceFieldAsset(path_);
  const Point query{0.25, 0.5, 0.75};
  const auto forward = sampleRadianceField(field, query, {0.0, 0.0, 3.0});
  const auto backward = sampleRadianceField(field, query, {0.0, 0.0, -1.0});
  EXPECT_DOUBLE_EQ(forward.sigma, 4.25);
  EXPECT_DOUBLE_EQ(backward.sigma, forward.sigma);
  EXPECT_NEAR(forward.radiance[0], 0.25 + 0.5 * 0.4886025119, 1e-12);
  EXPECT_NEAR(backward.radiance[0], 0.25 - 0.5 * 0.4886025119, 1e-12);
  EXPECT_NEAR(forward.radiance[1], 0.5 - 0.3153915653, 1e-12);
  EXPECT_DOUBLE_EQ(sampleRadianceField(field, {1, 1, 1}, {1, 0, 0}).sigma, 7.0);
  const auto outside = sampleRadianceField(field, {0.5, -0.01, 0.5}, {1, 0, 0});
  EXPECT_DOUBLE_EQ(outside.sigma, 0.0);
  EXPECT_EQ(outside.radiance, Point{});
}

TEST_F(RadianceFieldAssetTest, IntegratesKnownOpacityAndClipsAtOpaqueDepth) {
  write(Package());
  const auto field = loadRadianceFieldAsset(path_);
  const Point origin{-2.0, 0.5, 0.5};
  const Point direction{2.0, 0.0, 0.0};
  const auto integrated = marchRadianceField(field, origin, direction, 32);
  const double opacity = -std::expm1(-2.0);
  EXPECT_NEAR(integrated.opacity, opacity, 1e-12);
  EXPECT_NEAR(integrated.premultipliedRadiance[0], opacity * 0.25, 1e-12);
  EXPECT_NEAR(integrated.premultipliedRadiance[2], opacity * 1.5, 1e-12);
  const auto clipped = marchRadianceField(field, origin, direction, 32, 2.25);
  EXPECT_NEAR(clipped.opacity, -std::expm1(-0.5), 1e-12);
  EXPECT_DOUBLE_EQ(marchRadianceField(field, origin, direction, 32, 1.99).opacity, 0.0);
  EXPECT_DOUBLE_EQ(marchRadianceField(field, {-2.0, 2.0, 0.5}, direction).opacity, 0.0);
  EXPECT_NEAR(marchRadianceField(field, {0.5, 0.5, 0.5}, direction).opacity, -std::expm1(-1.0), 1e-12);

  write(Package(0, 0.0f));
  const auto empty = marchRadianceField(loadRadianceFieldAsset(path_), origin, direction);
  EXPECT_DOUBLE_EQ(empty.opacity, 0.0);
  EXPECT_EQ(empty.premultipliedRadiance, Point{});
}

TEST_F(RadianceFieldAssetTest, RejectsIncompatibleAndCorruptedPackages) {
  const auto valid = Package();
  auto invalid = valid;
  invalid[0] = 0;
  expectInvalid(invalid, "signature");
  invalid = valid;
  Store(invalid, 8, 2u);
  expectInvalid(invalid, "version");
  invalid = valid;
  Store(invalid, 12, 1u);
  expectInvalid(invalid, "flags");
  invalid = valid;
  Store(invalid, 16, 193u);
  expectInvalid(invalid, "dimensions");
  invalid = valid;
  Store(invalid, 28, 3u);
  expectInvalid(invalid, "harmonic degrees");
  invalid = valid;
  for (size_t axis = 0; axis < 3; ++axis) Store(invalid, 16 + 4 * axis, 192u);
  expectInvalid(invalid, "64 MiB payload limit");
  invalid = valid;
  Store(invalid, 32, std::numeric_limits<uint64_t>::max());
  expectInvalid(invalid, "payload size");
  invalid = valid;
  invalid.pop_back();
  expectInvalid(invalid, "truncated");
  invalid = valid;
  invalid.push_back(0);
  expectInvalid(invalid, "unexpected data");
  invalid = valid;
  invalid.back() ^= 1u;
  expectInvalid(invalid, "checksum");
}

TEST_F(RadianceFieldAssetTest, RejectsInvalidTrainingGeometryAndSampleValues) {
  const auto valid = Package();
  auto invalid = valid;
  Store(invalid, 64, 0.0);
  expectInvalid(invalid, "bounds");
  invalid = valid;
  Store(invalid, 40, std::numeric_limits<double>::quiet_NaN());
  expectInvalid(invalid, "bounds");
  invalid = valid;
  Store(invalid, 88 + 11 * 8, 0.1);
  expectInvalid(invalid, "affine");
  invalid = valid;
  Store(invalid, 88 + 5 * 8, 3.0);
  expectInvalid(invalid, "uniform scale");
  invalid = valid;
  Store(invalid, 88 + 5 * 8, -2.0);
  expectInvalid(invalid, "handedness");
  invalid = valid;
  Store(invalid, kPayload, -0.01f);
  SetChecksum(invalid);
  expectInvalid(invalid, "nonnegative");
  invalid = valid;
  Store(invalid, kPayload + 4, std::numeric_limits<float>::infinity());
  SetChecksum(invalid);
  expectInvalid(invalid, "finite");
  for (const auto invalidColor : {-1.0f, 4097.0f}) {
    invalid = valid;
    Store(invalid, kPayload + 8, invalidColor);
    SetChecksum(invalid);
    expectInvalid(invalid, "coefficient");
  }
}

} // namespace
} // namespace container::scene
