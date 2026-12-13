#include "Container/renderer/core/RendererFrontend.h"

#include "ReviewCameraMedia.h"
#include "VideoFramePreview.h"

#include "Container/app/AppConfig.h"
#include "Container/media/CameraArchivePlayback.h"
#include "Container/media/LiveCameraFeeds.h"
#include "Container/media/VideoDisplayGeometry.h"
#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/utility/AllocationManager.h"
#include "Container/utility/CameraWorkspaceControls.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/ModelImportCancellation.h"
#include "Container/utility/Platform.h"
#include "Container/utility/ReviewInspectionEvidenceControls.h"
#include "Container/utility/SwapChainManager.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <set>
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
using CameraAsset = util::ReviewSceneAsset;
using AssetKind = util::ReviewSceneAssetKind;
using SavedLayout = util::ReviewCameraLayout;
using SavedTile = util::ReviewCameraTile;
using SavedSource = util::ReviewCameraSource;
using AssetStatus = util::ReviewProjectSourceStatus;
using CameraEvidence = ui::ReviewInspectionCameraEvidence;
using EvidenceStatus = ui::ReviewInspectionCameraStatus;
constexpr auto maxTiles = util::kMaxReviewCameraTiles;
constexpr auto missingFeed = (std::numeric_limits<std::size_t>::max)();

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

// Files and session media are hashed off the render thread. A replacement
// opens only after its complete inventory matches the recorded revision.
struct MediaLoad {
  enum class Mode { Open, Restore, Relink };

  explicit MediaLoad(std::filesystem::path path, Mode intent, bool session,
                     std::optional<CameraAsset> expected = {})
      : mode(intent), original(expected), worker([this, path = std::move(path), intent, session,
                              expected = std::move(expected)](std::stop_token stop) {
    try {
      if (intent == Mode::Restore) {
        if (!expected) throw std::invalid_argument("The saved recording reference is unavailable.");
        result = openReviewCameraAsset(*expected, stop);
      }
      else {
        result = prepareReviewCameraAsset(path, stop);
        const auto kind = session ? AssetKind::CameraSession : AssetKind::VideoFile;
        if (result->asset.kind != kind) throw std::invalid_argument("Choose the same type of recording.");
        if (expected) {
          revision = util::ReviewSceneAssetRevision(result->asset);
          if (util::ReviewSceneAssetRevision(*expected) != *revision)
            throw std::runtime_error("Replacement contents differ from the saved recording.");
          result->asset.id = expected->id;
        }
      }
      if (!revision) revision = util::ReviewSceneAssetRevision(result->asset);
    } catch (const std::exception& failure) {
      result.reset();
      revision.reset();
      error = failure.what();
      if (const auto* media = dynamic_cast<const ReviewCameraAssetUnavailable*>(&failure)) unavailable = media->status;
      // Committed intervals from an active recording remain available to the
      // live workspace. Portable projects require the finalized inventory.
      if (intent == Mode::Open && session && !stop.stop_requested()) {
        try {
          auto root = path.filename() == "session.json" ? path.parent_path() : path;
          auto candidate = std::make_shared<const CameraSessionReader>(root);
          if (!candidate->finalized()) activeRecording = std::move(candidate);
        } catch (const std::exception&) {
          // Keep the original open error for the requested source.
        }
      }
    }
    finished.store(true, std::memory_order_release);
  }) {}

  Mode mode;
  std::optional<CameraAsset> original;
  std::atomic<bool> finished{};
  std::optional<PreparedReviewCameraAsset> result;
  std::optional<util::ContentFingerprint> revision;
  std::shared_ptr<const CameraSessionReader> activeRecording;
  std::string error;
  AssetStatus unavailable{AssetStatus::Unreadable};
  std::jthread worker;
};

struct Tile {
  TileId id{};
  Source source{};
  std::size_t index{};
  std::string robot, camera;
  std::unique_ptr<VideoPlayback> file;
  std::unique_ptr<CameraArchivePlayback> archive;
  std::shared_ptr<const CameraSessionReader> evidenceCatalog;
  bool evidenceOnly{};
  std::optional<util::ReviewInspectionEvidence> evidenceLink;
  std::unique_ptr<MediaLoad> mediaJob;
  std::optional<CameraAsset> media;
  std::string mediaError;
  AssetStatus mediaUnavailable{AssetStatus::Unreadable};
  Tick positionNs{};
  std::optional<Tick> restorePosition;
  std::optional<Tick> fileSeekNs;
  double savedSpeed{1.0};
  std::shared_ptr<const LiveCameraFrame> held;
  bool follow{};
  bool restoreLastFrameAtEnd{};
  std::optional<Tick> lastFollow;
  ui::CameraWorkspaceTileView view;
  std::uint64_t serial{}, serialBase{}, presented{}, displayedFrames{};
  std::optional<Clock::time_point> firstPresentation, lastPresentation;
  std::optional<std::array<std::uint8_t, 3>> center, presentedCenter;
  std::optional<std::uint64_t> frameId, presentedFrameId;
  std::optional<video::CameraSessionFrameRef> archiveFrame, presentedArchiveFrame;
  std::optional<video::VideoHardwareInfo> decodeHardware, presentedHardware;
  std::optional<Tick> presentedTime, presentedSessionTime, intervalEnd;
  bool drawn{};
  std::size_t retainedBytes{};
  std::optional<double> lateMs;

  std::optional<Tick> playbackPosition(const video::PlaybackSnapshot& snapshot) const {
    if (snapshot.requestedPts && fileSeekNs) return fileSeekNs;
    return reviewCameraPlaybackTimeNs(snapshot);
  }

  struct PlaybackSavePosition {
    Tick time{};
    bool holdLastFrameAtEnd{};
  };

  PlaybackSavePosition positionForSave(bool samplePlayingPosition = false) const {
    if (file) return {playbackPosition(file->snapshot(samplePlayingPosition)).value_or(positionNs)};
    if (archive && !follow && !evidenceOnly) {
      const auto snapshot = archive->snapshot(samplePlayingPosition);
      if (snapshot.requestedMediaNs) return {*snapshot.requestedMediaNs};
      if (snapshot.playbackMediaNs) {
        const bool atEnd = snapshot.status == video::PlaybackStatus::Ended ||
            (snapshot.status == video::PlaybackStatus::Failed && snapshot.availability == CameraTimelineStatus::Ended);
        return {*snapshot.playbackMediaNs, atEnd};
      }
    }
    return {positionNs, !follow && restoreLastFrameAtEnd};
  }
};

struct EvidenceFileStamp {
  std::error_code error;
  std::filesystem::file_time_type modified;
  std::uintmax_t bytes{};
  bool operator==(const EvidenceFileStamp&) const = default;
};

using EvidenceFileStamps = std::vector<EvidenceFileStamp>;

EvidenceFileStamps evidenceFileStamps(const CameraAsset& asset, std::stop_token stop) {
  std::vector<EvidenceFileStamp> stamps;
  stamps.reserve(asset.dependencies.size() + 1);
  const auto inspect = [&](const std::filesystem::path& path) {
    util::checkModelImportCancellation(stop);
    auto& stamp = stamps.emplace_back();
    stamp.modified = std::filesystem::last_write_time(path, stamp.error);
    if (!stamp.error) stamp.bytes = std::filesystem::file_size(path, stamp.error);
  };
  inspect(asset.path);
  for (const auto& dependency : asset.dependencies) inspect(asset.path.parent_path() / dependency.path);
  return stamps;
}

EvidenceStatus evidenceFailure(AssetStatus status) {
  switch (status) {
    case AssetStatus::Missing: return EvidenceStatus::Missing;
    case AssetStatus::Changed: return EvidenceStatus::Changed;
    default: return EvidenceStatus::Unavailable;
  }
}

struct EvidenceVerification {
  EvidenceVerification(std::shared_ptr<const CameraAsset> expected,
                       std::shared_ptr<const EvidenceFileStamps> previous, bool computeRevision)
      : asset(std::move(expected)), worker([this, previous = std::move(previous), computeRevision](std::stop_token stop) {
    try {
      if (computeRevision) {
        revision = util::ReviewSceneAssetRevision(*asset);
        revisionReady.store(true, std::memory_order_release);
      }
      auto observed = evidenceFileStamps(*asset, stop);
      if (!previous || observed != *previous) {
        stamps = std::make_shared<const EvidenceFileStamps>(std::move(observed));
        inventoryChanged.store(true, std::memory_order_release);
        catalog = openReviewCameraAsset(*asset, stop).catalog;
        status = EvidenceStatus::Available;
      }
    } catch (const ReviewCameraAssetUnavailable& error) {
      status = evidenceFailure(error.status);
    } catch (const std::exception&) {
      status = EvidenceStatus::Unavailable;
    }
    finished.store(true, std::memory_order_release);
  }) {}

  std::shared_ptr<const CameraAsset> asset;
  std::shared_ptr<const EvidenceFileStamps> stamps;
  std::optional<util::ContentFingerprint> revision;
  std::shared_ptr<const CameraSessionReader> catalog;
  std::optional<EvidenceStatus> status;
  std::atomic<bool> revisionReady{};
  std::atomic<bool> inventoryChanged{};
  std::atomic<bool> finished{};
  std::jthread worker;
};

struct EvidenceCatalog {
  std::shared_ptr<const CameraAsset> asset;
  std::shared_ptr<const EvidenceFileStamps> stamps;
  std::optional<util::ContentFingerprint> revision;
  Clock::time_point checked{};
  std::uint64_t used{};
  std::unique_ptr<EvidenceVerification> verifying;
  std::shared_ptr<const CameraSessionReader> catalog;
  EvidenceStatus status{EvidenceStatus::Loading};
  std::string detail;

  void refresh(const CameraAsset& current, Clock::time_point now) {
    if (!asset || *asset != current) {
      if (verifying) verifying->worker.request_stop();
      asset = std::make_shared<const CameraAsset>(current);
      revision.reset();
      stamps.reset();
      catalog.reset();
      checked = {};
      status = EvidenceStatus::Loading;
      detail = "Verifying the recorded session.";
    }

    if (verifying && verifying->asset == asset && !revision &&
        verifying->revisionReady.load(std::memory_order_acquire))
      revision = verifying->revision;
    if (catalog && verifying && verifying->asset == asset &&
        verifying->inventoryChanged.load(std::memory_order_acquire)) {
      catalog.reset();
      status = EvidenceStatus::Loading;
      detail = "Re-verifying the recorded session.";
    }
    if (verifying && verifying->finished.load(std::memory_order_acquire)) {
      if (verifying->asset == asset) {
        checked = now;
        if (!revision) revision = std::move(verifying->revision);
        if (verifying->stamps) stamps = std::move(verifying->stamps);
        if (verifying->status) {
          catalog = std::move(verifying->catalog);
          status = *verifying->status;
          detail = catalog ? "" : "The saved recording could not be verified.";
        }
      }
      verifying.reset();
    }
    if (!verifying && (checked == Clock::time_point{} || now >= checked + std::chrono::seconds(1)))
      verifying = std::make_unique<EvidenceVerification>(asset, stamps, !revision);
  }
};

std::optional<std::size_t> evidenceTrack(const CameraSessionReader& catalog, const util::ReviewInspectionEvidence& link) {
  const auto tracks = catalog.tracks();
  const video::CameraSessionTrackId identity{link.robotId, link.cameraId};
  const auto track = std::ranges::find(tracks, identity, &video::CameraSessionTrackInfo::id);
  if (track == tracks.end()) return {};
  return static_cast<std::size_t>(track - tracks.begin());
}

video::CameraSessionTimelineSample evidenceSample(const CameraSessionReader& catalog, std::size_t index,
                                                  const util::ReviewInspectionEvidence& link) {
  return link.sessionTime ? catalog.at(index, link.timeNs) : catalog.atMedia(index, link.timeNs);
}

std::string evidenceClockDomain(video::CameraSessionClockDomain domain) {
  switch (domain) {
    case video::CameraSessionClockDomain::HostReceive: return "hostReceive";
    case video::CameraSessionClockDomain::Ros: return "ros";
    case video::CameraSessionClockDomain::Rtcp: return "rtcp";
    case video::CameraSessionClockDomain::Unmapped: return "unmapped";
  }
  return "unmapped";
}

void readEvidenceInterval(CameraEvidence& answer, const CameraSessionReader& catalog, std::size_t index,
                         const util::ReviewInspectionEvidence& link) {
  const auto& track = catalog.tracks()[index];
  answer.hasClockMapping = track.hasClockMapping;
  answer.clockDomain = evidenceClockDomain(track.clock.domain);
  if (track.hasClockMapping) {
    answer.sourceAnchorNs = track.clock.sourceAnchorNs;
    answer.sessionAnchorNs = track.clock.sessionAnchorNs;
  }
  answer.firstSessionNs = track.firstSessionNs;
  answer.endSessionNs = track.endSessionNs;
  answer.mediaEndNs = track.mediaEndNs;
  answer.availableStartNs = link.sessionTime ? track.firstSessionNs : (track.mediaEndNs ? std::optional<Tick>{0} : std::nullopt);
  answer.availableEndNs = link.sessionTime ? track.endSessionNs : track.mediaEndNs;
  const auto sample = evidenceSample(catalog, index, link);
  if (sample.status == CameraTimelineStatus::Available && sample.frame) {
    const auto& frame = *sample.frame;
    answer.status = EvidenceStatus::Available;
    answer.frame = ui::ReviewInspectionCameraFrame{frame.frameId, frame.frameIndex, frame.segmentOrdinal,
        frame.outputPts, frame.outputDurationPts, frame.timeBase.numerator, frame.timeBase.denominator,
        frame.sessionNs, frame.sessionEndNs, frame.mediaNs, frame.mediaEndNs};
    return;
  }
  switch (sample.status) {
    case CameraTimelineStatus::Unsynchronized:
      answer.status = EvidenceStatus::Unsynchronized;
      answer.detail = "This track has no usable session clock mapping.";
      break;
    case CameraTimelineStatus::Gap:
      answer.status = EvidenceStatus::Gap;
      answer.detail = "The requested time falls inside a recording gap.";
      if (link.sessionTime) {
        // A metadata-only query never requests decoding or opens a video frame.
        const auto metadata = catalog.sample(link.timeNs);
        const auto& row = metadata.result.at("tracks").at(index);
        if (row.contains("gap")) {
          const auto& gap = row.at("gap");
          answer.gapStartNs = gap.at("startNs").get<Tick>();
          answer.gapEndNs = gap.at("endNs").get<Tick>();
          answer.gapReason = gap.at("reason").get<std::string>();
        }
      }
      break;
    case CameraTimelineStatus::NotStarted:
    case CameraTimelineStatus::Ended:
      answer.status = EvidenceStatus::Outside;
      answer.detail = "The requested time is outside this track's available interval.";
      break;
    case CameraTimelineStatus::Empty:
    case CameraTimelineStatus::Available:
      answer.status = EvidenceStatus::Unavailable;
      answer.detail = "This track has no indexed frame at the requested time.";
      break;
  }
}

// Let cancellable file IO and decoder destructors retire away from the render
// loop. Keep the queue bounded even during rapid add/remove operations.
class RetiredPlayers {
 public:
  RetiredPlayers() : thread_([this](std::stop_token stop) { run(stop); }) {}
  ~RetiredPlayers() { thread_.request_stop(); wake_.notify_all(); }

  bool hasRoom(std::size_t count) const { return inFlight_.load(std::memory_order_relaxed) + count <= maxTiles; }
  std::size_t pending() const { return inFlight_.load(std::memory_order_relaxed); }

  void push(std::unique_ptr<Tile> tile) {
    if (tile->mediaJob) tile->mediaJob->worker.request_stop();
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
  tile.presentedArchiveFrame = tile.archiveFrame;
  tile.presentedHardware = tile.decodeHardware;
  tile.presentedTime = tile.view.frameTimeNs;
  tile.presentedSessionTime = tile.view.sessionTimeNs;
}

} // namespace

struct RendererFrontend::LiveCamerasState {
  using FrameSlots = std::map<TileId, std::unique_ptr<VideoPreviewSlot>>;
  struct PendingEvidence {
    util::ReviewInspectionEvidence link;
    std::unique_ptr<MediaLoad> verifying;
  };
  struct EvidencePlaybackRequest {
    util::ReviewInspectionEvidence link;
    CameraAsset asset;
  };

  explicit LiveCamerasState(const app::AppConfig& config, bool useDefaults = true) {
    if (config.liveCameras) {
      cameras = std::make_unique<video::LiveCameraFeeds>(*config.liveCameras, nullptr, useDefaults);
      liveConfig = config.liveCameras;
      if (useDefaults)
        for (std::size_t index = 0; index < liveConfig->feeds.size(); ++index) addLive(index);
    }
    if (useDefaults && !config.cameraSessionPath.empty()) beginSession(config.cameraSessionPath);
  }

  ui::CameraWorkspaceControls controls;
  std::unique_ptr<video::LiveCameraFeeds> cameras;
  std::shared_ptr<const video::CameraFeedConfiguration> liveConfig;
  std::shared_ptr<const CameraSessionReader> catalog;
  std::unique_ptr<MediaLoad> loader;
  std::optional<CameraAsset> sessionAsset;
  std::optional<util::ContentFingerprint> sessionRevision;
  std::string sessionError;
  std::vector<std::unique_ptr<Tile>> tiles;
  std::map<std::string, EvidenceCatalog, std::less<>> evidenceCatalogs;
  std::optional<PendingEvidence> pendingEvidence;
  std::optional<EvidencePlaybackRequest> queuedEvidence;
  std::unique_ptr<MediaLoad> retiringEvidence;
  std::uint64_t evidenceQuerySerial{};
  std::optional<TileId> evidenceTileId, pinBeforeEvidence;
  bool evidenceOpenedPanel{};
  RetiredPlayers retired;
  std::deque<FrameSlots> frameSlots;
  GroupClock group;
  TileId nextId{1};
  std::uint64_t nextMediaId{1};
  std::uint64_t previewUploadCopies{}, previewUploadBytes{};
  std::string message;

  void cancelBackgroundWork() {
    if (cameras) cameras->requestStop();
    if (loader) loader->worker.request_stop();
    if (pendingEvidence) pendingEvidence->verifying->worker.request_stop();
    if (retiringEvidence) retiringEvidence->worker.request_stop();
    for (auto& [_, evidence] : evidenceCatalogs)
      if (evidence.verifying) evidence.verifying->worker.request_stop();
    for (auto& tile : tiles) {
      if (tile->mediaJob) tile->mediaJob->worker.request_stop();
      if (tile->file) tile->file->close();
      if (tile->archive) tile->archive->close();
    }
  }

  [[nodiscard]] Tile* find(TileId id) const {
    const auto match = std::ranges::find_if(tiles, [id](const auto& tile) { return tile->id == id; });
    return match == tiles.end() ? nullptr : match->get();
  }

  [[nodiscard]] Tile* find(Source source, std::size_t index) const {
    const auto match = std::ranges::find_if(tiles, [=](const auto& tile) {
      return !tile->evidenceOnly && tile->source == source && tile->index == index;
    });
    return match == tiles.end() ? nullptr : match->get();
  }

  std::size_t layoutTileCount() const { return tiles.size() - (evidenceTileId ? 1u : 0u); }

  std::optional<TileId> savedPin() const {
    auto pin = controls.pinnedTile();
    return evidenceTileId && pin == evidenceTileId ? pinBeforeEvidence : pin;
  }

  [[nodiscard]] bool room() {
    if (layoutTileCount() < maxTiles) return true;
    message = "Remove a camera tile to add another source.";
    return false;
  }

  std::size_t localFeed(std::string_view robot, std::string_view camera) const {
    if (!liveConfig) return missingFeed;
    const auto& feeds = liveConfig->feeds;
    const auto found = std::ranges::find_if(feeds, [&](const auto& feed) {
      return feed.robotId == robot && feed.cameraId == camera;
    });
    return found == feeds.end() ? missingFeed : static_cast<std::size_t>(found - feeds.begin());
  }

  TileId allocateTileId() {
    while (!nextId || find(nextId)) ++nextId;
    return nextId++;
  }

  void addLive(std::size_t index) {
    if (!cameras || index >= liveConfig->feeds.size() || find(Source::Live, index) || !room()) return;
    const auto& spec = liveConfig->feeds[index];
    auto tile = std::make_unique<Tile>();
    tile->id = allocateTileId();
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
    path = std::filesystem::absolute(path).lexically_normal();
    auto tile = std::make_unique<Tile>();
    tile->id = allocateTileId();
    tile->source = Source::File;
    tile->robot = "Local recording";
    tile->camera = util::pathToUtf8(path.filename());
    tile->mediaJob = std::make_unique<MediaLoad>(std::move(path), MediaLoad::Mode::Open, false);
    tiles.push_back(std::move(tile));
    message.clear();
  }

  void openArchive(Tile& tile) {
    const auto tracks = catalog->tracks();
    const auto found = std::ranges::find_if(tracks, [&](const auto& track) {
      return track.id.robotId == tile.robot && track.id.cameraId == tile.camera;
    });
    if (found == tracks.end()) {
      tile.index = missingFeed;
      tile.mediaError = "This robot and camera track is absent from the session.";
      tile.mediaUnavailable = AssetStatus::Changed;
      return;
    }
    tile.index = static_cast<std::size_t>(found - tracks.begin());
    tile.archive = std::make_unique<CameraArchivePlayback>();
    tile.archive->open(catalog, tile.index);
    tile.archive->setSpeed(tile.savedSpeed);
    tile.lastFollow.reset();
    if (!tile.follow || !found->firstSessionNs) {
      tile.follow = false;
      if (video::VideoDecoder::backendAvailable())
        tile.archive->seekMedia(tile.positionNs, std::exchange(tile.restoreLastFrameAtEnd, false));
    }
    tile.mediaError.clear();
  }

  void addArchive(std::size_t index) {
    if (!catalog || index >= catalog->tracks().size() || find(Source::Archive, index) || !room()) return;
    const auto& track = catalog->tracks()[index];
    auto tile = std::make_unique<Tile>();
    tile->id = allocateTileId();
    tile->source = Source::Archive;
    tile->index = index;
    tile->robot = track.id.robotId;
    tile->camera = track.id.cameraId;
    tile->follow = track.firstSessionNs.has_value();
    tile->media = sessionAsset;
    openArchive(*tile);
    tiles.push_back(std::move(tile));
    message.clear();
  }

  void remove(TileId id) {
    const auto it = std::ranges::find_if(tiles, [id](const auto& tile) { return tile->id == id; });
    if (it == tiles.end()) return;
    if ((*it)->source == Source::Live) {
      const auto index = (*it)->index;
      const auto shared = std::ranges::any_of(tiles, [&](const auto& other) {
        return other.get() != it->get() && other->source == Source::Live && other->index == index;
      });
      if (cameras && index != missingFeed && !shared) cameras->setEnabled(index, false);
    }
    else {
      if (!retired.hasRoom(1)) { message = "Camera decoders are closing. Try removing the tile again shortly."; return; }
      retired.push(std::move(*it));
    }
    tiles.erase(it);
    if (controls.pinnedTile() == id) {
      const auto previousPin = savedPin();
      controls.setPinnedTile(previousPin && find(*previousPin) ? previousPin : std::nullopt);
    }
    if (evidenceTileId == id) {
      evidenceTileId.reset();
      pinBeforeEvidence.reset();
    }
    message.clear();
  }

  void beginSession(std::filesystem::path path, MediaLoad::Mode mode = MediaLoad::Mode::Open,
                    std::optional<CameraAsset> expected = {}) {
    if (path.empty() || loader) return;
    loader = std::make_unique<MediaLoad>(std::move(path), mode, true, std::move(expected));
    message.clear();
  }

  void retirePlayback(Tile& tile) {
    if (!tile.file && !tile.archive) return;
    const auto position = tile.positionForSave();
    tile.positionNs = position.time;
    tile.restoreLastFrameAtEnd = position.holdLastFrameAtEnd;
    auto scratch = std::make_unique<Tile>();
    scratch->file = std::move(tile.file);
    scratch->archive = std::move(tile.archive);
    retired.push(std::move(scratch));
    tile.serialBase = std::max(tile.presented, tile.serial);
  }

  EvidenceCatalog* verifiedEvidenceCatalog(const CameraAsset& asset) {
    auto found = evidenceCatalogs.find(asset.id);
    if (found == evidenceCatalogs.end()) {
      constexpr std::size_t maxEvidenceCatalogs = 4;
      if (evidenceCatalogs.size() >= maxEvidenceCatalogs) {
        auto oldest = evidenceCatalogs.end();
        for (auto entry = evidenceCatalogs.begin(); entry != evidenceCatalogs.end(); ++entry) {
          if (entry->second.verifying && !entry->second.verifying->finished.load(std::memory_order_acquire)) continue;
          if (oldest == evidenceCatalogs.end() || entry->second.used < oldest->second.used) oldest = entry;
        }
        if (oldest == evidenceCatalogs.end()) return nullptr;
        evidenceCatalogs.erase(oldest);
      }
      found = evidenceCatalogs.try_emplace(asset.id).first;
    }
    found->second.used = ++evidenceQuerySerial;
    found->second.refresh(asset, Clock::now());
    return &found->second;
  }

  void requestEvidencePlayback(const util::ReviewInspectionEvidence& link, const CameraAsset& asset) {
    const bool sameQueued = queuedEvidence && queuedEvidence->link == link && queuedEvidence->asset == asset;
    const bool sameActive = !queuedEvidence && pendingEvidence && pendingEvidence->link == link &&
        pendingEvidence->verifying->original == asset &&
        !pendingEvidence->verifying->worker.get_stop_token().stop_requested();
    if (sameQueued || sameActive) return;
    queuedEvidence = EvidencePlaybackRequest{link, asset};
    if (pendingEvidence) pendingEvidence->verifying->worker.request_stop();
    message = "Verifying the recorded inspection observation.";
  }

  void pollEvidencePlayback(RendererFrontend& renderer) {
    if (retiringEvidence && retiringEvidence->finished.load(std::memory_order_acquire)) {
      retiringEvidence.reset();
    }
    if (queuedEvidence && !renderer.isReviewInspectionCameraEvidenceCurrent(queuedEvidence->link)) {
      queuedEvidence.reset();
      message = "The inspection recording link changed.";
    }
    if (pendingEvidence) {
      auto& verifier = *pendingEvidence->verifying;
      const auto stop = verifier.worker.get_stop_token();
      if (!stop.stop_requested() && !renderer.isReviewInspectionCameraEvidenceCurrent(pendingEvidence->link)) {
        verifier.worker.request_stop();
        message = "The inspection recording link changed.";
      }
      if (stop.stop_requested()) {
        // Keep at most one cancelled verifier in retirement. A stopped request
        // cannot publish even if the same recording is linked again.
        if (!verifier.finished.load(std::memory_order_acquire)) {
          if (retiringEvidence) return;
          retiringEvidence = std::move(pendingEvidence->verifying);
        }
        pendingEvidence.reset();
      }
    }
    if (queuedEvidence) {
      auto request = std::exchange(queuedEvidence, std::nullopt);
      const auto* asset = renderer.findReviewCameraAsset(request->asset.id);
      if (!asset || *asset != request->asset) {
        message = "The inspection recording changed. Open the observation again.";
        return;
      }
      pendingEvidence = PendingEvidence{std::move(request->link),
          std::make_unique<MediaLoad>(asset->path, MediaLoad::Mode::Restore, true, *asset)};
    }
    if (!pendingEvidence || !pendingEvidence->verifying->finished.load(std::memory_order_acquire)) return;
    const auto* old = evidenceTileId ? find(*evidenceTileId) : nullptr;
    if (old && old->archive && !retired.hasRoom(1)) return;
    auto pending = std::move(*pendingEvidence);
    pendingEvidence.reset();
    if (!recordingSourceCurrent(renderer, *pending.verifying) || !pending.verifying->result) {
      if (evidenceTileId) remove(*evidenceTileId);
      message = "The saved recording could not be verified for this observation.";
      return;
    }
    auto& verified = *pending.verifying->result;
    if (!verified.catalog || pending.verifying->revision != pending.link.revision) {
      message = "The saved recording revision changed.";
      return;
    }
    const auto track = evidenceTrack(*verified.catalog, pending.link);
    const auto sample = track ? evidenceSample(*verified.catalog, *track, pending.link) : video::CameraSessionTimelineSample{};
    if (sample.status != CameraTimelineStatus::Available || !sample.frame) {
      message = "The saved observation has no available recorded frame.";
      return;
    }
    auto* tile = evidenceTileId ? find(*evidenceTileId) : nullptr;
    const auto pin = savedPin();
    if (tile) {
      retirePlayback(*tile);
    } else {
      auto added = std::make_unique<Tile>();
      added->id = allocateTileId();
      added->source = Source::Archive;
      added->evidenceOnly = true;
      tile = added.get();
      evidenceTileId = tile->id;
      tiles.push_back(std::move(added));
    }
    tile->robot = pending.link.robotId;
    tile->camera = pending.link.cameraId;
    tile->media = verified.asset;
    tile->evidenceLink = pending.link;
    tile->evidenceCatalog = std::move(verified.catalog);
    tile->index = *track;
    tile->positionNs = sample.frame->mediaNs.value_or(0);
    tile->mediaError.clear();
    tile->archive = std::make_unique<CameraArchivePlayback>();
    tile->archive->open(tile->evidenceCatalog, *track);
    tile->archive->seekFrame(sample.frame->frameIndex);
    pinBeforeEvidence = pin;
    controls.restoreLayout(controls.columns(), tile->id);
    message = "Opened the recorded inspection observation.";
  }

  bool recordingSourceCurrent(RendererFrontend& renderer, const MediaLoad& load) const {
    if (!load.original) return load.mode == MediaLoad::Mode::Open;
    const auto* asset = renderer.findReviewCameraAsset(load.original->id);
    return asset && *asset == *load.original;
  }

  CameraAsset registerRecording(RendererFrontend& renderer, const MediaLoad& load) {
    auto asset = load.result->asset;
    if (load.mode == MediaLoad::Mode::Restore) return asset;
    if (load.mode == MediaLoad::Mode::Open) {
      // Paths selected in a new Open action are independent references, even
      // if their content matches a previously opened copy of the recording.
      const auto base = asset.id;
      while (const auto* existing = renderer.findReviewCameraAsset(asset.id)) {
        if (*existing == asset) return asset;
        asset.id = base + "." + std::to_string(nextMediaId++);
      }
    }
    renderer.putReviewCameraAsset(asset);
    return asset;
  }

  void pollSession(RendererFrontend& renderer, Clock::time_point now) {
    if (!loader || !loader->finished.load(std::memory_order_acquire)) return;
    if (!recordingSourceCurrent(renderer, *loader)) {
      loader.reset();
      return;
    }
    if (!loader->result && !loader->activeRecording) {
      const auto detail = loader->error.empty() ? "Could not open the camera session." : loader->error;
      message = detail;
      if (!catalog) sessionError = detail;
      if (loader->mode != MediaLoad::Mode::Open) {
        for (auto& tile : tiles) {
          if (tile->source != Source::Archive || tile->archive) continue;
          tile->mediaError = detail;
          tile->mediaUnavailable = loader->unavailable;
        }
      }
      loader.reset();
      return;
    }
    const bool preserveTiles = loader->mode != MediaLoad::Mode::Open;
    const auto oldArchiveCount = std::ranges::count_if(tiles, [&](const auto& tile) {
      return !tile->evidenceOnly && tile->source == Source::Archive && (!preserveTiles || bool(tile->archive));
    });
    if (!retired.hasRoom(static_cast<std::size_t>(oldArchiveCount))) return;
    const auto cursor = preserveTiles ? group.cursor : Tick{};
    const auto speed = preserveTiles ? group.speed : 1.0;
    if (loader->result) {
      try {
        sessionAsset = registerRecording(renderer, *loader);
      } catch (const std::exception& error) {
        message = error.what();
        if (!catalog) sessionError = message;
        loader.reset();
        return;
      }
      catalog = std::move(loader->result->catalog);
      sessionRevision = std::move(loader->revision);
      sessionError.clear();
    } else {
      catalog = std::move(loader->activeRecording);
      sessionAsset.reset();
      sessionRevision.reset();
      sessionError = loader->error;
    }
    for (auto& tile : tiles) {
      if (tile->evidenceOnly) continue;
      if (!preserveTiles) {
        tile->follow = false;
        if (tile->source == Source::Archive) retired.push(std::move(tile));
      } else if (tile->source == Source::Archive) {
        retirePlayback(*tile);
        tile->media = sessionAsset;
        openArchive(*tile);
      }
    }
    std::erase(tiles, nullptr);
    loader.reset();
    group = {};
    group.speed = speed;
    for (const auto& track : catalog->tracks()) {
      if (!track.firstSessionNs || !track.endSessionNs) continue;
      group.start = group.available ? std::min(group.start, *track.firstSessionNs) : *track.firstSessionNs;
      group.end = group.available ? std::max(group.end, *track.endSessionNs) : *track.endSessionNs;
      group.available = true;
    }
    group.seek(preserveTiles ? cursor : group.start, now);
    if (!preserveTiles)
      for (std::size_t index = 0; index < catalog->tracks().size() && layoutTileCount() < maxTiles; ++index) addArchive(index);
  }

  void openFilePlayback(Tile& tile, const std::filesystem::path& path, bool restorePosition) {
    tile.file = std::make_unique<VideoPlayback>(true);
    tile.file->open(path);
    tile.file->setSpeed(tile.savedSpeed);
    tile.restorePosition = restorePosition ? std::optional{tile.positionNs} : std::nullopt;
    tile.fileSeekNs.reset();
    tile.camera = util::pathToUtf8(path.filename());
    tile.mediaError.clear();
  }

  void seekFilePlayback(Tile& tile, Tick timeNs, video::TimeBase timeBase) {
    if (const auto target = reviewCameraSeekAt(timeNs, timeBase);
        target && tile.file->seek(target->pts, target->nanosecondsAfterPts)) {
      tile.positionNs = timeNs;
      tile.fileSeekNs = timeNs;
    }
  }

  void pollFiles(RendererFrontend& renderer) {
    for (auto& tile : tiles) {
      auto& load = tile->mediaJob;
      if (!load || !load->finished.load(std::memory_order_acquire)) continue;
      if (!recordingSourceCurrent(renderer, *load)) {
        load.reset();
        continue;
      }
      if (load->result) {
        if (tile->file && !retired.hasRoom(1)) continue;
        try {
          tile->media = registerRecording(renderer, *load);
        } catch (const std::exception& error) {
          tile->mediaError = error.what();
          load.reset();
          continue;
        }
        retirePlayback(*tile);
        openFilePlayback(*tile, tile->media->path, load->mode != MediaLoad::Mode::Open);
        tile->mediaError.clear();
      } else {
        tile->mediaError = load->error.empty() ? "Could not verify the recording." : load->error;
        tile->mediaUnavailable = load->unavailable;
      }
      load.reset();
    }
  }

  void restore(const SavedLayout& layout, const util::ReviewSceneObjects& objects) {
    const auto byId = [&](std::string_view id) -> std::optional<CameraAsset> {
      const auto found = std::ranges::find(objects.assets, id, &CameraAsset::id);
      return found == objects.assets.end() ? std::nullopt : std::optional{*found};
    };
    controls.restoreLayout(static_cast<int>(layout.columns), layout.pinnedTile);
    group.cursor = layout.sessionPositionNs;
    group.speed = layout.sessionSpeed;
    if (layout.sessionAsset) {
      sessionAsset = byId(*layout.sessionAsset);
      if (sessionAsset) beginSession(sessionAsset->path, MediaLoad::Mode::Restore, sessionAsset);
    }
    for (const auto& saved : layout.tiles) {
      auto tile = std::make_unique<Tile>();
      tile->id = saved.id;
      if (saved.id != (std::numeric_limits<TileId>::max)()) nextId = std::max(nextId, saved.id + 1);
      tile->robot = saved.robotId;
      tile->camera = saved.cameraId;
      tile->follow = saved.followSession;
      tile->positionNs = saved.positionNs;
      tile->restoreLastFrameAtEnd = saved.holdLastFrameAtEnd;
      tile->savedSpeed = saved.speed;
      tile->index = missingFeed;
      switch (saved.source) {
        case SavedSource::Live:
          tile->source = Source::Live;
          tile->index = localFeed(tile->robot, tile->camera);
          if (cameras && tile->index != missingFeed) cameras->setEnabled(tile->index, true);
          break;
        case SavedSource::File:
          tile->source = Source::File;
          tile->media = saved.asset ? byId(*saved.asset) : std::nullopt;
          tile->robot = "Local recording";
          if (tile->media) {
            tile->camera = util::pathToUtf8(tile->media->path.filename());
            tile->mediaJob = std::make_unique<MediaLoad>(tile->media->path, MediaLoad::Mode::Restore, false, tile->media);
          }
          break;
        case SavedSource::Archive:
          tile->source = Source::Archive;
          tile->media = sessionAsset;
          break;
      }
      tiles.push_back(std::move(tile));
    }
  }

  void followAssetRevisions(RendererFrontend& renderer) {
    // Both views use the same local asset record. A confirmed change from
    // either view reopens the other view's player.
    if (sessionAsset && !loader) {
      if (const auto* updated = renderer.findReviewCameraAsset(sessionAsset->id); updated && *updated != *sessionAsset) {
        const auto count = std::ranges::count_if(tiles, [](const auto& tile) {
          return !tile->evidenceOnly && bool(tile->archive);
        });
        if (retired.hasRoom(static_cast<std::size_t>(count))) {
          for (auto& tile : tiles)
            if (!tile->evidenceOnly && tile->source == Source::Archive) retirePlayback(*tile);
          catalog.reset();
          sessionRevision.reset();
          group.available = group.playing = false;
          sessionAsset = *updated;
          for (auto& tile : tiles)
            if (!tile->evidenceOnly && tile->source == Source::Archive) tile->media = sessionAsset;
          beginSession(updated->path, MediaLoad::Mode::Restore, sessionAsset);
        }
      }
    }
    for (auto& tile : tiles) {
      if (tile->source != Source::File || !tile->media || tile->mediaJob) continue;
      if (const auto* updated = renderer.findReviewCameraAsset(tile->media->id); updated && *updated != *tile->media) {
        if (tile->file && !retired.hasRoom(1)) continue;
        retirePlayback(*tile);
        tile->media = *updated;
        tile->mediaJob = std::make_unique<MediaLoad>(updated->path, MediaLoad::Mode::Restore, false, tile->media);
        tile->mediaError.clear();
      }
    }
    if (evidenceTileId && retired.hasRoom(1)) {
      const auto* tile = find(*evidenceTileId);
      const auto* current = tile && tile->media ? renderer.findReviewCameraAsset(tile->media->id) : nullptr;
      if (!current || *current != *tile->media) {
        remove(*evidenceTileId);
        message = "The inspection recording changed. Open the observation again.";
      }
    }
  }

  std::optional<video::CameraSessionClockAnchor> liveClock(const Tile& tile) const {
    if (!group.available || !liveConfig || tile.index >= liveConfig->feeds.size()) return {};
    for (const auto& track : catalog->tracks()) {
      if (track.id.robotId != tile.robot || track.id.cameraId != tile.camera) continue;
      const auto source = liveConfig->feeds[tile.index].source;
      const auto expected = source == video::CameraFeedSource::Ros2 ? video::CameraSessionClockDomain::Ros : video::CameraSessionClockDomain::Rtcp;
      if (track.clock.domain == expected) return track.clock;
    }
    return {};
  }

  void apply(RendererFrontend& renderer, ui::CameraWorkspaceRequest request, Clock::time_point now) {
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
    if (request.action == Action::RelinkMedia) {
      if (tile->evidenceOnly || !tile->media || request.path.empty()) return;
      if (tile->source == Source::Archive) {
        beginSession(std::move(request.path), MediaLoad::Mode::Relink, sessionAsset);
      } else if (tile->source == Source::File && !tile->mediaJob) {
        tile->mediaJob = std::make_unique<MediaLoad>(std::move(request.path), MediaLoad::Mode::Relink, false, tile->media);
        tile->mediaError.clear();
      }
      return;
    }
    if (request.action == Action::PlaceInScene) {
      if (tile->evidenceOnly || !tile->media || (tile->source != Source::Archive && tile->source != Source::File)) return;
      if (tile->mediaJob || (tile->source == Source::Archive && !catalog) ||
          (tile->source == Source::File && !tile->file)) return;
      const auto position = tile->positionForSave(true);
      util::ReviewSceneVideo settings{.positionNs = position.time, .speed = tile->savedSpeed};
      if (tile->source == Source::Archive) {
        settings.robotId = tile->robot;
        settings.cameraId = tile->camera;
        settings.sessionTime = tile->follow;
        const auto& frame = tile->presentedArchiveFrame;
        if (settings.sessionTime) {
          settings.positionNs = group.cursor;
          // A buffering tile can still show the last frame it presented.
          if (frame && frame->sessionNs && frame->sessionEndNs &&
              (group.cursor < *frame->sessionNs || group.cursor >= *frame->sessionEndNs))
            settings.positionNs = *frame->sessionNs;
        } else if (position.holdLastFrameAtEnd && frame && frame->mediaNs) {
          settings.positionNs = *frame->mediaNs;
        }
      }
      const auto& view = tile->view;
      const bool hasSize = view.width && view.height;
      const auto geometry = video::videoDisplayGeometry(hasSize ? view.width : 16, hasSize ? view.height : 9,
          hasSize ? view.displayAspectRatio : 0.0, view.rotationDegrees);
      const auto screenWidth = geometry.boundsWidth();
      const auto screenHeight = geometry.boundsHeight();
      const auto scale = 1.6 / std::max(screenWidth, screenHeight);
      renderer.placeReviewCameraPanel(tile->media->id, settings, {screenWidth * scale, screenHeight * scale});
      return;
    }
    if (request.action == Action::FollowSession) {
      if (tile->source == Source::Live && liveClock(*tile)) tile->follow = request.enabled;
      if (!tile->evidenceOnly && tile->archive && catalog->tracks()[tile->index].firstSessionNs) {
        tile->follow = request.enabled;
        tile->lastFollow.reset();
        if (!tile->follow)
          tile->archive->seekMedia(catalog->mediaTimeForSession(tile->index, group.cursor).value_or(0));
      }
      return;
    }
    if (tile->source == Source::Live) {
      if (!cameras || tile->index == missingFeed) return;
      if (request.action == Action::HoldLive) tile->held = cameras->snapshots()[tile->index].frame;
      if (request.action == Action::ReturnToLive || request.action == Action::Reconnect) tile->held.reset();
      if (request.action == Action::Reconnect) cameras->reconnect(tile->index);
    } else if (tile->file) {
      switch (request.action) {
        case Action::TogglePlay: tile->file->togglePlayback(); break;
        case Action::Previous: tile->file->stepBackward(); break;
        case Action::Next: tile->file->stepForward(); break;
        case Action::Speed: tile->file->setSpeed(request.speed); tile->savedSpeed = request.speed; break;
        case Action::Seek: {
          const auto state = tile->file->snapshot();
          if (state.description) seekFilePlayback(*tile, request.timeNs, state.description->timeBase);
          break;
        }
        default: break;
      }
    } else if (tile->archive && !tile->follow) {
      switch (request.action) {
        case Action::TogglePlay: tile->archive->togglePlayback(); break;
        case Action::Previous: tile->archive->stepBackward(); break;
        case Action::Next: tile->archive->stepForward(); break;
        case Action::Speed: tile->archive->setSpeed(request.speed); tile->savedSpeed = request.speed; break;
        case Action::Seek: tile->positionNs = request.timeNs; tile->archive->seekMedia(request.timeNs); break;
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
    result.message = message.empty() ? sessionError : message;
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
    std::optional<Tick> playbackPosition;
    tile.view = {};
    auto& view = tile.view;
    view.id = tile.id;
    view.source = tile.source;
    view.robotId = tile.robot;
    view.cameraId = tile.camera;
    view.followsSession = tile.follow;
    tile.center.reset();
    tile.frameId.reset();
    tile.archiveFrame.reset();
    tile.decodeHardware.reset();
    tile.intervalEnd.reset();
    tile.lateMs.reset();
    tile.drawn = false;
    view.canRelink = !tile.evidenceOnly && tile.media.has_value() && !tile.mediaJob &&
        (tile.source != Source::Archive || !loader);
    if (tile.source == Source::Live && tile.index >= live.size()) {
      view.hasLiveProfile = false;
      view.status = "Disconnected";
      view.detail = "Configure this robot and camera in your local live camera profile.";
    } else if (tile.source == Source::Live) {
      const auto& feed = live.at(tile.index);
      const auto mapping = liveClock(tile);
      view.sessionEligible = mapping.has_value();
      view.liveHeld = bool(tile.held);
      view.status = tile.held ? "Held" : feed.stale && feed.frame ? "Stale" : liveStatusName(feed.state);
      view.detail = feed.detail;
      surface.live = tile.held ? tile.held : feed.frame;
      if (const auto& frame = surface.live) {
        view.ageMs = std::max(0.0, std::chrono::duration<double, std::milli>(now - frame->received).count());
        if (frame->timeBase) view.frameTimeNs = reviewCameraTimeNs(frame->pts, *frame->timeBase);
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
        view.displayAspectRatio = frame->displayAspectRatio;
      }
    } else if (tile.file) {
      const auto snapshot = tile.file->snapshot();
      playbackPosition = tile.playbackPosition(snapshot);
      view.status = statusName(snapshot.status);
      view.detail = snapshot.message;
      view.playing = snapshot.status == PlaybackStatus::Playing;
      view.speed = snapshot.speed;
      view.canSeek = snapshot.description.has_value() && snapshot.status != PlaybackStatus::Failed;
      view.canTogglePlayback = snapshot.frame &&
          (view.playing || snapshot.status == PlaybackStatus::Paused || snapshot.status == PlaybackStatus::Ended);
      surface.recorded = snapshot.frame;
      surface.serial = snapshot.frameSerial;
      if (snapshot.description) {
        tile.decodeHardware = snapshot.description->hardware;
        if (tile.restorePosition) {
          seekFilePlayback(tile, *tile.restorePosition, snapshot.description->timeBase);
          tile.restorePosition.reset();
          surface.recorded.reset();
          surface.serial = 0;
          view.status = "Restoring position";
          view.canTogglePlayback = false;
        }
        if (snapshot.requestedPts) view.requestedTimeNs = tile.fileSeekNs;
        if (surface.recorded) view.frameTimeNs = reviewCameraTimeNs(surface.recorded->pts, snapshot.description->timeBase);
        view.streamDetails = std::format("{} × {} · {} · {}\nTime base {}/{} s per tick", snapshot.description->width,
            snapshot.description->height, snapshot.description->codec, snapshot.description->container,
            snapshot.description->timeBase.numerator, snapshot.description->timeBase.denominator);
      }
      if (view.requestedTimeNs && view.frameTimeNs) tile.lateMs = std::max(0.0, differenceMs(*view.requestedTimeNs, *view.frameTimeNs));
    } else if (tile.archive) {
      const auto& reader = tile.evidenceOnly ? tile.evidenceCatalog : catalog;
      const auto& track = reader->tracks()[tile.index];
      if (tile.follow && tile.lastFollow != group.cursor) {
        tile.lastFollow = group.cursor;
        tile.archive->follow(group.cursor);
      }
      const auto snapshot = tile.archive->snapshot();
      view.sessionEligible = !tile.evidenceOnly && track.firstSessionNs.has_value();
      view.canSeek = !tile.follow && track.mediaEndNs.has_value() && snapshot.status != PlaybackStatus::Unavailable;
      view.canTogglePlayback = snapshot.canTogglePlayback;
      view.speed = snapshot.speed;
      view.playing = snapshot.status == PlaybackStatus::Playing;
      view.detail = snapshot.message;
      view.status = statusName(snapshot.status);
      if (tile.follow && snapshot.status != PlaybackStatus::Failed && snapshot.status != PlaybackStatus::Unavailable &&
          snapshot.availability != CameraTimelineStatus::Available && snapshot.availability != CameraTimelineStatus::Empty)
        view.status = availabilityName(snapshot.availability);
      if (!track.firstSessionNs && snapshot.frame && snapshot.status != PlaybackStatus::Ended)
        view.status = "Unsynchronized";
      view.requestedTimeNs = tile.follow ? std::optional{group.cursor} : snapshot.requestedMediaNs;
      if (!tile.follow && !tile.evidenceOnly)
        playbackPosition = snapshot.requestedMediaNs ? snapshot.requestedMediaNs : snapshot.playbackMediaNs;
      // When crossing a declared gap, never keep drawing the old segment
      // while waiting for the tile's worker to observe the new request.
      const auto target = tile.follow ? reader->at(tile.index, group.cursor) : video::CameraSessionTimelineSample{};
      if (tile.follow && target.status != CameraTimelineStatus::Available && snapshot.status != PlaybackStatus::Failed &&
          snapshot.status != PlaybackStatus::Unavailable) {
        view.status = availabilityName(target.status);
      } else {
        surface.recorded = snapshot.frame;
        surface.serial = snapshot.frameSerial;
      }
      if (surface.recorded && snapshot.index) {
        tile.frameId = snapshot.index->frameId;
        tile.archiveFrame = snapshot.index;
        view.frameTimeNs = snapshot.index->mediaNs;
        view.sessionTimeNs = snapshot.index->sessionNs;
        tile.intervalEnd = snapshot.index->sessionEndNs;
        if (tile.follow && view.sessionTimeNs) view.skewMs = differenceMs(*view.sessionTimeNs, group.cursor);
        if (tile.follow && tile.intervalEnd) tile.lateMs = std::max(0.0, differenceMs(group.cursor, *tile.intervalEnd));
        if (tile.follow && target.frame && target.frame->frameIndex != snapshot.index->frameIndex &&
            snapshot.status != PlaybackStatus::Failed) view.status = "Buffering";
      }
      if (tile.evidenceOnly) {
        view.streamDetails = "Recorded inspection evidence";
        if (tile.evidenceLink)
          view.requestedTimeNs = tile.evidenceLink->timeNs;
      }
    } else {
      view.status = (tile.mediaJob || (tile.source == Source::Archive && loader)) ? "Verifying media" : "Media unavailable";
      view.detail = tile.mediaError.empty() ? sessionError : tile.mediaError;
    }
    if (tile.source != Source::Live) {
      if (const auto position = playbackPosition ? playbackPosition : view.frameTimeNs) tile.positionNs = *position;
      if (surface.serial) surface.serial += tile.serialBase;
      view.canPlace = !tile.evidenceOnly && tile.media.has_value() && bool(surface.recorded) && !tile.mediaJob;
      if (tile.mediaJob && view.detail.empty()) view.detail = "Verifying the recorded media.";
      if (!tile.mediaError.empty() && view.detail.empty()) view.detail = tile.mediaError;
    }
    view.sessionUnavailable = group.available && tile.source != Source::Archive && !view.sessionTimeNs;
    if (surface.recorded) {
      tile.decodeHardware = surface.recorded->hardware;
      surface.width = surface.recorded->width;
      surface.height = surface.recorded->height;
      view.rotationDegrees = surface.recorded->rotationDegrees;
      view.displayAspectRatio = surface.recorded->displayAspectRatio;
    }
    if (surface.live) tile.decodeHardware = surface.live->decodeHardware;
    const auto addDecodeDetails = [&](std::string_view label, const video::VideoHardwareInfo& hardware) {
      if (!view.streamDetails.empty()) view.streamDetails += '\n';
      view.streamDetails += label;
      view.streamDetails += video::videoHardwareLabel(hardware);
    };
    if (tile.archiveFrame && tile.archiveFrame->sourceDecodeHardware)
      addDecodeDetails("Recorded source decode  ", *tile.archiveFrame->sourceDecodeHardware);
    if (tile.decodeHardware)
      addDecodeDetails(tile.source == Source::Archive ? "Playback decode  " : "Decode  ", *tile.decodeHardware);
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
      std::string_view mediaStatus = "Unavailable";
      if (tile->source == Source::Live) mediaStatus = "Live profile";
      else if (tile->mediaJob || (tile->source == Source::Archive && loader)) mediaStatus = "Verifying";
      else if (tile->file || tile->archive) mediaStatus = "Ready";
      else if (tile->mediaUnavailable == AssetStatus::Missing) mediaStatus = "Missing";
      else if (tile->mediaUnavailable == AssetStatus::Changed) mediaStatus = "Changed";
      const auto* indexed = tile->drawn && tile->presentedArchiveFrame ? &*tile->presentedArchiveFrame : nullptr;
      rows.push_back({{"id", tile->id}, {"source", sourceName(tile->source)}, {"robotId", tile->robot}, {"cameraId", tile->camera},
          {"status", tile->view.status}, {"detail", tile->view.detail}, {"visible", tile->drawn}, {"followsSession", tile->follow},
          {"sessionUnavailable", tile->view.sessionUnavailable},
          {"playing", tile->view.playing}, {"liveHeld", tile->view.liveHeld}, {"speed", tile->view.speed},
          {"presentedSerial", tile->presented}, {"presentedFrames", tile->displayedFrames}, {"presentationFps", rate},
          {"frameId", tile->drawn ? optionalJson(tile->presentedFrameId) : Json(nullptr)},
          {"frameTimeNs", tile->drawn ? optionalJson(tile->presentedTime) : Json(nullptr)},
          {"sessionTimeNs", tile->drawn ? optionalJson(tile->presentedSessionTime) : Json(nullptr)},
          {"requestedTimeNs", optionalJson(tile->view.requestedTimeNs)},
          {"decodeHardware", tile->drawn && tile->presentedHardware ?
              video::videoHardwareTelemetry(*tile->presentedHardware) : Json(nullptr)},
          {"sourceDecodeHardware", indexed && indexed->sourceDecodeHardware ?
              video::videoHardwareTelemetry(*indexed->sourceDecodeHardware) : Json(nullptr)},
          {"ageMs", optionalJson(tile->view.ageMs)}, {"skewMs", optionalJson(tile->view.skewMs)}, {"latenessMs", optionalJson(tile->lateMs)},
          {"gpuBytes", allocations[tile->id]}, {"retainedRgbaBytes", tile->retainedBytes},
          {"centerRgb", tile->drawn ? optionalJson(tile->presentedCenter) : Json(nullptr)},
          {"width", tile->view.width}, {"height", tile->view.height}, {"rotationDegrees", tile->view.rotationDegrees},
          {"displayAspectRatio", tile->view.displayAspectRatio},
          {"assetId", tile->media ? Json(tile->media->id) : Json(nullptr)}, {"positionNs", tile->positionNs},
          {"evidenceOnly", tile->evidenceOnly},
          {"evidenceTimeNs", tile->evidenceLink ? Json(tile->evidenceLink->timeNs) : Json(nullptr)},
          {"evidenceSessionTime", tile->evidenceLink ? Json(tile->evidenceLink->sessionTime) : Json(nullptr)},
          {"outputPts", indexed ? Json(indexed->outputPts) : Json(nullptr)},
          {"outputTimeBase", indexed ? Json{{"numerator", indexed->timeBase.numerator},
                                            {"denominator", indexed->timeBase.denominator}} : Json(nullptr)},
          {"mediaStatus", mediaStatus}});
    }
    json["cameraPlayer"] = {{"tileCount", tiles.size()}, {"columns", controls.columns()}, {"capturePolicy", "operatorUi"},
        {"pinnedTile", optionalJson(controls.pinnedTile())}, {"gpuBytes", gpuBytes}, {"retainedRgbaBytes", rgbaBytes},
        {"previewUpload", {{"copies", previewUploadCopies}, {"rgbaBytes", previewUploadBytes}}},
        {"decodersClosing", retired.pending()}, {"session", {{"loaded", bool(catalog)}, {"cursorNs", group.cursor},
        {"playing", group.playing}, {"speed", group.speed},
        {"assetId", sessionAsset ? Json(sessionAsset->id) : Json(nullptr)}}}, {"tiles", std::move(rows)}};
  }
};

// A retired workspace no longer owns GPU previews or publishes to the editor.
// Either worker can finish while the other waits for a driver call to return.
struct RendererFrontend::RetiredCameraWorkspaces {
  RetiredCameraWorkspaces() {
    queued_.reserve(workers_.size());
    for (auto& worker : workers_)
      worker = std::jthread([this](std::stop_token stop) { run(stop); });
  }

  ~RetiredCameraWorkspaces() {
    for (auto& worker : workers_) worker.request_stop();
    wake_.notify_all();
  }

  bool hasRoom() { return pending() < workers_.size(); }

  std::size_t pending() {
    const std::lock_guard lock(mutex_);
    return inFlight_;
  }

  void push(std::shared_ptr<LiveCamerasState> workspace) {
    assert(workspace->frameSlots.empty());
    {
      const std::lock_guard lock(mutex_);
      assert(inFlight_ < workers_.size());
      queued_.push_back(std::move(workspace));
      ++inFlight_;
    }
    wake_.notify_one();
  }

 private:
  void run(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    while (wake_.wait(lock, stop, [&] { return !queued_.empty(); })) {
      auto workspace = std::move(queued_.back());
      queued_.pop_back();
      lock.unlock();
      workspace->cancelBackgroundWork();
      workspace.reset();
      lock.lock();
      --inFlight_;
    }
  }

  std::mutex mutex_;
  std::condition_variable_any wake_;
  std::vector<std::shared_ptr<LiveCamerasState>> queued_;
  std::size_t inFlight_{};
  std::array<std::jthread, 2> workers_;
};

std::vector<ui::ReviewInspectionCameraCandidate> RendererFrontend::reviewInspectionCameraEvidenceCandidates() const {
  std::vector<ui::ReviewInspectionCameraCandidate> candidates;
  if (!liveCameras_) return candidates;
  const auto& state = *liveCameras_;
  if (!state.sessionAsset || !state.sessionRevision) return candidates;
  const auto* asset = findReviewCameraAsset(state.sessionAsset->id);
  if (!asset || *asset != *state.sessionAsset) return candidates;
  for (const auto& tile : state.tiles) {
    if (tile->evidenceOnly || !tile->archive || !tile->media || !tile->presentedArchiveFrame) continue;
    if (tile->follow && state.group.playing) continue;
    const auto playback = tile->archive->snapshot();
    if (playback.status != PlaybackStatus::Paused || !playback.frame || !playback.index ||
        !playback.frameSerial || playback.frameSerial + tile->serialBase != tile->presented) continue;
    const auto& frame = *tile->presentedArchiveFrame;
    const auto time = tile->follow ? frame.sessionNs : frame.mediaNs;
    if (!time) continue;
    util::ReviewInspectionEvidence link{.sessionAsset = asset->id, .revision = *state.sessionRevision,
        .robotId = tile->robot, .cameraId = tile->camera, .timeNs = *time, .sessionTime = tile->follow};
    auto label = std::format("{} / {} · {} ns ({})", tile->robot, tile->camera, *time,
        tile->follow ? "session" : "media");
    candidates.push_back({tile->id, std::move(link), std::move(label)});
  }
  return candidates;
}

ui::ReviewInspectionCameraEvidence RendererFrontend::queryReviewInspectionCameraEvidence(
    const util::ReviewInspectionEvidence& link) {
  CameraEvidence answer{.requestedNs = link.timeNs, .sessionTime = link.sessionTime};
  const auto* asset = findReviewCameraAsset(link.sessionAsset);
  if (!asset || asset->kind != AssetKind::CameraSession) {
    answer.status = EvidenceStatus::Missing;
    answer.detail = "The saved camera session asset is missing.";
    return answer;
  }
  if (!liveCameras_) liveCameras_ = std::make_shared<LiveCamerasState>(svc_.config, false);
  const auto* verified = liveCameras_->verifiedEvidenceCatalog(*asset);
  if (!verified) {
    answer.status = EvidenceStatus::Loading;
    answer.detail = "Waiting to verify the recorded session.";
    return answer;
  }
  if (verified->revision && *verified->revision != link.revision) {
    answer.status = EvidenceStatus::Changed;
    answer.detail = "The recording revision differs from the saved evidence.";
    return answer;
  }
  answer.status = verified->status;
  answer.detail = verified->detail;
  if (!verified->catalog) return answer;
  const auto index = evidenceTrack(*verified->catalog, link);
  if (!index) {
    answer.status = EvidenceStatus::Unavailable;
    answer.detail = "This robot and camera track is absent from the saved session.";
    return answer;
  }
  readEvidenceInterval(answer, *verified->catalog, *index, link);
  return answer;
}

void RendererFrontend::openReviewInspectionCameraEvidence(const util::ReviewInspectionEvidence& link) {
  auto* gui = subs_.guiManager.get();
  const auto* asset = findReviewCameraAsset(link.sessionAsset);
  if (!gui || !asset || asset->kind != AssetKind::CameraSession)
    throw std::invalid_argument("The saved inspection recording is unavailable or changed.");
  if (!video::VideoDecoder::backendAvailable())
    throw std::runtime_error("Enable the optional video decoder to open recorded evidence.");
  if (!liveCameras_) liveCameras_ = std::make_shared<LiveCamerasState>(svc_.config, false);
  auto& state = *liveCameras_;
  state.requestEvidencePlayback(link, *asset);
  if (!gui->liveCamerasVisible()) state.evidenceOpenedPanel = true;
  gui->setLiveCamerasVisible(true);
}

bool RendererFrontend::hasReviewCameraLayout() const {
  return liveCameras_ && (liveCameras_->layoutTileCount() != 0 || liveCameras_->sessionAsset.has_value() ||
      (subs_.guiManager && subs_.guiManager->liveCamerasVisible() && !liveCameras_->evidenceOpenedPanel));
}

void RendererFrontend::addCaptureReviewRecording(const std::filesystem::path& path) {
  if (!subs_.guiManager) throw std::invalid_argument("Capture addRecording requires the editor");
  if (!liveCameras_) liveCameras_ = std::make_shared<LiveCamerasState>(svc_.config);
  auto& state = *liveCameras_;
  const auto before = state.tiles.size();
  state.addFile(path);
  if (state.tiles.size() == before) throw std::runtime_error("Capture addRecording needs a free camera tile");
  // Only scripted capture waits here. The next scripted command must observe
  // the same verified tile and asset that interactive Open publishes on poll.
  auto& tile = *state.tiles.back();
  tile.mediaJob->worker.join();
  state.pollFiles(*this);
  if (!tile.media) {
    const auto message = tile.mediaError;
    state.tiles.pop_back();
    throw std::runtime_error("Capture could not commit the recording: " + message);
  }
}

void RendererFrontend::captureReviewCameraLayout(util::ReviewProject& project, bool requireReady) const {
  project.cameraLayout.reset();
  std::set<std::string_view> used;
  for (const auto& node : project.sceneObjects.nodes) if (node.asset) used.insert(*node.asset);
  for (const auto& evidence : project.inspectionEvidence) used.insert(evidence.sessionAsset);
  if (hasReviewCameraLayout()) {
    const auto& state = *liveCameras_;
    if (requireReady && state.loader)
      throw std::runtime_error("Wait for the camera session verification before saving this layout.");
    if (requireReady && state.catalog && !state.sessionAsset)
      throw std::runtime_error("Finish recording and reopen the finalized camera session before saving this layout.");
    auto& layout = project.cameraLayout.emplace();
    layout.columns = static_cast<std::uint32_t>(state.controls.columns());
    layout.visible = subs_.guiManager && subs_.guiManager->liveCamerasVisible() && !state.evidenceOpenedPanel;
    if (state.sessionAsset) {
      layout.sessionAsset = state.sessionAsset->id;
      auto group = state.group;
      if (requireReady) group.tick(Clock::now());
      layout.sessionPositionNs = group.cursor;
      layout.sessionSpeed = state.group.speed;
      used.insert(state.sessionAsset->id);
    }
    for (const auto& tile : state.tiles) {
      if (tile->evidenceOnly) continue;
      if (tile->source != Source::Live && (!tile->media || (tile->source == Source::Archive && !layout.sessionAsset))) {
        if (requireReady) throw std::runtime_error(tile->mediaError.empty() ?
            "Wait for the recording verification before saving this layout." : tile->mediaError);
        continue;
      }
      SavedTile saved;
      saved.id = tile->id;
      saved.followSession = tile->follow && layout.sessionAsset.has_value();
      if (tile->source == Source::Live) {
        saved.source = SavedSource::Live;
        saved.robotId = tile->robot;
        saved.cameraId = tile->camera;
      } else {
        saved.source = tile->source == Source::File ? SavedSource::File : SavedSource::Archive;
        saved.asset = tile->media->id;
        const auto position = tile->positionForSave(requireReady);
        saved.positionNs = position.time;
        saved.holdLastFrameAtEnd = position.holdLastFrameAtEnd;
        saved.speed = tile->savedSpeed;
        if (tile->source == Source::Archive) {
          saved.robotId = tile->robot;
          saved.cameraId = tile->camera;
        }
        used.insert(tile->media->id);
      }
      if (state.savedPin() == tile->id) layout.pinnedTile = tile->id;
      layout.tiles.push_back(std::move(saved));
    }
  }
  std::erase_if(project.sceneObjects.assets, [&](const auto& asset) {
    return (asset.kind == AssetKind::VideoFile || asset.kind == AssetKind::CameraSession) && !used.contains(asset.id);
  });
}

void RendererFrontend::prepareReviewCameraWorkspaceSwitch() {
  if (!liveCameras_) return;
  if (!retiredCameraWorkspaces_)
    retiredCameraWorkspaces_ = std::make_shared<RetiredCameraWorkspaces>();
  if (!retiredCameraWorkspaces_->hasRoom())
    throw std::runtime_error("Camera workspaces are still closing. Try opening the project again shortly.");
}

void RendererFrontend::restoreReviewCameraLayout(const util::ReviewProject& project) {
  auto* gui = subs_.guiManager.get();
  if (!gui) return;
  const bool configuredStartup = !liveCameras_ && !project.cameraLayout &&
      (svc_.config.liveCameras || !svc_.config.cameraSessionPath.empty());
  if (liveCameras_ && !liveCameras_->frameSlots.empty()) {
    if (vkDeviceWaitIdle(svc_.ctx.deviceWrapper->device()) != VK_SUCCESS)
      throw std::runtime_error("Could not retire the previous camera workspace.");
    retireLiveCameraResources();
  }
  auto workspace = std::make_shared<LiveCamerasState>(svc_.config, configuredStartup);
  if (liveCameras_) retiredCameraWorkspaces_->push(std::move(liveCameras_));
  liveCameras_ = std::move(workspace);
  gui->setLiveCamerasVisible(configuredStartup || (project.cameraLayout && project.cameraLayout->visible));
  if (project.cameraLayout) liveCameras_->restore(*project.cameraLayout, project.sceneObjects);
}

void RendererFrontend::retireLiveCameraResources() {
  // The caller retired all submissions before resetting the ImGui backend.
  if (liveCameras_) liveCameras_->frameSlots.clear();
}

void RendererFrontend::shutdownLiveCameraWorkspaces() {
  if (liveCameras_) liveCameras_->cancelBackgroundWork();
  liveCameras_.reset();
  retiredCameraWorkspaces_.reset();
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
  try {
    state.followAssetRevisions(*this);
    state.pollSession(*this, now);
    state.pollFiles(*this);
    state.pollEvidencePlayback(*this);
  } catch (const std::exception& error) {
    state.message = error.what();
  }
  state.group.tick(now);
  if (state.frameSlots.empty()) state.frameSlots.resize(svc_.config.maxFramesInFlight);
  auto& slots = state.frameSlots.at(frame_.currentFrame);
  const auto live = state.cameras ? state.cameras->snapshots() : std::vector<video::CameraFeedSnapshot>{};
  if (!gui->liveCamerasVisible()) {
    state.evidenceOpenedPanel = false;
    slots.clear();
    for (auto& tile : state.tiles) state.refresh(*tile, live, now);
    return;
  }

  auto view = state.workspaceView();
  const auto pinned = state.controls.pinnedTile();
  const bool pinActive = pinned && state.find(*pinned);
  // Only this frame slot's fence has retired. Other slots remain alive until
  // their respective fences are waited on in later draw calls.
  std::erase_if(slots, [&](const auto& entry) { return !state.find(entry.first) || (pinActive && entry.first != *pinned); });
  for (auto& [_, slot] : slots) if (slot) slot->pendingSerial = 0;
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
  if (!open) {
    gui->setLiveCamerasVisible(false);
    state.evidenceOpenedPanel = false;
  }
  for (auto& request : state.controls.consumeRequests()) {
    try { state.apply(*this, std::move(request), now); }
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
    if (slot->pendingSerial) {
      slot->uploadedSerial = std::exchange(slot->pendingSerial, 0);
      ++state.previewUploadCopies;
      state.previewUploadBytes += std::uint64_t(slot->extent.width) * slot->extent.height * 4;
    }
    const auto tile = state.find(id);
    if (!tile || tile->serial != slot->uploadedSerial) continue;
    observePresentation(*tile, now);
    if (tile->source == Source::Live && tile->drawn) state.cameras->acknowledge(tile->index, tile->serial);
  }
}

void RendererFrontend::appendLiveCameraTelemetry(Json& json) const {
  if (!liveCameras_) return;
  liveCameras_->telemetry(json);
  json["cameraPlayer"]["workspacesClosing"] =
      retiredCameraWorkspaces_ ? retiredCameraWorkspaces_->pending() : 0u;
}

} // namespace container::renderer
