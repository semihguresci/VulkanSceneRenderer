#pragma once

#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoSampleAspectRatio.h"

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <span>
#include <string>
#include <string_view>

namespace container::video {

enum class CameraFeedSource { Rtsp, Ros2 };
enum class CameraFeedState { Connecting, Live, Reconnecting, Waiting, Unavailable };

struct CameraFeedConfig {
  std::string robotId, cameraId;
  CameraFeedSource source{};
  std::string url, urlEnv;
  std::filesystem::path snapshot;
  std::string opticalFrame;
  std::chrono::milliseconds staleAfter{600}, retryAfter{500}, openTimeout{5000}, readTimeout{2000};
};

struct CameraFeedConfiguration { std::vector<CameraFeedConfig> feeds; };

struct CameraAcquisitionTime {
  enum class Clock { Ros, Unix } clock;
  std::int64_t nanoseconds{};
};

struct LiveCameraFrame {
  std::uint64_t serial{};
  std::uint32_t width{}, height{}, previewWidth{}, previewHeight{};
  std::vector<std::uint8_t> rgba;
  std::optional<std::int64_t> pts;
  std::optional<TimeBase> timeBase;
  std::optional<CameraAcquisitionTime> acquisition;
  std::optional<std::uint64_t> adapterReceiveUnixNs;
  std::chrono::steady_clock::time_point received;
  std::chrono::system_clock::time_point receivedWall;
  bool receiveIsPacket{};
  std::string opticalFrame, calibrationId;
  std::optional<VideoHardwareInfo> decodeHardware;
  // Display width / height of the source image, independent of preview size. Zero means unknown.
  double displayAspectRatio{};
  VideoSampleAspectRatio sampleAspectRatio;
};

struct CameraFeedSnapshot {
  std::string robotId, cameraId;
  CameraFeedSource source{};
  CameraFeedState state{CameraFeedState::Connecting};
  std::shared_ptr<const LiveCameraFrame> frame;
  std::uint64_t frames{}, previewDrops{}, generation{}, reconnects{};
  std::uint64_t acquisitionClockSteps{};
  std::optional<std::uint64_t> sourceDrops;
  std::optional<double> ageMs;
  bool stale{true};
  std::string detail;
};

struct CameraH264Packet;
struct RosCameraSnapshot;

// Archive observers consume unscaled frames or compatible encoded access
// units on the owning feed worker. The preview always keeps its own slot.
class CameraFeedObserver {
 public:
  virtual ~CameraFeedObserver() = default;
  [[nodiscard]] virtual bool wantsPackets(std::size_t feed) const noexcept = 0;
  virtual void onPacket(std::size_t feed, CameraH264Packet&& packet) noexcept = 0;
  virtual void onFrame(std::size_t feed, const LiveCameraFrame& frame, std::span<const std::uint8_t> rgba,
                       const RosCameraSnapshot* snapshot) noexcept = 0;
  virtual void onDiscontinuity(std::size_t feed) noexcept = 0;
};

[[nodiscard]] CameraFeedConfiguration readCameraFeedConfiguration(const std::filesystem::path& path);
[[nodiscard]] std::string_view cameraFeedStateName(CameraFeedState state) noexcept;
[[nodiscard]] nlohmann::json cameraFeedTelemetry(const CameraFeedSnapshot& snapshot);

// One worker and one immutable latest-frame slot per explicitly configured
// camera. Snapshot and acknowledgement are independent of acquisition.
class LiveCameraFeeds {
 public:
  explicit LiveCameraFeeds(const CameraFeedConfiguration& configuration,
                           std::shared_ptr<CameraFeedObserver> observer = {}, bool enabled = true);
  ~LiveCameraFeeds();
  LiveCameraFeeds(const LiveCameraFeeds&) = delete;
  LiveCameraFeeds& operator=(const LiveCameraFeeds&) = delete;

  [[nodiscard]] std::vector<CameraFeedSnapshot> snapshots() const;
  void acknowledge(std::size_t feed, std::uint64_t serial);
  void setEnabled(std::size_t feed, bool enabled);
  void reconnect(std::size_t feed);
  // Cancel all feed operations without waiting for decoder teardown.
  void requestStop() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video
