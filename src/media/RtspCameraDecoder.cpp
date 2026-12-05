#include "Container/media/RtspCameraDecoder.h"

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
#include "H264ParameterSets.h"
#include "VideoAspectRatioFfmpeg.h"
#include "VideoHardwareDecodeFfmpeg.h"

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <limits>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}
#endif

namespace container::video {
namespace {

using Error = RtspCameraErrorCode;

const char* errorMessage(Error code) noexcept {
  switch (code) {
    case Error::Unavailable: return "RTSP is unavailable. Rebuild with the optional FFmpeg video decoder enabled.";
    case Error::InvalidConfig: return "Use an rtsp:// URL with a numeric IPv4 or bracketed IPv6 address and valid timeouts.";
    case Error::Cancelled: return "RTSP camera operation cancelled.";
    case Error::Timeout: return "The RTSP camera did not respond before the deadline.";
    case Error::Connection: return "The RTSP camera connection failed or ended unexpectedly.";
    case Error::Unsupported: return "Use a single H.264 video stream over RTSP/TCP. Redirects are unsupported.";
    case Error::Limit: return "The RTSP camera exceeded the supported frame, packet, or work limit.";
  }
  return "RTSP camera operation failed.";
}

} // namespace

RtspCameraError::RtspCameraError(RtspCameraErrorCode code) : std::runtime_error(errorMessage(code)), code_(code) {}

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
namespace {

using SteadyClock = std::chrono::steady_clock;
using WallClock = std::chrono::system_clock;
using namespace std::chrono_literals;

constexpr int kMaxDimension = 8192;
constexpr int64_t kMaxPixels = 16'777'216;
constexpr int kMaxPacketBytes = 8 * 1024 * 1024;
constexpr int kMaxReadBytes = 64 * 1024 * 1024;
constexpr unsigned kMaxPackets = 2048;
constexpr std::size_t kMaxRetryPackets = 64;

void checkOptions(const RtspCameraOptions& options) {
  if (options.openTimeout < 100ms || options.openTimeout > 30s ||
      options.readTimeout < 100ms || options.readTimeout > 30s)
    throw RtspCameraError(Error::InvalidConfig);

  const std::string_view url = options.url;
  constexpr std::string_view scheme = "rtsp://";
  if (!url.starts_with(scheme) || url.size() > 2048)
    throw RtspCameraError(Error::InvalidConfig);
  for (const auto ch : url) {
    if (ch < 0x21 || ch > 0x7e || ch == '\\' || ch == '#') throw RtspCameraError(Error::InvalidConfig);
  }
  auto authority = url.substr(scheme.size());
  authority = authority.substr(0, authority.find_first_of("/?"));
  if (const auto authentication = authority.find('@'); authentication != std::string_view::npos) {
    if (authentication == 0 || authentication >= 128) throw RtspCameraError(Error::InvalidConfig);
    authority.remove_prefix(authentication + 1);
  }
  const bool ipv6 = authority.starts_with('[');
  std::string host;
  if (ipv6) {
    const auto close = authority.find(']');
    if (close == std::string_view::npos) throw RtspCameraError(Error::InvalidConfig);
    host = authority.substr(1, close - 1);
    authority.remove_prefix(close + 1);
  } else {
    const auto colon = authority.find(':');
    host = authority.substr(0, colon);
    authority.remove_prefix(host.size());
  }
  in_addr address4{};
  in6_addr address6{};
  const auto validAddress = ipv6 ? inet_pton(AF_INET6, host.c_str(), &address6)
                                 : inet_pton(AF_INET, host.c_str(), &address4);
  if (validAddress != 1) throw RtspCameraError(Error::InvalidConfig);
  if (!authority.empty()) {
    if (!authority.starts_with(':')) throw RtspCameraError(Error::InvalidConfig);
    authority.remove_prefix(1);
    unsigned port{};
    const auto last = authority.data() + authority.size();
    const auto [end, error] = std::from_chars(authority.data(), last, port);
    if (error != std::errc{} || end != last || port == 0 || port > 65535)
      throw RtspCameraError(Error::InvalidConfig);
  }
}

struct Watchdog {
  std::stop_token stop;
  SteadyClock::time_point deadline;

  void begin(std::stop_token requestedStop, std::chrono::milliseconds timeout) {
    stop = requestedStop;
    deadline = SteadyClock::now() + timeout;
    check();
  }

  void check() const {
    if (stop.stop_requested()) throw RtspCameraError(Error::Cancelled);
    if (SteadyClock::now() >= deadline) throw RtspCameraError(Error::Timeout);
  }

  void require(int result, Error error) const {
    check();
    if (result == AVERROR(ETIMEDOUT)) throw RtspCameraError(Error::Timeout);
    if (result < 0) throw RtspCameraError(error);
  }

  static int interrupt(void* opaque) noexcept {
    const auto& watch = *static_cast<Watchdog*>(opaque);
    return watch.stop.stop_requested() || SteadyClock::now() >= watch.deadline;
  }
};

class ScopedRtspLogs;
thread_local ScopedRtspLogs* quietRtsp{};

class ScopedRtspLogs {
 public:
  explicit ScopedRtspLogs(AVFormatContext* context = nullptr, std::string_view originalUrl = {}) noexcept
      : previous_(std::exchange(quietRtsp, this)), context_(context), originalUrl_(originalUrl) {}
  ~ScopedRtspLogs() { quietRtsp = previous_; }

  bool redirected() const noexcept { return redirected_; }

  void checkOrigin(void* context) noexcept {
    if (!context_ || context != context_ || !context_->url || originalUrl_ == context_->url) return;
    // Libavformat reports the changed URL at this synchronous callback before
    // following an RTSP redirect. Deny every protocol for the retry, including
    // TCP, before it can connect or reach the OS's blocking name resolver.
    redirected_ = true;
    if (context_->protocol_whitelist && context_->protocol_whitelist[0])
      context_->protocol_whitelist[0] = '!';
  }

 private:
  ScopedRtspLogs* previous_;
  AVFormatContext* context_;
  std::string_view originalUrl_;
  bool redirected_{};
};

void routeAvLog(void* context, int level, const char* format, va_list arguments) noexcept {
  if (quietRtsp) quietRtsp->checkOrigin(context);
  else av_log_default_callback(context, level, format, arguments);
}

// Set the router during process initialization before worker threads start.
// Other FFmpeg consumers keep the repository's existing default log behavior.
[[maybe_unused]] const bool installedLogRouter = [] {
  av_log_set_callback(routeAvLog);
  return true;
}();

struct FormatCloser {
  Watchdog* watch;

  void operator()(AVFormatContext* format) const noexcept {
    ScopedRtspLogs quiet;
    watch->deadline = SteadyClock::now();
    avformat_close_input(&format);
  }
};

struct CodecCloser {
  void operator()(AVCodecContext* codec) const noexcept { avcodec_free_context(&codec); }
};

struct PacketCloser {
  void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

struct FrameCloser {
  void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct NativeOptions {
  AVDictionary* data{};
  ~NativeOptions() { av_dict_free(&data); }

  void set(const char* key, const char* value) {
    if (av_dict_set(&data, key, value, 0) < 0) throw RtspCameraError(Error::Connection);
  }
};

void checkDimensions(int width, int height) {
  if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension ||
      int64_t{width} * height > kMaxPixels)
    throw RtspCameraError(Error::Limit);
}

int swsMatrix(AVColorSpace space) {
  switch (space) {
    case AVCOL_SPC_UNSPECIFIED: return SWS_CS_DEFAULT;
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_FCC: return SWS_CS_FCC;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_NCL: return SWS_CS_BT2020;
    default: throw RtspCameraError(Error::Unsupported);
  }
}

struct HostArrival {
  SteadyClock::time_point steady;
  WallClock::time_point wall;
  int64_t sampleUnixMicros{};
};
static_assert(std::is_trivially_copyable_v<HostArrival>);

HostArrival hostArrival() noexcept { return {SteadyClock::now(), WallClock::now()}; }

int64_t senderSampleMicros(const AVPacket& packet) noexcept {
  // FFmpeg's RTP depacketizer uses PRFT flags 24 for sender sampling time
  // mapped from an RTCP report. Other PRFT flags do not provide this clock.
  std::size_t size{};
  const auto* side = av_packet_get_side_data(&packet, AV_PKT_DATA_PRFT, &size);
  if (!side || size != sizeof(AVProducerReferenceTime)) return 0;
  AVProducerReferenceTime reference{};
  std::memcpy(&reference, side, sizeof(reference));
  constexpr auto maxWallMicros = std::chrono::duration_cast<std::chrono::microseconds>(WallClock::duration::max()).count();
  constexpr auto maxReceiptMicros = std::numeric_limits<int64_t>::max() / 1000;
  if (reference.flags != 24 || reference.wallclock <= 0 ||
      reference.wallclock > maxWallMicros || reference.wallclock > maxReceiptMicros)
    return 0;
  return reference.wallclock;
}

std::optional<WallClock::time_point> wallSample(HostArrival arrival) noexcept {
  if (arrival.sampleUnixMicros <= 0) return std::nullopt;
  const auto sample = std::chrono::microseconds{arrival.sampleUnixMicros};
  return WallClock::time_point{std::chrono::duration_cast<WallClock::duration>(sample)};
}

std::optional<int64_t> packetTimestamp(int64_t value) noexcept {
  return value == AV_NOPTS_VALUE ? std::nullopt : std::optional{value};
}

struct ParserCloser {
  void operator()(AVCodecParserContext* parser) const noexcept { av_parser_close(parser); }
};

void setH264Extradata(AVCodecContext& codec, std::span<const uint8_t> configuration) {
  if (configuration.empty()) {
    av_freep(&codec.extradata);
    codec.extradata_size = 0;
    return;
  }
  auto* data = static_cast<uint8_t*>(av_mallocz(configuration.size() + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!data) throw RtspCameraError(Error::Connection);
  std::memcpy(data, configuration.data(), configuration.size());
  av_free(codec.extradata);
  codec.extradata = data;
  codec.extradata_size = static_cast<int>(configuration.size());
}

// The optional tap parses H.264 headers to identify the format belonging to
// this access unit. The live decoder may still expose the previous resolution
// until it presents a frame, especially when the source uses B-frames.
class PacketTap {
 public:
  PacketTap(const AVCodec* decoder, const AVCodecParameters& parameters,
            std::function<void(CameraH264Packet)> callback)
      : callback_(std::move(callback)), parser_(av_parser_init(AV_CODEC_ID_H264)),
        parserCodec_(avcodec_alloc_context3(decoder)) {
    if (parser_ && parserCodec_ && avcodec_parameters_to_context(parserCodec_.get(), &parameters) >= 0)
      parser_->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    else
      parser_.reset();
    if (parameters.extradata_size > 0) parameterSets_.ingest({parameters.extradata,
        static_cast<std::size_t>(parameters.extradata_size)});
  }

  void publish(const AVPacket& packet, const AVStream& stream, const AVCodecContext* codec,
               HostArrival arrival) {
    const std::span<const uint8_t> bytes(packet.data, static_cast<std::size_t>(packet.size));
    idr_ = false;
    idrProfile_.reset();
    decoderSeedBeforePacket_.reset();
    if (bytes.empty()) return;

    // Keep the state from before the AU, including before its extradata side
    // data. The restarted decoder receives the original packet exactly once.
    decoderSeedBeforePacket_ = parameterSets_.decoderSeed();
    auto parserSeed = decoderSeedBeforePacket_;
    std::size_t sideSize{};
    if (const auto* side = av_packet_get_side_data(&packet, AV_PKT_DATA_NEW_EXTRADATA, &sideSize)) {
      parameterSets_.ingest({side, sideSize});
      parserSeed = parameterSets_.decoderSeed();
    }
    auto accessUnit = parameterSets_.ingestAccessUnit(bytes);
    idr_ = accessUnit.idr;
    const bool activeChanged = accessUnit.picture && accessUnit.active != activeParameters_;
    if (activeChanged) activeParameters_ = std::move(accessUnit.active);
    if (parser_ && ((idr_ && activeChanged) || parserSeed != decoderSeedBeforePacket_)) {
      // FFmpeg's parser reads extradata only at initialization. Seed it at
      // changes so that the probe sees the same parameter history as decode.
      parser_.reset(av_parser_init(AV_CODEC_ID_H264));
      if (parser_) {
        parser_->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        setH264Extradata(*parserCodec_, *parserSeed);
      }
    }
    int width = codec && codec->width > 0 ? codec->width : stream.codecpar->width;
    int height = codec && codec->height > 0 ? codec->height : stream.codecpar->height;
    if (parser_) {
      uint8_t* parsedBytes{};
      int parsedSize{};
      if (av_parser_parse2(parser_.get(), parserCodec_.get(), &parsedBytes, &parsedSize, packet.data,
                           packet.size, packet.pts, packet.dts, packet.pos) >= 0 &&
          parser_->width > 0 && parser_->height > 0) {
        width = parser_->width;
        height = parser_->height;
        // The H.264 parser can consume an unparseable access unit while leaving
        // its previous profile and dimensions. Picture structure is reset per unit.
        if (idr_ && parsedSize > 0 && parser_->picture_structure != AV_PICTURE_STRUCTURE_UNKNOWN &&
            parserCodec_->profile >= 0 && parser_->format >= 0 &&
            parser_->coded_width > 0 && parser_->coded_height > 0) {
          const auto fieldOrder = parser_->field_order;
          idrProfile_ = HardwareVideoProfile{.codec = AV_CODEC_ID_H264, .profile = parserCodec_->profile,
              .level = parserCodec_->level,
              .pixelFormat = static_cast<AVPixelFormat>(parser_->format),
              .width = static_cast<uint32_t>(parser_->coded_width), .height = static_cast<uint32_t>(parser_->coded_height),
              .interlaced = parser_->picture_structure != AV_PICTURE_STRUCTURE_FRAME ||
                  (fieldOrder != AV_FIELD_UNKNOWN && fieldOrder != AV_FIELD_PROGRESSIVE)};
        }
      }
    }
    if (!format_ || format_->width != static_cast<uint32_t>(width) || format_->height != static_cast<uint32_t>(height) ||
        format_->timeBase.numerator != stream.time_base.num || format_->timeBase.denominator != stream.time_base.den ||
        activeChanged) {
      auto format = std::make_shared<CameraH264Parameters>();
      if (width > 0 && height > 0 && width <= kMaxDimension && height <= kMaxDimension &&
          int64_t{width} * height <= kMaxPixels) {
        format->width = static_cast<uint32_t>(width);
        format->height = static_cast<uint32_t>(height);
      }
      format->timeBase = {stream.time_base.num, stream.time_base.den};
      if (activeParameters_) format->extradata = detail::annexBParameterPair(*activeParameters_);
      format_ = std::move(format);
    }
    if (callback_) callback_(CameraH264Packet{
        .parameters = format_, .bytes = {bytes.begin(), bytes.end()},
        .keyFrame = (packet.flags & AV_PKT_FLAG_KEY) != 0, .idr = idr_,
        .pts = packetTimestamp(packet.pts), .dts = packetTimestamp(packet.dts),
        .durationPts = packet.duration > 0 ? std::optional{packet.duration} : std::nullopt,
        .received = arrival.steady, .receivedWall = arrival.wall, .acquired = wallSample(arrival),
    });
  }

  bool idr() const noexcept { return idr_; }
  const std::optional<HardwareVideoProfile>& idrProfile() const noexcept { return idrProfile_; }
  const std::shared_ptr<const CameraH264Parameters>& parameters() const noexcept { return format_; }
  const std::shared_ptr<const std::vector<uint8_t>>& decoderSeedBeforePacket() const noexcept {
    return decoderSeedBeforePacket_;
  }

 private:
  std::function<void(CameraH264Packet)> callback_;
  std::unique_ptr<AVCodecParserContext, ParserCloser> parser_;
  std::unique_ptr<AVCodecContext, CodecCloser> parserCodec_;
  detail::H264ParameterSets parameterSets_;
  std::optional<detail::H264PictureParameters> activeParameters_;
  std::shared_ptr<const std::vector<uint8_t>> decoderSeedBeforePacket_;
  std::shared_ptr<const CameraH264Parameters> format_;
  std::optional<HardwareVideoProfile> idrProfile_;
  bool idr_{};
};

} // namespace

struct RtspCameraDecoder::Impl {
  struct ProfileTransition {
    enum class Target { Software, Vulkan } target;
    std::string reason;
  };

  explicit Impl(const RtspCameraOptions& options, std::stop_token stop)
      : timeout(options.readTimeout), startupTimeout((std::max)(options.openTimeout, timeout)) {
    checkOptions(options);
    watch.begin(stop, options.openTimeout);
    const auto* demuxer = av_find_input_format("rtsp");
    decoder = avcodec_find_decoder_by_name("h264");
    if (!demuxer || !decoder) throw RtspCameraError(Error::Unavailable);
    ScopedRtspLogs quiet;
    NativeOptions native;
    native.set("rtsp_transport", "tcp");
    native.set("allowed_media_types", "video");
    native.set("protocol_whitelist", "tcp");
    native.set("reorder_queue_size", "0");
    native.set("buffer_size", "262144");
    const auto socketTimeout = std::chrono::duration_cast<std::chrono::microseconds>(startupTimeout);
    native.set("timeout", std::to_string(socketTimeout.count()).c_str());
    auto* opened = avformat_alloc_context();
    if (!opened) throw RtspCameraError(Error::Connection);
    opened->interrupt_callback = {Watchdog::interrupt, &watch};
    opened->flags |= AVFMT_FLAG_NOBUFFER;
    opened->max_streams = 16;
    opened->max_index_size = 1024 * 1024;
    opened->max_delay = 0;
    {
      ScopedRtspLogs preserveOrigin(opened, options.url);
      const auto status = avformat_open_input(&opened, options.url.c_str(), demuxer, &native.data);
      format.reset(opened);
      if (preserveOrigin.redirected() || (format && format->url && options.url != format->url))
        throw RtspCameraError(Error::Unsupported);
      watch.require(status, Error::Connection);
    }
    if (!format || av_dict_count(native.data) != 0) throw RtspCameraError(Error::Unsupported);
    for (unsigned index = 0; index < format->nb_streams; ++index) {
      auto* candidate = format->streams[index];
      if (candidate->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
      if (stream || candidate->codecpar->codec_id != AV_CODEC_ID_H264) throw RtspCameraError(Error::Unsupported);
      stream = candidate;
    }
    if (!stream || stream->time_base.num <= 0 || stream->time_base.den <= 0)
      throw RtspCameraError(Error::Unsupported);
    const auto& parameters = *stream->codecpar;
    if (parameters.width || parameters.height) checkDimensions(parameters.width, parameters.height);
    if (parameters.extradata_size > kMaxPacketBytes) throw RtspCameraError(Error::Limit);
    if (!packet || !frame) throw RtspCameraError(Error::Connection);
    const auto settings = options.hardware ? *options.hardware : configuredVideoHardware(VideoHardwareDirection::Decode);
    try {
      openCodec(&settings);
    } catch (const detail::HardwareDecodeFailure& error) {
      hardware.useSoftware(error.what());
      openCodec(nullptr);
    }
    if (options.packetTap || hardware.enabled() || hardware.hasSuspendedVulkan())
      tap.emplace(decoder, parameters, options.packetTap);
    awaitStartupIdr = hardware.usesVulkan();
  }

  void openCodec(const VideoHardwareOptions* options, const std::vector<uint8_t>* decoderSeed = nullptr,
                 bool reuseVulkanDevice = false) {
    codec.reset(avcodec_alloc_context3(decoder));
    if (!codec) throw RtspCameraError(Error::Connection);
    // A resumed codec discovers its format from the saved parameter tables
    // and IDR. The original SDP can still describe the first format.
    if (!reuseVulkanDevice)
      watch.require(avcodec_parameters_to_context(codec.get(), stream->codecpar), Error::Unsupported);
    if (decoderSeed || (awaitIdr && tap)) {
      const auto* seed = decoderSeed ? decoderSeed : tap->decoderSeedBeforePacket().get();
      if (seed) setH264Extradata(*codec, *seed);
    }
    codec->thread_count = 1;
    codec->thread_type = 0;
    codec->max_pixels = kMaxPixels;
    codec->pkt_timebase = stream->time_base;
    codec->err_recognition = AV_EF_CAREFUL | AV_EF_EXPLODE;
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
    codec->flags |= AV_CODEC_FLAG_COPY_OPAQUE;
#endif
    if (reuseVulkanDevice) hardware.attachExistingVulkan(*codec);
    else if (options) hardware.configure(*codec, *decoder, *options, true);
    const auto opened = avcodec_open2(codec.get(), decoder, nullptr);
    watch.check();
    hardware.check(opened, "Could not open the selected hardware decoder.");
    watch.require(opened, Error::Unsupported);
  }

  void releaseCodecForIdr() {
    av_frame_unref(frame.get());
    codec.reset();
    awaitIdr = true;
  }

  void waitForSoftwareIdr(std::string reason) {
    releaseCodecForIdr();
    hardware.useSoftware(std::move(reason));
  }

  void discardRetryPackets() {
    retryPackets.clear();
    retryDecoderSeed.reset();
    retryBytes = 0;
  }

  void rememberRetryPacket(bool recoveryIdr = false) {
    if (!hardware.enabled() || !tap || !tap->decoderSeedBeforePacket()) return;
    const auto& parameters = tap->parameters();
    bool parameterSetsChanged = false;
    if (tap->idr() && parameters && !parameters->extradata.empty()) {
      parameterSetsChanged = lastIdrParameters && lastIdrParameters->extradata != parameters->extradata;
      lastIdrParameters = parameters;
    }
    if (presented && parameterSetsChanged) discardRetryPackets();
    if (retryPackets.empty() && !recoveryIdr && (!tap->idr() || (presented && !parameterSetsChanged))) return;
    if (retryPackets.size() == kMaxRetryPackets || packet->size > kMaxPacketBytes - retryBytes) {
      discardRetryPackets();
      return;
    }
    std::unique_ptr<AVPacket, PacketCloser> copy(av_packet_clone(packet.get()));
    if (!copy) {
      discardRetryPackets();
      return;
    }
    if (retryPackets.empty()) retryDecoderSeed = tap->decoderSeedBeforePacket();
    retryPackets.push_back(std::move(copy));
    retryBytes += packet->size;
  }

  void retireRetryPackets() {
    if (!hardware.enabled() || retryPackets.empty()) return;
    // Delayed frames from before a changed IDR must not retire its packets.
    // With no packet correlation, stop buffering to avoid replaying a frame
    // that may already have been presented.
    if (!presented || !frame->opaque_ref || std::ranges::any_of(retryPackets, [&](const auto& saved) {
          return saved->opaque_ref && saved->opaque_ref->buffer == frame->opaque_ref->buffer;
        })) discardRetryPackets();
  }

  bool replayBufferedPackets(const char* reason) {
    if (retryPackets.empty()) return false;
    waitForSoftwareIdr(reason);
    openCodec(nullptr, retryDecoderSeed.get());
    retryDecoderSeed.reset();
    retryBytes = 0;
    awaitIdr = false;
    draining = false;
    return true;
  }

  std::optional<ProfileTransition> transitionAtIdr() {
    const bool suspended = hardware.hasSuspendedVulkan();
    if (!tap || (!suspended && hardware.info().backend != VideoHardwareBackend::Vulkan)) return std::nullopt;
    const auto& profile = tap->idrProfile();
    if (!profile || profile == checkedVulkanProfile) return std::nullopt;
    if (suspended && (!tap->parameters() || tap->parameters()->extradata.empty())) return std::nullopt;
    checkedVulkanProfile = profile;
    auto reason = hardware.vulkanProfileRejection(*profile);
    if (suspended && reason.empty()) return ProfileTransition{ProfileTransition::Target::Vulkan, {}};
    if (!suspended && !reason.empty()) return ProfileTransition{ProfileTransition::Target::Software, std::move(reason)};
    return std::nullopt;
  }

  void finishProfileTransition(bool retainVulkan = true) {
    auto transition = std::exchange(profileTransition, std::nullopt);
    discardRetryPackets();
    releaseCodecForIdr();
    const bool resumeVulkan = transition->target == ProfileTransition::Target::Vulkan;
    if (!resumeVulkan) {
      if (retainVulkan) hardware.suspendVulkan(std::move(transition->reason));
      else hardware.useSoftware(std::move(transition->reason));
    }
    try {
      openCodec(nullptr, nullptr, resumeVulkan);
    } catch (const detail::HardwareDecodeFailure& error) {
      waitForSoftwareIdr(error.what());
      openCodec(nullptr);
    }
    awaitIdr = false;
    // The first recovered IDR must be replayable even when it repeats the original SPS.
    if (resumeVulkan) rememberRetryPacket(true);
    // The boundary packet already went to the recorder. Keep its original timing.
    const auto sent = avcodec_send_packet(codec.get(), packet.get());
    av_packet_unref(packet.get());
    watch.check();
    hardware.check(sent, "The hardware decoder rejected the recovery keyframe.");
    watch.require(sent, Error::Connection);
  }

  bool sendPacket(int& bytes, unsigned& packets) {
    if (!hardware.enabled() && !awaitIdr && !retryPackets.empty()) {
      // These access units already went to the recorder. Replay only to the
      // decoder, with the original packet timing and arrival metadata.
      const auto sent = avcodec_send_packet(codec.get(), retryPackets.front().get());
      watch.require(sent, Error::Connection);
      retryPackets.pop_front();
      return true;
    }
    for (;;) {
      watch.check();
      const auto read = inputEnded ? AVERROR_EOF : av_read_frame(format.get(), packet.get());
      watch.check();
      if (read == AVERROR(EAGAIN)) {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      if (read == AVERROR_EOF) {
        inputEnded = true;
        if (awaitIdr || awaitStartupIdr) return false;
        const auto sent = avcodec_send_packet(codec.get(), nullptr);
        hardware.check(sent, "Could not drain the hardware decoder.");
        watch.require(sent, Error::Connection);
        draining = true;
        return true;
      }
      auto arrival = hostArrival();
      watch.require(read, Error::Connection);
      if (++packets > kMaxPackets || packet->size < 0 || packet->size > kMaxPacketBytes ||
          packet->size > kMaxReadBytes - bytes)
        throw RtspCameraError(Error::Limit);
      bytes += packet->size;
      if (packet->stream_index != stream->index) {
        av_packet_unref(packet.get());
        continue;
      }
      if (packet->flags & AV_PKT_FLAG_CORRUPT) throw RtspCameraError(Error::Connection);
      arrival.sampleUnixMicros = senderSampleMicros(*packet);
      if (tap) {
        try {
          tap->publish(*packet, *stream, codec.get(), arrival);
        } catch (...) {
          // A recorder queue or allocation failure must not stop camera review.
        }
      }
      if (awaitStartupIdr) {
        // A live subscription can start between IDRs. An empty Vulkan DPB
        // cannot supply references for those pictures. The tap still receives
        // every access unit and tracks parameter sets before the first IDR.
        if (!tap->idr()) {
          av_packet_unref(packet.get());
          continue;
        }
        awaitStartupIdr = false;
        const auto* seed = tap->decoderSeedBeforePacket().get();
        try {
          openCodec(nullptr, seed, true);
        } catch (const detail::HardwareDecodeFailure& error) {
          hardware.useSoftware(error.what());
          openCodec(nullptr, seed);
        }
      }
      if (awaitIdr) {
        if (!tap || !tap->idr()) {
          av_packet_unref(packet.get());
          continue;
        }
        openCodec(nullptr);
        awaitIdr = false;
      }
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
      av_buffer_unref(&packet->opaque_ref);
      packet->opaque_ref = av_buffer_alloc(sizeof(arrival));
      if (!packet->opaque_ref) throw RtspCameraError(Error::Connection);
      std::memcpy(packet->opaque_ref->data, &arrival, sizeof(arrival));
#else
      (void)arrival;
#endif
      if ((profileTransition = transitionAtIdr())) {
        // Keep this access unit and its arrival metadata until the old decoder
        // returns any delayed frames. Sending the new SPS first can drop them.
        const auto sent = avcodec_send_packet(codec.get(), nullptr);
        watch.check();
        hardware.check(sent, "Could not drain the previous camera format.");
        watch.require(sent, Error::Connection);
        return true;
      }
      rememberRetryPacket();
      auto sent = avcodec_send_packet(codec.get(), packet.get());
      try {
        watch.check();
        hardware.check(sent, "Could not feed a camera packet to the hardware decoder.");
      } catch (const detail::HardwareDecodeFailure& error) {
        if (replayBufferedPackets(error.what())) {
          av_packet_unref(packet.get());
          return true;
        }
        waitForSoftwareIdr(error.what());
        if (!tap || !tap->idr()) {
          av_packet_unref(packet.get());
          continue;
        }
        // This access unit already went to the recorder. Retry decode only.
        openCodec(nullptr);
        awaitIdr = false;
        sent = avcodec_send_packet(codec.get(), packet.get());
      }
      av_packet_unref(packet.get());
      watch.require(sent, Error::Connection);
      return true;
    }
  }

  RtspCameraFrame convert() {
    auto arrival = hostArrival();
    bool correlated = false;
#ifdef AV_CODEC_FLAG_COPY_OPAQUE
    correlated = frame->opaque_ref && frame->opaque_ref->size == sizeof(arrival);
    if (correlated) std::memcpy(&arrival, frame->opaque_ref->data, sizeof(arrival));
#endif
    if ((frame->flags & AV_FRAME_FLAG_CORRUPT) || frame->decode_error_flags)
      throw RtspCameraError(Error::Connection);
    checkDimensions(frame->width, frame->height);
    const auto pixelFormat = static_cast<AVPixelFormat>(frame->format);
    const auto* descriptor = av_pix_fmt_desc_get(pixelFormat);
    if (!descriptor || !sws_isSupportedInput(pixelFormat)) throw RtspCameraError(Error::Unsupported);
    scale.reset(sws_getCachedContext(scale.release(), frame->width, frame->height, pixelFormat,
        frame->width, frame->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr));
    if (!scale) throw RtspCameraError(Error::Unsupported);
    if (!(descriptor->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL)) && descriptor->nb_components >= 3) {
      const auto matrix = frame->colorspace == AVCOL_SPC_UNSPECIFIED ? stream->codecpar->color_space : frame->colorspace;
      const auto range = frame->color_range == AVCOL_RANGE_UNSPECIFIED ? stream->codecpar->color_range : frame->color_range;
      const auto coefficients = sws_getCoefficients(swsMatrix(matrix));
      const bool fullRange = range == AVCOL_RANGE_JPEG || std::string_view(descriptor->name).starts_with("yuvj");
      watch.require(sws_setColorspaceDetails(scale.get(), coefficients, fullRange, coefficients, 1, 0,
          1 << 16, 1 << 16), Error::Unsupported);
    }

    const auto base = frame->time_base.num > 0 && frame->time_base.den > 0 ? frame->time_base : stream->time_base;
    // An in-band SPS can change the aspect ratio without a reconnect.
    const auto sampleAspect = detail::decodedSampleAspectRatio(
        *frame, {frame->sample_aspect_ratio, stream->sample_aspect_ratio, stream->codecpar->sample_aspect_ratio});
    RtspCameraFrame result{
        .width = static_cast<uint32_t>(frame->width), .height = static_cast<uint32_t>(frame->height),
        .rgba = {}, .pts = frame->pts == AV_NOPTS_VALUE ? std::nullopt : std::optional{frame->pts},
        .timeBase = {base.num, base.den}, .received = arrival.steady, .receivedWall = arrival.wall,
        .receiveIsPacket = correlated, .acquired = std::nullopt, .hardware = hardware.info(),
        .displayAspectRatio = sampleAspect.displayAspect(frame->width, frame->height),
        .sampleAspectRatio = sampleAspect,
    };
    result.acquired = wallSample(arrival);
    const int rowBytes = frame->width * 4;
    const int stride = (rowBytes + 31) & ~31;
    result.rgba.resize(static_cast<std::size_t>(stride) * result.height + AV_INPUT_BUFFER_PADDING_SIZE);
    uint8_t* output[] = {result.rgba.data(), nullptr, nullptr, nullptr};
    const int strides[] = {stride, 0, 0, 0};
    if (sws_scale(scale.get(), frame->data, frame->linesize, 0, frame->height, output, strides) != frame->height)
      throw RtspCameraError(Error::Unsupported);
    if (stride != rowBytes) {
      for (uint32_t y = 1; y < result.height; ++y)
        std::memmove(result.rgba.data() + static_cast<std::size_t>(rowBytes) * y,
                     result.rgba.data() + static_cast<std::size_t>(stride) * y, rowBytes);
    }
    result.rgba.resize(static_cast<std::size_t>(rowBytes) * result.height);
    watch.check();
    return result;
  }

  std::optional<RtspCameraFrame> next(std::stop_token stop) {
    ScopedRtspLogs quiet;
    if (!format) return std::nullopt;
    try {
      watch.begin(stop, awaitStartupIdr ? startupTimeout : timeout);
      int bytes{};
      unsigned packets{};
      for (;;) {
        av_frame_unref(frame.get());
        watch.check();
        try {
          if (!awaitIdr) {
            const auto received = avcodec_receive_frame(codec.get(), frame.get());
            watch.check();
            hardware.check(received, "The hardware decoder could not produce a camera frame.");
            if (received >= 0) {
              checkDimensions(frame->width, frame->height);
              hardware.receive(*frame);
              auto result = convert();
              retireRetryPackets();
              presented = true;
              return result;
            }
            if (profileTransition) {
              if (received != AVERROR_EOF && profileTransition->target == ProfileTransition::Target::Software)
                profileTransition->reason += " The previous decoder returned no frame before draining completed.";
              finishProfileTransition();
              continue;
            }
            if (received == AVERROR_EOF) break;
            if (received != AVERROR(EAGAIN) || draining) throw RtspCameraError(Error::Connection);
          }
          if (!sendPacket(bytes, packets)) break;
        } catch (const detail::HardwareDecodeFailure& error) {
          if (profileTransition) {
            profileTransition->reason += ' ';
            profileTransition->reason += error.what();
            finishProfileTransition(false);
            continue;
          }
          if (replayBufferedPackets(error.what())) continue;
          waitForSoftwareIdr(error.what());
          if (draining) break;
        }
      }
      discardRetryPackets();
      format.reset();
      return std::nullopt;
    } catch (...) {
      discardRetryPackets();
      format.reset();
      throw;
    }
  }

  std::chrono::milliseconds timeout;
  std::chrono::milliseconds startupTimeout;
  Watchdog watch;
  std::unique_ptr<AVFormatContext, FormatCloser> format{nullptr, {&watch}};
  detail::HardwareDecode hardware;
  std::unique_ptr<AVCodecContext, CodecCloser> codec;
  std::unique_ptr<AVPacket, PacketCloser> packet{av_packet_alloc()};
  std::unique_ptr<AVFrame, FrameCloser> frame{av_frame_alloc()};
  std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scale{nullptr, sws_freeContext};
  std::optional<PacketTap> tap;
  std::optional<HardwareVideoProfile> checkedVulkanProfile;
  std::optional<ProfileTransition> profileTransition;
  std::deque<std::unique_ptr<AVPacket, PacketCloser>> retryPackets;
  std::shared_ptr<const std::vector<uint8_t>> retryDecoderSeed;
  std::shared_ptr<const CameraH264Parameters> lastIdrParameters;
  AVStream* stream{};
  const AVCodec* decoder{};
  int retryBytes{};
  bool draining{}, awaitIdr{}, awaitStartupIdr{}, presented{}, inputEnded{};
};

RtspCameraDecoder::RtspCameraDecoder(const RtspCameraOptions& options, std::stop_token stop)
    : impl_(std::make_unique<Impl>(options, stop)) {}

std::optional<RtspCameraFrame> RtspCameraDecoder::next(std::stop_token stop) { return impl_->next(stop); }
const VideoHardwareInfo& RtspCameraDecoder::hardwareInfo() const noexcept { return impl_->hardware.info(); }

bool RtspCameraDecoder::backendAvailable() noexcept {
  return av_find_input_format("rtsp") && avcodec_find_decoder_by_name("h264");
}

#else

struct RtspCameraDecoder::Impl {};

RtspCameraDecoder::RtspCameraDecoder(const RtspCameraOptions&, std::stop_token) {
  throw RtspCameraError(Error::Unavailable);
}

std::optional<RtspCameraFrame> RtspCameraDecoder::next(std::stop_token) { return std::nullopt; }
const VideoHardwareInfo& RtspCameraDecoder::hardwareInfo() const noexcept {
  static const VideoHardwareInfo unavailable;
  return unavailable;
}
bool RtspCameraDecoder::backendAvailable() noexcept { return false; }

#endif

RtspCameraDecoder::~RtspCameraDecoder() = default;

} // namespace container::video
