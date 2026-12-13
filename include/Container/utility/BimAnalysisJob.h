#pragma once

#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <utility>
#include <variant>

namespace container::util {

// One owner thread serializes start, cancellation and publication. As in
// AsyncModelPreparation, the worker owns its input, receives a stop token and
// returns a typed result or exception tagged with the original request. BIM
// checks have no pending slot: a stopping or ready request must retire first.
template<class Input, class Witness, class Result>
class BimAnalysisJob {
  static_assert(std::is_nothrow_move_constructible_v<Witness>);
  static_assert(std::is_nothrow_move_constructible_v<Result>);

public:
  using RequestId = std::uint64_t;
  struct Receipt {
    RequestId requestId;
    Witness witness;
  };
  struct Discarded {};
  struct Completion {
    Receipt receipt;
    std::variant<Result, std::exception_ptr, Discarded> outcome;
  };

  BimAnalysisJob() = default;
  BimAnalysisJob(const BimAnalysisJob&) = delete;
  BimAnalysisJob& operator=(const BimAnalysisJob&) = delete;
  ~BimAnalysisJob() { shutdown(); }

  // Product workers are stateless. The worker never receives the owner's
  // receipt or a reference to the adapter that will publish its result.
  template<class Worker>
  [[nodiscard]] RequestId start(Witness witness, Input input, Worker worker) {
    if (closed_) throw std::logic_error("BIM analysis has shut down");
    if (busy()) throw std::logic_error("The previous BIM analysis has not retired");
    if (last_ == (std::numeric_limits<RequestId>::max)())
      throw std::overflow_error("BIM analysis request IDs exhausted");
    std::stop_source stop;
    auto task = std::async(std::launch::async,
        [input = std::move(input), worker = std::move(worker), token = stop.get_token()]() mutable -> Result {
          return std::invoke(worker, std::as_const(input), token);
        });
    active_.emplace(Active{{++last_, std::move(witness)}, std::move(stop), std::move(task)});
    return last_;
  }

  [[nodiscard]] RequestId lastRequestId() const noexcept { return last_; }
  [[nodiscard]] bool busy() const noexcept { return active_.has_value(); }
  [[nodiscard]] bool stopping() const noexcept { return active_ && active_->stop.stop_requested(); }
  [[nodiscard]] bool ready() const {
    return active_ && active_->task.wait_for(std::chrono::seconds::zero()) == std::future_status::ready;
  }

  void cancel() noexcept {
    if (active_) active_->stop.request_stop();
  }

  void wait() const {
    if (active_) active_->task.wait();
  }

  // Missing or changed inputs permanently revoke publication, even for an
  // already-ready task. A later return to the same witness cannot undo it.
  // Normal frame polling never waits. Capture sequences may explicitly drain.
  [[nodiscard]] std::optional<Completion> take(const std::optional<Witness>& current, bool drain = false) {
    if (!active_) return std::nullopt;
    if (!current || *current != active_->receipt.witness) cancel();
    if (drain) wait();
    else if (!ready()) return std::nullopt;

    auto finished = std::move(*active_);
    active_.reset();
    Completion completion{std::move(finished.receipt), Discarded{}};
    if (!finished.stop.stop_requested()) {
      try {
        completion.outcome.template emplace<0>(finished.task.get());
      } catch (...) {
        completion.outcome.template emplace<1>(std::current_exception());
      }
    }
    return completion;
  }

  void shutdown() noexcept {
    closed_ = true;
    cancel();
    wait();
    active_.reset();
  }

private:
  struct Active {
    Receipt receipt;
    std::stop_source stop;
    std::future<Result> task;
  };
  std::optional<Active> active_;
  RequestId last_{};
  bool closed_{};
};

} // namespace container::util
