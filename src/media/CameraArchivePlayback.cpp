#include "Container/media/CameraArchivePlayback.h"

#include "CameraPreviewImage.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace container::video {
namespace {

using Clock = std::chrono::steady_clock;
using Status = PlaybackStatus;
using Availability = CameraTimelineStatus;
using namespace std::chrono_literals;

struct MediaClock {
  Clock::time_point started;
  int64_t origin{};
  double speed{1.0};

  int64_t time(Clock::time_point now = Clock::now()) const noexcept {
    const auto elapsed = std::chrono::duration<long double, std::nano>(now - started).count();
    const auto advance = std::max(0.0L, elapsed * speed);
    constexpr auto max = (std::numeric_limits<int64_t>::max)();
    if (advance >= static_cast<long double>(max - origin)) return max;
    return origin + static_cast<int64_t>(advance);
  }
};

bool sameFrame(const std::optional<CameraSessionFrameRef>& a, const std::optional<CameraSessionFrameRef>& b) noexcept {
  return a && b && a->frameIndex == b->frameIndex;
}

Availability independentAvailability(const CameraSessionFrameRef& frame) noexcept {
  return frame.sessionNs ? Availability::Available : Availability::Unsynchronized;
}

} // namespace

class CameraArchivePlayback::Impl {
 public:
  Impl() : worker_([this](std::stop_token shutdown) { run(shutdown); }) {}
  ~Impl() {
    worker_.request_stop();
    {
      const std::lock_guard lock(mutex_);
      interrupt_.request_stop();
    }
    changed_.notify_all();
  }

  void open(std::shared_ptr<const CameraSessionReader> catalog, std::size_t track) {
    const std::lock_guard lock(mutex_);
    invalidate();
    catalog_ = std::move(catalog);
    track_ = track;
    resetCursor_ = true;
    state_ = {.speed = state_.speed};
    if (!catalog_ || track >= catalog_->tracks().size()) {
      catalog_.reset();
    } else if (!VideoDecoder::backendAvailable()) {
      state_.status = Status::Unavailable;
      state_.message = "Enable the optional FFmpeg decoder to play camera archives.";
    } else if (auto first = catalog_->frame(track, 0)) {
      enqueue(*first, Status::Opening, independentAvailability(*first));
    } else {
      state_.status = Status::Paused;
    }
    changed_.notify_all();
  }

  void close() {
    const std::lock_guard lock(mutex_);
    invalidate();
    catalog_.reset();
    resetCursor_ = true;
    state_ = {.speed = state_.speed};
    changed_.notify_all();
  }

  void seekTime(int64_t time, bool session, bool follow, bool holdLastFrameAtEnd = false) {
    const std::lock_guard lock(mutex_);
    if (!available()) return;
    const auto target = session ? catalog_->at(track_, time) : catalog_->atMedia(track_, time);
    state_.requestedSessionNs = session ? std::optional{time} : std::nullopt;
    state_.requestedMediaNs = session ? std::nullopt : std::optional{time};
    const bool alreadyFollowing = following_;
    following_ = follow;
    clock_.reset();
    pausedMediaNs_.reset();
    const auto availability = !session && target.frame ? independentAvailability(*target.frame) : target.status;
    if (holdLastFrameAtEnd && !session && availability == Availability::Ended &&
        catalog_->tracks()[track_].mediaEndNs == time) {
      advanceRevision(true);
      holdMediaEnd();
    } else if (!target.frame) {
      if (state_.frame || desired_ || state_.availability != availability || state_.status == Status::Opening) {
        advanceRevision(true);
        state_.frame.reset();
        state_.index.reset();
      }
      state_.availability = availability;
      state_.status = availability == Availability::Ended ? Status::Ended : Status::Paused;
      state_.message.clear();
    } else if (state_.frame && sameFrame(state_.index, target.frame)) {
      if (!sameFrame(desired_, target.frame)) advanceRevision(true);
      desired_ = target.frame;
      state_.availability = availability;
      state_.status = Status::Paused;
      state_.message.clear();
    } else if (!follow || !alreadyFollowing || !sameFrame(desired_, target.frame)) {
      // A newer nearby follow target can use the decoder's current work. A
      // jump, seek, close, or gap interrupts it. Old results never publish.
      const bool continueDecode = alreadyFollowing && follow && inFlight_ &&
          inFlight_->segmentOrdinal == target.frame->segmentOrdinal && target.frame->frameIndex > inFlight_->frameIndex &&
          target.frame->frameIndex - inFlight_->frameIndex <= 8;
      advanceRevision(!continueDecode);
      if (!follow) {
        state_.frame.reset();
        state_.index.reset();
      }
      enqueue(*target.frame, Status::Seeking, availability);
    }
    changed_.notify_all();
  }

  void seekFrame(std::size_t index) {
    const std::lock_guard lock(mutex_);
    if (!available()) return;
    if (const auto selected = catalog_->frame(track_, index)) selectFrame(*selected);
  }

  void step(bool previous) {
    const std::lock_guard lock(mutex_);
    if (!available()) return;
    auto from = desired_ ? desired_ : state_.index;
    const auto count = catalog_->tracks()[track_].frameCount;
    if (count == 0) return;
    if (!following_ && (clock_ || pausedMediaNs_ || state_.availability == Availability::Gap)) {
      const auto cursor = clock_ ? std::optional{clock_->time()} :
          pausedMediaNs_ ? pausedMediaNs_ : state_.requestedMediaNs;
      if (cursor) {
        const auto sample = catalog_->atMedia(track_, *cursor);
        if (const auto prior = sample.mediaGapPreviousFrameIndex) {
          const auto index = previous ? *prior : *prior + 1;
          if (const auto selected = catalog_->frame(track_, index)) selectFrame(*selected);
          return;
        }
        if (sample.frame && (!from || state_.availability == Availability::Gap))
          from = sample.frame;
      }
    }
    auto index = from ? from->frameIndex : 0;
    if (!from && previous && state_.status == Status::Ended) index = count - 1;
    if (from && previous && index > 0) --index;
    if (from && !previous && index + 1 < count) ++index;
    if (const auto selected = catalog_->frame(track_, index)) selectFrame(*selected);
  }

  void toggle() {
    const std::lock_guard lock(mutex_);
    if (!available()) return;
    if (clock_) {
      const auto now = clock_->time();
      clock_.reset();
      advanceRevision(true);
      if (now >= *catalog_->tracks()[track_].mediaEndNs) {
        holdMediaEnd();
      } else {
        pausedMediaNs_ = now;
        state_.status = Status::Paused;
      }
      changed_.notify_all();
      return;
    }
    const auto start = playbackStart();
    if (!start) return;
    advanceRevision(true);
    pausedMediaNs_.reset();
    following_ = false;
    clock_ = MediaClock{Clock::now(), *start, state_.speed};
    state_.requestedSessionNs.reset();
    state_.requestedMediaNs.reset();
    state_.status = Status::Playing;
    state_.message.clear();
    changed_.notify_all();
  }

  void setSpeed(double speed) {
    if (!std::isfinite(speed) || speed < 0.125 || speed > 8.0)
      throw std::invalid_argument("Playback speed must be from 0.125 to 8.0.");
    const std::lock_guard lock(mutex_);
    if (speed == state_.speed) return;
    if (clock_) {
      const auto now = Clock::now();
      clock_ = MediaClock{now, clock_->time(now), speed};
    }
    state_.speed = speed;
    changed_.notify_all();
  }

  CameraArchivePlaybackSnapshot snapshot(bool samplePlayingPosition) const {
    const std::lock_guard lock(mutex_);
    auto snapshot = state_;
    snapshot.playbackMediaNs = pausedMediaNs_;
    if (samplePlayingPosition && clock_) {
      const auto end = *catalog_->tracks()[track_].mediaEndNs;
      snapshot.playbackMediaNs = std::min(clock_->time(), end);
      if (*snapshot.playbackMediaNs == end) snapshot.status = Status::Ended;
    }
    snapshot.canTogglePlayback = available() && (clock_.has_value() || playbackStart().has_value());
    return snapshot;
  }

 private:
  struct Work {
    std::shared_ptr<const CameraSessionReader> catalog;
    std::size_t track{};
    CameraSessionFrameRef frame;
    Availability availability{};
    uint64_t revision{};
    std::stop_token interrupt;
  };

  bool available() const noexcept { return catalog_ && state_.status != Status::Unavailable; }

  std::optional<int64_t> playbackStart() const {
    if (!catalog_->tracks()[track_].mediaEndNs) return std::nullopt;
    // A seek to the end clears the preview, but Play still restarts the track.
    if (state_.status == Status::Ended) return 0;
    if (pausedMediaNs_) return pausedMediaNs_;
    if (state_.status == Status::Paused && state_.availability == Availability::Gap && state_.requestedMediaNs)
      return state_.requestedMediaNs;
    if (!state_.frame || !state_.index || !state_.index->mediaNs) return std::nullopt;
    const auto &frame = *state_.index;
    const auto start = *frame.mediaNs;
    if (state_.status != Status::Paused || following_ || !frame.mediaEndNs || *frame.mediaEndNs <= start)
      return start;
    const auto end = *frame.mediaEndNs;
    if (const auto time = state_.requestedMediaNs; time && *time >= start && *time < end)
      return time;
    if (const auto time = state_.requestedSessionNs)
      return frame.mediaTimeAtSession(*time).value_or(start);
    return start;
  }

  void advanceRevision(bool interrupt) {
    if (interrupt) interrupt_.request_stop();
    ++revision_;
    pending_.reset();
    desired_.reset();
  }

  void invalidate() {
    advanceRevision(true);
    clock_.reset();
    pausedMediaNs_.reset();
    following_ = false;
  }

  void enqueue(CameraSessionFrameRef frame, Status status, Availability availability) {
    desired_ = frame;
    pending_ = frame;
    state_.availability = availability;
    state_.status = status;
    state_.message.clear();
  }

  void selectFrame(CameraSessionFrameRef selected) {
    invalidate();
    state_.requestedSessionNs.reset();
    state_.requestedMediaNs = selected.mediaNs;
    if (state_.frame && sameFrame(state_.index, selected)) {
      desired_ = selected;
      state_.status = Status::Paused;
      state_.availability = independentAvailability(selected);
      state_.message.clear();
    } else {
      enqueue(selected, Status::Seeking, independentAvailability(selected));
    }
    changed_.notify_all();
  }

  void holdMediaEnd() {
    const auto& track = catalog_->tracks()[track_];
    pausedMediaNs_ = track.mediaEndNs;
    state_.requestedMediaNs.reset();
    state_.availability = Availability::Ended;
    state_.status = Status::Ended;
    state_.message.clear();
    const auto last = track.frameCount ? catalog_->frame(track_, track.frameCount - 1) : std::nullopt;
    if (last && (!state_.frame || !sameFrame(state_.index, last))) {
      state_.frame.reset();
      state_.index.reset();
      enqueue(*last, Status::Ended, Availability::Ended);
    }
  }

  // Called with the mutex held but performs no I/O. The media clock skips
  // superseded frames if this tile takes longer to decode than its neighbors.
  std::chrono::milliseconds schedule() {
    const auto now = clock_->time();
    const auto target = catalog_->atMedia(track_, now);
    if (target.status == Availability::Ended) {
      clock_.reset();
      holdMediaEnd();
      return 0ms;
    }
    if (!target.frame) {
      state_.frame.reset();
      state_.index.reset();
      state_.availability = target.status;
      return 16ms;
    }
    if (!state_.frame || !sameFrame(state_.index, target.frame)) {
      enqueue(*target.frame, Status::Playing, independentAvailability(*target.frame));
      return 0ms;
    }
    const auto remaining = static_cast<long double>(*target.frame->mediaEndNs - now) / clock_->speed;
    const auto duration = std::chrono::duration<long double, std::nano>(remaining);
    return std::clamp(std::chrono::ceil<std::chrono::milliseconds>(duration), 1ms, 1000ms);
  }

  void run(std::stop_token shutdown) {
    CameraSessionDecodeCursor cursor;
    while (!shutdown.stop_requested()) {
      Work work;
      {
        std::unique_lock lock(mutex_);
        if (std::exchange(resetCursor_, false)) {
          lock.unlock();
          cursor.reset();
          continue;
        }
        if (!pending_ && clock_) {
          const auto delay = schedule();
          if (!pending_ && delay > 0ms) {
            const auto revision = revision_;
            const auto anchor = clock_->started;
            const auto speed = clock_->speed;
            changed_.wait_for(lock, shutdown, delay, [this, revision, anchor, speed] {
              return pending_ || resetCursor_ || !clock_ || revision_ != revision ||
                     clock_->started != anchor || clock_->speed != speed;
            });
            continue;
          }
        }
        if (!pending_) {
          changed_.wait(lock, shutdown, [this] { return pending_ || resetCursor_ || clock_; });
          continue;
        }
        if (shutdown.stop_requested()) return;
        inFlight_ = std::exchange(pending_, std::nullopt);
        interrupt_ = std::stop_source{};
        work = {catalog_, track_, *inFlight_, state_.availability, revision_, interrupt_.get_token()};
      }
      try {
        auto frame = work.catalog->decode(work.track, work.frame.frameIndex, cursor, work.interrupt);
        limitCameraPreview(frame.width, frame.height, frame.rgba);
        auto picture = std::make_shared<const VideoFrame>(std::move(frame));
        const std::lock_guard lock(mutex_);
        inFlight_.reset();
        if (shutdown.stop_requested() || work.interrupt.stop_requested()) continue;
        const bool late = work.revision != revision_ && following_ && desired_ && catalog_ == work.catalog &&
            track_ == work.track && desired_->segmentOrdinal == work.frame.segmentOrdinal &&
            desired_->frameIndex > work.frame.frameIndex;
        if (work.revision != revision_ && !late) continue;
        state_.frame = std::move(picture);
        state_.index = work.frame;
        state_.availability = work.availability;
        state_.frameSerial = ++lastFrameSerial_;
        if (work.availability != Availability::Ended)
          state_.status = late ? Status::Seeking : clock_ ? Status::Playing : Status::Paused;
        state_.message.clear();
      } catch (const std::exception& error) {
        const std::lock_guard lock(mutex_);
        inFlight_.reset();
        if (work.revision != revision_ || shutdown.stop_requested() || work.interrupt.stop_requested()) continue;
        clock_.reset();
        state_.frame.reset();
        state_.index.reset();
        state_.status = Status::Failed;
        state_.message = error.what();
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable_any changed_;
  std::shared_ptr<const CameraSessionReader> catalog_;
  std::size_t track_{};
  std::optional<MediaClock> clock_;
  std::optional<int64_t> pausedMediaNs_;
  std::optional<CameraSessionFrameRef> desired_, pending_, inFlight_;
  bool following_{}, resetCursor_{};
  uint64_t revision_{}, lastFrameSerial_{};
  std::stop_source interrupt_;
  CameraArchivePlaybackSnapshot state_;
  std::jthread worker_;
};

CameraArchivePlayback::CameraArchivePlayback() : impl_(std::make_unique<Impl>()) {}
CameraArchivePlayback::~CameraArchivePlayback() = default;
void CameraArchivePlayback::open(std::shared_ptr<const CameraSessionReader> catalog, std::size_t trackIndex) {
  impl_->open(std::move(catalog), trackIndex);
}
void CameraArchivePlayback::seek(int64_t sessionNanoseconds) { impl_->seekTime(sessionNanoseconds, true, false); }
void CameraArchivePlayback::follow(int64_t sessionNanoseconds) { impl_->seekTime(sessionNanoseconds, true, true); }
void CameraArchivePlayback::seekMedia(int64_t mediaNanoseconds, bool holdLastFrameAtEnd) {
  impl_->seekTime(mediaNanoseconds, false, false, holdLastFrameAtEnd);
}
void CameraArchivePlayback::seekFrame(std::size_t index) { impl_->seekFrame(index); }
void CameraArchivePlayback::stepBackward() { impl_->step(true); }
void CameraArchivePlayback::stepForward() { impl_->step(false); }
void CameraArchivePlayback::togglePlayback() { impl_->toggle(); }
void CameraArchivePlayback::setSpeed(double speed) { impl_->setSpeed(speed); }
void CameraArchivePlayback::close() { impl_->close(); }
CameraArchivePlaybackSnapshot CameraArchivePlayback::snapshot(bool samplePlayingPosition) const {
  return impl_->snapshot(samplePlayingPosition);
}

} // namespace container::video
