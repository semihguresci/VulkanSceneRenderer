#include "Container/media/VideoPlayback.h"

#include "CameraPreviewImage.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace container::video {
namespace {

using Clock = std::chrono::steady_clock;
using Status = PlaybackStatus;

long double secondsFromTicks(long double ticks, TimeBase base) {
  return ticks * base.numerator / base.denominator;
}

struct PlaybackClock {
  Clock::time_point anchor;
  int64_t originPts{};
  double speed{1.0};
  long double mediaSecondsAtAnchor{};

  [[nodiscard]] long double positionAt(Clock::time_point now) const {
    return mediaSecondsAtAnchor + std::chrono::duration<long double>(now - anchor).count() * speed;
  }

  void setSpeed(double newSpeed) {
    const auto now = Clock::now();
    mediaSecondsAtAnchor = positionAt(now);
    anchor = now;
    speed = newSpeed;
  }

  [[nodiscard]] long double timeFromOrigin(int64_t pts, TimeBase base, int64_t duration = 0) const {
    const uint64_t offset = pts >= originPts
        ? static_cast<uint64_t>(pts) - static_cast<uint64_t>(originPts) : 0;
    const long double ticks = static_cast<long double>(offset) + std::max<int64_t>(0, duration);
    return secondsFromTicks(ticks, base);
  }

  [[nodiscard]] Clock::time_point deadline(int64_t nextPts, TimeBase base, int64_t duration = 0) const {
    const auto now = Clock::now();
    const auto target = timeFromOrigin(nextPts, base, duration);
    const long double delay = (target - positionAt(now)) / speed;
    // Break unusually long timestamp gaps into bounded, interruptible waits.
    const auto wait = std::chrono::duration<long double>(std::clamp(delay, 0.0L, 3600.0L));
    return now + std::chrono::duration_cast<Clock::duration>(wait);
  }
};

} // namespace

class VideoPlayback::Impl {
public:
  enum class Action { Open, Toggle, Step, Previous, Seek, Close };

  explicit Impl(bool limitPreview)
      : limitPreview_(limitPreview), worker_([this](std::stop_token stop) { run(stop); }) {}

  ~Impl() {
    worker_.request_stop();
    {
      std::scoped_lock lock(mutex_);
      interrupt_.request_stop();
    }
    changed_.notify_all();
  }

  bool request(Action action, std::filesystem::path path = {}, int64_t pts = 0,
               uint64_t nanosecondsAfterPts = 0) {
    std::scoped_lock lock(mutex_);
    if (!backend_) return false;
    if (action == Action::Open) {
      state_ = {.speed = state_.speed};
      state_.path = path;
      state_.status = Status::Opening;
    } else if (action == Action::Close) {
      state_ = {.speed = state_.speed};
    } else {
      if (!state_.frame || state_.status == Status::Failed || state_.status == Status::Opening) return false;
      if (action == Action::Seek) {
        state_.requestedPts = pts;
        state_.status = Status::Seeking;
      } else {
        if (state_.status == Status::Seeking) return false;
        if (action == Action::Step || action == Action::Previous) {
          pts = state_.frame->pts;
          state_.requestedPts.reset();
          state_.status = Status::Seeking;
        }
      }
    }
    if (action == Action::Open || action == Action::Close || action == Action::Seek)
      interrupt_.request_stop();
    pending_ = Command{action, std::move(path), pts, nanosecondsAfterPts};
    state_.playbackPosition.reset();
    if (action == Action::Toggle && state_.status == Status::Playing) {
      // Saving can sample the pause before the worker publishes Paused.
      pending_->pausePosition = clock_->positionAt(Clock::now());
      state_.playbackPosition = positionAt(*pending_->pausePosition);
    }
    ++ticket_;
    changed_.notify_one();
    return true;
  }

  void setSpeed(double speed) {
    if (!std::isfinite(speed) || speed < 0.125 || speed > 8.0)
      throw std::invalid_argument("Playback speed must be from 0.125 to 8.0.");
    std::scoped_lock lock(mutex_);
    if (speed == state_.speed) return;
    if (state_.status == Status::Playing) clock_->setSpeed(speed);
    state_.speed = speed;
    ++rateRevision_;
    changed_.notify_one();
  }

  [[nodiscard]] PlaybackSnapshot snapshot(bool samplePlayingPosition) const {
    std::scoped_lock lock(mutex_);
    auto snapshot = state_;
    if (samplePlayingPosition && state_.status == Status::Playing && !snapshot.playbackPosition)
      snapshot.playbackPosition = positionAt(clock_->positionAt(Clock::now()));
    return snapshot;
  }

private:
  [[nodiscard]] std::optional<VideoPlaybackPosition> positionAt(long double mediaSeconds) const {
    const auto pts = state_.frame->pts;
    const auto frameTime = clock_->timeFromOrigin(pts, state_.description->timeBase);
    const auto offsetNs = std::max(0.0L, mediaSeconds - frameTime) * 1'000'000'000;
    constexpr auto limit = static_cast<long double>(std::numeric_limits<uint64_t>::max()) + 1.0L;
    if (offsetNs >= limit) return std::nullopt;
    return VideoPlaybackPosition{pts, static_cast<uint64_t>(offsetNs)};
  }

  struct Command {
    Action action;
    std::filesystem::path path;
    int64_t pts;
    uint64_t nanosecondsAfterPts;
    std::optional<long double> pausePosition{};
  };

  struct DecoderState {
    static constexpr uint32_t maxOccurrences = 512;
    std::filesystem::path path;
    std::unique_ptr<VideoDecoder> decoder;
    std::optional<VideoFrame> ahead;
    std::optional<int64_t> firstPts, presentedPts;
    // Unknown after a floor seek, which returns the last frame at that PTS.
    // A seek before the clip returns the first occurrence, as does opening it.
    std::optional<uint32_t> occurrence;

    [[nodiscard]] std::optional<VideoFrame> next(std::stop_token stop) {
      return ahead ? std::exchange(ahead, {}) : decoder->next(stop);
    }

    void noteSequential(int64_t pts) noexcept {
      if (presentedPts != pts) occurrence = 0;
      else if (occurrence && *occurrence < maxOccurrences) ++*occurrence;
      presentedPts = pts;
    }

    std::optional<VideoFrame> firstAt(int64_t pts, std::stop_token stop) {
      ahead.reset();
      if (pts == *firstPts) {
        // A timestamp seek at the start would pick the last duplicate there.
        decoder.reset();
        decoder = std::make_unique<VideoDecoder>(path, stop);
      } else {
        (void)decoder->seek(pts - 1, stop);
      }
      auto frame = decoder->next(stop);
      if (!frame || frame->pts != pts) throw std::runtime_error("Could not recover the requested frame occurrence.");
      return frame;
    }

    std::optional<VideoFrame> previous(int64_t pts, std::stop_token stop) {
      auto index = occurrence;
      if (!index) {
        // Recover the ordinal of a timestamp seek's last occurrence. The
        // decoded group is counted, never retained in memory.
        (void)firstAt(pts, stop);
        index = 0;
        while (auto frame = decoder->next(stop)) {
          if (frame->pts != pts) break;
          if (++*index >= maxOccurrences)
            throw std::runtime_error("Too many frames share this timestamp to step backward.");
        }
        if (*index == 0 && pts == *firstPts) (void)firstAt(pts, stop);
      }

      if (*index == 0) {
        if (pts == *firstPts) {
          occurrence = 0;
          return std::nullopt;
        }
        ahead.reset();
        auto earlier = decoder->seek(pts - 1, stop);
        if (earlier) presentedPts = earlier->pts;
        occurrence.reset();
        return earlier;
      }
      if (*index >= maxOccurrences)
        throw std::runtime_error("Too many frames share this timestamp to step backward.");
      auto frame = firstAt(pts, stop);
      for (uint32_t i = 1; i < *index; ++i) {
        frame.reset();
        frame = decoder->next(stop);
        if (!frame || frame->pts != pts) throw std::runtime_error("Could not recover the previous frame occurrence.");
      }
      occurrence = *index - 1;
      presentedPts = pts;
      return frame;
    }
  };

  // Called with mutex_ held. Only the worker publishes decoded frames.
  void present(VideoFrame frame, Status status) {
    if (state_.description) state_.description->hardware = frame.hardware;
    state_.frame = std::make_shared<const VideoFrame>(std::move(frame));
    state_.frameSerial = ++lastFrameSerial_;
    state_.status = status;
    state_.message.clear();
  }

  void preparePreview(std::optional<VideoFrame>& frame) const {
    if (limitPreview_ && frame) limitCameraPreview(frame->width, frame->height, frame->rgba);
  }

  void command(DecoderState& source, Command input, uint64_t ticket, std::stop_token stop) {
    if (input.action == Action::Close || input.action == Action::Open) {
      source = {};
      if (input.action == Action::Close) return;
      source.path = std::filesystem::absolute(input.path);
      source.decoder = std::make_unique<VideoDecoder>(source.path, stop);
      auto first = source.decoder->next(stop);
      if (!first) throw std::runtime_error("The video has no decodable frames.");
      preparePreview(first);
      source.firstPts = first->pts;
      source.noteSequential(first->pts);
      auto description = source.decoder->description();
      if (!description.startPts) description.startPts = first->pts;
      std::scoped_lock lock(mutex_);
      if (ticket != ticket_) return;
      state_.description = std::move(description);
      present(std::move(*first), Status::Paused);
      return;
    }
    if (!source.decoder) return;

    if (input.action == Action::Seek || input.action == Action::Step || input.action == Action::Previous) {
      std::optional<VideoFrame> frame;
      if (input.action == Action::Previous) {
        frame = source.previous(input.pts, stop);
      } else if (input.action == Action::Step) {
        frame = source.next(stop);
        if (frame) source.noteSequential(frame->pts);
      } else {
        source.ahead.reset();
        frame = source.decoder->seek(input.pts, stop);
        if (frame) {
          source.presentedPts = frame->pts;
          source.occurrence = frame->pts > input.pts ? std::optional{0u} : std::nullopt;
        }
      }
      preparePreview(frame);
      std::scoped_lock lock(mutex_);
      if (ticket != ticket_) return;
      if (frame) {
        if (input.action == Action::Seek && input.pts >= frame->pts) {
          const auto ticks = static_cast<uint64_t>(input.pts) - static_cast<uint64_t>(frame->pts);
          const auto elapsed = secondsFromTicks(static_cast<long double>(ticks), source.decoder->description().timeBase) +
                               static_cast<long double>(input.nanosecondsAfterPts) / 1'000'000'000;
          clock_ = PlaybackClock{Clock::now(), frame->pts, state_.speed, elapsed};
        }
        present(std::move(*frame), Status::Paused);
      } else {
        state_.status = input.action == Action::Previous ? Status::Paused : Status::Ended;
      }
      return;
    }

    std::unique_lock lock(mutex_);
    if (ticket != ticket_ || !state_.frame) return;
    if (input.pausePosition) {
      clock_->mediaSecondsAtAnchor = *input.pausePosition;
      state_.status = Status::Paused;
      return;
    }
    if (state_.status == Status::Ended) {
      source.ahead.reset();
      lock.unlock();
      auto first = source.firstAt(*source.firstPts, stop);
      preparePreview(first);
      lock.lock();
      if (ticket != ticket_) return;
      if (!first) return;
      source.presentedPts.reset();
      source.noteSequential(first->pts);
      state_.requestedPts.reset();
      present(std::move(*first), Status::Playing);
    }
    if (clock_) {
      clock_->anchor = Clock::now();
      clock_->speed = state_.speed;
    } else {
      clock_ = PlaybackClock{Clock::now(), state_.frame->pts, state_.speed};
    }
    state_.requestedPts.reset();
    state_.status = Status::Playing;
  }

  void play(DecoderState& source, uint64_t ticket, std::stop_token stop, std::stop_token shutdown) {
    if (!source.ahead) {
      source.ahead = source.decoder->next(stop);
      preparePreview(source.ahead);
    }
    std::unique_lock lock(mutex_);
    if (ticket != ticket_ || shutdown.stop_requested()) return;
    const auto waitUntil = [&](Clock::time_point deadline) {
      const auto rateRevision = rateRevision_;
      changed_.wait_until(lock, shutdown, deadline, [this, rateRevision] {
        return pending_.has_value() || rateRevision_ != rateRevision;
      });
    };
    if (!source.ahead) {
      if (state_.frame && state_.frame->durationPts.value_or(0) > 0) {
        for (;;) {
          const auto deadline = clock_->deadline(state_.frame->pts, source.decoder->description().timeBase,
                                                 *state_.frame->durationPts);
          if (deadline <= Clock::now()) break;
          waitUntil(deadline);
          if (ticket != ticket_ || shutdown.stop_requested()) return;
        }
      }
      clock_.reset();
      state_.status = Status::Ended;
      return;
    }

    const auto deadline = clock_->deadline(source.ahead->pts, source.decoder->description().timeBase);
    if (deadline > Clock::now()) {
      waitUntil(deadline);
      return; // Recheck the command mailbox and the actual PTS deadline.
    }
    auto ready = std::exchange(source.ahead, {});
    source.noteSequential(ready->pts);
    present(std::move(*ready), Status::Playing);
  }

  void run(std::stop_token stop) {
    DecoderState source;
    while (!stop.stop_requested()) {
      std::optional<Command> input;
      std::stop_token operation;
      uint64_t ticket;
      {
        std::unique_lock lock(mutex_);
        if (state_.status != Status::Playing)
          changed_.wait(lock, stop, [this] { return pending_.has_value(); });
        if (stop.stop_requested()) return;
        input = std::exchange(pending_, {});
        if (input && input->action != Action::Toggle) clock_.reset();
        ticket = ticket_;
        interrupt_ = std::stop_source{};
        operation = interrupt_.get_token();
      }
      try {
        if (input) command(source, std::move(*input), ticket, operation);
        else play(source, ticket, operation, stop);
      } catch (const std::exception& error) {
        {
          std::scoped_lock lock(mutex_);
          if (operation.stop_requested() || stop.stop_requested() || ticket != ticket_) continue;
          state_.status = Status::Failed;
          state_.message = error.what();
          state_.playbackPosition.reset();
          clock_.reset();
        }
        source = {};
      }
    }
  }

  const bool backend_{VideoDecoder::backendAvailable()};
  const bool limitPreview_;
  mutable std::mutex mutex_;
  std::condition_variable_any changed_;
  std::optional<Command> pending_;
  std::stop_source interrupt_;
  // Shared with the UI thread. Pausing retains the clock's position for the next Play.
  std::optional<PlaybackClock> clock_;
  uint64_t rateRevision_{};
  uint64_t ticket_{}, lastFrameSerial_{};
  PlaybackSnapshot state_{.status = backend_ ? Status::Idle : Status::Unavailable};
  std::jthread worker_;
};

VideoPlayback::VideoPlayback(bool limitPreview) : impl_(std::make_unique<Impl>(limitPreview)) {}
VideoPlayback::~VideoPlayback() = default;

void VideoPlayback::open(std::filesystem::path path) { impl_->request(Impl::Action::Open, std::move(path)); }
void VideoPlayback::togglePlayback() { impl_->request(Impl::Action::Toggle); }
void VideoPlayback::stepBackward() { impl_->request(Impl::Action::Previous); }
void VideoPlayback::stepForward() { impl_->request(Impl::Action::Step); }
void VideoPlayback::setSpeed(double speed) { impl_->setSpeed(speed); }
bool VideoPlayback::seek(int64_t pts, uint64_t nanosecondsAfterPts) {
  return impl_->request(Impl::Action::Seek, {}, pts, nanosecondsAfterPts);
}
void VideoPlayback::close() { impl_->request(Impl::Action::Close); }
PlaybackSnapshot VideoPlayback::snapshot(bool samplePlayingPosition) const {
  return impl_->snapshot(samplePlayingPosition);
}

} // namespace container::video
