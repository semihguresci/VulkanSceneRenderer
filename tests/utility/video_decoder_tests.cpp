#include "Container/media/CameraArchivePlayback.h"
#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoPlayback.h"
#include "../../src/media/H264ParameterSets.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <numeric>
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

void checkFramePixels(const video::VideoFrame& frame, const Json& expected, const Json& manifest) {
  ASSERT_EQ(frame.width, manifest.at("width").get<uint32_t>());
  ASSERT_EQ(frame.height, manifest.at("height").get<uint32_t>());
  ASSERT_EQ(frame.rgba.size(), static_cast<size_t>(frame.width) * frame.height * 4);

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

void checkFrame(const video::VideoFrame& frame, const Json& expected, const Json& manifest) {
  EXPECT_EQ(frame.pts, expected.at("pts").get<int64_t>());
  const auto& duration = expected.at("duration");
  EXPECT_EQ(frame.durationPts, duration.is_null() ? std::optional<int64_t>{}
                                                 : std::optional{duration.get<int64_t>()});
  EXPECT_EQ(frame.pixelFormat, "yuv420p");
  EXPECT_EQ(frame.colorMatrix, "bt709");
  EXPECT_EQ(frame.colorRange, "tv");
  checkFramePixels(frame, expected, manifest);
}

template <typename Player, typename Predicate>
auto waitForPlayback(Player& player, Predicate ready) {
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  auto state = player.snapshot();
  while (!ready(state) && state.status != video::PlaybackStatus::Failed &&
         state.status != video::PlaybackStatus::Unavailable &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(2ms);
    state = player.snapshot();
  }
  return state;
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

TEST(CameraArchivePlayback, ResumesTheRemainingTimeOnTheIndexedFrameAtTheNewSpeed) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_TRUE(catalog->finalized());
  ASSERT_FALSE(catalog->tracks().empty());

  using Clock = std::chrono::steady_clock;
  using Status = video::PlaybackStatus;
  using namespace std::chrono_literals;
  constexpr double initialSpeed = .125;
  constexpr double resumedSpeed = .25;
  const auto milliseconds = [](Clock::duration elapsed) {
    return std::chrono::duration<double, std::milli>(elapsed).count();
  };
  // Find adjacent frames in one real committed segment. Slow playback makes
  // the retained fraction measurable with ample room for decoder latency.
  std::optional<video::CameraSessionFrameRef> first, next;
  double intervalMs = 0.;
  for (size_t i = 0; i + 1 < std::min<size_t>(catalog->tracks()[0].frameCount, 120); ++i) {
    const auto a = catalog->frame(0, i);
    const auto b = catalog->frame(0, i + 1);
    if (!a || !b || !a->mediaNs || !a->mediaEndNs || !b->mediaNs || !b->mediaEndNs ||
        a->segmentOrdinal != b->segmentOrdinal || *a->mediaEndNs != *b->mediaNs)
      continue;
    intervalMs = double(*a->mediaEndNs - *a->mediaNs) / 1e6 / initialSpeed;
    if (intervalMs >= 500. && intervalMs <= 1500. &&
        double(*b->mediaEndNs - *b->mediaNs) / 1e6 / resumedSpeed >= 180.) {
      first = a;
      next = b;
      break;
    }
  }
  ASSERT_TRUE(first && next) << "The first archive track needs adjacent indexed frames with a usable duration.";

  video::CameraArchivePlayback player;
  player.setSpeed(initialSpeed);
  player.open(catalog, 0);
  if (first->frameIndex != 0) player.seekFrame(first->frameIndex);
  const auto isFirstPaused = [&](const auto& state) {
    return state.status == Status::Paused && state.frame && state.index &&
           state.index->frameId == first->frameId && state.frame->pts == first->outputPts;
  };
  const auto hasAdvanced = [&](const auto& state) {
    return state.frame && state.index && state.index->frameIndex >= next->frameIndex;
  };

  const auto initial = waitForPlayback(player, isFirstPaused);
  ASSERT_TRUE(isFirstPaused(initial)) << initial.message;
  const auto controlStart = Clock::now();
  player.togglePlayback();
  const auto control = waitForPlayback(player, hasAdvanced);
  const auto controlMs = milliseconds(Clock::now() - controlStart);
  ASSERT_TRUE(hasAdvanced(control)) << control.message;
  ASSERT_EQ(control.index->frameId, next->frameId);
  ASSERT_EQ(control.frame->pts, next->outputPts);
  ASSERT_NEAR(controlMs, intervalMs, 120.);

  player.seekFrame(first->frameIndex);
  const auto before = waitForPlayback(player, isFirstPaused);
  ASSERT_TRUE(isFirstPaused(before)) << before.message;
  const auto started = Clock::now();
  player.togglePlayback();
  std::this_thread::sleep_until(started + std::chrono::milliseconds(static_cast<int>(intervalMs * .65)));
  const auto playing = player.snapshot(true);
  ASSERT_EQ(playing.status, video::PlaybackStatus::Playing);
  ASSERT_TRUE(playing.playbackMediaNs);
  EXPECT_EQ(playing.frameSerial, before.frameSerial);
  EXPECT_GT(*playing.playbackMediaNs, *first->mediaNs);
  EXPECT_FALSE(playing.requestedMediaNs);
  const auto pausedAt = Clock::now();
  player.togglePlayback();
  const auto frozen = player.snapshot();
  ASSERT_TRUE(isFirstPaused(frozen));
  ASSERT_TRUE(frozen.playbackMediaNs);
  EXPECT_GE(*frozen.playbackMediaNs, *playing.playbackMediaNs);
  EXPECT_LT(*frozen.playbackMediaNs, *first->mediaEndNs);
  EXPECT_FALSE(frozen.requestedMediaNs);
  player.setSpeed(resumedSpeed);
  std::this_thread::sleep_for(220ms);
  const auto held = player.snapshot();
  ASSERT_TRUE(isFirstPaused(held));
  EXPECT_TRUE(held.canTogglePlayback);
  EXPECT_EQ(held.frameSerial, before.frameSerial);
  EXPECT_DOUBLE_EQ(held.speed, resumedSpeed);
  EXPECT_EQ(held.playbackMediaNs, frozen.playbackMediaNs);

  const auto resumedAt = Clock::now();
  player.togglePlayback();
  const auto advanced = waitForPlayback(player, hasAdvanced);
  const auto resumedMs = milliseconds(Clock::now() - resumedAt);
  ASSERT_TRUE(hasAdvanced(advanced)) << advanced.message;
  ASSERT_EQ(advanced.index->frameId, next->frameId);
  ASSERT_EQ(advanced.frame->pts, next->outputPts);
  EXPECT_FALSE(advanced.playbackMediaNs);
  EXPECT_GT(advanced.frameSerial, held.frameSerial);
  const double remainingMs = (intervalMs - milliseconds(pausedAt - started)) * initialSpeed / resumedSpeed;
  ASSERT_GT(remainingMs, 0.);
  EXPECT_NEAR(resumedMs, remainingMs, 120.) << "Pause must preserve elapsed time within the archived frame.";
}

TEST(CameraArchivePlayback, PlayStartsAtTheRequestedMediaOrSessionTimeWithinTheFrame) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_TRUE(catalog->finalized());
  ASSERT_FALSE(catalog->tracks().empty());
  const auto& track = catalog->tracks().front();
  const auto first = catalog->frame(0, 0), second = catalog->frame(0, 1);
  ASSERT_TRUE(first && second && first->mediaNs && first->mediaEndNs && second->mediaNs &&
              first->sessionNs && first->sessionEndNs && track.mediaEndNs)
      << "The archive needs two indexed frames and a mapped first frame on its first track.";
  ASSERT_EQ(first->mediaEndNs, second->mediaNs);
  using Clock = std::chrono::steady_clock;
  using Status = video::PlaybackStatus;
  using Availability = video::CameraTimelineStatus;
  constexpr double speed = .125;
  const auto mediaInterval = *first->mediaEndNs - *first->mediaNs;
  const auto wallMilliseconds = [](int64_t mediaNanoseconds) {
    return static_cast<double>(mediaNanoseconds) / speed / 1e6;
  };
  ASSERT_GE(wallMilliseconds(mediaInterval), 360.);
  ASSERT_LE(wallMilliseconds(mediaInterval), 1500.);

  video::CameraArchivePlayback player;
  player.setSpeed(speed);
  player.open(catalog, 0);
  const auto matching = [](const auto& state, const auto& indexedFrame) {
    return state.frame && state.index && state.frame->pts == indexedFrame.outputPts &&
           state.index->frameId == indexedFrame.frameId;
  };
  const auto pausedAt = [&](const auto& frame) {
    return waitForPlayback(player, [&](const auto& state) {
      return state.status == Status::Paused && matching(state, frame);
    });
  };
  const auto playUntilNext = [&](double expectedMs) {
    const auto started = Clock::now();
    player.togglePlayback();
    const auto next = waitForPlayback(player, [&](const auto& state) {
      return state.frame && state.index && state.index->frameIndex >= second->frameIndex;
    });
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    ASSERT_TRUE(matching(next, *second)) << next.message;
    EXPECT_NEAR(elapsed, expectedMs, 120.);
  };

  const auto initial = pausedAt(*first);
  ASSERT_TRUE(initial.canTogglePlayback) << initial.message;
  const auto requestedMedia = *first->mediaNs + mediaInterval * 3 / 4;
  player.seekMedia(requestedMedia);
  const auto media = pausedAt(*first);
  ASSERT_TRUE(matching(media, *first) && media.canTogglePlayback) << media.message;
  EXPECT_EQ(media.requestedMediaNs, requestedMedia);
  EXPECT_EQ(media.frameSerial, initial.frameSerial);
  {
    SCOPED_TRACE("An exact seek within the currently displayed media frame");
    playUntilNext(wallMilliseconds(*first->mediaEndNs - requestedMedia));
  }

  player.seekFrame(second->frameIndex);
  const auto later = pausedAt(*second);
  ASSERT_TRUE(matching(later, *second)) << later.message;
  const auto sessionInterval = *first->sessionEndNs - *first->sessionNs;
  const auto requestedSession = *first->sessionNs + sessionInterval * 3 / 4;
  player.seek(requestedSession);
  const auto synchronized = pausedAt(*first);
  ASSERT_TRUE(matching(synchronized, *first) && synchronized.canTogglePlayback) << synchronized.message;
  EXPECT_EQ(synchronized.requestedSessionNs, requestedSession);
  EXPECT_GT(synchronized.frameSerial, later.frameSerial);
  {
    SCOPED_TRACE("A session seek to a different covering frame");
    const double elapsedFraction = double(requestedSession - *first->sessionNs) / double(sessionInterval);
    playUntilNext(wallMilliseconds(mediaInterval) * (1. - elapsedFraction));
  }

  player.seekMedia((std::numeric_limits<int64_t>::min)());
  const auto preStart = player.snapshot();
  EXPECT_EQ(preStart.availability, Availability::NotStarted);
  EXPECT_FALSE(preStart.frame || preStart.canTogglePlayback);
  player.seekMedia((std::numeric_limits<int64_t>::max)());
  const auto end = player.snapshot();
  ASSERT_EQ(end.status, Status::Ended);
  ASSERT_TRUE(end.canTogglePlayback && !end.frame);
  player.togglePlayback();
  const auto restart = waitForPlayback(player, [](const auto& state) { return state.frame && state.index; });
  ASSERT_TRUE(matching(restart, *first)) << restart.message;

  // The actual recording has a disconnected interval on the session timeline.
  for (size_t i = 1; i < std::min<size_t>(track.frameCount, 120); ++i) {
    const auto a = catalog->frame(0, i - 1), b = catalog->frame(0, i);
    if (!a || !b || !a->sessionEndNs || !b->sessionNs || *b->sessionNs <= *a->sessionEndNs)
      continue;
    const auto gap = *a->sessionEndNs + (*b->sessionNs - *a->sessionEndNs) / 2;
    player.seek(gap);
    player.togglePlayback();
    const auto blank = player.snapshot();
    EXPECT_EQ(blank.status, Status::Paused);
    EXPECT_EQ(blank.availability, Availability::Gap);
    EXPECT_EQ(blank.requestedSessionNs, gap);
    EXPECT_FALSE(blank.frame || blank.index || blank.canTogglePlayback);
    break;
  }
}

struct ArchiveMediaGap {
  video::CameraSessionFrameRef previous, next;
};

TEST(CameraSessionReader, MapsSharedGapsOntoTheIndependentTimeline) {
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const video::CameraSessionReader catalog(std::filesystem::u8path(path));
  ASSERT_FALSE(catalog.tracks().empty());
  const auto& track = catalog.tracks().front();
  if (!track.firstSessionNs || !track.endSessionNs || !track.mediaEndNs)
    GTEST_SKIP() << "The first track needs both timeline mappings.";
  EXPECT_EQ(catalog.mediaTimeForSession(0, *track.endSessionNs), track.mediaEndNs);

  std::size_t gaps{};
  for (std::size_t i = 1; i < track.frameCount; ++i) {
    const auto previous = catalog.frame(0, i - 1), next = catalog.frame(0, i);
    if (!previous || !next || !previous->sessionEndNs || !next->sessionNs ||
        !previous->mediaEndNs || !next->mediaNs || *previous->sessionEndNs >= *next->sessionNs) continue;
    ++gaps;
    const auto sessionCursor = std::midpoint(*previous->sessionEndNs, *next->sessionNs);
    ASSERT_EQ(catalog.at(0, sessionCursor).status, video::CameraTimelineStatus::Gap);
    const auto mapped = catalog.mediaTimeForSession(0, sessionCursor);
    ASSERT_TRUE(mapped);
    if (*previous->mediaEndNs < *next->mediaNs) {
      EXPECT_EQ(catalog.mediaTimeForSession(0, *previous->sessionEndNs), previous->mediaEndNs);
      EXPECT_GE(*mapped, *previous->mediaEndNs);
      EXPECT_LT(*mapped, *next->mediaNs);
      EXPECT_EQ(catalog.atMedia(0, *mapped).status, video::CameraTimelineStatus::Gap);
    } else {
      EXPECT_EQ(mapped, next->mediaNs);
    }
  }
  if (gaps == 0) GTEST_SKIP() << "The first track needs a gap between adjacent mapped samples.";
}

std::optional<ArchiveMediaGap> firstArchiveMediaGap(const video::CameraSessionReader& catalog) {
  for (std::size_t i = 1; i < catalog.tracks().front().frameCount; ++i) {
    const auto previous = catalog.frame(0, i - 1);
    const auto next = catalog.frame(0, i);
    if (previous && next && previous->mediaEndNs && next->mediaNs && *previous->mediaEndNs < *next->mediaNs) {
      return ArchiveMediaGap{*previous, *next};
    }
  }
  return std::nullopt;
}

TEST(CameraArchivePlayback, ResumesFromAnIndependentMediaGap) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_FALSE(catalog->tracks().empty());
  const auto gap = firstArchiveMediaGap(*catalog);
  if (!gap) GTEST_SKIP() << "The first archive track needs a gap between indexed frames.";
  const auto cursor = std::max(*gap->previous.mediaEndNs, *gap->next.mediaNs - 100'000'000);
  video::CameraArchivePlayback player;
  player.open(catalog, 0);
  player.seekMedia(cursor);
  const auto saved = player.snapshot();
  EXPECT_EQ(saved.status, video::PlaybackStatus::Paused);
  EXPECT_EQ(saved.availability, video::CameraTimelineStatus::Gap);
  EXPECT_EQ(saved.requestedMediaNs, cursor);
  EXPECT_FALSE(saved.frame);
  ASSERT_TRUE(saved.canTogglePlayback);

  player.togglePlayback();
  const auto resumed = waitForPlayback(player, [&](const auto& state) {
    return state.frame && state.index && state.index->mediaNs && *state.index->mediaNs > cursor;
  });
  ASSERT_TRUE(resumed.frame) << resumed.message;
  EXPECT_FALSE(resumed.requestedMediaNs);
}

TEST(CameraArchivePlayback, StepsToTheAdjacentFramesFromAnIndependentMediaGap) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_FALSE(catalog->tracks().empty());
  const auto gap = firstArchiveMediaGap(*catalog);
  if (!gap) GTEST_SKIP() << "The first archive track needs a gap between indexed frames.";
  const auto cursor = std::midpoint(*gap->previous.mediaEndNs, *gap->next.mediaNs);

  using Status = video::PlaybackStatus;
  using Availability = video::CameraTimelineStatus;
  const auto gapStart = catalog->atMedia(0, *gap->previous.mediaEndNs);
  EXPECT_EQ(gapStart.status, Availability::Gap);
  EXPECT_FALSE(gapStart.frame);
  EXPECT_EQ(gapStart.mediaGapPreviousFrameIndex, gap->previous.frameIndex);
  const auto gapEnd = catalog->atMedia(0, *gap->next.mediaNs);
  ASSERT_EQ(gapEnd.status, Availability::Available);
  ASSERT_TRUE(gapEnd.frame);
  EXPECT_EQ(gapEnd.frame->frameIndex, gap->next.frameIndex);
  EXPECT_FALSE(gapEnd.mediaGapPreviousFrameIndex);

  video::CameraArchivePlayback player;
  player.open(catalog, 0);
  enum class Cursor { Seek, Playing, Paused };
  const auto checkStep = [&](bool previous, Cursor source) {
    SCOPED_TRACE(previous ? "Previous frame" : "Next frame");
    SCOPED_TRACE(static_cast<int>(source));
    const auto& expected = previous ? gap->previous : gap->next;
    player.seekMedia(cursor);
    const auto blank = player.snapshot();
    ASSERT_EQ(blank.status, Status::Paused);
    ASSERT_EQ(blank.availability, Availability::Gap);
    EXPECT_EQ(blank.requestedMediaNs, cursor);
    EXPECT_FALSE(blank.frame || blank.index || blank.requestedSessionNs);

    if (source != Cursor::Seek) {
      player.togglePlayback();
      const auto playing = player.snapshot(true);
      EXPECT_EQ(playing.status, Status::Playing);
      EXPECT_FALSE(playing.frame || playing.requestedMediaNs);
      ASSERT_TRUE(playing.playbackMediaNs);
      EXPECT_GE(*playing.playbackMediaNs, cursor);
      EXPECT_LT(*playing.playbackMediaNs, *gap->next.mediaNs);
      if (source == Cursor::Paused) {
        player.togglePlayback();
        const auto paused = player.snapshot();
        ASSERT_TRUE(paused.playbackMediaNs);
        EXPECT_GE(*paused.playbackMediaNs, *playing.playbackMediaNs);
        EXPECT_LT(*paused.playbackMediaNs, *gap->next.mediaNs);
      }
    }

    if (previous) player.stepBackward();
    else player.stepForward();
    const auto frame = waitForPlayback(player, [](const auto& state) { return state.status == Status::Paused; });
    ASSERT_TRUE(frame.frame && frame.index) << frame.message;
    EXPECT_EQ(frame.index->frameId, expected.frameId);
    EXPECT_EQ(frame.index->frameIndex, expected.frameIndex);
    EXPECT_EQ(frame.frame->pts, expected.outputPts);
    EXPECT_EQ(frame.requestedMediaNs, expected.mediaNs);
    EXPECT_FALSE(frame.requestedSessionNs);
  };
  for (const bool previous : {true, false}) {
    checkStep(previous, Cursor::Seek);
    if (*gap->next.mediaNs - cursor >= 500'000'000) {
      checkStep(previous, Cursor::Playing);
      checkStep(previous, Cursor::Paused);
    }
  }
}

TEST(CameraArchivePlayback, BackwardStepFromBlankMediaEndSelectsTheLastFrame) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_TRUE(catalog->finalized());
  ASSERT_FALSE(catalog->tracks().empty());
  const auto& track = catalog->tracks().front();
  ASSERT_GE(track.frameCount, 2u);
  ASSERT_TRUE(track.mediaEndNs);
  const auto last = catalog->frame(0, track.frameCount - 1);
  const auto preceding = catalog->frame(0, track.frameCount - 2);
  ASSERT_TRUE(last && preceding && last->mediaNs && preceding->mediaNs);
  ASSERT_EQ(last->mediaEndNs, track.mediaEndNs);

  using Status = video::PlaybackStatus;
  using Availability = video::CameraTimelineStatus;
  video::CameraArchivePlayback player;
  player.open(catalog, 0);
  const auto waitPaused = [&] {
    return waitForPlayback(player, [](const auto& state) { return state.status == Status::Paused; });
  };
  const auto matches = [](const auto& state, const video::CameraSessionFrameRef& expected) {
    return state.status == Status::Paused && state.frame && !state.frame->rgba.empty() && state.index &&
           state.index->frameIndex == expected.frameIndex && state.index->frameId == expected.frameId &&
           state.frame->pts == expected.outputPts && state.requestedMediaNs == expected.mediaNs &&
           !state.requestedSessionNs;
  };
  const auto opened = waitPaused();
  ASSERT_TRUE(opened.status == Status::Paused && opened.frame && opened.index) << opened.message;

  for (const int64_t request : {*track.mediaEndNs, (std::numeric_limits<int64_t>::max)()}) {
    SCOPED_TRACE(request);
    player.seekMedia(request);
    const auto blank = player.snapshot();
    ASSERT_EQ(blank.status, Status::Ended);
    EXPECT_EQ(blank.availability, Availability::Ended);
    EXPECT_EQ(blank.requestedMediaNs, request);
    EXPECT_FALSE(blank.requestedSessionNs || blank.frame || blank.index);
    EXPECT_TRUE(blank.canTogglePlayback);

    player.stepBackward();
    const auto atLast = waitPaused();
    ASSERT_TRUE(matches(atLast, *last)) << "Expected the last recorded frame. " << atLast.message;
    EXPECT_GT(atLast.frameSerial, blank.frameSerial);

    player.stepBackward();
    const auto beforeLast = waitPaused();
    ASSERT_TRUE(matches(beforeLast, *preceding)) << "Expected the preceding recorded frame. " << beforeLast.message;
    EXPECT_GT(beforeLast.frameSerial, atLast.frameSerial);

    player.stepForward();
    const auto forward = waitPaused();
    ASSERT_TRUE(matches(forward, *last)) << forward.message;
    EXPECT_GT(forward.frameSerial, beforeLast.frameSerial);

    player.stepForward();
    const auto clamped = player.snapshot();
    EXPECT_TRUE(matches(clamped, *last)) << clamped.message;
    EXPECT_EQ(clamped.frameSerial, forward.frameSerial);
  }
}

TEST(CameraArchivePlayback, NaturalEndKeepsTheMediaEndpointAndFinalFrame) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto* path = std::getenv("CONTAINER_CAMERA_SESSION_TEST_ARCHIVE");
  if (!path || !*path) GTEST_SKIP() << "Set CONTAINER_CAMERA_SESSION_TEST_ARCHIVE to a finalized camera recording.";
  const auto catalog = std::make_shared<const video::CameraSessionReader>(std::filesystem::u8path(path));
  ASSERT_TRUE(catalog->finalized());
  ASSERT_FALSE(catalog->tracks().empty());
  const auto& track = catalog->tracks().front();
  ASSERT_GE(track.frameCount, 2u);
  ASSERT_TRUE(track.mediaEndNs);
  const auto last = catalog->frame(0, track.frameCount - 1);
  ASSERT_TRUE(last && last->mediaNs && last->mediaEndNs == track.mediaEndNs);

  using Status = video::PlaybackStatus;
  video::CameraArchivePlayback player;
  player.open(catalog, 0);
  const auto tail = std::max(*last->mediaNs, *track.mediaEndNs - 20'000'000);
  player.seekMedia(tail);
  const auto ready = waitForPlayback(player, [](const auto& state) { return state.status == Status::Paused; });
  ASSERT_TRUE(ready.frame && ready.index && ready.index->frameId == last->frameId);
  player.togglePlayback();
  const auto ended = waitForPlayback(player, [](const auto& state) { return state.status == Status::Ended; });
  ASSERT_EQ(ended.status, Status::Ended);
  ASSERT_TRUE(ended.frame && ended.index && ended.index->frameId == last->frameId);
  EXPECT_EQ(ended.playbackMediaNs, track.mediaEndNs);
  EXPECT_EQ(player.snapshot(true).playbackMediaNs, track.mediaEndNs);
  EXPECT_TRUE(ended.canTogglePlayback);

  player.close();
  player.open(catalog, 0);
  player.seekMedia(*track.mediaEndNs, true);
  const auto restored = waitForPlayback(player, [](const auto& state) {
    return state.status == Status::Ended && state.frame;
  });
  ASSERT_TRUE(restored.status == Status::Ended && restored.frame && restored.index);
  EXPECT_EQ(restored.index->frameId, last->frameId);
  EXPECT_EQ(restored.playbackMediaNs, track.mediaEndNs);
  EXPECT_TRUE(restored.canTogglePlayback);

  player.setSpeed(.125);
  player.togglePlayback();
  const auto restarted = waitForPlayback(player, [](const auto& state) {
    return state.status == Status::Playing && state.index && state.index->frameIndex == 0;
  });
  EXPECT_TRUE(restarted.status == Status::Playing && restarted.index && restarted.index->frameIndex == 0);
  EXPECT_GT(restarted.frameSerial, restored.frameSerial);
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
  const auto pausedAt = [&](size_t index) {
    return waitForPlayback(player, [&](const auto& state) {
      return state.status == Status::Paused && state.frame && state.frame->pts == pts(index);
    });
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
  ASSERT_EQ(waitForPlayback(player, playing).status, Status::Playing);
  const auto gapStart = Clock::now();
  std::this_thread::sleep_until(gapStart + 600ms);
  ASSERT_EQ(player.snapshot().frameSerial, before.frameSerial);
  const auto accelerated = Clock::now();
  player.setSpeed(.25);
  const auto after = waitForPlayback(player, [&](const auto& state) { return state.frameSerial > before.frameSerial; });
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
  ASSERT_EQ(waitForPlayback(player, playing).status, Status::Playing);
  const auto tailStart = Clock::now();
  std::this_thread::sleep_until(tailStart + 250ms);
  ASSERT_EQ(player.snapshot().status, Status::Playing);
  const auto faster = Clock::now();
  player.setSpeed(.5);
  std::this_thread::sleep_until(faster + 100ms);
  ASSERT_EQ(player.snapshot().status, Status::Playing);
  const auto slower = Clock::now();
  player.setSpeed(.125);
  const auto ended = waitForPlayback(player, [](const auto& state) { return state.status == Status::Ended; });
  const auto finished = Clock::now();
  ASSERT_EQ(ended.status, Status::Ended) << ended.message;
  EXPECT_EQ(ended.frameSerial, last.frameSerial);
  const auto elapsed = .125 * seconds(faster - tailStart) + .5 * seconds(slower - faster);
  EXPECT_NEAR(seconds(finished - slower), (duration - elapsed) / .125, .18);

  player.togglePlayback();
  const auto restarted = waitForPlayback(player, playing);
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

TEST(VideoPlayback, PausePreservesElapsedPresentationTime) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  const auto& clip = manifest.at("clips").at("mp4");
  const auto& beforeGap = clip.at("frames").at(5);
  const auto& afterGap = clip.at("frames").at(6);
  const auto pts = beforeGap.at("pts").get<int64_t>();
  const auto nextPts = afterGap.at("pts").get<int64_t>();
  using Clock = std::chrono::steady_clock;
  using Status = video::PlaybackStatus;
  using namespace std::chrono_literals;
  const auto seconds = [](Clock::duration elapsed) { return std::chrono::duration<double>(elapsed).count(); };
  const auto paused = [](const auto& state) { return state.status == Status::Paused; };
  const auto playing = [](const auto& state) { return state.status == Status::Playing; };
  constexpr double initialSpeed = .125;
  for (const double resumeSpeed : {initialSpeed, .25}) {
    SCOPED_TRACE(resumeSpeed);
    video::VideoPlayback player;
    player.setSpeed(initialSpeed);
    player.open(directory / clip.at("file").get<std::string>());
    const auto opened = waitForPlayback(player, paused);
    ASSERT_EQ(opened.status, Status::Paused) << opened.message;
    ASSERT_TRUE(opened.frame && opened.description);
    const auto gap = opened.description->timeBase.seconds(nextPts - pts);
    ASSERT_NEAR(gap, .160, .001);

    ASSERT_TRUE(player.seek(pts));
    const auto before = waitForPlayback(player, paused);
    ASSERT_EQ(before.status, Status::Paused) << before.message;
    ASSERT_TRUE(before.frame);
    checkFrame(*before.frame, beforeGap, manifest);
    player.togglePlayback();
    ASSERT_EQ(waitForPlayback(player, playing).status, Status::Playing);
    const auto started = Clock::now();
    std::this_thread::sleep_until(started + 600ms);
    const auto active = player.snapshot(true);
    ASSERT_TRUE(playing(active));
    ASSERT_EQ(active.frameSerial, before.frameSerial);
    ASSERT_TRUE(active.playbackPosition);
    EXPECT_EQ(active.playbackPosition->framePts, pts);
    EXPECT_GT(active.playbackPosition->nanosecondsAfterFrame, 0u);
    EXPECT_FALSE(active.requestedPts);
    const auto pauseRequested = Clock::now();
    player.togglePlayback();
    const auto frozen = waitForPlayback(player, paused);
    const auto pauseObserved = Clock::now();
    ASSERT_EQ(frozen.status, Status::Paused) << frozen.message;
    ASSERT_EQ(frozen.frameSerial, before.frameSerial);
    ASSERT_TRUE(frozen.playbackPosition);
    EXPECT_EQ(frozen.playbackPosition->framePts, pts);
    EXPECT_GE(frozen.playbackPosition->nanosecondsAfterFrame, active.playbackPosition->nanosecondsAfterFrame);
    EXPECT_LT(frozen.playbackPosition->nanosecondsAfterFrame, static_cast<uint64_t>(gap * 1'000'000'000));
    EXPECT_FALSE(frozen.requestedPts);
    std::this_thread::sleep_until(pauseObserved + 200ms);
    player.setSpeed(resumeSpeed);
    std::this_thread::sleep_until(pauseObserved + 500ms);
    const auto held = player.snapshot();
    ASSERT_EQ(held.status, Status::Paused);
    ASSERT_EQ(held.frame, before.frame);
    ASSERT_EQ(held.frameSerial, before.frameSerial);
    ASSERT_DOUBLE_EQ(held.speed, resumeSpeed);
    ASSERT_TRUE(held.playbackPosition);
    EXPECT_EQ(held.playbackPosition->nanosecondsAfterFrame, frozen.playbackPosition->nanosecondsAfterFrame);

    player.togglePlayback();
    ASSERT_EQ(waitForPlayback(player, playing).status, Status::Playing);
    const auto resumed = Clock::now();
    const auto next = waitForPlayback(player, [&](const auto& state) { return state.frameSerial > before.frameSerial; });
    const auto arrived = Clock::now();
    ASSERT_TRUE(next.frame && next.frameSerial > before.frameSerial) << next.message;
    checkFrame(*next.frame, afterGap, manifest);
    const auto mediaPlayed = initialSpeed * seconds(pauseRequested - started);
    EXPECT_NEAR(seconds(arrived - resumed), (gap - mediaPlayed) / resumeSpeed, .18);
  }
}

TEST(VideoPlayback, PlayStartsAtTheRequestedTimeWithinAFrame) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  const auto& clip = manifest.at("clips").at("mp4");
  const auto& frames = clip.at("frames");
  const auto pts = [&](size_t index) { return frames.at(index).at("pts").get<int64_t>(); };
  const auto lastIndex = frames.size() - 1;
  using Clock = std::chrono::steady_clock;
  using Status = video::PlaybackStatus;
  using namespace std::chrono_literals;
  constexpr double speed = .125;
  video::VideoPlayback player;
  player.setSpeed(speed);
  player.open(directory / clip.at("file").get<std::string>());
  const auto opened = waitForPlayback(player, [](const auto& state) { return state.status == Status::Paused; });
  ASSERT_EQ(opened.status, Status::Paused) << opened.message;
  ASSERT_TRUE(opened.frame && opened.description);
  const auto timeBase = opened.description->timeBase;
  ASSERT_NEAR(timeBase.seconds(pts(6) - pts(5)), .160, .001);

  const auto verify = [&](int64_t request, size_t cover, std::optional<size_t> nextIndex) {
    SCOPED_TRACE(request);
    const auto previousSerial = player.snapshot().frameSerial;
    ASSERT_TRUE(player.seek(request));
    const auto sought = waitForPlayback(player, [&](const auto& state) {
      return state.status == Status::Paused && state.frameSerial > previousSerial;
    });
    ASSERT_EQ(sought.status, Status::Paused) << sought.message;
    ASSERT_TRUE(sought.frame && sought.frameSerial > previousSerial);
    ASSERT_EQ(sought.requestedPts, request);
    checkFrame(*sought.frame, frames.at(cover), manifest);
    std::this_thread::sleep_for(120ms);
    ASSERT_EQ(player.snapshot().frameSerial, sought.frameSerial);

    player.togglePlayback();
    const auto playing = waitForPlayback(player, [](const auto& state) { return state.status == Status::Playing; });
    const auto started = Clock::now();
    ASSERT_EQ(playing.status, Status::Playing) << playing.message;
    ASSERT_EQ(playing.frameSerial, sought.frameSerial);
    const auto reached = waitForPlayback(player, [&](const auto& state) {
      return nextIndex ? state.frameSerial > sought.frameSerial : state.status == Status::Ended;
    });
    const auto elapsed = std::chrono::duration<double>(Clock::now() - started).count();
    int64_t endPts;
    if (nextIndex) {
      ASSERT_TRUE(reached.frame && reached.frameSerial > sought.frameSerial) << reached.message;
      checkFrame(*reached.frame, frames.at(*nextIndex), manifest);
      endPts = pts(*nextIndex);
    } else {
      ASSERT_EQ(reached.status, Status::Ended) << reached.message;
      ASSERT_EQ(reached.frameSerial, sought.frameSerial);
      ASSERT_TRUE(sought.frame->durationPts);
      endPts = pts(cover) + *sought.frame->durationPts;
    }
    const auto playhead = request < pts(cover) ? pts(cover) : request;
    EXPECT_NEAR(elapsed, timeBase.seconds(endPts - playhead) / speed, .18);
  };
  verify(pts(0) - 240, 0, 1);
  verify(pts(5), 5, 6);
  verify(pts(6) - 40, 5, 6);
  verify(pts(lastIndex) + 80, lastIndex, std::nullopt);
}

TEST(VideoPlayback, BackwardStepAfterBeforeStartSeekKeepsTheFirstOccurrence) {
  if (!video::VideoDecoder::backendAvailable()) GTEST_SKIP() << "The FFmpeg backend is disabled.";
  const auto directory = fixtureRoot();
  if (directory.empty()) GTEST_SKIP() << "Set CONTAINER_VIDEO_TEST_FIXTURES to the generated fixture directory.";
  const auto manifest = fixtureManifest(directory);
  const auto& clips = manifest.at("clips");
  if (!clips.contains("firstDuplicate")) GTEST_SKIP() << "Regenerate fixtures to include the duplicate-start clip.";
  const auto& clip = clips.at("firstDuplicate");
  const auto& frames = clip.at("frames");
  const auto sharedPts = clip.at("startPts").get<int64_t>();
  const auto paused = [](const auto& state) { return state.status == video::PlaybackStatus::Paused && state.frame; };
  const auto checkOccurrence = [&](const video::PlaybackSnapshot& state, size_t index) {
    ASSERT_TRUE(paused(state)) << state.message;
    EXPECT_EQ(state.frame->pts, frames.at(index).at("pts").get<int64_t>());
    checkFramePixels(*state.frame, frames.at(index), manifest);
  };
  for (const bool beforeStart : {true, false}) {
    SCOPED_TRACE(beforeStart ? "seek before the first timestamp" : "seek to the exact shared timestamp");
    video::VideoPlayback player;
    player.open(directory / clip.at("file").get<std::string>());
    const auto opened = waitForPlayback(player, paused);
    ASSERT_TRUE(paused(opened)) << opened.message;
    checkOccurrence(opened, 0);

    const auto requested = beforeStart ? sharedPts - 40 : sharedPts;
    ASSERT_TRUE(player.seek(requested));
    const auto sought = waitForPlayback(player, [&](const auto& state) {
      return paused(state) && state.frameSerial > opened.frameSerial;
    });
    ASSERT_EQ(sought.requestedPts, requested);
    ASSERT_GT(sought.frameSerial, opened.frameSerial);
    checkOccurrence(sought, beforeStart ? 0 : 2);

    player.stepBackward();
    const auto previous = waitForPlayback(player, [&](const auto& state) {
      return paused(state) && !state.requestedPts;
    });
    if (beforeStart) {
      EXPECT_EQ(previous.frameSerial, sought.frameSerial);
    } else {
      EXPECT_GT(previous.frameSerial, sought.frameSerial);
    }
    checkOccurrence(previous, beforeStart ? 0 : 1);

    player.stepForward();
    const auto next = waitForPlayback(player, [&](const auto& state) {
      return paused(state) && state.frameSerial > previous.frameSerial;
    });
    ASSERT_GT(next.frameSerial, previous.frameSerial);
    checkOccurrence(next, beforeStart ? 1 : 2);
  }
}

} // namespace
