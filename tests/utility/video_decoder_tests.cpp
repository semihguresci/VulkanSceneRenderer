#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoPlayback.h"
#include "../../src/media/H264ParameterSets.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace video = container::video;
using Json = nlohmann::json;

using container::video::detail::H264ParameterSets;

// Only the ID fields and their prefixes belong to these parser fixtures.
std::vector<uint8_t> annexBPrefix(std::initializer_list<uint8_t> header,
                                 std::initializer_list<unsigned> fields) {
  std::vector<uint8_t> bytes{0, 0, 0, 1};
  bytes.insert(bytes.end(), header);
  unsigned bitOffset = 0;
  const auto appendBit = [&](unsigned bit) {
    if (bitOffset == 0) bytes.push_back(0);
    bytes.back() |= static_cast<uint8_t>((bit & 1u) << (7 - bitOffset));
    bitOffset = (bitOffset + 1) % 8;
  };
  for (const unsigned field : fields) {
    const unsigned code = field + 1;
    const unsigned width = std::bit_width(code);
    for (unsigned index = 1; index < width; ++index) appendBit(0);
    for (unsigned index = width; index != 0; --index) appendBit(code >> (index - 1));
  }
  appendBit(1); // rbsp_stop_one_bit
  return bytes;
}

std::vector<uint8_t> h264SequenceHeader(unsigned id, uint8_t level = 31) {
  return annexBPrefix({0x67, 100, 0, level}, {id});
}

std::vector<uint8_t> h264PictureHeader(unsigned ppsId, unsigned spsId) {
  return annexBPrefix({0x68}, {ppsId, spsId});
}

std::vector<uint8_t> h264Picture(unsigned ppsId, bool idr = true) {
  const uint8_t nalHeader = idr ? 0x65 : 0x41;
  return annexBPrefix({nalHeader}, {0, 2, ppsId});
}

TEST(H264ParameterSets, RedefinedSpsDoesNotChangeEarlierPpsBinding) {
  H264ParameterSets sets;
  const auto firstSps = h264SequenceHeader(2, 31);
  const auto secondSps = h264SequenceHeader(2, 40);
  const auto pps = h264PictureHeader(4, 2);
  sets.ingest(firstSps);
  sets.ingest(pps);
  const auto first = sets.ingestAccessUnit(h264Picture(4));
  ASSERT_TRUE(first.picture && first.idr && first.active);
  EXPECT_EQ(*first.active->sps, (std::vector<uint8_t>{firstSps.begin() + 4, firstSps.end()}));

  sets.ingest(secondSps);
  const auto retained = sets.ingestAccessUnit(h264Picture(4, false));
  ASSERT_TRUE(retained.picture && !retained.idr && retained.active);
  EXPECT_EQ(retained.active->sps, first.active->sps);
  EXPECT_EQ(retained.active->pps, first.active->pps);

  H264ParameterSets seeded;
  seeded.ingest(*sets.decoderSeed());
  const auto seededPicture = seeded.ingestAccessUnit(h264Picture(4));
  ASSERT_TRUE(seededPicture.active);
  EXPECT_EQ(*seededPicture.active->sps, *first.active->sps);
  seeded.ingest(pps);
  const auto seededRefresh = seeded.ingestAccessUnit(h264Picture(4));
  ASSERT_TRUE(seededRefresh.active);
  EXPECT_EQ(*seededRefresh.active->sps, (std::vector<uint8_t>{secondSps.begin() + 4, secondSps.end()}));

  sets.ingest(pps);
  const auto refreshed = sets.ingestAccessUnit(h264Picture(4));
  ASSERT_TRUE(refreshed.active);
  EXPECT_EQ(*refreshed.active->sps, (std::vector<uint8_t>{secondSps.begin() + 4, secondSps.end()}));
  EXPECT_EQ(*refreshed.active->pps, *first.active->pps);
  EXPECT_EQ(*first.active->sps, (std::vector<uint8_t>{firstSps.begin() + 4, firstSps.end()}));
}

TEST(H264ParameterSets, PublishedSeedRemainsImmutableAfterParameterUpdate) {
  H264ParameterSets sets;
  const auto pps = h264PictureHeader(7, 3);
  sets.ingest(h264SequenceHeader(3));
  sets.ingest(pps);
  const auto previous = sets.decoderSeed();
  ASSERT_TRUE(previous && !previous->empty());
  const auto savedBytes = *previous;
  EXPECT_EQ(sets.decoderSeed(), previous);

  sets.ingest(h264SequenceHeader(3, 40));
  sets.ingest(pps);
  const auto current = sets.decoderSeed();
  ASSERT_TRUE(current && !current->empty());
  EXPECT_NE(*current, savedBytes);
  EXPECT_EQ(*previous, savedBytes);
  sets.ingest(pps);
  EXPECT_EQ(sets.decoderSeed(), current);
}

TEST(H264ParameterSets, OversizedSpsClearsOnlyItsDependentPps) {
  H264ParameterSets sets;
  const auto affectedPps = h264PictureHeader(4, 2);
  sets.ingest(h264SequenceHeader(2));
  sets.ingest(affectedPps);
  sets.ingest(h264PictureHeader(5, 2));
  sets.ingest(h264SequenceHeader(3));
  sets.ingest(h264PictureHeader(6, 3));
  ASSERT_TRUE(sets.ingestAccessUnit(h264Picture(4)).active);
  ASSERT_TRUE(sets.ingestAccessUnit(h264Picture(5)).active);
  const auto unaffected = sets.ingestAccessUnit(h264Picture(6));
  ASSERT_TRUE(unaffected.active);
  const auto previousSeed = sets.decoderSeed();
  const auto savedBytes = *previousSeed;

  auto oversized = h264SequenceHeader(2, 40);
  oversized.resize(4 + 4097, 0xff); // Four-byte start code followed by a 4097-byte NAL.
  sets.ingest(oversized);
  EXPECT_FALSE(sets.ingestAccessUnit(h264Picture(4)).active);
  EXPECT_FALSE(sets.ingestAccessUnit(h264Picture(5)).active);
  const auto remaining = sets.ingestAccessUnit(h264Picture(6));
  ASSERT_TRUE(remaining.active);
  EXPECT_EQ(remaining.active->sps, unaffected.active->sps);
  EXPECT_EQ(remaining.active->pps, unaffected.active->pps);
  EXPECT_NE(*sets.decoderSeed(), savedBytes);
  EXPECT_EQ(*previousSeed, savedBytes);

  const auto replacement = h264SequenceHeader(2, 42);
  sets.ingest(replacement);
  EXPECT_FALSE(sets.ingestAccessUnit(h264Picture(4)).active);
  sets.ingest(affectedPps);
  const auto rebound = sets.ingestAccessUnit(h264Picture(4));
  ASSERT_TRUE(rebound.active);
  EXPECT_EQ(*rebound.active->sps, (std::vector<uint8_t>{replacement.begin() + 4, replacement.end()}));
}

TEST(H264ParameterSets, HeaderlessIdrResolvesPreviouslySeenIdsAtBothLimits) {
  H264ParameterSets sets;
  sets.ingest(h264SequenceHeader(0));
  sets.ingest(h264PictureHeader(0, 0));
  const auto low = sets.ingestAccessUnit(h264Picture(0));
  ASSERT_TRUE(low.active);

  sets.ingest(h264SequenceHeader(31, 40));
  sets.ingest(h264PictureHeader(255, 31));
  const auto high = sets.ingestAccessUnit(h264Picture(255));
  ASSERT_TRUE(high.picture && high.idr && high.active);
  EXPECT_NE(*high.active->sps, *low.active->sps);
  EXPECT_NE(*high.active->pps, *low.active->pps);

  const auto returned = sets.ingestAccessUnit(h264Picture(0));
  ASSERT_TRUE(returned.picture && returned.idr && returned.active);
  EXPECT_EQ(returned.active->sps, low.active->sps);
  EXPECT_EQ(returned.active->pps, low.active->pps);
  EXPECT_FALSE(sets.ingestAccessUnit(h264Picture(1)).active);
  EXPECT_FALSE(sets.ingestAccessUnit(h264Picture(256)).active);
}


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

TEST(VideoPlayback, SpeedChangesPreserveElapsedPresentationTime) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  const auto& clip = manifest.at("clips").at("mp4");
  const auto& frames = clip.at("frames");
  const auto pts = [&](size_t index) { return frames.at(index).at("pts").get<int64_t>(); };
  constexpr size_t beforeGap = 5, afterGap = 6;
  const auto lastIndex = frames.size() - 1;
  using Clock = std::chrono::steady_clock;
  using Status = video::PlaybackStatus;
  using namespace std::chrono_literals;
  const auto seconds = [](Clock::duration elapsed) { return std::chrono::duration<double>(elapsed).count(); };
  video::VideoPlayback player;
  const auto waitFor = [&](auto ready) {
    const auto deadline = Clock::now() + 3s;
    auto state = player.snapshot();
    while (!ready(state) && state.status != Status::Failed && Clock::now() < deadline) {
      std::this_thread::sleep_for(2ms);
      state = player.snapshot();
    }
    return state;
  };
  const auto pausedAt = [&](size_t index) {
    return waitFor([&](const auto& state) { return state.status == Status::Paused && state.frame && state.frame->pts == pts(index); });
  };
  const auto playing = [](const auto& state) { return state.status == Status::Playing; };
  player.setSpeed(.125);
  player.open(directory / clip.at("file").get<std::string>());
  const auto first = pausedAt(0);
  ASSERT_EQ(first.status, Status::Paused) << first.message;
  ASSERT_TRUE(first.description && first.frame && first.frame->pts == pts(0));
  const auto timeBase = first.description->timeBase;
  const auto gap = timeBase.seconds(pts(afterGap) - pts(beforeGap));
  ASSERT_NEAR(gap, .160, .001);

  player.seek(pts(beforeGap));
  const auto before = pausedAt(beforeGap);
  ASSERT_TRUE(before.frame);
  ASSERT_EQ(before.status, Status::Paused) << before.message;
  checkFrame(*before.frame, frames.at(beforeGap), manifest);
  player.togglePlayback();
  ASSERT_EQ(waitFor(playing).status, Status::Playing);
  const auto gapStart = Clock::now();
  std::this_thread::sleep_until(gapStart + 600ms);
  ASSERT_EQ(player.snapshot().frameSerial, before.frameSerial);
  const auto accelerated = Clock::now();
  player.setSpeed(.25);
  const auto after = waitFor([&](const auto& state) { return state.frameSerial > before.frameSerial; });
  const auto arrived = Clock::now();
  ASSERT_TRUE(after.frame && after.frameSerial > before.frameSerial) << after.message;
  checkFrame(*after.frame, frames.at(afterGap), manifest);
  EXPECT_NEAR(seconds(arrived - accelerated), (gap - .125 * seconds(accelerated - gapStart)) / .25, .18);

  player.seek(pts(lastIndex));
  const auto last = pausedAt(lastIndex);
  ASSERT_TRUE(last.frame && last.frame->durationPts);
  ASSERT_EQ(last.status, Status::Paused) << last.message;
  checkFrame(*last.frame, frames.at(lastIndex), manifest);
  const auto duration = timeBase.seconds(*last.frame->durationPts);
  ASSERT_NEAR(duration, .120, .001);
  player.setSpeed(.125);
  player.togglePlayback();
  ASSERT_EQ(waitFor(playing).status, Status::Playing);
  const auto tailStart = Clock::now();
  std::this_thread::sleep_until(tailStart + 250ms);
  ASSERT_EQ(player.snapshot().status, Status::Playing);
  const auto faster = Clock::now();
  player.setSpeed(.5);
  std::this_thread::sleep_until(faster + 100ms);
  ASSERT_EQ(player.snapshot().status, Status::Playing);
  const auto slower = Clock::now();
  player.setSpeed(.125);
  const auto ended = waitFor([](const auto& state) { return state.status == Status::Ended; });
  const auto finished = Clock::now();
  ASSERT_EQ(ended.status, Status::Ended) << ended.message;
  EXPECT_EQ(ended.frameSerial, last.frameSerial);
  const auto elapsed = .125 * seconds(faster - tailStart) + .5 * seconds(slower - faster);
  EXPECT_NEAR(seconds(finished - slower), (duration - elapsed) / .125, .18);

  player.togglePlayback();
  const auto restarted = waitFor(playing);
  ASSERT_EQ(restarted.status, Status::Playing) << restarted.message;
  ASSERT_TRUE(restarted.frame && restarted.frameSerial > ended.frameSerial);
  checkFrame(*restarted.frame, frames.front(), manifest);
  player.togglePlayback();
  const auto paused = pausedAt(0);
  ASSERT_EQ(paused.status, Status::Paused) << paused.message;
  ASSERT_EQ(paused.frameSerial, restarted.frameSerial);
  player.stepForward();
  const auto stepped = pausedAt(1);
  ASSERT_EQ(stepped.status, Status::Paused) << stepped.message;
  ASSERT_TRUE(stepped.frame && stepped.frameSerial > paused.frameSerial);
  checkFrame(*stepped.frame, frames.at(1), manifest);
}

} // namespace
