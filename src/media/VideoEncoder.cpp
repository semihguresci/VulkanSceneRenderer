#include "Container/media/VideoEncoder.h"

#include <stdexcept>

#if defined(CONTAINER_HAS_FFMPEG_ENCODER) && CONTAINER_HAS_FFMPEG_ENCODER
#include <array>
#include <cerrno>
#include <cstdio>
#include <deque>
#include <fstream>
#include <limits>
#include <string_view>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}
#endif

namespace container::video {

#if defined(CONTAINER_HAS_FFMPEG_ENCODER) && CONTAINER_HAS_FFMPEG_ENCODER
namespace {

constexpr uint32_t kMaxVideoSide = 8192;
constexpr uint64_t kMaxVideoPixels = 16'777'216;
constexpr int64_t kMaxVideoBytes = 32ll * 1024 * 1024 * 1024;
constexpr uint32_t kMaxEncodedFrames = 1'000'000;
constexpr std::size_t kMaxBufferedFrames = 64;
constexpr int kAvioBufferSize = 64 * 1024;
constexpr AVRational kMatroskaNominalRate{25, 1};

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

void requireResult(int result, std::string_view action) {
  if (result >= 0) return;
  std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
  av_strerror(result, message.data(), message.size());
  throw std::runtime_error(std::string(action) + ": " + message.data() + ".");
}

int64_t rescaleExact(int64_t tick, AVRational from, AVRational to) {
  const auto mapped = av_rescale_q(tick, from, to);
  if (mapped == AV_NOPTS_VALUE || av_compare_ts(tick, from, mapped, to) != 0)
    throw std::invalid_argument("The video timestamp is not exactly representable in the muxer time base.");
  return mapped;
}

// Custom seekable AVIO keeps local Unicode paths native and makes it impossible
// for an output name to select an FFmpeg network protocol.
class StagedFile {
 public:
  explicit StagedFile(const std::filesystem::path& path) {
    if (path.empty() || path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
      throw std::invalid_argument("Choose a new local video staging file.");
    path_ = std::filesystem::absolute(path);
    output_.open(path_, std::ios::binary | std::ios::noreplace);
    if (!output_) throw std::runtime_error("Could not create the new video staging file.");
  }

  ~StagedFile() {
    if (committed_) return;
    output_.close();
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }

  void commit() {
    output_.flush();
    if (!output_) throw std::runtime_error("Could not flush the video staging file.");
    output_.close();
    if (!output_) throw std::runtime_error("Could not close the video staging file.");
    committed_ = true;
  }

  // FFmpeg changed the callback's pointer to const in libavformat 61.
#if LIBAVFORMAT_VERSION_MAJOR >= 61
  static int write(void* opaque, const uint8_t* bytes, int count) noexcept {
#else
  static int write(void* opaque, uint8_t* bytes, int count) noexcept {
#endif
    auto& file = *static_cast<StagedFile*>(opaque);
    if (count < 0 || count > kMaxVideoBytes - file.position_) return AVERROR(EFBIG);
    try {
      file.output_.write(reinterpret_cast<const char*>(bytes), count);
      if (!file.output_) return AVERROR(EIO);
      file.position_ += count;
      if (file.position_ > file.size_) file.size_ = file.position_;
      return count;
    } catch (...) {
      return AVERROR(EIO);
    }
  }

  static int64_t seek(void* opaque, int64_t offset, int mode) noexcept {
    auto& file = *static_cast<StagedFile*>(opaque);
    mode &= ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE) return file.size_;
    if (mode != SEEK_SET && mode != SEEK_CUR && mode != SEEK_END) return AVERROR(EINVAL);
    const int64_t base = mode == SEEK_CUR ? file.position_ : mode == SEEK_END ? file.size_ : 0;
    if (offset < -base || offset > kMaxVideoBytes - base) return AVERROR(EINVAL);
    const auto position = base + offset;
    try {
      file.output_.seekp(static_cast<std::streamoff>(position));
      if (!file.output_) return AVERROR(EIO);
      file.position_ = position;
      return position;
    } catch (...) {
      return AVERROR(EIO);
    }
  }

 private:
  std::filesystem::path path_;
  std::ofstream output_;
  int64_t position_{}, size_{};
  bool committed_{};
};

struct FreeIo {
  void operator()(AVIOContext* io) const noexcept {
    av_freep(&io->buffer);
    avio_context_free(&io);
  }
};

struct FreeCodec {
  void operator()(AVCodecContext* codec) const noexcept { avcodec_free_context(&codec); }
};

struct FreeFrame {
  void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct FreePacket {
  void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

std::unique_ptr<AVIOContext, FreeIo> makeIo(StagedFile& output) {
  auto* buffer = static_cast<uint8_t*>(av_malloc(kAvioBufferSize));
  if (!buffer) throw std::runtime_error("Could not allocate the video output buffer.");
  auto* io = avio_alloc_context(buffer, kAvioBufferSize, 1, &output, nullptr, StagedFile::write, StagedFile::seek);
  if (!io) {
    av_free(buffer);
    throw std::runtime_error("Could not initialize the video output writer.");
  }
  return std::unique_ptr<AVIOContext, FreeIo>(io);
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

// Exact decimal BT.709 coefficients and limited range. Chroma is centered
// vertically and left-sited horizontally as signaled by OpenH264.
void convertToBt709(std::span<const uint8_t> rgba, AVFrame& frame) noexcept {
  constexpr int luminanceScale = 10'000;
  constexpr int redScale = 2'126, greenScale = 7'152, blueScale = 722;
  constexpr int lumaDenominator = 255 * luminanceScale;
  const auto chroma = [](int channelSum, int lumaSum, int channelScale) {
    const int64_t denominator = 8 * 255 * 2 * (luminanceScale - channelScale);
    const int64_t difference = int64_t{channelSum} * luminanceScale - lumaSum;
    return static_cast<uint8_t>((128 * denominator + 224 * difference + denominator / 2) / denominator);
  };
  const auto stride = static_cast<std::size_t>(frame.width) * 4;
  for (int y = 0; y < frame.height; y += 2) {
    auto* u = frame.data[1] + static_cast<std::size_t>(y / 2) * frame.linesize[1];
    auto* v = frame.data[2] + static_cast<std::size_t>(y / 2) * frame.linesize[2];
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
      u[x / 2] = chroma(blueSum, lumaSum, blueScale);
      v[x / 2] = chroma(redSum, lumaSum, redScale);
    }
  }
}

} // namespace

struct VideoEncoder::Impl {
  Impl(const std::filesystem::path& stage, const VideoEncoderSettings& options)
      : settings(options), inputBase(rational(settings.timeBase)) {
    const auto* profile = findProfile(settings.encoding);
    if (!profile) throw std::invalid_argument("Choose a supported video encoding.");
    const bool isH264 = settings.encoding == VideoEncoding::H264Mp4;
    if (settings.width == 0 || settings.height == 0 || settings.width > kMaxVideoSide ||
        settings.height > kMaxVideoSide || uint64_t{settings.width} * settings.height > kMaxVideoPixels)
      throw std::invalid_argument("Video dimensions must fit within 8192 per axis and 16,777,216 pixels.");
    if (isH264 && ((settings.width % 2) || (settings.height % 2)))
      throw std::invalid_argument("H.264 requires even video width and height.");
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

    const auto* encoder = avcodec_find_encoder_by_name(profile->encoder);
    if (!encoder) throw std::runtime_error(std::string("This FFmpeg build lacks the ") + profile->encoder + " video encoder.");
    AVFormatContext* opened{};
    const auto allocation = avformat_alloc_output_context2(&opened, nullptr, profile->muxer, nullptr);
    muxer.reset(opened);
    requireResult(allocation, "Could not initialize the video container");
    if (!muxer) throw std::runtime_error("Could not allocate the video container.");
    codec.reset(avcodec_alloc_context3(encoder));
    if (!codec || !frame || !packet) throw std::runtime_error("Could not allocate video encoding work buffers.");
    codec->width = static_cast<int>(settings.width);
    codec->height = static_cast<int>(settings.height);
    codec->pix_fmt = profile->pixelFormat;
    codec->time_base = inputBase;
    codec->framerate = settings.frameRate ? cfrRate : AVRational{30, 1};
    codec->sample_aspect_ratio = {1, 1};
    codec->color_range = isH264 ? AVCOL_RANGE_MPEG : AVCOL_RANGE_JPEG;
    codec->colorspace = isH264 ? AVCOL_SPC_BT709 : AVCOL_SPC_RGB;
    codec->color_primaries = AVCOL_PRI_BT709;
    codec->color_trc = AVCOL_TRC_IEC61966_2_1;
    codec->chroma_sample_location = isH264 ? AVCHROMA_LOC_LEFT : AVCHROMA_LOC_UNSPECIFIED;
    codec->thread_count = 1;
    codec->max_b_frames = 0;
    if (muxer->oformat->flags & AVFMT_GLOBALHEADER) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (isH264) {
      codec->bit_rate = static_cast<int64_t>(settings.bitrateBitsPerSecond);
      requireResult(av_opt_set_int(codec->priv_data, "allow_skip_frames", 0, 0), "Could not disable encoder frame skipping");
    }
    requireResult(avcodec_open2(codec.get(), encoder, nullptr), "Could not open the video encoder for these settings");
    if (av_cmp_q(codec->time_base, inputBase) != 0)
      throw std::runtime_error("The video codec changed the requested time base.");
    stream = avformat_new_stream(muxer.get(), nullptr);
    if (!stream) throw std::runtime_error("Could not allocate a video stream.");
    requireResult(avcodec_parameters_from_context(stream->codecpar, codec.get()), "Could not configure the video stream");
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
    output.emplace(stage);
    io = makeIo(*output);
    muxer->pb = io.get();
    muxer->flags |= AVFMT_FLAG_CUSTOM_IO;
    requireResult(avformat_write_header(muxer.get(), nullptr), "Could not write the video container header");
    if (!positive(stream->time_base)) throw std::runtime_error("The video container selected an invalid time base.");
    if (cfrDuration) (void)rescaleExact(*cfrDuration, inputBase, stream->time_base);
    frame->format = codec->pix_fmt;
    frame->width = codec->width;
    frame->height = codec->height;
    frame->color_range = codec->color_range;
    frame->colorspace = codec->colorspace;
    frame->color_primaries = codec->color_primaries;
    frame->color_trc = codec->color_trc;
    frame->chroma_location = codec->chroma_sample_location;
    requireResult(av_frame_get_buffer(frame.get(), 32), "Could not allocate video input pixels");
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
      requireResult(av_interleaved_write_frame(muxer.get(), packet.get()), "Could not write an encoded video packet");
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
  std::optional<StagedFile> output;
  std::unique_ptr<AVIOContext, FreeIo> io;
  std::unique_ptr<AVFormatContext, decltype(&avformat_free_context)> muxer{nullptr, avformat_free_context};
  std::unique_ptr<AVCodecContext, FreeCodec> codec;
  std::unique_ptr<AVFrame, FreeFrame> frame{av_frame_alloc()};
  std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
  std::deque<VideoEncoderTimestamp> pending;
  AVStream* stream{};
  std::optional<int64_t> cfrDuration;
  int64_t nextPts{};
  uint32_t frameCount{};
  bool finished{}, failed{};
};

VideoEncoder::VideoEncoder(const std::filesystem::path& stagedOutput, const VideoEncoderSettings& settings)
    : impl_(std::make_unique<Impl>(stagedOutput, settings)) {}

TimeBase VideoEncoder::outputTimeBase() const noexcept {
  const auto base = impl_->stream->time_base;
  return {base.num, base.den};
}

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

  try {
    if (state.pending.size() >= kMaxBufferedFrames)
      throw std::runtime_error("The video encoder exceeded its buffered frame limit.");
    requireResult(av_frame_make_writable(state.frame.get()), "Could not prepare the next video frame buffer");
    if (state.settings.encoding == VideoEncoding::H264Mp4) convertToBt709(rgba, *state.frame);
    else convertToBgr0(rgba, *state.frame);
    state.frame->pts = pts;
#if LIBAVUTIL_VERSION_MAJOR >= 58
    state.frame->duration = durationPts;
#endif
    state.pending.push_back(original);
    requireResult(avcodec_send_frame(state.codec.get(), state.frame.get()), "Could not submit a video frame");
    if (state.receivePackets() != AVERROR(EAGAIN)) throw std::runtime_error("The video encoder stopped before finalization.");
    state.nextPts = pts + durationPts;
    ++state.frameCount;
  } catch (...) {
    state.failed = true;
    throw;
  }
  return mapped;
}

void VideoEncoder::finish() {
  auto& state = *impl_;
  if (state.finished) return;
  if (state.failed || state.nextPts == 0) throw std::logic_error("The video encoder has no complete export to finalize.");
  try {
    requireResult(avcodec_send_frame(state.codec.get(), nullptr), "Could not drain the video encoder");
    if (state.receivePackets() != AVERROR_EOF || !state.pending.empty())
      throw std::runtime_error("The video encoder did not flush every submitted frame.");
    requireResult(av_write_trailer(state.muxer.get()), "Could not finalize the video container");
    avio_flush(state.io.get());
    requireResult(state.io->error, "Could not flush the encoded video data");
    state.output->commit();
    state.finished = true;
  } catch (...) {
    state.failed = true;
    throw;
  }
}

bool VideoEncoder::backendAvailable() noexcept { return true; }

bool VideoEncoder::supportsEncoding(VideoEncoding encoding) noexcept {
  const auto* profile = findProfile(encoding);
  return profile && avcodec_find_encoder_by_name(profile->encoder) && av_guess_format(profile->muxer, nullptr, nullptr);
}

#else

namespace {
[[noreturn]] void unavailable() {
  throw std::runtime_error("Local video export is unavailable. Rebuild with the optional FFmpeg encoder enabled.");
}
} // namespace

struct VideoEncoder::Impl {};

VideoEncoder::VideoEncoder(const std::filesystem::path&, const VideoEncoderSettings&) { unavailable(); }
TimeBase VideoEncoder::outputTimeBase() const noexcept { return {}; }
VideoEncoderTimestamp VideoEncoder::append(std::span<const uint8_t>, int64_t, int64_t) { unavailable(); }
void VideoEncoder::finish() { unavailable(); }
bool VideoEncoder::backendAvailable() noexcept { return false; }
bool VideoEncoder::supportsEncoding(VideoEncoding) noexcept { return false; }

#endif

VideoEncoder::~VideoEncoder() = default;

} // namespace container::video
