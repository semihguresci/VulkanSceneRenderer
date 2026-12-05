#include "Container/media/CameraSessionReader.h"

#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/media/VideoSampleAspectRatio.h"
#include "Container/utility/Platform.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
constexpr std::uint64_t kMaxReceiptBytes = 512 * 1024;
constexpr std::uint64_t kMaxIndexBytes = 32 * 1024 * 1024;
constexpr std::size_t kMaxTracks = 8;
constexpr std::uint64_t kMaxFramesPerSegment = 512;
constexpr std::uint64_t kMaxSegments = 1024;
constexpr auto kMaxUnsigned = (std::numeric_limits<std::uint64_t>::max)();
constexpr auto kMinSigned = (std::numeric_limits<std::int64_t>::min)();
constexpr auto kMaxSigned = (std::numeric_limits<std::int64_t>::max)();

[[noreturn]] void invalid(std::string_view message) {
  throw std::invalid_argument("Camera session: " + std::string(message));
}

void require(bool condition, std::string_view message) {
  if (!condition) invalid(message);
}

const Json& field(const Json& value, std::string_view key) {
  const auto found = value.find(key);
  if (found == value.end()) invalid("missing " + std::string(key));
  return *found;
}

std::string_view text(const Json& value, std::string_view name, std::size_t limit, bool emptyAllowed = false) {
  if (!value.is_string()) invalid(std::string(name) + " must be text");
  const auto& result = value.get_ref<const std::string&>();
  if ((!emptyAllowed && result.empty()) || result.size() > limit ||
      std::ranges::any_of(result, [](unsigned char ch) { return ch < 32 || ch == 127; }))
    invalid(std::string(name) + " exceeds text bounds or contains control characters");
  return result;
}

std::string_view choice(const Json& value, std::string_view name, std::initializer_list<std::string_view> choices) {
  const auto result = text(value, name, 32);
  if (std::ranges::find(choices, result) == choices.end()) invalid("unsupported " + std::string(name));
  return result;
}

std::uint64_t number(const Json& value, std::string_view name, std::uint64_t minimum = 0,
                     std::uint64_t maximum = kMaxUnsigned) {
  if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<std::int64_t>() < 0))
    invalid(std::string(name) + " must be an unsigned integer");
  const auto result = value.get<std::uint64_t>();
  if (result < minimum || result > maximum) invalid(std::string(name) + " is outside the supported range");
  return result;
}

std::int64_t signedNumber(const Json& value, std::string_view name) {
  require(value.is_number_integer(), std::string(name) + " must be an integer");
  if (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(kMaxSigned))
    invalid(std::string(name) + " exceeds the signed range");
  return value.get<std::int64_t>();
}

std::optional<std::int64_t> optionalSigned(const Json& value, std::string_view name) {
  return value.is_null() ? std::nullopt : std::optional{signedNumber(value, name)};
}

TimeBase readTimeBase(const Json& value) {
  constexpr auto maxTerm = (std::numeric_limits<std::int32_t>::max)();
  return {static_cast<std::int32_t>(number(field(value, "numerator"), "time base numerator", 1, maxTerm)),
          static_cast<std::int32_t>(number(field(value, "denominator"), "time base denominator", 1, maxTerm))};
}

VideoSampleAspectRatio readSampleAspectRatio(const Json& value) {
  constexpr auto maxTerm = (std::numeric_limits<std::int32_t>::max)();
  return {static_cast<std::int32_t>(number(field(value, "numerator"), "sample aspect numerator", 1, maxTerm)),
          static_cast<std::int32_t>(number(field(value, "denominator"), "sample aspect denominator", 1, maxTerm))};
}

std::uint64_t regularFileSize(const fs::path& path) {
  require(fs::is_regular_file(fs::symlink_status(path)), "missing or nonregular file " + util::pathToUtf8(path.filename()));
  return fs::file_size(path);
}

Json readIndex(const fs::path& path, std::uint64_t& indexBytes) {
  const auto size = regularFileSize(path);
  require(size && size <= kMaxReceiptBytes, "index file is empty or exceeds 512 KiB");
  require(size <= kMaxIndexBytes - indexBytes, "aggregate index exceeds 32 MiB");
  indexBytes += size;
  std::string bytes(static_cast<std::size_t>(size), '\0');
  std::ifstream input(path, std::ios::binary);
  require(bool(input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) &&
          input.peek() == std::char_traits<char>::eof() && !input.bad(), "index file changed while reading");
  require(bytes.find('\0') == std::string::npos, "index file contains a NUL byte");
  std::size_t events{};
  std::vector<std::set<std::string>> keys;
  const auto validate = [&](int depth, Json::parse_event_t event, Json& value) {
    require(depth <= 24 && ++events <= 200'000, "index document exceeds nesting or entry limits");
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::object_end) keys.pop_back();
    if (event == Json::parse_event_t::key)
      require(keys.back().insert(value.get<std::string>()).second, "duplicate JSON index property");
    return true;
  };
  try {
    auto result = Json::parse(bytes, validate);
    require(result.is_object(), "index document must be an object");
    return result;
  } catch (const Json::exception&) {
    invalid("malformed JSON index " + util::pathToUtf8(path.filename()));
  }
}

void schema(const Json& value, std::string_view expected) {
  require(text(field(value, "schema"), "schema", 64) == expected &&
          number(field(value, "version"), "version") == 1,
          "unsupported archive schema or version");
}

using ClockDomain = CameraSessionClockDomain;
struct ClockMapping {
  ClockDomain domain{};
  std::int64_t sourceAnchor{}, sessionAnchor{};
};

ClockMapping readClock(const Json& value) {
  const auto domain = choice(field(value, "domain"), "clock domain", {"hostReceive", "ros", "rtcp", "unmapped"});
  const bool unmapped = domain == "unmapped";
  (void)text(field(value, "provenance"), "clock provenance", 512, unmapped);
  const auto source = optionalSigned(field(value, "sourceAnchorNs"), "source clock anchor");
  const auto session = optionalSigned(field(value, "sessionAnchorNs"), "session clock anchor");
  if (unmapped) return {ClockDomain::Unmapped};
  require(source && session, "mapped clocks require both anchors");
  const auto kind = domain == "hostReceive" ? ClockDomain::HostReceive :
                    domain == "ros" ? ClockDomain::Ros : ClockDomain::Rtcp;
  return {kind, *source, *session};
}

std::optional<std::int64_t> safeAdd(std::int64_t a, std::int64_t b) {
  if ((b > 0 && a > kMaxSigned - b) || (b < 0 && a < kMinSigned - b)) return std::nullopt;
  return a + b;
}

std::optional<std::int64_t> safeSubtract(std::int64_t a, std::int64_t b) {
  if ((b > 0 && a < kMinSigned + b) || (b < 0 && a > kMaxSigned + b)) return std::nullopt;
  return a - b;
}

std::optional<std::int64_t> mapTimestamp(std::int64_t source, ClockMapping clock) {
  // Choose an order that avoids an overflowing intermediate when the final
  // signed result is representable (the two anchors can have opposite signs).
  if (const auto relative = safeSubtract(source, clock.sourceAnchor)) return safeAdd(*relative, clock.sessionAnchor);
  if (const auto sum = safeAdd(source, clock.sessionAnchor)) return safeSubtract(*sum, clock.sourceAnchor);
  if (const auto offset = safeSubtract(clock.sessionAnchor, clock.sourceAnchor)) return safeAdd(source, *offset);
  return std::nullopt;
}

struct Bounds {
  std::int64_t start{}, end{};
};

Json rangeJson(Bounds range) { return {{"startNs", range.start}, {"endNs", range.end}}; }

struct Gap {
  Bounds range;
  Json metadata;
};

struct SourceDecodeSpan {
  std::uint64_t firstFrameId{};
  VideoHardwareInfo hardware;
};

struct Segment {
  Json metadata;
  fs::path media;
  std::string relativeMedia;
  TimeBase timeBase;
  std::size_t firstFrame{}, frameCount{};
  int64_t firstPts{};
  std::optional<int64_t> mediaBeginNs;
  std::vector<SourceDecodeSpan> sourceDecodeSpans;
  std::optional<VideoSampleAspectRatio> sampleAspectRatio;

  [[nodiscard]] const VideoHardwareInfo* sourceDecodeHardware(std::uint64_t frameId) const {
    const auto next = std::ranges::upper_bound(sourceDecodeSpans, frameId, {}, &SourceDecodeSpan::firstFrameId);
    return next == sourceDecodeSpans.begin() ? nullptr : &std::prev(next)->hardware;
  }
};

struct IndexedFrame {
  Bounds range;
  std::size_t segment{}, frame{};
};

struct Track {
  CameraSessionTrackId id;
  Json metadata;
  ClockMapping clock;
  std::vector<Segment> segments;
  std::vector<IndexedFrame> intervals;
  std::vector<Gap> gaps;
  std::size_t frameCount{};
  std::optional<int64_t> mediaEndNs{0};
};

std::optional<int64_t> mediaPosition(const Segment& segment, int64_t pts) {
  if (!segment.mediaBeginNs || pts < segment.firstPts) return std::nullopt;
  // Use ceiling for interval boundaries on the integer-nanosecond grid.
  // Divide before multiplying so this also works with signed PTS extremes
  // and a large time-base denominator without compiler-specific integers.
  const auto ticks = uint64_t(pts) - uint64_t(segment.firstPts);
  const auto divisor = uint64_t(segment.timeBase.denominator);
  const auto multiplier = uint64_t(segment.timeBase.numerator) * 1'000'000'000;
  const auto whole = ticks / divisor;
  const auto remainder = ticks % divisor;
  const auto fraction = remainder * (multiplier % divisor);
  const auto sub = remainder * (multiplier / divisor) + fraction / divisor + (fraction % divisor != 0);
  const auto budget = kMaxSigned - uint64_t(*segment.mediaBeginNs);
  if (sub > budget || whole > (budget - sub) / multiplier) return std::nullopt;
  return *segment.mediaBeginNs + static_cast<int64_t>(whole * multiplier + sub);
}

struct ArchiveLimits {
  std::uint64_t maxBytes{}, segmentBytes{}, maxFrames{}, maxSegments{};
};

struct ArchiveUsage {
  std::uint64_t bytes{}, segments{}, indexBytes{};
};

std::string_view segmentSuffix(std::string_view name, std::uint32_t& ordinal) {
  constexpr std::string_view prefix = "segment-";
  if (!name.starts_with(prefix) || name.size() <= prefix.size() + 6) return {};
  const auto digits = name.substr(prefix.size(), 6);
  const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), ordinal);
  if (error != std::errc{} || end != digits.data() + digits.size() || ordinal == 0) return {};
  return name.substr(prefix.size() + digits.size());
}

struct TrackChronology {
  std::optional<std::uint64_t> frameId, generation;
  std::optional<std::int64_t> mappedEnd;
};

std::optional<std::int64_t> sourceTime(const Json& frame, ClockDomain domain, std::int64_t hostRelative) {
  const auto& acquisition = field(frame, "acquisition");
  std::optional<std::int64_t> timestamp;
  if (!acquisition.is_null()) {
    const auto clock = choice(field(acquisition, "clock"), "acquisition clock", {"ros", "unix"});
    const auto nanoseconds = signedNumber(field(acquisition, "nanoseconds"), "acquisition timestamp");
    if ((domain == ClockDomain::Ros && clock == "ros") || (domain == ClockDomain::Rtcp && clock == "unix"))
      timestamp = nanoseconds;
  }
  if (domain == ClockDomain::HostReceive) return hostRelative;
  return timestamp;
}

std::optional<Bounds> readFrame(const Json& frame, ClockMapping clock, TrackChronology& chronology,
                                std::optional<std::int64_t>& outputPrevious) {
  const auto frameId = number(field(frame, "frameId"), "frameId", 1);
  require(!chronology.frameId || frameId > *chronology.frameId, "frame IDs must increase within a track");
  chronology.frameId = frameId;
  const auto sourcePts = optionalSigned(field(frame, "sourcePts"), "source PTS");
  const auto& sourceBase = field(frame, "sourceTimeBase");
  require(!sourcePts || !sourceBase.is_null(), "source PTS requires a time base");
  if (!sourceBase.is_null()) (void)readTimeBase(sourceBase);
  const auto& sequence = field(frame, "sourceSequence");
  if (!sequence.is_null()) (void)number(sequence, "source sequence");
  const auto& session = field(frame, "sourceSession");
  if (!session.is_null()) (void)text(session, "source session", 128);
  const auto& adapter = field(frame, "adapterReceiveUnixNs");
  if (!adapter.is_null()) (void)number(adapter, "adapter receive time");
  (void)signedNumber(field(frame, "hostReceiveUnixNs"), "host receive time");
  const auto hostRelative = signedNumber(field(frame, "hostRelativeNs"), "host relative time");
  const auto pts = signedNumber(field(frame, "outputPts"), "output PTS");
  const auto duration = number(field(frame, "outputDurationPts"), "output PTS duration", 1, kMaxSigned);
  require(safeAdd(pts, static_cast<std::int64_t>(duration)).has_value(), "output PTS interval overflows");
  require(!outputPrevious || pts > *outputPrevious, "output PTS must increase within a segment");
  outputPrevious = pts;
  const auto source = sourceTime(frame, clock.domain, hostRelative);
  const auto start = optionalSigned(field(frame, "sessionNs"), "session frame start");
  const auto end = optionalSigned(field(frame, "sessionEndNs"), "session frame end");
  require(start.has_value() == end.has_value() && (!start || source),
          "frame interval disagrees with clock mapping availability");
  if (!start) return std::nullopt;
  require(start == mapTimestamp(*source, clock) && *start < *end, "frame interval disagrees with its clock mapping");
  require(!chronology.mappedEnd || *start >= *chronology.mappedEnd, "overlapping or reversed session frame intervals");
  chronology.mappedEnd = end;
  return Bounds{*start, *end};
}

VideoHardwareInfo readSourceDecodeHardware(const Json& value) {
  const auto backend = choice(field(value, "backend"), "source decode backend", {"software", "vulkan", "cuda"});
  VideoHardwareInfo hardware;
  if (backend == "vulkan") hardware.backend = VideoHardwareBackend::Vulkan;
  if (backend == "cuda") hardware.backend = VideoHardwareBackend::Cuda;
  hardware.device = text(field(value, "device"), "source decode device", kMaxReceiptBytes, true);
  hardware.reason = text(field(value, "reason"), "source decode reason", kMaxReceiptBytes, true);
  hardware.surfaceLimit = static_cast<std::uint32_t>(number(field(value, "surfaceLimit"), "source decode surface limit",
      0, (std::numeric_limits<std::uint32_t>::max)()));
  if (const auto found = value.find("vulkanDeviceUuid"); found != value.end()) {
    const auto uuid = text(*found, "source decode Vulkan device UUID", 36);
    bool nonzero = false;
    require(uuid.size() == 36, "invalid source decode Vulkan device UUID");
    for (std::size_t i = 0; i < uuid.size(); ++i) {
      const auto ch = uuid[i];
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        require(ch == '-', "invalid source decode Vulkan device UUID");
      } else {
        require((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'), "invalid source decode Vulkan device UUID");
        nonzero |= ch != '0';
      }
    }
    require(nonzero, "invalid source decode Vulkan device UUID");
    hardware.vulkanDeviceUuid = uuid;
  }
  return hardware;
}

std::vector<SourceDecodeSpan> readSourceDecodeSpans(const Json& receipt, const Json& frames, bool rtspReencode) {
  std::vector<SourceDecodeSpan> spans;
  const auto entries = receipt.find("sourceDecodeSpans");
  if (entries == receipt.end()) return spans;
  require(rtspReencode, "source decode spans require an RTSP reencode track");
  require(entries->is_array() && !entries->empty() && entries->size() <= frames.size(), "invalid source decode span list");
  spans.reserve(entries->size());
  auto frame = frames.begin();
  for (const auto& entry : *entries) {
    const auto id = number(field(entry, "firstFrameId"), "source decode span frame ID", 1);
    if (spans.empty()) {
      require(frame->at("frameId") == id, "source decode spans must start at the first committed frame");
    } else {
      require(id > spans.back().firstFrameId, "source decode span frame IDs must increase");
      while (frame != frames.end() && frame->at("frameId").get<std::uint64_t>() < id) ++frame;
      require(frame != frames.end() && frame->at("frameId") == id, "source decode span must start at a committed frame");
    }
    spans.push_back({id, readSourceDecodeHardware(field(entry, "hardware"))});
  }
  return spans;
}

void readSegment(Track& track, const fs::path& directory, const fs::path& path, std::uint32_t ordinal,
                 const ArchiveLimits& limits, ArchiveUsage& usage, TrackChronology& chronology, bool rtspReencode) {
  require(usage.segments < limits.maxSegments, "archive exceeds the declared segment limit");
  auto receipt = readIndex(path, usage.indexBytes);
  schema(receipt, "container.camera-segment");
  require(number(field(receipt, "ordinal"), "segment ordinal", 1, kMaxSegments) == ordinal,
          "segment receipt ordinal differs from its filename");
  const auto codec = choice(field(receipt, "codec"), "segment codec", {"h264", "ffv1"});
  const auto media = std::format("segment-{:06}.{}", ordinal, codec == "h264" ? "mp4" : "mkv");
  require(field(receipt, "media") == media, "segment media filename is not canonical");
  const auto mediaPath = directory / media;
  const auto size = number(field(receipt, "mediaBytes"), "segment media bytes", 1, limits.segmentBytes);
  require(size == regularFileSize(mediaPath), "committed segment size differs from its receipt");
  require(size <= limits.maxBytes - usage.bytes, "archive exceeds the declared media byte limit");
  const auto generation = number(field(receipt, "generation"), "segment generation");
  require(!chronology.generation || generation >= *chronology.generation, "segment generations moved backwards");
  chronology.generation = generation;
  (void)choice(field(receipt, "closure"), "segment closure",
               {"checkpoint", "disconnected", "sourceGap", "formatChange", "clockDiscontinuity", "stop", "limit"});
  const auto width = number(field(receipt, "width"), "segment width", 1, 8192);
  const auto height = number(field(receipt, "height"), "segment height", 1, 8192);
  require(width * height <= 16'777'216, "committed segment exceeds the frame pixel limit");
  const auto aspect = receipt.find("sampleAspectRatio");
  const auto sampleAspectRatio = aspect == receipt.end() ? std::nullopt : std::optional{readSampleAspectRatio(*aspect)};
  const auto& calibrationId = field(receipt, "calibrationId");
  if (!calibrationId.is_null()) (void)text(calibrationId, "calibration ID", 128);
  const auto& calibration = field(receipt, "calibration");
  require(calibration.is_null() || (!calibrationId.is_null() && calibration.is_object()),
          "segment calibration requires an identity and an object");
  const auto base = readTimeBase(field(receipt, "timeBase"));
  const auto& frames = field(receipt, "frames");
  const auto count = number(field(receipt, "frameCount"), "frame count", 1, limits.maxFrames);
  require(frames.is_array() && count == frames.size(), "segment frame count differs from its index");
  const auto precedingEnd = chronology.mappedEnd;
  const auto precedingIntervalCount = track.intervals.size();
  std::optional<std::int64_t> segmentStart, outputPrevious;
  for (std::size_t index = 0; index < frames.size(); ++index) {
    if (const auto range = readFrame(frames[index], track.clock, chronology, outputPrevious)) {
      if (!segmentStart) segmentStart = range->start;
      track.intervals.push_back({*range, track.segments.size(), index});
    }
  }
  const auto& gap = field(receipt, "gapBefore");
  if (!gap.is_null()) {
    const Bounds range{signedNumber(field(gap, "startNs"), "gap start"),
                       signedNumber(field(gap, "endNs"), "gap end")};
    (void)choice(field(gap, "reason"), "gap reason", {"notStarted", "disconnected", "sourceGap", "clockDiscontinuity"});
    require(segmentStart && range.start < range.end && range.end <= *segmentStart &&
            (!precedingEnd || range.start >= *precedingEnd), "declared gap overlaps a mapped frame interval");
    track.gaps.push_back({range, gap});
  }
  if (receipt.contains("gaps")) {
    const auto& internal = receipt.at("gaps");
    require(internal.is_array() && internal.size() < frames.size(), "invalid in-segment gap list");
    const auto intervals = std::span(track.intervals).subspan(precedingIntervalCount);
    std::optional<std::int64_t> previousGapEnd;
    for (const auto& entry : internal) {
      const Bounds range{signedNumber(field(entry, "startNs"), "gap start"),
                         signedNumber(field(entry, "endNs"), "gap end")};
      (void)choice(field(entry, "reason"), "gap reason", {"sourceGap", "clockDiscontinuity"});
      const auto following = std::ranges::lower_bound(intervals, range.end, {},
          [](const IndexedFrame& frame) { return frame.range.start; });
      require(range.start < range.end && (!previousGapEnd || range.start >= *previousGapEnd) &&
              following != intervals.begin() && following != intervals.end() &&
              following->range.start == range.end && std::prev(following)->range.end == range.start,
              "in-segment gap does not match adjacent availability intervals");
      track.gaps.push_back({range, entry});
      previousGapEnd = range.end;
    }
  }
  usage.bytes += size;
  ++usage.segments;
  const auto firstPts = signedNumber(frames.front().at("outputPts"), "first output PTS");
  const auto lastPts = signedNumber(frames.back().at("outputPts"), "last output PTS");
  const auto lastDuration = signedNumber(frames.back().at("outputDurationPts"), "last output PTS duration");
  auto sourceDecodeSpans = readSourceDecodeSpans(receipt, frames, rtspReencode);
  track.segments.push_back({std::move(receipt), mediaPath, util::pathToUtf8(directory.filename()) + "/" + media, base,
                            track.frameCount, static_cast<std::size_t>(count), firstPts, track.mediaEndNs,
                            std::move(sourceDecodeSpans), sampleAspectRatio});
  track.mediaEndNs = mediaPosition(track.segments.back(), lastPts + lastDuration);
  track.frameCount += static_cast<std::size_t>(count);
}

Track readTrack(const Json& value, const fs::path& root, std::size_t index, const ArchiveLimits& limits,
                ArchiveUsage& usage, std::vector<std::string>& incomplete) {
  Track track;
  track.metadata = value;
  track.id = {std::string(text(field(value, "robotId"), "robot ID", 128)),
              std::string(text(field(value, "cameraId"), "camera ID", 128))};
  const auto source = choice(field(value, "source"), "camera source", {"rtsp", "ros2"});
  const auto mode = choice(field(value, "mode"), "recording mode", {"remux", "reencode"});
  require(mode != "remux" || source == "rtsp", "remux is available only for RTSP tracks");
  track.clock = readClock(field(value, "clock"));
  const auto basename = std::format("track-{:03}", index);
  require(field(value, "directory") == basename, "track directory is not canonical");
  const auto directory = root / basename;
  require(fs::is_directory(fs::symlink_status(directory)) && fs::canonical(directory).parent_path() == root,
          "track directory is not a local archive directory");
  std::vector<std::pair<std::uint32_t, fs::path>> receipts;
  std::set<std::string> media;
  std::size_t entries{};
  for (const auto& entry : fs::directory_iterator(directory)) {
    require(++entries <= kMaxSegments * 4, "track directory exceeds the file entry limit");
    const auto filename = util::pathToUtf8(entry.path().filename());
    std::uint32_t ordinal{};
    const auto suffix = segmentSuffix(filename, ordinal);
    if (suffix == ".json") receipts.emplace_back(ordinal, entry.path());
    else if (suffix == ".mp4" || suffix == ".mkv") media.insert(filename);
    else if (suffix == ".partial.mp4" || suffix == ".partial.mkv") incomplete.push_back(basename + "/" + filename);
  }
  std::ranges::sort(receipts);
  TrackChronology chronology;
  for (const auto& [ordinal, path] : receipts) {
    require(ordinal == track.segments.size() + 1, "committed segment ordinals are not contiguous");
    readSegment(track, directory, path, ordinal, limits, usage, chronology, source == "rtsp" && mode == "reencode");
    media.erase(util::pathToUtf8(track.segments.back().media.filename()));
  }
  for (const auto& orphan : media) incomplete.push_back(basename + "/" + orphan);
  const auto status = directory / "track.status.json";
  if (fs::exists(fs::symlink_status(status))) {
    std::uint64_t statusBytes{};
    track.metadata["recordingStatus"] = readIndex(status, statusBytes);
  }
  return track;
}

Json availableRanges(const Track& track) {
  Json result = Json::array();
  std::optional<Bounds> current;
  for (const auto& frame : track.intervals) {
    if (current && current->end == frame.range.start) {
      current->end = frame.range.end;
    } else {
      if (current) result.push_back(rangeJson(*current));
      current = frame.range;
    }
  }
  if (current) result.push_back(rangeJson(*current));
  return result;
}

auto intervalAfter(const Track& track, int64_t time) {
  return std::ranges::upper_bound(track.intervals, time, {}, [](const IndexedFrame& frame) {
    return frame.range.start;
  });
}

const IndexedFrame* frameAt(const Track& track, std::int64_t time) {
  const auto candidate = intervalAfter(track, time);
  if (candidate == track.intervals.begin()) return nullptr;
  const auto& frame = *std::prev(candidate);
  return time < frame.range.end ? &frame : nullptr;
}

CameraTimelineStatus timelineStatus(const Track& track, const IndexedFrame* frame, std::int64_t time) {
  if (frame) return CameraTimelineStatus::Available;
  if (track.segments.empty()) return CameraTimelineStatus::Empty;
  if (track.intervals.empty()) return CameraTimelineStatus::Unsynchronized;
  if (time < track.intervals.front().range.start) return CameraTimelineStatus::NotStarted;
  if (time >= track.intervals.back().range.end) return CameraTimelineStatus::Ended;
  return CameraTimelineStatus::Gap;
}

std::string_view sampleStatus(CameraTimelineStatus status) {
  switch (status) {
    case CameraTimelineStatus::Empty: return "empty";
    case CameraTimelineStatus::Unsynchronized: return "unsynchronized";
    case CameraTimelineStatus::NotStarted: return "notStarted";
    case CameraTimelineStatus::Available: return "available";
    case CameraTimelineStatus::Gap: return "gap";
    case CameraTimelineStatus::Ended: return "ended";
  }
  return "empty";
}

std::size_t segmentIndex(const Track& track, std::size_t index) {
  return static_cast<std::size_t>(std::ranges::upper_bound(track.segments, index, {}, &Segment::firstFrame) -
                                  track.segments.begin() - 1);
}

CameraSessionFrameRef frameRef(const Segment& segment, std::size_t segmentIndex, std::size_t relativeIndex) {
  const auto& row = segment.metadata.at("frames")[relativeIndex];
  const auto id = number(row.at("frameId"), "frame ID");
  const auto pts = signedNumber(row.at("outputPts"), "output PTS");
  const auto duration = signedNumber(row.at("outputDurationPts"), "output PTS duration");
  const auto* hardware = segment.sourceDecodeHardware(id);
  return {.frameIndex = segment.firstFrame + relativeIndex, .segmentOrdinal = static_cast<uint32_t>(segmentIndex + 1),
          .frameId = id, .outputPts = pts,
          .outputDurationPts = duration, .timeBase = segment.timeBase,
          .sessionNs = optionalSigned(row.at("sessionNs"), "session frame start"),
          .sessionEndNs = optionalSigned(row.at("sessionEndNs"), "session frame end"),
          .mediaNs = mediaPosition(segment, pts), .mediaEndNs = mediaPosition(segment, pts + duration),
          .sourceDecodeHardware = hardware ? std::optional{*hardware} : std::nullopt};
}

int64_t mapMediaInterval(Bounds session, Bounds media, int64_t time) {
  if (media.end <= media.start) return media.start;
  const auto sessionOffset = static_cast<uint64_t>(time) - static_cast<uint64_t>(session.start);
  const auto sessionDuration = static_cast<uint64_t>(session.end) - static_cast<uint64_t>(session.start);
  const auto mediaDuration = media.end - media.start;
  const auto offset = static_cast<long double>(sessionOffset) * mediaDuration / sessionDuration;
  // Rounding near the end must stay inside the half-open media interval.
  return offset >= static_cast<long double>(mediaDuration) ? media.end - 1 : media.start + static_cast<int64_t>(offset);
}

std::unique_ptr<VideoDecoder> openIndexed(const Segment& segment, std::stop_token stop) {
  require(regularFileSize(segment.media) == number(field(segment.metadata, "mediaBytes"), "segment media bytes"),
          "committed segment changed after opening the archive");
  auto decoder = std::make_unique<VideoDecoder>(segment.media, stop);
  const auto actual = decoder->description().timeBase;
  require(std::int64_t(actual.numerator) * segment.timeBase.denominator ==
              std::int64_t(segment.timeBase.numerator) * actual.denominator,
          "decoded stream time base differs from its segment receipt");
  return decoder;
}

VideoFrame checkedFrame(std::optional<VideoFrame> frame, const Segment& segment, std::int64_t pts) {
  require(frame && frame->pts == pts, "decoded segment did not present the exact indexed output PTS");
  require(frame->width == number(field(segment.metadata, "width"), "segment width") &&
          frame->height == number(field(segment.metadata, "height"), "segment height"),
          "decoded frame dimensions differ from its segment receipt");
  // The muxer can round or omit a near-square aspect ratio. Use the exact source ratio if indexed.
  if (segment.sampleAspectRatio)
    frame->displayAspectRatio = segment.sampleAspectRatio->displayAspect(frame->width, frame->height);
  return std::move(*frame);
}

} // namespace

std::optional<int64_t> CameraSessionFrameRef::mediaTimeAtSession(int64_t sessionNanoseconds) const {
  if (!sessionNs || !sessionEndNs || !mediaNs || !mediaEndNs ||
      sessionNanoseconds < *sessionNs || sessionNanoseconds >= *sessionEndNs) return {};
  return mapMediaInterval({*sessionNs, *sessionEndNs}, {*mediaNs, *mediaEndNs}, sessionNanoseconds);
}

struct CameraSessionReader::Impl {
  explicit Impl(const fs::path& directory) {
    require(!directory.empty(), "choose a session archive directory");
    const auto root = fs::canonical(directory);
    require(fs::is_directory(root), "archive is not a directory");
    ArchiveUsage usage;
    std::uint64_t manifestBytes{};
    manifest = readIndex(root / "session.json", manifestBytes);
    schema(manifest, "container.camera-session");
    (void)signedNumber(field(manifest, "startedUnixNs"), "session start");
    (void)choice(field(manifest, "state"), "session state", {"recording", "complete", "limited", "failed"});
    const auto& settings = field(manifest, "limits");
    const ArchiveLimits limits{number(field(settings, "maxBytes"), "archive bytes", 1),
                               number(field(settings, "segmentBytes"), "segment bytes", 1),
                               number(field(settings, "maxFramesPerSegment"), "segment frames", 1, kMaxFramesPerSegment),
                               number(field(settings, "maxSegments"), "archive segments", 1, kMaxSegments)};
    (void)number(field(settings, "segmentMs"), "segment duration limit", 1);
    (void)number(field(settings, "maxBufferedBytes"), "frame buffer bytes", 1);
    const auto& links = field(manifest, "telemetry");
    require(links.is_array() && links.size() <= 32, "telemetry links must be a bounded array");
    for (const auto& link : links) {
      (void)choice(field(link, "kind"), "telemetry kind", {"twinRecording", "telemetry"});
      const auto path = text(field(link, "path"), "telemetry path", 4096);
      require(!path.contains("://"), "telemetry links must be local references");
      (void)readClock(field(link, "clock"));
    }
    const auto& listed = field(manifest, "tracks");
    require(listed.is_array() && !listed.empty() && listed.size() <= kMaxTracks, "expected one to eight camera tracks");
    for (std::size_t index = 0; index < listed.size(); ++index) {
      auto track = readTrack(listed[index], root, index, limits, usage, incomplete);
      require(std::ranges::find(tracks, track.id, &Track::id) == tracks.end(), "duplicate robot and camera identity");
      CameraSessionTrackInfo info{.id = track.id, .frameCount = track.frameCount,
                                  .hasClockMapping = track.clock.domain != ClockDomain::Unmapped,
                                  .firstSessionNs = {}, .endSessionNs = {}, .mediaEndNs = track.mediaEndNs,
                                  .clock = {track.clock.domain, track.clock.sourceAnchor, track.clock.sessionAnchor}};
      if (!track.intervals.empty()) {
        info.firstSessionNs = track.intervals.front().range.start;
        info.endSessionNs = track.intervals.back().range.end;
      }
      summary.push_back(std::move(info));
      tracks.push_back(std::move(track));
    }
    std::ranges::sort(incomplete);
  }

  Json manifest;
  std::vector<Track> tracks;
  std::vector<CameraSessionTrackInfo> summary;
  std::vector<std::string> incomplete;
};

CameraSessionReader::CameraSessionReader(const fs::path& directory) : impl_(std::make_unique<Impl>(directory)) {}
CameraSessionReader::~CameraSessionReader() = default;

std::span<const CameraSessionTrackInfo> CameraSessionReader::tracks() const noexcept { return impl_->summary; }

bool CameraSessionReader::finalized() const {
  return impl_->manifest.at("state") != "recording";
}

std::vector<fs::path> CameraSessionReader::committedFiles() const {
  std::vector<fs::path> files;
  for (const auto& track : impl_->tracks)
    for (const auto& segment : track.segments) {
      auto media = util::pathFromUtf8(segment.relativeMedia);
      auto receipt = media;
      receipt.replace_extension(".json");
      files.push_back(std::move(receipt));
      files.push_back(std::move(media));
    }
  return files;
}

std::optional<CameraSessionFrameRef> CameraSessionReader::frame(std::size_t trackIndex, std::size_t frameIndex) const {
  if (trackIndex >= impl_->tracks.size()) return std::nullopt;
  const auto& track = impl_->tracks[trackIndex];
  if (frameIndex >= track.frameCount) return std::nullopt;
  const auto index = segmentIndex(track, frameIndex);
  const auto& segment = track.segments[index];
  return frameRef(segment, index, frameIndex - segment.firstFrame);
}

CameraSessionTimelineSample CameraSessionReader::at(std::size_t trackIndex, int64_t sessionNanoseconds) const {
  if (trackIndex >= impl_->tracks.size()) return {};
  const auto& track = impl_->tracks[trackIndex];
  const auto* indexed = frameAt(track, sessionNanoseconds);
  return {timelineStatus(track, indexed, sessionNanoseconds),
          indexed ? std::optional{frameRef(track.segments[indexed->segment], indexed->segment, indexed->frame)} : std::nullopt};
}

CameraSessionTimelineSample CameraSessionReader::atMedia(std::size_t trackIndex, int64_t mediaNanoseconds) const {
  if (trackIndex >= impl_->tracks.size()) return {};
  const auto& track = impl_->tracks[trackIndex];
  if (track.segments.empty()) return {};
  if (!track.mediaEndNs) return {CameraTimelineStatus::Unsynchronized, {}};
  if (mediaNanoseconds < 0) return {CameraTimelineStatus::NotStarted, {}};
  if (mediaNanoseconds >= *track.mediaEndNs) return {CameraTimelineStatus::Ended, {}};
  const auto afterSegment = std::ranges::upper_bound(track.segments, mediaNanoseconds, {},
      [](const Segment& segment) { return *segment.mediaBeginNs; });
  const auto segment = std::prev(afterSegment);
  const auto& frames = segment->metadata.at("frames");
  const auto afterFrame = std::ranges::upper_bound(frames, mediaNanoseconds, {}, [&](const Json& row) {
    return *mediaPosition(*segment, signedNumber(row.at("outputPts"), "output PTS"));
  });
  auto selected = frameRef(*segment, static_cast<std::size_t>(segment - track.segments.begin()),
                           static_cast<std::size_t>(afterFrame - frames.begin() - 1));
  if (!selected.mediaEndNs || mediaNanoseconds >= *selected.mediaEndNs)
    return {CameraTimelineStatus::Gap, {}, selected.frameIndex};
  return {CameraTimelineStatus::Available, selected};
}

std::optional<int64_t> CameraSessionReader::mediaTimeForSession(std::size_t trackIndex, int64_t sessionNanoseconds) const {
  if (trackIndex >= impl_->tracks.size()) return {};
  const auto& track = impl_->tracks[trackIndex];
  if (!track.mediaEndNs || track.intervals.empty()) return {};
  const auto next = intervalAfter(track, sessionNanoseconds);
  if (next == track.intervals.begin()) return 0;
  const auto& previous = *std::prev(next);
  if (sessionNanoseconds < previous.range.end)
    return frameRef(track.segments[previous.segment], previous.segment, previous.frame).mediaTimeAtSession(sessionNanoseconds);
  if (next == track.intervals.end()) return track.mediaEndNs;

  const auto before = frameRef(track.segments[previous.segment], previous.segment, previous.frame);
  const auto after = frameRef(track.segments[next->segment], next->segment, next->frame);
  // Only adjacent media frames can establish that both clocks are in a gap.
  if (after.frameIndex - before.frameIndex == 1 && before.mediaEndNs && after.mediaNs &&
      *before.mediaEndNs < *after.mediaNs) {
    return mapMediaInterval({previous.range.end, next->range.start},
                            {*before.mediaEndNs, *after.mediaNs}, sessionNanoseconds);
  }
  return after.mediaNs;
}

VideoFrame CameraSessionReader::decode(std::size_t trackIndex, std::size_t frameIndex,
                                      CameraSessionDecodeCursor& cursor, std::stop_token stop) const {
  require(trackIndex < impl_->tracks.size(), "unknown requested robot and camera track");
  const auto& track = impl_->tracks[trackIndex];
  require(frameIndex < track.frameCount, "camera track frame index is out of range");
  const auto index = segmentIndex(track, frameIndex);
  const auto& segment = track.segments[index];
  const auto indexed = frameRef(segment, index, frameIndex - segment.firstFrame);
  try {
    if (!cursor.decoder_ || cursor.reader_ != this || cursor.track_ != trackIndex || cursor.segment_ != index) {
      cursor.reset();
      cursor.decoder_ = openIndexed(segment, stop);
    } else if (frameIndex > cursor.frame_ && frameIndex - cursor.frame_ <= 8) {
      for (auto intermediate = cursor.frame_ + 1; intermediate < frameIndex; ++intermediate) {
        const auto skipped = frameRef(segment, index, intermediate - segment.firstFrame);
        (void)checkedFrame(cursor.decoder_->next(stop), segment, skipped.outputPts);
      }
      auto result = checkedFrame(cursor.decoder_->next(stop), segment, indexed.outputPts);
      cursor.frame_ = frameIndex;
      return result;
    }
    auto result = checkedFrame(cursor.decoder_->seek(indexed.outputPts, stop), segment, indexed.outputPts);
    cursor.reader_ = this;
    cursor.track_ = trackIndex;
    cursor.segment_ = index;
    cursor.frame_ = frameIndex;
    return result;
  } catch (...) {
    cursor.reset();
    throw;
  }
}

Json CameraSessionReader::describe() const {
  auto document = impl_->manifest;
  document["incompleteTail"] = impl_->incomplete;
  auto& tracks = document["tracks"] = Json::array();
  for (const auto& track : impl_->tracks) {
    auto row = track.metadata;
    auto& segments = row["segments"] = Json::array();
    for (const auto& segment : track.segments) segments.push_back(segment.metadata);
    auto& gaps = row["gaps"] = Json::array();
    for (const auto& gap : track.gaps) gaps.push_back(gap.metadata);
    row["availableRanges"] = availableRanges(track);
    tracks.push_back(std::move(row));
  }
  return document;
}

CameraSessionSample CameraSessionReader::sample(std::int64_t sessionNanoseconds,
    std::optional<CameraSessionTrackId> decodeTrack, std::stop_token stop) const {
  require(!decodeTrack || std::ranges::find(impl_->tracks, *decodeTrack, &Track::id) != impl_->tracks.end(),
          "unknown requested robot and camera track");
  CameraSessionSample sampled;
  sampled.result["sessionNs"] = sessionNanoseconds;
  auto& tracks = sampled.result["tracks"] = Json::array();
  for (const auto& track : impl_->tracks) {
    const auto* indexed = frameAt(track, sessionNanoseconds);
    Json row{{"robotId", track.id.robotId}, {"cameraId", track.id.cameraId},
             {"status", sampleStatus(timelineStatus(track, indexed, sessionNanoseconds))}, {"frame", nullptr}};
    if (indexed) {
      const auto& segment = track.segments[indexed->segment];
      row["media"] = segment.relativeMedia;
      row["segmentOrdinal"] = segment.metadata.at("ordinal");
      row["timeBase"] = segment.metadata.at("timeBase");
      row["frame"] = segment.metadata.at("frames")[indexed->frame];
      if (const auto* hardware = segment.sourceDecodeHardware(number(row["frame"].at("frameId"), "frame ID")))
        row["sourceDecodeHardware"] = videoHardwareTelemetry(*hardware);
      if (decodeTrack && *decodeTrack == track.id) {
        auto decoder = openIndexed(segment, stop);
        const auto pts = signedNumber(row["frame"].at("outputPts"), "output PTS");
        sampled.frame = checkedFrame(decoder->seek(pts, stop), segment, pts);
        row["playbackDecodeHardware"] = videoHardwareTelemetry(sampled.frame->hardware);
        row["displayAspectRatio"] = sampled.frame->displayAspectRatio;
      }
    } else {
      const auto gap = std::ranges::find_if(track.gaps, [sessionNanoseconds](const Gap& entry) {
        return sessionNanoseconds >= entry.range.start && sessionNanoseconds < entry.range.end;
      });
      if (gap != track.gaps.end()) row["gap"] = gap->metadata;
    }
    tracks.push_back(std::move(row));
  }
  auto& telemetry = sampled.result["telemetry"] = Json::array();
  for (const auto& link : impl_->manifest.at("telemetry")) {
    auto row = link;
    auto reverse = readClock(link.at("clock"));
    std::swap(reverse.sourceAnchor, reverse.sessionAnchor);
    const auto source = reverse.domain == ClockDomain::Unmapped
        ? std::nullopt : mapTimestamp(sessionNanoseconds, reverse);
    row["sourceNs"] = source ? Json(*source) : Json(nullptr);
    row["status"] = source ? "mapped" : reverse.domain == ClockDomain::Unmapped
        ? "unsynchronized" : "outOfRange";
    telemetry.push_back(std::move(row));
  }
  return sampled;
}

} // namespace container::video
