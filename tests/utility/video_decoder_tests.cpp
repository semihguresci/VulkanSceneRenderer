#include "Container/media/VideoDecoder.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

namespace video = container::video;
using Json = nlohmann::json;

std::filesystem::path fixtureRoot() {
  const auto* path = std::getenv("CONTAINER_VIDEO_TEST_FIXTURES");
  return path && *path ? std::filesystem::u8path(path) : std::filesystem::path{};
}

Json fixtureManifest(const std::filesystem::path& directory) {
  std::ifstream input(directory / "manifest.json", std::ios::binary);
  if (!input) throw std::runtime_error("Run tests/validation/video_pts_fixtures.py to generate a PTS manifest.");
  return Json::parse(input);
}

void checkFrame(const video::VideoFrame& frame, const Json& expected, const Json& manifest) {
  ASSERT_EQ(frame.width, manifest.at("width").get<uint32_t>());
  ASSERT_EQ(frame.height, manifest.at("height").get<uint32_t>());
  ASSERT_EQ(frame.rgba.size(), static_cast<size_t>(frame.width) * frame.height * 4);
  EXPECT_EQ(frame.pts, expected.at("pts").get<int64_t>());
  const auto& duration = expected.at("duration");
  EXPECT_EQ(frame.durationPts, duration.is_null() ? std::optional<int64_t>{}
                                                 : std::optional{duration.get<int64_t>()});
  EXPECT_EQ(frame.pixelFormat, "yuv420p");
  EXPECT_EQ(frame.colorMatrix, "bt709");
  EXPECT_EQ(frame.colorRange, "tv");

  const auto instrumentPixel = [&](const Json& position) {
    const auto x = position.at("x").get<uint32_t>();
    const auto y = position.at("y").get<uint32_t>();
    return frame.rgba.data() + (static_cast<size_t>(y) * frame.width + x) * 4;
  };
  unsigned visibleId = 0, bit = 0;
  for (const auto& cell : manifest.at("counterCells")) {
    const auto* pixel = instrumentPixel(cell);
    if (int(pixel[0]) + int(pixel[1]) + int(pixel[2]) > 3 * 128)
      visibleId |= 1u << bit;
    ++bit;
    EXPECT_EQ(pixel[3], 255u);
  }
  EXPECT_EQ(visibleId, expected.at("frameId").get<unsigned>());
  for (const auto& color : manifest.at("palette")) {
    const auto* pixel = instrumentPixel(color);
    const auto target = color.at("rgb").get<std::array<int, 3>>();
    for (size_t channel = 0; channel < target.size(); ++channel) {
      EXPECT_NEAR(pixel[channel], target[channel], 10);
    }
    EXPECT_EQ(pixel[3], 255u);
  }
}

TEST(VideoDecoder, TimeBaseConvertsSignedPresentationTicks) {
  const video::TimeBase timeBase{1, 90000};
  EXPECT_DOUBLE_EQ(timeBase.seconds(90000), 1.0);
  EXPECT_DOUBLE_EQ(timeBase.seconds(-45000), -0.5);
  EXPECT_DOUBLE_EQ(timeBase.seconds(0), 0.0);
}

TEST(VideoDecoder, OptionalBackendReturnsAnExplicitFailureWhenDisabled) {
  if (video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is compiled in.";
  try {
    video::VideoDecoder decoder("unopened.mp4");
    ADD_FAILURE() << "The disabled backend reported an open stream.";
  } catch (const std::exception& error) {
    EXPECT_NE(std::string(error.what()).find("FFmpeg"), std::string::npos);
  }
}

TEST(VideoDecoder, PresentsAllReorderedFramesAndDrainsAtEndInBothContainers) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  for (const auto* container : {"mp4", "mkv", "rotated"}) {
    SCOPED_TRACE(container);
    const auto& clip = manifest.at("clips").at(container);
    video::VideoDecoder decoder(directory / clip.at("file").get<std::string>());
    const auto& description = decoder.description();
    EXPECT_EQ(description.codec, "h264");
    EXPECT_EQ(description.container, std::string_view(container) == "mkv" ? "matroska" : "mp4");
    EXPECT_EQ(description.width, manifest.at("width").get<uint32_t>());
    EXPECT_EQ(description.height, manifest.at("height").get<uint32_t>());
    EXPECT_EQ(description.timeBase.numerator, clip.at("timeBase").at("numerator").get<int32_t>());
    EXPECT_EQ(description.timeBase.denominator, clip.at("timeBase").at("denominator").get<int32_t>());
    EXPECT_EQ(description.startPts, std::optional{clip.at("startPts").get<int64_t>()});
    EXPECT_DOUBLE_EQ(description.rotationDegrees, clip.at("rotation").get<double>());
    EXPECT_EQ(description.pixelFormat, "yuv420p");
    EXPECT_EQ(description.colorRange, "tv");
    EXPECT_EQ(description.colorMatrix, "bt709");
    for (const auto& expected : clip.at("frames")) {
      const auto frame = decoder.next();
      ASSERT_TRUE(frame);
      EXPECT_DOUBLE_EQ(frame->rotationDegrees, description.rotationDegrees);
      checkFrame(*frame, expected, manifest);
    }
    EXPECT_FALSE(decoder.next());
    EXPECT_FALSE(decoder.next());
  }
}

TEST(VideoDecoder, SeeksToTheCoveringPtsAndPreservesTheFollowingFrame) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  for (const auto* container : {"mp4", "mkv"}) {
    SCOPED_TRACE(container);
    const auto& clip = manifest.at("clips").at(container);
    video::VideoDecoder decoder(directory / clip.at("file").get<std::string>());
    const auto& frames = clip.at("frames");
    const auto pts = [&](size_t index) { return frames.at(index).at("pts").get<int64_t>(); };
    const auto witness = [&](int64_t timestamp, size_t index) {
      SCOPED_TRACE(timestamp);
      const auto actual = decoder.seek(timestamp);
      ASSERT_TRUE(actual);
      checkFrame(*actual, frames.at(index), manifest);
      const auto following = decoder.next();
      if (index + 1 == frames.size()) {
        EXPECT_FALSE(following);
      } else {
        ASSERT_TRUE(following);
        checkFrame(*following, frames.at(index + 1), manifest);
      }
    };
    witness(pts(8) + 1, 8);
    witness(pts(2) - 1, 1);
    witness(pts(6), 6);
    witness(pts(3) + 19, 3);
    witness(-1000, 0);
    witness(pts(frames.size() - 1) + 1000, frames.size() - 1);
    witness(pts(4), 4);
  }
}

TEST(VideoDecoder, BadInputAndPreCancelledOperationsLeaveOtherReadersUsable) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  const auto& clip = manifest.at("clips").at("mp4");
  const auto validPath = directory / clip.at("file").get<std::string>();
  video::VideoDecoder unaffected(validPath);
  EXPECT_THROW(video::VideoDecoder(directory / "bad.mp4"), std::exception);
  EXPECT_THROW(video::VideoDecoder(directory / "charts/chart-000.png"), std::exception);
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_THROW(video::VideoDecoder(validPath, cancelled.get_token()), std::exception);
  EXPECT_THROW((void)unaffected.next(cancelled.get_token()), std::exception);
  EXPECT_THROW((void)unaffected.seek(600, cancelled.get_token()), std::exception);
  const auto frame = unaffected.next();
  ASSERT_TRUE(frame);
  checkFrame(*frame, clip.at("frames").front(), manifest);
}

} // namespace
