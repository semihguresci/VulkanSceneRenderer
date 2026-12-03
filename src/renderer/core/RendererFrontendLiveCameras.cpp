#include "Container/renderer/core/RendererFrontend.h"

#include "VideoFramePreview.h"

#include "Container/app/AppConfig.h"
#include "Container/media/CameraArchivePlayback.h"
#include "Container/media/LiveCameraFeeds.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/CameraWorkspaceControls.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SwapChainManager.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace container::renderer {
namespace {

using video::CameraArchivePlayback;
using video::CameraSessionReader;
using video::CameraTimelineStatus;
using video::LiveCameraFrame;
using video::PlaybackStatus;
using video::VideoPlayback;
using Action = ui::CameraWorkspaceAction;
using Source = ui::CameraWorkspaceSource;
using TileId = std::uint64_t;
using Tick = std::int64_t;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;
constexpr std::size_t maxTiles = 8;

template<class Value> Json optionalJson(const std::optional<Value>& value) {
  return value ? Json(*value) : Json(nullptr);
}

std::string_view sourceName(Source source) {
  switch (source) {
    case Source::Live: return "live";
    case Source::File: return "file";
    case Source::Archive: return "archive";
  }
  return "unknown";
}

std::string_view statusName(PlaybackStatus status) {
  switch (status) {
    case PlaybackStatus::Idle: return "Ready";
    case PlaybackStatus::Opening: return "Opening";
    case PlaybackStatus::Paused: return "Paused";
    case PlaybackStatus::Playing: return "Playing";
    case PlaybackStatus::Seeking: return "Buffering";
    case PlaybackStatus::Ended: return "Ended";
    case PlaybackStatus::Failed: return "Playback error";
    case PlaybackStatus::Unavailable: return "Decoder unavailable";
  }
  return "Unknown";
}

std::string_view availabilityName(CameraTimelineStatus status) {
  switch (status) {
    case CameraTimelineStatus::Empty: return "No recorded frames";
    case CameraTimelineStatus::Unsynchronized: return "Unsynchronized";
    case CameraTimelineStatus::NotStarted: return "Track not started";
    case CameraTimelineStatus::Available: return "Available";
    case CameraTimelineStatus::Gap: return "Gap";
    case CameraTimelineStatus::Ended: return "Track ended";
  }
  return "Unknown";
}

std::string_view liveStatusName(video::CameraFeedState status) {
  switch (status) {
    case video::CameraFeedState::Connecting: return "Connecting";
    case video::CameraFeedState::Live: return "Live";
    case video::CameraFeedState::Reconnecting: return "Reconnecting";
    case video::CameraFeedState::Waiting: return "Waiting";
    case video::CameraFeedState::Unavailable: return "Unavailable";
  }
  return "Unknown";
}

std::optional<Tick> integralTime(long double value) {
  if (!std::isfinite(value) || value <= static_cast<long double>((std::numeric_limits<Tick>::min)()) ||
      value >= static_cast<long double>((std::numeric_limits<Tick>::max)())) return {};
  return std::llround(value);
}

std::optional<Tick> nanosFromPts(std::optional<Tick> pts, video::TimeBase clock) {
  if (!pts || clock.numerator <= 0 || clock.denominator <= 0) return {};
  return integralTime(static_cast<long double>(*pts) * 1'000'000'000 * clock.numerator / clock.denominator);
}

std::optional<Tick> ptsFromNanos(Tick ns, video::TimeBase clock) {
  if (clock.numerator <= 0 || clock.denominator <= 0) return {};
  return integralTime(static_cast<long double>(ns) * clock.denominator / (1'000'000'000.0L * clock.numerator));
}

std::optional<Tick> mapAcquisition(Tick value, video::CameraSessionClockAnchor clock) {
  constexpr auto low = (std::numeric_limits<Tick>::min)();
  constexpr auto high = (std::numeric_limits<Tick>::max)();
  const auto base = clock.sourceAnchorNs;
  if ((base > 0 && value < low + base) || (base < 0 && value > high + base)) return {};
  const auto relative = value - base;
  const auto anchor = clock.sessionAnchorNs;
  if ((anchor > 0 && relative > high - anchor) || (anchor < 0 && relative < low - anchor)) return {};
  return relative + anchor;
}

double differenceMs(Tick a, Tick b) {
  const auto magnitude = a >= b ? std::uint64_t(a) - std::uint64_t(b) : std::uint64_t(b) - std::uint64_t(a);
  return (a >= b ? 1.0 : -1.0) * (static_cast<double>(magnitude) / 1'000'000.0);
}

struct Tile {
  TileId id{};
  Source source{};
  std::size_t index{};
  std::string robot, camera;
  std::unique_ptr<VideoPlayback> file;
  std::unique_ptr<CameraArchivePlayback> archive;
  std::shared_ptr<const LiveCameraFrame> held;
  bool follow{};
  std::optional<Tick> lastFollow;
  ui::CameraWorkspaceTileView view;
  std::uint64_t serial{}, presented{}, displayedFrames{};
  std::optional<Clock::time_point> firstPresentation, lastPresentation;
  std::optional<std::array<std::uint8_t, 3>> center, presentedCenter;
  std::optional<std::uint64_t> frameId, presentedFrameId;
  std::optional<Tick> presentedTime, presentedSessionTime, intervalEnd;
  bool drawn{};
  std::size_t retainedBytes{};
  std::optional<double> lateMs;
};

// Let cancellable file IO and decoder destructors retire away from the render
// loop. Keep the queue bounded even during rapid add/remove operations.
class RetiredPlayers {
 public:
  RetiredPlayers() : thread_([this](std::stop_token stop) { run(stop); }) {}
  ~RetiredPlayers() { thread_.request_stop(); wake_.notify_all(); }

  bool hasRoom(std::size_t count) const { return inFlight_.load(std::memory_order_relaxed) + count <= maxTiles; }
  std::size_t pending() const { return inFlight_.load(std::memory_order_relaxed); }

  void push(std::unique_ptr<Tile> tile) {
    if (tile->file) tile->file->close();
    if (tile->archive) tile->archive->close();
    {
      const std::lock_guard lock(mutex_);
      queue_.push_back(std::move(tile));
      inFlight_.fetch_add(1, std::memory_order_relaxed);
    }
    wake_.notify_one();
  }

 private:
  void run(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (wake_.wait(lock, stop, [&] { return !queue_.empty(); })) {
      auto tile = std::move(queue_.front());
      queue_.pop_front();
      lock.unlock();
      tile.reset();
      inFlight_.fetch_sub(1, std::memory_order_relaxed);
      lock.lock();
    }
  }

  std::mutex mutex_;
  std::condition_variable_any wake_;
  std::deque<std::unique_ptr<Tile>> queue_;
  std::atomic<std::size_t> inFlight_{};
  std::jthread thread_;
};

struct CatalogLoad {
  explicit CatalogLoad(std::filesystem::path path) : worker([this, path = std::move(path)] {
    try { catalog = std::make_shared<const CameraSessionReader>(path); }
    catch (const std::exception& failure) { error = failure.what(); }
    finished.store(true, std::memory_order_release);
  }) {}

  std::atomic<bool> finished{};
  std::shared_ptr<const CameraSessionReader> catalog;
  std::string error;
  std::jthread worker;
};

struct GroupClock {
  bool available{}, playing{};
  Tick start{}, end{}, cursor{}, anchor{};
  double speed{1.0};
  Clock::time_point anchorAt{};

  void seek(Tick time, Clock::time_point now) {
    cursor = anchor = std::clamp(time, start, end);
    anchorAt = now;
  }

  void tick(Clock::time_point now) {
    if (!playing) return;
    const auto elapsed = std::chrono::duration<long double, std::nano>(now - anchorAt).count();
    const auto offset = integralTime(elapsed * speed);
    const auto remaining = std::uint64_t(end) - std::uint64_t(anchor);
    if (!offset || std::uint64_t(*offset) >= remaining) {
      cursor = end;
      playing = false;
    } else cursor = anchor + *offset;
  }

  void toggle(Clock::time_point now) {
    if (!available) return;
    tick(now);
    if (playing) playing = false;
    else {
      seek(cursor < end ? cursor : start, now);
      playing = true;
    }
  }

  void setSpeed(double value, Clock::time_point now) {
    tick(now);
    seek(cursor, now);
    speed = std::clamp(value, 0.125, 8.0);
  }
};

struct Surface {
  std::shared_ptr<const LiveCameraFrame> live;
  std::shared_ptr<const video::VideoFrame> recorded;
  std::uint32_t width{}, height{};
  std::uint64_t serial{};

  std::span<const std::uint8_t> pixels() const {
    if (live) return live->rgba;
    if (recorded) return recorded->rgba;
    return {};
  }
};

void observePresentation(Tile& tile, Clock::time_point now) {
  if (!tile.drawn || !tile.serial || tile.presented == tile.serial) return;
  tile.presented = tile.serial;
  ++tile.displayedFrames;
  if (!tile.firstPresentation) tile.firstPresentation = now;
  tile.lastPresentation = now;
  tile.presentedCenter = tile.center;
  tile.presentedFrameId = tile.frameId;
  tile.presentedTime = tile.view.frameTimeNs;
  tile.presentedSessionTime = tile.view.sessionTimeNs;
}

} // namespace

struct RendererFrontend::LiveCamerasState {
  using FrameSlots = std::map<TileId, std::unique_ptr<VideoPreviewSlot>>;

  explicit LiveCamerasState(const app::AppConfig& config) {
    if (config.liveCameras) {
      cameras = std::make_unique<video::LiveCameraFeeds>(*config.liveCameras);
      liveConfig = config.liveCameras;
      for (std::size_t index = 0; index < liveConfig->feeds.size(); ++index) addLive(index);
    }
    if (!config.cameraSessionPath.empty()) beginSession(config.cameraSessionPath);
  }

  ui::CameraWorkspaceControls controls;
  std::unique_ptr<video::LiveCameraFeeds> cameras;
  std::shared_ptr<const video::CameraFeedConfiguration> liveConfig;
  std::shared_ptr<const CameraSessionReader> catalog;
  std::unique_ptr<CatalogLoad> loader;
  std::vector<std::unique_ptr<Tile>> tiles;
  RetiredPlayers retired;
  std::deque<FrameSlots> frameSlots;
  GroupClock group;
  TileId nextId{1};
  std::string message;

  [[nodiscard]] Tile* find(TileId id) const {
    const auto match = std::ranges::find_if(tiles, [id](const auto& tile) { return tile->id == id; });
    return match == tiles.end() ? nullptr : match->get();
  }

  [[nodiscard]] Tile* find(Source source, std::size_t index) const {
    const auto match = std::ranges::find_if(tiles, [=](const auto& tile) { return tile->source == source && tile->index == index; });
    return match == tiles.end() ? nullptr : match->get();
  }

  [[nodiscard]] bool room() {
    if (tiles.size() < maxTiles) return true;
    message = "Remove a camera tile to add another source.";
    return false;
  }

  void addLive(std::size_t index) {
    if (!cameras || index >= liveConfig->feeds.size() || find(Source::Live, index) || !room()) return;
    const auto& spec = liveConfig->feeds[index];
    auto tile = std::make_unique<Tile>();
    tile->id = nextId++;
    tile->source = Source::Live;
    tile->index = index;
    tile->robot = spec.robotId;
    tile->camera = spec.cameraId;
    tiles.push_back(std::move(tile));
    cameras->setEnabled(index, true);
    message.clear();
  }

  void addFile(std::filesystem::path path) {
    if (path.empty() || !room()) return;
    auto tile = std::make_unique<Tile>();
    tile->id = nextId++;
    tile->source = Source::File;
    tile->robot = "Local recording";
    tile->camera = util::pathToUtf8(path.filename());
    tile->file = std::make_unique<VideoPlayback>(true);
    tile->file->open(std::move(path));
    tiles.push_back(std::move(tile));
    message.clear();
  }

  void addArchive(std::size_t index) {
    if (!catalog || index >= catalog->tracks().size() || find(Source::Archive, index) || !room()) return;
    const auto& track = catalog->tracks()[index];
    auto tile = std::make_unique<Tile>();
    tile->id = nextId++;
    tile->source = Source::Archive;
    tile->index = index;
    tile->robot = track.id.robotId;
    tile->camera = track.id.cameraId;
    tile->archive = std::make_unique<CameraArchivePlayback>();
    tile->archive->open(catalog, index);
    tile->follow = track.firstSessionNs.has_value();
    tiles.push_back(std::move(tile));
    message.clear();
  }

  void remove(TileId id) {
    const auto it = std::ranges::find_if(tiles, [id](const auto& tile) { return tile->id == id; });
    if (it == tiles.end()) return;
    if ((*it)->source == Source::Live) cameras->setEnabled((*it)->index, false);
    else {
      if (!retired.hasRoom(1)) { message = "Camera decoders are closing. Try removing the tile again shortly."; return; }
      retired.push(std::move(*it));
    }
    tiles.erase(it);
    message.clear();
  }

  void beginSession(std::filesystem::path path) {
    if (path.empty() || loader) return;
    loader = std::make_unique<CatalogLoad>(std::move(path));
    message.clear();
  }

  void pollSession(Clock::time_point now) {
    if (!loader || !loader->finished.load(std::memory_order_acquire)) return;
    if (!loader->catalog) {
      message = loader->error.empty() ? "Could not open the camera session." : loader->error;
      loader.reset();
      return;
    }
    const auto oldArchiveCount = std::ranges::count_if(tiles, [](const auto& tile) { return tile->source == Source::Archive; });
    if (!retired.hasRoom(static_cast<std::size_t>(oldArchiveCount))) return;
    for (auto& tile : tiles) {
      tile->follow = false;
      if (tile->source == Source::Archive) retired.push(std::move(tile));
    }
    std::erase(tiles, nullptr);
    catalog = std::move(loader->catalog);
    loader.reset();
    group = {};
    for (const auto& track : catalog->tracks()) {
      if (!track.firstSessionNs || !track.endSessionNs) continue;
      group.start = group.available ? std::min(group.start, *track.firstSessionNs) : *track.firstSessionNs;
      group.end = group.available ? std::max(group.end, *track.endSessionNs) : *track.endSessionNs;
      group.available = true;
    }
    group.seek(group.start, now);
    for (std::size_t index = 0; index < catalog->tracks().size() && tiles.size() < maxTiles; ++index) addArchive(index);
  }

  std::optional<video::CameraSessionClockAnchor> liveClock(const Tile& tile) const {
    if (!group.available) return {};
    for (const auto& track : catalog->tracks()) {
      if (track.id.robotId != tile.robot || track.id.cameraId != tile.camera) continue;
      const auto source = liveConfig->feeds[tile.index].source;
      const auto expected = source == video::CameraFeedSource::Ros2 ? video::CameraSessionClockDomain::Ros : video::CameraSessionClockDomain::Rtcp;
      if (track.clock.domain == expected) return track.clock;
    }
    return {};
  }

  void apply(ui::CameraWorkspaceRequest request, Clock::time_point now) {
    switch (request.action) {
      case Action::AddLive: addLive(request.index); return;
      case Action::OpenFile: addFile(std::move(request.path)); return;
      case Action::OpenSession: beginSession(std::move(request.path)); return;
      case Action::AddArchive: addArchive(request.index); return;
      case Action::Remove: remove(request.tile); return;
      case Action::GroupToggle: group.toggle(now); return;
      case Action::GroupSeek: if (group.available) group.seek(request.timeNs, now); return;
      case Action::GroupSpeed: if (std::isfinite(request.speed)) group.setSpeed(request.speed, now); return;
      default: break;
    }
    auto* tile = find(request.tile);
    if (!tile) return;
    if (request.action == Action::FollowSession) {
      if (tile->source == Source::Live && liveClock(*tile)) tile->follow = request.enabled;
      if (tile->archive && catalog->tracks()[tile->index].firstSessionNs) {
        tile->follow = request.enabled;
        tile->lastFollow.reset();
        if (!tile->follow) {
          const auto state = tile->archive->snapshot();
          tile->archive->seekMedia(state.index && state.index->mediaNs ? *state.index->mediaNs : 0);
        }
      }
      return;
    }
    if (tile->source == Source::Live) {
      if (request.action == Action::HoldLive) tile->held = cameras->snapshots()[tile->index].frame;
      if (request.action == Action::ReturnToLive || request.action == Action::Reconnect) tile->held.reset();
      if (request.action == Action::Reconnect) cameras->reconnect(tile->index);
    } else if (tile->file) {
      switch (request.action) {
        case Action::TogglePlay: tile->file->togglePlayback(); break;
        case Action::Previous: tile->file->stepBackward(); break;
        case Action::Next: tile->file->stepForward(); break;
        case Action::Speed: tile->file->setSpeed(request.speed); break;
        case Action::Seek: {
          const auto state = tile->file->snapshot();
          if (state.description) {
            if (const auto pts = ptsFromNanos(request.timeNs, state.description->timeBase)) tile->file->seek(*pts);
          }
          break;
        }
        default: break;
      }
    } else if (tile->archive && !tile->follow) {
      switch (request.action) {
        case Action::TogglePlay: tile->archive->togglePlayback(); break;
        case Action::Previous: tile->archive->stepBackward(); break;
        case Action::Next: tile->archive->stepForward(); break;
        case Action::Speed: tile->archive->setSpeed(request.speed); break;
        case Action::Seek: tile->archive->seekMedia(request.timeNs); break;
        default: break;
      }
    }
  }

  ui::CameraWorkspaceView workspaceView() const {
    ui::CameraWorkspaceView result;
    result.sessionLoading = bool(loader);
    result.sessionAvailable = group.available;
    result.groupPlaying = group.playing;
    result.groupTimeNs = group.cursor;
    result.groupStartNs = group.start;
    result.groupEndNs = group.end;
    result.groupSpeed = group.speed;
    result.message = message;
    if (liveConfig) {
      for (std::size_t index = 0; index < liveConfig->feeds.size(); ++index) {
        const auto& spec = liveConfig->feeds[index];
        result.liveOptions.push_back({index, std::format("{} / {}", spec.robotId, spec.cameraId), bool(find(Source::Live, index))});
      }
    }
    if (catalog) {
      for (std::size_t index = 0; index < catalog->tracks().size(); ++index) {
        const auto& spec = catalog->tracks()[index];
        result.archiveOptions.push_back({index, std::format("{} / {}", spec.id.robotId, spec.id.cameraId), bool(find(Source::Archive, index))});
      }
    }
    return result;
  }

  Surface refresh(Tile& tile, const std::vector<video::CameraFeedSnapshot>& live, Clock::time_point now) {
    Surface surface;
    tile.view = {};
    auto& view = tile.view;
    view.id = tile.id;
    view.source = tile.source;
    view.robotId = tile.robot;
    view.cameraId = tile.camera;
    view.followsSession = tile.follow;
    tile.center.reset();
    tile.frameId.reset();
    tile.intervalEnd.reset();
    tile.lateMs.reset();
    tile.drawn = false;
    if (tile.source == Source::Live) {
      const auto& feed = live.at(tile.index);
      const auto mapping = liveClock(tile);
      view.sessionEligible = mapping.has_value();
      view.liveHeld = bool(tile.held);
      view.status = tile.held ? "Held" : feed.stale && feed.frame ? "Stale" : liveStatusName(feed.state);
      view.detail = feed.detail;
      surface.live = tile.held ? tile.held : feed.frame;
      if (const auto& frame = surface.live) {
        view.ageMs = std::max(0.0, std::chrono::duration<double, std::milli>(now - frame->received).count());
        if (frame->timeBase) view.frameTimeNs = nanosFromPts(frame->pts, *frame->timeBase);
        if (!view.frameTimeNs && frame->acquisition) view.frameTimeNs = frame->acquisition->nanoseconds;
        if (mapping && frame->acquisition) view.sessionTimeNs = mapAcquisition(frame->acquisition->nanoseconds, *mapping);
        if (tile.follow && view.sessionTimeNs) view.skewMs = differenceMs(*view.sessionTimeNs, group.cursor);
        tile.lateMs = view.skewMs ? std::optional{std::max(0.0, -*view.skewMs)} : view.ageMs;
        view.streamDetails = std::format("{} × {} · {}\nFrames {} · Unseen {}\nGeneration {} · Reconnects {}",
            frame->width, frame->height, feed.source == video::CameraFeedSource::Rtsp ? "RTSP / TCP" : "ROS 2 RGB",
            feed.frames, feed.previewDrops, feed.generation, feed.reconnects);
        if (frame->pts && frame->timeBase)
          view.streamDetails += std::format("\nPTS {} · {}/{} s per tick", *frame->pts,
              frame->timeBase->numerator, frame->timeBase->denominator);
        if (!frame->opticalFrame.empty()) view.streamDetails += "\nOptical frame " + frame->opticalFrame;
        if (!frame->calibrationId.empty()) view.streamDetails += "\nCalibration " + frame->calibrationId;
        surface.width = frame->previewWidth;
        surface.height = frame->previewHeight;
        surface.serial = frame->serial;
      }
    } else if (tile.file) {
      const auto snapshot = tile.file->snapshot();
      view.status = statusName(snapshot.status);
      view.detail = snapshot.message;
      view.playing = snapshot.status == PlaybackStatus::Playing;
      view.speed = snapshot.speed;
      view.canSeek = bool(snapshot.description);
      surface.recorded = snapshot.frame;
      surface.serial = snapshot.frameSerial;
      if (snapshot.description) {
        view.requestedTimeNs = nanosFromPts(snapshot.requestedPts, snapshot.description->timeBase);
        if (surface.recorded) view.frameTimeNs = nanosFromPts(surface.recorded->pts, snapshot.description->timeBase);
        view.streamDetails = std::format("{} × {} · {} · {}\nTime base {}/{} s per tick", snapshot.description->width,
            snapshot.description->height, snapshot.description->codec, snapshot.description->container,
            snapshot.description->timeBase.numerator, snapshot.description->timeBase.denominator);
      }
      if (view.requestedTimeNs && view.frameTimeNs) tile.lateMs = std::max(0.0, differenceMs(*view.requestedTimeNs, *view.frameTimeNs));
    } else if (tile.archive) {
      const auto& track = catalog->tracks()[tile.index];
      if (tile.follow && tile.lastFollow != group.cursor) {
        tile.lastFollow = group.cursor;
        tile.archive->follow(group.cursor);
      }
      const auto snapshot = tile.archive->snapshot();
      view.sessionEligible = track.firstSessionNs.has_value();
      view.canSeek = !tile.follow && track.mediaEndNs.has_value();
      view.speed = snapshot.speed;
      view.playing = snapshot.status == PlaybackStatus::Playing;
      view.detail = snapshot.message;
      view.status = statusName(snapshot.status);
      if (tile.follow && snapshot.status != PlaybackStatus::Failed && snapshot.status != PlaybackStatus::Unavailable &&
          snapshot.availability != CameraTimelineStatus::Available && snapshot.availability != CameraTimelineStatus::Empty)
        view.status = availabilityName(snapshot.availability);
      if (!view.sessionEligible && snapshot.frame) view.status = "Unsynchronized";
      view.requestedTimeNs = tile.follow ? std::optional{group.cursor} : snapshot.requestedMediaNs;
      // When crossing a declared gap, never keep drawing the old segment
      // while waiting for the tile's worker to observe the new request.
      const auto target = tile.follow ? catalog->at(tile.index, group.cursor) : video::CameraSessionTimelineSample{};
      if (tile.follow && target.status != CameraTimelineStatus::Available && snapshot.status != PlaybackStatus::Failed &&
          snapshot.status != PlaybackStatus::Unavailable) {
        view.status = availabilityName(target.status);
      } else {
        surface.recorded = snapshot.frame;
        surface.serial = snapshot.frameSerial;
      }
      if (surface.recorded && snapshot.index) {
        tile.frameId = snapshot.index->frameId;
        view.frameTimeNs = snapshot.index->mediaNs;
        view.sessionTimeNs = snapshot.index->sessionNs;
        tile.intervalEnd = snapshot.index->sessionEndNs;
        if (tile.follow && view.sessionTimeNs) view.skewMs = differenceMs(*view.sessionTimeNs, group.cursor);
        if (tile.follow && tile.intervalEnd) tile.lateMs = std::max(0.0, differenceMs(group.cursor, *tile.intervalEnd));
        if (tile.follow && target.frame && target.frame->frameIndex != snapshot.index->frameIndex &&
            snapshot.status != PlaybackStatus::Failed) view.status = "Buffering";
      }
    }
    view.sessionUnavailable = group.available && tile.source != Source::Archive && !view.sessionTimeNs;
    if (surface.recorded) {
      surface.width = surface.recorded->width;
      surface.height = surface.recorded->height;
      view.rotationDegrees = surface.recorded->rotationDegrees;
    }
    view.width = surface.width;
    view.height = surface.height;
    const auto pixels = surface.pixels();
    tile.serial = surface.serial;
    tile.retainedBytes = pixels.size();
    if (tile.held && live.at(tile.index).frame && live.at(tile.index).frame != tile.held)
      tile.retainedBytes += live.at(tile.index).frame->rgba.size();
    if (!pixels.empty() && surface.width && surface.height) {
      const auto offset = (std::size_t(surface.height / 2) * surface.width + surface.width / 2) * 4;
      tile.center = std::array{pixels[offset], pixels[offset + 1], pixels[offset + 2]};
    }
    return surface;
  }

  void telemetry(Json& json) const {
    if (cameras) {
      auto feeds = Json::array();
      const auto snapshots = cameras->snapshots();
      for (std::size_t index = 0; index < snapshots.size(); ++index) {
        auto row = video::cameraFeedTelemetry(snapshots[index]);
        const auto* tile = find(Source::Live, index);
        row["presentedSerial"] = tile ? tile->presented : 0;
        feeds.push_back(std::move(row));
      }
      json["liveCameras"] = std::move(feeds);
    }
    auto rows = Json::array();
    std::uint64_t gpuBytes{};
    std::size_t rgbaBytes{};
    std::map<TileId, std::uint64_t> allocations;
    for (const auto& buffers : frameSlots) {
      for (const auto& [id, slot] : buffers) {
        if (!slot) continue;
        gpuBytes += slot->allocationBytes;
        allocations[id] += slot->allocationBytes;
      }
    }
    for (const auto& tile : tiles) {
      rgbaBytes += tile->retainedBytes;
      const auto rate = tile->displayedFrames > 1 && tile->lastPresentation > tile->firstPresentation
          ? static_cast<double>(tile->displayedFrames - 1) /
                std::chrono::duration<double>(*tile->lastPresentation - *tile->firstPresentation).count() : 0.0;
      rows.push_back({{"id", tile->id}, {"source", sourceName(tile->source)}, {"robotId", tile->robot}, {"cameraId", tile->camera},
          {"status", tile->view.status}, {"detail", tile->view.detail}, {"visible", tile->drawn}, {"followsSession", tile->follow},
          {"sessionUnavailable", tile->view.sessionUnavailable},
          {"playing", tile->view.playing}, {"liveHeld", tile->view.liveHeld}, {"speed", tile->view.speed},
          {"presentedSerial", tile->presented}, {"presentedFrames", tile->displayedFrames}, {"presentationFps", rate},
          {"frameId", tile->drawn ? optionalJson(tile->presentedFrameId) : Json(nullptr)},
          {"frameTimeNs", tile->drawn ? optionalJson(tile->presentedTime) : Json(nullptr)},
          {"sessionTimeNs", tile->drawn ? optionalJson(tile->presentedSessionTime) : Json(nullptr)},
          {"requestedTimeNs", optionalJson(tile->view.requestedTimeNs)},
          {"ageMs", optionalJson(tile->view.ageMs)}, {"skewMs", optionalJson(tile->view.skewMs)}, {"latenessMs", optionalJson(tile->lateMs)},
          {"gpuBytes", allocations[tile->id]}, {"retainedRgbaBytes", tile->retainedBytes},
          {"centerRgb", tile->drawn ? optionalJson(tile->presentedCenter) : Json(nullptr)},
          {"width", tile->view.width}, {"height", tile->view.height}, {"rotationDegrees", tile->view.rotationDegrees}});
    }
    json["cameraPlayer"] = {{"tileCount", tiles.size()}, {"columns", controls.columns()},
        {"pinnedTile", optionalJson(controls.pinnedTile())}, {"gpuBytes", gpuBytes}, {"retainedRgbaBytes", rgbaBytes},
        {"decodersClosing", retired.pending()}, {"session", {{"loaded", bool(catalog)}, {"cursorNs", group.cursor},
        {"playing", group.playing}, {"speed", group.speed}}}, {"tiles", std::move(rows)}};
  }
};

void RendererFrontend::retireLiveCameraResources() {
  // The caller retired all submissions before resetting the ImGui backend.
  if (liveCameras_) liveCameras_->frameSlots.clear();
}

void RendererFrontend::drawLiveCameras() {
  auto* gui = subs_.guiManager.get();
  if (!gui) return;
  if (!liveCameras_ && (svc_.config.liveCameras || !svc_.config.cameraSessionPath.empty() || gui->liveCamerasVisible())) {
    liveCameras_ = std::make_shared<LiveCamerasState>(svc_.config);
    gui->setLiveCamerasVisible(true);
  }
  if (!liveCameras_) return;
  auto& state = *liveCameras_;
  const auto now = Clock::now();
  state.pollSession(now);
  state.group.tick(now);
  if (state.frameSlots.empty()) state.frameSlots.resize(svc_.config.maxFramesInFlight);
  auto& slots = state.frameSlots.at(frame_.currentFrame);
  if (!gui->liveCamerasVisible()) {
    slots.clear();
    for (auto& tile : state.tiles) tile->drawn = false;
    return;
  }

  auto view = state.workspaceView();
  const auto pinned = state.controls.pinnedTile();
  const bool pinActive = pinned && state.find(*pinned);
  // Only this frame slot's fence has retired. Other slots remain alive until
  // their respective fences are waited on in later draw calls.
  std::erase_if(slots, [&](const auto& entry) { return !state.find(entry.first) || (pinActive && entry.first != *pinned); });
  for (auto& [_, slot] : slots) if (slot) slot->pendingSerial = 0;
  const auto live = state.cameras ? state.cameras->snapshots() : std::vector<video::CameraFeedSnapshot>{};
  const auto format = svc_.swapChainManager.needsShaderSrgbEncoding()
      ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_SRGB;
  for (const auto& owner : state.tiles) {
    auto& tile = *owner;
    const auto surface = state.refresh(tile, live, now);
    if (surface.serial && !surface.pixels().empty() && (!pinActive || tile.id == *pinned)) {
      try {
        auto& slot = slots[tile.id];
        stageVideoPreview(slot, svc_.ctx.deviceWrapper->device(), *svc_.allocationManager.memoryManager(),
                          format, {surface.width, surface.height}, surface.pixels(), surface.serial);
        tile.view.textureId = reinterpret_cast<ImTextureID>(slot->descriptor);
      } catch (const std::exception&) {
        tile.view.status = "Preview upload failed";
      }
    }
    view.tiles.push_back(tile.view);
  }
  bool open = true;
  state.controls.draw(view, open, gui->consumeLiveCamerasFocus());
  for (const auto id : state.controls.drawnTiles()) if (auto* tile = state.find(id)) tile->drawn = true;
  if (!open) gui->setLiveCamerasVisible(false);
  for (auto& request : state.controls.consumeRequests()) {
    try { state.apply(std::move(request), now); }
    catch (const std::exception& error) { state.message = error.what(); }
  }
}

void RendererFrontend::attachLiveCameraUploads(FrameRecordParams& params) {
  if (!liveCameras_ || params.runtime.frameSlot >= liveCameras_->frameSlots.size()) return;
  const auto* slots = &liveCameras_->frameSlots[params.runtime.frameSlot];
  if (std::ranges::none_of(*slots, [](const auto& entry) { return entry.second && entry.second->pendingSerial; })) return;
  auto previous = std::move(params.lifecycle.afterCommandBufferBegin);
  params.lifecycle.afterCommandBufferBegin =
      [slots, previous = std::move(previous)](VkCommandBuffer command, const FrameRecordParams& frame) {
        if (previous) previous(command, frame);
        for (const auto& [_, slot] : *slots) if (slot && slot->pendingSerial) slot->recordUpload(command);
      };
}

void RendererFrontend::commitLiveCameraUploads() {
  if (!liveCameras_ || frame_.currentFrame >= liveCameras_->frameSlots.size()) return;
  auto& state = *liveCameras_;
  const auto now = Clock::now();
  for (const auto& [id, slot] : state.frameSlots[frame_.currentFrame]) {
    if (!slot) continue;
    if (slot->pendingSerial) slot->uploadedSerial = std::exchange(slot->pendingSerial, 0);
    const auto tile = state.find(id);
    if (!tile || tile->serial != slot->uploadedSerial) continue;
    observePresentation(*tile, now);
    if (tile->source == Source::Live && tile->drawn) state.cameras->acknowledge(tile->index, tile->serial);
  }
}

void RendererFrontend::appendLiveCameraTelemetry(Json& json) const {
  if (liveCameras_) liveCameras_->telemetry(json);
}

} // namespace container::renderer
