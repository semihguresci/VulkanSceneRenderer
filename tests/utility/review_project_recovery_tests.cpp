#include "Container/utility/ReviewProjectRecovery.h"

#include "Container/utility/AtomicFile.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>

namespace container::util {
namespace {

namespace fs = std::filesystem;

constexpr auto kTrustedMetadata = "CONTAINER_TRUSTED_METADATA";

int SetMetadataTrust(const char *value) {
#ifdef _WIN32
  return _putenv_s(kTrustedMetadata, value ? value : "");
#else
  return value ? setenv(kTrustedMetadata, value, 1) : unsetenv(kTrustedMetadata);
#endif
}

class ReviewProjectRecoveryTest : public testing::Test {
protected:
  void SetUp() override {
    if (const auto *value = std::getenv(kTrustedMetadata)) previousTrust = value;
    ASSERT_EQ(SetMetadataTrust(nullptr), 0);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    directory = fs::temp_directory_path() / ("vsr-r-" + std::to_string(stamp));
    root = directory / "state";
    manual = directory / "project" / "coordination.vsrproject";
    model = manual.parent_path() / "models" / "wall.ifc";
    fs::create_directories(model.parent_path());
    writeFileAtomically(model, "original IFC bytes");
    modelFingerprint = FingerprintFileContent(model);
    SaveReviewProject(manual, project(2.0), &manualFingerprint);
  }

  void TearDown() override {
    EXPECT_EQ(SetMetadataTrust(previousTrust ? previousTrust->c_str() : nullptr), 0);
    std::error_code error;
    fs::remove_all(directory, error);
  }

  ReviewProject project(double value) const {
    ReviewProject result;
    result.sources.push_back({.key = "bim", .kind = ReviewProjectSourceKind::BimModel,
                              .path = model, .fingerprint = modelFingerprint});
    result.viewpointStateXml = "<ContainerSnapshot/>";
    result.measurements.push_back({.id = 1, .name = "Wall clearance", .canonicalValue = value,
        .anchors = {{{0, 0, 0}}, {{value, 0, 0}}}});
    return result;
  }

  ReviewProjectRecoveryBase base() const { return {manual, manualFingerprint}; }

  fs::path directory, root, manual, model;
  ContentFingerprint manualFingerprint, modelFingerprint;
  std::optional<std::string> previousTrust;
};

TEST_F(ReviewProjectRecoveryTest, TrustedLargeViewpointSurvivesSaveReopenAndRecovery) {
  constexpr std::size_t limit = 32 * 1024 * 1024;
  auto draft = project(3.0);
  auto &xml = draft.viewpointXml;
  xml.reserve(limit + 1024);
  xml = R"(<VisualizationInfo Guid="aebd2b03-94db-4262-8066-0cad920a2433"><OrthogonalCamera>)"
        "<CameraViewPoint><X>0</X><Y>0</Y><Z>5</Z></CameraViewPoint>"
        "<CameraDirection><X>0</X><Y>0</Y><Z>-1</Z></CameraDirection>"
        "<CameraUpVector><X>0</X><Y>1</Y><Z>0</Z></CameraUpVector>"
        "<ViewToWorldScale>12</ViewToWorldScale></OrthogonalCamera><Lines>";
  for (unsigned row = 0; xml.size() <= limit; ++row) {
    const auto y = std::to_string(row);
    xml += "<Line><StartPoint><X>0</X><Y>" + y + "</Y><Z>0</Z></StartPoint>"
           "<EndPoint><X>1</X><Y>" + y + "</Y><Z>0</Z></EndPoint></Line>";
  }
  xml += "</Lines></VisualizationInfo>";

  EXPECT_THROW(SaveReviewProject(manual, draft), std::invalid_argument);
  EXPECT_EQ(FingerprintFileContent(manual), manualFingerprint);
  ASSERT_EQ(SetMetadataTrust("1"), 0);
  SaveReviewProject(manual, draft, &manualFingerprint);
  ASSERT_GT(manualFingerprint.byteSize, limit);
  EXPECT_EQ(FingerprintFileContent(manual), manualFingerprint);
  ReviewProjectRecoveryCandidate older, latest;
  {
    ContentFingerprint observed;
    const auto reopened = LoadReviewProject(manual, &observed);
    EXPECT_EQ(observed, manualFingerprint);
    EXPECT_TRUE(reopened.viewpointXml == xml);
    ReviewProjectRecoveryWriter writer(root);
    older = writer.checkpoint(project(2.0), base());
    latest = writer.checkpoint(reopened, base());
  }
  // A normal launch must not recover an older version and retire the larger one.
  ASSERT_EQ(SetMetadataTrust(nullptr), 0);
  EXPECT_THROW((void)LoadReviewProject(manual), std::invalid_argument);
  const auto blocked = FindReviewProjectRecovery(root);
  ASSERT_EQ(blocked.size(), 1u);
  EXPECT_EQ(blocked.front().sequence, latest.sequence);
  EXPECT_FALSE(blocked.front().fellBack);
  EXPECT_NE(blocked.front().unavailableReason.find("--trusted-metadata"), std::string::npos);
  EXPECT_THROW((void)InspectReviewProjectRecovery(root, blocked.front()), std::runtime_error);
  EXPECT_THROW(DiscardReviewProjectRecovery(root, blocked.front()), std::runtime_error);
  EXPECT_THROW(DiscardReviewProjectRecovery(root, older), std::runtime_error);

  ASSERT_EQ(SetMetadataTrust("1"), 0);
  const auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front(), latest);
  EXPECT_EQ(choices.front().base.manualFingerprint, manualFingerprint);
  const auto recovered = InspectReviewProjectRecovery(root, choices.front());
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Unchanged);
  EXPECT_TRUE(recovered.project.viewpointXml == xml);
}

TEST_F(ReviewProjectRecoveryTest, HoldsThreeCompleteCheckpointsAndHidesLiveWriter) {
  ASSERT_TRUE(FindReviewProjectRecovery(root).empty());
  ReviewProjectRecoveryCandidate newest;
  {
    ReviewProjectRecoveryWriter writer(root);
    EXPECT_FALSE(fs::exists(root));
    for (unsigned i = 1; i <= 5; ++i) newest = writer.checkpoint(project(i), base());
    EXPECT_TRUE(FindReviewProjectRecovery(root).empty());
    EXPECT_THROW((void)InspectReviewProjectRecovery(root, newest), std::runtime_error);
    EXPECT_THROW(DiscardReviewProjectRecovery(root, newest), std::runtime_error);
  }
  const auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front(), newest);
  EXPECT_EQ(newest.sequence, 5u);
  EXPECT_GT(newest.epochMilliseconds, 0);
  EXPECT_FALSE(fs::exists(root / newest.id / "checkpoint-2.vsrproject"));
  for (const unsigned i : {3, 4, 5}) {
    const auto name = "checkpoint-" + std::to_string(i);
    EXPECT_TRUE(fs::is_regular_file(root / newest.id / (name + ".json")));
    EXPECT_TRUE(fs::is_regular_file(root / newest.id / (name + ".vsrproject")));
  }
  const auto recovered = InspectReviewProjectRecovery(root, choices.front());
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Unchanged);
  ASSERT_EQ(recovered.project.measurements.size(), 1u);
  EXPECT_EQ(recovered.project.measurements.front().canonicalValue, 5.0);
  EXPECT_EQ(FingerprintFileContent(manual), manualFingerprint);
  EXPECT_EQ(FingerprintFileContent(model), modelFingerprint);
}

TEST_F(ReviewProjectRecoveryTest, FallsBackAcrossPartialCorruptAndSameSizeDamagedGenerations) {
  ReviewProjectRecoveryCandidate latest;
  {
    ReviewProjectRecoveryWriter writer(root);
    for (unsigned i = 1; i <= 3; ++i) latest = writer.checkpoint(project(i), base());
  }
  const auto stream = root / latest.id;
  // Simulate interruption both before and after the immutable payload rename.
  {
    std::ofstream interrupted(stream / "checkpoint-4.json.tmp-12-3", std::ios::binary);
    ASSERT_TRUE(interrupted << "{\"version\":");
  }
  SaveReviewProject(stream / "checkpoint-4.vsrproject", project(4.0));
  auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front().sequence, 3u);
  EXPECT_TRUE(choices.front().fellBack);

  auto damaged = project(8.0);
  SaveReviewProject(stream / "checkpoint-3.vsrproject", damaged);
  choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front().sequence, 2u);
  EXPECT_TRUE(choices.front().fellBack);
  EXPECT_EQ(InspectReviewProjectRecovery(root, choices.front()).project.measurements.front().canonicalValue, 2.0);

  writeFileAtomically(stream / "checkpoint-2.json", "{\"version\":");
  choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front().sequence, 1u);
  EXPECT_TRUE(choices.front().fellBack);
  EXPECT_EQ(FingerprintFileContent(manual), manualFingerprint);
  EXPECT_EQ(FingerprintFileContent(model), modelFingerprint);
}

TEST_F(ReviewProjectRecoveryTest, InspectDiagnosesManualAndSourceChangesWithoutWritingEither) {
  const BimTakeoffRecord takeoff{.definition = {.set = "BaseQuantities", .name = "Height"},
      .revisions = {{"bim", modelFingerprint}}, .occurrences = {{"bim", "#40", ""}}};
  std::vector<BimCoordinationCheck> checks;
  auto& check = CreateBimCoordinationCheck(checks, "Service gaps",
      {.first = {.category = "Wall", .sourceKeys = {"bim"}},
       .second = {.category = "Pipe", .sourceKeys = {"bim"}}, .minimumClearanceMeters = 0.1});
  RecordBimCoordinationRun(check, {.cancelled = true});
  {
    ReviewProjectRecoveryWriter writer(root);
    auto draft = project(3.0);
    draft.sources.front().path = "models/wall.ifc";
    draft.takeoff = takeoff;
    draft.coordinationChecks = checks;
    writer.checkpoint(draft, base());
  }
  const auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  auto recovered = InspectReviewProjectRecovery(root, choices.front());
  ASSERT_EQ(recovered.project.sources.size(), 1u);
  EXPECT_EQ(recovered.project.sources.front().path, model);
  EXPECT_EQ(recovered.project.takeoff, takeoff);
  EXPECT_EQ(recovered.project.coordinationChecks, checks);
  ASSERT_EQ(recovered.sources.size(), 1u);
  EXPECT_EQ(recovered.sources.front().status, ReviewProjectSourceStatus::Identical);
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Unchanged);

  ContentFingerprint newerManual;
  SaveReviewProject(manual, project(11.0), &newerManual);
  writeFileAtomically(model, "changed IFC bytes");
  const auto changedModel = FingerprintFileContent(model);
  recovered = InspectReviewProjectRecovery(root, choices.front());
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Changed);
  EXPECT_EQ(recovered.sources.front().status, ReviewProjectSourceStatus::Changed);
  EXPECT_EQ(recovered.project.measurements.front().canonicalValue, 3.0);
  EXPECT_EQ(FingerprintFileContent(manual), newerManual);
  EXPECT_EQ(FingerprintFileContent(model), changedModel);

  const auto movedManual = manual.parent_path() / "moved.vsrproject";
  fs::rename(manual, movedManual);
  recovered = InspectReviewProjectRecovery(root, choices.front());
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Missing);
  DiscardReviewProjectRecovery(root, choices.front());
  EXPECT_TRUE(FindReviewProjectRecovery(root).empty());
  EXPECT_EQ(FingerprintFileContent(movedManual), newerManual);
  EXPECT_EQ(FingerprintFileContent(model), changedModel);
}

TEST_F(ReviewProjectRecoveryTest, IndependentUntitledAndNamedStreamsAndCleanRetirement) {
  auto named = std::make_unique<ReviewProjectRecoveryWriter>(root);
  ReviewProjectRecoveryWriter untitled(root);
  const auto first = named->checkpoint(project(6.0), base());
  const auto second = untitled.checkpoint(project(8.0));
  ASSERT_NE(first.id, second.id);
  EXPECT_TRUE(FindReviewProjectRecovery(root).empty());
  named.reset();
  auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front().id, first.id);
  EXPECT_EQ(InspectReviewProjectRecovery(root, choices.front()).manualStatus, ReviewProjectRecoveryManualStatus::Unchanged);
  const auto unrelated = root / first.id / "notes.txt";
  writeFileAtomically(unrelated, "unrelated file");
  DiscardReviewProjectRecovery(root, choices.front());
  EXPECT_TRUE(fs::is_regular_file(unrelated));
  EXPECT_TRUE(FindReviewProjectRecovery(root).empty());

  untitled.discard();
  EXPECT_FALSE(fs::exists(root / second.id));
  const auto later = untitled.checkpoint(project(10.0));
  EXPECT_NE(later.id, second.id);
  untitled.discard();
  EXPECT_TRUE(FindReviewProjectRecovery(root).empty());
}

TEST_F(ReviewProjectRecoveryTest, UntitledCheckpointAndInvalidCandidateIds) {
  {
    ReviewProjectRecoveryWriter writer(root);
    writer.checkpoint(project(12.0));
  }
  const auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_TRUE(choices.front().base.manualProjectPath.empty());
  const auto recovered = InspectReviewProjectRecovery(root, choices.front());
  EXPECT_EQ(recovered.manualStatus, ReviewProjectRecoveryManualStatus::Untitled);
  EXPECT_EQ(recovered.project.measurements.front().canonicalValue, 12.0);
  auto invalid = choices.front();
  invalid.id = "../project";
  EXPECT_THROW((void)InspectReviewProjectRecovery(root, invalid), std::runtime_error);
  EXPECT_THROW(DiscardReviewProjectRecovery(root, invalid), std::runtime_error);
  EXPECT_EQ(FingerprintFileContent(manual), manualFingerprint);
}

#ifdef _WIN32
TEST_F(ReviewProjectRecoveryTest, DefersPublicationWhileOldestPayloadCannotBeRemoved) {
  ReviewProjectRecoveryCandidate prior;
  {
    ReviewProjectRecoveryWriter writer(root);
    for (unsigned i = 1; i <= 3; ++i) prior = writer.checkpoint(project(i), base());
    const auto stream = root / prior.id;
    const auto oldest = stream / "checkpoint-1.vsrproject";
    const auto locked = CreateFileW(oldest.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    EXPECT_THROW(writer.checkpoint(project(4), base()), std::runtime_error);
    EXPECT_FALSE(fs::exists(stream / "checkpoint-4.vsrproject"));
    EXPECT_FALSE(fs::exists(stream / "checkpoint-4.json"));
    EXPECT_TRUE(fs::is_regular_file(stream / "checkpoint-1.json"));
    EXPECT_TRUE(fs::is_regular_file(stream / "checkpoint-3.vsrproject"));
    EXPECT_TRUE(CloseHandle(locked));
    const auto next = writer.checkpoint(project(4), base());
    EXPECT_EQ(next.sequence, 4u);
    EXPECT_FALSE(fs::exists(oldest));
  }
  const auto choices = FindReviewProjectRecovery(root);
  ASSERT_EQ(choices.size(), 1u);
  EXPECT_EQ(choices.front().sequence, 4u);
  EXPECT_EQ(InspectReviewProjectRecovery(root, choices.front()).project.measurements.front().canonicalValue, 4.0);
}
#endif

}  // namespace
}  // namespace container::util
