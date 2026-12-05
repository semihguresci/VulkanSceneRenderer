#include "Container/media/LiveCameraFeeds.h"

#include "CameraPreviewImage.h"

#include "Container/media/RosCameraSnapshot.h"
#include "Container/media/RtspCameraDecoder.h"
#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/utility/Platform.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

namespace container::video {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using WallClock = std::chrono::system_clock;
using namespace std::chrono_literals;

constexpr std::size_t maxFeeds = 8;
constexpr std::size_t maxConfigBytes = 64 * 1024;
constexpr std::size_t maxUrlBytes = 2048;

[[noreturn]] void invalid(std::string_view field) {
  throw std::invalid_argument("Invalid live camera configuration field: " + std::string(field) + ".");
}

void checkKeys(const Json& value, std::initializer_list<std::string_view> expected) {
  if (!value.is_object()) invalid("expected an object");
  for (auto item = value.begin(); item != value.end(); ++item)
    if (std::ranges::find(expected, item.key()) == expected.end()) invalid("unknown field");
}

bool asciiLetter(char value) {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

bool asciiDigit(char value) { return value >= '0' && value <= '9'; }

std::string boundedText(const Json& object, const char* field, std::size_t maxBytes) {
  const auto item = object.find(field);
  if (item == object.end() || !item->is_string()) invalid(field);
  const auto& text = item->get_ref<const std::string&>();
  if (text.empty() || text.size() > maxBytes ||
      std::ranges::any_of(text, [](unsigned char ch) { return ch < 32 || ch == 127; })) invalid(field);
  return text;
}

std::string identifier(const Json& object, const char* field) {
  auto text = boundedText(object, field, 128);
  if (!std::ranges::all_of(text, [](char ch) {
        return asciiLetter(ch) || asciiDigit(ch) || ch == '_' || ch == '-' || ch == '.' || ch == '/';
      })) invalid(field);
  return text;
}

std::chrono::milliseconds timeout(const Json& value, const char* field, int fallback, int low, int high) {
  if (!value.contains(field)) return std::chrono::milliseconds{fallback};
  const auto& item = value.at(field);
  if (!item.is_number_unsigned()) invalid(field);
  const auto ms = item.get<std::uint64_t>();
  if (ms < static_cast<std::uint64_t>(low) || ms > static_cast<std::uint64_t>(high)) invalid(field);
  return std::chrono::milliseconds{ms};
}

void validateInlineUrl(std::string_view url) {
  if (!url.starts_with("rtsp://") || url.find_first_of("?#\\ ") != std::string_view::npos)
    invalid("url (use urlEnv for credentials or query parameters)");
  const auto authority = url.substr(7, url.find('/', 7) - 7);
  if (authority.empty() || authority.find_first_of("@%") != std::string_view::npos)
    invalid("url (use urlEnv for credentials)");
}

std::string endpoint(const CameraFeedConfig& config) {
  if (config.urlEnv.empty()) return config.url;
  const auto* value = std::getenv(config.urlEnv.c_str());
  if (!value) return {};
  const std::string_view url(value);
  if (url.size() > maxUrlBytes || !url.starts_with("rtsp://") ||
      std::ranges::any_of(url, [](unsigned char ch) { return ch <= 32 || ch == 127; })) return {};
  return std::string(url);
}

// Transport decode limits are independent of the smaller preview budget. Keep
// the original decoded dimensions in the frame and resize only the UI pixels.
void makePreview(LiveCameraFrame& frame, std::vector<std::uint8_t> pixels) {
  frame.previewWidth = frame.width;
  frame.previewHeight = frame.height;
  limitCameraPreview(frame.previewWidth, frame.previewHeight, pixels);
  frame.rgba = std::move(pixels);
}

std::string_view describe(RtspCameraErrorCode error) {
  switch (error) {
    case RtspCameraErrorCode::Unavailable: return "Enable the optional FFmpeg decoder.";
    case RtspCameraErrorCode::InvalidConfig: return "Check the configured RTSP address. Use a numeric IPv4 or IPv6 host.";
    case RtspCameraErrorCode::Cancelled: return "Connection stopped.";
    case RtspCameraErrorCode::Timeout: return "No camera data before the transport deadline.";
    case RtspCameraErrorCode::Connection: return "Could not receive the configured camera stream.";
    case RtspCameraErrorCode::Unsupported: return "The configured source needs an H.264 RTSP stream over TCP.";
    case RtspCameraErrorCode::Limit: return "The stream exceeded the decoder limits.";
  }
  return "Camera stream failed.";
}

bool changedClock(const std::optional<TimeBase>& a, const std::optional<TimeBase>& b) {
  return a && b && (a->numerator != b->numerator || a->denominator != b->denominator);
}

class Worker {
 public:
  Worker(CameraFeedConfig config, std::size_t index, std::shared_ptr<CameraFeedObserver> observer, bool enabled)
      : config_(std::move(config)), index_(index), observer_(std::move(observer)), enabled_(enabled) {
    snapshot_.robotId = config_.robotId;
    snapshot_.cameraId = config_.cameraId;
    snapshot_.source = config_.source;
  }

  void start() {
    try {
      thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
    } catch (const std::system_error&) {
      setState(CameraFeedState::Unavailable, "Could not start this camera worker.");
    }
  }
  void requestStop() noexcept { thread_.request_stop(); }

  CameraFeedSnapshot snapshot() const {
    const std::lock_guard lock(mutex_);
    auto result = snapshot_;
    if (result.frame) {
      result.ageMs = std::max(0.0, std::chrono::duration<double, std::milli>(Clock::now() - result.frame->received).count());
      result.stale = *result.ageMs >= config_.staleAfter.count() || result.state != CameraFeedState::Live;
    }
    return result;
  }

  void acknowledge(std::uint64_t serial) {
    const std::lock_guard lock(mutex_);
    acknowledged_ = std::max(acknowledged_, std::min(serial, snapshot_.frames));
  }

  void setEnabled(bool enabled) { control(enabled, false); }
  void reconnect() { control(true, true); }

 private:
  void control(bool enabled, bool force) {
    std::stop_source cancel(std::nostopstate);
    {
      const std::lock_guard lock(mutex_);
      if (enabled_ == enabled && !force) return;
      enabled_ = enabled;
      ++revision_;
      cancel = std::exchange(operation_, std::stop_source(std::nostopstate));
      if (!enabled) snapshot_.frame.reset();
      snapshot_.state = enabled && snapshot_.frame ? CameraFeedState::Reconnecting : CameraFeedState::Waiting;
      snapshot_.detail.clear();
    }
    cancel.request_stop();
    ready_.notify_all();
  }

  void setState(CameraFeedState state, std::string_view reason = {}, std::stop_token stop = {}) {
    const std::lock_guard lock(mutex_);
    if (!enabled_ || stop.stop_requested() || (stop.stop_possible() && stop != operation_.get_token())) return;
    snapshot_.state = state;
    snapshot_.detail = reason;
  }

  void publish(LiveCameraFrame frame, bool newConnection, std::stop_token stop,
               std::optional<std::uint64_t> sourceDrops = {}) {
    auto latest = std::make_shared<LiveCameraFrame>(std::move(frame));
    const std::lock_guard lock(mutex_);
    if (!enabled_ || stop.stop_requested() || stop != operation_.get_token()) return;
    const auto& previous = snapshot_.frame;
    if (previous && previous->serial > acknowledged_) ++snapshot_.previewDrops;
    if (snapshot_.frames && newConnection) ++snapshot_.reconnects;
    const bool acquisitionStepped = previous && previous->acquisition && latest->acquisition &&
        previous->acquisition->clock == latest->acquisition->clock &&
        latest->acquisition->nanoseconds < previous->acquisition->nanoseconds;
    if (acquisitionStepped) ++snapshot_.acquisitionClockSteps;
    if (!previous || newConnection || previous->width != latest->width || previous->height != latest->height ||
        previous->calibrationId != latest->calibrationId || changedClock(previous->timeBase, latest->timeBase) ||
        (previous->pts && latest->pts && *latest->pts < *previous->pts) ||
        (acquisitionStepped && config_.source == CameraFeedSource::Ros2)) ++snapshot_.generation;
    latest->serial = ++snapshot_.frames;
    snapshot_.frame = std::move(latest);
    snapshot_.sourceDrops = sourceDrops;
    snapshot_.state = CameraFeedState::Live;
    snapshot_.detail.clear();
  }

  void run(std::stop_token lifetime) {
    std::uint64_t serviced{};
    while (!lifetime.stop_requested()) {
      std::stop_source operation;
      {
        std::unique_lock lock(mutex_);
        if (!ready_.wait(lock, lifetime, [&] { return enabled_ && serviced != revision_; })) return;
        serviced = revision_;
        operation_ = operation;
      }
      const std::stop_callback cancel(lifetime, [&] { operation.request_stop(); });
      const auto stop = operation.get_token();
      try {
        if (config_.source == CameraFeedSource::Ros2) runRos(stop);
        else runRtsp(stop);
      } catch (const std::exception&) {
        setState(CameraFeedState::Unavailable, "The camera worker could not continue.", stop);
      }
    }
  }

  void runRtsp(std::stop_token stop) {
    if (!RtspCameraDecoder::backendAvailable()) {
      setState(CameraFeedState::Unavailable, "Enable the optional FFmpeg decoder for RTSP.", stop);
      return;
    }
    while (!stop.stop_requested()) {
      try {
        const auto url = endpoint(config_);
        if (url.empty()) {
          setState(CameraFeedState::Unavailable, "Set the configured RTSP URL environment variable before launching.", stop);
          return;
        }
        RtspCameraOptions options{.url = url, .openTimeout = config_.openTimeout, .readTimeout = config_.readTimeout};
        if (observer_ && observer_->wantsPackets(index_))
          options.packetTap = [this](CameraH264Packet packet) { observer_->onPacket(index_, std::move(packet)); };
        RtspCameraDecoder decoder(options, stop);
        bool newConnection = true;
        while (!stop.stop_requested()) {
          auto decoded = decoder.next(stop);
          if (!decoded) break;
          LiveCameraFrame frame{.width = decoded->width, .height = decoded->height, .pts = decoded->pts,
              .received = decoded->received, .receivedWall = decoded->receivedWall, .receiveIsPacket = decoded->receiveIsPacket,
              .displayAspectRatio = decoded->displayAspectRatio, .sampleAspectRatio = decoded->sampleAspectRatio};
          frame.decodeHardware = std::move(decoded->hardware);
          if (decoded->timeBase.numerator > 0 && decoded->timeBase.denominator > 0) frame.timeBase = decoded->timeBase;
          if (decoded->acquired) frame.acquisition = CameraAcquisitionTime{CameraAcquisitionTime::Clock::Unix,
              std::chrono::duration_cast<std::chrono::nanoseconds>(decoded->acquired->time_since_epoch()).count()};
          if (observer_) observer_->onFrame(index_, frame, decoded->rgba, nullptr);
          makePreview(frame, std::move(decoded->rgba));
          publish(std::move(frame), std::exchange(newConnection, false), stop);
        }
        setState(CameraFeedState::Reconnecting, "Camera stream ended. Retrying.", stop);
      } catch (const RtspCameraError& error) {
        if (stop.stop_requested()) break;
        if (error.code() == RtspCameraErrorCode::InvalidConfig || error.code() == RtspCameraErrorCode::Unavailable) {
          setState(CameraFeedState::Unavailable, describe(error.code()), stop);
          return;
        }
        setState(CameraFeedState::Reconnecting, describe(error.code()), stop);
      }
      if (observer_ && !stop.stop_requested()) observer_->onDiscontinuity(index_);
      wait(stop, config_.retryAfter);
    }
  }

  void runRos(std::stop_token stop) {
    setState(CameraFeedState::Waiting, "Waiting for the ROS 2 adapter snapshot.", stop);
    std::optional<fs::file_time_type> lastWrite;
    std::string session;
    std::uint64_t sequence{}, producerDrops{}, totalDrops{};
    std::optional<Clock::time_point> lastArrival;
    while (!stop.stop_requested()) {
      std::error_code error;
      const auto timestamp = fs::last_write_time(config_.snapshot, error);
      if (!error && lastWrite != timestamp) {
        const auto snapshotUnchanged = [&] {
          return fs::last_write_time(config_.snapshot, error) == timestamp && !error;
        };
        try {
          auto input = readRosCameraSnapshot(config_.snapshot);
          if (stop.stop_requested()) return;
          if (snapshotUnchanged()) {
            lastWrite = timestamp;
            if (input.robotId != config_.robotId || input.cameraId != config_.cameraId || input.opticalFrame != config_.opticalFrame)
              throw std::runtime_error("Identity mismatch.");
            const bool newSession = session != input.session;
            if (newSession || input.sequence > sequence) {
              if (newSession) totalDrops += input.droppedImages;
              else {
                totalDrops += input.sequence - sequence - 1;
                if (input.droppedImages >= producerDrops) totalDrops += input.droppedImages - producerDrops;
              }
              const auto age = std::max(fs::file_time_type::duration::zero(), fs::file_time_type::clock::now() - timestamp);
              const auto acquired = std::int64_t(input.acquisitionStamp.seconds) * 1'000'000'000 +
                                    input.acquisitionStamp.nanoseconds;
              LiveCameraFrame frame{.width = input.width, .height = input.height,
                  .acquisition = CameraAcquisitionTime{CameraAcquisitionTime::Clock::Ros, acquired},
                  .adapterReceiveUnixNs = input.receivedUnixNanoseconds,
                  .received = Clock::now() - std::chrono::duration_cast<Clock::duration>(age),
                  .receivedWall = WallClock::now(),
                  .opticalFrame = input.opticalFrame, .calibrationId = input.calibrationId,
                  .displayAspectRatio = static_cast<double>(input.width) / input.height};
              if (observer_) {
                if (!session.empty() && newSession) observer_->onDiscontinuity(index_);
                observer_->onFrame(index_, frame, input.rgba, &input);
                lastArrival = Clock::now();
              }
              makePreview(frame, std::move(input.rgba));
              publish(std::move(frame), newSession, stop, totalDrops);
              session = std::move(input.session);
              sequence = input.sequence;
              producerDrops = input.droppedImages;
            }
          }
        } catch (const RosCameraSnapshotReadError&) {
          // A temporary sharing violation can clear without a new modification time.
          setState(CameraFeedState::Waiting, "The configured ROS snapshot could not be read.", stop);
        } catch (const std::exception&) {
          if (snapshotUnchanged()) {
            lastWrite = timestamp;
            setState(CameraFeedState::Waiting, "Waiting for a valid ROS snapshot with the configured camera identity.", stop);
          }
        }
      } else if (error && error != std::errc::no_such_file_or_directory) {
        setState(CameraFeedState::Waiting, "The configured ROS snapshot could not be read.", stop);
      } else if (error && lastWrite) {
        lastWrite.reset();
        setState(CameraFeedState::Waiting, "Waiting for the ROS 2 adapter snapshot.", stop);
      }
      if (observer_ && !stop.stop_requested() && lastArrival && Clock::now() - *lastArrival >= config_.staleAfter) {
        observer_->onDiscontinuity(index_);
        lastArrival.reset();
      }
      wait(stop, 20ms);
    }
  }

  void wait(std::stop_token stop, std::chrono::milliseconds duration) {
    std::unique_lock lock(mutex_);
    ready_.wait_for(lock, stop, duration, [] { return false; });
  }

  CameraFeedConfig config_;
  std::size_t index_;
  std::shared_ptr<CameraFeedObserver> observer_;
  mutable std::mutex mutex_;
  std::condition_variable_any ready_;
  CameraFeedSnapshot snapshot_;
  std::uint64_t acknowledged_{};
  bool enabled_{true};
  std::uint64_t revision_{1};
  std::stop_source operation_{std::nostopstate};
  std::jthread thread_;
};

} // namespace

CameraFeedConfiguration readCameraFeedConfiguration(const fs::path& path) {
  if (!fs::is_regular_file(path)) invalid("choose a local JSON file");
  std::ifstream input(path, std::ios::binary);
  std::array<char, maxConfigBytes + 1> bytes;
  input.read(bytes.data(), bytes.size());
  if (!input.eof() || input.bad() || input.gcount() == 0) invalid("expected a JSON file up to 64 KiB");
  std::vector<std::set<std::string>> keys;
  const auto checkSyntax = [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth > 4) invalid("unexpected nested values");
    if (event == Json::parse_event_t::object_start) keys.emplace_back();
    if (event == Json::parse_event_t::object_end) keys.pop_back();
    if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
      invalid("duplicate field");
    return true;
  };
  const auto document = Json::parse(bytes.data(), bytes.data() + input.gcount(), checkSyntax, false);
  checkKeys(document, {"version", "feeds"});
  if (!document.contains("version") || document.at("version") != 1) invalid("version");
  if (!document.contains("feeds") || !document.at("feeds").is_array()) invalid("feeds");
  const auto& feeds = document.at("feeds");
  if (feeds.empty() || feeds.size() > maxFeeds) invalid("configure between one and eight feeds");
  CameraFeedConfiguration configuration;
  std::set<std::pair<std::string, std::string>> ids;
  for (const auto& entry : feeds) {
    if (!entry.is_object()) invalid("feeds");
    CameraFeedConfig feed;
    feed.robotId = identifier(entry, "robotId");
    feed.cameraId = identifier(entry, "cameraId");
    if (!ids.emplace(feed.robotId, feed.cameraId).second) invalid("robotId and cameraId must be unique together");
    const auto source = boundedText(entry, "source", 8);
    feed.staleAfter = timeout(entry, "staleMs", 600, 50, 60'000);
    if (source == "rtsp") {
      checkKeys(entry, {"robotId", "cameraId", "source", "url", "urlEnv", "staleMs", "retryMs", "openTimeoutMs", "readTimeoutMs"});
      if (entry.contains("url") == entry.contains("urlEnv")) invalid("specify either url or urlEnv");
      if (entry.contains("url")) {
        feed.url = boundedText(entry, "url", maxUrlBytes);
        validateInlineUrl(feed.url);
      } else {
        feed.urlEnv = boundedText(entry, "urlEnv", 128);
        if (asciiDigit(feed.urlEnv.front()) || !std::ranges::all_of(feed.urlEnv, [](char ch) {
              return asciiLetter(ch) || asciiDigit(ch) || ch == '_';
            })) invalid("urlEnv");
      }
      feed.retryAfter = timeout(entry, "retryMs", 500, 100, 30'000);
      feed.openTimeout = timeout(entry, "openTimeoutMs", 5000, 100, 30'000);
      feed.readTimeout = timeout(entry, "readTimeoutMs", 2000, 100, 30'000);
    } else if (source == "ros2") {
      checkKeys(entry, {"robotId", "cameraId", "source", "snapshot", "opticalFrame", "staleMs"});
      feed.source = CameraFeedSource::Ros2;
      feed.snapshot = (fs::absolute(path).parent_path() / util::pathFromUtf8(boundedText(entry, "snapshot", 4096))).lexically_normal();
      feed.opticalFrame = identifier(entry, "opticalFrame");
    } else {
      invalid("source");
    }
    configuration.feeds.push_back(std::move(feed));
  }
  return configuration;
}

std::string_view cameraFeedStateName(CameraFeedState state) noexcept {
  switch (state) {
    case CameraFeedState::Connecting: return "connecting";
    case CameraFeedState::Live: return "live";
    case CameraFeedState::Reconnecting: return "reconnecting";
    case CameraFeedState::Waiting: return "waiting";
    case CameraFeedState::Unavailable: return "unavailable";
  }
  return "unavailable";
}

Json cameraFeedTelemetry(const CameraFeedSnapshot& snapshot) {
  Json result{{"robotId", snapshot.robotId}, {"cameraId", snapshot.cameraId},
      {"source", snapshot.source == CameraFeedSource::Rtsp ? "rtsp" : "ros2"},
      {"state", cameraFeedStateName(snapshot.state)}, {"detail", snapshot.detail}, {"stale", snapshot.stale},
      {"ageMs", snapshot.ageMs ? Json(*snapshot.ageMs) : Json(nullptr)},
      {"frames", snapshot.frames}, {"previewDrops", snapshot.previewDrops},
      {"sourceDrops", snapshot.sourceDrops ? Json(*snapshot.sourceDrops) : Json(nullptr)},
      {"generation", snapshot.generation}, {"reconnects", snapshot.reconnects},
      {"acquisitionClockSteps", snapshot.acquisitionClockSteps},
      {"width", 0}, {"height", 0}, {"pts", nullptr}, {"timeBase", nullptr},
      {"hostReceiveUnixNs", nullptr}, {"acquisition", nullptr}};
  if (const auto& frame = snapshot.frame) {
    if (frame->decodeHardware) result["decodeHardware"] = videoHardwareTelemetry(*frame->decodeHardware);
    result["width"] = frame->width;
    result["height"] = frame->height;
    result["hostReceiveUnixNs"] = std::chrono::duration_cast<std::chrono::nanoseconds>(frame->receivedWall.time_since_epoch()).count();
    result["receiveSource"] = snapshot.source == CameraFeedSource::Ros2 ? "snapshotRead" :
        frame->receiveIsPacket ? "packet" : "decoder";
    if (frame->pts) result["pts"] = *frame->pts;
    if (frame->timeBase) result["timeBase"] = {{"numerator", frame->timeBase->numerator}, {"denominator", frame->timeBase->denominator}};
    if (frame->acquisition) {
      const bool ros = frame->acquisition->clock == CameraAcquisitionTime::Clock::Ros;
      result["acquisition"] = {{"clock", ros ? "ros" : "unix"}, {"source", ros ? "rosHeader" : "rtcpSenderReport"},
                               {"nanoseconds", frame->acquisition->nanoseconds}};
    }
    if (frame->adapterReceiveUnixNs) result["adapterReceiveUnixNs"] = *frame->adapterReceiveUnixNs;
    if (!frame->opticalFrame.empty()) result["opticalFrame"] = frame->opticalFrame;
    if (!frame->calibrationId.empty()) result["calibrationId"] = frame->calibrationId;
    const auto index = (std::size_t(frame->previewHeight / 2) * frame->previewWidth + frame->previewWidth / 2) * 4;
    result["centerRgb"] = {frame->rgba.at(index), frame->rgba.at(index + 1), frame->rgba.at(index + 2)};
  }
  return result;
}

struct LiveCameraFeeds::Impl {
  std::vector<std::unique_ptr<Worker>> workers;

  ~Impl() { requestStop(); }
  void requestStop() noexcept {
    for (const auto& worker : workers) worker->requestStop();
  }
};

LiveCameraFeeds::LiveCameraFeeds(const CameraFeedConfiguration& configuration, std::shared_ptr<CameraFeedObserver> observer,
                                 bool enabled)
    : impl_(std::make_unique<Impl>()) {
  if (configuration.feeds.empty() || configuration.feeds.size() > maxFeeds) invalid("configure between one and eight feeds");
  for (const auto& spec : configuration.feeds)
    impl_->workers.push_back(std::make_unique<Worker>(spec, impl_->workers.size(), observer, enabled));
  for (const auto& worker : impl_->workers) worker->start();
}

LiveCameraFeeds::~LiveCameraFeeds() = default;

std::vector<CameraFeedSnapshot> LiveCameraFeeds::snapshots() const {
  std::vector<CameraFeedSnapshot> result;
  result.reserve(impl_->workers.size());
  for (const auto& worker : impl_->workers) result.push_back(worker->snapshot());
  return result;
}

void LiveCameraFeeds::acknowledge(std::size_t feed, std::uint64_t serial) { impl_->workers.at(feed)->acknowledge(serial); }
void LiveCameraFeeds::setEnabled(std::size_t feed, bool enabled) { impl_->workers.at(feed)->setEnabled(enabled); }
void LiveCameraFeeds::reconnect(std::size_t feed) { impl_->workers.at(feed)->reconnect(); }
void LiveCameraFeeds::requestStop() noexcept { impl_->requestStop(); }

} // namespace container::video
