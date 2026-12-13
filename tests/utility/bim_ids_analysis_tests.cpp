#include "Container/utility/BimIdsAnalysis.h"

#include <gtest/gtest.h>

#include <latch>
#include <stop_token>

namespace container::util::ids {
namespace {

const ModelRevision model{"walls.ifc", {"fingerprint", 42}, 13, 1, 2, 3};

ValidationRun report(const ValidationSource& input, Outcome outcome) {
  return {.modelPath = input.model.path, .idsPath = input.idsPath,
          .modelFingerprint = input.model.fingerprint, .report = {.outcome = outcome}};
}

ValidationRun pass(const ValidationSource& input, std::stop_token) {
  return report(input, Outcome::Pass);
}

TEST(BimIdsAnalysis, AdmitsAllEvaluationOutcomesAndTracksTheSelectedFiles) {
  BimIdsAnalysis review;
  EXPECT_FALSE(review.canRun());
  review.stage("rules.ids");
  EXPECT_THROW(review.start(pass), std::runtime_error);
  EXPECT_TRUE(review.poll(model, true));
  EXPECT_FALSE(review.canRun());
  EXPECT_TRUE(review.poll(model, false));
  EXPECT_TRUE(review.canRun());

  for (const auto outcome : {Outcome::Pass, Outcome::Fail, Outcome::InvalidIds, Outcome::Unsupported}) {
    const auto previous = review.lastRequestId();
    review.start([outcome](const ValidationSource& input, std::stop_token) { return report(input, outcome); });
    EXPECT_FALSE(review.selected);
    EXPECT_FALSE(review.admitted());
    EXPECT_FALSE(review.result());
    EXPECT_FALSE(review.canRun());
    EXPECT_TRUE(review.poll(model, false, true));
    ASSERT_TRUE(review.admitted());
    ASSERT_TRUE(review.result());
    EXPECT_EQ(review.result()->report.outcome, outcome);
    EXPECT_EQ(review.result()->modelFingerprint, model.fingerprint);
    EXPECT_EQ(review.admitted()->witness.model, model);
    EXPECT_EQ(review.admitted()->witness.idsPath, "rules.ids");
    EXPECT_EQ(review.admitted()->requestId, review.lastRequestId());
    EXPECT_GT(review.admitted()->requestId, previous);
    EXPECT_TRUE(review.diagnostic.empty());
    EXPECT_FALSE(review.diagnosticIsError);
    review.selected = 0;
    EXPECT_FALSE(review.poll(model, false));
    EXPECT_EQ(review.selected, 0u);
  }
  review.stage({});
  EXPECT_FALSE(review.canRun());
  EXPECT_FALSE(review.result());
  EXPECT_FALSE(review.admitted());
  EXPECT_FALSE(review.selected);
}

TEST(BimIdsAnalysis, RejectsRunsUntilCancelledWorkRetiresAndThenRestarts) {
  BimIdsAnalysis review;
  review.poll(model, false);
  review.stage("first.ids");
  std::latch entered(1), finish(1);
  review.start([&](const ValidationSource& source, std::stop_token) {
    entered.count_down();
    finish.wait();
    return report(source, Outcome::Fail);
  });
  entered.wait();
  const auto cancelled = review.lastRequestId();
  EXPECT_THROW(review.start(pass), std::runtime_error);
  review.cancel();
  EXPECT_TRUE(review.stopping());
  EXPECT_TRUE(review.busy());
  EXPECT_FALSE(review.poll(model, false));
  EXPECT_EQ(review.diagnostic, "Cancelling IDS validation…");
  EXPECT_THROW(review.start(pass), std::runtime_error);
  EXPECT_EQ(review.lastRequestId(), cancelled);
  finish.count_down();
  EXPECT_TRUE(review.poll(model, false, true));
  EXPECT_FALSE(review.busy());
  EXPECT_FALSE(review.stopping());
  EXPECT_FALSE(review.result());
  EXPECT_FALSE(review.admitted());
  EXPECT_EQ(review.diagnostic, "IDS validation cancelled.");
  EXPECT_TRUE(review.canRun());

  review.stage("replacement.ids");
  review.start(pass);
  review.poll(model, false, true);
  ASSERT_TRUE(review.admitted());
  EXPECT_GT(review.admitted()->requestId, cancelled);
  EXPECT_EQ(review.admitted()->witness.idsPath, "replacement.ids");
  EXPECT_TRUE(review.diagnostic.empty());
}

TEST(BimIdsAnalysis, DiscardsWorkAfterReloadMetadataPlacementAndSourceChanges) {
  for (int change = 0; change < 6; ++change) {
    SCOPED_TRACE(change);
    BimIdsAnalysis review;
    review.poll(model, false);
    review.stage("rules.ids");
    review.start(pass);
    auto replacement = model;
    switch (change) {
      case 0: ++replacement.assetId; break;
      case 1: ++replacement.geometryRevision; break;
      case 2: ++replacement.metadataRevision; break;
      case 3: ++replacement.transformRevision; break;
      case 4: replacement.path = "revision.ifc"; break;
      case 5: replacement.fingerprint.digest = "revision"; break;
    }
    EXPECT_TRUE(review.poll(replacement, false, true));
    EXPECT_FALSE(review.result());
    EXPECT_FALSE(review.admitted());
    EXPECT_TRUE(review.diagnostic.empty());
    review.start(pass);
    review.poll(replacement, false, true);
    ASSERT_TRUE(review.admitted());
    EXPECT_EQ(review.admitted()->witness.model, replacement);
    review.selected = 1;
    // A project switch between frame polling and an export must clear the
    // previous source's selection and report before the command runs.
    EXPECT_TRUE(review.refreshSource(std::nullopt, false));
    EXPECT_FALSE(review.result());
    EXPECT_FALSE(review.selected);
  }
}

TEST(BimIdsAnalysis, RestagingTheSamePathRetiresStaleErrorsSilently) {
  BimIdsAnalysis review;
  review.poll(model, false);
  review.stage("rules.ids");
  std::latch entered(1), finish(1);
  review.start([&](const ValidationSource&, std::stop_token) -> ValidationRun {
    entered.count_down();
    finish.wait();
    throw std::runtime_error("obsolete IFC failure");
  });
  entered.wait();
  review.stage("rules.ids");
  finish.count_down();
  review.poll(model, false, true);
  EXPECT_FALSE(review.diagnosticIsError);
  EXPECT_TRUE(review.diagnostic.empty());
  EXPECT_FALSE(review.admitted());

  review.start([](const ValidationSource&, std::stop_token) -> ValidationRun {
    throw std::runtime_error("active IFC failure");
  });
  review.poll(model, false, true);
  EXPECT_TRUE(review.diagnosticIsError);
  EXPECT_EQ(review.diagnostic, "active IFC failure");
  EXPECT_FALSE(review.admitted());
  EXPECT_FALSE(review.result());
}

} // namespace
} // namespace container::util::ids
