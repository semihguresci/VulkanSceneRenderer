#include "Container/utility/BimCoordination.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::util {
namespace {

using Check = BimCoordinationCheck;
using Definition = BimCoordinationDefinition;
using Disposition = BimCoordinationDisposition;
using Lifecycle = BimCoordinationLifecycle;
using Occurrence = BimCoordinationOccurrence;
using Attempt = BimCoordinationRun;

const Occurrence kWall{"A", "#31", "shared"};
const Occurrence kPipe{"B", "#31", "shared"};
const Occurrence kDuct{"B", "#32", "duct"};
const Occurrence kValve{"B", "#33", "valve"};
const Occurrence kDrain{"B", "#34", "drain"};
const Definition kDefinition{{"IfcWall", {}, {"A"}}, {"", {kPipe, kDuct, kValve, kDrain}, {}}, {}, 0};
const std::string kTopic = "2b3679fe-df45-8345-87ea-9238be54ee3f";

struct Scene {
  std::vector<BimCoordinationSource> sources{
      {"A", {std::string(64, 'a'), 500}, std::string(64, '1')},
      {"B", {std::string(64, 'b'), 900}, std::string(64, '2')}};
  std::vector<BimCoordinationProduct> products{
      {kWall, "IfcWall"}, {kPipe, "IfcPipeSegment"}, {kDuct, "IfcDuctSegment"},
      {kValve, "IfcValve"}, {kDrain, "IfcPipeSegment"}};

  Attempt resolve(const Definition& definition = kDefinition) const {
    Attempt run;
    run.sources = sources;
    ResolveBimCoordinationGroups(definition, products, run);
    return run;
  }
};

Check Named(const Definition& definition = kDefinition) {
  std::vector<Check> checks;
  return CreateBimCoordinationCheck(checks, "Structure and services", definition);
}

void Hit(Attempt& run, const Occurrence& second, double volume = 0.125) {
  run.hits.push_back({{kWall, second}, volume, {}, {}, {1, 2, 3}});
  ++run.checkedPairs;
}

void Record(Check& check, Attempt run) {
  RecordBimCoordinationRun(check, std::move(run));
  ValidateBimCoordinationChecks({&check, 1});
}

TEST(BimCoordination, ManagementPreservesCheckIdentityAndStartsDuplicatesWithoutEvidence) {
  std::vector<Check> checks;
  auto& original = CreateBimCoordinationCheck(checks, "Initial", kDefinition);
  const auto id = original.id;
  auto run = Scene{}.resolve();
  Hit(run, kPipe);
  Record(original, run);
  original.findings.front().topicGuid = kTopic;
  RenameBimCoordinationCheck(original, "Renamed");
  EXPECT_EQ(original.id, id);
  EXPECT_THROW(RenameBimCoordinationCheck(original, "   "), std::invalid_argument);
  EXPECT_EQ(original.name, "Renamed");
  const auto& copy = DuplicateBimCoordinationCheck(checks, id, "Second");
  EXPECT_NE(copy.id, id);
  EXPECT_EQ(copy.definition, kDefinition);
  EXPECT_FALSE(copy.latest || copy.lastComplete);
  EXPECT_TRUE(copy.findings.empty());
  ValidateBimCoordinationChecks(checks);
  DeleteBimCoordinationCheck(checks, id);
  ASSERT_EQ(checks.size(), 1u);
  EXPECT_EQ(checks.front().name, "Second");
  EXPECT_THROW(DeleteBimCoordinationCheck(checks, id), std::invalid_argument);
  EXPECT_THROW(DuplicateBimCoordinationCheck(checks, id, "Unused"), std::invalid_argument);
  checks.push_back(checks.front());
  EXPECT_THROW(ValidateBimCoordinationChecks(checks), std::invalid_argument);
}

TEST(BimCoordination, ComparesTwoRevisionsPerPairAndRetainsReviewedInput) {
  auto check = Named();
  Scene scene;
  auto first = scene.resolve();
  Hit(first, kPipe);
  Hit(first, kValve);
  Hit(first, kDuct);
  Record(check, first);
  ASSERT_EQ(check.findings.size(), 3u);
  for (auto& row : check.findings) {
    EXPECT_EQ(row.lifecycle, Lifecycle::New);
    if (row.pair().second == kPipe) {
      ReviewBimCoordinationFinding(row, Disposition::Accepted, "Known sleeve.\nCheck after rerouting.");
      row.topicGuid = kTopic;
    }
  }

  scene.sources.back().fingerprint.digest = std::string(64, 'f');
  auto& moved = scene.products[1].occurrence;
  moved.sourceId = "#91"; // Reuse of the old STEP number must not hijack the review.
  scene.products[2].occurrence.sourceId = "#31";
  std::ranges::reverse(scene.products);
  std::ranges::reverse(scene.sources);
  auto second = scene.resolve();
  Hit(second, kDrain);
  Hit(second, {"B", "#91", "shared"}, 0.25);
  std::swap(second.hits.back().pair.first, second.hits.back().pair.second);
  second.skipped.push_back(kValve);
  Record(check, second);

  ASSERT_EQ(check.findings.size(), 4u);
  const auto* persistent = FindBimCoordinationFinding(check, {kPipe, kWall});
  ASSERT_NE(persistent, nullptr);
  EXPECT_EQ(persistent->lifecycle, Lifecycle::Persistent);
  EXPECT_EQ(persistent->topicGuid, kTopic);
  EXPECT_EQ(persistent->disposition(), Disposition::Accepted);
  EXPECT_TRUE(persistent->needsReview);
  ASSERT_TRUE(persistent->before && persistent->current);
  EXPECT_EQ(persistent->before->hit.volume, 0.125);
  EXPECT_EQ(persistent->current->hit.volume, 0.25);
  EXPECT_EQ(persistent->current->hit.pair.second.sourceId, "#91");
  ASSERT_EQ(persistent->reviews.size(), 1u);
  const auto& review = persistent->reviews.front();
  EXPECT_EQ(review.evidence, *persistent->before);
  EXPECT_EQ(review.evidence.sources[1].fingerprint.digest, std::string(64, 'b'));
  EXPECT_EQ(review.note, "Known sleeve.\nCheck after rerouting.");
  const auto* added = FindBimCoordinationFinding(check, {kWall, kDrain});
  const auto* fixed = FindBimCoordinationFinding(check, {kWall, kDuct});
  const auto* unchecked = FindBimCoordinationFinding(check, {kWall, kValve});
  ASSERT_TRUE(added && fixed && unchecked);
  EXPECT_EQ(added->lifecycle, Lifecycle::New);
  EXPECT_EQ(fixed->lifecycle, Lifecycle::Resolved);
  EXPECT_FALSE(fixed->current);
  EXPECT_EQ(unchecked->lifecycle, Lifecycle::NotRechecked);
  EXPECT_FALSE(unchecked->current);
  EXPECT_FALSE(BimCoordinationRunComplete(*check.latest));
  ASSERT_TRUE(check.lastComplete);
  EXPECT_EQ(LastCompleteBimCoordinationRun(check)->revision, 1u);
}

TEST(BimCoordination, ReversingGroupsAndWitnessDirectionDoesNotChangeClearanceEvidence) {
  auto definition = kDefinition;
  definition.minimumClearanceMeters = 0.25;
  definition.toleranceMeters = 1e-6;
  auto check = Named(definition);
  Scene scene;
  auto first = scene.resolve(definition);
  first.hits.push_back({{kWall, kPipe}, 0, 0.125, "Gap", {1, 2, 3}, {1, 0, 0}, {1.125, 0, 0}});
  first.checkedPairs = 1;
  Record(check, first);
  ReviewBimCoordinationFinding(check.findings.front(), Disposition::InReview, "Check clearance");
  auto reversed = definition;
  std::swap(reversed.first, reversed.second);
  std::ranges::reverse(reversed.first.members);
  auto second = scene.resolve(reversed);
  second.checkedPairs = 1;
  auto& hit = second.hits.emplace_back(first.hits.front());
  std::swap(hit.pair.first, hit.pair.second);
  std::swap(hit.firstPoint, hit.secondPoint);
  Record(check, second);
  ASSERT_EQ(check.findings.size(), 1u);
  EXPECT_EQ(check.findings.front().lifecycle, Lifecycle::Persistent);
  EXPECT_FALSE(check.findings.front().needsReview);
  EXPECT_EQ(check.findings.front().current->hit, first.hits.front());
  EXPECT_EQ(check.latest->hits, second.hits); // The detector's row and witness order remain usable.
  EXPECT_EQ(LastCompleteBimCoordinationRun(check)->revision, 2u);

  second.sources.front().placementRevision = std::string(64, '3');
  Record(check, second);
  EXPECT_TRUE(check.findings.front().needsReview);
  Record(check, second);
  EXPECT_TRUE(check.findings.front().needsReview);
  ReviewBimCoordinationFinding(check.findings.front(), Disposition::Rejected, "Placement checked");
  Record(check, second);
  EXPECT_FALSE(check.findings.front().needsReview);
  ASSERT_EQ(check.findings.front().reviews.size(), 2u);
  EXPECT_EQ(check.findings.front().reviews[1].evidence.revision, 4u);
  EXPECT_EQ(check.findings.front().reviews[0].evidence.revision, 1u);
}

TEST(BimCoordination, InterruptedAndFailedChecksCannotResolveOrDiscardPriorFindings) {
  auto check = Named();
  Scene scene;
  auto initial = scene.resolve();
  Hit(initial, kPipe);
  Record(check, initial);
  ReviewBimCoordinationFinding(check.findings.front(), Disposition::Accepted, "Checked");
  auto cancelled = scene.resolve(), limited = scene.resolve(), failed = scene.resolve(), badPair = scene.resolve();
  cancelled.cancelled = true;
  limited.limited = true;
  failed.failed = true;
  badPair.failedPairs.push_back({kPipe, kWall});
  scene.sources.pop_back();
  auto missing = scene.resolve();
  ASSERT_FALSE(missing.diagnostics.empty());
  EXPECT_TRUE(missing.second.empty());
  for (const auto& partial : {cancelled, limited, failed, badPair, missing}) {
    Record(check, partial);
    ASSERT_TRUE(check.lastComplete);
    EXPECT_EQ(LastCompleteBimCoordinationRun(check)->revision, 1u);
    ASSERT_EQ(check.findings.size(), 1u);
    auto& row = check.findings.front();
    EXPECT_FALSE(row.current);
    ASSERT_TRUE(row.before);
    EXPECT_EQ(row.before->revision, 1u);
    EXPECT_EQ(row.lifecycle, Lifecycle::NotRechecked);
    EXPECT_EQ(row.disposition(), Disposition::Accepted);
    EXPECT_THROW(ReviewBimCoordinationFinding(row, Disposition::Rejected, "stale"), std::invalid_argument);
  }
  Record(check, initial);
  EXPECT_EQ(check.findings.front().lifecycle, Lifecycle::Persistent);
  EXPECT_FALSE(check.findings.front().needsReview);
  EXPECT_FALSE(check.lastComplete);
  Record(check, Scene{}.resolve()); // Broad phase can exclude the pair with zero narrow-phase checks.
  EXPECT_EQ(check.findings.front().lifecycle, Lifecycle::Resolved);
  Record(check, cancelled);
  EXPECT_EQ(check.findings.front().lifecycle, Lifecycle::NotRechecked);
  Record(check, initial);
  EXPECT_EQ(check.findings.front().lifecycle, Lifecycle::New);
  EXPECT_TRUE(check.findings.front().needsReview);
  EXPECT_EQ(check.findings.front().reviews.size(), 1u);
}

TEST(BimCoordination, AmbiguousGlobalIdsAndDeletedMembersStayOutOfCoverage) {
  auto check = Named();
  Scene scene;
  auto initial = scene.resolve();
  Hit(initial, kPipe);
  Hit(initial, kDuct);
  Record(check, initial);
  scene.products.push_back({{"B", "#200", kPipe.guid}, "IfcBeam"});
  scene.products.erase(scene.products.begin() + 2); // Delete the duct.
  auto unresolved = scene.resolve();
  EXPECT_EQ(unresolved.first, std::vector{kWall}); // Same GUID in A and B is valid.
  EXPECT_EQ(unresolved.second, (std::vector{kValve, kDrain}));
  EXPECT_EQ(unresolved.diagnostics.size(), 2u);
  Record(check, unresolved);
  for (const auto& row : check.findings) EXPECT_EQ(row.lifecycle, Lifecycle::NotRechecked);
  Scene category;
  category.products.push_back({{"A", "#72", kWall.guid}, "IfcColumn"}); // Ambiguous even outside category.
  auto ambiguous = category.resolve();
  EXPECT_TRUE(ambiguous.first.empty());
  EXPECT_FALSE(ambiguous.diagnostics.empty());
  Record(check, ambiguous);
  for (const auto& row : check.findings) EXPECT_EQ(row.lifecycle, Lifecycle::NotRechecked);
  Scene deleted;
  deleted.products.front().occurrence.guid = "replacement";
  Record(check, deleted.resolve());
  EXPECT_FALSE(BimCoordinationRunComplete(*check.latest));
  EXPECT_FALSE(check.latest->diagnostics.empty());
  for (const auto& row : check.findings) EXPECT_EQ(row.lifecycle, Lifecycle::NotRechecked);
}

TEST(BimCoordination, ReportsLostCategoryMembersEvenWithoutPriorIntersections) {
  auto check = Named();
  Scene scene;
  scene.products.push_back({{"A", "#72", "lost"}, "IfcWall"});
  Record(check, scene.resolve());
  ASSERT_TRUE(BimCoordinationRunComplete(*check.latest));
  scene.products.pop_back();
  Record(check, scene.resolve());
  EXPECT_FALSE(BimCoordinationRunComplete(*check.latest));
  ASSERT_EQ(check.latest->diagnostics.size(), 1u);
  EXPECT_NE(check.latest->diagnostics.front().find("lost"), std::string::npos);
  scene.products.push_back({{"A", "#31", "lost"}, "IfcWall"});
  auto conflicting = scene.resolve();
  EXPECT_TRUE(conflicting.first.empty());
  EXPECT_FALSE(conflicting.diagnostics.empty());
}

TEST(BimCoordination, RejectsIncompatibleOrContradictoryEvidenceWithoutAlteringHistory) {
  auto check = Named();
  Scene scene;
  auto first = scene.resolve();
  Hit(first, kPipe);
  Record(check, first);
  const auto original = check;
  const auto reject = [&](auto mutate) {
    auto run = first;
    mutate(run);
    EXPECT_THROW(RecordBimCoordinationRun(check, run), std::invalid_argument);
    EXPECT_EQ(check, original);
  };
  reject([](Attempt& run) { run.definition.minimumClearanceMeters = 1; });
  reject([](Attempt& run) { run.definition.toleranceMeters = 0.2; });
  reject([](Attempt& run) { run.definition.first.sourceKeys = {"B"}; });
  reject([](Attempt& run) { run.definition.second.members.pop_back(); });
  reject([](Attempt& run) { run.hits.front().position[1] = std::numeric_limits<double>::quiet_NaN(); });
  reject([](Attempt& run) { run.skipped.push_back(kWall); });
  reject([](Attempt& run) { run.failedPairs.push_back({kPipe, kWall}); });
  reject([](Attempt& run) { run.hits.front().pair.first.sourceId = "#2"; });
  reject([](Attempt& run) { run.sources.back().fingerprint.digest = "bad"; });
  reject([](Attempt& run) { run.sources.back().placementRevision = "bad"; });
  reject([](Attempt& run) {
    Hit(run, kPipe);
    std::swap(run.hits.back().pair.first, run.hits.back().pair.second);
  });
  const auto malformed = [&](auto mutate) {
    auto copy = check;
    mutate(copy.findings.front());
    EXPECT_THROW(ValidateBimCoordinationChecks({&copy, 1}), std::invalid_argument);
  };
  malformed([](auto& row) { row.lifecycle = Lifecycle::Resolved; });
  malformed([](auto& row) { row.current->revision = 2; });
  malformed([](auto& row) { row.topicGuid = "bad"; });
  malformed([](auto& row) {
    ReviewBimCoordinationFinding(row, Disposition::Accepted, "note");
    row.reviews.front().evidence.hit.volume = 9;
  });
}

} // namespace
} // namespace container::util
