#include "Container/media/VideoPlayback.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace container::video {
namespace {

using Clock = std::chrono::steady_clock;
using Status = PlaybackStatus;

struct PlaybackClock {
  Clock::time_point started;
  int64_t originPts{};

  [[nodiscard]] Clock::time_point deadline(int64_t nextPts, TimeBase base, int64_t duration = 0) const {
    const auto now = Clock::now();
    const uint64_t offset = nextPts >= originPts
        ? static_cast<uint64_t>(nextPts) - static_cast<uint64_t>(originPts) : 0;
    const long double ticks = static_cast<long double>(offset) + std::max<int64_t>(0, duration);
    const long double elapsed = std::chrono::duration<long double>(now - started).count();
    const long double delay = ticks * base.numerator / base.denominator - elapsed;
    // Break unusually long timestamp gaps into bounded, interruptible waits.
    const auto wait = std::chrono::duration<long double>(std::clamp(delay, 0.0L, 3600.0L));
    return now + std::chrono::duration_cast<Clock::duration>(wait);
  }
};

} // namespace

class VideoPlayback::Impl {
public:
  enum class Action { Open, Toggle, Step, Seek, Close };

  Impl() : worker_([this](std::stop_token stop) { run(stop); }) {}

  ~Impl() {
    worker_.request_stop();
    {
      std::scoped_lock lock(mutex_);
      interrupt_.request_stop();
    }
    changed_.notify_all();
  }

  void request(Action action, std::filesystem::path path = {}, int64_t pts = 0) {
    std::scoped_lock lock(mutex_);
    if (!backend_) return;
    if (action == Action::Open) {
      state_ = {};
      state_.path = path;
      state_.status = Status::Opening;
    } else if (action == Action::Close) {
      state_ = {};
    } else {
      if (!state_.frame || state_.status == Status::Failed || state_.status == Status::Opening) return;
      if (action == Action::Seek) {
        state_.requestedPts = pts;
        state_.status = Status::Seeking;
      } else {
        if (state_.status == Status::Seeking) return;
        if (action == Action::Step) {
          state_.requestedPts.reset();
          state_.status = Status::Seeking;
        }
      }
    }
    if (action == Action::Open || action == Action::Close || action == Action::Seek)
      interrupt_.request_stop();
    pending_ = Command{action, std::move(path), pts};
    ++ticket_;
    changed_.notify_one();
  }

  [[nodiscard]] PlaybackSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

private:
  struct Command {
    Action action;
    std::filesystem::path path;
    int64_t pts;
  };

  struct DecoderState {
    std::unique_ptr<VideoDecoder> decoder;
    std::optional<VideoFrame> ahead;
    std::optional<int64_t> firstPts;
    std::optional<PlaybackClock> clock;

    [[nodiscard]] std::optional<VideoFrame> next(std::stop_token stop) {
      return ahead ? std::exchange(ahead, {}) : decoder->next(stop);
    }
  };

  // Called with mutex_ held. Only the worker publishes decoded frames.
  void present(VideoFrame frame, Status status) {
    state_.frame = std::make_shared<const VideoFrame>(std::move(frame));
    state_.frameSerial = ++lastFrameSerial_;
    state_.status = status;
    state_.message.clear();
  }

  void command(DecoderState& source, Command input, uint64_t ticket, std::stop_token stop) {
    if (input.action == Action::Close || input.action == Action::Open) {
      source = {};
      if (input.action == Action::Close) return;
      source.decoder = std::make_unique<VideoDecoder>(input.path, stop);
      auto first = source.decoder->next(stop);
      if (!first) throw std::runtime_error("The video has no decodable frames.");
      source.firstPts = first->pts;
      auto description = source.decoder->description();
      if (!description.startPts) description.startPts = first->pts;
      std::scoped_lock lock(mutex_);
      if (ticket != ticket_) return;
      state_.description = std::move(description);
      present(std::move(*first), Status::Paused);
      return;
    }
    if (!source.decoder) return;

    if (input.action == Action::Seek || input.action == Action::Step) {
      source.clock.reset();
      if (input.action == Action::Seek) source.ahead.reset();
      auto frame = input.action == Action::Seek ? source.decoder->seek(input.pts, stop) : source.next(stop);
      std::scoped_lock lock(mutex_);
      if (ticket != ticket_) return;
      if (frame) present(std::move(*frame), Status::Paused);
      else state_.status = Status::Ended;
      return;
    }

    std::unique_lock lock(mutex_);
    if (ticket != ticket_ || !state_.frame) return;
    if (source.clock) {
      source.clock.reset();
      state_.status = Status::Paused;
      return;
    }
    if (state_.status == Status::Ended) {
      source.ahead.reset();
      lock.unlock();
      auto first = source.decoder->seek(*source.firstPts, stop);
      lock.lock();
      if (ticket != ticket_) return;
      if (!first) return;
      state_.requestedPts.reset();
      present(std::move(*first), Status::Playing);
    }
    source.clock = PlaybackClock{Clock::now(), state_.frame->pts};
    state_.requestedPts.reset();
    state_.status = Status::Playing;
  }

  void play(DecoderState& source, uint64_t ticket, std::stop_token stop, std::stop_token shutdown) {
    if (!source.ahead) source.ahead = source.decoder->next(stop);
    std::unique_lock lock(mutex_);
    if (ticket != ticket_ || shutdown.stop_requested()) return;
    if (!source.ahead) {
      if (state_.frame && state_.frame->durationPts.value_or(0) > 0) {
        for (;;) {
          const auto deadline = source.clock->deadline(state_.frame->pts, source.decoder->description().timeBase,
                                                        *state_.frame->durationPts);
          if (deadline <= Clock::now()) break;
          changed_.wait_until(lock, shutdown, deadline, [this] { return pending_.has_value(); });
          if (ticket != ticket_ || shutdown.stop_requested()) return;
        }
      }
      source.clock.reset();
      state_.status = Status::Ended;
      return;
    }

    const auto deadline = source.clock->deadline(source.ahead->pts, source.decoder->description().timeBase);
    if (deadline > Clock::now()) {
      changed_.wait_until(lock, shutdown, deadline, [this] { return pending_.has_value(); });
      return; // Recheck the command mailbox and the actual PTS deadline.
    }
    auto ready = std::exchange(source.ahead, {});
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
        if (!source.clock)
          changed_.wait(lock, stop, [this] { return pending_.has_value(); });
        if (stop.stop_requested()) return;
        input = std::exchange(pending_, {});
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
        }
        source = {};
      }
    }
  }

  const bool backend_{VideoDecoder::backendAvailable()};
  mutable std::mutex mutex_;
  std::condition_variable_any changed_;
  std::optional<Command> pending_;
  std::stop_source interrupt_;
  uint64_t ticket_{}, lastFrameSerial_{};
  PlaybackSnapshot state_{.status = backend_ ? Status::Idle : Status::Unavailable};
  std::jthread worker_;
};

VideoPlayback::VideoPlayback() : impl_(std::make_unique<Impl>()) {}
VideoPlayback::~VideoPlayback() = default;

void VideoPlayback::open(std::filesystem::path path) { impl_->request(Impl::Action::Open, std::move(path)); }
void VideoPlayback::togglePlayback() { impl_->request(Impl::Action::Toggle); }
void VideoPlayback::stepForward() { impl_->request(Impl::Action::Step); }
void VideoPlayback::seek(int64_t pts) { impl_->request(Impl::Action::Seek, {}, pts); }
void VideoPlayback::close() { impl_->request(Impl::Action::Close); }
PlaybackSnapshot VideoPlayback::snapshot() const { return impl_->snapshot(); }

} // namespace container::video
