#include "Container/renderer/bim/BimGeometryAnalysis.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <tuple>

namespace container::renderer {
namespace {
using namespace std::chrono_literals;
using ClashStatus = BimClashAnalysis::Status;
using StudyStatus = BimSunHoursAnalysis::Status;

constexpr BimAnalysisRevision source{17, 4, 8, 2};
constexpr BimAnalysisRevision reloaded{18, 4, 8, 2};
constexpr BimAnalysisRevision relocated{17, 4, 8, 3};

BimClashCheck::Input snapshot(BimClashCheck& check) {
  BimClashCheck::Input input;
  input.elements.push_back({.objectIndex = 42, .groups = kBimHardClashGroupA});
  input.elements.push_back({.objectIndex = 52, .groups = kBimHardClashGroupB});
  if (check.minimumClearanceMeters) {
    check.clearanceMetresPerWorldUnit = 0.01;
    input.thresholdWorld = *check.minimumClearanceMeters / check.clearanceMetresPerWorldUnit;
  }
  return input;
}

BimHardClashResult hit(const BimClashCheck::Input& input, std::stop_token) {
  BimHardClashResult result;
  result.checkedPairs = 1;
  result.hits.push_back({input.elements.at(0).objectIndex, input.elements.at(1).objectIndex});
  if (input.thresholdWorld)
    result.hits.front().clearance = BimClearanceWitness{.distance = *input.thresholdWorld / 2};
  return result;
}

BimSunHoursCheck::Input grid(BimSunHoursCheck&) {
  return {.settings = {.columns = 2, .rows = 1}};
}

BimSunHoursResult sunlight(const BimSunHoursCheck::Input& input, std::stop_token) {
  return {.settings = input.settings, .hours = {1.5, 2.5}, .skippedTriangles = 1};
}

TEST(BimClashAnalysis, AdmitsPartialClearanceResultsAndClearsPreviousSelectionOnRestart) {
  BimClashAnalysis analysis;
  EXPECT_FALSE(analysis.consumeChange());
  analysis.start(source, {}, snapshot, hit);
  EXPECT_TRUE(analysis.consumeChange());
  EXPECT_EQ(analysis.message(), "Checking for hard clashes");
  analysis.poll(source, true);
  ASSERT_TRUE(analysis.result());
  ASSERT_TRUE(analysis.admitted());
  EXPECT_EQ(analysis.message(), "Clash check complete");
  EXPECT_FALSE(analysis.result()->hits.at(0).clearance);
  for (const auto& [skipped, failed, limit, message] : {
           std::tuple{false, false, false, "Clearance check complete"},
           std::tuple{true, false, false, "Clearance results are partial. Review skipped geometry and failed pairs."},
           std::tuple{false, true, false, "Clearance results are partial. Review skipped geometry and failed pairs."},
           std::tuple{true, true, true, "Clearance check stopped at the work limit. Results are partial."}}) {
    const auto previous = analysis.lastRequestId();
    analysis.selected = 0;
    analysis.start(source, {.minimumClearanceMeters = 0.2}, snapshot,
        [skipped, failed, limit](const BimClashCheck::Input& input, std::stop_token stop) {
          auto result = hit(input, stop);
          if (skipped) result.skipped.push_back({7, "Missing mesh"});
          if (failed) result.failedPairs.push_back({42, 8});
          result.pairLimitReached = limit;
          return result;
        });
    EXPECT_EQ(analysis.message(), "Checking clearance");
    EXPECT_FALSE(analysis.admitted());
    EXPECT_FALSE(analysis.result());
    EXPECT_FALSE(analysis.selected);
    analysis.poll(source, true);
    ASSERT_TRUE(analysis.admitted());
    EXPECT_EQ(analysis.admitted()->witness, source);
    EXPECT_EQ(analysis.admitted()->requestId, analysis.lastRequestId());
    EXPECT_GT(analysis.admitted()->requestId, previous);
    ASSERT_TRUE(analysis.result());
    EXPECT_EQ(analysis.status(), ClashStatus::Complete);
    EXPECT_EQ(analysis.message(), message);
    EXPECT_EQ(analysis.result()->checkedPairs, 1u);
    EXPECT_EQ(analysis.result()->skipped.empty(), !skipped);
    EXPECT_EQ(analysis.result()->failedPairs.empty(), !failed);
    EXPECT_EQ(analysis.result()->pairLimitReached, limit);
    const auto& row = analysis.result()->hits.at(0);
    EXPECT_EQ(row.firstObjectIndex, 42u);
    EXPECT_EQ(row.secondObjectIndex, 52u);
    ASSERT_TRUE(row.clearance);
    EXPECT_DOUBLE_EQ(row.clearance->distance * analysis.check().clearanceMetresPerWorldUnit, 0.1);
  }
}

TEST(BimClashAnalysis, CancellingRejectsRestartUntilTheOldResultIsDiscarded) {
  std::promise<void> entered, release;
  BimClashAnalysis analysis;
  analysis.start(source, {.minimumClearanceMeters = 0.2}, snapshot,
      [&](const BimClashCheck::Input& input, std::stop_token stop) {
        entered.set_value();
        if (release.get_future().wait_for(5s) != std::future_status::ready)
          throw std::runtime_error("Worker release timed out");
        return hit(input, stop);
      });
  ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
  const auto cancelled = analysis.lastRequestId();
  analysis.cancel();
  EXPECT_EQ(analysis.status(), ClashStatus::Cancelled);
  EXPECT_EQ(analysis.message(), "Clearance check cancelled");
  EXPECT_TRUE(analysis.stopping());
  EXPECT_THROW(analysis.start(source, {}, snapshot, hit), std::runtime_error);
  EXPECT_EQ(analysis.lastRequestId(), cancelled);
  release.set_value();
  analysis.poll(source, true);
  EXPECT_FALSE(analysis.busy());
  EXPECT_FALSE(analysis.stopping());
  EXPECT_FALSE(analysis.admitted());
  EXPECT_FALSE(analysis.result());
  EXPECT_EQ(analysis.message(), "Clearance check cancelled");
  analysis.start(reloaded, {}, snapshot, hit);
  analysis.poll(reloaded, true);
  ASSERT_TRUE(analysis.admitted());
  EXPECT_EQ(analysis.admitted()->witness, reloaded);
  EXPECT_GT(analysis.admitted()->requestId, cancelled);
  analysis.selected = 0;
  analysis.cancel();
  EXPECT_FALSE(analysis.selected);
  EXPECT_FALSE(analysis.result());
  EXPECT_FALSE(analysis.admitted());
  EXPECT_EQ(analysis.message(), "Clash check cancelled");
}

TEST(BimGeometryAnalysis, RejectsChangedAssetGeometryMetadataPlacementAndUnloadedScenes) {
  for (const auto& current : {std::optional{reloaded}, std::optional{BimAnalysisRevision{17, 5, 8, 2}},
                              std::optional{BimAnalysisRevision{17, 4, 9, 2}}, std::optional{relocated},
                              std::optional<BimAnalysisRevision>{}}) {
    BimClashAnalysis clash;
    BimSunHoursAnalysis study;
    clash.start(source, {}, snapshot, hit);
    study.start(source, {}, grid, sunlight);
    clash.poll(current, true);
    study.poll(current, true);
    EXPECT_EQ(clash.status(), ClashStatus::Idle);
    EXPECT_EQ(study.status(), StudyStatus::Idle);
    EXPECT_EQ(clash.message(), "Model geometry or placement changed");
    EXPECT_EQ(study.message(), "Model geometry or placement changed");
    EXPECT_FALSE(clash.source());
    EXPECT_FALSE(study.source());
    EXPECT_FALSE(clash.result());
    EXPECT_FALSE(study.result());
    EXPECT_FALSE(clash.admitted());
    EXPECT_FALSE(study.admitted());
  }
}

TEST(BimSunHoursAnalysis, StaleFailureCannotOverwriteTheReplacementStudy) {
  std::promise<void> entered, release;
  BimSunHoursAnalysis study;
  study.start(source, {}, grid, [&](const BimSunHoursCheck::Input&, std::stop_token) -> BimSunHoursResult {
    entered.set_value();
    (void)release.get_future().wait_for(5s);
    throw std::runtime_error("Obsolete study");
  });
  ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
  const auto obsolete = study.lastRequestId();
  study.poll(relocated);
  EXPECT_TRUE(study.stopping());
  EXPECT_THROW(study.start(relocated, {}, grid, sunlight), std::runtime_error);
  release.set_value();
  study.poll(relocated, true);
  EXPECT_EQ(study.status(), StudyStatus::Idle);
  EXPECT_EQ(study.message(), "Model geometry or placement changed");
  study.start(relocated, {}, grid, sunlight);
  EXPECT_EQ(study.status(), StudyStatus::Running);
  study.poll(relocated, true);
  EXPECT_EQ(study.status(), StudyStatus::Complete);
  EXPECT_EQ(study.message(), "Sun study complete");
  ASSERT_TRUE(study.admitted());
  EXPECT_GT(study.admitted()->requestId, obsolete);
  EXPECT_EQ(study.admitted()->witness, relocated);
  ASSERT_TRUE(study.result());
  EXPECT_EQ(study.result()->skippedTriangles, 1u);
  EXPECT_EQ(study.result()->settings.columns, 2u);
  study.selected = 1;
  const auto retained = study.result();
  EXPECT_TRUE(study.consumeChange());
  study.poll(relocated);
  EXPECT_FALSE(study.consumeChange());
  EXPECT_EQ(study.selected, 1u);
  study.poll(std::nullopt);
  EXPECT_FALSE(study.selected);
  EXPECT_FALSE(study.result());
  EXPECT_FALSE(study.admitted());
  EXPECT_DOUBLE_EQ(retained->hours.at(1), 2.5);
}

TEST(BimGeometryAnalysis, PreparationFailureWorkerFailureAndCooperativeExitRemainDistinct) {
  BimClashAnalysis clash;
  clash.start(source, {}, snapshot, hit);
  clash.poll(source, true);
  const auto previous = clash.lastRequestId();
  clash.selected = 0;
  clash.start(source, {}, [](BimClashCheck&) -> BimClashCheck::Input {
    throw std::runtime_error("Missing mesh");
  }, hit);
  EXPECT_EQ(clash.status(), ClashStatus::Failed);
  EXPECT_EQ(clash.message(), "Missing mesh");
  EXPECT_EQ(clash.lastRequestId(), previous);
  EXPECT_FALSE(clash.busy());
  EXPECT_FALSE(clash.selected);
  EXPECT_FALSE(clash.result());
  EXPECT_FALSE(clash.admitted());

  BimSunHoursAnalysis study;
  study.start(source, {}, grid, [](const BimSunHoursCheck::Input&, std::stop_token) -> BimSunHoursResult {
    throw std::runtime_error("Invalid grid");
  });
  study.poll(source, true);
  EXPECT_EQ(study.status(), StudyStatus::Failed);
  EXPECT_EQ(study.message(), "Invalid grid");
  EXPECT_FALSE(study.admitted());
  study.start(source, {}, grid, [](const BimSunHoursCheck::Input& input, std::stop_token stop) {
    auto result = sunlight(input, stop);
    result.cancelled = true;
    return result;
  });
  study.poll(source, true);
  EXPECT_EQ(study.status(), StudyStatus::Cancelled);
  EXPECT_EQ(study.message(), "Sun study cancelled");
  EXPECT_FALSE(study.result());
  EXPECT_FALSE(study.admitted());
}

} // namespace
} // namespace container::renderer
