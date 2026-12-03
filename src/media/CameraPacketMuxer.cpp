#include "Container/media/CameraPacketMuxer.h"

#include <stdexcept>

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
#include "H264AnnexB.h"
#include "VideoStagingFile.h"

#include <algorithm>
#include <cstring>
#include <limits>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}
#endif

namespace container::video {

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
namespace {

constexpr uint32_t maxFrames = 1'000'000;
constexpr std::size_t maxPacketBytes = 8 * 1024 * 1024;
constexpr auto maxTimestamp = (std::numeric_limits<int64_t>::max)();
constexpr const char* compatibility = "Packet remux needs independently decodable H.264 Baseline access units, "
    "an Annex B IDR with one SPS/PPS, and non-reordered presentation timestamps. Use explicit re-encoding for other streams.";

AVRational rational(TimeBase timeBase) noexcept { return {timeBase.numerator, timeBase.denominator}; }

struct ParameterSets {
  std::span<const uint8_t> sps, pps;
};

std::optional<ParameterSets> baselineParameters(const CameraH264Parameters& format) noexcept {
  if (!format.width || !format.height || format.width > 8192 || format.height > 8192 ||
      uint64_t{format.width} * format.height > 16'777'216 || format.timeBase.numerator <= 0 ||
      format.timeBase.denominator <= 0 || format.extradata.size() > 8200 ||
      !detail::startsWithAnnexB(format.extradata)) return std::nullopt;
  detail::AnnexBNals nalUnits(format.extradata);
  ParameterSets sets;
  for (auto nal = nalUnits.next(); !nal.empty(); nal = nalUnits.next()) {
    const auto type = nal.front() & 31;
    if (type == 7 && sets.sps.empty() && nal.size() >= 5 && nal[1] == 66 && (nal[4] & 0x80)) {
      // Baseline profile and SPS ID zero. A single parameter set avoids
      // silently choosing the wrong active set when building the MP4 track.
      sets.sps = nal;
    } else if (type == 8 && sets.pps.empty() && nal.size() >= 2 && (nal[1] & 0xc0) == 0xc0) {
      // PPS ID zero, referencing SPS ID zero.
      sets.pps = nal;
    } else {
      return std::nullopt;
    }
  }
  if (sets.sps.empty() || sets.pps.empty()) return std::nullopt;
  return sets;
}

// Read the first three Exp-Golomb values of a VCL slice header. This checks
// the slice type and referenced PPS before recording the unmodified bitstream.
class SlicePrefix {
 public:
  explicit SlicePrefix(std::span<const uint8_t> bytes) noexcept : bytes_(bytes) {}

  std::optional<uint32_t> read() noexcept {
    unsigned leadingZeros{};
    for (auto value = bit(); value != 1; value = bit())
      if (value < 0 || ++leadingZeros > 31) return std::nullopt;
    uint32_t tail{};
    for (unsigned index = 0; index < leadingZeros; ++index) {
      const auto value = bit();
      if (value < 0) return std::nullopt;
      tail = (tail << 1) | static_cast<uint32_t>(value);
    }
    return (uint32_t{1} << leadingZeros) - 1 + tail;
  }

 private:
  int bit() noexcept {
    if (!bitsLeft_) {
      if (cursor_ == bytes_.size()) return -1;
      if (zeroBytes_ == 2 && bytes_[cursor_] == 3) {
        ++cursor_;
        zeroBytes_ = 0;
        if (cursor_ == bytes_.size()) return -1;
      }
      byte_ = bytes_[cursor_++];
      zeroBytes_ = byte_ == 0 ? zeroBytes_ + 1 : 0;
      bitsLeft_ = 8;
    }
    return (byte_ >> --bitsLeft_) & 1;
  }

  std::span<const uint8_t> bytes_;
  std::size_t cursor_{};
  unsigned byte_{}, bitsLeft_{}, zeroBytes_{};
};

bool validAccessUnit(const CameraH264Packet& input, const ParameterSets& sets) noexcept {
  detail::AnnexBNals nalUnits(input.bytes);
  bool picture{}, idr{};
  for (auto nal = nalUnits.next(); !nal.empty(); nal = nalUnits.next()) {
    if (nal.front() & 0x80) return false;
    const auto type = nal.front() & 31;
    if (type == 1 || type == 5) {
      SlicePrefix prefix(nal.subspan(1));
      const auto firstMb = prefix.read();
      const auto sliceType = prefix.read();
      const auto ppsId = prefix.read();
      if (!firstMb || !sliceType || *sliceType > 9 || (*sliceType % 5 != 0 && *sliceType % 5 != 2) ||
          !ppsId || *ppsId != 0 || (picture && idr != (type == 5))) return false;
      picture = true;
      idr = type == 5;
    } else if (type == 7) {
      if (!std::ranges::equal(sets.sps, nal)) return false;
    } else if (type == 8) {
      if (!std::ranges::equal(sets.pps, nal)) return false;
    } else if (type != 6 && (type < 9 || type > 12)) {
      return false;
    }
  }
  return picture && input.idr == idr;
}

bool packetTimingValid(const CameraH264Packet& input) noexcept {
  return input.pts && *input.pts != AV_NOPTS_VALUE && (!input.dts || input.dts == input.pts);
}

int64_t rescaleExact(int64_t value, AVRational from, AVRational to) {
  const auto mapped = av_rescale_q(value, from, to);
  if (mapped == AV_NOPTS_VALUE || av_compare_ts(value, from, mapped, to) != 0)
    throw std::invalid_argument("The camera timestamp is not exactly representable in the MP4 time base.");
  return mapped;
}

struct FreePacket {
  void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

void requireResult(int result, const char* action) {
  if (result == AVERROR(EFBIG)) throw std::length_error("The camera MP4 reached its configured byte limit.");
  if (result < 0) throw std::runtime_error(action);
}

} // namespace

struct CameraPacketMuxer::Impl {
  Impl(const std::filesystem::path& stage, const CameraH264Parameters& source, uint64_t maximum)
      : input(source), inputBase(rational(input.timeBase)), maxBytes(maximum) {
    const auto parameterSets = baselineParameters(input);
    if (!parameterSets) throw std::invalid_argument(compatibility);
    sets = *parameterSets;
    AVFormatContext* opened{};
    const auto allocated = avformat_alloc_output_context2(&opened, nullptr, "mp4", nullptr);
    muxer.reset(opened);
    requireResult(allocated, "Could not initialize the camera MP4 muxer.");
    if (!muxer || !packet) throw std::runtime_error("Could not allocate camera MP4 work buffers.");

    stream = avformat_new_stream(muxer.get(), nullptr);
    if (!stream) throw std::runtime_error("Could not allocate the camera MP4 track.");
    stream->time_base = inputBase;
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = AV_CODEC_ID_H264;
    stream->codecpar->width = static_cast<int>(source.width);
    stream->codecpar->height = static_cast<int>(source.height);
    stream->codecpar->extradata = static_cast<uint8_t*>(av_mallocz(source.extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
    if (!stream->codecpar->extradata) throw std::runtime_error("Could not copy the camera H.264 parameter sets.");
    stream->codecpar->extradata_size = static_cast<int>(source.extradata.size());
    std::memcpy(stream->codecpar->extradata, source.extradata.data(), source.extradata.size());
    requireResult(av_opt_set_int(muxer->priv_data, "video_track_timescale", inputBase.den, 0),
                  "Could not set camera MP4 timestamp precision.");
    requireResult(av_opt_set_int(muxer->priv_data, "movie_timescale", inputBase.den, 0),
                  "Could not set camera MP4 duration precision.");
    output.emplace(stage, maxBytes);
    io = detail::makeVideoOutputIo(*output);
    muxer->pb = io.get();
    muxer->flags |= AVFMT_FLAG_CUSTOM_IO;
    requireResult(avformat_write_header(muxer.get(), nullptr), "Could not write the camera MP4 header.");
    if (stream->time_base.num <= 0 || stream->time_base.den <= 0)
      throw std::runtime_error("The camera MP4 selected an invalid time base.");
  }

  CameraH264Parameters input;
  AVRational inputBase;
  uint64_t maxBytes, estimatedPacketBytes{};
  ParameterSets sets;
  std::optional<detail::StagedFile> output;
  std::unique_ptr<AVIOContext, detail::FreeIo> io;
  std::unique_ptr<AVFormatContext, decltype(&avformat_free_context)> muxer{nullptr, avformat_free_context};
  std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
  AVStream* stream{};
  std::optional<int64_t> originPts;
  int64_t nextPts{};
  uint32_t count{};
  bool finished{}, failed{};
};

CameraPacketMuxer::CameraPacketMuxer(const std::filesystem::path& stagedOutput,
                                    const CameraH264Parameters& parameters, uint64_t maxOutputBytes)
    : impl_(std::make_unique<Impl>(stagedOutput, parameters, maxOutputBytes)) {}

TimeBase CameraPacketMuxer::outputTimeBase() const noexcept {
  const auto base = impl_->stream->time_base;
  return {base.num, base.den};
}

uint64_t CameraPacketMuxer::bytesWritten() const noexcept { return impl_->output->bytesWritten(); }

VideoEncoderTimestamp CameraPacketMuxer::append(const CameraH264Packet& input, int64_t durationPts) {
  auto& state = *impl_;
  if (state.finished || state.failed) throw std::logic_error("The camera MP4 is closed.");
  if (input.bytes.size() > maxPacketBytes) throw std::length_error("The camera packet exceeds the MP4 packet limit.");
  if (!packetTimingValid(input) || !input.parameters || !detail::startsWithAnnexB(input.bytes) ||
      (state.count == 0 && !canStart(input))) throw std::invalid_argument(compatibility);
  const auto& format = *input.parameters;
  if (format.width != state.input.width || format.height != state.input.height ||
      av_cmp_q(rational(format.timeBase), state.inputBase) != 0 || format.extradata != state.input.extradata)
    throw std::invalid_argument("The camera H.264 parameters changed. Start another segment at an IDR.");
  if (state.count != 0 && !validAccessUnit(input, state.sets)) throw std::invalid_argument(compatibility);

  const auto origin = state.originPts.value_or(*input.pts);
  const auto relative = uint64_t(*input.pts) - uint64_t(origin);
  if (durationPts <= 0 || *input.pts < origin || relative != uint64_t(state.nextPts) ||
      relative > uint64_t(maxTimestamp - durationPts))
    throw std::invalid_argument("The camera packet does not continue the current MP4 segment timeline.");
  const auto mappedPts = rescaleExact(state.nextPts, state.inputBase, state.stream->time_base);
  const auto mappedDuration = rescaleExact(durationPts, state.inputBase, state.stream->time_base);
  if (mappedDuration >= (std::numeric_limits<int32_t>::max)())
    throw std::invalid_argument("The camera packet duration exceeds the MP4 timestamp limit.");
  (void)rescaleExact(state.nextPts + durationPts, state.inputBase, state.stream->time_base);

  // Reserve room for Annex B to length-prefix growth and for the MP4 index.
  // This guard is checked before modifying the current segment so it can still
  // be finalized when the next packet will not fit. AVIO enforces the hard cap.
  const auto packetEstimate = input.bytes.size() + input.bytes.size() / 4;
  const auto trailerReserve = 4096 + state.input.extradata.size() + (uint64_t{state.count} + 1) * 128;
  if (state.count == maxFrames || state.estimatedPacketBytes + packetEstimate + trailerReserve > state.maxBytes)
    throw std::length_error("The camera packet would exceed this MP4 segment's limit.");

  try {
    requireResult(av_new_packet(state.packet.get(), static_cast<int>(input.bytes.size())),
                  "Could not allocate the next camera MP4 packet.");
    std::memcpy(state.packet->data, input.bytes.data(), input.bytes.size());
    state.packet->stream_index = state.stream->index;
    state.packet->pts = mappedPts;
    // Baseline does not permit B-slices. When the RTP demuxer supplied no DTS,
    // the presentation timestamp is the decode timestamp for this profile.
    state.packet->dts = mappedPts;
    state.packet->duration = mappedDuration;
    if (input.keyFrame && input.idr) state.packet->flags |= AV_PKT_FLAG_KEY;
    requireResult(av_interleaved_write_frame(state.muxer.get(), state.packet.get()),
                  "Could not write the camera MP4 packet.");
    state.originPts = origin;
    state.nextPts += durationPts;
    state.estimatedPacketBytes += packetEstimate;
    ++state.count;
  } catch (...) {
    state.failed = true;
    throw;
  }
  return {mappedPts, mappedDuration};
}

void CameraPacketMuxer::finish() {
  auto& state = *impl_;
  if (state.finished) return;
  if (state.failed || !state.count) throw std::logic_error("No complete camera MP4 segment is available.");
  try {
    requireResult(av_write_trailer(state.muxer.get()), "Could not finalize the camera MP4.");
    avio_flush(state.io.get());
    requireResult(state.io->error, "Could not flush the camera MP4.");
    state.output->commit();
    state.finished = true;
  } catch (...) {
    state.failed = true;
    throw;
  }
}

bool CameraPacketMuxer::backendAvailable() noexcept { return av_guess_format("mp4", nullptr, nullptr) != nullptr; }

bool CameraPacketMuxer::canStart(const CameraH264Packet& packet) noexcept {
  if (!packet.keyFrame || !packet.idr || !packetTimingValid(packet) || !packet.parameters ||
      packet.bytes.size() > maxPacketBytes || !detail::startsWithAnnexB(packet.bytes)) return false;
  const auto sets = baselineParameters(*packet.parameters);
  return sets && validAccessUnit(packet, *sets);
}

#else

namespace {
[[noreturn]] void unavailable() {
  throw std::runtime_error("Camera packet remux is unavailable. Rebuild with the FFmpeg video decoder enabled.");
}
} // namespace

struct CameraPacketMuxer::Impl {};

CameraPacketMuxer::CameraPacketMuxer(const std::filesystem::path&, const CameraH264Parameters&, uint64_t) { unavailable(); }
TimeBase CameraPacketMuxer::outputTimeBase() const noexcept { return {}; }
uint64_t CameraPacketMuxer::bytesWritten() const noexcept { return 0; }
VideoEncoderTimestamp CameraPacketMuxer::append(const CameraH264Packet&, int64_t) { unavailable(); }
void CameraPacketMuxer::finish() { unavailable(); }
bool CameraPacketMuxer::backendAvailable() noexcept { return false; }
bool CameraPacketMuxer::canStart(const CameraH264Packet&) noexcept { return false; }

#endif

CameraPacketMuxer::~CameraPacketMuxer() = default;

} // namespace container::video
