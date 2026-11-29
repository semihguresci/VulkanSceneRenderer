#include "Container/utility/PersistentPipelineCache.h"

#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/DerivedAssetCache.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <barrier>
#include <chrono>
#include <fstream>
#include <thread>

namespace {

using namespace container::util;
using Load = PipelineCacheLoadStatus;
using Publish = PipelineCachePublishStatus;
namespace fs = std::filesystem;

constexpr PipelineCacheCompatibility kDevice{
    .vendorId = 0x10de,
    .deviceId = 0x1e81,
    .driverVersion = 0x01234567,
    .uuid = {0x08, 0x60, 0x08, 0x37, 0xb7, 0xbe, 0xc4, 0x22,
             0xe8, 0x30, 0x51, 0x1f, 0x1a, 0x50, 0xdf, 0x1b}};

void writeUint32(std::vector<std::uint8_t>& bytes, size_t offset, std::uint32_t value) {
  for (unsigned i = 0; i < 4; ++i)
    bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
}

std::vector<std::uint8_t> fakeDriverData(std::uint8_t marker = 19) {
  std::vector<std::uint8_t> bytes(128, marker);
  writeUint32(bytes, 0, 32);
  writeUint32(bytes, 4, 1);
  writeUint32(bytes, 8, kDevice.vendorId);
  writeUint32(bytes, 12, kDevice.deviceId);
  std::ranges::copy(kDevice.uuid, bytes.begin() + 16);
  return bytes;
}

class PersistentPipelineCacheTest : public testing::Test {
protected:
  void SetUp() override {
    directory = fs::temp_directory_path() / ("container-pipeline-cache-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ASSERT_TRUE(fs::create_directory(directory));
    file = pipelineCacheFile(directory, kDevice);
  }

  void TearDown() override {
    std::error_code ignored;
    fs::remove_all(directory, ignored);
  }

  fs::path directory;
  fs::path file;
};

TEST_F(PersistentPipelineCacheTest, RoundTripsOnlyTheExactDriverPayload) {
  const auto cold = loadPipelineCache(file, kDevice);
  EXPECT_EQ(cold.status, Load::Missing);
  EXPECT_TRUE(cold.bytes.empty());

  const auto bytes = fakeDriverData(0xbc);
  EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, cold), Publish::Stored);
  const auto warm = loadPipelineCache(file, kDevice);
  EXPECT_EQ(warm.status, Load::Loaded);
  EXPECT_EQ(warm.bytes, bytes);
  EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, warm), Publish::Unchanged);

  auto other = kDevice;
  const auto expectIncompatible = [&] {
    EXPECT_NE(pipelineCacheFile(directory, other), file);
    const auto loaded = loadPipelineCache(file, other);
    EXPECT_EQ(loaded.status, Load::Incompatible);
    EXPECT_TRUE(loaded.bytes.empty());
  };
  other.vendorId ^= 1;
  expectIncompatible();
  other = kDevice;
  other.deviceId ^= 1;
  expectIncompatible();
  other = kDevice;
  other.driverVersion ^= 1;
  expectIncompatible();
  other = kDevice;
  other.uuid[15] ^= 1;
  expectIncompatible();
}

TEST_F(PersistentPipelineCacheTest, RejectsInvalidOrIncompatibleVulkanHeadersEvenWithValidEnvelope) {
  const auto identity = file.stem().string();
  const auto key = FingerprintContent(std::span(
      reinterpret_cast<const unsigned char*>(identity.data()), identity.size())).digest;

  const auto check = [&](std::vector<std::uint8_t> bytes, Load status) {
    EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, {}), Publish::Invalid);
    const std::string_view raw(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    ASSERT_NE(writeDerivedAssetCache(file, 1, key, raw), 0u);
    const auto result = loadPipelineCache(file, kDevice);
    EXPECT_EQ(result.status, status);
    EXPECT_TRUE(result.bytes.empty());
  };

  auto bytes = fakeDriverData();
  bytes.resize(31);
  check(bytes, Load::Invalid);
  bytes = fakeDriverData();
  writeUint32(bytes, 0, 64);
  check(bytes, Load::Invalid);

  for (size_t offset : {4, 8, 12, 31}) {
    bytes = fakeDriverData();
    bytes[offset] ^= 2;
    check(bytes, Load::Incompatible);
  }

  const auto valid = fakeDriverData();
  const std::string_view raw(reinterpret_cast<const char*>(valid.data()), valid.size());
  ASSERT_NE(writeDerivedAssetCache(file, 2, key, raw), 0u);
  EXPECT_EQ(loadPipelineCache(file, kDevice).status, Load::Invalid);
}

TEST_F(PersistentPipelineCacheTest, DetectsCorruptionAndInterruptionThenRepairsTheEntry) {
  const auto bytes = fakeDriverData(0x13);
  auto temporary = file;
  temporary += ".tmp-interrupted";
  std::ofstream(temporary, std::ios::binary) << "partial data";
  EXPECT_EQ(loadPipelineCache(file, kDevice).status, Load::Missing);

  ASSERT_EQ(publishPipelineCache(file, kDevice, bytes, {}), Publish::Stored);
  {
    std::fstream damaged(file, std::ios::binary | std::ios::in | std::ios::out);
    ASSERT_TRUE(damaged);
    damaged.seekp(-1, std::ios::end);
    damaged.put('\xff');
  }
  const auto invalid = loadPipelineCache(file, kDevice);
  ASSERT_EQ(invalid.status, Load::Invalid);
  EXPECT_TRUE(invalid.bytes.empty());
  ASSERT_EQ(publishPipelineCache(file, kDevice, bytes, invalid), Publish::Stored);
  EXPECT_EQ(loadPipelineCache(file, kDevice).bytes, bytes);

  fs::resize_file(file, fs::file_size(file) - 1);
  EXPECT_EQ(loadPipelineCache(file, kDevice).status, Load::Invalid);
  EXPECT_TRUE(fs::is_regular_file(temporary));
}

TEST_F(PersistentPipelineCacheTest, RejectsOversizedPayloadsBeforeLoadOrPublication) {
  const auto bytes = fakeDriverData();
  ASSERT_EQ(publishPipelineCache(file, kDevice, bytes, {}), Publish::Stored);
  auto tooLarge = bytes;
  tooLarge.resize(kMaximumPipelineCacheBytes + 1, 0x71);
  EXPECT_EQ(publishPipelineCache(file, kDevice, tooLarge, {}), Publish::Invalid);
  EXPECT_EQ(loadPipelineCache(file, kDevice).bytes, bytes);

  fs::resize_file(file, fs::file_size(file) + kMaximumPipelineCacheBytes);
  const auto oversized = loadPipelineCache(file, kDevice);
  ASSERT_EQ(oversized.status, Load::Oversized);
  EXPECT_TRUE(oversized.bytes.empty());
  EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, oversized), Publish::Stored);
}

TEST_F(PersistentPipelineCacheTest, ReplacesTheObservedSnapshotButPreservesANewerPublication) {
  const auto initialBytes = fakeDriverData(0x73);
  const auto approvedBytes = fakeDriverData(0xbc);
  ASSERT_EQ(publishPipelineCache(file, kDevice, initialBytes, {}), Publish::Stored);
  const auto previous = loadPipelineCache(file, kDevice);
  ASSERT_EQ(previous.bytes, initialBytes);
  // A successful retry can repair the very cache this launch supplied to
  // the driver, even when the driver rejected it before the retry.
  EXPECT_EQ(publishPipelineCache(file, kDevice, approvedBytes, previous), Publish::Stored);
  EXPECT_EQ(publishPipelineCache(file, kDevice, fakeDriverData(0xc0), previous), Publish::Preserved);
  EXPECT_EQ(loadPipelineCache(file, kDevice).bytes, approvedBytes);
}

TEST_F(PersistentPipelineCacheTest, ConcurrentWritersCanLeaveOnlyOneCompleteColdEntry) {
  const auto cold = loadPipelineCache(file, kDevice);
  const std::array candidates{fakeDriverData(0x81), fakeDriverData(0x91)};
  std::array<Publish, 2> results{};
  std::barrier ready(2);
  const auto publish = [&](size_t index) {
    ready.arrive_and_wait();
    results[index] = publishPipelineCache(file, kDevice, candidates[index], cold);
  };
  std::jthread first(publish, 0);
  std::jthread second(publish, 1);
  first.join();
  second.join();
  const auto winner = std::ranges::find(results, Publish::Stored);
  ASSERT_NE(winner, results.end());
  ASSERT_EQ(std::ranges::count(results, Publish::Stored), 1);
  const auto winnerIndex = static_cast<size_t>(winner - results.begin());
  const auto rejected = results[1 - winnerIndex];
  EXPECT_TRUE(rejected == Publish::Preserved || rejected == Publish::Unavailable);
  EXPECT_EQ(loadPipelineCache(file, kDevice).bytes, candidates[winnerIndex]);
}

TEST_F(PersistentPipelineCacheTest, ResetLeavesMissingEntryAndFencesAnOlderLoadedSnapshot) {
  EXPECT_TRUE(resetPipelineCache(file));
  const auto bytes = fakeDriverData();
  ASSERT_EQ(publishPipelineCache(file, kDevice, bytes, {}), Publish::Stored);
  const auto beforeReset = loadPipelineCache(file, kDevice);
  ASSERT_EQ(beforeReset.status, Load::Loaded);
  ASSERT_TRUE(resetPipelineCache(file));
  EXPECT_EQ(loadPipelineCache(file, kDevice).status, Load::Missing);
  EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, beforeReset), Publish::Preserved);
  EXPECT_EQ(publishPipelineCache(file, kDevice, bytes, loadPipelineCache(file, kDevice)), Publish::Stored);
}

} // namespace
