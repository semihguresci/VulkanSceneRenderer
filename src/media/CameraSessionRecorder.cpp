#include "Container/media/CameraSessionRecorder.h"
#include "../utility/MetadataPolicy.h"

#include "Container/media/CameraPacketMuxer.h"
#include "Container/media/LiveCameraFeeds.h"
#include "Container/media/RosCameraSnapshot.h"
#include "Container/media/RtspCameraDecoder.h"
#include "Container/media/VideoEncoder.h"
#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"
#include "Container/utility/StagedPublication.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using WallClock = std::chrono::system_clock;
using Ns = std::chrono::nanoseconds;
using namespace std::chrono_literals;

constexpr std::uint64_t receiptLimit = 512 * 1024;
constexpr std::uint64_t indexLimit = 32 * 1024 * 1024;
constexpr std::uint64_t manifestLimit = 64 * 1024;
constexpr auto smallest = (std::numeric_limits<std::int64_t>::min)();
constexpr auto largest = (std::numeric_limits<std::int64_t>::max)();

class EncoderInitializationError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class Domain { Unmapped, HostReceive, Ros, Rtcp };

struct Mapping {
  Domain domain{};
  std::int64_t sourceAnchor{}, sessionAnchor{};
  std::string provenance;
};

struct TrackSettings {
  CameraFeedConfig feed;
  Mapping clock;
  bool remux{};
  VideoEncoding encoding{VideoEncoding::Ffv1Matroska};
  std::int64_t nominalNs{40'000'000};
};

struct Limits {
  std::uint64_t maxBytes, segmentBytes, maxBufferedBytes;
  std::uint32_t segmentMs, maxFramesPerSegment, maxSegments;
};

struct Settings {
  Limits limits;
  std::vector<TrackSettings> tracks;
  Json telemetry;
};

std::string_view domainName(Domain domain) {
  switch (domain) {
    case Domain::HostReceive: return "hostReceive";
    case Domain::Ros: return "ros";
    case Domain::Rtcp: return "rtcp";
    case Domain::Unmapped: return "unmapped";
  }
  return "unmapped";
}

Json mappingJson(const Mapping& mapping) {
  return {{"domain", domainName(mapping.domain)}, {"sourceAnchorNs", mapping.sourceAnchor},
          {"sessionAnchorNs", mapping.sessionAnchor}, {"provenance", mapping.provenance}};
}

template<class Value> Json optionalJson(const std::optional<Value>& value) {
  return value ? Json(*value) : Json(nullptr);
}

Json clockJson(TimeBase clock) {
  return {{"numerator", clock.numerator}, {"denominator", clock.denominator}};
}

std::string text(const Json& json, const char* field, std::size_t limit = 128) {
  const auto& value = json.at(field).get_ref<const std::string&>();
  if (value.empty() || value.size() > limit ||
      std::ranges::any_of(value, [](unsigned char ch) { return ch < 32 || ch == 127; }))
    throw std::invalid_argument(std::string("Invalid camera session field ") + field + ".");
  return value;
}

std::uint64_t count(const Json& json, const char* field, std::uint64_t fallback, std::uint64_t min, std::uint64_t max) {
  if (!json.contains(field)) return fallback;
  const auto& value = json.at(field);
  if (!value.is_number_unsigned() || value.get<std::uint64_t>() < min || value.get<std::uint64_t>() > max)
    throw std::invalid_argument(std::string("Invalid camera session limit ") + field + ".");
  return value.get<std::uint64_t>();
}

std::int64_t signedTime(const Json& json, const char* field) {
  const auto& value = json.at(field);
  if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<std::uint64_t>() > std::uint64_t(largest)))
    throw std::invalid_argument(std::string("Expected signed camera session nanoseconds for ") + field + ".");
  return value.get<std::int64_t>();
}

Mapping readMapping(const Json& value) {
  const auto name = text(value, "domain");
  if (name == "unmapped") return {.provenance = "unmapped"};
  Domain domain;
  if (name == "hostReceive") domain = Domain::HostReceive;
  else if (name == "ros") domain = Domain::Ros;
  else if (name == "rtcp") domain = Domain::Rtcp;
  else throw std::invalid_argument("Unknown camera session clock domain.");
  return {domain, signedTime(value, "sourceAnchorNs"), signedTime(value, "sessionAnchorNs"), text(value, "provenance")};
}

Settings readSettings(const fs::path& path) {
  if (!fs::is_regular_file(path)) throw std::invalid_argument("Choose a local camera recording JSON job.");
  std::ifstream input(path, std::ios::binary);
  std::array<char, manifestLimit + 1> bytes;
  input.read(bytes.data(), bytes.size());
  if (!input.eof() || input.bad() || !input.gcount()) throw std::invalid_argument("Camera recording jobs are limited to 64 KiB.");
  const auto json = Json::parse(bytes.data(), bytes.data() + input.gcount(), nullptr, false);
  if (!json.is_object() || json.value("version", 0) != 1) throw std::invalid_argument("Unsupported camera recording job version.");
  const auto parent = fs::absolute(path).parent_path();
  const auto cameras = readCameraFeedConfiguration(parent / util::pathFromUtf8(text(json, "cameraConfig", 4096)));
  Settings settings{
      .limits = {.maxBytes = count(json, "maxBytes", 1024 * 1024 * 1024, 1024 * 1024, 128ull * 1024 * 1024 * 1024),
          .segmentBytes = count(json, "segmentBytes", 16 * 1024 * 1024, 64 * 1024, 256 * 1024 * 1024),
          .maxBufferedBytes = count(json, "maxBufferedBytes", 32 * 1024 * 1024, 1024, 64 * 1024 * 1024),
          .segmentMs = static_cast<std::uint32_t>(count(json, "segmentMs", 2000, 100, 120'000)),
          .maxFramesPerSegment = static_cast<std::uint32_t>(count(json, "maxFramesPerSegment", 256, 2, 512)),
          .maxSegments = static_cast<std::uint32_t>(count(json, "maxSegments", 256, 1, 1024))},
      .telemetry = Json::array()};
  const auto& tracks = json.at("tracks");
  if (!tracks.is_array() || tracks.empty() || tracks.size() > cameras.feeds.size())
    throw std::invalid_argument("Choose one or more configured camera tracks to record.");
  if ((settings.limits.segmentBytes + receiptLimit + manifestLimit) * tracks.size() + 2 * manifestLimit > settings.limits.maxBytes)
    throw std::invalid_argument("The session byte limit is too small to reserve one segment slot per track.");
  for (const auto& entry : tracks) {
    const auto robot = text(entry, "robotId"), camera = text(entry, "cameraId");
    const auto source = std::ranges::find_if(cameras.feeds, [&](const auto& item) {
      return item.robotId == robot && item.cameraId == camera;
    });
    if (source == cameras.feeds.end() || std::ranges::any_of(settings.tracks, [&](const auto& item) {
          return item.feed.robotId == robot && item.feed.cameraId == camera;
        })) throw std::invalid_argument("Each camera track must name a unique configured feed.");
    const auto mode = text(entry, "mode");
    if (mode != "remux" && mode != "reencode") throw std::invalid_argument("Choose remux or reencode for each camera track.");
    auto& track = settings.tracks.emplace_back(TrackSettings{.feed = *source, .clock = readMapping(entry.at("clock")),
        .remux = mode == "remux", .nominalNs = static_cast<std::int64_t>(count(entry, "nominalDurationNs", 40'000'000,
            1'000'000, std::chrono::duration_cast<Ns>(source->staleAfter).count()))});
    if ((track.clock.domain == Domain::Ros && source->source != CameraFeedSource::Ros2) ||
        (track.clock.domain == Domain::Rtcp && source->source != CameraFeedSource::Rtsp))
      throw std::invalid_argument("The requested clock does not belong to this type of camera feed.");
    if (track.remux) {
      if (source->source != CameraFeedSource::Rtsp || entry.contains("encoding"))
        throw std::invalid_argument("Remux requires a compatible RTSP source and uses its original codec.");
      if (!CameraPacketMuxer::backendAvailable()) throw std::runtime_error("Camera remux requires ENABLE_VIDEO_DECODER.");
    } else {
      const auto encoding = entry.value("encoding", std::string("ffv1Matroska"));
      if (encoding == "h264Mp4") track.encoding = VideoEncoding::H264Mp4;
      else if (encoding != "ffv1Matroska") throw std::invalid_argument("Unsupported camera session video encoding.");
      if (!VideoEncoder::supportsEncoding(track.encoding))
        throw std::runtime_error("The selected camera encoding requires an available FFmpeg encoder.");
      if (source->source == CameraFeedSource::Rtsp && !RtspCameraDecoder::backendAvailable())
        throw std::runtime_error("Recording decoded RTSP frames requires ENABLE_VIDEO_DECODER.");
    }
  }
  if (json.contains("telemetry")) {
    const auto& references = json.at("telemetry");
    if (!references.is_array() || references.size() > 16) throw std::invalid_argument("Too many telemetry references.");
    for (const auto& entry : references) {
      const auto kind = text(entry, "kind");
      if (kind != "twinRecording" && kind != "telemetry") throw std::invalid_argument("Unknown telemetry link kind.");
      const auto pathText = text(entry, "path", 4096);
      if (pathText.contains("://")) throw std::invalid_argument("Camera recording telemetry links must use local paths.");
      const auto local = (parent / util::pathFromUtf8(pathText)).lexically_normal();
      if (!fs::is_regular_file(local)) throw std::invalid_argument("Camera session telemetry link must name a local file.");
      settings.telemetry.push_back({{"kind", kind}, {"path", util::pathToUtf8(local)},
                                    {"clock", mappingJson(readMapping(entry.at("clock")))}});
    }
  }
  return settings;
}

std::optional<std::int64_t> add(std::int64_t a, std::int64_t b) {
  if ((b >= 0 && a > largest - b) || (b < 0 && a < smallest - b)) return {};
  return a + b;
}

std::optional<std::int64_t> distance(std::int64_t a, std::int64_t b) {
  if ((b >= 0 && a < smallest + b) || (b < 0 && a > largest + b)) return {};
  return a - b;
}

std::optional<std::int64_t> scale(std::int64_t ticks, TimeBase from, TimeBase to) {
  const auto result = static_cast<long double>(ticks) * from.numerator * to.denominator / from.denominator / to.numerator;
  // The strict upper bound also covers Windows, where long double rounds the
  // int64 upper bound to 2^63. Avoid converting a rounded overflow to int64.
  if (!std::isfinite(result) || result <= static_cast<long double>(smallest) || result >= static_cast<long double>(largest))
    return {};
  return std::llround(result);
}

constexpr TimeBase nanoClock{1, 1'000'000'000};

std::int64_t wallNs(WallClock::time_point time) { return std::chrono::duration_cast<Ns>(time.time_since_epoch()).count(); }

Json acquisitionJson(const std::optional<CameraAcquisitionTime>& acquisition) {
  if (!acquisition) return nullptr;
  const bool ros = acquisition->clock == CameraAcquisitionTime::Clock::Ros;
  return {{"clock", ros ? "ros" : "unix"}, {"nanoseconds", acquisition->nanoseconds},
          {"source", ros ? "rosHeader" : "rtcpSenderReport"}};
}

Json calibrationJson(const RosCameraSnapshot& snapshot) {
  const auto& c = snapshot.calibration;
  return {{"opticalFrame", snapshot.opticalFrame}, {"distortionModel", c.distortionModel},
      {"d", c.d}, {"k", c.k}, {"r", c.r}, {"p", c.p}, {"binningX", c.binningX}, {"binningY", c.binningY},
      {"roi", {{"xOffset", c.roi.xOffset}, {"yOffset", c.roi.yOffset}, {"width", c.roi.width},
               {"height", c.roi.height}, {"doRectify", c.roi.doRectify}}}};
}

class Quota {
 public:
  Quota(const Limits& limits, std::size_t tracks)
      : limit_(limits.maxBytes), allocation_(limits.segmentBytes + receiptLimit),
        base_((tracks + 2) * manifestLimit), segmentLimit_(limits.maxSegments),
        indexBudget_(util::trustedMetadata() ? limits.maxBytes : indexLimit) {}

  bool reserve() {
    const std::lock_guard lock(mutex_);
    if (segments_ + active_ >= segmentLimit_ || used_ + (active_ + 1) * allocation_ + base_ > limit_ ||
        index_ + (active_ + 1) * receiptLimit + base_ > indexBudget_)
      return false;
    ++active_;
    return true;
  }

  void finish(std::uint64_t media, std::uint64_t receipt) {
    const std::lock_guard lock(mutex_);
    --active_;
    used_ += media + receipt;
    index_ += receipt;
    if (receipt) ++segments_;
  }

  std::uint64_t committed() const { return used_; } // Read after all workers join.

 private:
  std::uint64_t limit_, allocation_, base_, segmentLimit_, indexBudget_;
  std::mutex mutex_;
  std::uint64_t active_{}, used_{}, index_{}, segments_{};
};

struct Frame {
  std::uint64_t id{};
  std::uint32_t width{}, height{};
  VideoSampleAspectRatio sampleAspectRatio;
  std::optional<std::int64_t> pts;
  std::optional<TimeBase> sourceBase;
  std::optional<std::uint64_t> sourceSequence, adapterReceive;
  std::optional<CameraAcquisitionTime> acquisition;
  std::optional<std::string> sourceSession, calibrationId;
  Json calibration;
  std::optional<VideoHardwareInfo> sourceDecodeHardware;
  std::int64_t hostUnix{}, hostRelative{};
  std::optional<std::int64_t> sessionNs;
  enum class MediaClock { Pts, Acquisition, Host } mediaClock{MediaClock::Host};
  std::int64_t mediaNs{};
  std::vector<std::uint8_t> rgba;
  std::optional<CameraH264Packet> packet;
};

struct SourceDecodeSpan {
  std::uint64_t firstFrameId;
  VideoHardwareInfo hardware;
};

struct Segment {
  std::uint32_t ordinal{};
  std::string basename, extension;
  fs::path stage;
  std::unique_ptr<VideoEncoder> encoder;
  std::unique_ptr<CameraPacketMuxer> muxer;
  std::uint32_t width{}, height{};
  VideoSampleAspectRatio sampleAspectRatio;
  std::optional<std::string> calibrationId;
  Json calibration, gapBefore, frames = Json::array();
  std::vector<SourceDecodeSpan> sourceDecodeSpans;
  TimeBase outputBase, encoderBase;
  std::int64_t nextEncoderPts{}, firstMediaNs{};
  std::optional<std::int64_t> firstNs, lastNs;
  Json clockDiscontinuities = Json::array();
  Json timelineGaps = Json::array();
  std::uint64_t mediaBytes{};
};

class TrackWriter {
 public:
  TrackWriter(const TrackSettings& settings, const Limits& limits, fs::path directory, Quota& quota, Clock::time_point start)
      : settings_(settings), limits_(limits), directory_(std::move(directory)), quota_(quota), start_(start) {}

  bool remux() const noexcept { return settings_.remux; }
  bool terminal() const noexcept { return terminal_.load(std::memory_order_relaxed); }

  void packet(CameraH264Packet packet) {
    if (!settings_.remux || terminal() || !packet.parameters) return;
    Frame sample{.width = packet.parameters->width, .height = packet.parameters->height,
        .pts = packet.pts, .sourceBase = packet.parameters->timeBase,
        .hostUnix = wallNs(packet.receivedWall), .hostRelative = std::chrono::duration_cast<Ns>(packet.received - start_).count(),
        .packet = std::move(packet)};
    if (sample.packet->acquired) sample.acquisition = CameraAcquisitionTime{CameraAcquisitionTime::Clock::Unix,
                                                                            wallNs(*sample.packet->acquired)};
    if (sample.packet->bytes.size() > limits_.maxBufferedBytes || !sample.pts) { discard(); return; }
    receive(std::move(sample));
  }

  void frame(const LiveCameraFrame& frame, std::span<const std::uint8_t> rgba, const RosCameraSnapshot* snapshot) {
    if (settings_.remux || terminal() || frame.received < start_) return;
    if (rgba.size() > limits_.maxBufferedBytes) { discard(); return; }
    Frame sample{.width = frame.width, .height = frame.height, .sampleAspectRatio = frame.sampleAspectRatio,
        .pts = frame.pts, .sourceBase = frame.timeBase,
        .adapterReceive = frame.adapterReceiveUnixNs, .acquisition = frame.acquisition,
        .sourceDecodeHardware = frame.decodeHardware,
        .hostUnix = wallNs(frame.receivedWall),
        .hostRelative = std::chrono::duration_cast<Ns>((snapshot ? Clock::now() : frame.received) - start_).count()};
    if (snapshot) {
      sample.sourceSession = snapshot->session;
      sample.sourceSequence = snapshot->sequence;
      sample.calibrationId = snapshot->calibrationId;
      sample.calibration = calibrationJson(*snapshot);
    }
    receive(std::move(sample), rgba);
  }

  void boundary() {
    if (terminal()) return;
    if (segment_) {
      if (appendPending(nullptr)) closeSegment("disconnected");
    }
    if (!boundaryPending_) ++generation_;
    boundaryPending_ = true;
    gapReason_ = "disconnected";
  }

  void close() {
    if (segment_) {
      if (appendPending(nullptr)) closeSegment("stop");
    }
    if (settings_.remux && !written_ && received_ && !limited_ && failure_.empty())
      failure_ = "No independently decodable Baseline H.264 segment was received. Select reencode for this camera.";
    closed_ = true;
    writeStatus();
  }

  void fail(std::string_view reason) noexcept {
    terminal_.store(true, std::memory_order_relaxed);
    try {
      ownedFailure_ = reason;
      failure_ = ownedFailure_;
    } catch (...) {
      failure_ = "Camera recording failed.";
    }
    if (segment_) {
      const auto media = segment_->mediaBytes;
      segment_.reset();
      quota_.finish(media, 0);
    }
    checkpointDevice_.reset();
    pending_.reset();
    try { writeStatus(); } catch (...) {}
  }

  void failEncoder(const VideoEncodeFailure& error) noexcept {
    if (segment_ && segment_->encoder) {
      try { failedEncodeHardware_ = segment_->encoder->hardware(); } catch (...) {}
    }
    fail(error.what());
  }

  Json status() const {
    Json snapshot = {{"state", !failure_.empty() ? "failed" : limited_ ? "limited" : closed_ ? "complete" : "recording"},
            {"detail", failure_.empty() ? limitDetail_ : failure_},
            {"observedFrames", received_}, {"discardedFrames", discarded_}, {"writtenFrames", written_},
            {"segments", segments_}, {"committedBytes", committedBytes_}, {"peakPendingBytes", peakPendingBytes_}};
    if (lastEncodeHardware_) snapshot["encodeHardware"] = videoHardwareTelemetry(*lastEncodeHardware_);
    if (failedEncodeHardware_) snapshot["failedEncodeHardware"] = videoHardwareTelemetry(*failedEncodeHardware_);
    if (lastSourceDecodeHardware_) snapshot["sourceDecodeHardware"] = videoHardwareTelemetry(*lastSourceDecodeHardware_);
    return snapshot;
  }

 private:
  void discard() { ++received_; ++discarded_; }

  void setLimit(std::string_view detail = "The archive reached its configured byte, index, or segment limit.") {
    checkpointDevice_.reset();
    limited_ = true;
    limitDetail_ = detail;
    terminal_.store(true, std::memory_order_relaxed);
  }

  void writeStatus() { util::writeFileAtomically(directory_ / "track.status.json", status().dump()); }

  void setClocks(Frame& frame) const {
    std::optional<std::int64_t> authored;
    const auto& clock = settings_.clock;
    if (clock.domain == Domain::HostReceive) authored = frame.hostRelative;
    if (frame.acquisition && ((clock.domain == Domain::Ros && frame.acquisition->clock == CameraAcquisitionTime::Clock::Ros) ||
        (clock.domain == Domain::Rtcp && frame.acquisition->clock == CameraAcquisitionTime::Clock::Unix)))
      authored = frame.acquisition->nanoseconds;
    if (authored) if (const auto delta = distance(*authored, clock.sourceAnchor)) frame.sessionNs = add(*delta, clock.sessionAnchor);
    if (frame.pts && frame.sourceBase && frame.sourceBase->numerator > 0 && frame.sourceBase->denominator > 0) {
      if (const auto ns = scale(*frame.pts, *frame.sourceBase, nanoClock)) {
        frame.mediaNs = *ns;
        frame.mediaClock = Frame::MediaClock::Pts;
        return;
      }
    }
    if (frame.acquisition) {
      frame.mediaNs = frame.acquisition->nanoseconds;
      frame.mediaClock = Frame::MediaClock::Acquisition;
    } else frame.mediaNs = frame.hostRelative;
  }

  std::int64_t gapLimit() const { return std::chrono::duration_cast<Ns>(settings_.feed.staleAfter).count(); }

  bool openSegment(const Frame& frame) {
    if (settings_.remux && !CameraPacketMuxer::canStart(*frame.packet)) return false;
    if (segments_ >= limits_.maxSegments || !quota_.reserve()) { setLimit(); return false; }
    segment_.emplace();
    auto& s = *segment_;
    s.ordinal = segments_ + 1;
    s.basename = std::format("segment-{:06}", s.ordinal);
    const bool mp4 = settings_.remux || settings_.encoding == VideoEncoding::H264Mp4;
    s.extension = mp4 ? ".mp4" : ".mkv";
    s.stage = directory_ / (s.basename + ".partial" + s.extension);
    s.width = frame.width;
    s.height = frame.height;
    s.sampleAspectRatio = frame.sampleAspectRatio;
    s.calibrationId = frame.calibrationId;
    s.calibration = frame.calibration;
    s.firstMediaNs = frame.mediaNs;
    if (settings_.remux) {
      s.muxer = std::make_unique<CameraPacketMuxer>(s.stage, *frame.packet->parameters, limits_.segmentBytes);
      s.outputBase = s.muxer->outputTimeBase();
    } else {
      s.encoderBase = mp4 ? TimeBase{1, 90'000} : TimeBase{1, 1000};
      try {
        s.encoder = std::make_unique<VideoEncoder>(s.stage, VideoEncoderSettings{.width = frame.width, .height = frame.height,
            .timeBase = s.encoderBase, .encoding = settings_.encoding, .maxOutputBytes = limits_.segmentBytes,
            .sampleAspectRatio = s.sampleAspectRatio}, &checkpointDevice_);
      } catch (const std::system_error&) {
        // Filesystem errors can include the staging path.
        throw;
      } catch (const std::invalid_argument& error) {
        throw EncoderInitializationError(error.what());
      } catch (const std::runtime_error& error) {
        throw EncoderInitializationError(error.what());
      }
      s.outputBase = s.encoder->outputTimeBase();
    }
    boundaryPending_ = false;
    return true;
  }

  void receive(Frame frame, std::span<const std::uint8_t> pixels = {}) {
    frame.id = ++received_;
    setClocks(frame);
    if (pending_) {
      const auto delta = distance(frame.mediaNs, pending_->mediaNs);
      const bool sameClock = frame.mediaClock == pending_->mediaClock && delta && *delta > 0;
      const bool sameFormat = frame.width == pending_->width && frame.height == pending_->height &&
          frame.sampleAspectRatio == pending_->sampleAspectRatio &&
          frame.calibrationId == pending_->calibrationId && frame.sourceSession == pending_->sourceSession &&
          (!frame.packet || frame.packet->parameters == pending_->packet->parameters);
      const auto sinceStart = distance(frame.mediaNs, segment_->firstMediaNs);
      const auto mappedDelta = frame.sessionNs && pending_->sessionNs ? distance(*frame.sessionNs, *pending_->sessionNs) : std::nullopt;
      const bool backstep = mappedDelta && *mappedDelta <= 0;
      const bool gap = sameClock && *delta > gapLimit();
      const bool checkpoint = sinceStart && *sinceStart >= std::int64_t(limits_.segmentMs) * 1'000'000 &&
          (!settings_.remux || CameraPacketMuxer::canStart(*frame.packet));
      const bool frameLimit = segment_->frames.size() + 1 >= limits_.maxFramesPerSegment;
      if (backstep) segment_->clockDiscontinuities.push_back({{"frameId", frame.id},
          {"previousSessionNs", *pending_->sessionNs}, {"candidateSessionNs", *frame.sessionNs}});
      const char* closeReason = !sameFormat ? "formatChange" : !sameClock ? "clockDiscontinuity" :
          gap ? "sourceGap" : checkpoint || frameLimit ? "checkpoint" : nullptr;
      if (!appendPending(sameClock ? &frame : nullptr)) { ++discarded_; return; }
      // Keep locally decodable video even if a mapped UTC or ROS clock steps.
      // A frame whose projected interval overlaps a committed one stays unaligned.
      if (backstep) frame.sessionNs.reset();
      if (closeReason) {
        closeSegment(closeReason);
        if (!sameFormat || !sameClock || gap) {
          ++generation_;
          gapReason_ = gap ? "sourceGap" : "clockDiscontinuity";
        }
      }
    }
    if (!segment_ && !openSegment(frame)) { ++discarded_; return; }
    if (!frame.packet) frame.rgba.assign(pixels.begin(), pixels.end());
    peakPendingBytes_ = std::max(peakPendingBytes_, frame.packet ? frame.packet->bytes.size() : frame.rgba.size());
    pending_ = std::move(frame);
  }

  bool appendPending(const Frame* next) {
    if (!pending_) return true;
    auto& s = *segment_;
    auto& frame = *pending_;
    auto interval = next ? distance(next->mediaNs, frame.mediaNs) : std::nullopt;
    const bool continuous = interval && *interval > 0 && *interval <= gapLimit();
    if (!continuous) interval = settings_.nominalNs;
    VideoEncoderTimestamp written;
    if (settings_.remux) {
      auto ticks = continuous && next->pts && frame.sourceBase && next->sourceBase &&
          next->sourceBase->numerator == frame.sourceBase->numerator && next->sourceBase->denominator == frame.sourceBase->denominator
          ? distance(*next->pts, *frame.pts) : std::nullopt;
      if (!ticks || *ticks <= 0) ticks = frame.packet->durationPts;
      if (!ticks || *ticks <= 0) ticks = scale(*interval, nanoClock, *frame.sourceBase);
      try {
        written = s.muxer->append(*frame.packet, std::max<std::int64_t>(1, ticks.value_or(1)));
      } catch (const std::length_error&) {
        if (s.frames.empty()) throw;
        ++discarded_;
        pending_.reset();
        closeSegment("limit");
        setLimit("The packet reached the camera segment byte limit. Earlier frames were finalized.");
        return false;
      }
    } else {
      // Encode in a muxer-representable grid. The index separately preserves
      // the original source clock and exact mapped session intervals.
      const auto elapsed = distance(frame.mediaNs, s.firstMediaNs).value_or(0);
      const auto occupied = add(elapsed, *interval);
      const auto end = occupied ? scale(*occupied, nanoClock, s.encoderBase) : std::nullopt;
      if (!end || s.nextEncoderPts == largest) throw std::runtime_error("Camera segment timestamp overflow.");
      const auto duration = std::max<std::int64_t>(1, *end - s.nextEncoderPts);
      written = s.encoder->append(frame.rgba, s.nextEncoderPts, duration);
      s.nextEncoderPts += duration;
    }

    const auto previousEnd = s.lastNs ? s.lastNs : lastPublishedEnd_;
    if (frame.sessionNs && previousEnd && *frame.sessionNs < *previousEnd) frame.sessionNs.reset();
    std::optional<std::int64_t> endNs;
    if (frame.sessionNs) {
      const auto mappedDelta = next && next->sessionNs ? distance(*next->sessionNs, *frame.sessionNs) : std::nullopt;
      const auto measured = mappedDelta && *mappedDelta > 0 && *mappedDelta <= gapLimit() ? *mappedDelta : settings_.nominalNs;
      endNs = add(*frame.sessionNs, measured);
      if (!endNs) frame.sessionNs.reset();
    }
    if (frame.sessionNs) {
      if (!s.firstNs) {
        s.firstNs = frame.sessionNs;
        if (previousEnd && *frame.sessionNs > *previousEnd)
          s.gapBefore = {{"startNs", *previousEnd}, {"endNs", *frame.sessionNs}, {"reason", gapReason_}};
        else if (!previousEnd && *frame.sessionNs > 0)
          s.gapBefore = {{"startNs", 0}, {"endNs", *frame.sessionNs}, {"reason", "notStarted"}};
      } else if (previousEnd && *frame.sessionNs > *previousEnd) {
        s.timelineGaps.push_back({{"startNs", *previousEnd}, {"endNs", *frame.sessionNs}, {"reason", "sourceGap"}});
      }
      s.lastNs = endNs;
    }
    Json index = {{"frameId", frame.id}, {"sourcePts", optionalJson(frame.pts)},
        {"sourceTimeBase", frame.sourceBase ? clockJson(*frame.sourceBase) : Json(nullptr)},
        {"sourceSequence", optionalJson(frame.sourceSequence)}, {"sourceSession", optionalJson(frame.sourceSession)},
        {"acquisition", acquisitionJson(frame.acquisition)}, {"adapterReceiveUnixNs", optionalJson(frame.adapterReceive)},
        {"hostReceiveUnixNs", frame.hostUnix}, {"hostRelativeNs", frame.hostRelative},
        {"outputPts", written.pts}, {"outputDurationPts", written.durationPts},
        {"sessionNs", optionalJson(frame.sessionNs)}, {"sessionEndNs", optionalJson(endNs)}};
    if (frame.packet) {
      index["sourceDts"] = optionalJson(frame.packet->dts);
      index["sourceKeyFrame"] = frame.packet->keyFrame;
    }
    s.frames.push_back(std::move(index));
    if (frame.sourceDecodeHardware &&
        (s.sourceDecodeSpans.empty() || s.sourceDecodeSpans.back().hardware != *frame.sourceDecodeHardware)) {
      s.sourceDecodeSpans.push_back({frame.id, std::move(*frame.sourceDecodeHardware)});
    }
    pending_.reset();
    return true;
  }

  void closeSegment(const char* closure) {
    auto& s = *segment_;
    if (s.encoder) s.encoder->finish();
    else s.muxer->finish();
    const auto media = s.basename + s.extension;
    const auto size = fs::file_size(s.stage);
    s.mediaBytes = size;
    auto receipt = Json{{"schema", "container.camera-segment"}, {"version", 1}, {"ordinal", s.ordinal}, {"media", media},
        {"timeBase", clockJson(s.outputBase)}, {"codec", s.extension == ".mp4" ? "h264" : "ffv1"},
        {"generation", generation_}, {"closure", closure}, {"width", s.width}, {"height", s.height},
        {"calibrationId", optionalJson(s.calibrationId)}, {"calibration", s.calibration},
        {"gapBefore", s.gapBefore}, {"gaps", std::move(s.timelineGaps)}, {"clockDiscontinuities", std::move(s.clockDiscontinuities)},
        {"frameCount", s.frames.size()}, {"mediaBytes", size}, {"frames", std::move(s.frames)}};
    if (s.encoder) {
      receipt["encodeHardware"] = videoHardwareTelemetry(s.encoder->hardware());
      receipt["sampleAspectRatio"] = {{"numerator", s.sampleAspectRatio.numerator},
                                      {"denominator", s.sampleAspectRatio.denominator}};
    }
    if (!s.sourceDecodeSpans.empty()) {
      auto& spans = receipt["sourceDecodeSpans"] = Json::array();
      for (const auto& span : s.sourceDecodeSpans) {
        spans.push_back({{"firstFrameId", span.firstFrameId}, {"hardware", videoHardwareTelemetry(span.hardware)}});
      }
    }
    const auto serialized = receipt.dump();
    if (size > limits_.segmentBytes || serialized.size() > receiptLimit)
      throw std::runtime_error("The finalized camera segment exceeds its reservation.");
    // The receipt commits the segment. Leave any partial or unreceipted media
    // visible to the archive reader as an incomplete tail on failure.
    namespace pub = util::publication;
    const auto destination = directory_ / media;
    const auto result = pub::publish(s.stage, destination, pub::Kind::File, pub::Mode::CreateNew,
                                     pub::Staging::Consume, pub::Durability::Visible);
    if (result.status != pub::Status::Published)
      throw fs::filesystem_error("publishing camera media", destination, result.error);
    util::writeFileAtomically(directory_ / (s.basename + ".json"), serialized, util::AtomicFilePublication::CreateNew);
    if (s.encoder) lastEncodeHardware_ = s.encoder->hardware();
    if (!s.sourceDecodeSpans.empty()) lastSourceDecodeHardware_ = std::move(s.sourceDecodeSpans.back().hardware);
    if (s.lastNs) lastPublishedEnd_ = s.lastNs;
    const auto bytes = size + serialized.size();
    committedBytes_ += bytes;
    written_ += receipt.at("frameCount").get<std::uint64_t>();
    ++segments_;
    quota_.finish(size, serialized.size());
    segment_.reset();
    if (std::string_view(closure) != "checkpoint") checkpointDevice_.reset();
    gapReason_ = "sourceGap";
    writeStatus();
  }

  const TrackSettings& settings_;
  const Limits& limits_;
  fs::path directory_;
  Quota& quota_;
  Clock::time_point start_;
  VideoEncoderDevice checkpointDevice_;
  std::optional<Segment> segment_;
  std::optional<VideoHardwareInfo> lastEncodeHardware_;
  std::optional<VideoHardwareInfo> failedEncodeHardware_;
  std::optional<VideoHardwareInfo> lastSourceDecodeHardware_;
  std::optional<Frame> pending_;
  std::optional<std::int64_t> lastPublishedEnd_;
  std::uint32_t segments_{};
  std::uint64_t generation_{1}, received_{}, discarded_{}, written_{}, committedBytes_{};
  std::size_t peakPendingBytes_{};
  const char* gapReason_{"sourceGap"};
  std::atomic<bool> terminal_{};
  bool limited_{}, boundaryPending_{}, closed_{};
  std::string ownedFailure_;
  std::string_view failure_, limitDetail_;
};

class Recorder final : public CameraFeedObserver {
 public:
  Recorder(const Settings& settings, fs::path directory)
      : settings_(settings), directory_(std::move(directory)), quota_(settings.limits, settings.tracks.size()) {
    if (!fs::create_directory(directory_)) throw std::invalid_argument("Choose a new camera session directory.");
    auto tracks = Json::array();
    for (const auto& track : settings_.tracks) {
      const auto name = std::format("track-{:03}", tracks.size());
      fs::create_directory(directory_ / name);
      writers_.push_back(std::make_unique<TrackWriter>(track, settings_.limits, directory_ / name, quota_, start_));
      tracks.push_back({{"robotId", track.feed.robotId}, {"cameraId", track.feed.cameraId},
          {"source", track.feed.source == CameraFeedSource::Rtsp ? "rtsp" : "ros2"},
          {"mode", track.remux ? "remux" : "reencode"}, {"directory", name}, {"clock", mappingJson(track.clock)}});
    }
    const auto& limit = settings_.limits;
    manifest_ = {{"schema", "container.camera-session"}, {"version", 1}, {"startedUnixNs", wallNs(startedWall_)},
        {"state", "recording"}, {"limits", {{"maxBytes", limit.maxBytes}, {"segmentBytes", limit.segmentBytes},
            {"segmentMs", limit.segmentMs}, {"maxFramesPerSegment", limit.maxFramesPerSegment},
            {"maxSegments", limit.maxSegments}, {"maxBufferedBytes", limit.maxBufferedBytes}}},
        {"tracks", std::move(tracks)}, {"telemetry", settings_.telemetry}};
    writeManifest(util::AtomicFilePublication::CreateNew);
  }

  bool wantsPackets(std::size_t feed) const noexcept override { return writers_[feed]->remux(); }
  void onPacket(std::size_t feed, CameraH264Packet&& packet) noexcept override {
    try { writers_[feed]->packet(std::move(packet)); }
    catch (...) { writers_[feed]->fail("Camera packet remux or segment publication failed."); }
  }
  void onFrame(std::size_t feed, const LiveCameraFrame& frame, std::span<const std::uint8_t> pixels,
               const RosCameraSnapshot* snapshot) noexcept override {
    try { writers_[feed]->frame(frame, pixels, snapshot); }
    catch (const EncoderInitializationError& error) { writers_[feed]->fail(error.what()); }
    catch (const VideoEncodeFailure& error) { writers_[feed]->failEncoder(error); }
    catch (...) { writers_[feed]->fail("Camera re-encoding or segment publication failed."); }
  }
  void onDiscontinuity(std::size_t feed) noexcept override {
    try { writers_[feed]->boundary(); }
    catch (const VideoEncodeFailure& error) { writers_[feed]->failEncoder(error); }
    catch (...) { writers_[feed]->fail("Could not finalize the camera segment after disconnect."); }
  }

  bool terminal() const { return std::ranges::all_of(writers_, [](const auto& writer) { return writer->terminal(); }); }

  Json finish() {
    auto summaries = Json::array();
    bool failed = false, limited = false, haveFrames = false;
    for (const auto& writer : writers_) {
      try { writer->close(); }
      catch (const VideoEncodeFailure& error) { writer->failEncoder(error); }
      catch (...) { writer->fail("Could not finalize the camera recording."); }
      auto status = writer->status();
      failed |= status.at("state") == "failed";
      limited |= status.at("state") == "limited";
      haveFrames |= status.at("writtenFrames").get<std::uint64_t>() > 0;
      summaries.push_back(std::move(status));
    }
    if (!haveFrames && !limited) failed = true;
    manifest_["state"] = failed ? "failed" : limited ? "limited" : "complete";
    manifest_["committedBytes"] = quota_.committed();
    manifest_["finishedUnixNs"] = wallNs(WallClock::now());
    writeManifest(util::AtomicFilePublication::ReplaceExisting);
    return {{"state", manifest_.at("state")}, {"session", util::pathToUtf8(directory_)},
            {"committedBytes", quota_.committed()}, {"tracks", std::move(summaries)}};
  }

 private:
  void writeManifest(util::AtomicFilePublication publication) const {
    const auto bytes = manifest_.dump();
    if (bytes.size() > manifestLimit) throw std::runtime_error("The camera session manifest exceeds its limit.");
    util::writeFileAtomically(directory_ / "session.json", bytes, publication);
  }

  const Settings& settings_;
  fs::path directory_;
  Quota quota_;
  Clock::time_point start_ = Clock::now();
  WallClock::time_point startedWall_ = WallClock::now();
  std::vector<std::unique_ptr<TrackWriter>> writers_;
  Json manifest_;
};

} // namespace

Json recordCameraSession(const fs::path& job, std::chrono::seconds duration, const fs::path& destination,
                         const std::function<bool()>& stop) {
  if (duration < 1s || duration > std::chrono::hours(24)) throw std::invalid_argument("Recording duration must be 1–86400 seconds.");
  const auto settings = readSettings(job);
  CameraFeedConfiguration feeds;
  for (const auto& track : settings.tracks) feeds.feeds.push_back(track.feed);
  const auto recorder = std::make_shared<Recorder>(settings, fs::absolute(destination));
  {
    LiveCameraFeeds sources(feeds, recorder);
    const auto deadline = Clock::now() + duration;
    while (Clock::now() < deadline && !(stop && stop()) && !recorder->terminal())
      std::this_thread::sleep_for(20ms);
  }
  return recorder->finish();
}

} // namespace container::video
