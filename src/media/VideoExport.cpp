#include "VideoExportSource.h"

#include "Container/media/RecordedVideoSource.h"
#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/utility/AtomicFile.h"
#include "Container/utility/Platform.h"
#include "Container/utility/StagedPublication.h"

#ifndef _WIN32
#include "VideoExportRollback.h"
#include <cerrno>
#include <sys/stat.h>
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <system_error>

namespace container::video {
namespace {

namespace fs = std::filesystem;
namespace pub = util::publication;
using Json = nlohmann::json;
constexpr std::int64_t maxPts = (std::numeric_limits<std::int64_t>::max)();

std::string_view sourceName(VideoExportSource source) {
  switch (source) {
    case VideoExportSource::RenderQueue: return "renderQueue";
    case VideoExportSource::RecordedCamera: return "recordedCamera";
    case VideoExportSource::LiveRgb: return "liveRgb";
  }
  throw std::invalid_argument("Unsupported video export source.");
}

std::uint64_t unsignedField(const Json& value, const char* field, std::uint64_t min, std::uint64_t max) {
  const auto& item = value.at(field);
  if (!item.is_number_unsigned() || item.get<std::uint64_t>() < min || item.get<std::uint64_t>() > max)
    throw std::invalid_argument(std::string("Invalid video export value for ") + field + ".");
  return item.get<std::uint64_t>();
}

TimeBase readTimeBase(const Json& value) {
  return {static_cast<std::int32_t>(unsignedField(value, "numerator", 1, INT32_MAX)),
          static_cast<std::int32_t>(unsignedField(value, "denominator", 1, INT32_MAX))};
}

Json writeTimeBase(TimeBase base) {
  return {{"numerator", base.numerator}, {"denominator", base.denominator}};
}

fs::path pathField(const Json& value, const char* field, const fs::path& directory) {
  const auto& name = value.at(field).get_ref<const std::string&>();
  if (name.empty() || name.contains('\0'))
    throw std::invalid_argument(std::string("Invalid video export path for ") + field + ".");
  return (directory / util::pathFromUtf8(name)).lexically_normal();
}

// Cancel factors before multiplication. No floating-point clock conversion or
// rounding is allowed, including for large authored source ticks.
std::int64_t exactPts(std::uint64_t count, TimeBase from, TimeBase to) {
  std::array<std::uint64_t, 3> numerator{count, std::uint64_t(from.numerator), std::uint64_t(to.denominator)};
  std::array<std::uint64_t, 2> denominator{std::uint64_t(from.denominator), std::uint64_t(to.numerator)};
  for (auto& bottom : denominator) {
    for (auto& top : numerator) {
      const auto common = std::gcd(top, bottom);
      top /= common;
      bottom /= common;
    }
    if (bottom != 1) throw std::invalid_argument("The video time base cannot represent the frame interval exactly.");
  }
  std::uint64_t result = 1;
  for (const auto factor : numerator) {
    if (factor && result > std::uint64_t(maxPts) / factor)
      throw std::overflow_error("Video frame time exceeds the signed PTS range.");
    result *= factor;
  }
  return static_cast<std::int64_t>(result);
}

bool isTimeBase(TimeBase base) { return base.numerator > 0 && base.denominator > 0; }

void validateJob(const VideoExportJob& job) {
  if (job.input.empty() || job.output.empty()) throw std::invalid_argument("Video export needs input and output paths.");
  const auto& settings = job.encoder;
  const bool h264 = settings.encoding == VideoEncoding::H264Mp4;
  auto extension = util::pathToUtf8(job.output.extension());
  for (auto& ch : extension) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
  if (extension != (h264 ? ".mp4" : ".mkv"))
    throw std::invalid_argument(h264 ? "H.264 output needs an .mp4 path." : "FFV1 output needs an .mkv path.");
  if (!settings.width || !settings.height || settings.width > 8192 || settings.height > 8192 ||
      std::uint64_t(settings.width) * settings.height > 16'777'216 ||
      (h264 && ((settings.width % 2) || (settings.height % 2))))
    throw std::invalid_argument("Invalid output dimensions. H.264 requires even width and height.");
  if (h264 && (settings.bitrateBitsPerSecond < 10'000 || settings.bitrateBitsPerSecond > 100'000'000))
    throw std::invalid_argument("H.264 bitrate must be between 10,000 and 100,000,000 bits/s.");
  if (!isTimeBase(settings.timeBase) || (job.sourceTimeBase && !isTimeBase(*job.sourceTimeBase)))
    throw std::invalid_argument("Video time bases require positive rational terms.");
  if (settings.frameRate) {
    if (!isTimeBase(*settings.frameRate) || job.finalDurationPts)
      throw std::invalid_argument("CFR needs a positive rational frame rate and derives its final frame duration.");
    (void)exactPts(1, {settings.frameRate->denominator, settings.frameRate->numerator}, settings.timeBase);
  } else if (job.finalDurationPts <= 0) {
    throw std::invalid_argument("VFR requires a positive final frame duration in output PTS ticks.");
  }
  if (job.source != VideoExportSource::RecordedCamera && job.sourceTimeBase)
    throw std::invalid_argument("Only calibrated camera datasets accept an explicit source time base.");
  if (job.source != VideoExportSource::RenderQueue && job.includesUi)
    throw std::invalid_argument("Only a viewport render queue can contain captured UI overlays.");
  if (job.source != VideoExportSource::LiveRgb && (job.liveMaxFrames || job.liveQueueFrames != 4))
    throw std::invalid_argument("Only live RGB exports accept a live queue or frame limit.");
  if (!job.liveQueueFrames || job.liveQueueFrames > 8)
    throw std::invalid_argument("Live queue capacity must be between 1 and 8 frames.");
}

class StagedExport {
 public:
  explicit StagedExport(const fs::path& output) {
    const auto parent = fs::absolute(output).parent_path();
    if (!fs::is_directory(parent)) throw std::invalid_argument("The video output directory does not exist.");
    static std::atomic<std::uint64_t> serial{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
      const auto directory = util::nativeFilePath(parent / (".container-video-" + std::to_string(stamp) + "-" +
                                                            std::to_string(serial.fetch_add(1))));
      if (createStage(directory)) {
        directory_ = directory;
        movie = directory / "movie";
        movie += output.extension();
        receipt = directory / "receipt.json";
        return;
      }
    }
    throw std::runtime_error("Could not stage the video export beside its destination.");
  }

  ~StagedExport() {
    std::error_code ignored;
    if (!movie.empty()) fs::remove(movie, ignored);
    if (!receipt.empty()) fs::remove(receipt, ignored);
    // A replacement retained for recovery must survive cleanup.
    fs::remove(directory_, ignored);
  }

  fs::path movie, receipt;

 private:
  static bool createStage(const fs::path& directory) {
#ifdef _WIN32
    return fs::create_directory(directory);
#else
    if (::mkdir(directory.c_str(), 0700) == 0) return true;
    if (errno == EEXIST) return false;
    throw fs::filesystem_error("creating the video stage", directory, {errno, std::generic_category()});
#endif
  }

  fs::path directory_;
};

pub::Result publishNewFile(fs::path& source, const fs::path& destination, pub::Staging ownership) {
  const auto result = pub::publish(source, destination, pub::Kind::File, pub::Mode::CreateNew,
                                   ownership, pub::Durability::Visible);
  if (!result.staged) source.clear();
  return result;
}

void publishExport(StagedExport& stage, const fs::path& movie, const fs::path& receipt) {
#ifdef _WIN32
  // Keep the staged movie's identity across the rename so a failed receipt
  // publication can retire it without ever deleting a replacement by name.
  const auto handle = CreateFileW(util::nativeFilePath(stage.movie).c_str(), DELETE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) util::atomicFileError("opening the completed movie", GetLastError());
  const std::unique_ptr<void, decltype(&CloseHandle)> ownership(handle, &CloseHandle);
  constexpr auto movieStaging = pub::Staging::Consume;
#else
  const detail::VideoExportRollback ownership(stage.movie);
  constexpr auto movieStaging = pub::Staging::Retain;
#endif
  const auto installed = publishNewFile(stage.movie, movie, movieStaging);
  if (installed.status != pub::Status::Published)
    throw fs::filesystem_error("publishing exported movie", movie, installed.error);
  bool committed = false;
  try {
    const auto completion = publishNewFile(stage.receipt, receipt, pub::Staging::Consume);
    committed = completion.published();
    if (completion.status != pub::Status::Published)
      throw fs::filesystem_error("publishing video receipt", receipt, completion.error);
  } catch (...) {
    // A cleanup error after receipt publication must leave the pair intact.
    if (committed) throw;
#ifdef _WIN32
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition)))
      util::atomicFileError("rolling back video export", GetLastError());
#else
    ownership.rollback(movie);
#endif
    throw;
  }
}

// Fill the destination aspect by fitting the entire source inside it. The
// no-resize path moves the original pixels directly to the encoder.
std::vector<std::uint8_t> fitImage(VideoSourceFrame& frame, const VideoExportJob& job) {
  const auto width = job.encoder.width;
  const auto height = job.encoder.height;
  if (!frame.width || !frame.height || frame.rgba.size() != std::uint64_t(frame.width) * frame.height * 4)
    throw std::runtime_error("Video source delivered an invalid RGB frame.");
  if (frame.width == width && frame.height == height && !job.flipVertical) return std::move(frame.rgba);
  const auto ratio = std::min(double(width) / frame.width, double(height) / frame.height);
  const auto scaledWidth = std::clamp(static_cast<std::uint32_t>(std::lround(frame.width * ratio)), 1u, width);
  const auto scaledHeight = std::clamp(static_cast<std::uint32_t>(std::lround(frame.height * ratio)), 1u, height);
  const auto left = (width - scaledWidth) / 2;
  const auto top = (height - scaledHeight) / 2;
  std::vector<std::uint8_t> pixels(std::size_t(width) * height * 4, 0);
  for (std::uint32_t y = 0; y < scaledHeight; ++y) {
    const auto row = job.flipVertical ? scaledHeight - y - 1 : y;
    const auto v = std::clamp((row + 0.5) * frame.height / scaledHeight - 0.5, 0.0, double(frame.height - 1));
    const auto y0 = static_cast<std::uint32_t>(v);
    const auto y1 = std::min(y0 + 1, frame.height - 1);
    for (std::uint32_t x = 0; x < scaledWidth; ++x) {
      const auto u = std::clamp((x + 0.5) * frame.width / scaledWidth - 0.5, 0.0, double(frame.width - 1));
      const auto x0 = static_cast<std::uint32_t>(u);
      const auto x1 = std::min(x0 + 1, frame.width - 1);
      const auto destination = (std::size_t(top + y) * width + left + x) * 4;
      for (std::size_t channel = 0; channel < 3; ++channel) {
        const auto topRow = std::size_t(y0) * frame.width * 4 + channel;
        const auto bottomRow = std::size_t(y1) * frame.width * 4 + channel;
        const auto a = std::lerp(frame.rgba[topRow + x0 * 4], frame.rgba[topRow + x1 * 4], u - x0);
        const auto b = std::lerp(frame.rgba[bottomRow + x0 * 4], frame.rgba[bottomRow + x1 * 4], u - x0);
        pixels[destination + channel] = static_cast<std::uint8_t>(std::lround(std::lerp(a, b, v - y0)));
      }
      pixels[destination + 3] = 255;
    }
  }
  return pixels;
}

} // namespace

VideoExportJob readVideoExportJob(const fs::path& path) {
  constexpr std::size_t maxJobBytes = 65536;
  if (!fs::is_regular_file(path))
    throw std::invalid_argument("Choose a local video export JSON job up to 64 KiB.");
  std::ifstream file(path, std::ios::binary);
  std::array<char, maxJobBytes + 1> bytes;
  file.read(bytes.data(), bytes.size());
  if (!file.eof() || file.bad() || file.gcount() == 0)
    throw std::invalid_argument("Could not read the video export JSON job up to 64 KiB.");
  const auto json = Json::parse(bytes.data(), bytes.data() + file.gcount());
  if (json.at("version") != 1) throw std::invalid_argument("Unsupported video export job version.");
  const auto source = json.at("source").get<std::string>();
  VideoExportJob job;
  if (source == "recordedCamera") job.source = VideoExportSource::RecordedCamera;
  else if (source == "liveRgb") job.source = VideoExportSource::LiveRgb;
  else if (source != "renderQueue") throw std::invalid_argument("Unknown video export source.");
  const auto directory = fs::absolute(path).parent_path();
  job.input = pathField(json, "input", directory);
  job.output = pathField(json, "output", directory);
  job.encoder.width = static_cast<std::uint32_t>(unsignedField(json, "width", 1, 8192));
  job.encoder.height = static_cast<std::uint32_t>(unsignedField(json, "height", 1, 8192));
  job.encoder.timeBase = readTimeBase(json.at("timeBase"));
  const auto encoding = json.at("encoding").get<std::string>();
  if (encoding == "ffv1Matroska") job.encoder.encoding = VideoEncoding::Ffv1Matroska;
  else if (encoding != "h264Mp4") throw std::invalid_argument("Unknown video encoding.");
  if (json.contains("bitrate")) {
    if (job.encoder.encoding != VideoEncoding::H264Mp4) throw std::invalid_argument("Only H.264 uses a target bitrate.");
    job.encoder.bitrateBitsPerSecond = unsignedField(json, "bitrate", 10'000, 100'000'000);
  }
  const auto backend = json.find("encoderBackend");
  const bool hasDevice = json.contains("encoderDevice");
  if (backend != json.end() || hasDevice) {
    if (job.encoder.encoding != VideoEncoding::H264Mp4)
      throw std::invalid_argument("Only H.264 accepts encoderBackend or encoderDevice.");
    constexpr auto deviceError = "encoderDevice requires an explicit auto, vulkan or cuda encoderBackend.";
    if (backend == json.end()) throw std::invalid_argument(deviceError);

    constexpr std::array backends{VideoHardwareBackend::Software, VideoHardwareBackend::Auto,
        VideoHardwareBackend::Vulkan, VideoHardwareBackend::Cuda};
    const auto* name = backend->get_ptr<const std::string*>();
    const auto selected = name ? std::ranges::find(backends, std::string_view(*name), videoHardwareBackendName)
                               : backends.end();
    if (selected == backends.end())
      throw std::invalid_argument("encoderBackend accepts software, auto, vulkan or cuda.");
    if (hasDevice && *selected == VideoHardwareBackend::Software) throw std::invalid_argument(deviceError);

    job.encoder.hardware = VideoHardwareOptions{.backend = *selected};
    if (hasDevice) job.encoder.hardware->device = std::to_string(unsignedField(json, "encoderDevice", 0, 255));
  }
  const auto timing = json.at("timing").get<std::string>();
  if (timing == "cfr" && !json.contains("finalDurationPts")) job.encoder.frameRate = readTimeBase(json.at("frameRate"));
  else if (timing == "vfr" && !json.contains("frameRate"))
    job.finalDurationPts = static_cast<std::int64_t>(unsignedField(json, "finalDurationPts", 1, maxPts));
  else throw std::invalid_argument("Select CFR with frameRate, or VFR with finalDurationPts.");
  if (json.contains("sourceTimeBase")) job.sourceTimeBase = readTimeBase(json.at("sourceTimeBase"));
  if (job.source == VideoExportSource::RenderQueue) job.includesUi = json.at("includesUi").get<bool>();
  else job.includesUi = json.value("includesUi", false);
  const auto orientation = json.at("orientation").get<std::string>();
  if (orientation == "flipVertical") job.flipVertical = true;
  else if (orientation != "topLeft") throw std::invalid_argument("Unknown video source orientation.");
  const auto color = json.at("color").get<std::string>();
  if (color != (job.source == VideoExportSource::RecordedCamera ? "linearToSrgb" : "displaySrgb"))
    throw std::invalid_argument("Recorded camera RGB requires linearToSrgb. Viewport and live RGB require displaySrgb.");
  if (json.contains("liveMaxFrames") && !json.at("liveMaxFrames").is_null())
    job.liveMaxFrames = unsignedField(json, "liveMaxFrames", 1, UINT64_MAX);
  if (json.contains("liveQueueFrames"))
    job.liveQueueFrames = static_cast<std::uint32_t>(unsignedField(json, "liveQueueFrames", 1, 8));
  validateJob(job);
  return job;
}

fs::path videoExportReceiptPath(fs::path movie) { return movie += ".video.json"; }

VideoExportProgress runVideoExport(const VideoExportJob& request, const std::function<bool()>& stop,
                                   const std::function<void(const VideoExportProgress&)>& progress) {
  validateJob(request);
  auto job = request;
  job.input = fs::absolute(job.input).lexically_normal();
  job.output = fs::absolute(job.output).lexically_normal();
  if (!VideoEncoder::backendAvailable()) throw std::runtime_error("Video export requires ENABLE_VIDEO_ENCODER.");
  if (!VideoEncoder::supportsEncoding(job.encoder.encoding, job.encoder.hardware))
    throw std::runtime_error("No encoder is available for this format with the current video backend settings.");
  const auto receiptPath = videoExportReceiptPath(job.output);
  if (fs::exists(job.output) || fs::exists(receiptPath))
    throw std::invalid_argument("Choose a new video and receipt destination.");

  const bool live = job.source == VideoExportSource::LiveRgb;
  bool cancelledRead = false;
  const auto stopped = [&] { return cancelledRead || (stop && stop()); };
  VideoExportProgress result;
  const auto cancelled = [&] {
    result.stopReason = "cancelled";
    return result;
  };
  if (stopped()) return cancelled();

  StagedExport stage(job.output);
  auto input = makeVideoFrameSource(job, stop);
  const auto readFrame = [&]() -> std::optional<VideoSourceFrame> {
    try {
      return input->next(stop);
    } catch (const RecordedVideoReadCancelled&) {
      cancelledRead = true;
      return std::nullopt;
    }
  };
  auto frame = readFrame();
  if (!frame) {
    if (stopped()) return cancelled();
    throw std::runtime_error("The video source delivered no frames.");
  }
  const auto sourceStatus = input->status();
  VideoEncoder encoder(stage.movie, job.encoder);
  result.encodeHardware = encoder.hardware();
  const auto fixedDuration = job.encoder.frameRate ? exactPts(1,
      {job.encoder.frameRate->denominator, job.encoder.frameRate->numerator}, job.encoder.timeBase) : 0;
  Json metadata = {{"version", 1}, {"source", sourceName(job.source)}, {"input", util::pathToUtf8(job.input)},
      {"output", util::pathToUtf8(job.output)}, {"width", job.encoder.width}, {"height", job.encoder.height},
      {"encoding", job.encoder.encoding == VideoEncoding::H264Mp4 ? "h264Mp4" : "ffv1Matroska"},
      {"encodeHardware", videoHardwareTelemetry(encoder.hardware())},
      {"sourceTimeBase", writeTimeBase(sourceStatus.timeBase)}, {"timeBase", writeTimeBase(encoder.outputTimeBase())},
      {"requestedTimeBase", writeTimeBase(job.encoder.timeBase)}, {"timing", fixedDuration ? "cfr" : "vfr"},
      {"firstSourceTick", frame->tick}, {"orientation", job.flipVertical ? "flipVertical" : "topLeft"},
      {"color", job.source == VideoExportSource::RecordedCamera ? "linearToSrgb" : "displaySrgb"},
      {"includesUi", job.includesUi}, {"resize", "fit"}};
  if (fixedDuration) metadata["frameRate"] = writeTimeBase(*job.encoder.frameRate);
  else metadata["finalDurationPts"] = job.finalDurationPts;
  if (job.encoder.encoding == VideoEncoding::H264Mp4) metadata["bitrate"] = job.encoder.bitrateBitsPerSecond;
  if (live) {
    metadata["session"] = sourceStatus.session;
    metadata["robotId"] = sourceStatus.robotId;
    metadata["sourceNamespace"] = sourceStatus.sourceNamespace;
    metadata["overflowPolicy"] = "dropNewest";
    metadata["liveQueueFrames"] = job.liveQueueFrames;
  }
  std::ofstream receipt(stage.receipt, std::ios::binary | std::ios::trunc);
  receipt.exceptions(std::ios::badbit | std::ios::failbit);
  auto header = metadata.dump();
  header.pop_back();
  receipt << header << ",\n\"frames\":[\n";

  std::int64_t pts{}, endPts{};
  std::optional<std::uint64_t> previousTick, previousIndex;
  while (frame) {
    if (!live && stopped()) return cancelled();
    if ((previousTick && frame->tick < *previousTick) || (previousIndex && frame->frameIndex <= *previousIndex))
      throw std::runtime_error("Video source ticks and frame indices must be ordered.");
    std::optional<VideoSourceFrame> next;
    auto duration = fixedDuration;
    if (!fixedDuration) {
      next = readFrame();
      if (!live && stopped()) return cancelled();
      if (next && next->tick <= frame->tick) throw std::runtime_error("VFR source ticks must strictly increase.");
      duration = next ? exactPts(next->tick - frame->tick, sourceStatus.timeBase, job.encoder.timeBase)
                      : job.finalDurationPts;
    }
    if (duration > maxPts - pts) throw std::overflow_error("Video duration exceeds the signed PTS range.");
    const auto pixels = fitImage(*frame, job);
    const auto timestamp = encoder.append(pixels, pts, duration);
    endPts = timestamp.pts + timestamp.durationPts;
    Json mapping = {{"sourceTick", frame->tick}, {"frameIndex", frame->frameIndex},
                    {"outputPts", timestamp.pts}, {"durationPts", timestamp.durationPts}};
    if (frame->angleDegrees) mapping["angleDegrees"] = *frame->angleDegrees;
    if (frame->cameraNode) mapping["cameraNode"] = *frame->cameraNode;
    if (result.framesWritten++) receipt << ",\n";
    receipt << mapping.dump();
    pts += duration;
    previousTick = frame->tick;
    previousIndex = frame->frameIndex;
    if (progress) {
      const auto status = input->status();
      result.droppedQueueFrames = status.droppedQueueFrames;
      result.missingSourceFrames = status.missingSourceFrames;
      progress(result);
    }
    frame.reset();
    frame = fixedDuration ? readFrame() : std::move(next);
  }
  if (!live && stopped()) return cancelled();
  encoder.finish();
  const auto end = input->status();
  result.stopReason = end.stopReason;
  result.droppedQueueFrames = end.droppedQueueFrames;
  result.missingSourceFrames = end.missingSourceFrames;
  receipt << "\n],\n\"framesWritten\":" << result.framesWritten
          << ",\n\"droppedQueueFrames\":" << result.droppedQueueFrames
          << ",\n\"missingSourceFrames\":" << result.missingSourceFrames
          << ",\n\"durationPts\":" << endPts << ",\n\"stopReason\":" << Json(result.stopReason).dump() << "\n}\n";
  receipt.close();
  if (!live && stopped()) return cancelled();
  publishExport(stage, job.output, receiptPath);
  return result;
}

} // namespace container::video
