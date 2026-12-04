#include "VideoExportSource.h"

#include "Container/media/RecordedVideoSource.h"
#include "Container/robotics/LiveRobotSensors.h"
#include "Container/utility/Logger.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>
#include <stb_image.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace std::chrono_literals;
constexpr std::uint32_t maxImageAxis = 8192;
constexpr std::uint64_t maxImagePixels = 16'777'216;

std::vector<std::uint8_t> readBoundedFile(const fs::path& path, std::uintmax_t maxBytes) {
  if (!fs::is_regular_file(path)) throw std::runtime_error("Expected a local file: " + util::pathToUtf8(path));
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  const auto size = input.tellg();
  if (size <= 0 || static_cast<std::uintmax_t>(size) > maxBytes)
    throw std::runtime_error("File is empty, unreadable, or exceeds the size limit: " + util::pathToUtf8(path));
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
  input.seekg(0);
  if (!input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
    throw std::runtime_error("Could not read: " + util::pathToUtf8(path));
  return bytes;
}

std::uint64_t unsignedField(const Json& value, const char* field) {
  if (!value.at(field).is_number_unsigned())
    throw std::runtime_error(std::string("Expected an unsigned render queue field: ") + field);
  return value.at(field).get<std::uint64_t>();
}

TimeBase queueTimeBase(const Json& value) {
  const auto numerator = unsignedField(value, "numerator");
  const auto denominator = unsignedField(value, "denominator");
  if (!numerator || !denominator || numerator > INT32_MAX || denominator > INT32_MAX)
    throw std::runtime_error("Render queue time base must have positive 32-bit terms.");
  return {static_cast<std::int32_t>(numerator), static_cast<std::int32_t>(denominator)};
}

void readPng(VideoSourceFrame& frame, const fs::path& path) {
  const auto bytes = readBoundedFile(path, 128 * 1024 * 1024);
  constexpr std::array<std::uint8_t, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
  if (bytes.size() < signature.size() || !std::equal(signature.begin(), signature.end(), bytes.begin()))
    throw std::runtime_error("Expected a viewport PNG: " + util::pathToUtf8(path));
  const auto size = static_cast<int>(bytes.size());
  int width{}, height{}, channels{};
  if (!stbi_info_from_memory(bytes.data(), size, &width, &height, &channels) || width <= 0 || height <= 0 ||
      width > static_cast<int>(maxImageAxis) || height > static_cast<int>(maxImageAxis) ||
      std::uint64_t(width) * height > maxImagePixels)
    throw std::runtime_error("Invalid viewport PNG size: " + util::pathToUtf8(path));
  std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
      stbi_load_from_memory(bytes.data(), size, &width, &height, &channels, STBI_rgb_alpha), &stbi_image_free);
  if (!rgba) throw std::runtime_error("Could not decode viewport PNG: " + util::pathToUtf8(path));
  frame.width = static_cast<std::uint32_t>(width);
  frame.height = static_cast<std::uint32_t>(height);
  frame.rgba.assign(rgba.get(), rgba.get() + std::size_t(width) * height * 4);
}

class RenderQueueSource final : public VideoFrameSource {
 public:
  explicit RenderQueueSource(const VideoExportJob& job) : directory_(job.input.parent_path()), includesUi_(job.includesUi) {
    const auto data = readBoundedFile(job.input, 64 * 1024 * 1024);
    auto manifest = Json::parse(data);
    if (manifest.at("version") != 1) throw std::runtime_error("Unsupported render queue manifest version.");
    clock_ = queueTimeBase(manifest.at("timeBase"));
    rows_ = std::move(manifest.at("frames"));
    if (!rows_.is_array() || rows_.empty()) throw std::runtime_error("Render queue manifest has no frames.");
  }

  std::optional<VideoSourceFrame> next(const std::function<bool()>& stop) override {
    if ((stop && stop()) || cursor_ == rows_.size()) return std::nullopt;
    const auto& row = rows_.at(cursor_++);
    if (row.at("includesUi").get<bool>() != includesUi_)
      throw std::runtime_error("Render queue overlay policy does not match the video job.");
    VideoSourceFrame frame{.tick = unsignedField(row, "tick"), .frameIndex = unsignedField(row, "frameIndex")};
    if (row.contains("angleDegrees")) {
      const auto angle = row.at("angleDegrees").get<double>();
      if (!std::isfinite(angle)) throw std::runtime_error("Render queue angle must be finite.");
      frame.angleDegrees = angle;
    }
    if (row.contains("cameraNode")) {
      const auto node = unsignedField(row, "cameraNode");
      if (node > UINT32_MAX) throw std::runtime_error("Render queue camera node exceeds the supported range.");
      frame.cameraNode = static_cast<std::uint32_t>(node);
    }
    const auto& name = row.at("path").get_ref<const std::string&>();
    if (name.empty() || name.contains('\0')) throw std::runtime_error("Render queue frame path is invalid.");
    readPng(frame, directory_ / util::pathFromUtf8(name));
    return frame;
  }

  VideoSourceStatus status() const override { return {.timeBase = clock_, .stopReason = "complete"}; }

 private:
  fs::path directory_;
  bool includesUi_{};
  Json rows_;
  std::size_t cursor_{};
  TimeBase clock_;
};

class CalibratedSource final : public VideoFrameSource {
 public:
  explicit CalibratedSource(const VideoExportJob& job) : reader_(job.input, job.sourceTimeBase) {}

  std::optional<VideoSourceFrame> next(const std::function<bool()>& stop) override {
    if (stop && stop()) return std::nullopt;
    auto frame = reader_.next();
    if (!frame) return std::nullopt;
    return VideoSourceFrame{.tick = frame->tick, .frameIndex = frame->sampleIndex,
                            .width = frame->width, .height = frame->height, .rgba = std::move(frame->rgba)};
  }

  VideoSourceStatus status() const override { return {.timeBase = reader_.timeBase(), .stopReason = "complete"}; }

 private:
  RecordedVideoSource reader_;
};

class LiveSource final : public VideoFrameSource {
 public:
  LiveSource(const VideoExportJob& job, const std::function<bool()>& stop)
      : input_(job.input), queueLimit_(job.liveQueueFrames), frameLimit_(job.liveMaxFrames),
        stopRequested_(stop), producer_([this](std::stop_token token) { receive(token); }) {}

  std::optional<VideoSourceFrame> next(const std::function<bool()>& stop) override {
    std::unique_lock lock(mutex_);
    for (;;) {
      if (stop && stop()) producer_.request_stop();
      if (failure_) std::rethrow_exception(failure_);
      if (!queue_.empty()) {
        auto result = std::move(queue_.front());
        queue_.pop_front();
        return result;
      }
      if (!status_.stopReason.empty()) return std::nullopt;
      changed_.wait_for(lock, 20ms);
    }
  }

  VideoSourceStatus status() const override {
    const std::lock_guard lock(mutex_);
    return status_;
  }

 private:
  using SnapshotVersion = robotics::LiveRobotSensorSnapshotVersion;

  void receive(std::stop_token stop) {
    try {
      receiveFrames(stop);
    } catch (...) {
      const std::lock_guard lock(mutex_);
      failure_ = std::current_exception();
    }
    changed_.notify_all();
  }

  std::optional<SnapshotVersion> snapshotVersion() const {
    std::error_code error;
    auto version = robotics::liveRobotSensorSnapshotVersion(input_, error);
    if (error && error != std::errc::no_such_file_or_directory)
      throw std::runtime_error("Could not watch the live RGB input: " + error.message());
    return version;
  }

  std::optional<robotics::LiveRobotSensorFrame> readSnapshot(SnapshotVersion observed, bool& waitingForRead) const {
    std::error_code error;
    if (!fs::is_regular_file(input_, error)) {
      if (error == std::errc::no_such_file_or_directory) return std::nullopt;
      throw std::runtime_error("Live RGB input must be a local snapshot file.");
    }
    std::optional<robotics::LiveRobotSensorFrame> frame;
    try {
      frame = robotics::readLiveRobotSensorFrame(input_);
    } catch (const robotics::LiveRobotSensorReadError& issue) {
      if (!waitingForRead) {
        const auto logger = log::ContainerLogger::instance().renderer();
        logger->warn("Live RGB snapshot temporarily unavailable. Retrying. {}", issue.what());
        logger->flush();
        waitingForRead = true;
      }
      return std::nullopt;
    } catch (const std::exception&) {
      // Reject malformed content only when the file stayed unchanged during the read.
      if (snapshotVersion() != observed) return std::nullopt;
      throw;
    }
    if (snapshotVersion() != observed) return std::nullopt;
    waitingForRead = false;
    return frame;
  }

  void receiveFrames(std::stop_token stop) {
    std::optional<SnapshotVersion> lastRead;
    std::optional<std::uint64_t> lastSequence;
    std::uint64_t received{};
    bool waitingForRead = false;
    while (!stop.stop_requested() && !(stopRequested_ && stopRequested_())) {
      const auto version = snapshotVersion();
      auto snapshot = version && version != lastRead ? readSnapshot(*version, waitingForRead) : std::nullopt;
      if (snapshot) {
        auto& frame = *snapshot;
        lastRead = version;
        const std::lock_guard lock(mutex_);
        if (stop.stop_requested() || (stopRequested_ && stopRequested_())) break;
        if (!lastSequence) {
          status_.timeBase = {1, static_cast<std::int32_t>(frame.ticksPerSecond)};
          status_.session = frame.session;
          status_.robotId = frame.robotId;
          status_.sourceNamespace = frame.sourceNamespace;
        } else if (frame.session != status_.session || frame.robotId != status_.robotId ||
                   frame.sourceNamespace != status_.sourceNamespace ||
                   frame.ticksPerSecond != static_cast<std::uint32_t>(status_.timeBase.denominator)) {
          status_.stopReason = "sourceSessionChanged";
          return;
        }
        if (!lastSequence || frame.sequence > *lastSequence) {
          if (lastSequence) status_.missingSourceFrames += frame.sequence - *lastSequence - 1;
          lastSequence = frame.sequence;
          ++received;
          if (queue_.size() == queueLimit_) {
            ++status_.droppedQueueFrames;
          } else {
            queue_.push_back({.tick = frame.tick, .frameIndex = frame.sequence, .width = frame.width,
                              .height = frame.height, .rgba = std::move(frame.rgbRgba)});
            changed_.notify_all();
          }
          if (frameLimit_ && received == frameLimit_) {
            status_.stopReason = "sourceLimit";
            return;
          }
        }
      }
      std::unique_lock lock(mutex_);
      changed_.wait_for(lock, stop, 20ms, [] { return false; });
    }
    const std::lock_guard lock(mutex_);
    status_.stopReason = "stopped";
  }

  fs::path input_;
  std::size_t queueLimit_;
  std::uint64_t frameLimit_;
  std::function<bool()> stopRequested_;
  mutable std::mutex mutex_;
  std::condition_variable_any changed_;
  VideoSourceStatus status_;
  std::deque<VideoSourceFrame> queue_;
  std::exception_ptr failure_;
  std::jthread producer_;
};

} // namespace

std::unique_ptr<VideoFrameSource> makeVideoFrameSource(const VideoExportJob& job, const std::function<bool()>& stop) {
  switch (job.source) {
    case VideoExportSource::RenderQueue: return std::make_unique<RenderQueueSource>(job);
    case VideoExportSource::RecordedCamera: return std::make_unique<CalibratedSource>(job);
    case VideoExportSource::LiveRgb: return std::make_unique<LiveSource>(job, stop);
  }
  throw std::invalid_argument("Unsupported video export source.");
}

} // namespace container::video
