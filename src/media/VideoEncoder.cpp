#include "Container/media/VideoEncoder.h"

#include <stdexcept>

#if defined(CONTAINER_HAS_FFMPEG_ENCODER) && CONTAINER_HAS_FFMPEG_ENCODER
#include "VideoHardwareFfmpeg.h"
#include "VideoStagingFile.h"

#include <algorithm>
#include <array>
#include <deque>
#include <limits>
#include <string_view>
#include <variant>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
}
#endif

namespace container::video {

#if defined(CONTAINER_HAS_FFMPEG_ENCODER) && CONTAINER_HAS_FFMPEG_ENCODER
namespace {

constexpr uint32_t kMaxVideoSide = 8192;
constexpr uint64_t kMaxVideoPixels = 16'777'216;
constexpr uint32_t kMaxEncodedFrames = 1'000'000;
constexpr std::size_t kMaxBufferedFrames = 64;
constexpr uint32_t kHardwareSurfaceLimit = 8;
constexpr AVRational kMatroskaNominalRate{25, 1};
#if defined(AV_PROFILE_H264_MAIN)
constexpr int kH264MainProfile = AV_PROFILE_H264_MAIN;
constexpr int kH264HighProfile = AV_PROFILE_H264_HIGH;
#else
constexpr int kH264MainProfile = FF_PROFILE_H264_MAIN;
constexpr int kH264HighProfile = FF_PROFILE_H264_HIGH;
#endif

struct EncodingProfile {
  const char* muxer;
  const char* encoder;
  AVPixelFormat pixelFormat;
};

const EncodingProfile* findProfile(VideoEncoding encoding) noexcept {
  static constexpr EncodingProfile h264{"mp4", "libopenh264", AV_PIX_FMT_YUV420P};
  static constexpr EncodingProfile ffv1{"matroska", "ffv1", AV_PIX_FMT_BGR0};
  switch (encoding) {
    case VideoEncoding::H264Mp4: return &h264;
    case VideoEncoding::Ffv1Matroska: return &ffv1;
  }
  return nullptr;
}

AVRational rational(TimeBase base) noexcept { return {base.numerator, base.denominator}; }

bool positive(AVRational rational) noexcept { return rational.num > 0 && rational.den > 0; }

std::string ffmpegFailure(int result, std::string_view action) {
  std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
  av_strerror(result, message.data(), message.size());
  return std::string(action) + ": " + message.data() + ".";
}

void requireResult(int result, std::string_view action) {
  if (result < 0) throw std::runtime_error(ffmpegFailure(result, action));
}

int64_t rescaleExact(int64_t tick, AVRational from, AVRational to) {
  const auto mapped = av_rescale_q(tick, from, to);
  if (mapped == AV_NOPTS_VALUE || av_compare_ts(tick, from, mapped, to) != 0)
    throw std::invalid_argument("The video timestamp is not exactly representable in the muxer time base.");
  return mapped;
}

struct FreeCodec {
  void operator()(AVCodecContext* codec) const noexcept { avcodec_free_context(&codec); }
};

struct FreeFrame {
  void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct FreePacket {
  void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

struct FreeFrameConstraints {
  void operator()(AVHWFramesConstraints* constraints) const noexcept { av_hwframe_constraints_free(&constraints); }
};

struct FreePixelFormats {
  void operator()(AVPixelFormat* formats) const noexcept { av_free(formats); }
};

using CodecPtr = std::unique_ptr<AVCodecContext, FreeCodec>;
using FramePtr = std::unique_ptr<AVFrame, FreeFrame>;

struct HardwareEncodingProfile {
  const char* encoder;
  AVHWDeviceType device;
  AVPixelFormat pixelFormat;
  int h264Profile;
  const char* h264ProfileName;
};

const HardwareEncodingProfile* hardwareProfile(VideoHardwareBackend backend) noexcept {
  // Drivers can advertise H.264 Main and still reject its SPS/PPS feedback
  // during encoder open. Vulkan uses High with the same 8-bit NV12 input.
  static constexpr HardwareEncodingProfile vulkan{
      "h264_vulkan", AV_HWDEVICE_TYPE_VULKAN, AV_PIX_FMT_VULKAN, kH264HighProfile, "high"};
  static constexpr HardwareEncodingProfile cuda{
      "h264_nvenc", AV_HWDEVICE_TYPE_CUDA, AV_PIX_FMT_CUDA, kH264MainProfile, "main"};
  switch (backend) {
    case VideoHardwareBackend::Vulkan: return &vulkan;
    case VideoHardwareBackend::Cuda: return &cuda;
    default: return nullptr;
  }
}

bool supportsFrames(const AVCodec& encoder, const HardwareEncodingProfile& profile) noexcept {
  for (int i = 0; const auto* config = avcodec_get_hw_config(&encoder, i); ++i) {
    if (config->device_type == profile.device && config->pix_fmt == profile.pixelFormat &&
        (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX))
      return true;
  }
  return false;
}

bool containsPixelFormat(const AVPixelFormat* formats, AVPixelFormat expected) noexcept {
  if (!formats) return false;
  for (auto item = formats; *item != AV_PIX_FMT_NONE; ++item)
    if (*item == expected) return true;
  return false;
}

AvBufferRefPtr makeHardwareFrames(const HardwareDevice& device, const HardwareEncodingProfile& profile,
                                  const AVCodecContext& codec) {
  const std::unique_ptr<AVHWFramesConstraints, FreeFrameConstraints> constraints{
      av_hwdevice_get_hwframe_constraints(device.reference.get(), nullptr)};
  if (!constraints || !containsPixelFormat(constraints->valid_hw_formats, profile.pixelFormat) ||
      (constraints->valid_sw_formats && !containsPixelFormat(constraints->valid_sw_formats, AV_PIX_FMT_NV12)) ||
      codec.width < constraints->min_width || codec.width > constraints->max_width ||
      codec.height < constraints->min_height || codec.height > constraints->max_height)
    throw std::runtime_error("The encoding device does not support NV12 hardware frames at this resolution.");
  AvBufferRefPtr frames{av_hwframe_ctx_alloc(device.reference.get())};
  if (!frames) throw std::runtime_error("Could not allocate the hardware encoder frames context.");
  auto* context = reinterpret_cast<AVHWFramesContext*>(frames->data);
  context->format = profile.pixelFormat;
  context->sw_format = AV_PIX_FMT_NV12;
  context->width = codec.width;
  context->height = codec.height;
  // The encoder owns a fixed-size input ring, so let FFmpeg allocate its
  // frame buffers on demand as valid surfaces are added to that ring.
  context->initial_pool_size = 0;
  if (profile.device == AV_HWDEVICE_TYPE_VULKAN) {
    const auto error = configureVulkanH264EncodeFrames(*context, profile.h264Profile);
    if (!error.empty()) throw std::runtime_error(error);
  }
  requireResult(av_hwframe_ctx_init(frames.get()), "Could not initialize NV12 hardware encoding surfaces");
  AVPixelFormat* uploadFormats{};
  const int upload = av_hwframe_transfer_get_formats(frames.get(), AV_HWFRAME_TRANSFER_DIRECTION_TO, &uploadFormats, 0);
  const std::unique_ptr<AVPixelFormat, FreePixelFormats> formats(uploadFormats);
  requireResult(upload, "Could not query the encoding device's NV12 upload formats");
  if (!containsPixelFormat(formats.get(), AV_PIX_FMT_NV12))
    throw std::runtime_error("The hardware encoder does not accept uploads from CPU NV12 frames.");
  return frames;
}

FramePtr makeInputFrame(const AVCodecContext& codec, AVPixelFormat format) {
  FramePtr frame{av_frame_alloc()};
  if (!frame) throw std::runtime_error("Could not allocate the encoder's CPU input frame.");
  frame->format = format;
  frame->width = codec.width;
  frame->height = codec.height;
  frame->color_range = codec.color_range;
  frame->colorspace = codec.colorspace;
  frame->color_primaries = codec.color_primaries;
  frame->color_trc = codec.color_trc;
  frame->chroma_location = codec.chroma_sample_location;
  requireResult(av_frame_get_buffer(frame.get(), 32), "Could not allocate video input pixels");
  return frame;
}

FramePtr allocateHardwareSurface(AVBufferRef* frames) {
  FramePtr frame{av_frame_alloc()};
  if (!frame) throw std::runtime_error("Could not allocate a hardware encoder frame.");
  requireResult(av_hwframe_get_buffer(frames, frame.get(), 0), "Could not allocate an NV12 encoding surface");
  return frame;
}

void probeHardwareUpload(const AVFrame& input, AVFrame& surface) {
  for (int y = 0; y < input.height; ++y)
    std::fill_n(input.data[0] + static_cast<std::size_t>(y) * input.linesize[0], input.width, uint8_t{16});
  for (int y = 0; y < input.height / 2; ++y)
    std::fill_n(input.data[1] + static_cast<std::size_t>(y) * input.linesize[1], input.width, uint8_t{128});
  requireResult(av_hwframe_transfer_data(&surface, &input, 0), "Could not upload an NV12 frame to the hardware encoder");
}

void convertToBgr0(std::span<const uint8_t> rgba, AVFrame& frame) noexcept {
  const auto stride = static_cast<std::size_t>(frame.width) * 4;
  for (int y = 0; y < frame.height; ++y) {
    const auto* src = rgba.data() + static_cast<std::size_t>(y) * stride;
    auto* out = frame.data[0] + static_cast<std::size_t>(y) * frame.linesize[0];
    for (int x = 0; x < frame.width; ++x, src += 4, out += 4) {
      out[0] = src[2];
      out[1] = src[1];
      out[2] = src[0];
      out[3] = 0;
    }
  }
}

// The planar software input and interleaved NV12 upload use the same BT.709
// limited-range samples, centered vertically and left-sited horizontally.
void convertToBt709(std::span<const uint8_t> rgba, AVFrame& frame) noexcept {
  constexpr int luminanceScale = 10'000;
  constexpr int redScale = 2'126, greenScale = 7'152, blueScale = 722;
  constexpr int lumaDenominator = 255 * luminanceScale;
  const auto chroma = [](int channelSum, int lumaSum, int channelScale) {
    const int64_t denominator = 8 * 255 * 2 * (luminanceScale - channelScale);
    const int64_t difference = int64_t{channelSum} * luminanceScale - lumaSum;
    return static_cast<uint8_t>((128 * denominator + 224 * difference + denominator / 2) / denominator);
  };
  const bool interleaved = frame.format == AV_PIX_FMT_NV12;
  const auto stride = static_cast<std::size_t>(frame.width) * 4;
  for (int y = 0; y < frame.height; y += 2) {
    auto* u = frame.data[1] + static_cast<std::size_t>(y / 2) * frame.linesize[1];
    auto* v = interleaved ? u + 1 : frame.data[2] + static_cast<std::size_t>(y / 2) * frame.linesize[2];
    const int chromaStride = interleaved ? 2 : 1;
    for (int x = 0; x < frame.width; x += 2) {
      int redSum{}, blueSum{}, lumaSum{};
      for (int dy = 0; dy < 2; ++dy) {
        const auto* src = rgba.data() + static_cast<std::size_t>(y + dy) * stride + x * 4;
        auto* luma = frame.data[0] + static_cast<std::size_t>(y + dy) * frame.linesize[0] + x;
        const auto* left = x > 0 ? src - 4 : src;
        redSum += left[0];
        blueSum += left[2];
        lumaSum += redScale * left[0] + greenScale * left[1] + blueScale * left[2];
        for (int dx = 0; dx < 2; ++dx, src += 4) {
          const int intensity = redScale * src[0] + greenScale * src[1] + blueScale * src[2];
          const int weight = 2 - dx;
          luma[dx] = static_cast<uint8_t>(16 + (219 * intensity + lumaDenominator / 2) / lumaDenominator);
          redSum += weight * src[0];
          blueSum += weight * src[2];
          lumaSum += weight * intensity;
        }
      }
      u[x / 2 * chromaStride] = chroma(blueSum, lumaSum, blueScale);
      v[x / 2 * chromaStride] = chroma(redSum, lumaSum, redScale);
    }
  }
}

} // namespace

struct VideoEncoderDevice::Impl {
  struct RejectedProfile {
    HardwareVideoProfile profile;
    std::string reason, vulkanDeviceUuid;
  };
  std::string selector;
  std::variant<HardwareDevice, RejectedProfile> state;
};

struct VideoEncoder::Impl {
  Impl(const std::filesystem::path& stage, const VideoEncoderSettings& options, VideoEncoderDevice* checkpointDevice)
      : settings(options), inputBase(rational(settings.timeBase)) {
    const auto* profile = findProfile(settings.encoding);
    if (!profile) throw std::invalid_argument("Choose a supported video encoding.");
    const bool isH264 = settings.encoding == VideoEncoding::H264Mp4;
    if (settings.width == 0 || settings.height == 0 || settings.width > kMaxVideoSide ||
        settings.height > kMaxVideoSide || uint64_t{settings.width} * settings.height > kMaxVideoPixels)
      throw std::invalid_argument("Video dimensions must fit within 8192 per axis and 16,777,216 pixels.");
    if (isH264 && ((settings.width % 2) || (settings.height % 2)))
      throw std::invalid_argument("H.264 requires even video width and height.");
    if (settings.sampleAspectRatio) {
      const auto [numerator, denominator] = *settings.sampleAspectRatio;
      if (numerator <= 0 || denominator <= 0 ||
          av_image_check_sar(settings.width, settings.height, {numerator, denominator}) < 0)
        throw std::invalid_argument("The sample aspect ratio must have positive terms and fit the video dimensions.");
      av_reduce(&sampleAspect.num, &sampleAspect.den, numerator, denominator, std::numeric_limits<int>::max());
    }
    if (isH264 && (settings.bitrateBitsPerSecond < 10'000 || settings.bitrateBitsPerSecond > 100'000'000))
      throw std::invalid_argument("H.264 video bitrate must be between 10,000 and 100,000,000 bits per second.");
    if (!positive(inputBase) || (settings.frameRate && !positive(rational(*settings.frameRate))))
      throw std::invalid_argument("Video time base and frame rate must have positive rational terms.");
    if (!isH264 && !settings.frameRate && avformat_version() < AV_VERSION_INT(60, 16, 100))
      throw std::invalid_argument("Variable frame durations in Matroska require FFmpeg 6.1 or later. Choose MP4 or a constant frame rate.");
    const auto cfrRate = settings.frameRate ? rational(*settings.frameRate) : AVRational{0, 1};
    if (settings.frameRate) {
      cfrDuration = rescaleExact(1, av_inv_q(cfrRate), inputBase);
      if (cfrDuration == 0) throw std::invalid_argument("The video time base is too coarse for this frame rate.");
    }

    AVFormatContext* opened{};
    const auto allocation = avformat_alloc_output_context2(&opened, nullptr, profile->muxer, nullptr);
    muxer.reset(opened);
    requireResult(allocation, "Could not initialize the video container");
    if (!muxer) throw std::runtime_error("Could not allocate the video container.");
    if (!packet) throw std::runtime_error("Could not allocate an encoding packet.");
    openConfiguredCodec(*profile, isH264, checkpointDevice);
    if (settings.sampleAspectRatio) frame->sample_aspect_ratio = sampleAspect;
    stream = avformat_new_stream(muxer.get(), nullptr);
    if (!stream) throw std::runtime_error("Could not allocate a video stream.");
    requireResult(avcodec_parameters_from_context(stream->codecpar, codec.get()), "Could not configure the video stream");
    if (settings.sampleAspectRatio) {
      // MP4 writes its pixel aspect from the codec parameters. Matroska
      // derives the display dimensions from the stream's sample aspect.
      stream->codecpar->sample_aspect_ratio = sampleAspect;
      stream->sample_aspect_ratio = sampleAspect;
    }
    stream->time_base = inputBase;
    // A nominal Matroska DefaultDuration makes the muxer write explicit
    // BlockDuration fields when an actual packet duration differs from it.
    stream->avg_frame_rate = settings.frameRate || isH264 ? cfrRate : kMatroskaNominalRate;
    if (isH264) {
      requireResult(av_opt_set_int(muxer->priv_data, "video_track_timescale", inputBase.den, 0),
                    "Could not configure MP4 timestamp precision");
      requireResult(av_opt_set_int(muxer->priv_data, "movie_timescale", inputBase.den, 0),
                    "Could not configure MP4 movie duration precision");
    }
    output.emplace(stage, settings.maxOutputBytes);
    io = detail::makeVideoOutputIo(*output);
    muxer->pb = io.get();
    muxer->flags |= AVFMT_FLAG_CUSTOM_IO;
    requireResult(avformat_write_header(muxer.get(), nullptr), "Could not write the video container header");
    if (!positive(stream->time_base)) throw std::runtime_error("The video container selected an invalid time base.");
    if (cfrDuration) (void)rescaleExact(*cfrDuration, inputBase, stream->time_base);
  }

  ~Impl() noexcept {
    if (finished || hardwareInfo.backend != VideoHardwareBackend::Vulkan || !codec || !packet || pending.empty()) return;
    // Vulkan pictures can own output buffers which FFmpeg releases only when
    // receiving their packets. Complete those submissions on abandonment,
    // discarding packets without writing or committing the cancelled movie.
    av_packet_unref(packet.get());
    auto sent = avcodec_send_frame(codec.get(), nullptr);
    if (sent < 0 && sent != AVERROR(EAGAIN) && sent != AVERROR_EOF) return;
    // One packet per admitted H.264 frame, plus a flush retry and EOF. Keep
    // teardown bounded even if a failed codec no longer makes progress.
    for (uint32_t attempt = 0; attempt < kHardwareSurfaceLimit + 2; ++attempt) {
      const auto received = avcodec_receive_packet(codec.get(), packet.get());
      av_packet_unref(packet.get());
      if (received >= 0) continue;
      if (received == AVERROR(EAGAIN) && sent == AVERROR(EAGAIN)) {
        sent = avcodec_send_frame(codec.get(), nullptr);
        if (sent >= 0) continue;
      }
      break;
    }
  }

  CodecPtr makeCodec(const AVCodec* encoder, AVPixelFormat format, bool isH264) const {
    CodecPtr candidate{avcodec_alloc_context3(encoder)};
    if (!candidate) throw std::runtime_error("Could not allocate a video codec context.");
    candidate->width = static_cast<int>(settings.width);
    candidate->height = static_cast<int>(settings.height);
    candidate->pix_fmt = format;
    candidate->time_base = inputBase;
    candidate->framerate = settings.frameRate ? rational(*settings.frameRate) : AVRational{30, 1};
    candidate->sample_aspect_ratio = sampleAspect;
    candidate->color_range = isH264 ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG;
    candidate->colorspace = isH264 ? AVCOL_SPC_BT709 : AVCOL_SPC_RGB;
    candidate->color_primaries = AVCOL_PRI_BT709;
    candidate->color_trc = AVCOL_TRC_IEC61966_2_1;
    candidate->chroma_sample_location = isH264 ? AVCHROMA_LOC_LEFT : AVCHROMA_LOC_UNSPECIFIED;
    candidate->thread_count = 1;
    candidate->max_b_frames = 0;
    if (muxer->oformat->flags & AVFMT_GLOBALHEADER) candidate->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (isH264) candidate->bit_rate = static_cast<int64_t>(settings.bitrateBitsPerSecond);
    return candidate;
  }

  void openCodec(AVCodecContext& candidate, const AVCodec* encoder) const {
    requireResult(avcodec_open2(&candidate, encoder, nullptr), "Could not open the video encoder for these settings");
    if (av_cmp_q(candidate.time_base, inputBase) != 0)
      throw std::runtime_error("The video codec changed the requested time base.");
    if (candidate.max_b_frames != 0)
      throw std::runtime_error("The video codec did not accept non-reordered encoding.");
  }

  void initializeHardwareCodec(const AVCodec& encoder, VideoHardwareBackend backend,
                               const HardwareEncodingProfile& profile, const HardwareDevice& device) {
    try {
      auto candidate = makeCodec(&encoder, profile.pixelFormat, true);
      candidate->sw_pix_fmt = AV_PIX_FMT_NV12;
      candidate->gop_size = 60;
      candidate->refs = 1;
      requireResult(av_opt_set(candidate->priv_data, "profile", profile.h264ProfileName, 0), "Could not set the H.264 hardware profile");
      if (backend == VideoHardwareBackend::Vulkan) {
        requireResult(av_opt_set_int(candidate->priv_data, "async_depth", 2, 0), "Could not bound the Vulkan encoder queue");
      } else {
        requireResult(av_opt_set_int(candidate->priv_data, "surfaces", kHardwareSurfaceLimit, 0), "Could not bound NVENC surfaces");
        requireResult(av_opt_set_int(candidate->priv_data, "delay", 0, 0), "Could not disable NVENC output delay");
        requireResult(av_opt_set_int(candidate->priv_data, "rc-lookahead", 0, 0), "Could not disable NVENC lookahead");
        requireResult(av_opt_set_int(candidate->priv_data, "zerolatency", 1, 0), "Could not disable NVENC frame reordering");
      }
      candidate->hw_frames_ctx = makeHardwareFrames(device, profile, *candidate).release();
      openCodec(*candidate, &encoder);
      if (!candidate->extradata || candidate->extradata_size <= 0)
        throw std::runtime_error("The hardware encoder did not supply the H.264 headers required by MP4.");
      auto input = makeInputFrame(*candidate, AV_PIX_FMT_NV12);
      auto first = allocateHardwareSurface(candidate->hw_frames_ctx);
      probeHardwareUpload(*input, *first);

      codec = std::move(candidate);
      frame = std::move(input);
      surfaces.front() = std::move(first);
      hardwareInfo.backend = backend;
      hardwareInfo.device = device.name;
      hardwareInfo.surfaceLimit = kHardwareSurfaceLimit;
    } catch (const std::runtime_error& error) {
      throw std::runtime_error(describeHardwareVideoFailure(backend, device.name, error.what()));
    }
  }

  void openHardwareCodec(VideoHardwareBackend backend, const HardwareEncodingProfile& profile,
                         const VideoHardwareOptions& options, VideoEncoderDevice* checkpointDevice) {
    const auto* encoder = avcodec_find_encoder_by_name(profile.encoder);
    if (!encoder || !supportsFrames(*encoder, profile))
      throw std::runtime_error(describeHardwareVideoFailure(backend, {},
          std::string("This FFmpeg build lacks the ") + profile.encoder + " hardware frame encoder."));

    const bool retainDevice = checkpointDevice && backend == VideoHardwareBackend::Vulkan;
    const HardwareVideoProfile streamProfile{
        .codec = AV_CODEC_ID_H264, .profile = profile.h264Profile, .pixelFormat = AV_PIX_FMT_NV12,
        .width = settings.width, .height = settings.height};
    using Checkpoint = VideoEncoderDevice::Impl;
    const auto tryInitialize = [&](const HardwareDevice& device, bool reused) {
      if (backend == VideoHardwareBackend::Vulkan) hardwareInfo.vulkanDeviceUuid = device.vulkanDeviceUuid;
      const auto capability = checkHardwareVideoProfile(device, VideoHardwareDirection::Encode, streamProfile);
      if (!capability.reason.empty()) {
        auto reason = describeHardwareVideoFailure(backend, device.name, capability.reason);
        if (retainDevice && capability.definitive && !device.vulkanDeviceUuid.empty()) {
          Checkpoint::RejectedProfile rejected{streamProfile, reason, device.vulkanDeviceUuid};
          checkpointDevice->impl_ = std::make_unique<Checkpoint>(Checkpoint{options.device, std::move(rejected)});
          throw std::runtime_error(std::move(reason));
        }
        if (reused) return false;
        throw std::runtime_error(std::move(reason));
      }
      try {
        initializeHardwareCodec(*encoder, backend, profile, device);
        return true;
      } catch (const std::runtime_error&) {
        // A stale device must not prevent a fresh attempt at this checkpoint.
        if (!reused) throw;
        return false;
      }
    };

    if (retainDevice && checkpointDevice->impl_) {
      const auto& checkpoint = *checkpointDevice->impl_;
      if (checkpoint.selector == options.device) {
        const auto* rejected = std::get_if<Checkpoint::RejectedProfile>(&checkpoint.state);
        if (rejected && rejected->profile == streamProfile) {
          hardwareInfo.vulkanDeviceUuid = rejected->vulkanDeviceUuid;
          throw std::runtime_error(rejected->reason);
        }
        const auto* device = std::get_if<HardwareDevice>(&checkpoint.state);
        if (device && tryInitialize(*device, true)) return;
      }
      checkpointDevice->reset();
    }

    auto device = openHardwareDevice(backend, options);
    if (!device.reference)
      throw std::runtime_error(device.reason.empty() ? "Could not open the hardware encoding device." : device.reason);
    tryInitialize(device, false);
    if (retainDevice) {
      checkpointDevice->impl_ = std::make_unique<Checkpoint>(Checkpoint{options.device, std::move(device)});
    }
  }

  void openConfiguredCodec(const EncodingProfile& profile, bool isH264, VideoEncoderDevice* checkpointDevice) {
    const auto options = settings.hardware ? *settings.hardware : configuredVideoHardware(VideoHardwareDirection::Encode);
    hardwareInfo.reason = options.configurationError;
    if (checkpointDevice && (!isH264 || !options.configurationError.empty() ||
        (options.backend != VideoHardwareBackend::Vulkan && options.backend != VideoHardwareBackend::Auto))) {
      checkpointDevice->reset();
    }
    if (isH264 && options.configurationError.empty()) {
      for (const auto backend : hardwareCandidates(options)) {
        const auto* candidate = hardwareProfile(backend);
        if (!candidate) continue;
        try {
          openHardwareCodec(backend, *candidate, options, checkpointDevice);
          return;
        } catch (const std::runtime_error& error) {
          if (!hardwareInfo.reason.empty()) hardwareInfo.reason += ' ';
          hardwareInfo.reason += error.what();
        }
      }
    }
    const auto* encoder = avcodec_find_encoder_by_name(profile.encoder);
    if (!encoder) {
      const auto software = std::string("This FFmpeg build lacks the ") + profile.encoder + " video encoder.";
      throw std::runtime_error(hardwareInfo.reason.empty() ? software : hardwareInfo.reason + ' ' + software);
    }
    codec = makeCodec(encoder, profile.pixelFormat, isH264);
    if (isH264)
      requireResult(av_opt_set_int(codec->priv_data, "allow_skip_frames", 0, 0), "Could not disable encoder frame skipping");
    openCodec(*codec, encoder);
    frame = makeInputFrame(*codec, profile.pixelFormat);
    if (!isH264) {
      if (!hardwareInfo.reason.empty()) hardwareInfo.reason += ' ';
      hardwareInfo.reason += "FFV1 uses software encoding.";
    } else if (hardwareInfo.reason.empty()) {
      hardwareInfo.reason = "Software encoding selected.";
    }
  }

  AVFrame* frameToSubmit() {
    if (!codec->hw_frames_ctx) return frame.get();
    const auto slot = std::ranges::find_if(surfaces, [](const auto& candidate) {
      return !candidate || av_frame_is_writable(candidate.get());
    });
    if (slot == surfaces.end()) throw std::runtime_error("The hardware video encoder exceeded its input surface limit.");
    if (!*slot) *slot = allocateHardwareSurface(codec->hw_frames_ctx);
    requireResult(av_hwframe_transfer_data(slot->get(), frame.get(), 0), "Could not upload an NV12 frame to the hardware encoder");
    requireResult(av_frame_copy_props(slot->get(), frame.get()), "Could not copy the hardware video frame timestamps");
    return slot->get();
  }

  [[nodiscard]] VideoEncodeFailure codecFailure(std::string_view message) const {
    if (hardwareInfo.backend == VideoHardwareBackend::Software) return VideoEncodeFailure(std::string(message));
    return VideoEncodeFailure(describeHardwareVideoFailure(hardwareInfo.backend, hardwareInfo.device, message));
  }

  void requireOutput(int result, std::string_view action) const {
    const int error = io->error < 0 ? io->error : result;
    if (error == AVERROR(EFBIG))
      throw VideoEncodeFailure("The encoded video exceeds its configured byte limit of " +
                               std::to_string(settings.maxOutputBytes) + " bytes.");
    if (error < 0) throw VideoEncodeFailure(ffmpegFailure(error, action));
  }

  // The supported encoders do not reorder frames. An unexpected or missing
  // packet is an export failure, even if the FFmpeg calls themselves succeeded.
  int receivePackets() {
    for (;;) {
      const auto received = avcodec_receive_packet(codec.get(), packet.get());
      if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return received;
      requireResult(received, "Could not encode a video frame");
      if (pending.empty() || pending.front().pts != packet->pts ||
          (packet->dts != AV_NOPTS_VALUE && packet->dts != packet->pts))
        throw std::runtime_error("The video encoder changed the frame timestamp or order.");
      const auto original = pending.front();
      const auto mapped = mapTimestamp(original);
      packet->pts = packet->dts = mapped.pts;
      packet->duration = mapped.durationPts;
      packet->stream_index = stream->index;
      requireOutput(av_interleaved_write_frame(muxer.get(), packet.get()), "Could not write an encoded video packet");
      pending.pop_front();
    }
  }

  [[nodiscard]] VideoEncoderTimestamp mapTimestamp(VideoEncoderTimestamp input) const {
    const auto duration = rescaleExact(input.durationPts, inputBase, stream->time_base);
    if (settings.encoding == VideoEncoding::H264Mp4 && duration >= std::numeric_limits<int32_t>::max())
      throw std::invalid_argument("The video frame duration exceeds the MP4 timestamp limit.");
    return {rescaleExact(input.pts, inputBase, stream->time_base), duration};
  }

  VideoEncoderSettings settings;
  AVRational inputBase;
  AVRational sampleAspect{1, 1};
  std::optional<detail::StagedFile> output;
  std::unique_ptr<AVIOContext, detail::FreeIo> io;
  std::unique_ptr<AVFormatContext, decltype(&avformat_free_context)> muxer{nullptr, avformat_free_context};
  CodecPtr codec;
  FramePtr frame;
  std::array<FramePtr, kHardwareSurfaceLimit> surfaces;
  VideoHardwareInfo hardwareInfo;
  std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
  std::deque<VideoEncoderTimestamp> pending;
  AVStream* stream{};
  std::optional<int64_t> cfrDuration;
  int64_t nextPts{};
  uint32_t frameCount{};
  bool finished{}, failed{};
};

VideoEncoder::VideoEncoder(const std::filesystem::path& stagedOutput, const VideoEncoderSettings& settings,
                           VideoEncoderDevice* checkpointDevice)
    : impl_(std::make_unique<Impl>(stagedOutput, settings, checkpointDevice)) {}

TimeBase VideoEncoder::outputTimeBase() const noexcept {
  const auto base = impl_->stream->time_base;
  return {base.num, base.den};
}

const VideoHardwareInfo& VideoEncoder::hardware() const noexcept { return impl_->hardwareInfo; }

VideoEncoderTimestamp VideoEncoder::append(std::span<const uint8_t> rgba, int64_t pts, int64_t durationPts) {
  auto& state = *impl_;
  if (state.finished || state.failed) throw std::logic_error("The video encoder is closed.");
  if (state.frameCount == kMaxEncodedFrames) throw std::length_error("The video export is limited to 1,000,000 frames.");
  const auto requiredBytes = static_cast<std::size_t>(state.settings.width) * state.settings.height * 4;
  if (rgba.size() != requiredBytes) throw std::invalid_argument("Video pixels do not match the output dimensions.");
  if (pts != state.nextPts || durationPts <= 0 || pts > std::numeric_limits<int64_t>::max() - durationPts)
    throw std::invalid_argument("Video timestamps must cover contiguous positive intervals starting at zero.");
  if (state.cfrDuration && durationPts != *state.cfrDuration)
    throw std::invalid_argument("The video frame duration does not match the declared constant frame rate.");
  const VideoEncoderTimestamp original{pts, durationPts};
  const auto mapped = state.mapTimestamp(original);
  (void)rescaleExact(pts + durationPts, state.inputBase, state.stream->time_base);

  state.failed = true;
  try {
    const auto bufferedLimit = state.hardwareInfo.surfaceLimit ? state.hardwareInfo.surfaceLimit : kMaxBufferedFrames;
    if (state.pending.size() >= bufferedLimit)
      throw std::runtime_error("The video encoder exceeded its buffered frame limit.");
    requireResult(av_frame_make_writable(state.frame.get()), "Could not prepare the next video frame buffer");
    if (state.settings.encoding == VideoEncoding::H264Mp4) convertToBt709(rgba, *state.frame);
    else convertToBgr0(rgba, *state.frame);
    state.frame->pts = pts;
#if LIBAVUTIL_VERSION_MAJOR >= 58
    state.frame->duration = durationPts;
#endif
    state.pending.push_back(original);
    requireResult(avcodec_send_frame(state.codec.get(), state.frameToSubmit()), "Could not submit a video frame");
    if (state.receivePackets() != AVERROR(EAGAIN)) throw std::runtime_error("The video encoder stopped before finalization.");
  } catch (const VideoEncodeFailure&) {
    throw;
  } catch (const std::runtime_error& error) {
    throw state.codecFailure(error.what());
  }
  state.nextPts = pts + durationPts;
  ++state.frameCount;
  state.failed = false;
  return mapped;
}

void VideoEncoder::finish() {
  auto& state = *impl_;
  if (state.finished) return;
  if (state.failed || state.nextPts == 0) throw std::logic_error("The video encoder has no complete export to finalize.");
  state.failed = true;
  try {
    requireResult(avcodec_send_frame(state.codec.get(), nullptr), "Could not drain the video encoder");
    if (state.receivePackets() != AVERROR_EOF || !state.pending.empty())
      throw std::runtime_error("The video encoder did not flush every submitted frame.");
  } catch (const VideoEncodeFailure&) {
    throw;
  } catch (const std::runtime_error& error) {
    throw state.codecFailure(error.what());
  }
  state.requireOutput(av_write_trailer(state.muxer.get()), "Could not finalize the video container");
  avio_flush(state.io.get());
  state.requireOutput(0, "Could not flush the encoded video data");
  try {
    state.output->commit();
  } catch (const std::runtime_error& error) {
    throw VideoEncodeFailure(error.what());
  }
  state.finished = true;
  state.failed = false;
}

bool VideoEncoder::backendAvailable() noexcept { return true; }

bool VideoEncoder::supportsEncoding(
    VideoEncoding encoding, const std::optional<VideoHardwareOptions>& hardware) noexcept {
  const auto* profile = findProfile(encoding);
  if (!profile || !av_guess_format(profile->muxer, nullptr, nullptr)) return false;
  if (avcodec_find_encoder_by_name(profile->encoder)) return true;
  if (encoding != VideoEncoding::H264Mp4) return false;
  try {
    const auto options = hardware ? *hardware : configuredVideoHardware(VideoHardwareDirection::Encode);
    if (!options.configurationError.empty()) return false;
    for (const auto backend : hardwareCandidates(options)) {
      if (const auto* candidate = hardwareProfile(backend)) {
        const auto* encoder = avcodec_find_encoder_by_name(candidate->encoder);
        if (encoder && supportsFrames(*encoder, *candidate)) return true;
      }
    }
  } catch (...) {
    return false;
  }
  return false;
}

#else

namespace {
[[noreturn]] void unavailable() {
  throw std::runtime_error("Local video export is unavailable. Rebuild with the optional FFmpeg encoder enabled.");
}
} // namespace

struct VideoEncoder::Impl {};
struct VideoEncoderDevice::Impl {};

VideoEncoder::VideoEncoder(const std::filesystem::path&, const VideoEncoderSettings&, VideoEncoderDevice*) { unavailable(); }
TimeBase VideoEncoder::outputTimeBase() const noexcept { return {}; }
const VideoHardwareInfo& VideoEncoder::hardware() const noexcept {
  static const VideoHardwareInfo info;
  return info;
}
VideoEncoderTimestamp VideoEncoder::append(std::span<const uint8_t>, int64_t, int64_t) { unavailable(); }
void VideoEncoder::finish() { unavailable(); }
bool VideoEncoder::backendAvailable() noexcept { return false; }
bool VideoEncoder::supportsEncoding(VideoEncoding, const std::optional<VideoHardwareOptions>&) noexcept {
  return false;
}

#endif

bool VideoEncoder::supportsEncoding(VideoEncoding encoding) noexcept {
  return supportsEncoding(encoding, std::nullopt);
}

VideoEncoder::~VideoEncoder() = default;
VideoEncoderDevice::VideoEncoderDevice() = default;
VideoEncoderDevice::~VideoEncoderDevice() = default;
void VideoEncoderDevice::reset() noexcept { impl_.reset(); }

} // namespace container::video
