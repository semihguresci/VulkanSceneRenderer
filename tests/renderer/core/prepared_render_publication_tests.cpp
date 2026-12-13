#include "PreparedRenderPublication.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <memory>
#include <new>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <vector>

namespace {
using container::renderer::detail::PreparedRenderPublication;

enum class Step { Admit, Retire, Stage, RetireStaged, Validate };
const std::vector<Step> order{Step::Admit, Step::Retire, Step::Stage, Step::RetireStaged, Step::Validate};

struct Generation {
  int &destroyed;
  std::array<int, 2> descriptors;
  Generation(int &counter, std::array<int, 2> images) : destroyed(counter), descriptors(images) {}
  ~Generation() { ++destroyed; }
};

struct Edit {
  std::stop_source stop;
  std::vector<Step> observed;
  int oldDestroyed{}, newDestroyed{}, exchanges{}, receipts{};
  std::unique_ptr<Generation> live =
      std::make_unique<Generation>(oldDestroyed, std::array{1, 2});
  std::array<int, 2> published{};
  int source{}, provider{};

  bool run(auto inject, bool cancelDuringExchange = false) {
    const auto visit = [&](Step step) {
      observed.push_back(step);
      inject(step);
    };
    int waits{};
    PreparedRenderPublication tx(stop.get_token(), [&] {
      visit(++waits == 1 ? Step::Retire : Step::RetireStaged);
    });
    const auto expectedSource = source, expectedProvider = provider;
    if (!tx.prepare([&] { visit(Step::Admit); })) return false;
    auto candidate = std::make_unique<Generation>(newDestroyed, std::array{3, 4});
    visit(Step::Stage);
    return tx.publish(
        [&] {
          visit(Step::Validate);
          if (source != expectedSource || provider != expectedProvider)
            throw std::runtime_error("Stale participant");
        },
        [&]() noexcept {
          live.swap(candidate);
          ++exchanges;
          if (cancelDuringExchange) stop.request_stop();
        },
        [&]() noexcept {
          published = live->descriptors;
          ++receipts;
        });
  }

  void expectRejected(std::size_t visited) const {
    EXPECT_EQ(observed, std::vector<Step>(order.begin(), order.begin() + visited));
    ASSERT_TRUE(live);
    EXPECT_EQ(live->descriptors, (std::array{1, 2}));
    EXPECT_EQ(oldDestroyed, 0);
    EXPECT_EQ(newDestroyed, visited >= 3 ? 1 : 0);
    EXPECT_EQ(exchanges, 0);
    EXPECT_EQ(receipts, 0);
  }
};

TEST(PreparedRenderPublication, DeniedBudgetAndPreparationOrRetirementFaultsPreserveLiveResources) {
  for (std::size_t i = 0; i < order.size(); ++i) {
    SCOPED_TRACE(i);
    Edit edit;
    const auto fail = [&](Step step) {
      if (step != order[i]) return;
      if (step == Step::Admit) throw std::length_error("Budget denied");
      if (step == Step::Stage) throw std::bad_alloc();
      throw std::runtime_error("Reader or validation failure");
    };
    if (order[i] == Step::Admit) {
      EXPECT_THROW(edit.run(fail), std::length_error);
    } else if (order[i] == Step::Stage) {
      EXPECT_THROW(edit.run(fail), std::bad_alloc);
    } else {
      EXPECT_THROW(edit.run(fail), std::runtime_error);
    }
    edit.expectRejected(i + 1);
  }
}

TEST(PreparedRenderPublication, CancellationStopsAtEveryBoundaryIncludingAfterFinalValidation) {
  for (std::size_t visited = 0; visited <= order.size(); ++visited) {
    SCOPED_TRACE(visited);
    Edit edit;
    if (visited == 0) edit.stop.request_stop();
    EXPECT_FALSE(edit.run([&](Step) {
      if (edit.observed.size() == visited) edit.stop.request_stop();
    }));
    edit.expectRejected(visited);
  }
}

TEST(PreparedRenderPublication, RevalidatesSourceAndProviderAfterRetiringStagedReaders) {
  for (auto participant : {&Edit::source, &Edit::provider}) {
    Edit edit;
    EXPECT_THROW(edit.run([&](Step step) {
      if (step == Step::RetireStaged) ++(edit.*participant);
    }), std::runtime_error);
    edit.expectRejected(order.size());
  }
}

TEST(PreparedRenderPublication, ExchangesOnceAndCompletesEvenIfCancellationArrivesDuringCommit) {
  for (bool cancel : {false, true}) {
    Edit edit;
    ASSERT_TRUE(edit.run([](Step) {}, cancel));
    EXPECT_EQ(edit.observed, order);
    EXPECT_EQ(edit.exchanges, 1);
    EXPECT_EQ(edit.receipts, 1);
    EXPECT_EQ(edit.published, (std::array{3, 4}));
    EXPECT_EQ(edit.oldDestroyed, 1);
    EXPECT_EQ(edit.newDestroyed, 0);
    edit.live.reset();
    EXPECT_EQ(edit.newDestroyed, 1);
  }
}

TEST(PreparedRenderPublication, RejectsOutOfOrderAndRepeatedCallsEvenAfterFailedValidation) {
  for (bool stale : {false, true}) {
    int waits{}, exchanges{}, receipts{};
    PreparedRenderPublication tx(std::stop_token{}, [&] { ++waits; });
    static_assert(!std::is_copy_constructible_v<decltype(tx)>);
    static_assert(!std::is_move_constructible_v<decltype(tx)>);
    const auto publish = [&] {
      return tx.publish([&] { if (stale) throw std::runtime_error("Stale"); },
                        [&]() noexcept { ++exchanges; }, [&]() noexcept { ++receipts; });
    };
    ASSERT_TRUE(tx.prepare([] {}));
    if (stale) {
      EXPECT_THROW((void)publish(), std::runtime_error);
    } else {
      ASSERT_TRUE(publish());
    }
    EXPECT_THROW((void)publish(), std::logic_error);
    EXPECT_THROW((void)tx.prepare([] {}), std::logic_error);
    EXPECT_EQ(waits, 2);
    EXPECT_EQ(exchanges, stale ? 0 : 1);
    EXPECT_EQ(receipts, exchanges);
  }
  PreparedRenderPublication fresh(std::stop_token{}, [] {});
  EXPECT_THROW((void)fresh.publish([] {}, []() noexcept {}, []() noexcept {}), std::logic_error);
}
} // namespace
