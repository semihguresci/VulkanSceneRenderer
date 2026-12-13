#pragma once

#include "Container/renderer/bim/BimHardClash.h"
#include "Container/renderer/bim/BimSunHours.h"
#include "Container/utility/BimAnalysisJob.h"

#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace container::renderer {

// The asset incarnation distinguishes two installations whose local revision
// counters happen to agree. No model or GPU handles reach the worker.
struct BimAnalysisRevision {
  uint64_t asset{}, geometry{}, metadata{}, transform{};
  bool operator==(const BimAnalysisRevision&) const = default;
};

struct BimClashCheck {
  using Result = BimHardClashResult;
  struct Input {
    std::vector<BimHardClashElement> elements;
    std::optional<double> thresholdWorld;
    double toleranceWorld{};
  };
  std::optional<double> minimumClearanceMeters;
  double clearanceMetresPerWorldUnit{1.0};

  static constexpr auto busyMessage = "The previous clash check is still stopping";
  static constexpr auto stoppingMessage = "Stopping clash check";
  const char* runningMessage() const {
    return minimumClearanceMeters ? "Checking clearance" : "Checking for hard clashes";
  }
  const char* cancelledMessage() const {
    return minimumClearanceMeters ? "Clearance check cancelled" : "Clash check cancelled";
  }
  const char* completedMessage(const Result& result) const {
    if (!minimumClearanceMeters) return "Clash check complete";
    if (result.pairLimitReached) return "Clearance check stopped at the work limit. Results are partial.";
    if (!result.failedPairs.empty() || !result.skipped.empty())
      return "Clearance results are partial. Review skipped geometry and failed pairs.";
    return "Clearance check complete";
  }
};

struct BimSunHoursCheck {
  using Result = BimSunHoursResult;
  struct Input {
    BimSunHoursSettings settings;
    std::vector<BimSunTriangle> triangles;
  };
  static constexpr auto busyMessage = "The previous sun study is still stopping";
  static constexpr auto stoppingMessage = "Stopping sun study";
  static constexpr const char* runningMessage() { return "Calculating direct sun hours"; }
  static constexpr const char* cancelledMessage() { return "Sun study cancelled"; }
  static constexpr const char* completedMessage(const Result&) { return "Sun study complete"; }
};

// Clash and solar studies have the same clear-on-start and cancel policies.
// Only the owner's synchronous preparation callback may read the live model.
template<class Check>
class BimGeometryAnalysis {
public:
  using Job = util::BimAnalysisJob<typename Check::Input, BimAnalysisRevision, typename Check::Result>;
  enum class Status { Idle, Running, Complete, Cancelled, Failed };

  [[nodiscard]] bool busy() const { return job_.busy(); }
  [[nodiscard]] bool stopping() const { return job_.stopping(); }
  [[nodiscard]] auto lastRequestId() const { return job_.lastRequestId(); }
  [[nodiscard]] const auto& admitted() const { return admitted_; }
  [[nodiscard]] const auto& source() const { return source_; }
  [[nodiscard]] const auto& check() const { return check_; }
  [[nodiscard]] const auto& result() const { return result_; }
  [[nodiscard]] Status status() const { return status_; }
  [[nodiscard]] const std::string& message() const { return message_; }
  [[nodiscard]] bool matches(const std::optional<BimAnalysisRevision>& current) const {
    return source_ && current == source_;
  }
  [[nodiscard]] bool consumeChange() { return std::exchange(changed_, false); }
  std::optional<size_t> selected;

  template<class Prepare, class Worker>
  void start(BimAnalysisRevision revision, Check check, Prepare prepare, Worker worker) {
    poll(revision);
    if (busy()) throw std::runtime_error(Check::busyMessage);
    clearResult();
    source_ = revision;
    check_ = std::move(check);
    try {
      auto input = prepare(check_);
      (void)job_.start(revision, std::move(input), std::move(worker));
      status_ = Status::Running;
      message_ = check_.runningMessage();
    } catch (const std::exception& error) {
      status_ = Status::Failed;
      message_ = error.what();
    }
  }

  void cancel() {
    job_.cancel();
    clearResult();
    status_ = Status::Cancelled;
    message_ = check_.cancelledMessage();
  }

  void poll(const std::optional<BimAnalysisRevision>& current, bool wait = false) {
    if (source_ && !matches(current)) {
      job_.cancel();
      source_.reset();
      clearResult();
      status_ = Status::Idle;
      message_ = "Model geometry or placement changed";
    }
    auto completion = job_.take(current, wait);
    if (!completion) return;
    changed_ = true;
    if (std::holds_alternative<typename Job::Discarded>(completion->outcome)) return;
    try {
      if (auto* error = std::get_if<std::exception_ptr>(&completion->outcome))
        std::rethrow_exception(*error);
      auto& result = std::get<typename Check::Result>(completion->outcome);
      if (result.cancelled) {
        cancel();
        return;
      }
      message_ = check_.completedMessage(result);
      result_ = std::make_shared<const typename Check::Result>(std::move(result));
      admitted_ = std::move(completion->receipt);
      status_ = Status::Complete;
    } catch (const std::exception& error) {
      status_ = Status::Failed;
      message_ = error.what();
    } catch (...) {
      status_ = Status::Failed;
      message_ = "BIM analysis failed.";
    }
  }

  void shutdown() {
    job_.shutdown();
    clearResult();
    source_.reset();
    status_ = Status::Idle;
    message_.clear();
  }

private:
  void clearResult() {
    result_.reset();
    admitted_.reset();
    selected.reset();
    changed_ = true;
  }

  Job job_;
  Check check_;
  std::optional<BimAnalysisRevision> source_;
  std::optional<typename Job::Receipt> admitted_;
  std::shared_ptr<const typename Check::Result> result_;
  Status status_{Status::Idle};
  std::string message_;
  bool changed_{};
};

using BimClashAnalysis = BimGeometryAnalysis<BimClashCheck>;
using BimSunHoursAnalysis = BimGeometryAnalysis<BimSunHoursCheck>;

} // namespace container::renderer
