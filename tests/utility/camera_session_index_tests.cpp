#include "Container/media/CameraSessionReader.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::size_t kReceiptBytes = 512 * 1024;
constexpr auto kTrustedMetadata = "CONTAINER_TRUSTED_METADATA";

int setMetadataTrust(const char* value) {
#ifdef _WIN32
  return _putenv_s(kTrustedMetadata, value ? value : "");
#else
  return value ? setenv(kTrustedMetadata, value, 1) : unsetenv(kTrustedMetadata);
#endif
}

void writeFile(const fs::path& path, std::string bytes, std::size_t paddedSize = 0) {
  if (paddedSize) {
    ASSERT_LE(bytes.size(), paddedSize);
    bytes.resize(paddedSize, ' ');
  }
  std::ofstream file(path, std::ios::binary);
  file.exceptions(std::ios::badbit | std::ios::failbit);
  file << bytes;
  file.close();
}

class CameraSessionIndexTest : public testing::Test {
 protected:
  void SetUp() override {
    if (const auto* value = std::getenv(kTrustedMetadata)) previousTrust = value;
    ASSERT_EQ(setMetadataTrust(nullptr), 0);
    const auto serial = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto directory = fs::temp_directory_path() / ("camera-index-" + std::to_string(serial));
    ASSERT_TRUE(fs::create_directory(directory));
    root = directory;
    writeSession(1);
  }

  void TearDown() override {
    EXPECT_EQ(setMetadataTrust(previousTrust ? previousTrust->c_str() : nullptr), 0);
    if (!root.empty()) fs::remove_all(root);
  }

  void writeSession(int tracks, std::size_t paddedSize = 0) const {
    Json session = {{"schema", "container.camera-session"}, {"version", 1}, {"state", "complete"},
                    {"startedUnixNs", 0}, {"telemetry", Json::array()},
                    {"limits", {{"maxBytes", 1024}, {"segmentBytes", 16}, {"maxFramesPerSegment", 1},
                                {"maxSegments", 64}, {"segmentMs", 1000}, {"maxBufferedBytes", 1024}}}};
    for (int i = 0; i < tracks; ++i) {
      const auto name = std::format("track-{:03}", i);
      fs::create_directory(root / name);
      session["tracks"].push_back({{"robotId", "robot"}, {"cameraId", name}, {"directory", name},
                                   {"source", "ros2"}, {"mode", "reencode"},
                                   {"clock", {{"domain", "unmapped"}, {"provenance", "unmapped"},
                                              {"sourceAnchorNs", nullptr}, {"sessionAnchorNs", nullptr}}}});
    }
    writeFile(root / "session.json", session.dump(), paddedSize);
  }

  static void writeSegment(const fs::path& track, int ordinal, std::size_t paddedSize = 0) {
    const auto stem = std::format("segment-{:06}", ordinal);
    // The catalog checks media size without opening a decoder.
    writeFile(track / (stem + ".mkv"), "x");
    const Json frame = {{"frameId", ordinal}, {"sourcePts", nullptr}, {"sourceTimeBase", nullptr},
                        {"sourceSequence", nullptr}, {"sourceSession", nullptr}, {"adapterReceiveUnixNs", nullptr},
                        {"hostReceiveUnixNs", ordinal}, {"hostRelativeNs", ordinal}, {"acquisition", nullptr},
                        {"sessionNs", nullptr}, {"sessionEndNs", nullptr}, {"outputPts", 0}, {"outputDurationPts", 1}};
    const Json receipt = {{"schema", "container.camera-segment"}, {"version", 1}, {"ordinal", ordinal},
                          {"generation", 1}, {"codec", "ffv1"}, {"media", stem + ".mkv"}, {"mediaBytes", 1},
                          {"closure", "checkpoint"}, {"width", 2}, {"height", 2}, {"calibrationId", nullptr},
                          {"calibration", nullptr}, {"timeBase", {{"numerator", 1}, {"denominator", 25}}},
                          {"frameCount", 1}, {"frames", Json::array({frame})}, {"gapBefore", nullptr},
                          {"gaps", Json::array()}, {"clockDiscontinuities", Json::array()}};
    writeFile(track / (stem + ".json"), receipt.dump(), paddedSize);
  }

  void expectRejected(std::string_view filename, std::string_view reason) const {
    try {
      const CameraSessionReader reader(root);
      FAIL() << "Accepted invalid " << filename;
    } catch (const std::invalid_argument& error) {
      const std::string_view message(error.what());
      EXPECT_TRUE(message.starts_with("Camera session:")) << message;
      EXPECT_TRUE(message.contains(filename)) << message;
      EXPECT_TRUE(message.contains(reason)) << message;
    }
  }

  fs::path root;
  std::optional<std::string> previousTrust;
};

TEST_F(CameraSessionIndexTest, RejectsNestedDuplicateAndMalformedInputAtTheAffectedFile) {
  const auto track = root / "track-000";
  writeFile(track / "segment-000001.json", R"({"frames":[{"frameId":1},{"frameId":2,"frame\u0049d":3}]})");
  expectRejected("segment-000001.json", "duplicate");
  writeSegment(track, 1);
  writeFile(track / "track.status.json", std::string("{}") + '\0' + "ignored");
  expectRejected("track.status.json", "NUL");
  writeFile(root / "session.json", "{\"state\":\"\xff\"}");
  expectRejected("session.json", "malformed");
}

TEST_F(CameraSessionIndexTest, ReceiptLimitIncludesExactly512KiB) {
  const auto track = root / "track-000";
  writeSegment(track, 1, kReceiptBytes);
  const CameraSessionReader reader(root);
  ASSERT_EQ(reader.tracks().size(), 1u);
  EXPECT_EQ(reader.tracks()[0].mediaEndNs, 40'000'000);
  EXPECT_EQ(reader.committedFiles().size(), 2u);
  writeSegment(track, 1, kReceiptBytes + 1);
  expectRejected("segment-000001.json", "512 KiB");
  ASSERT_EQ(setMetadataTrust("1"), 0);
  EXPECT_EQ(CameraSessionReader(root).committedFiles().size(), 2u);
  writeFile(track / "segment-000001.json", R"({"frames":[{"frameId":1,"frameId":2}]})", kReceiptBytes + 1);
  expectRejected("segment-000001.json", "duplicate");
}

TEST_F(CameraSessionIndexTest, AggregateIncludesManifestAndStatusFilesAcrossTracks) {
  // 63 full receipts plus 128 KiB manifest and 128 + 256 KiB status files = 32 MiB.
  writeSession(2, kReceiptBytes / 4);
  const auto first = root / "track-000";
  const auto second = root / "track-001";
  for (int i = 1; i <= 31; ++i) writeSegment(first, i, kReceiptBytes);
  for (int i = 1; i <= 32; ++i) writeSegment(second, i, kReceiptBytes);
  writeFile(first / "track.status.json", "{}", kReceiptBytes / 4);
  writeFile(second / "track.status.json", "{}", kReceiptBytes / 2);
  EXPECT_EQ(CameraSessionReader(root).committedFiles().size(), 126u);
  writeFile(second / "track.status.json", "{}", kReceiptBytes / 2 + 1);
  expectRejected("track.status.json", "32 MiB");
  ASSERT_EQ(setMetadataTrust("1"), 0);
  EXPECT_EQ(CameraSessionReader(root).committedFiles().size(), 126u);
  writeFile(second / "track.status.json", "{\"state\":\"\xff\"}", kReceiptBytes / 2 + 1);
  expectRejected("track.status.json", "malformed");
}

TEST_F(CameraSessionIndexTest, EventLimitCountsKeysAndContainerBoundariesPerDocument) {
  // Object start/end, one key and array start/end add five events.
  const auto status = root / "track-000/track.status.json";
  std::string values = R"({"samples":[0)";
  for (int i = 1; i < 199'995; ++i) values += ",0";
  writeFile(status, values + "]}");
  EXPECT_TRUE(CameraSessionReader(root).finalized());
  writeFile(status, values + ",0]}");
  expectRejected("track.status.json", "entry");
}

TEST_F(CameraSessionIndexTest, NestingLimitIncludesDepth24) {
  const auto status = root / "track-000/track.status.json";
  const auto nested = [](std::size_t count) {
    return std::string(R"({"value":)") + std::string(count, '[') + '0' + std::string(count, ']') + '}';
  };
  writeFile(status, nested(23));
  EXPECT_TRUE(CameraSessionReader(root).finalized());
  writeFile(status, nested(24));
  expectRejected("track.status.json", "nesting");
}

} // namespace
} // namespace container::video
