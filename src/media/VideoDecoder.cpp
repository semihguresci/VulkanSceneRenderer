#include "Container/media/VideoDecoder.h"

#include <stdexcept>

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
#include "VideoAspectRatioFfmpeg.h"
#include "VideoHardwareDecodeFfmpeg.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <Windows.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/mem.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}
#endif

namespace container::video {

double TimeBase::seconds(int64_t pts) const noexcept {
  return static_cast<double>(pts) * static_cast<double>(numerator) / static_cast<double>(denominator);
}

#if defined(CONTAINER_HAS_FFMPEG) && CONTAINER_HAS_FFMPEG
namespace {

constexpr int kMaxDimension = 8192;
constexpr int64_t kMaxPixels = 16'777'216;
constexpr uintmax_t kMaxFileBytes = 32ull * 1024 * 1024 * 1024;
constexpr int64_t kMaxInputBytes = 512ll * 1024 * 1024;
constexpr int kMaxPacketBytes = 32 * 1024 * 1024;
constexpr int kMaxPackets = 32'768;
constexpr int kMaxDecodedFrames = 8192;
constexpr int kIoBufferBytes = 64 * 1024;

void checkStop(std::stop_token stop) {
  if (stop.stop_requested()) throw std::runtime_error("Video decoding was cancelled.");
}

void checkDimensions(int width, int height) {
  if (width <= 0 || height <= 0 || width > kMaxDimension || height > kMaxDimension ||
      int64_t{width} * height > kMaxPixels)
    throw std::runtime_error("The video frame dimensions exceed the local decoder limit.");
}

#ifdef _WIN32
void checkLocalPath(const std::filesystem::path& path) {
  const auto drive = path.root_name().native();
  if (drive.size() != 2 || drive.back() != L':' || path.relative_path().native().find(L':') != std::wstring::npos)
    throw std::runtime_error("Choose a video on a local drive.");
  const auto driveType = GetDriveTypeW(path.root_path().c_str());
  if (driveType == DRIVE_UNKNOWN || driveType == DRIVE_NO_ROOT_DIR || driveType == DRIVE_REMOTE)
    throw std::runtime_error("Choose a video on a local drive.");
  auto current = path.root_path();
  for (const auto& part : path.relative_path()) {
    current /= part;
    const auto attributes = GetFileAttributesW(current.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
      throw std::runtime_error("Choose a regular local video file.");
  }
}
#endif

struct LocalInput {
  LocalInput(const std::filesystem::path& path, std::stop_token requestedStop) {
    checkStop(requestedStop);
    if (path.empty() || path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
      throw std::runtime_error("Choose a regular local video file.");
    auto suffix = path.extension().string();
    for (auto& ch : suffix) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    if (suffix == ".mp4") containerName = "mp4";
    else if (suffix == ".mkv") containerName = "matroska";
    else throw std::runtime_error("Choose a local MP4 (.mp4) or Matroska (.mkv) video.");

    std::error_code error;
    const auto full = std::filesystem::absolute(path, error).lexically_normal();
    if (error) throw std::runtime_error("The local video path is unavailable.");
#ifdef _WIN32
    checkLocalPath(full);
#endif
    const auto local = std::filesystem::canonical(full, error);
    if (error || !std::filesystem::is_regular_file(local, error) || error)
      throw std::runtime_error("Choose a regular local video file.");
    const auto bytes = std::filesystem::file_size(local, error);
    if (error || bytes == 0 || bytes > kMaxFileBytes)
      throw std::runtime_error("The local video file is empty or exceeds the size limit.");
    size = static_cast<int64_t>(bytes);
    stream.open(local, std::ios::binary);
    if (!stream) throw std::runtime_error("Could not open the local video file.");
    begin(requestedStop);
  }

  void begin(std::stop_token requestedStop) {
    checkStop(requestedStop);
    stop = requestedStop;
    readBudget = kMaxInputBytes;
    budgetExhausted = false;
  }

  static int interrupted(void* opaque) noexcept {
    return static_cast<LocalInput*>(opaque)->stop.stop_requested();
  }

  static int read(void* opaque, uint8_t* output, int requested) noexcept {
    auto& input = *static_cast<LocalInput*>(opaque);
    if (input.stop.stop_requested()) return AVERROR_EXIT;
    if (input.position == input.size) return AVERROR_EOF;
    if (input.readBudget == 0) {
      input.budgetExhausted = true;
      return AVERROR(EIO);
    }
    if (requested <= 0) return AVERROR(EINVAL);
    const auto count = (std::min)({static_cast<int64_t>(requested), input.size - input.position, input.readBudget});
    try {
      input.stream.read(reinterpret_cast<char*>(output), static_cast<std::streamsize>(count));
      const auto bytes = input.stream.gcount();
      if (bytes <= 0) return AVERROR(EIO);
      input.position += bytes;
      input.readBudget -= bytes;
      return static_cast<int>(bytes);
    } catch (...) {
      return AVERROR(EIO);
    }
  }

  static int64_t seek(void* opaque, int64_t offset, int mode) noexcept {
    auto& input = *static_cast<LocalInput*>(opaque);
    if (input.stop.stop_requested()) return AVERROR_EXIT;
    mode &= ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE) return input.size;
    if (mode != SEEK_SET && mode != SEEK_CUR && mode != SEEK_END) return AVERROR(EINVAL);
    const int64_t base = mode == SEEK_CUR ? input.position : mode == SEEK_END ? input.size : 0;
    if (offset < -base || offset > input.size - base) return AVERROR(EINVAL);
    const auto position = base + offset;
    try {
      input.stream.clear();
      input.stream.seekg(static_cast<std::streamoff>(position));
      if (!input.stream) return AVERROR(EIO);
      input.position = position;
      return position;
    } catch (...) {
      return AVERROR(EIO);
    }
  }

  std::ifstream stream;
  std::stop_token stop;
  std::string_view containerName;
  int64_t size{}, position{}, readBudget{};
  bool budgetExhausted{};
};

struct FreeIo {
  void operator()(AVIOContext* io) const noexcept {
    av_freep(&io->buffer);
    avio_context_free(&io);
  }
};
struct FreeFormat {
  void operator()(AVFormatContext* format) const noexcept { avformat_close_input(&format); }
};
struct FreeCodec {
  void operator()(AVCodecContext* codec) const noexcept { avcodec_free_context(&codec); }
};
struct FreePacket {
  void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};
struct FreeFrame {
  void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};
using FramePtr = std::unique_ptr<AVFrame, FreeFrame>;

struct BufferedFrame {
  FramePtr frame{av_frame_alloc()};
  AVPixelFormat sourceFormat{AV_PIX_FMT_NONE};

  void moveFrom(BufferedFrame& source) {
    av_frame_unref(frame.get());
    av_frame_move_ref(frame.get(), source.frame.get());
    sourceFormat = source.sourceFormat;
  }
};

std::unique_ptr<AVIOContext, FreeIo> makeIo(LocalInput& input) {
  auto* buffer = static_cast<uint8_t*>(av_malloc(kIoBufferBytes));
  if (!buffer) throw std::runtime_error("Could not allocate a bounded video input buffer.");
  auto* io = avio_alloc_context(buffer, kIoBufferBytes, 0, &input, LocalInput::read, nullptr, LocalInput::seek);
  if (!io) {
    av_free(buffer);
    throw std::runtime_error("Could not initialize the local video reader.");
  }
  return std::unique_ptr<AVIOContext, FreeIo>(io);
}

int denyNestedInput(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) noexcept {
  return AVERROR(EACCES);
}

std::string valueName(const char* label) {
  return label ? std::string(label) : "unknown";
}

std::optional<double> matrixRotation(const uint8_t* data, std::size_t size) {
  std::array<int32_t, 9> matrix{};
  if (!data || size < sizeof(matrix)) return std::nullopt;
  std::memcpy(matrix.data(), data, sizeof(matrix));
  const double degrees = av_display_rotation_get(matrix.data());
  return std::isfinite(degrees) ? std::optional{degrees} : std::nullopt;
}

double streamRotation(const AVStream& stream) {
#if LIBAVCODEC_VERSION_MAJOR >= 61
  const auto* side = av_packet_side_data_get(stream.codecpar->coded_side_data,
      stream.codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
  if (side)
    if (const auto rotation = matrixRotation(side->data, side->size)) return *rotation;
#else
  std::size_t size{};
  const auto* side = av_stream_get_side_data(&stream, AV_PKT_DATA_DISPLAYMATRIX, &size);
  if (const auto rotation = matrixRotation(side, size)) return *rotation;
#endif
  const auto* rotate = av_dict_get(stream.metadata, "rotate", nullptr, 0);
  if (rotate) {
    const std::string_view text(rotate->value);
    double degrees{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), degrees);
    if (error == std::errc{} && end == text.data() + text.size() && std::isfinite(degrees))
      return std::remainder(degrees, 360.0);
  }
  return 0.0;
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
    default: throw std::runtime_error("The video's YUV color matrix is unsupported.");
  }
}

} // namespace

struct VideoDecoder::Impl {
  Impl(const std::filesystem::path& path, std::stop_token stop)
      : input(path, stop), io(makeIo(input)) {
    const auto* demuxer = av_find_input_format(input.containerName == "mp4" ? "mov" : "matroska");
    if (!demuxer) throw std::runtime_error("This FFmpeg build does not provide the selected video container.");
    auto* opened = avformat_alloc_context();
    if (!opened) throw std::runtime_error("Could not allocate the local video demuxer.");
    opened->pb = io.get();
    opened->flags |= AVFMT_FLAG_CUSTOM_IO;
    opened->interrupt_callback = {LocalInput::interrupted, &input};
    opened->io_open = denyNestedInput;
    opened->max_streams = 32;
    opened->max_index_size = 4 * 1024 * 1024;
    const int openedStatus = avformat_open_input(&opened, nullptr, demuxer, nullptr);
    format.reset(opened);
    requireResult(openedStatus, "Could not read the selected video container");

    streamIndex = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    requireResult(streamIndex, "No readable video stream was found");
    stream = format->streams[streamIndex];
    if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
      throw std::runtime_error("The file contains cover art without a playable video stream.");
    if (stream->time_base.num <= 0 || stream->time_base.den <= 0)
      throw std::runtime_error("The video does not contain a valid presentation time base.");
    const auto& parameters = *stream->codecpar;
    if (parameters.width || parameters.height) checkDimensions(parameters.width, parameters.height);
    if (parameters.extradata_size > kMaxPacketBytes)
      throw std::runtime_error("The video codec configuration exceeds the size limit.");
    decoder = avcodec_find_decoder(parameters.codec_id);
    if (!decoder) throw std::runtime_error("This FFmpeg build cannot decode the selected video codec.");
  }

  void initialize(const VideoHardwareOptions* options) {
    openCodec(options);

    if (!packet || !decoded.frame || !lookahead.frame || !candidate.frame)
      throw std::runtime_error("Could not allocate video frame references.");
    info.container = input.containerName;
    info.codec = valueName(avcodec_get_name(stream->codecpar->codec_id));
    info.timeBase = {stream->time_base.num, stream->time_base.den};
    if (stream->duration > 0) info.durationPts = stream->duration;
    info.rotationDegrees = streamRotation(*stream);
    if (!readFrame()) throw std::runtime_error("The video stream contains no presentation frames.");
    const auto& first = *decoded.frame;
    firstPts = timestamp(first, first.pts);
    info.startPts = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : firstPts;
    info.width = static_cast<uint32_t>(first.width);
    info.height = static_cast<uint32_t>(first.height);
    info.rotationDegrees = rotation(first);
    info.pixelFormat = valueName(av_get_pix_fmt_name(decoded.sourceFormat));
    info.colorMatrix = valueName(av_color_space_name(matrix(first)));
    info.colorRange = valueName(av_color_range_name(range(first)));
    lookahead.moveFrom(decoded);
  }

  void openCodec(const VideoHardwareOptions* options) {
    codec.reset(avcodec_alloc_context3(decoder));
    if (!codec) throw std::runtime_error("Could not allocate the local video codec.");
    requireResult(avcodec_parameters_to_context(codec.get(), stream->codecpar), "Could not read the video codec parameters");
    codec->thread_count = 2;
    codec->max_pixels = kMaxPixels;
    codec->pkt_timebase = stream->time_base;
    codec->err_recognition = AV_EF_CAREFUL | AV_EF_EXPLODE;
    if (options) hardware.configure(*codec, *decoder, *options);
    const auto opened = avcodec_open2(codec.get(), decoder, nullptr);
    requireDecodeResult(opened, "Could not open the video codec or profile");
    info.hardware = hardware.info();
  }

  void requireResult(int result, std::string_view operation) const {
    checkStop(input.stop);
    if (input.budgetExhausted) throw std::runtime_error("The video operation exceeded its input work limit.");
    if (result >= 0) return;
    std::array<char, AV_ERROR_MAX_STRING_SIZE> message{};
    av_strerror(result, message.data(), message.size());
    throw std::runtime_error(std::string(operation) + ": " + message.data() + ".");
  }

  void requireDecodeResult(int result, const char* operation) const {
    checkStop(input.stop);
    hardware.check(result, operation);
    requireResult(result, operation);
  }

  void begin(std::stop_token stop) {
    input.begin(stop);
    packetsRead = 0;
    framesRead = 0;
  }

  int64_t timestamp(const AVFrame& frame, int64_t stamp) const {
    if (stamp == AV_NOPTS_VALUE)
      throw std::runtime_error("The video frame does not contain a presentation timestamp.");
    const auto base = frame.time_base;
    if (base.num <= 0 || base.den <= 0 || av_cmp_q(base, stream->time_base) == 0) return stamp;
    const auto value = av_rescale_q(stamp, base, stream->time_base);
    if (value == AV_NOPTS_VALUE || av_compare_ts(stamp, base, value, stream->time_base) != 0)
      throw std::runtime_error("A video timestamp cannot be represented exactly in the stream time base.");
    return value;
  }

  bool readFrame() {
    auto& frame = *decoded.frame;
    av_frame_unref(&frame);
    if (ended) return false;
    for (;;) {
      checkStop(input.stop);
      const auto received = avcodec_receive_frame(codec.get(), &frame);
      checkStop(input.stop);
      hardware.check(received, "The hardware decoder could not produce a video frame.");
      if (received >= 0) {
        if (++framesRead > kMaxDecodedFrames)
          throw std::runtime_error("The video operation exceeded its decoded frame limit.");
        checkDimensions(frame.width, frame.height);
        decoded.sourceFormat = hardware.receive(frame);
        if (info.hardware.backend != hardware.info().backend) info.hardware = hardware.info();
        if ((frame.flags & AV_FRAME_FLAG_CORRUPT) || frame.decode_error_flags)
          throw std::runtime_error("The video contains a corrupt decoded frame.");
        const auto pts = timestamp(frame, frame.pts);
        if (previousPts && pts < *previousPts)
          throw std::runtime_error("The decoder returned out-of-order presentation timestamps.");
        previousPts = pts;
        return true;
      }
      if (received == AVERROR_EOF) {
        ended = true;
        return false;
      }
      if (received != AVERROR(EAGAIN)) requireResult(received, "Could not decode the video frame");
      if (draining) throw std::runtime_error("The video codec stalled while draining delayed frames.");
      sendInput();
    }
  }

  void sendInput() {
    for (;;) {
      if (++packetsRead > kMaxPackets)
        throw std::runtime_error("The video operation exceeded its packet limit.");
      checkStop(input.stop);
      const int read = av_read_frame(format.get(), packet.get());
      if (read == AVERROR_EOF) {
        requireResult(0, "Could not finish the local video");
        requireDecodeResult(avcodec_send_packet(codec.get(), nullptr), "Could not drain the video decoder");
        draining = true;
        return;
      }
      requireResult(read, "Could not read a video packet");
      if (packet->size < 0 || packet->size > kMaxPacketBytes)
        throw std::runtime_error("The video packet exceeds its size limit.");
      if (packet->stream_index == streamIndex) {
        if (packet->flags & AV_PKT_FLAG_CORRUPT)
          throw std::runtime_error("The video contains a corrupt packet.");
        const auto sent = avcodec_send_packet(codec.get(), packet.get());
        av_packet_unref(packet.get());
        requireDecodeResult(sent, "Could not feed a video packet to the decoder");
        return;
      }
      av_packet_unref(packet.get());
    }
  }

  double rotation(const AVFrame& frame) const {
    if (const auto* data = av_frame_get_side_data(&frame, AV_FRAME_DATA_DISPLAYMATRIX))
      if (const auto degrees = matrixRotation(data->data, data->size)) return *degrees;
    return info.rotationDegrees;
  }

  AVColorSpace matrix(const AVFrame& frame) const {
    return frame.colorspace == AVCOL_SPC_UNSPECIFIED ? stream->codecpar->color_space : frame.colorspace;
  }

  AVColorRange range(const AVFrame& frame) const {
    return frame.color_range == AVCOL_RANGE_UNSPECIFIED ? stream->codecpar->color_range : frame.color_range;
  }

  VideoFrame rgba(const BufferedFrame& buffered) {
    checkStop(input.stop);
    const auto& frame = *buffered.frame;
    const auto pixelFormat = static_cast<AVPixelFormat>(frame.format);
    const auto* descriptor = av_pix_fmt_desc_get(pixelFormat);
    if (!descriptor || !sws_isSupportedInput(pixelFormat))
      throw std::runtime_error("The video's original pixel format is unsupported.");
    SwsContext* conversion = sws_getCachedContext(scale.release(), frame.width, frame.height, pixelFormat,
        frame.width, frame.height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
    scale.reset(conversion);
    if (!scale) throw std::runtime_error("Could not initialize video color conversion.");
    const auto colorMatrix = matrix(frame);
    const auto colorRange = range(frame);
    if (!(descriptor->flags & (AV_PIX_FMT_FLAG_RGB | AV_PIX_FMT_FLAG_PAL)) && descriptor->nb_components >= 3) {
      const int* coefficients = sws_getCoefficients(swsMatrix(colorMatrix));
      const bool fullRange = colorRange == AVCOL_RANGE_JPEG || std::string_view(descriptor->name).starts_with("yuvj");
      requireResult(sws_setColorspaceDetails(scale.get(), coefficients, fullRange, coefficients, 1, 0,
          1 << 16, 1 << 16), "Could not set the video's color range or matrix");
    }

#if LIBAVUTIL_VERSION_MAJOR >= 58
    const auto duration = frame.duration;
#else
    const auto duration = frame.pkt_duration;
#endif
    VideoFrame result{
        .pts = timestamp(frame, frame.pts),
        .durationPts = duration > 0 ? std::optional{timestamp(frame, duration)} : std::nullopt,
        .width = static_cast<uint32_t>(frame.width),
        .height = static_cast<uint32_t>(frame.height),
        .rotationDegrees = rotation(frame),
        .pixelFormat = valueName(av_get_pix_fmt_name(buffered.sourceFormat)),
        .colorMatrix = valueName(av_color_space_name(colorMatrix)),
        .colorRange = valueName(av_color_range_name(colorRange)),
        .rgba = {},
        .hardware = hardware.info(),
        // Follow FFmpeg's precedence for container-authored display geometry.
        .displayAspectRatio = detail::decodedDisplayAspectRatio(
            frame, {stream->sample_aspect_ratio, frame.sample_aspect_ratio, stream->codecpar->sample_aspect_ratio}),
    };
    const int packedStride = frame.width * 4;
    const int stride = (packedStride + 31) & ~31;
    result.rgba.resize(static_cast<std::size_t>(stride) * result.height + AV_INPUT_BUFFER_PADDING_SIZE);
    uint8_t* output[] = {result.rgba.data(), nullptr, nullptr, nullptr};
    const int strides[] = {stride, 0, 0, 0};
    if (sws_scale(scale.get(), frame.data, frame.linesize, 0, frame.height, output, strides) != frame.height)
      throw std::runtime_error("Could not convert the complete video frame to RGBA.");
    if (stride != packedStride) {
      for (uint32_t row = 1; row < result.height; ++row)
        std::memmove(result.rgba.data() + static_cast<std::size_t>(packedStride) * row,
                     result.rgba.data() + static_cast<std::size_t>(stride) * row, packedStride);
    }
    result.rgba.resize(static_cast<std::size_t>(packedStride) * result.height);
    checkStop(input.stop);
    return result;
  }

  void seekKeyframe(int64_t pts, int64_t fallback) {
    // Reset any sticky AVIO error from an earlier cancelled operation.
    io->error = 0;
    io->eof_reached = 0;
    int result = av_seek_frame(format.get(), streamIndex, pts, AVSEEK_FLAG_BACKWARD);
    if (result < 0 && pts != fallback && !input.stop.stop_requested() && !input.budgetExhausted)
      result = av_seek_frame(format.get(), streamIndex, fallback, AVSEEK_FLAG_BACKWARD);
    requireResult(result, "Could not seek to a preceding video keyframe");
    avcodec_flush_buffers(codec.get());
    av_packet_unref(packet.get());
    av_frame_unref(decoded.frame.get());
    av_frame_unref(lookahead.frame.get());
    av_frame_unref(candidate.frame.get());
    previousPts.reset();
    draining = false;
    ended = false;
  }

  std::optional<VideoFrame> readNext(std::stop_token stop);
  std::optional<VideoFrame> seekFrame(int64_t pts, std::stop_token stop);
  void resumeSoftware(std::string reason, std::stop_token stop);
  void present(int64_t pts, bool floor = false) {
    if (delivered && delivered->pts == pts && !floor) {
      ++delivered->occurrence;
    } else {
      delivered = Position{pts, 1, floor};
    }
  }

  LocalInput input;
  std::unique_ptr<AVIOContext, FreeIo> io;
  std::unique_ptr<AVFormatContext, FreeFormat> format;
  detail::HardwareDecode hardware;
  std::unique_ptr<AVCodecContext, FreeCodec> codec;
  std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
  BufferedFrame decoded, lookahead, candidate;
  std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scale{nullptr, sws_freeContext};
  AVStream* stream{};
  const AVCodec* decoder{};
  int streamIndex{-1};
  VideoDescription info;
  struct Position {
    int64_t pts{};
    uint64_t occurrence{};
    bool floor{};
  };
  std::optional<Position> delivered;
  int64_t firstPts{};
  std::optional<int64_t> previousPts;
  int packetsRead{}, framesRead{};
  bool draining{}, ended{};
};

std::optional<VideoFrame> VideoDecoder::Impl::readNext(std::stop_token stop) {
  auto& state = *this;
  state.begin(stop);
  if (state.lookahead.frame->buf[0]) {
    auto result = state.rgba(state.lookahead);
    av_frame_unref(state.lookahead.frame.get());
    return result;
  }
  if (!state.readFrame()) return std::nullopt;
  return state.rgba(state.decoded);
}

std::optional<VideoFrame> VideoDecoder::Impl::seekFrame(int64_t pts, std::stop_token stop) {
  auto& state = *this;
  state.begin(stop);
  auto seekTo = (std::max)(pts, state.firstPts);
  if (const auto duration = state.info.durationPts;
      duration && *state.info.startPts <= std::numeric_limits<int64_t>::max() - *duration) {
    const auto lastTick = *state.info.startPts + *duration - 1;
    seekTo = std::clamp(seekTo, state.firstPts, (std::max)(lastTick, state.firstPts));
  }
  state.seekKeyframe(seekTo, state.firstPts);

  bool retriedAtStart = seekTo == state.firstPts;
  while (state.readFrame()) {
    const auto current = *state.previousPts;
    if (current > pts && state.candidate.frame->buf[0]) {
      state.lookahead.moveFrom(state.decoded);
      break;
    }
    if (current > pts && !retriedAtStart && pts >= state.firstPts) {
      // Some indexes use decode timestamps for a GOP that presents later than
      // the requested time. Starting earlier recovers the true floor frame.
      retriedAtStart = true;
      state.seekKeyframe(state.firstPts, state.firstPts);
      continue;
    }
    state.candidate.moveFrom(state.decoded);
    if (current > pts) break;
  }
  if (!state.candidate.frame->buf[0]) return std::nullopt;
  auto result = state.rgba(state.candidate);
  av_frame_unref(state.candidate.frame.get());
  return result;
}

void VideoDecoder::Impl::resumeSoftware(std::string reason, std::stop_token stop) {
  begin(stop);
  codec.reset();
  hardware.useSoftware(std::move(reason));
  openCodec(nullptr);
  if (!delivered) {
    seekKeyframe(firstPts, firstPts);
    return;
  }
  // A floor seek has already consumed all frames with the returned PTS.
  // For sequential playback restore the exact occurrence of a repeated PTS.
  if (delivered->floor) {
    const auto frame = seekFrame(delivered->pts, stop);
    if (frame && frame->pts == delivered->pts) return;
  } else {
    const auto target = delivered->pts;
    const auto before = seekFrame(target - 1, stop); // AV_NOPTS_VALUE cannot be a delivered PTS.
    uint64_t occurrences = before && before->pts == target ? 1 : 0;
    while (occurrences < delivered->occurrence) {
      if (lookahead.frame->buf[0]) decoded.moveFrom(lookahead);
      else if (!readFrame()) break;
      if (timestamp(*decoded.frame, decoded.frame->pts) != target) break;
      ++occurrences;
    }
    if (occurrences == delivered->occurrence) return;
  }
  throw std::runtime_error("Software decode could not restore the last presented video frame.");
}

VideoDecoder::VideoDecoder(const std::filesystem::path& path, std::stop_token stop,
                           std::optional<VideoHardwareOptions> hardware) {
  const auto options = hardware ? std::move(*hardware) : configuredVideoHardware(VideoHardwareDirection::Decode);
  impl_ = std::make_unique<Impl>(path, stop);
  try {
    impl_->initialize(&options);
  } catch (const detail::HardwareDecodeFailure& error) {
    auto vulkanDeviceUuid = impl_->hardware.info().vulkanDeviceUuid;
    impl_.reset();
    impl_ = std::make_unique<Impl>(path, stop);
    impl_->hardware.useSoftware(error.what(), std::move(vulkanDeviceUuid));
    impl_->initialize(nullptr);
  }
}

const VideoDescription& VideoDecoder::description() const noexcept { return impl_->info; }

std::optional<VideoFrame> VideoDecoder::next(std::stop_token stop) {
  std::optional<VideoFrame> frame;
  try {
    frame = impl_->readNext(stop);
  } catch (const detail::HardwareDecodeFailure& error) {
    impl_->resumeSoftware(error.what(), stop);
    frame = impl_->readNext(stop);
  }
  if (frame) impl_->present(frame->pts);
  return frame;
}

std::optional<VideoFrame> VideoDecoder::seek(int64_t pts, std::stop_token stop) {
  std::optional<VideoFrame> frame;
  try {
    frame = impl_->seekFrame(pts, stop);
  } catch (const detail::HardwareDecodeFailure& error) {
    impl_->delivered.reset();
    impl_->resumeSoftware(error.what(), stop);
    frame = impl_->seekFrame(pts, stop);
  }
  impl_->delivered.reset();
  if (frame) impl_->present(frame->pts, frame->pts <= pts);
  return frame;
}

bool VideoDecoder::backendAvailable() noexcept { return true; }

#else

struct VideoDecoder::Impl {};

VideoDecoder::VideoDecoder(const std::filesystem::path&, std::stop_token, std::optional<VideoHardwareOptions>) {
  throw std::runtime_error("Local video decoding is unavailable. Rebuild with the optional FFmpeg backend enabled.");
}

const VideoDescription& VideoDecoder::description() const noexcept {
  static const VideoDescription unavailable;
  return unavailable;
}

std::optional<VideoFrame> VideoDecoder::next(std::stop_token) { return std::nullopt; }
std::optional<VideoFrame> VideoDecoder::seek(int64_t, std::stop_token) { return std::nullopt; }
bool VideoDecoder::backendAvailable() noexcept { return false; }

#endif

VideoDecoder::~VideoDecoder() = default;

} // namespace container::video
