#include "Container/utility/BimAnalysisJob.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <variant>

namespace {
using namespace std::chrono_literals;

struct Revision {
  int source;
  int placement;
  bool operator==(const Revision &) const = default;
};

constexpr Revision original{1, 2};
constexpr Revision replacement{3, 2};
constexpr Revision moved{1, 4};
using Job = container::util::BimAnalysisJob<int, Revision, int>;

// The promises establish the order, including for a worker which ignores stop.
// The timeouts only protect the test from a blocking poll or a missing stop.
struct Gate {
  std::promise<void> entered;
  std::promise<void> release;
  std::atomic<bool> timedOut{};

  bool waitForEntry() { return entered.get_future().wait_for(5s) == std::future_status::ready; }
  void hold() {
    auto signal = release.get_future();
    entered.set_value();
    timedOut = signal.wait_for(5s) != std::future_status::ready;
  }
};

struct Payload {
  std::atomic<int> &destroyed;
  int value;
  ~Payload() { ++destroyed; }
};

using OwnedJob = container::util::BimAnalysisJob<std::unique_ptr<Payload>, Revision, std::unique_ptr<Payload>>;

TEST(BimAnalysisJob, DeliversOwnedMoveOnlyPayloadAndCapturedWitnessOnce) {
  std::atomic<int> inputs{}, results{};
  OwnedJob job;
  auto witness = original;
  auto input = std::make_unique<Payload>(inputs, 41);
  const auto id = job.start(witness, std::move(input), [&](const auto &snapshot, std::stop_token) {
    return std::make_unique<Payload>(results, snapshot->value + 1);
  });
  witness = replacement;
  auto completed = job.take(original, true);
  ASSERT_TRUE(completed);
  EXPECT_EQ(completed->receipt.requestId, id);
  EXPECT_EQ(completed->receipt.witness, original);
  ASSERT_TRUE(std::holds_alternative<std::unique_ptr<Payload>>(completed->outcome));
  auto output = std::get<std::unique_ptr<Payload>>(std::move(completed->outcome));
  ASSERT_TRUE(output);
  EXPECT_EQ(output->value, 42);
  EXPECT_FALSE(job.busy());
  EXPECT_FALSE(job.take(original));
  EXPECT_EQ(inputs.load(), 1);
  EXPECT_EQ(results.load(), 0);
  output.reset();
  EXPECT_EQ(results.load(), 1);
}

TEST(BimAnalysisJob, RejectsReplacementUntilCancelledWorkerRetiresThenRestarts) {
  Gate gate;
  std::atomic<bool> stopped{};
  Job job;
  const auto first = job.start(original, 1, [&](const int &value, std::stop_token stop) {
    gate.hold();
    stopped = stop.stop_requested();
    return value;
  });
  ASSERT_TRUE(gate.waitForEntry());
  EXPECT_TRUE(job.busy());
  EXPECT_FALSE(job.ready());
  EXPECT_FALSE(job.stopping());
  EXPECT_FALSE(job.take(original));
  const auto retry = [](const int &value, std::stop_token) { return value; };
  EXPECT_THROW((void)job.start(replacement, 2, retry), std::logic_error);
  job.cancel();
  job.cancel();
  EXPECT_TRUE(job.busy());
  EXPECT_TRUE(job.stopping());
  EXPECT_FALSE(job.take(original));
  EXPECT_THROW((void)job.start(replacement, 3, retry), std::logic_error);
  EXPECT_EQ(job.lastRequestId(), first);
  gate.release.set_value();
  auto retired = job.take(original, true);
  ASSERT_TRUE(retired);
  EXPECT_TRUE(stopped.load());
  EXPECT_FALSE(gate.timedOut.load());
  EXPECT_EQ(retired->receipt.requestId, first);
  EXPECT_TRUE(std::holds_alternative<Job::Discarded>(retired->outcome));
  EXPECT_FALSE(job.stopping());
  EXPECT_FALSE(job.busy());
  const auto second = job.start(replacement, 4, retry);
  EXPECT_GT(second, first);
  auto current = job.take(replacement, true);
  ASSERT_TRUE(current);
  EXPECT_EQ(current->receipt.requestId, second);
  EXPECT_EQ(current->receipt.witness, replacement);
  EXPECT_EQ(std::get<int>(current->outcome), 4);
}

TEST(BimAnalysisJob, RechecksReadyCompletionAfterSourceChangePlacementChangeClearOrCancel) {
  for (const std::optional<Revision> current : {std::optional{replacement}, std::optional{moved},
                                               std::optional<Revision>{}, std::optional{original}}) {
    std::atomic<int> inputs{}, results{};
    OwnedJob job;
    const auto id = job.start(original, std::make_unique<Payload>(inputs, 7),
        [&](const auto &snapshot, std::stop_token) {
          return std::make_unique<Payload>(results, snapshot->value);
        });
    job.wait();
    ASSERT_TRUE(job.ready());
    EXPECT_EQ(results.load(), 0);
    if (current == original) job.cancel();
    auto retired = job.take(current);
    ASSERT_TRUE(retired);
    EXPECT_EQ(retired->receipt.requestId, id);
    EXPECT_EQ(retired->receipt.witness, original);
    EXPECT_TRUE(std::holds_alternative<OwnedJob::Discarded>(retired->outcome));
    EXPECT_FALSE(job.take(original));
    EXPECT_EQ(inputs.load(), 1);
    EXPECT_EQ(results.load(), 1);
  }
}

TEST(BimAnalysisJob, InvalidationDiscardsLateExceptionEvenIfOriginalWitnessReturns) {
  Gate gate;
  std::atomic<int> destroyed{};
  Job job;
  const auto id = job.start(original, 7, [&](const int &value, std::stop_token) -> int {
    gate.hold();
    throw std::make_shared<Payload>(destroyed, value);
  });
  ASSERT_TRUE(gate.waitForEntry());
  EXPECT_FALSE(job.take(replacement));
  EXPECT_TRUE(job.stopping());
  gate.release.set_value();
  auto retired = job.take(original, true);
  ASSERT_TRUE(retired);
  EXPECT_FALSE(gate.timedOut.load());
  EXPECT_EQ(retired->receipt.requestId, id);
  EXPECT_EQ(retired->receipt.witness, original);
  EXPECT_TRUE(std::holds_alternative<Job::Discarded>(retired->outcome));
  EXPECT_EQ(destroyed.load(), 1);
}

TEST(BimAnalysisJob, PublishesCurrentExceptionWithItsRequestIdentityOnce) {
  Job job;
  const auto id = job.start(original, 0, [](const int &, std::stop_token) -> int {
    throw std::domain_error("invalid input");
  });
  auto failed = job.take(original, true);
  ASSERT_TRUE(failed);
  EXPECT_EQ(failed->receipt.requestId, id);
  EXPECT_EQ(failed->receipt.witness, original);
  ASSERT_TRUE(std::holds_alternative<std::exception_ptr>(failed->outcome));
  const auto error = std::get<std::exception_ptr>(failed->outcome);
  ASSERT_TRUE(error);
  EXPECT_THROW(std::rethrow_exception(error), std::domain_error);
  EXPECT_FALSE(job.take(original));
}

TEST(BimAnalysisJob, ShutdownReleasesAlreadyReadyUnpublishedException) {
  std::atomic<int> destroyed{};
  Job job;
  (void)job.start(original, 1, [&](const int &value, std::stop_token) -> int {
    throw std::make_shared<Payload>(destroyed, value);
  });
  job.wait();
  ASSERT_TRUE(job.ready());
  EXPECT_EQ(destroyed.load(), 0);
  job.shutdown();
  EXPECT_EQ(destroyed.load(), 1);
  EXPECT_FALSE(job.take(original));
}

TEST(BimAnalysisJob, ShutdownAndDestructionStopAndDrainOutstandingWork) {
  for (const bool explicitShutdown : {true, false}) {
    Gate gate;
    std::atomic<int> inputs{}, results{};
    {
      OwnedJob job;
      (void)job.start(original, std::make_unique<Payload>(inputs, 7),
          [&](const auto &snapshot, std::stop_token stop) {
            std::stop_callback release(stop, [&] { gate.release.set_value(); });
            gate.hold();
            return std::make_unique<Payload>(results, snapshot->value);
          });
      ASSERT_TRUE(gate.waitForEntry());
      if (explicitShutdown) {
        job.shutdown();
        job.shutdown();
        EXPECT_FALSE(job.busy());
        EXPECT_FALSE(job.take(original));
        EXPECT_EQ(inputs.load(), 1);
        EXPECT_EQ(results.load(), 1);
        EXPECT_THROW((void)job.start(replacement, nullptr,
            [](const auto &, std::stop_token) { return std::unique_ptr<Payload>{}; }), std::logic_error);
      }
    }
    EXPECT_FALSE(gate.timedOut.load());
    EXPECT_EQ(inputs.load(), 1);
    EXPECT_EQ(results.load(), 1);
  }
}
} // namespace
